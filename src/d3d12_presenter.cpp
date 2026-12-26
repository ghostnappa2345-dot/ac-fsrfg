#include "d3d12_presenter.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>

#include <cstring>

#include "camera_channel.h"
#include "capture_coordinator.h"
#include "triple_diag.h"
#include "capture_slots.h"
#include "compat.h"
#include "diag_util.h"
#include "factory_hook.h"
#include "fg_policy.h"
#include "frame_constants.h"
#include "gpu_info.h"
#include "internal_call.h"
#include "log.h"
#include "module_version.h"
#include "ngx_hook.h"
#include "panel_control.h"
#include "panel_status.h"
#include "fg_backend.h"
#include "present_flags.h"

using Microsoft::WRL::ComPtr;

namespace acdb {

// Declared extern in the header, so this definition has external linkage.
const GUID IID_ReShadeUnwrappedObject = {0x7F2C9A11, 0x3B4E, 0x4D6A, {0x81, 0x2F, 0x5E, 0x9C, 0xD3, 0x7A, 0x1B, 0x42}};

namespace {

constexpr UINT kBuffers = 3;
constexpr DWORD kCpuWaitMs = 500;     // every CPU wait on the render thread (spec 6.4)
constexpr DWORD kGiveUpMs = 4000;     // no progress for this long stops the presenter (spec 9)
constexpr DWORD kPumpSliceMs = 10;
constexpr uint64_t kDebugStallFrame = 30;
constexpr DWORD kDebugStallMaxMs = 60000;
constexpr wchar_t kDebugStallEnv[] = L"ACFSRFG_DEBUG_STALL_MS";

std::string HrText(const char* what, HRESULT hr) {
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%s failed: 0x%08lX", what, static_cast<unsigned long>(hr));
    return buf;
}

bool IsDeviceError(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// What a stopped presenter reports from Present (spec 9).
HRESULT StopErrorFor(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_HUNG ? DXGI_ERROR_DEVICE_HUNG : DXGI_ERROR_DEVICE_REMOVED;
}

// d3d12.dll by absolute path: the core must not import it (spec 6.1). The
// module is never freed; devices created through it outlive any presenter.
PFN_D3D12_CREATE_DEVICE LoadD3D12CreateDevice(std::string* err) {
    static std::once_flag once;
    static PFN_D3D12_CREATE_DEVICE fn = nullptr;
    static std::string load_error;
    std::call_once(once, [] {
        wchar_t dir[MAX_PATH] = {};
        const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            load_error = "GetSystemDirectoryW failed";
            return;
        }
        std::wstring path(dir, n);
        path += L"\\d3d12.dll";
        const HMODULE module = LoadLibraryW(path.c_str());
        if (!module) {
            load_error = HrText("LoadLibraryW(System32\\d3d12.dll)", HRESULT_FROM_WIN32(GetLastError()));
            return;
        }
        fn = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(GetProcAddress(module, "D3D12CreateDevice"));
        if (!fn) load_error = "d3d12.dll has no D3D12CreateDevice export";
    });
    if (!fn && err) *err = load_error;
    return fn;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

bool IsRgba8Family(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
}

void FormatAvg(double sum, int count, char* out, size_t size) {
    if (count > 0)
        std::snprintf(out, size, "%.3f", sum / count);
    else
        std::snprintf(out, size, "n/a");
}

int64_t QpcNow() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

double QpcMs(int64_t ticks) {
    static const double freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? static_cast<double>(f.QuadPart) : 1.0;
    }();
    return static_cast<double>(ticks) * 1000.0 / freq;
}

constexpr unsigned kMaxOcclusionLogs = 100;  // per presenter; the stats line keeps counting

// Local video memory of the render adapter for this process, in bytes. False
// (with *err set when err is given) when the adapter cannot tell.
bool QueryVramBytes(IDXGIAdapter3* adapter, uint64_t* usage, uint64_t* budget, std::string* err) {
    if (!adapter) {
        if (err) *err = "the adapter has no IDXGIAdapter3";
        return false;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    const HRESULT hr = adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
    if (FAILED(hr)) {
        if (err) *err = HrText("IDXGIAdapter3::QueryVideoMemoryInfo", hr);
        return false;
    }
    *usage = info.CurrentUsage;
    *budget = info.Budget;
    return true;
}

// The same in MiB.
bool QueryVramMiB(IDXGIAdapter3* adapter, uint64_t* usage, uint64_t* budget, std::string* err) {
    if (!QueryVramBytes(adapter, usage, budget, err)) return false;
    *usage /= 1024 * 1024;
    *budget /= 1024 * 1024;
    return true;
}

constexpr unsigned kStateAnswersLogged = 3;  // the first slDLSSGGetState answers at INFO
constexpr char kReleasedReason[] = "the game's swap chain was released";

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// NgxHook is installed once per process, by the first presenter that asks.
std::atomic<bool> g_ngx_installed{false};

// The file names of the loaded modules NgxHook hooks: every module that
// exports the NGX D3D11 entry points and passes NgxClassifyModule.
std::string NgxModuleNames() {
    using EnumFn = BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD);
    const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    const auto enumModules = k32 ? reinterpret_cast<EnumFn>(GetProcAddress(k32, "K32EnumProcessModules")) : nullptr;
    if (!enumModules) return "(module list unavailable)";
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!enumModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return "(module list unavailable)";
    const DWORD count = (needed < sizeof(mods) ? needed : static_cast<DWORD>(sizeof(mods))) / sizeof(HMODULE);
    const HMODULE host = GetModuleHandleW(nullptr);
    std::string names;
    for (DWORD i = 0; i < count; ++i) {
        void* create = reinterpret_cast<void*>(GetProcAddress(mods[i], "NVSDK_NGX_D3D11_CreateFeature"));
        void* eval = reinterpret_cast<void*>(GetProcAddress(mods[i], "NVSDK_NGX_D3D11_EvaluateFeature"));
        void* evalC = reinterpret_cast<void*>(GetProcAddress(mods[i], "NVSDK_NGX_D3D11_EvaluateFeature_C"));
        if (!create || (!eval && !evalC)) continue;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(mods[i], path, MAX_PATH);
        if (NgxClassifyModule(path, mods[i] == host, create, eval, evalC) != NgxSkip::None) continue;
        const wchar_t* file = std::wcsrchr(path, L'\\');
        char narrow[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, file ? file + 1 : path, -1, narrow, MAX_PATH - 1, nullptr, nullptr);
        if (!names.empty()) names += ", ";
        names += narrow;
    }
    return names.empty() ? std::string("(none yet)") : names;
}

}  // namespace

struct D3D12Presenter::Impl {
    // D3D11 side (CSP's device).
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D11DeviceContext4> ctx4;
    ID3D11DeviceContext* ctx4_of = nullptr;  // the context ctx4 was queried from
    HWND hwnd = nullptr;

    // D3D12 side. device12 is always the native device (fences, shared
    // resources, allocators, lists).
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIFactory4> factory_native;
    bool tearing = false;
    UINT chain_flags = 0;
    UINT width = 0;
    UINT height = 0;
    std::unique_ptr<FencePair> fences;
    ComPtr<ID3D11Texture2D> shared11;
    ComPtr<ID3D12Resource> shared12;
    ComPtr<ID3D12Resource> back[kBuffers];
    ComPtr<ID3D12CommandAllocator> alloc[kBuffers];
    ComPtr<ID3D12GraphicsCommandList> list[kBuffers];
    uint64_t buffer_value[kBuffers] = {};  // progress value that retires each buffer's last use
    bool timer12_pending[kBuffers] = {};
    GpuTimer11 timer11;
    std::unique_ptr<GpuTimer12> timer12;
    std::unique_ptr<StallWatchdog> watchdog;

    // Frame state.
    uint64_t prev_value = 0;  // V' of the last delivered frame: the next D3D11 wait
    uint64_t last11 = 0;      // highest value D3D11 was asked to signal
    uint64_t frames = 0;      // frames that reached the D3D12 side
    bool stalled = false;
    ULONGLONG stall_start = 0;
    bool resize_pending = false;
    UINT pending_w = 0;
    UINT pending_h = 0;
    HRESULT stop_error = S_OK;
    std::atomic<HRESULT> last_device_error{S_OK};
    std::atomic<HRESULT> last_present_hr{S_OK};
    bool warned_source = false;
    bool logged_resolve = false;  // the MSAA resolve was logged once
    bool warned_present = false;

    // AMD frame generation (the FidelityFX runtime); nullptr is the plain
    // path of the tests, a D3D12 chain without frame generation.
    FgBackend* fg = nullptr;
    uint32_t frame_index = 0;  // counts frames, first frame 1
    uint32_t last_create_flags = 0;  // the context creation flags of the last frame with inputs
    bool chain_from_ffx = false;  // the chain is AMD's frame generation swap chain: it needs its shutdown order

    // Frame latency of a waitable chain (M1 pacing, see the header).
    HANDLE latency_waitable = nullptr;
    UINT latency = 1;
    bool latency_wait_off = false;  // after a timeout with an idle queue, until it signals again

    // Last logged present mode and occlusion state.
    UINT mode_csp_sync = UINT_MAX;
    UINT mode_csp_flags = UINT_MAX;
    UINT mode_sync = UINT_MAX;
    UINT mode_flags = UINT_MAX;
    BOOL mode_fullscreen = -1;
    bool occluded = false;
    unsigned occlusion_logs = 0;

    // Per-second statistics.
    ComPtr<IDXGIAdapter3> adapter3;  // the render adapter, for vram_mib
    ULONGLONG stats_start = 0;
    unsigned stats_presents = 0;   // CSP frames (base rate)
    unsigned stats_delivered = 0;  // D3D12 Presents that succeeded
    unsigned stats_skipped = 0;    // frames not delivered: stalled mode, back-buffer wait timeout
    unsigned stats_failed = 0;     // D3D12 Presents that failed
    unsigned stats_occluded = 0;   // D3D12 Presents that returned DXGI_STATUS_OCCLUDED
    unsigned stats_uncopied = 0;   // frames whose source did not match the shared back buffer
    double max_frame_ms = 0;       // longest interval between two CSP frames
    double max_present_ms = 0;     // longest time inside one frame's delivery
    int64_t last_frame_qpc = 0;
    double sum11 = 0;
    int n11 = 0;
    double sum12 = 0;
    int n12 = 0;
    unsigned stalls = 0;  // since creation

    // ACFSRFG_DEBUG_STALL_MS test hook.
    DWORD debug_stall_ms = 0;
    ComPtr<ID3D12Fence> debug_fence;
    HANDLE debug_cancel = nullptr;
    std::thread debug_thread;

    // M3: FSR FG.
    Config config;
    PresenterEnvironment env;
    bool fg_supported = false;  // slIsFeatureSupported and the FSR FG functions
    std::unique_ptr<CaptureSlots> slots;
    // The triple-screen diagnostics (env.triple_diag); before the
    // coordinator, which reports to it, so that it outlives it.
    std::unique_ptr<TripleDiagLog> triple_diag;
    // Experimental triple-screen frame generation (env.triple_fg): the view
    // the camera showed at the last line about it.
    uint32_t triple_view_logged = UINT32_MAX;
    std::unique_ptr<CaptureCoordinator> coordinator;
    bool ngx_attached = false;
    uint32_t ngx_modules_logged = UINT32_MAX;
    uint32_t ngx_frames_without_provider = 0;  // frames presented while no NGX provider is hooked
    bool ngx_missing_logged = false;
    bool fg_user_on = true;  // start_with_fg, then the hotkey and the panel
    std::string user_source = "start_with_fg";  // what set fg_user_on last (FgGateInputs::userSource)
    KeyEdge hotkey_edge;
    bool mode_known = false;     // SetDlssgOptions succeeded once
    bool mode_on = false;        // the FSR FG mode Streamline has
    bool mode_logged = false;  // the first mode line was written
    bool logged_on = false;    // the last mode line said on
    std::string logged_off_reason;
    ReasonThrottle frame_off_throttle{10000};
    bool prev_had_inputs = false;  // frame N-1 was presented with FSR FG on its tags and constants
    bool prev_tagged = false;
    bool have_prev_camera = false;  // frame N-1's snapshot, for BuildFrameConstants
    CameraLayout prev_camera{};
    std::string state_failure;  // until the next resize or toggle (spec 9)
    VramGuard vram_guard;
    bool logged_no_estimate = false;
    bool vsync_available = true;   // AMD frame generation paces with and without VSync
    bool polled_state = false;     // slDLSSGGetState answered at least once while on
    StatusPollClock status_clock;  // when the answer's status is acted on
    FgFailureRetry failure_retry;  // when a failure status is retried by itself (spec 9)
    unsigned state_answers_logged = 0;
    uint32_t last_mvec_w = 0;
    uint32_t last_mvec_h = 0;
    DXGI_FORMAT last_mvec_format = DXGI_FORMAT_UNKNOWN;
    bool have_csp_present = false;
    UINT last_csp_sync = 0;
    UINT last_csp_flags = 0;
    bool logged_vsync_fallback = false;
    bool logged_constants = false;
    bool logged_first_tags = false;
    bool logged_active = false;
    bool logged_aspect = false;
    D3D12Presenter::FgTotals totals;
    unsigned stats_captures = 0;
    unsigned stats_camera_fresh = 0;
    unsigned stats_tagged = 0;
    unsigned stats_fg_frames = 0;
    unsigned stats_double = 0;
    uint64_t stats_generated = 0;
    unsigned stats_no_evaluate = 0;  // diagnostics (GitHub issue 10)

