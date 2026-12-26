#include "xefg_runtime.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "ffx_framegeneration.h"  // FFX_FRAMEGENERATION_ENABLE_*: the key's flags carry the game's depth/MV state
#include "internal_call.h"
#include "log.h"
#include "module_version.h"
#include "xess_fg/xefg_swapchain.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#include "xell/xell.h"
#include "xell/xell_d3d12.h"

namespace acdb {

namespace {

constexpr wchar_t kFgName[] = L"libxess_fg.dll";
constexpr wchar_t kLlName[] = L"libxell.dll";

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

bool FileExists(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ModulePath(HMODULE m) {
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(m, buf, static_cast<DWORD>(std::size(buf)));
    return std::wstring(buf, n);
}

const char* XefgResultName(int code) {
    switch (code) {
        case XEFG_SWAPCHAIN_RESULT_WARNING_OLD_DRIVER: return "WARNING_OLD_DRIVER";
        case XEFG_SWAPCHAIN_RESULT_WARNING_TOO_FEW_FRAMES: return "WARNING_TOO_FEW_FRAMES";
        case XEFG_SWAPCHAIN_RESULT_WARNING_FRAMES_ID_MISMATCH: return "WARNING_FRAMES_ID_MISMATCH";
        case XEFG_SWAPCHAIN_RESULT_WARNING_MISSING_PRESENT_STATUS: return "WARNING_MISSING_PRESENT_STATUS";
        case XEFG_SWAPCHAIN_RESULT_WARNING_RESOURCE_SIZES_MISMATCH: return "WARNING_RESOURCE_SIZES_MISMATCH";
        case XEFG_SWAPCHAIN_RESULT_SUCCESS: return "SUCCESS";
        case XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DEVICE: return "ERROR_UNSUPPORTED_DEVICE";
        case XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DRIVER: return "ERROR_UNSUPPORTED_DRIVER";
        case XEFG_SWAPCHAIN_RESULT_ERROR_UNINITIALIZED: return "ERROR_UNINITIALIZED";
        case XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT: return "ERROR_INVALID_ARGUMENT";
        case XEFG_SWAPCHAIN_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "ERROR_DEVICE_OUT_OF_MEMORY";
        case XEFG_SWAPCHAIN_RESULT_ERROR_DEVICE: return "ERROR_DEVICE";
        case XEFG_SWAPCHAIN_RESULT_ERROR_NOT_IMPLEMENTED: return "ERROR_NOT_IMPLEMENTED";
        case XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_CONTEXT: return "ERROR_INVALID_CONTEXT";
        case XEFG_SWAPCHAIN_RESULT_ERROR_OPERATION_IN_PROGRESS: return "ERROR_OPERATION_IN_PROGRESS";
        case XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED: return "ERROR_UNSUPPORTED";
        case XEFG_SWAPCHAIN_RESULT_ERROR_CANT_LOAD_LIBRARY: return "ERROR_CANT_LOAD_LIBRARY";
        case XEFG_SWAPCHAIN_RESULT_ERROR_MISMATCH_INPUT_RESOURCES: return "ERROR_MISMATCH_INPUT_RESOURCES";
        case XEFG_SWAPCHAIN_RESULT_ERROR_INCORRECT_OUTPUT_RESOURCES: return "ERROR_INCORRECT_OUTPUT_RESOURCES";
        case XEFG_SWAPCHAIN_RESULT_ERROR_INCORRECT_INPUT_RESOURCES: return "ERROR_INCORRECT_INPUT_RESOURCES";
        case XEFG_SWAPCHAIN_RESULT_ERROR_LATENCY_REDUCTION_UNSUPPORTED: return "ERROR_LATENCY_REDUCTION_UNSUPPORTED";
        case XEFG_SWAPCHAIN_RESULT_ERROR_LATENCY_REDUCTION_FUNCTION_MISSING:
            return "ERROR_LATENCY_REDUCTION_FUNCTION_MISSING";
        case XEFG_SWAPCHAIN_RESULT_ERROR_HRESULT_FAILURE: return "ERROR_HRESULT_FAILURE";
        case XEFG_SWAPCHAIN_RESULT_ERROR_DXGI_INVALID_CALL: return "ERROR_DXGI_INVALID_CALL";
        case XEFG_SWAPCHAIN_RESULT_ERROR_POINTER_STILL_IN_USE: return "ERROR_POINTER_STILL_IN_USE";
        case XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_DESCRIPTOR_HEAP: return "ERROR_INVALID_DESCRIPTOR_HEAP";
        case XEFG_SWAPCHAIN_RESULT_ERROR_WRONG_CALL_ORDER: return "ERROR_WRONG_CALL_ORDER";
        case XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN: return "ERROR_UNKNOWN";
        default: return "unknown result";
    }
}

// Positive codes are warnings, not failures: logged a few times, then ignored.
void NoteWarning(const char* what, int code) {
    static std::atomic<uint32_t> count{0};
    if (code <= 0 || count.fetch_add(1) >= 8) return;
    LOGW("xefg: %s returned warning %s (%d)", what, XefgResultName(code), code);
}

std::string Fmt(const char* what, int code) {
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%s returned %s (%d)", what, XefgResultName(code), code);
    return buf;
}

void Fail(std::string* error, const std::string& text) {
    if (error) *error = text;
}

// XeFG's own log, through the bridge log (it can come from other threads).
void XefgLog(const char* message, xefg_swapchain_logging_level_t level, void*) {
    if (!message) return;
    switch (level) {
        case XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR: LOGE("xefg: %s", message); break;
        case XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING: LOGW("xefg: %s", message); break;
        case XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO: LOGI("xefg: %s", message); break;
        default: LOGD("xefg: %s", message); break;
    }
}

// Row-major 4x4, row-vector convention, left-handed (DirectXMath's LookTo and PerspectiveFov).
void ViewMatrix(const FfxFrameParams& p, float m[16]) {
    const float* r = p.cameraRight;
    const float* u = p.cameraUp;
    const float* f = p.cameraFwd;
    const float* o = p.cameraPos;
    const float dr = r[0] * o[0] + r[1] * o[1] + r[2] * o[2];
    const float du = u[0] * o[0] + u[1] * o[1] + u[2] * o[2];
    const float df = f[0] * o[0] + f[1] * o[1] + f[2] * o[2];
    const float v[16] = {r[0], u[0], f[0], 0.0f,  //
                         r[1], u[1], f[1], 0.0f,  //
                         r[2], u[2], f[2], 0.0f,  //
                         -dr,  -du,  -df,  1.0f};
    std::memcpy(m, v, sizeof(v));
}

void ProjectionMatrix(const FfxFrameParams& p, uint32_t displayW, uint32_t displayH, float m[16]) {
    const float w = p.renderW ? static_cast<float>(p.renderW) : static_cast<float>(displayW);
    const float h = p.renderH ? static_cast<float>(p.renderH) : static_cast<float>(displayH);
    const float aspect = (h > 0.0f) ? w / h : 16.0f / 9.0f;
    const float fov = (p.cameraFovY > 0.0001f && p.cameraFovY < 3.1f) ? p.cameraFovY : 0.7f;
    float zn = p.cameraNear > 0.0f ? p.cameraNear : 0.1f;
    float zf = p.cameraFar > zn ? p.cameraFar : 20000.0f;
    if (p.depthInverted) std::swap(zn, zf);  // reversed depth: far maps to 0
    const float ys = 1.0f / std::tan(fov * 0.5f);
    const float xs = ys / aspect;
    const float range = zf / (zf - zn);
    const float v[16] = {xs,   0.0f, 0.0f,          0.0f,  //
                         0.0f, ys,   0.0f,          0.0f,  //
                         0.0f, 0.0f, range,         1.0f,  //
                         0.0f, 0.0f, -range * zn,   0.0f};
    std::memcpy(m, v, sizeof(v));
}

}  // namespace

struct XeFgRuntime::Api {
    decltype(&xefgSwapChainGetProperties) GetProperties = nullptr;
    decltype(&xefgSwapChainGetVersion) GetVersion = nullptr;
    decltype(&xefgSwapChainTagFrameConstants) TagConstants = nullptr;
    decltype(&xefgSwapChainSetEnabled) SetEnabled = nullptr;
    decltype(&xefgSwapChainSetPresentId) SetPresentId = nullptr;
    decltype(&xefgSwapChainGetLastPresentStatus) GetPresentStatus = nullptr;
    decltype(&xefgSwapChainSetLoggingCallback) SetLogging = nullptr;
    decltype(&xefgSwapChainDestroy) Destroy = nullptr;
    decltype(&xefgSwapChainSetLatencyReduction) SetLatencyReduction = nullptr;
    decltype(&xefgSwapChainSetNumInterpolatedFrames) SetNumInterpolated = nullptr;  // optional (older libraries lack it)
    decltype(&xefgSwapChainD3D12CreateContext) CreateContext = nullptr;
    decltype(&xefgSwapChainD3D12GetProperties) D3D12GetProperties = nullptr;
    decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) InitFromDesc = nullptr;
    decltype(&xefgSwapChainD3D12GetSwapChainPtr) GetSwapChain = nullptr;
    decltype(&xefgSwapChainD3D12TagFrameResource) TagResource = nullptr;
    decltype(&xellD3D12CreateContext) XellCreate = nullptr;
    decltype(&xellDestroyContext) XellDestroy = nullptr;
    decltype(&xellSetSleepMode) XellSetSleepMode = nullptr;
    decltype(&xellAddMarkerData) XellMarker = nullptr;
    decltype(&xellGetVersion) XellGetVersion = nullptr;
};

XeFgRuntime& XeFgRuntime::Get() {
    static XeFgRuntime instance;
    return instance;
}

bool XeFgRuntime::Init(const std::vector<std::wstring>& dirs, const XeFgOptions& options, std::string* error) {
    std::lock_guard<std::mutex> lock(init_mu_);
    if (shut_down_.load()) {
        Fail(error, "the XeFG runtime was shut down");
        return false;
    }
    if (init_done_) {
        if (!init_ok_) Fail(error, init_error_);
        return init_ok_;
    }
    init_done_ = true;
    options_ = options;
    if (options_.maxGenerated < 1) options_.maxGenerated = 1;
    if (options_.maxGenerated > 3) options_.maxGenerated = 3;

    auto fail = [&](const std::string& text) {
        init_error_ = text;
        Fail(error, text);
        return false;
    };

    // The modules OptiScaler already loaded first: it patches them in memory (3X and up on a non-Intel GPU).
    auto find = [&](const wchar_t* name, bool* preloaded) -> HMODULE {
        if (HMODULE m = GetModuleHandleW(name)) {
            *preloaded = true;
            return m;
        }
        *preloaded = false;
        for (const std::wstring& dir : dirs) {
            if (dir.empty()) continue;
            const std::wstring path = dir + L"\\" + name;
            if (!FileExists(path)) continue;
            if (HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return m;
            LOGW("xefg: %s exists but did not load (error %lu)", ToUtf8(path).c_str(), GetLastError());
        }
        return nullptr;
    };
    fg_module_ = find(kFgName, &fg_preloaded_);
    if (!fg_module_) return fail("libxess_fg.dll was not found (not loaded by OptiScaler, not in OptiScaler\\ or ac-fsrfg\\xess\\)");
    // Intel's library reports one generated frame (2X) on a GPU that is not Intel's. Lift that in memory now,
    // before any context exists, unless OptiScaler or a plugin did already (the bytes tell).
    if (options_.unlock) {
        unlock_ = UnlockXeFgProvider(fg_module_, &unlock_why_);
    } else {
        unlock_ = XeFgUnlockResult::Disabled;
        unlock_why_ = "xefg_unlock=0";
        LOGI("xefg: unlock: xefg_unlock=0: libxess_fg.dll is used as it is");
    }
    ll_module_ = find(kLlName, &ll_preloaded_);
    if (!ll_module_) return fail("libxell.dll was not found (XeFG needs Intel's low latency library next to libxess_fg.dll)");

    std::unique_ptr<Api> api(new Api());
    auto get = [](HMODULE m, const char* name) { return reinterpret_cast<void*>(GetProcAddress(m, name)); };
#define XE_LOAD(field, mod, name)                                                       \
    do {                                                                                \
        api->field = reinterpret_cast<decltype(api->field)>(get(mod, name));            \
    } while (0)
    XE_LOAD(GetProperties, fg_module_, "xefgSwapChainGetProperties");
    XE_LOAD(GetVersion, fg_module_, "xefgSwapChainGetVersion");
    XE_LOAD(TagConstants, fg_module_, "xefgSwapChainTagFrameConstants");
    XE_LOAD(SetEnabled, fg_module_, "xefgSwapChainSetEnabled");
    XE_LOAD(SetPresentId, fg_module_, "xefgSwapChainSetPresentId");
    XE_LOAD(GetPresentStatus, fg_module_, "xefgSwapChainGetLastPresentStatus");
    XE_LOAD(SetLogging, fg_module_, "xefgSwapChainSetLoggingCallback");
    XE_LOAD(Destroy, fg_module_, "xefgSwapChainDestroy");
    XE_LOAD(SetLatencyReduction, fg_module_, "xefgSwapChainSetLatencyReduction");
    XE_LOAD(SetNumInterpolated, fg_module_, "xefgSwapChainSetNumInterpolatedFrames");
    XE_LOAD(CreateContext, fg_module_, "xefgSwapChainD3D12CreateContext");
    XE_LOAD(D3D12GetProperties, fg_module_, "xefgSwapChainD3D12GetProperties");
    XE_LOAD(InitFromDesc, fg_module_, "xefgSwapChainD3D12InitFromSwapChainDesc");
    XE_LOAD(GetSwapChain, fg_module_, "xefgSwapChainD3D12GetSwapChainPtr");
    XE_LOAD(TagResource, fg_module_, "xefgSwapChainD3D12TagFrameResource");
    XE_LOAD(XellCreate, ll_module_, "xellD3D12CreateContext");
    XE_LOAD(XellDestroy, ll_module_, "xellDestroyContext");
    XE_LOAD(XellSetSleepMode, ll_module_, "xellSetSleepMode");
    XE_LOAD(XellMarker, ll_module_, "xellAddMarkerData");
    XE_LOAD(XellGetVersion, ll_module_, "xellGetVersion");
#undef XE_LOAD
    const char* missing = nullptr;
    if (!api->GetProperties) missing = "xefgSwapChainGetProperties";
    else if (!api->TagConstants) missing = "xefgSwapChainTagFrameConstants";
    else if (!api->SetEnabled) missing = "xefgSwapChainSetEnabled";
    else if (!api->SetPresentId) missing = "xefgSwapChainSetPresentId";
    else if (!api->Destroy) missing = "xefgSwapChainDestroy";
    else if (!api->SetLatencyReduction) missing = "xefgSwapChainSetLatencyReduction";
    else if (!api->CreateContext) missing = "xefgSwapChainD3D12CreateContext";
    else if (!api->InitFromDesc) missing = "xefgSwapChainD3D12InitFromSwapChainDesc";
    else if (!api->GetSwapChain) missing = "xefgSwapChainD3D12GetSwapChainPtr";
    else if (!api->TagResource) missing = "xefgSwapChainD3D12TagFrameResource";
    else if (!api->XellCreate) missing = "xellD3D12CreateContext";
    else if (!api->XellDestroy) missing = "xellDestroyContext";
    else if (!api->XellSetSleepMode) missing = "xellSetSleepMode";
    else if (!api->XellMarker) missing = "xellAddMarkerData";
    if (missing) return fail(std::string("the XeSS libraries lack the export ") + missing);

    api_ = api.release();
    init_ok_ = true;
    initialized_.store(true);
    LOGI("xefg: libraries found: %s", SourceText().c_str());
    return true;
}

std::string XeFgRuntime::SourceText() const {
    char buf[1024];
    std::snprintf(buf, sizeof(buf), "libxess_fg.dll %s from %s, libxell.dll %s from %s",
                  fg_preloaded_ ? "already loaded" : "loaded", ToUtf8(ModulePath(fg_module_)).c_str(),
                  ll_preloaded_ ? "already loaded" : "loaded", ToUtf8(ModulePath(ll_module_)).c_str());
    return buf;
}

void XeFgRuntime::Marker(uint32_t frame, int marker) {
    if (!api_ || !xell_ || !api_->XellMarker) return;
    api_->XellMarker(static_cast<xell_context_handle_t>(xell_), frame, static_cast<xell_latency_marker_type_t>(marker));
}

bool XeFgRuntime::CreateSwapChain(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd,
                                  const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain4** out, std::string* error) {
    if (out) *out = nullptr;
    if (!api_ || !queue || !factory || !hwnd || !out) {
        Fail(error, "XeFG: no runtime, queue, factory or window");
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (ctx_) {
        Fail(error, "XeFG: a swap chain context exists already");
        return false;
    }
    InternalCallScope internal;
    ID3D12Device* device = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || !device) {
        Fail(error, "XeFG: the queue has no device");
        return false;
    }
    struct Release {
        ID3D12Device* d;
        ~Release() { if (d) d->Release(); }
    } releaseDevice{device};

    // 1. XeLL: XeFG does not initialize without it.
    xell_context_handle_t xell = nullptr;
    xell_result_t xr = api_->XellCreate(device, &xell);
    if (xr != XELL_RESULT_SUCCESS || !xell) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "XeFG: xellD3D12CreateContext returned %d (XeLL does not support this device or driver)",
                      static_cast<int>(xr));
        Fail(error, buf);
        return false;
    }
    xell_sleep_params_t sleep{};
    sleep.minimumIntervalUs = 0;
    sleep.bLowLatencyMode = 1;
    sleep.bLowLatencyBoost = 0;
    xr = api_->XellSetSleepMode(xell, &sleep);
    if (xr != XELL_RESULT_SUCCESS) LOGW("xefg: xellSetSleepMode returned %d", static_cast<int>(xr));
    xell_ = xell;