    // Multi frame generation (spec 6.8, 6.11).
    std::atomic<int> pending_multiplier{0};  // SetFgMultiplier, applied at the next frame; 0: none
    FgMultiplierTracker mult;                 // the request and Streamline's numFramesToGenerateMax
    uint32_t mode_frames = 0;                 // numFramesToGenerate of the options Streamline has (mode_known)
    uint32_t on_frames = 0;                   // numFramesToGenerate of the last eOn; 0 before the first
    std::string vram_fallback;                // the guard's fallback note for vram_guard.Wanted()
    std::string vram_note;                    // the guard's last note for the panel (tight, or not enough)
    uint64_t vram_estimate[5] = {};           // the last FSR FG estimate per multiplier (2..4)
    bool vram_estimate_ok[5] = {};
    uint64_t held_estimate = 0;     // the estimate of what FSR FG holds since its last eOn (eRetainResourcesWhenOff)
    bool log_first_present = false;  // the next FSR FG Present is the first at a new numFramesToGenerate
    // Spec 6.9: the in-game panel (env.status, env.control).
    PanelStatusChannel* panel_status = nullptr;
    const PanelControlChannel* panel_control = nullptr;
    std::wstring config_path;
    uint32_t control_seq = 0;      // the control record's seq when it was last read
    uint32_t control_applied = 0;  // requestCounter of the last request applied, or the baseline
    uint32_t save_counter = 0;     // requestCounter of the last "Save as default"
    bool save_ok = false;
    std::string restart_note;      // StatusLayout::restartNote (PanelRestartNote)
    std::string autofix_note;      // StatusLayout::autoFixNote (SwitchHeadroomToAuto)
    bool panel_published = false;  // the status holds this presenter's record
    bool published_mode_on = false;
    bool published_user_on = false;
    bool status_due = false;       // a statistics line was written in this frame
    std::string gate_reason;       // why the last frame was presented without FSR FG; empty when with it
    std::string state_reason;      // why FSR FG cannot run here (status stateReason)
    std::string gpu_name;
    bool vsync_note = false;       // the last Present planned "VSync not available with FSR FG"
    struct PanelNumbers {
        float baseFps = 0;
        float presentedFps = 0;
        float bridgeGpuMs = -1;
        uint32_t vramUsageMib = 0;
        uint32_t vramBudgetMib = 0;
        float capturesPerSec = 0;
        float cameraFreshPerSec = 0;
        float taggedPerSec = 0;
        bool fgPaused = false;  // FgPausedInSecond of the last statistics second
    } panel_numbers;

    struct FrameDecision {
        bool fg = false;   // the gate allows FSR FG for this Present
        bool tag = false;  // tags and constants are set
        std::string reason;
        bool perFrame = false;
        std::string tagPathReason;  // tag_without_fg: why the inputs are incomplete (TagPathReason)
        FfxFrameParams params;
        bool synthetic = false;  // fg_synthetic_inputs: our own empty depth / motion vector textures
    };

    bool EnsureSyntheticInputs(UINT w, UINT h);
    bool logged_synthetic = false;
    // Crash hunting: who owns this presenter's D3D12 objects, and which of their functions another module detoured.
    void RunDetourInventory(const char* when, IDXGISwapChain4* chain, bool restore);
    ComPtr<ID3D12Resource> synth_depth, synth_mvec;
    UINT synth_w = 0, synth_h = 0;

    bool Init(D3D12Presenter& self, const PresenterCreateInfo& info, std::string* err);
    void StartFrame();
    void OnFirstEvaluate();
    void AttachNgx();
    void ProcessNgx();
    void PollHotkey();
    void SetUserOn(bool on, const char* source);
    void PollPanel(D3D12Presenter& self);
    void SaveDefaults(uint32_t counter, const PanelSettings& settings);
    void PublishStatus();
    void PublishReleased();
    FrameDecision Decide(const FrameCapture& cap);
    void RunVramCheck(unsigned wanted);  // records the result in vram_guard
    void SwitchHeadroomToAuto();
    void ApplyPendingMultiplier();
    void QueryFramesMax();
    unsigned UsedMultiplier() const;
    // "FSR" or "XeFG": the backend in log lines.
    const char* FgName() const { return fg && std::strcmp(fg->Name(), "xefg") == 0 ? "XeFG" : "FSR"; }
    std::string MultiplierNote() const;
    void LogMode(bool on, const std::string& reason, bool perFrame, const std::string& tagPathReason = {});
    void PollState(bool presentedOn);
    void CountFrame(const FrameCapture& cap, bool tagged, bool fg);
    void BeforeChainChange(D3D12Presenter& self);
    bool CreateSharedTexture(UINT w, UINT h, std::string* err);
    bool FetchBuffers(D3D12Presenter& self, std::string* err);
    ID3D11DeviceContext4* Ctx4For(ID3D11DeviceContext* ctx);

    HRESULT PresentFrame(D3D12Presenter& self, ID3D11DeviceContext* ctx, ID3D11Texture2D* source, UINT cspSync,
                         UINT cspFlags);
    HRESULT Deliver(D3D12Presenter& self, ID3D11DeviceContext* ctx, ID3D11Texture2D* source, UINT cspSync,
                    UINT cspFlags);
    bool SourceMatches(ID3D11Texture2D* source);
    void LogPresentMode(UINT cspSync, UINT cspFlags, const PresentPlan& plan, BOOL fullscreen);
    void NoteOcclusion(HRESULT presentHr);
    void WaitForLatency();
    void MaybeLogStats(ID3D11DeviceContext* ctx);

    void EnterStall(const char* reason);
    bool TryLeaveStall(D3D12Presenter& self);
    void Stop(D3D12Presenter& self, HRESULT error, const char* reason);
    bool Drain(D3D12Presenter& self, const char* why);
    HRESULT ApplyResize(D3D12Presenter& self, UINT w, UINT h);
    void StartDebugStall();
    void Shutdown(D3D12Presenter& self);
};

// ---------------------------------------------------------------- creation

bool D3D12Presenter::Impl::Init(D3D12Presenter& self, const PresenterCreateInfo& info, std::string* err) {
    InternalCallScope internal;
    const DXGI_SWAP_CHAIN_DESC1& gd = info.game_desc;
    if (!info.device11 || !info.hwnd) {
        *err = "presenter: null device or window";
        return false;
    }
    if (gd.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "presenter: game format %d is not R8G8B8A8_UNORM", static_cast<int>(gd.Format));
        *err = buf;
        return false;
    }
    if (gd.Width == 0 || gd.Height == 0) {
        *err = "presenter: zero swap chain size";
        return false;
    }
    device11 = info.device11;
    hwnd = info.hwnd;
    width = gd.Width;
    height = gd.Height;
    config = info.config;
    mult = FgMultiplierTracker(config.fg_multiplier);
    env = info.env;
    fg_user_on = config.start_with_fg;
    panel_status = env.status;
    panel_control = env.control;
    config_path = env.config_path;
    device11->GetImmediateContext(&ctx11);
    HRESULT hr = ctx11 ? ctx11.As(&ctx4) : E_NOINTERFACE;
    if (FAILED(hr)) {
        *err = HrText("QueryInterface(ID3D11DeviceContext4)", hr);
        return false;
    }
    ctx4_of = ctx11.Get();

    // 1. The adapter of CSP's device.
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    hr = device11.As(&dxgiDevice);
    if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        *err = HrText("IDXGIDevice::GetAdapter", hr);
        return false;
    }
    DXGI_ADAPTER_DESC ad{};
    adapter->GetDesc(&ad);
    adapter.As(&adapter3);  // Windows 10 always has it; without it vram_mib is n/a
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, static_cast<int>(sizeof(name)) - 1, nullptr, nullptr);

    // 2. D3D12 device on that adapter.
    const PFN_D3D12_CREATE_DEVICE create = LoadD3D12CreateDevice(err);
    if (!create) return false;
    ComPtr<ID3D12Device> device;
    hr = create(adapter.Get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device),
                reinterpret_cast<void**>(device.GetAddressOf()));
    if (FAILED(hr) || !device) {
        *err = HrText("D3D12CreateDevice", FAILED(hr) ? hr : E_POINTER);
        return false;
    }
    ComPtr<ID3D12Device> unwrapped;
    if (SUCCEEDED(device->QueryInterface(IID_ReShadeUnwrappedObject,
                                         reinterpret_cast<void**>(unwrapped.GetAddressOf()))) &&
        unwrapped) {
        LOGW("presenter: the D3D12 device came back wrapped by ReShade; using the unwrapped device");
        device = unwrapped;
    }
    device12 = device;
    // Diagnostics for the crash hunt: who implements this device (a wrapper
    // from another mod would show up here).
    LOGI("presenter: D3D12 device vtable in %s", VtableModuleText(device12.Get()).c_str());

    // AMD path: the FidelityFX runtime creates the swap chain and the frame
    // generation context on this device. Without it (the tests) the chain is
    // a plain D3D12 chain.
    fg = info.fg;
    if (fg) {
        fg_supported = fg->Initialized();
        if (!fg_supported) state_reason = std::string("the ") + fg->DisplayName() + " runtime is not loaded";
        LOGI("fsr: frame generation runtime %s (%s)", fg_supported ? "loaded" : "not loaded", fg->DisplayName());
        if (!fg_supported && !config.proxy_without_fg) {
            *err = state_reason;
            return false;
        }
    } else {
        state_reason = "no FidelityFX runtime: the plain D3D12 path of the tests";
    }

    // 3. Direct queue.
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = device12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) {
        *err = HrText("ID3D12Device::CreateCommandQueue", hr);
        return false;
    }

    // 4. Factory of the adapter; tearing support from it.
    hr = adapter->GetParent(IID_PPV_ARGS(&factory_native));
    if (FAILED(hr)) {
        *err = HrText("IDXGIAdapter::GetParent(IDXGIFactory4)", hr);
        return false;
    }
    factory = factory_native;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory_native.As(&factory5))) {
        BOOL allow = FALSE;
        tearing = SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))) &&
                  allow;
    }
    chain_flags = tearing ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;
    // M1 pacing: a game that paces on its waitable object gets one from the
    // D3D12 chain too. AMD's frame generation chain always has one: its
    // documentation asks the application to pace on it so that the CPU does
    // not run ahead of the GPU.
    if (fg || (gd.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
        chain_flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    // 5. The D3D12 chain on the game window.
    DXGI_SWAP_CHAIN_DESC1 cd{};
    cd.Width = width;
    cd.Height = height;
    cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cd.SampleDesc.Count = 1;
    cd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    cd.BufferCount = kBuffers;
    cd.Scaling = DXGI_SCALING_STRETCH;
    cd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    cd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    cd.Flags = chain_flags;
    // Another mod (OptiScaler) sits above this mod's hooks in the factory's vtable and wraps every swap chain
    // it sees as the game's own: overlay, AMD flip meter, command list proxies. This chain is internal, so
    // for its creation the factory runs this mod's functions only (factory_isolate in ac-fsrfg.ini).
    std::unique_ptr<FactoryHookIsolation> isolation(new FactoryHookIsolation(config.factory_isolate));
    if (fg) {
        // AMD's swap chain replacement: the SDK creates the DXGI chain and
        // wraps it; the bridge presents on it as on any IDXGISwapChain4.
        std::string chainErr;
        IDXGISwapChain4* created = nullptr;
        if (!fg->CreateSwapChain(queue.Get(), factory.Get(), hwnd, cd, &created, &chainErr)) {
            *err = std::string(fg->DisplayName()) + ": " + chainErr;
            return false;
        }
        self.chain_.Attach(created);
        chain_from_ffx = true;
    } else {
        ComPtr<IDXGISwapChain1> chain1;
        hr = factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &cd, nullptr, nullptr, &chain1);
        if (SUCCEEDED(hr)) hr = chain1 ? chain1.As(&self.chain_) : E_POINTER;
        if (FAILED(hr)) {
            *err = HrText("D3D12 CreateSwapChainForHwnd", hr);
            return false;
        }
    }
    isolation.reset();
    if (chain_flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        hr = self.chain_->SetMaximumFrameLatency(latency);
        if (FAILED(hr))
            LOGW("presenter: SetMaximumFrameLatency(%u) failed: 0x%08lX", latency, static_cast<unsigned long>(hr));
        latency_waitable = self.chain_->GetFrameLatencyWaitableObject();
        if (!latency_waitable) {
            *err = "D3D12 chain: GetFrameLatencyWaitableObject returned NULL";
            return false;
        }
        // DXGI creates the object with a count of L, which pays for the game's
        // wait before its first frame. The game's waits are served by the
        // bridge's own semaphore, so take that count here; otherwise every later
        // post-Present wait lets one frame more through than the game's own
        // chain would (one refresh of extra latency with VSync).
        WaitForSingleObject(latency_waitable, 0);
    }

    // 6. DXGI must not touch the game window or react to Alt+Enter.
    hr = factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(hr)) LOGW("presenter: MakeWindowAssociation failed: 0x%08lX", static_cast<unsigned long>(hr));

    // 7. Fences, shared back buffer, command recording, timers, watchdog.
    fences = FencePair::Create(device12.Get(), device11.Get(), err);
    if (!fences) return false;
    // M3: capture slots on the native device pair, and the coordinator that
    // NgxHook reports CSP's evaluates to (spec 6.4, 6.5).
    slots = CaptureSlots::Create(device11.Get(), device12.Get(), err);
    if (!slots) return false;
    {
        CaptureCoordinator::Deps deps;
        deps.device11 = device11.Get();
        deps.slots = slots.get();
        deps.fences = fences.get();
        deps.camera = env.camera ? env.camera : &CameraChannel::Get();
        deps.onFirstEvaluate = [this] { OnFirstEvaluate(); };
        if (env.triple_diag) {
            triple_diag = std::make_unique<TripleDiagLog>([](const std::string& line) { LOGI("%s", line.c_str()); });
            deps.tripleDiag = triple_diag.get();
            LOGI("triple-diag: on ([debug] triple_diag=1 and video.ini [CAMERA] MODE=TRIPLE): frame generation stays "
                 "off; from the first DLSS evaluate, %u frames of CSP's DLSS evaluates are logged, in up to %u such "
                 "windows in all: a DLSS feature created later starts the next",
                 kTripleDiagFrames, kTripleDiagWindows);
        }
        coordinator = std::make_unique<CaptureCoordinator>(deps);
    }
    if (env.triple_fg)
        LOGI("triple-fg: on ([experimental] triple_fg=1 and video.ini [CAMERA] MODE=TRIPLE): frame generation runs in "
             "the single view and in the triple view of flat, symmetric screens; an angled or asymmetric layout keeps it "
             "off (experimental)");
    if (!CreateSharedTexture(width, height, err)) return false;
    if (!FetchBuffers(self, err)) return false;
    for (UINT i = 0; i < kBuffers; ++i) {
        hr = device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i]));
        if (SUCCEEDED(hr))
            hr = device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[i].Get(), nullptr,
                                             IID_PPV_ARGS(&list[i]));
        if (SUCCEEDED(hr)) hr = list[i]->Close();
        if (FAILED(hr)) {
            *err = HrText("command allocator/list creation", hr);
            return false;
        }
    }
    if (!timer11.Init(device11.Get())) LOGW("presenter: D3D11 GPU timing unavailable");
    timer12 = std::make_unique<GpuTimer12>();
    if (!timer12->Init(device12.Get(), queue.Get(), kBuffers)) LOGW("presenter: D3D12 GPU timing unavailable");

    wchar_t envText[32] = {};
    const DWORD envLen = GetEnvironmentVariableW(kDebugStallEnv, envText, static_cast<DWORD>(std::size(envText)));
    if (envLen > 0 && envLen < std::size(envText)) {
        const unsigned long ms = std::wcstoul(envText, nullptr, 10);
        if (ms > 0) {
            debug_stall_ms = static_cast<DWORD>(std::min<unsigned long>(ms, kDebugStallMaxMs));
            debug_cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!debug_cancel || FAILED(device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&debug_fence)))) {
                LOGW("presenter: ACFSRFG_DEBUG_STALL_MS set but the debug fence could not be created");
                debug_stall_ms = 0;
            } else {
                LOGW("presenter: ACFSRFG_DEBUG_STALL_MS=%lu: the D3D12 queue will stall on frame %llu",
                     static_cast<unsigned long>(debug_stall_ms), static_cast<unsigned long long>(kDebugStallFrame));
            }
        }
    }

    watchdog = std::make_unique<StallWatchdog>(fences.get(), device12.Get());
    watchdog->Start();

    if (fg) fg->LogLoadedModules();
    stats_start = GetTickCount64();

    gpu_name = name;
    if (!fg_supported) gate_reason = "not supported on this adapter";
    LOGI("presenter created: %s (LUID %08lX:%08lX), D3D12 chain %ux%u, %u buffers, flags 0x%X, tearing %s, "
         "frame-latency object %s, hwnd %p, %s",
         name, static_cast<unsigned long>(ad.AdapterLuid.HighPart), static_cast<unsigned long>(ad.AdapterLuid.LowPart),
         width, height, kBuffers, chain_flags, tearing ? "yes" : "no", latency_waitable ? "yes" : "no",
         static_cast<void*>(hwnd), fg ? "AMD frame generation chain" : "plain chain (no frame generation)");
    RunDetourInventory("created", self.chain_.Get(), false);
    uint64_t vramUsage = 0;
    uint64_t vramBudget = 0;
    std::string vramErr;
    if (QueryVramMiB(adapter3.Get(), &vramUsage, &vramBudget, &vramErr)) {
        LOGI("presenter: VRAM (local) budget %llu MiB, usage %llu MiB", static_cast<unsigned long long>(vramBudget),
             static_cast<unsigned long long>(vramUsage));
    } else {
        LOGI("presenter: VRAM unknown: %s", vramErr.c_str());
    }
    // Spec 7 step 1 for the first frame: it starts at the end of creation.
    StartFrame();
    // Spec 6.9: a request written before this presenter existed is the
    // baseline, never applied.
    if (panel_control) {
        control_seq = panel_control->Seq();
        ControlLayout c{};
        if (panel_control->Read(&c) == PanelControlChannel::ReadResult::Ok) {
            control_seq = c.seq;
            control_applied = c.requestCounter;
        }
    }
    PublishStatus();
    // Last: from here on CSP's evaluates reach this presenter.
    AttachNgx();
    return true;
}