    auto abort = [&](const std::string& text, xefg_swapchain_handle_t ctx) {
        if (ctx) api_->Destroy(ctx);
        api_->XellDestroy(xell);
        xell_ = nullptr;
        ctx_ = nullptr;
        errors_.fetch_add(1);
        Fail(error, text);
        return false;
    };

    // 2. The XeFG context, its log, and the link to XeLL.
    xefg_swapchain_handle_t ctx = nullptr;
    xefg_swapchain_result_t r = api_->CreateContext(device, &ctx);
    if (r < 0 || !ctx) {
        return abort(Fmt("xefgSwapChainD3D12CreateContext", static_cast<int>(r)), nullptr);
    }
    if (api_->SetLogging)
        api_->SetLogging(ctx, LogGetLevel() == LogLevel::Debug ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO,
                         &XefgLog, nullptr);
    r = api_->SetLatencyReduction(ctx, xell);
    if (r < 0) return abort(Fmt("xefgSwapChainSetLatencyReduction", static_cast<int>(r)), ctx);

    // 3. How many generated frames the library allows on this GPU.
    xefg_swapchain_properties_t props{};
    r = api_->GetProperties(ctx, &props);
    if (r < 0) return abort(Fmt("xefgSwapChainGetProperties", static_cast<int>(r)), ctx);
    uint32_t allowed = props.maxSupportedInterpolations;
    if (allowed < 1) allowed = 1;
    reported_max_.store(allowed);
    max_ = allowed < options_.maxGenerated ? allowed : options_.maxGenerated;
    LOGI("xefg: the library allows %u generated frame(s) per real one (up to %uX); using at most %u", allowed, allowed + 1,
         max_);
    if (allowed < 2) {
        switch (unlock_) {
            case XeFgUnlockResult::Disabled:
                LOGI("xefg: 3X and 4X are off: Intel limits a non-Intel GPU to one generated frame and xefg_unlock=0 "
                     "keeps the bridge from lifting that (set xefg_unlock=1)");
                break;
            case XeFgUnlockResult::UnknownBuild:
            case XeFgUnlockResult::Mismatch:
            case XeFgUnlockResult::Failed:
                LOGI("xefg: 3X and 4X are off: Intel limits a non-Intel GPU to one generated frame and the bridge could "
                     "not lift that in this libxess_fg.dll (%s); use the 1.3.1.78 copy that comes with OptiScaler",
                     unlock_why_.c_str());
                break;
            default:
                LOGI("xefg: 3X and 4X are off: the library still reports one generated frame after the unlock (%s); "
                     "please send this log",
                     unlock_why_.c_str());
                break;
        }
    }