// Spec 7 step 1: the next frame. (The Streamline original took a frame token
// and slept on Reflex here; AMD's API has neither.)
void D3D12Presenter::Impl::StartFrame() { ++frame_index; }

// Spec 7 step 2, from the render thread: the first qualifying evaluate of the
// frame ends the simulation and starts the render submission.
void D3D12Presenter::Impl::OnFirstEvaluate() {
    // Nothing to mark: AMD's API has no latency markers.
}

// NgxHook is installed once per process; every presenter attaches its
// coordinator as the last step of its creation.
void D3D12Presenter::Impl::AttachNgx() {
    if (!env.install_ngx_hook || !coordinator) return;
    if (!g_ngx_installed.exchange(true)) {
        std::string e;
        if (!NgxHook::Get().Install(coordinator.get(), &e))
            LOGW("NGX hook: installation failed: %s; FSR FG gets no captures", e.c_str());
    }
    NgxHook::Get().SetSink(coordinator.get());
    ngx_attached = true;
    ProcessNgx();
}

// Start of every PresentFrame: finish a rescan a DLL load deferred, and log
// the hooked modules whenever their number changes.
void D3D12Presenter::Impl::ProcessNgx() {
    NgxHook::Get().ProcessPendingRescan();
    const uint32_t n = NgxHook::Get().HookedModules();
    // CSP delivers depth and motion vectors only through an NGX provider
    // (OptiScaler's WINMM.dll / _nvngx.dll in the game folder). With none
    // hooked a while after the first frame, say so once, with the cause.
    if (n > 0) {
        ngx_frames_without_provider = 0;
    } else if (!ngx_missing_logged && ++ngx_frames_without_provider >= 600) {
        ngx_missing_logged = true;
        LOGW("NGX hook: no NGX provider found in this process, so frame generation gets no depth or motion vectors. "
             "CSP needs OptiScaler's DLSS provider: check that OptiScaler (WINMM.dll plus its OptiScaler folder) is "
             "installed in the game folder and that DLSS is selected in CSP's graphics settings");
    }
    if (n == ngx_modules_logged) return;
    ngx_modules_logged = n;
    LOGI("NGX hook: installed on %u module(s): %s", n, NgxModuleNames().c_str());
}

// Spec 6.9: the hotkey toggles FSR FG on the present thread, only while the
// game window has the focus.
void D3D12Presenter::Impl::PollHotkey() {
    const HWND foreground = GetForegroundWindow();
    const bool focused = foreground && (foreground == hwnd || GetAncestor(foreground, GA_ROOT) == GetAncestor(hwnd, GA_ROOT));
    bool chord = false;
    if (focused) {
        const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        const Hotkey& hk = config.hotkey;
        chord = HotkeyChordDown(hk, down(static_cast<int>(hk.vk)), down(VK_CONTROL), down(VK_SHIFT), down(VK_MENU));
    }
    if (!hotkey_edge.Pressed(chord)) return;
    SetUserOn(!fg_user_on, "hotkey");
}

// The user's FSR FG switch, from the hotkey or the panel (spec 6.9, 8): one
// state, the same reset rules.
void D3D12Presenter::Impl::SetUserOn(bool on, const char* source) {
    fg_user_on = on;
    user_source = source;
    prev_had_inputs = false;  // spec 8: the next FSR FG frame has reset
    state_failure.clear();   // spec 9: a failure status is retried after a toggle
    failure_retry.Reset();
    LOGI("fg: %s -> %s", source, on ? "on" : "off");
}

// Spec 6.9: the Lua app's request, if there is a new one. Nothing but one
// load and compare while the app writes nothing.
void D3D12Presenter::Impl::PollPanel(D3D12Presenter& self) {
    const uint32_t seq = panel_control->Seq();
    if (seq == control_seq) return;
    ControlLayout c{};
    const PanelControlChannel::ReadResult r = panel_control->Read(&c);
    if (r == PanelControlChannel::ReadResult::Torn) return;  // the app is writing: next frame
    control_seq = r == PanelControlChannel::ReadResult::Ok ? c.seq : seq;
    if (r != PanelControlChannel::ReadResult::Ok) return;
    PanelSettings current;
    current.fgUserOn = fg_user_on;
    current.flipHandedness = config.camera_flip_handedness;
    current.negateSide = config.camera_negate_side;
    current.multiplier = mult.Requested();
    current.backend = config.fg_backend == FgBackendChoice::XeFg ? kPanelBackendXefg : kPanelBackendFsr;
    const ControlDecision d = DecideControl(control_applied, ControlRequestFrom(c), current);
    if (!d.apply) return;
    control_applied = c.requestCounter;
    if (d.fgChanged) SetUserOn(d.next.fgUserOn, "panel");
    // The 2X/3X/4X buttons: SetFgMultiplier, applied now rather than later
    // in this frame, so that the status below shows it.
    if (d.multiplierChanged && self.SetFgMultiplier(static_cast<int>(d.next.multiplier))) ApplyPendingMultiplier();
    // The frame generation library cannot change while the game runs: fg_backend is written at once and
    // applies at the next start.
    if (d.backendChanged) {
        std::string backendErr = "no ac-fsrfg.ini path";
        const bool ok = !config_path.empty() &&
                        WriteIniKeys(config_path, "bridge", SavedBackendKeys(d.next.backend), &backendErr);
        restart_note = PanelBackendNote(d.next.backend, ok, backendErr);
        if (ok) config.fg_backend = d.next.backend == kPanelBackendXefg ? FgBackendChoice::XeFg : FgBackendChoice::Fsr;
        LOGI("panel: fg_backend %s -> %s (%s)", current.backend == kPanelBackendXefg ? "xefg" : "fsr",
             d.next.backend == kPanelBackendXefg ? "xefg" : "fsr", ok ? "saved, applies at the next start" : backendErr.c_str());
    }
    if (d.flipChanged)
        LOGI("panel: camera_flip_handedness %d -> %d", current.flipHandedness ? 1 : 0, d.next.flipHandedness ? 1 : 0);
    if (d.negateChanged)
        LOGI("panel: camera_negate_side %d -> %d", current.negateSide ? 1 : 0, d.next.negateSide ? 1 : 0);
    if (d.flipChanged || d.negateChanged) {
        config.camera_flip_handedness = d.next.flipHandedness;
        config.camera_negate_side = d.next.negateSide;
        prev_had_inputs = false;  // the next FSR FG frame has reset
    }
    if (d.save) SaveDefaults(c.requestCounter, d.next);
    PublishStatus();
}

// "Save as default": start_with_fg, the camera switches and fg_multiplier
// into ac-fsrfg.ini, key by key. They apply at the next start: restartNote.
void D3D12Presenter::Impl::SaveDefaults(uint32_t counter, const PanelSettings& settings) {
    save_counter = counter;
    std::string err = "no ac-fsrfg.ini path";
    save_ok = !config_path.empty() && WriteIniKeys(config_path, "bridge", SavedDefaultKeys(settings), &err);
    restart_note = PanelRestartNote(restart_note, true, save_ok);
    if (!save_ok) {
        LOGW("panel: Save as default failed: %s", err.c_str());
        return;
    }
    config.start_with_fg = settings.fgUserOn;
    config.fg_multiplier = settings.multiplier;
    config.fg_backend = settings.backend == kPanelBackendXefg ? FgBackendChoice::XeFg : FgBackendChoice::Fsr;
    LOGI("panel: saved start_with_fg=%d camera_flip_handedness=%d camera_negate_side=%d fg_multiplier=%u to %s",
         settings.fgUserOn ? 1 : 0, settings.flipHandedness ? 1 : 0, settings.negateSide ? 1 : 0,
         settings.multiplier, Utf8(config_path).c_str());
}