    // 4. The proxy swap chain on the game window.
    IDXGIFactory2* factory2 = nullptr;
    if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) || !factory2)
        return abort("XeFG: the DXGI factory has no IDXGIFactory2", ctx);
    init_flags_ = XEFG_SWAPCHAIN_INIT_FLAG_NONE;
    if (options_.depthInverted) init_flags_ |= XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
    if (options_.mvJittered) init_flags_ |= XEFG_SWAPCHAIN_INIT_FLAG_JITTERED_MV;
    xefg_swapchain_d3d12_init_params_t params{};
    params.pApplicationSwapChain = nullptr;
    params.initFlags = init_flags_;
    params.maxInterpolatedFrames = max_;
    params.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
    LOGI("xefg: creating the swap chain %ux%u, %u buffers, flags 0x%X, init flags 0x%X, max generated %u", desc.Width,
         desc.Height, desc.BufferCount, desc.Flags, init_flags_, max_);
    r = api_->InitFromDesc(ctx, hwnd, &desc, nullptr, queue, factory2, &params);
    factory2->Release();
    if (r < 0) return abort(Fmt("xefgSwapChainD3D12InitFromSwapChainDesc", static_cast<int>(r)), ctx);

    IDXGISwapChain4* chain = nullptr;
    r = api_->GetSwapChain(ctx, IID_PPV_ARGS(&chain));
    if (r < 0 || !chain) {
        // The chain exists inside the context: destroying it is the only cleanup.
        return abort(Fmt("xefgSwapChainD3D12GetSwapChainPtr", static_cast<int>(r)), ctx);
    }
    ctx_ = ctx;
    chain_ready_ = true;
    enabled_ = false;
    needs_reset_ = true;
    cur_ = 0;  // what the library starts with is not documented: the first SetGeneratedFrames always sets it
    chain_w_ = desc.Width;
    chain_h_ = desc.Height;
    frame_id_ = 0;
    present_id_ = 0;
    flag_warned_ = false;
    last_frame_ = {};
    *out = chain;
    LOGI("xefg: swap chain created");
    return true;
}

bool XeFgRuntime::EnsureContext(ID3D12Device*, IDXGISwapChain4*, const FfxContextKey& key, bool* recreated,
                                std::string* error) {
    if (recreated) *recreated = false;
    if (!ctx_ || !chain_ready_) {
        Fail(error, "XeFG: no swap chain context");
        return false;
    }
    // The initialization flags were chosen from settings when the chain was created; the game's own state shows up
    // with the first frame.
    const bool invertedNow = (key.createFlags & FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED) != 0;
    const bool jitteredNow = (key.createFlags & FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION) != 0;
    if (!flag_warned_ && (invertedNow != options_.depthInverted || jitteredNow != options_.mvJittered)) {
        flag_warned_ = true;
        LOGW("xefg: the game's depth is %s and its motion vectors %s jittered, but XeFG was initialized with "
             "xefg_depth_inverted=%d and xefg_mv_jittered=%d: set them in ac-fsrfg.ini to match and restart",
             invertedNow ? "inverted" : "not inverted", jitteredNow ? "are" : "are not", options_.depthInverted ? 1 : 0,
             options_.mvJittered ? 1 : 0);
    }
    if (needs_reset_) {
        needs_reset_ = false;
        if (recreated) *recreated = true;
    }
    return true;
}

bool XeFgRuntime::QueryMemory(ID3D12Device*, const FfxContextKey&, uint64_t* totalBytes, std::string* error) {
    if (!api_ || !ctx_ || !chain_ready_ || !api_->D3D12GetProperties || !totalBytes) {
        Fail(error, "XeFG: memory is not known");
        return false;
    }
    xefg_swapchain_properties_t props{};
    const xefg_swapchain_result_t r =
        api_->D3D12GetProperties(static_cast<xefg_swapchain_handle_t>(ctx_), nullptr, 0, 0, DXGI_FORMAT_UNKNOWN, &props);
    if (r < 0) {
        Fail(error, Fmt("xefgSwapChainD3D12GetProperties", static_cast<int>(r)));
        return false;
    }
    *totalBytes = props.tempBufferHeapSize + props.tempTextureHeapSize + props.constantBufferSize;
    return true;
}