// The presenter's part of the status record; the bootstrap's part (mode,
// version, driver warning) stays as it is.
void D3D12Presenter::Impl::PublishStatus() {
    if (!panel_status) return;
    panel_published = true;
    published_mode_on = mode_on;
    published_user_on = fg_user_on;
    status_due = false;
    const std::string gate = PanelGateReason(fg_supported, stalled, gate_reason);
    const std::string reason = PanelReason(mode_on, fg_user_on, UserOffReason(user_source), gate);
    const std::string hotkey = HotkeyText(config.hotkey);
    const std::string multNote = MultiplierNote();
    const PanelNumbers& n = panel_numbers;
    panel_status->Update([&](StatusLayout& s) {
        s.bridgeState = fg && fg_supported ? kPanelFgAvailable : kPanelProxyNoFg;
        s.fgOn = mode_on ? 1u : 0u;
        s.fgUserOn = fg_user_on ? 1u : 0u;
        s.fgPaused = mode_on && n.fgPaused ? 1u : 0u;
        s.spoofLoaded = 0;  // NVIDIA-only fields of the panel layout, unused here
        s.rtx30 = 0;
        s.rtx40 = 0;
        s.mfgUnlockerLoaded = 0;
        s.tripleFg = env.triple_fg ? 1u : 0u;
        s.vsyncNote = vsync_note ? 1u : 0u;
        s.cameraFlipHandedness = config.camera_flip_handedness ? 1u : 0u;
        s.cameraNegateSide = config.camera_negate_side ? 1u : 0u;
        s.startWithFg = config.start_with_fg ? 1u : 0u;
        s.controlApplied = control_applied;
        s.saveCounter = save_counter;
        s.saveOk = save_ok ? 1u : 0u;
        s.baseFps = n.baseFps;
        s.presentedFps = n.presentedFps;
        s.bridgeGpuMs = n.bridgeGpuMs;
        s.vramUsageMib = n.vramUsageMib;
        s.vramBudgetMib = n.vramBudgetMib;
        s.capturesPerSec = n.capturesPerSec;
        s.cameraFreshPerSec = n.cameraFreshPerSec;
        s.taggedPerSec = n.taggedPerSec;
        CopyText(s.reason, reason);
        CopyText(s.stateReason, fg_supported ? std::string() : state_reason);
        CopyText(s.gpuName, gpu_name);
        CopyText(s.hotkey, hotkey);
        s.fgBackendActive = !fg ? kPanelBackendNone
                                : (std::strcmp(fg->Name(), "xefg") == 0 ? kPanelBackendXefg : kPanelBackendFsr);
        s.fgBackendChosen = config.fg_backend == FgBackendChoice::XeFg ? kPanelBackendXefg : kPanelBackendFsr;
        s.fgMultRequested = mult.Requested();
        s.fgMultUsed = UsedMultiplier();
        s.fgMultMax = PanelMultiplierMax(mult.MaxKnown(), mult.FramesMax());
        CopyText(s.fgMultNote, multNote);
        CopyText(s.vramNote, vram_note);
        CopyText(s.restartNote, restart_note);
        CopyText(s.autoFixNote, autofix_note);
    });
}

// Spec 6.3 "Final Release": every later chain passes through.
void D3D12Presenter::Impl::PublishReleased() {
    if (!panel_status || !panel_published) return;
    panel_status->Update([](StatusLayout& s) {
        s.bridgeState = kPanelPassThrough;
        s.fgOn = 0;
        s.fgPaused = 0;
        s.baseFps = s.presentedFps = 0;
        s.bridgeGpuMs = -1;
        s.capturesPerSec = s.cameraFreshPerSec = s.taggedPerSec = 0;
        CopyText(s.reason, kReleasedReason);
        CopyText(s.stateReason, kReleasedReason);
    });
}

void D3D12Presenter::Impl::RunDetourInventory(const char* when, IDXGISwapChain4* chain, bool restore) {
    LOGI("detour: [%s] vtable owners: device %s, queue %s, command list %s, allocator %s, swap chain %s", when,
         VtableModuleText(device12.Get()).c_str(), VtableModuleText(queue.Get()).c_str(),
         VtableModuleText(list[0].Get()).c_str(), VtableModuleText(alloc[0].Get()).c_str(),
         chain ? VtableModuleText(chain).c_str() : "-");
    int restored = 0;
    restored += LogVtableDetours("ID3D12Device", device12.Get(), 44, restore);
    restored += LogVtableDetours("ID3D12CommandQueue", queue.Get(), 19, restore);
    restored += LogVtableDetours("ID3D12GraphicsCommandList", list[0].Get(), 60, restore);
    if (chain) restored += LogVtableDetours("IDXGISwapChain", chain, 18, restore);
    LOGI("detour: [%s] done%s", when, restore ? (restored ? " (some detours undone)" : " (none undone)") : "");
}

// fg_synthetic_inputs: empty depth (R32_FLOAT) and motion vector (R16G16_FLOAT) textures of the render size.
bool D3D12Presenter::Impl::EnsureSyntheticInputs(UINT w, UINT h) {
    if (synth_depth && synth_mvec && synth_w == w && synth_h == h) return true;
    auto make = [&](DXGI_FORMAT fmt) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        ComPtr<ID3D12Resource> r;
        if (FAILED(device12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, IID_PPV_ARGS(&r))))
            r.Reset();
        return r;
    };
    synth_depth = make(DXGI_FORMAT_R32_FLOAT);
    synth_mvec = make(DXGI_FORMAT_R16G16_FLOAT);
    synth_w = w;
    synth_h = h;
    return synth_depth && synth_mvec;
}

// Spec 7 step 5.4 plus the video memory guard (6.11).
D3D12Presenter::Impl::FrameDecision D3D12Presenter::Impl::Decide(const FrameCapture& cap) {
    FrameDecision d;
    FgGateInputs g;
    g.tripleDiag = env.triple_diag;
    g.tripleFg = env.triple_fg;
    g.userOn = fg_user_on;
    g.userSource = user_source;
    g.supported = fg_supported;
    if (!state_failure.empty() && failure_retry.Due(GetTickCount64())) {
        // Spec 9: a failure is also retried by itself, not only after a
        // toggle or a resize (FgFailureRetry).
        LOGI("fg: FSR FG is retried by itself (attempt %u) after: %s", failure_retry.Attempt(), state_failure.c_str());
        state_failure.clear();
        prev_had_inputs = false;  // spec 8: the next FSR FG frame has reset
    }
    g.stateFailure = state_failure;
    g.stalled = stalled;
    g.windowMinimized = IsIconic(hwnd) != FALSE;
    g.aspectRefusal = RuntimeAspectRefusal(env.allow_stretching, cap.outWidth, cap.outHeight, width, height);
    g.captured = cap.captured;
    g.captureReason = cap.reason;
    g.forcedOff = cap.forcedOff;
    g.mvScaleMissing = cap.mvScaleMissing;
    g.cameraOk = cap.cameraResult == CameraChannel::ReadResult::Ok;
    g.cameraReason = CameraReadResultText(cap.cameraResult);
    g.cameraFresh = cap.cameraFresh;
    g.cameraFlags = g.cameraOk ? cap.camera.flags : 0;
    // Experimental triple-screen frame generation: the view the camera shows,
    // once per change.
    if (env.triple_fg && g.cameraOk) {
        const uint32_t view = g.cameraFlags & (kCamTriple | kCamTripleFlat | kCamTripleLayout);
        if (view != triple_view_logged) {
            triple_view_logged = view;
            const char* what = (view & kCamTripleFlat)     ? "the triple view of flat, symmetric screens: one camera for the whole frame"
                               : (view & kCamTripleLayout) ? "the triple view of an angled or asymmetric layout: frame generation stays off"
                               : (view & kCamTriple)       ? "a single view (the whole window is one view)"
                                                           : "no triple-screen view";
            LOGI("triple-fg: the camera shows %s (vertical FOV %.2f)", what, cap.camera.fovVDeg);
        }
    }
    if (cap.captured && g.cameraOk) {
        CameraLayout cur = cap.camera;
        CameraLayout prev = prev_camera;
        const uint32_t rw = cap.params.renderW;
        const uint32_t rh = cap.params.renderH;
        // The projection's aspect (the camera's render size) and the MV
        // scale's reference (the subrect) must agree; the subrect wins.
        if (AspectMismatch(cur.renderW, cur.renderH, rw, rh)) {
            if (!logged_aspect) {
                logged_aspect = true;
                LOGW("camera: render size %.0fx%.0f and the DLSS subrect %ux%u differ in aspect by more than 0.5%%; "
                     "the subrect is used for both (logged once)",
                     cur.renderW, cur.renderH, rw, rh);
            }
            cur.renderW = prev.renderW = static_cast<float>(rw);
            cur.renderH = prev.renderH = static_cast<float>(rh);
        }
        // An origin re-base between N-1 and N must not look like motion.
        const bool originChanged =
            have_prev_camera && std::memcmp(prev_camera.originShift, cur.originShift, sizeof(cur.originShift)) != 0;
        if (originChanged)
            LOGD("camera: origin shift changed (%.3f, %.3f, %.3f) -> (%.3f, %.3f, %.3f); reset", prev.originShift[0],
                 prev.originShift[1], prev.originShift[2], cur.originShift[0], cur.originShift[1], cur.originShift[2]);
        ConstantsInput in;
        in.cur = &cur;
        in.prev = have_prev_camera ? &prev : nullptr;
        in.capture = cap.params;
        in.prevFrameHadInputs = prev_had_inputs && !originChanged;
        in.options.flipHandedness = config.camera_flip_handedness;
        in.options.negateSide = config.camera_negate_side;
        in.options.jitterSign = config.fsr_jitter_sign;
        in.options.flipMotionVectors = config.fsr_flip_mv;
        g.constantsOk = BuildFrameParams(in, &d.params, &g.constantsWhy);
        if (g.constantsOk && !logged_constants) {
            logged_constants = true;
            LOGI("fsr: frame inputs: %s", FormatParamsForLog(d.params).c_str());
        }
    }
    if (config.fg_synthetic_inputs == 2 || (config.fg_synthetic_inputs == 1 && !cap.captured)) {
        // Bisection mode: no DLSS evaluate (no OptiScaler) and no camera needed.
        g.captured = true;
        g.captureReason.clear();
        g.forcedOff = false;
        g.mvScaleMissing = false;
        g.cameraOk = true;
        g.cameraFresh = true;
        g.cameraFlags = 0;
        g.constantsOk = true;
        FfxFrameParams& sp = d.params;
        sp = FfxFrameParams();
        sp.cameraPos[1] = 1.0f;
        sp.cameraUp[1] = 1.0f;
        sp.cameraRight[0] = 1.0f;
        sp.cameraFwd[2] = 1.0f;
        sp.cameraNear = 0.1f;
        sp.cameraFar = 20000.0f;
        sp.cameraFovY = 0.9425f;
        sp.renderW = width * 3 / 4;
        sp.renderH = height * 3 / 4;
        sp.mvScaleX = -static_cast<float>(sp.renderW);
        sp.mvScaleY = -static_cast<float>(sp.renderH);
        d.synthetic = true;
        if (!logged_synthetic) {
            logged_synthetic = true;
            LOGW("fg: fg_synthetic_inputs=%d: frame generation runs on empty depth and motion vectors (bisection mode; "
                 "the picture is not right)",
                 config.fg_synthetic_inputs);
        }
    }
    FgGateResult gate = DecideFg(g);
    if (gate.on) {
        // Spec 6.8 and 6.11: Streamline's maximum before the first eOn and
        // after a new request, then the video memory for the wanted
        // multiplier whenever it changes.
        QueryFramesMax();
        const unsigned wanted = mult.Wanted();
        if (vram_guard.CheckDue(frame_index, wanted)) RunVramCheck(wanted);
        if (!vram_guard.Passed()) {
            g.vramRefusal = vram_guard.Refusal();
            gate = DecideFg(g);
        }
    }
    d.fg = gate.on;
    d.tag = ShouldTag(g, gate, config.tag_without_fg);
    d.reason = gate.reason;
    d.perFrame = gate.perFrame;
    d.tagPathReason = TagPathReason(g, gate, config.tag_without_fg);
    return d;
}