bool XeFgRuntime::Prepare(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* depth, ID3D12Resource* mvec,
                          const FfxFrameParams& p, uint64_t frameId, std::string* error) {
    if (!api_ || !ctx_ || !chain_ready_ || !cmdList || !depth || !mvec) {
        Fail(error, "Prepare: no context, command list or texture");
        return false;
    }
    InternalCallScope internal;
    auto ctx = static_cast<xefg_swapchain_handle_t>(ctx_);
    const uint32_t id = static_cast<uint32_t>(frameId);

    auto tag = [&](ID3D12Resource* res, xefg_swapchain_resource_type_t type, const char* what) {
        const D3D12_RESOURCE_DESC d = res->GetDesc();
        xefg_swapchain_d3d12_resource_data_t data{};
        data.type = type;
        // The capture slots are reused while XeFG may still read them: it copies what it needs on this command list.
        data.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;
        data.resourceBase = {0, 0};
        data.resourceSize = {static_cast<uint32_t>(d.Width), d.Height};
        data.pResource = res;
        data.incomingState = D3D12_RESOURCE_STATE_COMMON;
        const xefg_swapchain_result_t r = api_->TagResource(ctx, cmdList, id, &data);
        NoteWarning(what, static_cast<int>(r));
        if (r < 0) {
            errors_.fetch_add(1);
            Fail(error, Fmt(what, static_cast<int>(r)));
            return false;
        }
        return true;
    };
    if (!tag(depth, XEFG_SWAPCHAIN_RES_DEPTH, "xefgSwapChainD3D12TagFrameResource(depth)")) return false;
    if (!tag(mvec, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, "xefgSwapChainD3D12TagFrameResource(motion vectors)")) return false;

    xefg_swapchain_frame_constant_data_t c{};
    ViewMatrix(p, c.viewMatrix);
    ProjectionMatrix(p, chain_w_, chain_h_, c.projectionMatrix);
    c.jitterOffsetX = p.jitterX;
    c.jitterOffsetY = p.jitterY;
    c.motionVectorScaleX = p.mvScaleX;
    c.motionVectorScaleY = p.mvScaleY;
    c.resetHistory = (p.reset || needs_reset_) ? 1u : 0u;
    c.frameRenderTime = frame_ms_;
    const xefg_swapchain_result_t r = api_->TagConstants(ctx, id, &c);
    NoteWarning("xefgSwapChainTagFrameConstants", static_cast<int>(r));
    if (r < 0) {
        errors_.fetch_add(1);
        Fail(error, Fmt("xefgSwapChainTagFrameConstants", static_cast<int>(r)));
        return false;
    }
    return true;
}