// Spec 6.11: the estimate for the current sizes and the wanted multiplier
// against the free budget; when it does not fit and the multiplier is above
// 2X, the 2X estimate too (DecideVramMultiplier). Only the growth over what
// FSR FG already holds has to fit (DecideVram). A failed estimate checks the
// headroom only (review findings SL-6 and F2). The checks are logged at INFO
// when the outcome changes and at DEBUG otherwise, so a lasting refusal is
// not logged every 60 frames. A number as fg_vram_headroom_mib that keeps
// FSR FG off where auto, with the same estimates, budget and usage, would run
// it (DecideVramHeadroom) is switched to auto at once: the number's checks
// are logged at INFO, then SwitchHeadroomToAuto, then auto's checks, whose
// decision the guard records.
void D3D12Presenter::Impl::RunVramCheck(unsigned wanted) {
    std::string why;
    uint64_t usage = 0;
    uint64_t budget = 0;
    const bool budgetKnown = QueryVramBytes(adapter3.Get(), &usage, &budget, &why);
    struct Checked {
        unsigned multiplier = 2;
        bool autoHeadroom = false;  // in.headroomMib is AutoVramHeadroomMib of the budget
        VramInputs in;
        VramCheck check;
    };
    const unsigned autoMib = AutoVramHeadroomMib(budget);
    const auto checkAt = [&](unsigned m) {
        Checked c;
        c.multiplier = m;
        c.autoHeadroom = config.fg_vram_headroom_auto;
        c.in.headroomMib = VramHeadroomMib(c.autoHeadroom, config.fg_vram_headroom_mib, budget);
        c.in.budgetKnown = budgetKnown;
        c.in.budgetBytes = budget;
        c.in.usageBytes = usage;
        c.in.heldBytes = held_estimate;
        // The frame generation context's video memory from AMD's query, for
        // the display size and the flags the context would be created with.
        uint64_t estimate = 0;
        std::string queryErr;
        FfxContextKey key;
        key.displayW = width;
        key.displayH = height;
        key.createFlags = last_create_flags;
        c.in.estimateOk = fg && fg->QueryMemory(device12.Get(), key, &estimate, &queryErr);
        const unsigned slot = m < 5 ? m : 4;
        vram_estimate_ok[slot] = c.in.estimateOk;
        if (c.in.estimateOk) {
            c.in.estimateBytes = estimate;
            vram_estimate[slot] = estimate;
        } else if (!logged_no_estimate) {
            logged_no_estimate = true;
            LOGW("fg: no frame generation video memory estimate (%s); the video memory check uses the headroom only "
                 "(logged once)",
                 queryErr.c_str());
        }
        c.check = DecideVram(c.in);
        return c;
    };
    // The same estimates, budget and usage with auto's headroom.
    const auto withAuto = [&](Checked c) {
        c.autoHeadroom = true;
        c.in.headroomMib = autoMib;
        c.check = DecideVram(c.in);
        return c;
    };
    const auto logCheck = [&](const Checked& c, LogLevel level) {
        char estimate[32] = "n/a";
        if (c.in.estimateOk)
            std::snprintf(estimate, sizeof(estimate), "%llu MiB",
                          static_cast<unsigned long long>(c.in.estimateBytes / (1024 * 1024)));
        if (!budgetKnown) {
            LogWrite(level, "fg: video memory check skipped (%s); FSR FG estimate %s at %uX", why.c_str(), estimate,
                     c.multiplier);
            return;
        }
        char held[48] = "";
        if (c.in.heldBytes)
            std::snprintf(held, sizeof(held), " (%llu MiB already held)",
                          static_cast<unsigned long long>(c.in.heldBytes / (1024 * 1024)));
        LogWrite(level,
                 "fg: video memory check at %uX: FSR FG estimate %s%s + headroom %u MiB%s, budget %llu MiB, usage "
                 "%llu MiB: %s; VSync with FSR FG %s",
                 c.multiplier, estimate, held, c.in.headroomMib, c.autoHeadroom ? " (auto)" : "",
                 static_cast<unsigned long long>(budget / (1024 * 1024)),
                 static_cast<unsigned long long>(usage / (1024 * 1024)), c.check.ok ? "ok" : c.check.reason.c_str(),
                 vsync_available ? "available" : "not available");
    };
    Checked atWanted = checkAt(wanted);
    Checked at2x;
    bool asked2x = !atWanted.check.ok && wanted > 2;
    if (asked2x) at2x = checkAt(2);
    VramMultiplierDecision d =
        DecideVramMultiplier(wanted, atWanted.check, asked2x ? &at2x.check : nullptr, atWanted.autoHeadroom);
    if (!atWanted.autoHeadroom && !d.check.ok) {
        // Spec 6.11: would auto run FSR FG where the number keeps it off?
        // atWanted refused, so a higher wanted multiplier has its 2X check.
        const Checked autoWanted = withAuto(atWanted);
        const bool auto2x = asked2x && !autoWanted.check.ok;
        const Checked autoAt2x = auto2x ? withAuto(at2x) : Checked{};
        const VramMultiplierDecision withAutoDecision =
            DecideVramMultiplier(wanted, autoWanted.check, auto2x ? &autoAt2x.check : nullptr, true);
        if (DecideVramHeadroom(false, d, withAutoDecision) == VramHeadroomAction::SwitchToAuto) {
            logCheck(atWanted, LogLevel::Info);
            if (asked2x) logCheck(at2x, LogLevel::Info);
            SwitchHeadroomToAuto();
            atWanted = autoWanted;
            at2x = autoAt2x;
            asked2x = auto2x;
            d = withAutoDecision;
        }
    }
    const bool changed = vram_guard.Record(frame_index, d.check, wanted, d.multiplier, d.tight);
    vram_fallback = d.fallback;
    if (changed || vram_note != d.note) status_due = true;  // the panel shows the note at once
    vram_note = d.note;
    const LogLevel level = changed ? LogLevel::Info : LogLevel::Debug;
    logCheck(atWanted, level);
    if (asked2x) logCheck(at2x, level);
    if (!d.fallback.empty()) LogWrite(level, "fg: %s", d.fallback.c_str());
    // fg_vram_headroom_mib=auto: FSR FG on although 2X falls a little short.
    if (d.tight) LogWrite(level, "fg: %s", d.note.c_str());
}

// Spec 6.11: a number as fg_vram_headroom_mib kept FSR FG off where auto
// runs it. The session uses auto from now on, auto is written into
// ac-fsrfg.ini key by key (every line of the key in [bridge]), and the
// panel's autoFixNote says so; a failed save still leaves auto for the
// session. Once per session: afterwards the config says auto (and only one
// presenter per process runs Streamline, spec 6.3 "Final Release").
void D3D12Presenter::Impl::SwitchHeadroomToAuto() {
    const unsigned number = config.fg_vram_headroom_mib;
    config.fg_vram_headroom_auto = true;
    config.fg_vram_headroom_mib = 0;  // as ParseConfig leaves it for auto
    std::string err = "no ac-fsrfg.ini path";
    const bool saved =
        !config_path.empty() && WriteIniKeys(config_path, "bridge", {{"fg_vram_headroom_mib", "auto"}}, &err);
    const std::string line = VramHeadroomSwitchLog(number, saved, err);
    if (saved)
        LOGI("fg: %s", line.c_str());
    else
        LOGW("fg: %s", line.c_str());
    autofix_note = VramHeadroomSwitchNote(number, saved, err);
    status_due = true;  // the panel shows the note at the end of this frame
}

// Multi frame generation (spec 6.8): the last SetFgMultiplier request, on
// the presenting thread, with the rules of a toggle.
void D3D12Presenter::Impl::ApplyPendingMultiplier() {
    const int requested = pending_multiplier.exchange(0);
    if (requested == 0) return;
    const unsigned before = mult.Requested();
    if (!mult.Request(static_cast<unsigned>(requested))) return;
    LOGI("fg: multiplier %uX -> %uX requested", before, mult.Requested());
    prev_had_inputs = false;  // spec 8: the next FSR FG frame has reset
    state_failure.clear();    // spec 9: a failure status is retried
    failure_retry.Reset();
    status_due = true;        // the panel shows the request at the end of this frame
}

// The backend's maximum number of generated frames per real one: 1 for AMD's
// swap chain (2X), what the library allows for XeFG (up to 3, 4X). Known once
// the swap chain exists. Answered once per request so that the multiplier
// tracker and the panel keep their usual flow.
void D3D12Presenter::Impl::QueryFramesMax() {
    if (!fg || !fg_supported || !mult.QueryDue()) return;
    const std::string note = mult.OnFramesMax(fg->MaxGeneratedFrames());
    if (!note.empty()) LOGI("fg: %s", note.c_str());
    status_due = true;  // the panel's fgMultMax, fgMultUsed and note
}

unsigned D3D12Presenter::Impl::UsedMultiplier() const {
    return UsedFgMultiplier(mult.Wanted(), vram_guard.Passed(), vram_guard.Wanted(), vram_guard.Granted());
}

std::string D3D12Presenter::Impl::MultiplierNote() const {
    const bool fellBack =
        vram_guard.Passed() && vram_guard.Wanted() == mult.Wanted() && vram_guard.Granted() < mult.Wanted();
    return FgMultiplierNote(mult.ClampNote(), fellBack ? vram_fallback : std::string());
}

// "fg: FSR FG on" / "fg: FSR FG off (<reason>)" on every mode change, and
// when a lasting off reason changes; per-frame reasons are throttled WARNs,
// and so is tagPathReason, the per-frame reason behind a lasting one that
// tag_without_fg reports (TagPathReason).
void D3D12Presenter::Impl::LogMode(bool on, const std::string& reason, bool perFrame,
                                   const std::string& tagPathReason) {
    if (on) {
        if (!mode_logged || !logged_on) LOGI("fg: %s FG on", FgName());
        mode_logged = true;
        logged_on = true;
        logged_off_reason.clear();
        return;
    }
    if (!mode_logged || logged_on || (!perFrame && reason != logged_off_reason)) {
        LOGI("fg: %s FG off (%s)", FgName(), reason.c_str());
        logged_off_reason = reason;
    }
    mode_logged = true;
    logged_on = false;
    const std::string& warn = perFrame ? reason : tagPathReason;
    if (!warn.empty() && frame_off_throttle.ShouldLog(warn, GetTickCount64()))
        LOGW("fg: frame without %s FG: %s", FgName(), warn.c_str());
}

// After every Present: presentedOn is whether frame generation was on at it.
// AMD's API reports no per-present state, so a presented frame with it on
// counts as one generated frame. Failures come from Prepare, Configure and
// the context creation in Deliver (state_failure, retried by FgFailureRetry).
void D3D12Presenter::Impl::PollState(bool presentedOn) {
    if (!fg || !fg_supported) return;
    status_clock.Frame();
    if (!presentedOn) return;
    polled_state = true;
    stats_generated += fg->GeneratedFramesLastPresent();
    if (log_first_present) {
        log_first_present = false;
        LOGI("fg: first frame generation Present (frame %u)", frame_index);
    }
    if (!logged_active) {
        logged_active = true;
        LOGI("fg: frame generation active");
        fg->LogLoadedModules();
        RunDetourInventory("frame generation active", nullptr, false);
    }
    // A minute of working presents after a failure starts its backoff over.
    failure_retry.Ok(GetTickCount64());
}

void D3D12Presenter::Impl::CountFrame(const FrameCapture& cap, bool tagged, bool fg) {
    if (cap.captured) {
        ++stats_captures;
        ++totals.captures;
    }
    if (cap.captured && cap.cameraFresh) {
        ++stats_camera_fresh;
        ++totals.camera_fresh;
    }
    if (tagged) {
        ++stats_tagged;
        ++totals.tagged;
    }
    if (fg) {
        ++stats_fg_frames;
        ++totals.fg_frames;
    }
}

// Spec 6.3 "Resizing" step 1 and spec 8: runs before ResizeBuffers,
// SetFullscreenState and ResizeTarget. The camera latch restarts; the capture
// slots are recreated lazily when the sources change.
void D3D12Presenter::Impl::BeforeChainChange(D3D12Presenter& self) {
    if (coordinator) coordinator->ResetCamera();
    have_prev_camera = false;
    prev_had_inputs = false;
    if (!fg) return;
    state_failure.clear();  // spec 9: retried after the next resize
    failure_retry.Reset();
    const bool wasOn = mode_on;
    // AMD's documentation: disable frame generation (which waits for the
    // interpolation work in flight) and destroy the context before the swap
    // chain changes. The context is tied to the display size and is created
    // again with the next frame.
    fg->DisableAndDestroyContext(self.chain_.Get());
    mode_on = false;
    mode_known = false;
    if (wasOn) LogMode(false, "swap chain change", false);
    prev_tagged = false;
}

bool D3D12Presenter::Impl::CreateSharedTexture(UINT w, UINT h, std::string* err) {
    shared12.Reset();
    shared11.Reset();
    // Created on D3D11 and opened on D3D12: the other direction failed with
    // E_INVALIDARG on the reference machine (spec 6.4).
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> tex;
    HRESULT hr = device11->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr)) {
        *err = HrText("shared back buffer CreateTexture2D", hr);
        return false;
    }
    ComPtr<IDXGIResource1> resource;
    HANDLE handle = nullptr;
    hr = tex.As(&resource);
    if (SUCCEEDED(hr))
        hr = resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                                          &handle);
    if (FAILED(hr)) {
        *err = HrText("shared back buffer CreateSharedHandle", hr);
        return false;
    }
    ComPtr<ID3D12Resource> opened;
    hr = device12->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    CloseHandle(handle);
    if (FAILED(hr)) {
        *err = HrText("shared back buffer OpenSharedHandle", hr);
        return false;
    }
    shared11 = tex;
    shared12 = opened;
    return true;
}

bool D3D12Presenter::Impl::FetchBuffers(D3D12Presenter& self, std::string* err) {
    for (UINT i = 0; i < kBuffers; ++i) {
        back[i].Reset();
        const HRESULT hr = self.chain_->GetBuffer(i, IID_PPV_ARGS(&back[i]));
        if (FAILED(hr)) {
            *err = HrText("D3D12 chain GetBuffer", hr);
            return false;
        }
    }
    return true;
}

ID3D11DeviceContext4* D3D12Presenter::Impl::Ctx4For(ID3D11DeviceContext* ctx) {
    if (ctx != ctx4_of) {
        ComPtr<ID3D11DeviceContext4> c4;
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&c4)))) return nullptr;
        ctx4 = c4;
        ctx4_of = ctx;
    }
    return ctx4.Get();
}