bool XeFgRuntime::Configure(IDXGISwapChain4*, bool enabled, uint64_t frameId, std::string* error) {
    if (!api_ || !ctx_ || !chain_ready_) {
        Fail(error, "Configure: no context");
        return false;
    }
    InternalCallScope internal;
    auto ctx = static_cast<xefg_swapchain_handle_t>(ctx_);
    const uint32_t id = static_cast<uint32_t>(frameId);
    present_id_ = id;

    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (last_frame_.QuadPart != 0 && freq.QuadPart != 0) {
        const double ms = 1000.0 * static_cast<double>(now.QuadPart - last_frame_.QuadPart) / static_cast<double>(freq.QuadPart);
        frame_ms_ = static_cast<float>(ms < 1.0 ? 1.0 : (ms > 250.0 ? 250.0 : ms));
    }
    last_frame_ = now;

    // XeLL gets every frame's markers, with frame generation on or off; they carry the same id as the tags and the
    // present id. The bridge sees the game only at its Present, so the simulation and render markers are adjacent.
    Marker(id, XELL_SIMULATION_START);
    Marker(id, XELL_SIMULATION_END);
    Marker(id, XELL_RENDERSUBMIT_START);
    Marker(id, XELL_RENDERSUBMIT_END);

    if (enabled != enabled_) {
        const xefg_swapchain_result_t r = api_->SetEnabled(ctx, enabled ? 1u : 0u);
        if (r < 0) {
            errors_.fetch_add(1);
            Fail(error, Fmt("xefgSwapChainSetEnabled", static_cast<int>(r)));
            return false;
        }
        enabled_ = enabled;
        LOGI("xefg: frame generation %s", enabled ? "enabled" : "disabled");
    }
    const xefg_swapchain_result_t r = api_->SetPresentId(ctx, id);
    NoteWarning("xefgSwapChainSetPresentId", static_cast<int>(r));
    if (r < 0) {
        errors_.fetch_add(1);
        Fail(error, Fmt("xefgSwapChainSetPresentId", static_cast<int>(r)));
        return false;
    }
    Marker(id, XELL_PRESENT_START);
    return true;
}

void XeFgRuntime::OnPresented(HRESULT) {
    if (!api_ || !ctx_ || !chain_ready_) return;
    Marker(present_id_, XELL_PRESENT_END);
    ++presents_;
    LogPresentStatus();
}

void XeFgRuntime::LogPresentStatus() {
    if (!api_->GetPresentStatus) return;
    xefg_swapchain_present_status_t st{};
    const xefg_swapchain_result_t r = api_->GetPresentStatus(static_cast<xefg_swapchain_handle_t>(ctx_), &st);
    if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) return;
    // framesPresented counts what the last Present queued: the real frame and the generated ones.
    last_frames_presented_.store(enabled_ && st.isFrameGenEnabled && st.frameGenResult >= 0 && st.framesPresented > 1
                                     ? st.framesPresented - 1
                                     : 0u);
    const uint32_t key = (st.framesPresented & 0xFF) | ((st.isFrameGenEnabled ? 1u : 0u) << 8) |
                         (static_cast<uint32_t>(static_cast<int>(st.frameGenResult) + 2000) << 9);
    if (key == last_status_key_) return;
    last_status_key_ = key;
    if (status_logs_ < 40) {
        ++status_logs_;
        LOGI("xefg: present status: %u frame(s) presented, frame generation %s, result %s (%d) (present %llu)",
             st.framesPresented, st.isFrameGenEnabled ? "on" : "off", XefgResultName(static_cast<int>(st.frameGenResult)),
             static_cast<int>(st.frameGenResult), static_cast<unsigned long long>(presents_));
    }
}