std::unique_ptr<D3D12Presenter> D3D12Presenter::Create(const PresenterCreateInfo& info, std::string* error) {
    std::string err;
    try {
        std::unique_ptr<D3D12Presenter> presenter(new D3D12Presenter());
        presenter->impl_ = std::make_unique<Impl>();
        if (presenter->impl_->Init(*presenter, info, &err)) return presenter;
        // The destructor releases whatever Init created.
    } catch (const std::exception& e) {
        err = std::string("presenter: exception: ") + e.what();
    } catch (...) {
        err = "presenter: unknown exception";
    }
    if (err.empty()) err = "presenter: creation failed";
    LOGE("%s", err.c_str());
    if (error) {
        try {
            *error = err;
        } catch (...) {
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------- frames

HRESULT D3D12Presenter::PresentFrame(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, UINT cspSync, UINT cspFlags) {
    try {
        if (!impl_) return E_FAIL;
        const bool trace = g_trace_frames.load() > 0;
        if (trace) LOGD("trace: present enter (%d traced frames left)", g_trace_frames.load());
        const HRESULT hr = impl_->PresentFrame(*this, ctx, source, cspSync, cspFlags);
        if (trace) {
            LOGD("trace: present exit 0x%08lX", static_cast<unsigned long>(hr));
            g_trace_frames.fetch_sub(1);
        }
        return hr;
    } catch (...) {
        LOGE("presenter: unexpected exception in PresentFrame");
        return E_FAIL;
    }
}

HRESULT D3D12Presenter::Impl::PresentFrame(D3D12Presenter& self, ID3D11DeviceContext* ctx, ID3D11Texture2D* source,
                                           UINT cspSync, UINT cspFlags) {
    if (ngx_attached) ProcessNgx();
    if (self.stopped_) {
        // The diagnostics' window still ends (review finding B-4).
        if (triple_diag) triple_diag->EndFrame(width, height);
        return stop_error;
    }
    if (!ctx) return E_INVALIDARG;
    if (panel_control) PollPanel(self);
    ++stats_presents;
    const int64_t start = QpcNow();
    if (last_frame_qpc) max_frame_ms = std::max(max_frame_ms, QpcMs(start - last_frame_qpc));
    last_frame_qpc = start;
    const HRESULT hr = Deliver(self, ctx, source, cspSync, cspFlags);
    max_present_ms = std::max(max_present_ms, QpcMs(QpcNow() - start));
    MaybeLogStats(ctx);
    // Spec 6.9: the status once per second, and at once when the mode or the
    // user's switch changed (the hotkey, a stall, a resize, a menu).
    if (panel_status && (status_due || mode_on != published_mode_on || fg_user_on != published_user_on))
        PublishStatus();
    return hr;
}

HRESULT D3D12Presenter::Impl::Deliver(D3D12Presenter& self, ID3D11DeviceContext* ctx, ID3D11Texture2D* source,
                                      UINT cspSync, UINT cspFlags) {
    // M3: this Present ends the bridge frame; its capture pairs with it.
    FrameCapture cap;
    if (coordinator) cap = coordinator->EndFrame();
    if (triple_diag) triple_diag->EndFrame(width, height);
    if (cap.evaluates > 1) {
        ++stats_double;
        ++totals.double_evaluates;
    }
    // Diagnostics (GitHub issue 10): a Present with no DLSS evaluate at all
    // since the previous one, counted or ignored.
    if (cap.allEvaluates == 0) ++stats_no_evaluate;
    if (cap.captured) {
        last_mvec_w = cap.mvecWidth;
        last_mvec_h = cap.mvecHeight;
        last_mvec_format = cap.mvecFormat;
    }
    if (fg) PollHotkey();
    ApplyPendingMultiplier();
    // A frame that is not delivered breaks the history (spec 6.7 reset).
    struct NotDelivered {
        Impl& impl;
        bool delivered = false;
        ~NotDelivered() {
            if (delivered) return;
            impl.prev_had_inputs = false;
            impl.have_prev_camera = false;
        }
    } history{*this};

    // Stall handling first (spec 6.4 "Stalled mode").
    if (watchdog->DeviceRemoved() || device12->GetDeviceRemovedReason() != S_OK) {
        Stop(self, DXGI_ERROR_DEVICE_REMOVED, "the D3D12 device was removed");
        return stop_error;
    }
    if (watchdog->TakeStallPending() && !stalled) EnterStall("the watchdog saw no D3D12 progress for 500 ms");
    if (stalled && !TryLeaveStall(self)) {
        ++stats_skipped;
        return self.stopped_ ? stop_error : S_OK;
    }
    if (resize_pending) {
        const HRESULT hr = ApplyResize(self, pending_w, pending_h);
        if (FAILED(hr)) return self.stopped_ ? stop_error : hr;
    }

    ID3D11DeviceContext4* c4 = Ctx4For(ctx);
    if (!c4) return E_NOINTERFACE;

    // D3D11 side: the previous D3D12 copy must be done with the shared texture.
    if (prev_value) {
        c4->Wait(fences->Shared11(), prev_value);
        uint64_t pending = fences->pending_wait.load();
        while (pending < prev_value && !fences->pending_wait.compare_exchange_weak(pending, prev_value)) {
        }
    }
    if (SourceMatches(source)) {
        timer11.Begin(ctx);
        D3D11_TEXTURE2D_DESC srcDesc{};
        source->GetDesc(&srcDesc);
        if (srcDesc.SampleDesc.Count > 1) {
            // MSAA ([experimental] msaa=1): the game's buffer 0 is multisampled; the resolve writes the shared texture.
            if (!logged_resolve) {
                logged_resolve = true;
                LOGI("msaa: resolving the game's %ux multisampled buffer into the shared texture on every Present",
                     srcDesc.SampleDesc.Count);
            }
            ctx->ResolveSubresource(shared11.Get(), 0, source, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
        } else {
            ctx->CopyResource(shared11.Get(), source);
        }
        timer11.End(ctx);
    } else {
        ++stats_uncopied;
    }
    const uint64_t v = fences->Next();
    c4->Signal(fences->Shared11(), v);
    last11 = v;
    ctx->Flush();  // the D3D12 queue waits for v, so it must reach the GPU now

    // D3D12 side.
    ++frames;
    if (debug_stall_ms && frames == kDebugStallFrame) StartDebugStall();
    // v also covers this frame's capture: its copy into the slot ran earlier
    // on the same immediate context, so nothing on the queue reads the slot
    // before that copy is done (review finding F1).
    HRESULT hr = queue->Wait(fences->Shared12(), v);
    if (FAILED(hr)) LOGW("presenter: queue Wait failed: 0x%08lX", static_cast<unsigned long>(hr));
    const UINT idx = self.chain_->GetCurrentBackBufferIndex();
    if (idx >= kBuffers) {
        LOGE("presenter: unexpected back buffer index %u", idx);
        return E_FAIL;
    }
    if (!fences->CpuWaitProgress(buffer_value[idx], kCpuWaitMs)) {
        EnterStall("a D3D12 back buffer was still in use after 500 ms");
        ++stats_skipped;
        return S_OK;
    }
    if (timer12_pending[idx]) {
        double ms = 0;
        if (timer12->Read(idx, &ms)) {
            sum12 += ms;
            ++n12;
        }
        timer12_pending[idx] = false;
    }

    ID3D12GraphicsCommandList* cl = list[idx].Get();
    hr = alloc[idx]->Reset();
    if (SUCCEEDED(hr)) hr = cl->Reset(alloc[idx].Get(), nullptr);
    if (FAILED(hr)) {
        LOGE("presenter: command list reset failed: 0x%08lX", static_cast<unsigned long>(hr));
        return hr;
    }
    // The shared texture is promoted from COMMON to COPY_SOURCE implicitly and
    // decays back to COMMON after the execute, which cross-API sharing needs.
    const D3D12_RESOURCE_BARRIER toCopy =
        Transition(back[idx].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->ResourceBarrier(1, &toCopy);
    timer12->Begin(cl, idx);
    cl->CopyResource(back[idx].Get(), shared12.Get());
    timer12->End(cl, idx);
    const D3D12_RESOURCE_BARRIER toPresent =
        Transition(back[idx].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    cl->ResourceBarrier(1, &toPresent);

    // M3, spec 7 step 5.4: frame generation for this Present. Prepare (depth,
    // motion vectors, camera) goes on this frame's command list, and Configure
    // tells the swap chain whether the Present that follows generates a
    // frame. AMD's API is not thread safe: the runtime's lock covers both and
    // the Present.
    bool tagged = false;
    bool fgThisFrame = false;
    bool steps = false;  // step log for the first few frame generation frames (find a crash site)
    bool brief = false;  // then two lines per frame for a few hundred frames
    std::unique_lock<std::mutex> fgLock;
    if (fg) {
        const FrameDecision dec = Decide(cap);
        static std::atomic<int> stepBudget{6};
        static std::atomic<int> briefBudget{400};
        if (dec.fg && stepBudget.load() > 0) {
            stepBudget.fetch_sub(1);
            steps = true;
            LOGI("step: fg frame (bridge frame %llu, slot %u): decided on", static_cast<unsigned long long>(frames),
                 static_cast<unsigned>(cap.slot));
        } else if (dec.fg && briefBudget.load() > 0) {
            // After the detailed frames, two lines per frame: the last one
            // written says whether a crash came before or after Present.
            briefBudget.fetch_sub(1);
            brief = true;
            LOGI("step: frame %llu begin (slot %u)", static_cast<unsigned long long>(frames),
                 static_cast<unsigned>(cap.slot));
        }
        std::string reason = dec.reason;
        bool perFrame = dec.perFrame;
        std::string ffxErr;
        bool ready = false;
        bool recreated = false;
        if (dec.fg) {
            FfxContextKey key;
            key.displayW = width;
            key.displayH = height;
            key.createFlags = FfxCreateFlagsFor(dec.params, config.fsr_async_compute);
            last_create_flags = key.createFlags;
            if (steps) LOGI("step: EnsureContext %ux%u flags 0x%X ...", key.displayW, key.displayH, key.createFlags);
            if (!fg->HasContext()) RunDetourInventory("before the frame generation context", self.chain_.Get(), config.d3d12_unhook);
            ready = fg->EnsureContext(device12.Get(), self.chain_.Get(), key, &recreated, &ffxErr);
            if (steps)
                LOGI("step: EnsureContext -> ready %d recreated %d%s%s", ready ? 1 : 0, recreated ? 1 : 0,
                     ffxErr.empty() ? "" : ": ", ffxErr.c_str());
        }
        fgLock = std::unique_lock<std::mutex>(fg->Mutex());
        const uint64_t ffxFrame = fg->NextFrameId();
        // The multiplier the backend generates for: UsedMultiplier is 2X..4X, the library allows
        // MaxGeneratedFrames() generated frames (AMD: one).
        uint32_t framesGen = 1;
        if (dec.fg && ready) {
            const unsigned used = UsedMultiplier();
            framesGen = used >= 2 ? used - 1 : 1;
            const uint32_t allowed = fg->MaxGeneratedFrames();
            if (framesGen > allowed) framesGen = allowed;
            std::string multErr;
            if (!fg->SetGeneratedFrames(framesGen, &multErr)) {
                ready = false;
                ffxErr = multErr;
            }
        }
        if (dec.fg && ready) {
            FfxFrameParams p = dec.params;
            if (recreated) p.reset = true;  // a new context has no history
            if (steps) {
                LOGI("step: Prepare frame %llu render %ux%u jitter %.4f,%.4f mvscale %.1f,%.1f reset %d near %.3f far %.1f "
                     "fovY %.4f depth %p mvec %p ...",
                     static_cast<unsigned long long>(ffxFrame), p.renderW, p.renderH, static_cast<double>(p.jitterX),
                     static_cast<double>(p.jitterY), static_cast<double>(p.mvScaleX), static_cast<double>(p.mvScaleY),
                     p.reset ? 1 : 0, static_cast<double>(p.cameraNear), static_cast<double>(p.cameraFar),
                     static_cast<double>(p.cameraFovY),
                     static_cast<void*>(dec.synthetic ? synth_depth.Get() : slots->Depth12(cap.slot)),
                     static_cast<void*>(dec.synthetic ? synth_mvec.Get() : slots->Mvec12(cap.slot)));
            }
            ID3D12Resource* depthRes = nullptr;
            ID3D12Resource* mvecRes = nullptr;
            if (dec.synthetic) {
                if (EnsureSyntheticInputs(p.renderW, p.renderH)) {
                    depthRes = synth_depth.Get();
                    mvecRes = synth_mvec.Get();
                }
            } else {
                depthRes = slots->Depth12(cap.slot);
                mvecRes = slots->Mvec12(cap.slot);
            }
            tagged = depthRes && mvecRes && fg->Prepare(cl, depthRes, mvecRes, p, ffxFrame, &ffxErr);
            if (!depthRes || !mvecRes) ffxErr = "no depth / motion vector texture";
            if (steps) LOGI("step: Prepare -> %d%s%s", tagged ? 1 : 0, ffxErr.empty() ? "" : ": ", ffxErr.c_str());
            if (tagged && !logged_first_tags) {
                logged_first_tags = true;
                LOGI("fg: first frame inputs prepared (frame %u)", frame_index);
            }
        }
        if (dec.fg && !tagged) {
            reason = "frame generation refused the frame: " + ffxErr;
            perFrame = true;
            if (!ffxErr.empty()) {
                // A failure keeps frame generation off until it is retried
                // (FgFailureRetry: 5, 10, 20, 40 s, then every 60 s), or the
                // next toggle or resize.
                state_failure = ffxErr;
                const uint64_t retryMs = failure_retry.Failed(true, GetTickCount64());
                LOGW("fg: %s; frame generation stays off, is retried by itself in %llu s (attempt %u), or at the next "
                     "resize or toggle",
                     ffxErr.c_str(), static_cast<unsigned long long>(retryMs / 1000), failure_retry.Attempt());
            }
        }
        // Configure every frame while a context exists: the frame id rises
        // by one per frame, and a frame without inputs presents unchanged.
        if (fg->HasContext()) {
            std::string cfgErr;
            if (steps) LOGI("step: Configure enabled %d frame %llu ...", tagged ? 1 : 0,
                            static_cast<unsigned long long>(ffxFrame));
            const bool cfgOk = fg->Configure(self.chain_.Get(), tagged, ffxFrame, &cfgErr);
            if (steps) LOGI("step: Configure -> %d%s%s", cfgOk ? 1 : 0, cfgErr.empty() ? "" : ": ", cfgErr.c_str());
            if (cfgOk) {
                fgThisFrame = tagged;
            } else {
                fgThisFrame = false;
                reason = "frame generation could not be configured: " + cfgErr;
                perFrame = false;
                state_failure = cfgErr;
                failure_retry.Failed(true, GetTickCount64());
                LOGW("fg: %s; frame generation stays off until it is retried", cfgErr.c_str());
            }
        }
        mode_known = true;
        mode_on = fgThisFrame;
        mode_frames = framesGen;
        LogMode(fgThisFrame, reason, perFrame, dec.tagPathReason);
        gate_reason = fgThisFrame ? std::string() : reason;
    }

    if (steps) LOGI("step: Close + ExecuteCommandLists ...");
    hr = cl->Close();
    if (FAILED(hr)) {
        LOGE("presenter: command list close failed: 0x%08lX", static_cast<unsigned long>(hr));
        return hr;
    }
    ID3D12CommandList* lists[] = {cl};
    queue->ExecuteCommandLists(1, lists);
    timer12_pending[idx] = true;
    if (steps) LOGI("step: executed");

    BOOL fullscreen = FALSE;
    if (FAILED(self.chain_->GetFullscreenState(&fullscreen, nullptr))) fullscreen = FALSE;
    // Spec 7 step 6, with the VSync rule for FSR FG.
    const PresentPlan plan = PlanPresent(cspSync, cspFlags, tearing, !fullscreen, fgThisFrame, vsync_available);
    vsync_note = plan.vsync_unavailable_with_fg;
    if (plan.vsync_unavailable_with_fg && !logged_vsync_fallback) {
        logged_vsync_fallback = true;
        LOGW("fg: VSync is not available with FSR FG here (bIsVsyncSupportAvailable is not eTrue); presenting with "
             "sync interval 0 without tearing, DWM keeps the borderless window tear-free (logged once)");
    }
    LogPresentMode(cspSync, cspFlags, plan, fullscreen);
    have_csp_present = true;
    last_csp_sync = cspSync;
    last_csp_flags = cspFlags;
    if (steps) LOGI("step: Present sync %u flags 0x%X (fg %d) ...", plan.sync, plan.flags, fgThisFrame ? 1 : 0);
    const HRESULT presentHr = self.chain_->Present(plan.sync, plan.flags);
    if (steps) LOGI("step: Present -> 0x%08lX", static_cast<unsigned long>(presentHr));
    if (fg && fgLock.owns_lock()) fg->OnPresented(presentHr);
    if (brief)
        LOGI("step: frame %llu presented -> 0x%08lX (fg %d)", static_cast<unsigned long long>(frames),
             static_cast<unsigned long>(presentHr), fgThisFrame ? 1 : 0);
    if (fgLock.owns_lock()) fgLock.unlock();


    const uint64_t done = fences->Next();
    queue->Signal(fences->Shared12(), done);
    queue->Signal(fences->Progress(), done);
    fences->last_submitted.store(done);
    buffer_value[idx] = done;
    prev_value = done;
    last_present_hr.store(presentHr);

    // M3: the D3D12 side is done with the slot once progress passes done;
    // this frame is frame N-1 of the next one.
    if (tagged && coordinator) coordinator->NoteTagged(cap.slot, done);
    history.delivered = true;
    prev_tagged = tagged;
    // Spec 6.7 reset: only a frame FSR FG used gives the next one history;
    // tags without FSR FG (tag_without_fg), a toggle, a stall or a resize
    // leave the next FSR FG frame with reset.
    prev_had_inputs = tagged && fgThisFrame;
    have_prev_camera = cap.cameraResult == CameraChannel::ReadResult::Ok;
    if (have_prev_camera) prev_camera = cap.camera;
    CountFrame(cap, tagged, fgThisFrame && SUCCEEDED(presentHr));
    if (fg) PollState(fgThisFrame && SUCCEEDED(presentHr));

    if (FAILED(presentHr)) {
        ++stats_failed;
    } else {
        ++stats_delivered;
        NoteOcclusion(presentHr);
    }
    if (IsDeviceError(presentHr)) {
        last_device_error.store(presentHr);
        char reason[64];
        std::snprintf(reason, sizeof(reason), "Present returned 0x%08lX", static_cast<unsigned long>(presentHr));
        Stop(self, StopErrorFor(presentHr), reason);
    } else if (FAILED(presentHr) && !warned_present) {
        warned_present = true;
        LOGW("presenter: D3D12 Present(%u, 0x%X) failed: 0x%08lX (logged once; the stats line counts them)",
             plan.sync, plan.flags, static_cast<unsigned long>(presentHr));
    }
    StartFrame();  // spec 7 step 7: frame start for N+1
    if (!FAILED(presentHr)) WaitForLatency();
    return presentHr;
}

void D3D12Presenter::Impl::LogPresentMode(UINT cspSync, UINT cspFlags, const PresentPlan& plan, BOOL fullscreen) {
    if (cspSync == mode_csp_sync && cspFlags == mode_csp_flags && plan.sync == mode_sync && plan.flags == mode_flags &&
        fullscreen == mode_fullscreen)
        return;
    mode_csp_sync = cspSync;
    mode_csp_flags = cspFlags;
    mode_sync = plan.sync;
    mode_flags = plan.flags;
    mode_fullscreen = fullscreen;
    const bool askedTearing = (cspFlags & DXGI_PRESENT_ALLOW_TEARING) != 0;
    const bool keptTearing = (plan.flags & DXGI_PRESENT_ALLOW_TEARING) != 0;
    LOGI("present mode: CSP Present(%u, 0x%X) -> D3D12 Present(%u, 0x%X), %s, chain tearing %s%s", cspSync, cspFlags,
         plan.sync, plan.flags, fullscreen ? "fullscreen" : "windowed", tearing ? "supported" : "not supported",
         askedTearing && !keptTearing ? ", ALLOW_TEARING stripped" : "");
}

void D3D12Presenter::Impl::NoteOcclusion(HRESULT presentHr) {
    const bool now = presentHr == DXGI_STATUS_OCCLUDED;
    if (now) ++stats_occluded;
    if (now == occluded) return;
    occluded = now;
    if (occlusion_logs < kMaxOcclusionLogs) {
        ++occlusion_logs;
        LOGI("%s", now ? "window occluded (D3D12 Present returned DXGI_STATUS_OCCLUDED)" : "window visible again");
        if (occlusion_logs == kMaxOcclusionLogs) LOGI("further occlusion changes are counted in the stats line only");
    }
}

// The game's next frame starts when its own waitable chain would let it:
// DXGI signals the object once a queued frame leaves the present queue.
void D3D12Presenter::Impl::WaitForLatency() {
    if (!latency_waitable) return;
    if (latency_wait_off) {
        if (WaitForSingleObject(latency_waitable, 0) != WAIT_OBJECT_0) return;
        latency_wait_off = false;
        LOGI("presenter: the D3D12 frame-latency object is signalled again; pacing on it resumes");
        return;
    }
    if (WaitForSingleObject(latency_waitable, kCpuWaitMs) == WAIT_OBJECT_0) return;
    if (fences->ProgressValue() < fences->last_submitted.load()) {
        EnterStall("the D3D12 frame-latency object stayed unsignalled for 500 ms");
        return;
    }
    // The queue is idle, so DXGI is holding the frames back, not the GPU.
    latency_wait_off = true;
    LOGW("presenter: the D3D12 frame-latency object stayed unsignalled for 500 ms with an idle queue; frames are not "
         "paced on it until it signals again");
}

void D3D12Presenter::SetMaximumFrameLatency(UINT latency) {
    try {
        if (!impl_) return;
        const UINT n = std::clamp<UINT>(latency, 1, 16);
        if (n == impl_->latency) return;
        impl_->latency = n;
        if (!impl_->latency_waitable || !chain_) return;
        const HRESULT hr = chain_->SetMaximumFrameLatency(n);
        if (FAILED(hr))
            LOGW("presenter: SetMaximumFrameLatency(%u) failed: 0x%08lX", n, static_cast<unsigned long>(hr));
        else
            LOGI("presenter: D3D12 chain frame latency %u", n);
    } catch (...) {
    }
}

bool D3D12Presenter::HasLatencyWaitable() const { return impl_ && impl_->latency_waitable; }

bool D3D12Presenter::UsesFrameGeneration() const { return impl_ && impl_->fg; }

NgxEvaluateSink* D3D12Presenter::CaptureSink() const { return impl_ ? impl_->coordinator.get() : nullptr; }

bool D3D12Presenter::DlssgSupported() const { return impl_ && impl_->fg_supported; }

D3D12Presenter::FgTotals D3D12Presenter::Totals() const { return impl_ ? impl_->totals : FgTotals(); }

bool D3D12Presenter::SetFgMultiplier(int multiplier) {
    if (!ValidFgMultiplier(multiplier)) {
        LOGW("fg: SetFgMultiplier(%d) ignored (expected 2, 3 or 4)", multiplier);
        return false;
    }
    if (!impl_) return false;
    impl_->pending_multiplier.store(multiplier);
    return true;
}

D3D12Presenter::FgMultiplierStatus D3D12Presenter::FgMultiplier() const {
    FgMultiplierStatus s;
    if (!impl_) return s;
    s.requested = impl_->mult.Requested();
    s.used = impl_->UsedMultiplier();
    s.framesMax = impl_->mult.FramesMax();
    s.maxKnown = impl_->mult.MaxKnown();
    s.note = impl_->MultiplierNote();
    return s;
}

bool D3D12Presenter::Impl::SourceMatches(ID3D11Texture2D* source) {
    if (!source || !shared11) return false;
    D3D11_TEXTURE2D_DESC sd{};
    source->GetDesc(&sd);
    // CopyResource needs identical sizes and one typeless family; anything
    // else would be dropped by the runtime, so the frame keeps stale content.
    // A multisampled source is resolved instead of copied (same size, one format family).
    const bool ok = sd.Width == width && sd.Height == height && sd.SampleDesc.Count >= 1 && sd.MipLevels == 1 &&
                    sd.ArraySize == 1 && IsRgba8Family(sd.Format);
    if (!ok && !warned_source) {
        warned_source = true;
        LOGW("presenter: source %ux%u format %d does not match the shared back buffer %ux%u; frames are not copied "
             "(logged once)",
             sd.Width, sd.Height, static_cast<int>(sd.Format), width, height);
    }
    return ok;
}

void D3D12Presenter::Impl::MaybeLogStats(ID3D11DeviceContext* ctx) {
    double s = 0;
    n11 += timer11.Collect(ctx, &s);
    sum11 += s;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG elapsed = now - stats_start;
    if (elapsed < 1000) return;
    char a11[32];
    char a12[32];
    FormatAvg(sum11, n11, a11, sizeof(a11));
    FormatAvg(sum12, n12, a12, sizeof(a12));
    const double seconds = static_cast<double>(elapsed) / 1000.0;
    char vram[48] = "n/a";
    uint64_t vramUsage = 0;
    uint64_t vramBudget = 0;
    if (QueryVramMiB(adapter3.Get(), &vramUsage, &vramBudget, nullptr))
        std::snprintf(vram, sizeof(vram), "%llu/%llu", static_cast<unsigned long long>(vramUsage),
                      static_cast<unsigned long long>(vramBudget));
    // generated: frames FSR FG added in this second, the sum of
    // numFramesActuallyPresented - 1 over its Presents (n/a until
    // slDLSSGGetState answered once).
    char generated[24] = "n/a";
    if (polled_state)
        std::snprintf(generated, sizeof(generated), "%llu", static_cast<unsigned long long>(stats_generated));
    // base: CSP frames; presented: frames the D3D12 chain accepted (occluded
    // ones included). fg: the FSR FG mode Streamline has; its off reason is
    // logged when it changes. The M3 fields sit before vram_mib, and so does
    // fg_mult, the multiplier the FSR FG options carry (or will carry at the
    // next eOn); vram_mib: local video memory usage/budget of the render
    // adapter, after them so that parsers of the fields before it keep
    // working. no_evaluate (the diagnostic build of GitHub issue 10, after
    // everything else): the Presents with no DLSS evaluate at all since the
    // previous Present, counted or ignored.
    LOGI("stats: base_fps=%.1f presented_fps=%.1f skipped=%u failed=%u occluded=%u uncopied=%u max_frame_ms=%.1f "
         "max_present_ms=%.1f bridge_gpu_ms d3d11=%s d3d12=%s fg=%s stalls=%u fsr=%s "
         "captures=%u camera_fresh=%u tagged=%u fg_frames=%u generated=%s double_evaluates=%u "
         "fg_mult=%u vram_mib=%s no_evaluate=%u",
         stats_presents / seconds, stats_delivered / seconds, stats_skipped, stats_failed, stats_occluded,
         stats_uncopied, max_frame_ms, max_present_ms, a11, a12, mode_on ? "on" : "off", stalls, fg ? "on" : "off",
         stats_captures, stats_camera_fresh, stats_tagged, stats_fg_frames,
         generated, stats_double, UsedMultiplier(), vram, stats_no_evaluate);
    // Spec 6.9: the same second for the panel; presented includes the
    // generated frames.
    PanelNumbers& pn = panel_numbers;
    pn.baseFps = static_cast<float>(stats_presents / seconds);
    pn.presentedFps = static_cast<float>((stats_delivered + stats_generated) / seconds);
    pn.bridgeGpuMs = n11 > 0 || n12 > 0
                         ? static_cast<float>((n11 > 0 ? sum11 / n11 : 0.0) + (n12 > 0 ? sum12 / n12 : 0.0))
                         : -1.0f;
    pn.vramUsageMib = static_cast<uint32_t>(vramBudget ? vramUsage : 0);
    pn.vramBudgetMib = static_cast<uint32_t>(vramBudget);
    pn.capturesPerSec = static_cast<float>(stats_captures / seconds);
    pn.cameraFreshPerSec = static_cast<float>(stats_camera_fresh / seconds);
    pn.taggedPerSec = static_cast<float>(stats_tagged / seconds);
    pn.fgPaused = FgPausedInSecond(stats_presents, stats_fg_frames, stats_generated, polled_state);
    status_due = true;
    stats_captures = stats_camera_fresh = stats_tagged = stats_fg_frames = stats_double = 0;
    stats_generated = 0;
    stats_no_evaluate = 0;
    stats_start = now;
    stats_presents = stats_delivered = stats_skipped = stats_failed = stats_occluded = stats_uncopied = 0;
    max_frame_ms = max_present_ms = 0;
    sum11 = sum12 = 0;
    n11 = n12 = 0;
}

// ---------------------------------------------------------------- stalls

void D3D12Presenter::Impl::EnterStall(const char* reason) {
    stalled = true;
    stall_start = GetTickCount64();
    ++stalls;
    // Spec 6.4 "Stalled mode": FSR FG off, on this (the presenting) thread.
    prev_had_inputs = false;
    if (mode_on) {
        mode_on = false;  // the next delivered frame configures frame generation off
        LogMode(false, "D3D12 stall", false);
    }
    const uint64_t pending = fences->pending_wait.load();
    fences->CpuSignalShared(pending);  // releases CSP's D3D11 queue
    LOGW("D3D12 stall: %s (progress %llu, last submitted %llu, pending wait %llu); D3D11 released, nothing is "
         "delivered until the queue catches up",
         reason, static_cast<unsigned long long>(fences->ProgressValue()),
         static_cast<unsigned long long>(fences->last_submitted.load()), static_cast<unsigned long long>(pending));
}

bool D3D12Presenter::Impl::TryLeaveStall(D3D12Presenter& self) {
    const uint64_t progress = fences->ProgressValue();
    const uint64_t submitted = fences->last_submitted.load();
    if (progress >= submitted) {
        stalled = false;
        LOGI("D3D12 stall over after %llu ms: progress reached %llu",
             static_cast<unsigned long long>(GetTickCount64() - stall_start),
             static_cast<unsigned long long>(progress));
        return true;
    }
    if (watchdog->MsSinceProgress() >= kGiveUpMs) {
        Stop(self, DXGI_ERROR_DEVICE_HUNG, "no D3D12 progress for 4 s");
        return false;
    }
    // After the release, D3D11 signals values above the ones still queued on
    // D3D12. Where a late, lower queue signal lowers the shared fence (not seen
    // on the reference machine, but fence values are not required to be
    // monotonic), the queue's next wait would stay pending; re-raise the fence.
    fences->CpuSignalShared(std::max(fences->pending_wait.load(), last11));
    return false;
}

void D3D12Presenter::Impl::Stop(D3D12Presenter& self, HRESULT error, const char* reason) {
    if (self.stopped_) return;
    if (fences) fences->CpuSignalShared(fences->pending_wait.load());
    self.stopped_ = true;
    stop_error = error;
    last_device_error.store(error);
    const HRESULT removed = device12 ? device12->GetDeviceRemovedReason() : S_OK;
    LOGE("presenter stopped: %s; Present now returns 0x%08lX (GetDeviceRemovedReason 0x%08lX)", reason,
         static_cast<unsigned long>(error), static_cast<unsigned long>(removed));
}

bool D3D12Presenter::Impl::Drain(D3D12Presenter& self, const char* why) {
    if (!fences) return false;
    if (ctx11) ctx11->Flush();
    if (fences->CpuWaitProgress(fences->last_submitted.load(), kCpuWaitMs)) {
        if (stalled) TryLeaveStall(self);
        return true;
    }
    if (!stalled) {
        char reason[128];
        std::snprintf(reason, sizeof(reason), "%s could not drain the D3D12 queue in 500 ms", why);
        EnterStall(reason);
    }
    return false;
}

HRESULT D3D12Presenter::Impl::ApplyResize(D3D12Presenter& self, UINT w, UINT h) {
    InternalCallScope internal;
    resize_pending = false;
    for (auto& b : back) b.Reset();
    HRESULT hr = self.chain_->ResizeBuffers(kBuffers, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, chain_flags);
    if (FAILED(hr)) {
        char reason[96];
        std::snprintf(reason, sizeof(reason), "D3D12 ResizeBuffers(%u, %u) failed: 0x%08lX", w, h,
                      static_cast<unsigned long>(hr));
        Stop(self, StopErrorFor(hr), reason);
        return hr;
    }
    std::string err;
    if (!FetchBuffers(self, &err) || ((w != width || h != height) && !CreateSharedTexture(w, h, &err))) {
        Stop(self, DXGI_ERROR_DEVICE_REMOVED, err.c_str());
        return E_FAIL;
    }
    for (UINT i = 0; i < kBuffers; ++i) {
        buffer_value[i] = 0;
        timer12_pending[i] = false;
    }
    width = w;
    height = h;
    warned_source = false;
    LOGI("presenter resized to %ux%u", w, h);
    return S_OK;
}

HRESULT D3D12Presenter::Resize(UINT width, UINT height) {
    try {
        if (!impl_ || !chain_) return DXGI_ERROR_INVALID_CALL;
        if (stopped_) return impl_->stop_error;
        if (width == 0 || height == 0) return DXGI_ERROR_INVALID_CALL;
        impl_->BeforeChainChange(*this);
        if (!impl_->Drain(*this, "ResizeBuffers")) {
            // Stall path: the resize runs once the queue has caught up.
            impl_->resize_pending = true;
            impl_->pending_w = width;
            impl_->pending_h = height;
            LOGW("presenter: resize to %ux%u deferred by the D3D12 stall; it runs once the queue catches up", width,
                 height);
            return S_OK;
        }
        return impl_->ApplyResize(*this, width, height);
    } catch (...) {
        LOGE("presenter: unexpected exception in Resize");
        return E_FAIL;
    }
}

// ---------------------------------------------------------------- queries

HRESULT D3D12Presenter::TestPresent() const {
    if (!impl_) return S_OK;
    const HRESULT device = impl_->last_device_error.load();
    if (FAILED(device)) return device;
    if (impl_->last_present_hr.load() == DXGI_STATUS_OCCLUDED && IsIconic(impl_->hwnd)) return DXGI_STATUS_OCCLUDED;
    return S_OK;
}

HRESULT D3D12Presenter::SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) {
    try {
        if (!impl_ || !chain_) return DXGI_ERROR_INVALID_CALL;
        if (!stopped_) impl_->BeforeChainChange(*this);
        if (!stopped_ && !impl_->Drain(*this, "SetFullscreenState")) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        return chain_->SetFullscreenState(fullscreen, target);
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12Presenter::GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) {
    try {
        if (!chain_) return DXGI_ERROR_INVALID_CALL;
        return chain_->GetFullscreenState(fullscreen, target);
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12Presenter::ResizeTarget(const DXGI_MODE_DESC* params) {
    try {
        if (!impl_ || !chain_) return DXGI_ERROR_INVALID_CALL;
        if (!stopped_) impl_->BeforeChainChange(*this);
        if (!stopped_ && !impl_->Drain(*this, "ResizeTarget")) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        return chain_->ResizeTarget(params);
    } catch (...) {
        return E_FAIL;
    }
}

// ---------------------------------------------------------------- debug hook

void D3D12Presenter::Impl::StartDebugStall() {
    if (!debug_fence || debug_thread.joinable()) return;
    queue->Wait(debug_fence.Get(), 1);
    LOGW("presenter: debug stall: the D3D12 queue now waits %lu ms (ACFSRFG_DEBUG_STALL_MS)",
         static_cast<unsigned long>(debug_stall_ms));
    ID3D12Fence* fence = debug_fence.Get();
    const HANDLE cancel = debug_cancel;
    const DWORD ms = debug_stall_ms;
    try {
        debug_thread = std::thread([fence, cancel, ms] {
            WaitForSingleObject(cancel, ms);
            fence->Signal(1);
        });
    } catch (...) {
        fence->Signal(1);  // never leave the queue blocked for good
    }
}

// ---------------------------------------------------------------- shutdown

void D3D12Presenter::Impl::Shutdown(D3D12Presenter& self) {
    // M3: no evaluate reaches the coordinator from here on.
    if (ngx_attached) {
        NgxHook::Get().SetSink(nullptr);
        ngx_attached = false;
    }
    // Final Release step 1: frame generation off and its context destroyed
    // (AMD's order: disable, destroy the frame generation context, destroy the
    // swap chain context, then release the swap chain).
    if (fg && !self.stopped_ && self.chain_) {
        if (mode_on) LogMode(false, "the swap chain is released", false);
        mode_on = false;
        fg->DisableAndDestroyContext(self.chain_.Get());
        prev_tagged = false;
    }
    // Release the debug wait first so that the drain below can finish.
    if (debug_thread.joinable()) {
        SetEvent(debug_cancel);
        debug_thread.join();
    }
    if (debug_fence) debug_fence->Signal(1);
    if (debug_cancel) {
        CloseHandle(debug_cancel);
        debug_cancel = nullptr;
    }
    if (latency_waitable) {
        CloseHandle(latency_waitable);
        latency_waitable = nullptr;
    }

    if (self.chain_ && !self.stopped_) {
        BOOL fullscreen = FALSE;
        if (SUCCEEDED(self.chain_->GetFullscreenState(&fullscreen, nullptr)) && fullscreen)
            self.chain_->SetFullscreenState(FALSE, nullptr);
    }

    bool drained = true;
    if (fences && queue) {
        fences->CpuSignalShared(fences->pending_wait.load());
        if (ctx11) ctx11->Flush();
        const uint64_t final = fences->Next();
        if (SUCCEEDED(queue->Signal(fences->Progress(), final))) {
            drained = false;
            const ULONGLONG start = GetTickCount64();
            for (;;) {
                if (fences->ProgressValue() >= final) {
                    drained = true;
                    break;
                }
                if (GetTickCount64() - start >= kCpuWaitMs) break;
                // Same late-signal problem as in TryLeaveStall.
                fences->CpuSignalShared(std::max(fences->pending_wait.load(), last11));
                fences->CpuWaitProgress(final, kPumpSliceMs);
            }
        }
    }
    if (watchdog) watchdog->Stop();
    watchdog.reset();

    PublishReleased();

    if (!drained) {
        // Releasing objects the GPU still uses can crash the driver later;
        // leaking them is the lesser harm at this point.
        LOGE("presenter: the D3D12 queue did not drain in 500 ms; its objects are leaked");
        for (UINT i = 0; i < kBuffers; ++i) {
            list[i].Detach();
            alloc[i].Detach();
            back[i].Detach();
        }
        static_cast<void>(timer12.release());
        static_cast<void>(slots.release());
        coordinator.reset();  // holds no GPU object
        shared12.Detach();
        self.chain_.Detach();
        static_cast<void>(fences.release());
        debug_fence.Detach();
        queue.Detach();
        device12.Detach();
        return;
    }
    for (UINT i = 0; i < kBuffers; ++i) {
        list[i].Reset();
        alloc[i].Reset();
        back[i].Reset();
    }
    // AMD: the swap chain context goes before the last release of the chain; XeFG: after it (Intel's order:
    // release every reference to the chain, then xefgSwapChainDestroy, then xellDestroyContext).
    const bool destroyAfterRelease = fg && fg->DestroyAfterChainRelease();
    if (fg && chain_from_ffx && !destroyAfterRelease) fg->DestroySwapChainContext();
    self.chain_.Reset();
    if (fg && chain_from_ffx && destroyAfterRelease) fg->DestroySwapChainContext();
    timer12.reset();
    coordinator.reset();
    slots.reset();
    shared12.Reset();
    shared11.Reset();
    fences.reset();
    debug_fence.Reset();
    queue.Reset();
    factory.Reset();
    factory_native.Reset();
    device12.Reset();
    LOGI("presenter released");
}

D3D12Presenter::~D3D12Presenter() {
    try {
        if (impl_) impl_->Shutdown(*this);
    } catch (...) {
        LOGE("presenter: unexpected exception during shutdown");
    }
}

}  // namespace acdb