uint32_t XeFgRuntime::MaxGeneratedFrames() const {
    return (ctx_ && chain_ready_) ? max_ : 1;
}

bool XeFgRuntime::SetGeneratedFrames(uint32_t n, std::string* error) {
    if (n < 1 || n > max_) {
        Fail(error, "XeFG: " + std::to_string(n) + " generated frame(s) is not allowed (up to " + std::to_string(max_) + ")");
        return false;
    }
    if (!api_ || !ctx_ || !chain_ready_) {
        Fail(error, "XeFG: no context");
        return false;
    }
    if (n == cur_) return true;
    if (!api_->SetNumInterpolated) {
        if (n == max_) {
            cur_ = n;
            return true;
        }
        Fail(error, "this libxess_fg.dll cannot change the number of generated frames after initialization");
        return false;
    }
    InternalCallScope internal;
    const xefg_swapchain_result_t r = api_->SetNumInterpolated(static_cast<xefg_swapchain_handle_t>(ctx_), n);
    if (r < 0) {
        errors_.fetch_add(1);
        Fail(error, Fmt("xefgSwapChainSetNumInterpolatedFrames", static_cast<int>(r)));
        return false;
    }
    LOGI("xefg: generated frames per real frame %u -> %u (%uX)", cur_, n, n + 1);
    cur_ = n;
    needs_reset_ = true;
    return true;
}

void XeFgRuntime::DisableAndDestroyContext(IDXGISwapChain4*) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!api_ || !ctx_ || !chain_ready_) return;
    InternalCallScope internal;
    if (enabled_) {
        api_->SetEnabled(static_cast<xefg_swapchain_handle_t>(ctx_), 0u);
        enabled_ = false;
        LOGI("xefg: frame generation disabled");
    }
    needs_reset_ = true;  // no history after an off period
    last_frame_ = {};
}

void XeFgRuntime::DestroySwapChainContext() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!api_ || !ctx_) return;
    InternalCallScope internal;
    auto ctx = static_cast<xefg_swapchain_handle_t>(ctx_);
    chain_ready_ = false;
    const xefg_swapchain_result_t r = api_->Destroy(ctx);
    if (r < 0) {
        // A reference to the chain is still out: the context keeps owning the chain and the window; try never again.
        LOGW("xefg: %s; the context is left alive", Fmt("xefgSwapChainDestroy", static_cast<int>(r)).c_str());
        errors_.fetch_add(1);
        return;
    }
    ctx_ = nullptr;
    if (xell_) {
        // After the XeFG context.
        const xell_result_t xr = api_->XellDestroy(static_cast<xell_context_handle_t>(xell_));
        if (xr != XELL_RESULT_SUCCESS) LOGW("xefg: xellDestroyContext returned %d", static_cast<int>(xr));
        xell_ = nullptr;
    }
    enabled_ = false;
    LOGI("xefg: swap chain and XeLL context destroyed");
}

void XeFgRuntime::LogLoadedModules() const {
    static std::atomic<bool> logged{false};
    if (logged.exchange(true)) return;
    if (!api_) return;
    xefg_swapchain_version_t v{};
    if (api_->GetVersion && api_->GetVersion(&v) == XEFG_SWAPCHAIN_RESULT_SUCCESS)
        LOGI("xefg: XeSS-FG %u.%u.%u (file version %s)", v.major, v.minor, v.patch, ModuleVersionText(fg_module_).c_str());
    else
        LOGI("xefg: libxess_fg.dll file version %s", ModuleVersionText(fg_module_).c_str());
    xell_version_t lv{};
    if (api_->XellGetVersion && api_->XellGetVersion(&lv) == XELL_RESULT_SUCCESS)
        LOGI("xefg: XeLL %u.%u.%u (file version %s)", lv.major, lv.minor, lv.patch, ModuleVersionText(ll_module_).c_str());
    LOGI("xefg: %s", SourceText().c_str());
}

void XeFgRuntime::Shutdown() {
    shut_down_.store(true);
}

}  // namespace acdb
