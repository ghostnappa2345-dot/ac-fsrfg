#include "bootstrap.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "adapter_caps.h"
#include "camera_channel.h"
#include "gpu_info.h"
#include "internal_call.h"
#include "log.h"
#include "ffx_runtime.h"
#include "xefg_runtime.h"
#include "module_version.h"
#include "panel_control.h"
#include "panel_status.h"
#include "system_dxgi.h"
#include "triple_diag.h"

using Microsoft::WRL::ComPtr;

namespace acdb {
namespace {

std::atomic<HMODULE> g_module{nullptr};
std::once_flag g_once;
BootstrapState g_state;  // written once inside g_once, read-only afterwards

std::wstring ToWide(const std::string& u) {
    if (u.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, u.data(), static_cast<int>(u.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.data(), static_cast<int>(u.size()), w.data(), n);
    return w;
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring ModuleFileName(HMODULE module) {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);  // truncated: GetModuleFileNameW returns the buffer size
    }
}

std::wstring ParentDir(const std::wstring& path) {
    const size_t sep = path.find_last_of(L"\\/");
    return sep == std::wstring::npos ? std::wstring() : path.substr(0, sep);
}

bool FileExists(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

// GetVersionEx reports what the exe manifest allows; RtlGetVersion does not.
std::string WindowsBuild() {
    using RtlGetVersionFn = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
    RTL_OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto rtlGetVersion =
        ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    if (!rtlGetVersion || rtlGetVersion(&vi) != 0) return "unknown";

    DWORD ubr = 0;
    DWORD size = sizeof(ubr);
    const bool haveUbr = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR",
                                      RRF_RT_REG_DWORD, nullptr, &ubr, &size) == ERROR_SUCCESS;
    char buf[64];
    if (haveUbr) {
        std::snprintf(buf, sizeof(buf), "%lu.%lu.%lu.%lu", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber, ubr);
    } else {
        std::snprintf(buf, sizeof(buf), "%lu.%lu.%lu", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
    }
    return buf;
}

const char* LevelName(LogLevel level) {
    switch (level) {
        case LogLevel::Error: return "error";
        case LogLevel::Warn: return "warn";
        case LogLevel::Info: return "info";
        case LogLevel::Debug: return "debug";
    }
    return "?";
}

std::string Opt(const std::optional<long long>& v) { return v ? std::to_string(*v) : std::string("unset"); }

bool SamePathNoCase(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                              static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Every adapter, in DXGI's order. Returns how many AMD adapters there are (logging only; the
// adapter CSP renders on is decided per swap chain).
unsigned LogAdapters() {
    unsigned amdCount = 0;
    const SystemDxgi& sys = GetSystemDxgi();
    if (!sys.CreateDXGIFactory1) {
        LOGW("adapters: System32 dxgi.dll or its CreateDXGIFactory1 is not available");
        return 0;
    }
    InternalCallScope internal;
    ComPtr<IDXGIFactory1> factory;
    const HRESULT hr =
        sys.CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        LOGW("adapters: CreateDXGIFactory1 failed (0x%08lX)", static_cast<unsigned long>(hr));
        return 0;
    }
    UINT i = 0;
    for (; i < 64; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT ehr = factory->EnumAdapters1(i, &adapter);
        if (ehr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(ehr) || !adapter) {
            LOGW("adapter %u: EnumAdapters1 failed (0x%08lX)", i, static_cast<unsigned long>(ehr));
            break;
        }
        DXGI_ADAPTER_DESC1 d{};
        if (FAILED(adapter->GetDesc1(&d))) {
            LOGW("adapter %u: GetDesc1 failed", i);
            continue;
        }
        if (VendorFromId(d.VendorId) == GpuVendor::Amd && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) ++amdCount;
        LARGE_INTEGER umd{};
        const bool haveUmd = SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd));
        const std::string driver = haveUmd ? DriverVersionText(umd.QuadPart) : std::string("unknown");
        LOGI("adapter %u: %s, vendor 0x%04X device 0x%04X subsys 0x%08X rev %u, LUID %08lX:%08lX, %s%s%s, "
             "%llu MB dedicated, driver %s",
             i, ToUtf8(d.Description).c_str(), d.VendorId, d.DeviceId, d.SubSysId, d.Revision,
             static_cast<unsigned long>(d.AdapterLuid.HighPart), static_cast<unsigned long>(d.AdapterLuid.LowPart),
             VendorName(VendorFromId(d.VendorId)), "",
             (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? ", software" : "",
             static_cast<unsigned long long>(d.DedicatedVideoMemory / (1024 * 1024)), driver.c_str());
        // Outputs per adapter, for the log only: decisions use the LUID of CSP's
        // device, never an adapter's position or its outputs.
        UINT outputs = 0;
        for (ComPtr<IDXGIOutput> o; outputs < 64 && SUCCEEDED(adapter->EnumOutputs(outputs, &o)); o.Reset()) ++outputs;
        LOGI("adapter %u: %u output(s)", i, outputs);
    }
    if (i == 0) LOGW("adapters: none found");
    if (i != 0 && amdCount == 0)
        LOGW("adapters: no AMD GPU found; AMD FSR frame generation runs on any D3D12 GPU, but ac-fsrfg is tuned "
             "for Radeon");
    return amdCount;
}

void LogCompatInputs(const CompatInputs& c) {
    LOGI("compat: dxgi_tweaks.ini OLD_SWAPCHAIN=%s EXCLUSIVE_FULLSCREEN=%s ALLOW_STRETCHING=%s [HDR] ENABLED=%s",
         Opt(c.old_swapchain).c_str(), Opt(c.exclusive_fullscreen).c_str(), Opt(c.allow_stretching).c_str(),
         Opt(c.hdr_enabled).c_str());
    LOGI("compat: graphics_adjustments.ini [FSR] ACTIVE=%s OLD_IMPLEMENTATION=%s", Opt(c.fsr_active).c_str(),
         Opt(c.fsr_old_implementation).c_str());
    // Review finding B-6: CSP's DLSS needs Extra FX, and in triple-screen
    // mode its "Allow in triple" too.
    LOGI("compat: extra_fx.ini [BASIC] ENABLED=%s ALLOW_IN_TRIPLE=%s (CSP's DLSS needs Extra FX on, and in "
         "triple-screen mode ALLOW_IN_TRIPLE=1)",
         Opt(c.extra_fx_enabled).c_str(), Opt(c.extra_fx_allow_in_triple).c_str());
    LOGI("compat: video.ini AASAMPLES=%s WIDTH=%s HEIGHT=%s [CAMERA] MODE=%s", Opt(c.aasamples).c_str(),
         Opt(c.video_width).c_str(), Opt(c.video_height).c_str(),
         c.camera_mode ? c.camera_mode->c_str() : "unset");
    LOGI("compat: HAGS registry (HwSchMode) %s (logged only; frame generation does not require it); DLSS 5 "
         "Bridge %s, renodx-dlss5.addon64 %s",
         c.hags_on ? "on" : "off", c.dlss5_bridge_loaded ? (c.dlss5_bridge_file + " loaded").c_str() : "not loaded",
         c.renodx_dlss5_loaded ? "loaded" : "not loaded");
}

// Spec 6.9: the panel's sections exist even when the bridge is disabled, so
// that the window can say why it does nothing.
void SetUpPanel(const BootstrapState& s) {
    PanelStatusChannel& status = PanelStatusChannel::Get();
    std::string err;
    if (!status.Create(&err)) {
        LOGW("panel: %s; the in-game panel gets no status", err.c_str());
        return;
    }
    if (!status.Owned()) {
        LOGI("panel: %s belongs to the bridge of process %u; this process publishes no status and reads no panel "
             "request",
             ToUtf8(status.SectionName()).c_str(), status.ForeignOwner());
        return;
    }
    PanelControlChannel& control = PanelControlChannel::Get();
    if (!control.Create(&err)) LOGW("panel: %s; panel requests are not read", err.c_str());
    const Config& c = s.config;
    const std::string hotkey = HotkeyText(c.hotkey);
    const std::string reason = s.possible ? std::string("waiting for the game's swap chain") : s.reason;
    status.Update([&](StatusLayout& st) {
        st.bridgeState = s.possible ? kPanelNotLoaded : kPanelPassThrough;
        st.mode = s.mode == BridgeMode::Standalone ? kPanelModeStandalone : kPanelModeReShade;
        st.fgUserOn = c.start_with_fg ? 1u : 0u;
        st.startWithFg = c.start_with_fg ? 1u : 0u;
        st.cameraFlipHandedness = c.camera_flip_handedness ? 1u : 0u;
        st.cameraNegateSide = c.camera_negate_side ? 1u : 0u;
        // NVIDIA-only fields of the panel layout stay 0.
        st.spoofLoaded = 0;
        st.rtx40 = 0;
        st.mfgUnlockerLoaded = 0;
        st.driverWarning = 0;
        // The frame generation library: what ac-fsrfg.ini chooses (the next start), what runs, and why not
        // the chosen one.
        st.fgBackendChosen = c.fg_backend == FgBackendChoice::XeFg ? kPanelBackendXefg : kPanelBackendFsr;
        st.fgBackendActive = s.backend ? (s.backend == &XeFgRuntime::Get() ? kPanelBackendXefg : kPanelBackendFsr)
                                       : kPanelBackendNone;
        CopyText(st.backendNote, s.backend_note);
        CopyText(st.hotkey, hotkey);
        CopyText(st.reason, reason);
        CopyText(st.stateReason, reason);
    });
    LOGI("panel: status section %s and control section %s ready", ToUtf8(status.SectionName()).c_str(),
         ToUtf8(control.SectionName()).c_str());
}

void Run(BootstrapState* s) {
    const std::wstring exe = ModuleFileName(nullptr);
    s->game_dir = ParentDir(exe);
    s->data_dir = s->game_dir.empty() ? std::wstring(L"ac-fsrfg") : s->game_dir + L"\\ac-fsrfg";

    const std::wstring iniPath = s->data_dir + L"\\ac-fsrfg.ini";
    s->config_path = iniPath;
    const bool iniFound = FileExists(iniPath);
    s->config = LoadConfig(iniPath);

    // The previous run's log survives one relaunch, so a crash or freeze can
    // still be analysed after the game was started again.
    const std::wstring logPath = s->data_dir + L"\\logs\\bridge.log";
    const std::wstring prevLogPath = s->data_dir + L"\\logs\\bridge.prev.log";
    const bool keptPrevious = MoveFileExW(logPath.c_str(), prevLogPath.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    LogOpen(logPath, s->config.log_level);

    LOGI("%s", BannerLine().c_str());
    LOGI("a fork of ac-dlssg by flopsy2iqq (GPL-3.0): https://github.com/flopsy2iqq/ac-dlssg");
    LOGI("host: %s (pid %lu)", ToUtf8(exe).c_str(), GetCurrentProcessId());
    const HMODULE bridge = g_module.load();
    const std::wstring bridgePath = bridge ? ModuleFileName(bridge) : std::wstring();
    s->mode = BridgeModeFromPath(bridgePath);
    LOGI("bridge module: %s", bridge ? ToUtf8(bridgePath).c_str() : "(not set)");
    if (s->mode == BridgeMode::Standalone) {
        LOGI("mode: standalone: the bridge is the process's dxgi.dll and forwards to System32\\dxgi.dll");
    } else {
        const size_t sep = bridgePath.find_last_of(L"\\/");
        LOGI("mode: proxy: the bridge is loaded as %s, not as dxgi.dll (ReShade's [PROXY] ProxyLibrary)",
             ToUtf8(sep == std::wstring::npos ? bridgePath : bridgePath.substr(sep + 1)).c_str());
    }
    LOGI("Windows %s", WindowsBuild().c_str());
    if (const HMODULE version = GetModuleHandleW(L"version.dll"))
        LOGI("version.dll loaded from %s, version %s", ToUtf8(ModuleFileName(version)).c_str(),
             ModuleVersionText(version).c_str());
    // By full path: System32's dxgi.dll is loaded as well. In standalone mode
    // the game folder's dxgi.dll is this bridge. CSP is dwrite.dll.
    const HMODULE gameDxgi = s->game_dir.empty() ? nullptr : GetModuleHandleW((s->game_dir + L"\\dxgi.dll").c_str());
    LOGI("%s", GameFolderDxgiLine(gameDxgi != nullptr, gameDxgi != nullptr && gameDxgi == bridge,
                                  gameDxgi ? ToUtf8(ModuleFileName(gameDxgi)) : std::string(),
                                  gameDxgi ? ModuleVersionText(gameDxgi) : std::string())
                   .c_str());
    const HMODULE csp = s->game_dir.empty() ? nullptr : GetModuleHandleW((s->game_dir + L"\\dwrite.dll").c_str());
    if (csp) {
        LOGI("CSP: %s, version %s", ToUtf8(ModuleFileName(csp)).c_str(), ModuleVersionText(csp).c_str());
    } else {
        LOGI("CSP: dwrite.dll is not loaded from the game folder");
    }
    LOGI("data dir: %s", ToUtf8(s->data_dir).c_str());
    if (keptPrevious) LOGI("the previous log was kept as %s", ToUtf8(prevLogPath).c_str());

    const Config& c = s->config;
    LOGI("config: %s%s", ToUtf8(iniPath).c_str(), iniFound ? "" : " (not found, using defaults)");
    LOGI("config: enabled=%d start_with_fg=%d hotkey=%s%s%svk 0x%02X max_frame_latency=%u log_level=%s",
         c.enabled ? 1 : 0, c.start_with_fg ? 1 : 0, c.hotkey.ctrl ? "ctrl+" : "", c.hotkey.shift ? "shift+" : "",
         c.hotkey.alt ? "alt+" : "", c.hotkey.vk, c.max_frame_latency, LevelName(c.log_level));
    LOGI("config: camera_flip_handedness=%d camera_negate_side=%d proxy_without_fg=%d tag_without_fg=%d "
         "fg_vram_headroom_mib=%s fg_multiplier=%u",
         c.camera_flip_handedness ? 1 : 0, c.camera_negate_side ? 1 : 0, c.proxy_without_fg ? 1 : 0,
         c.tag_without_fg ? 1 : 0,
         c.fg_vram_headroom_auto ? "auto" : std::to_string(c.fg_vram_headroom_mib).c_str(), c.fg_multiplier);
    LOGI("config: fsr_jitter_sign=%g fsr_flip_mv=%d fsr_async_compute=%d", static_cast<double>(c.fsr_jitter_sign),
         c.fsr_flip_mv ? 1 : 0, c.fsr_async_compute ? 1 : 0);
    LOGI("config: ffx_bypass_hooks=%d amdxc_unhook=%d factory_isolate=%d fg_provider=%d (-1 = auto)",
         c.ffx_bypass_hooks ? 1 : 0, c.amdxc_unhook ? 1 : 0, c.factory_isolate ? 1 : 0, c.fg_provider);
    LOGI("config: [debug] triple_diag=%d [experimental] triple_fg=%d msaa=%d", c.triple_diag ? 1 : 0,
         c.triple_fg ? 1 : 0, c.msaa ? 1 : 0);
    for (const auto& w : c.warnings) LOGW("config: %s", w.c_str());

    LogAdapters();

    s->docs_ac_dir = DocumentsAcDir();
    LOGI("game dir: %s", ToUtf8(s->game_dir).c_str());
    LOGI("documents dir: %s", s->docs_ac_dir.empty() ? "(not found)" : ToUtf8(s->docs_ac_dir).c_str());
    s->compat = ReadCompatInputs(s->game_dir, s->docs_ac_dir);
    s->compat.triple_diag = c.triple_diag;
    s->compat.triple_fg = c.triple_fg;
    s->compat.msaa = c.msaa;
    LogCompatInputs(s->compat);
    if (c.msaa)
        LOGI("msaa: [experimental] msaa=1: MSAA is let through; if the game's swap chain is multisampled it renders "
             "into a private multisampled buffer that is resolved on every Present (video.ini AASAMPLES=%lld)",
             s->compat.aasamples ? *s->compat.aasamples : 0LL);
    if (c.triple_fg) {
        if (c.triple_diag) {
            LOGI("triple-fg: [experimental] triple_fg=1, but [debug] triple_diag=1 wins: frame generation stays off "
                 "while the diagnostics run");
        } else if (TripleFgActive(c.triple_fg, c.triple_diag, s->compat.camera_mode)) {
            LOGI("triple-fg: [experimental] triple_fg=1 in triple-screen mode: if the bridge proxies the game's swap "
                 "chain, frame generation runs in the single view and in the triple view of flat, symmetric "
                 "screens (experimental)");
        } else {
            LOGI("triple-fg: [experimental] triple_fg=1, but video.ini [CAMERA] MODE is %s, not TRIPLE: nothing to do",
                 s->compat.camera_mode ? s->compat.camera_mode->c_str() : "unset");
        }
    }
    if (c.triple_diag) {
        if (TripleDiagActive(c.triple_diag, s->compat.camera_mode)) {
            // Before the swap chain is decided on (review finding B-7): the
            // presenter's "triple-diag: on" says that it was proxied.
            LOGI("triple-diag: [debug] triple_diag=1 in triple-screen mode: if the bridge proxies the game's swap "
                 "chain, it keeps frame generation off and logs CSP's DLSS evaluates (\"triple-diag: on\" below)");
        } else {
            LOGI("triple-diag: [debug] triple_diag=1, but video.ini [CAMERA] MODE is %s, not TRIPLE: nothing to log",
                 s->compat.camera_mode ? s->compat.camera_mode->c_str() : "unset");
        }
    }
    // In VR the bridge starts nothing (FidelityFX, the camera section), as
    // when it is disabled.
    const BridgeStart plan = PlanBridgeStart(c.enabled, s->compat);
    if (plan.vr) LOGI("bridge: stays off for this session: %s", plan.reason.c_str());

    // The FidelityFX runtime is loaded only for an enabled bridge outside VR:
    // disabled means the game runs as without the mod. Its two DLLs sit in
    // <data_dir>\amd (amd_fidelityfx_loader_dx12.dll and
    // amd_fidelityfx_framegeneration_dx12.dll).
    if (plan.start) {
        // Spec 6.6: the camera section exists before CSP's Lua app opens it.
        std::string camErr;
        if (CameraChannel::Get().Create(&camErr)) {
            LOGI("camera: section %s created", ToUtf8(CameraChannel::Get().SectionName()).c_str());
        } else {
            LOGW("camera: %s; frame generation gets no camera", camErr.c_str());
        }
        const std::wstring ffxDir = s->data_dir + L"\\amd";
        FfxRuntime::Get().SetOptions(c.ffx_bypass_hooks, c.fg_provider, c.amdxc_unhook);
        s->ffx_ok = FfxRuntime::Get().Init(ffxDir, &s->ffx_error);
        if (s->ffx_ok) {
            LOGI("FidelityFX: loaded from %s", ToUtf8(ffxDir).c_str());
        } else {
            LOGW("FidelityFX: not available: %s", s->ffx_error.c_str());
        }
        // The frame generation backend: AMD FSR unless fg_backend=xefg asks for Intel's, and that one falls
        // back to FSR when its libraries are missing or it fails to start (the presenter's fallback).
        if (s->ffx_ok) s->backend = &FfxRuntime::Get();
        if (c.fg_backend == FgBackendChoice::XeFg) {
            s->xefg_requested = true;
            XeFgOptions xo;
            xo.depthInverted = c.xefg_depth_inverted;
            xo.mvJittered = c.xefg_mv_jittered;
            xo.unlock = c.xefg_unlock;
            // The chain is created for up to 4X (3 generated frames): the panel's 2X/3X/4X buttons switch within
            // it without a new chain, and the library lowers this to what it allows.
            xo.maxGenerated = 3;
            std::vector<std::wstring> xdirs;
            if (!c.xefg_dir.empty()) xdirs.push_back(ToWide(c.xefg_dir));
            xdirs.push_back(s->game_dir + L"\\OptiScaler");
            xdirs.push_back(s->data_dir + L"\\xess");
            xdirs.push_back(s->game_dir);
            s->xefg_ok = XeFgRuntime::Get().Init(xdirs, xo, &s->xefg_error);
            if (s->xefg_ok) {
                s->backend = &XeFgRuntime::Get();
                LOGI("XeFG: fg_backend=xefg: Intel XeSS frame generation is the backend (experimental); AMD FSR "
                     "stays the fallback");
            } else {
                s->backend_note = "Intel XeFG is not available (" + s->xefg_error + ")" +
                                  (s->ffx_ok ? ": using AMD FSR" : "");
                LOGW("XeFG: %s", s->backend_note.c_str());
            }
        }
        LOGI("frame generation backend: %s", s->backend ? s->backend->DisplayName() : "none");
    } else {
        s->ffx_error = plan.vr ? "not loaded: VR" : "not loaded: the bridge is disabled";
        LOGI("FidelityFX: %s", s->ffx_error.c_str());
    }

    s->possible = plan.start && s->backend != nullptr;
    if (!plan.start) {
        s->reason = plan.reason;
    } else if (!s->backend) {
        s->reason = s->xefg_requested && !s->xefg_ok ? "Intel XeFG: " + s->xefg_error + "; FidelityFX: " + s->ffx_error
                                                     : "FidelityFX: " + s->ffx_error;
    }
    if (s->possible) {
        LOGI("bridge: possible; compatibility is checked per swap chain");
    } else {
        LOGI("bridge: not possible: %s", s->reason.c_str());
    }
    SetUpPanel(*s);
}

}  // namespace

BridgeMode BridgeModeFromPath(const std::wstring& modulePath) {
    const size_t sep = modulePath.find_last_of(L"\\/");
    const std::wstring file = sep == std::wstring::npos ? modulePath : modulePath.substr(sep + 1);
    constexpr wchar_t kDxgi[] = L"dxgi.dll";
    return CompareStringOrdinal(file.c_str(), static_cast<int>(file.size()), kDxgi, -1, TRUE) == CSTR_EQUAL
               ? BridgeMode::Standalone
               : BridgeMode::Proxy;
}

const char* BridgeModeName(BridgeMode mode) { return mode == BridgeMode::Standalone ? "standalone" : "proxy"; }

BridgeStart PlanBridgeStart(bool enabled, const CompatInputs& compat) {
    BridgeStart b;
    if (!enabled) {
        b.reason = "disabled in ac-fsrfg.ini";
        return b;
    }
    b.reason = VrRefusal(compat.camera_mode);
    b.vr = !b.reason.empty();
    b.start = !b.vr;
    return b;
}

std::string BannerLine() {
    return std::string("ac-fsrfg ") + ACDB_VERSION +
           " (AMD FSR Frame Generation for Assetto Corsa with CSP, DX11 to DX12 bridge)";
}

std::string GameFolderDxgiLine(bool loaded, bool isThisBridge, const std::string& path, const std::string& version) {
    if (isThisBridge) return "dxgi.dll: " + path + " is this bridge (standalone), not ReShade";
    if (loaded) return "ReShade: " + path + ", version " + version;
    return "ReShade: dxgi.dll is not loaded from the game folder";
}

void SetBridgeModule(HMODULE module) { g_module.store(module); }

HMODULE BridgeModule() { return g_module.load(); }

const BootstrapState& BootstrapRunOnce() {
    try {
        std::call_once(g_once, [] {
            try {
                Run(&g_state);
            } catch (...) {
                g_state.possible = false;
                g_state.reason = "bootstrap failed with an exception";
                LOGE("bootstrap failed with an exception; the bridge passes through");
            }
        });
    } catch (...) {
        // call_once itself failed; g_state keeps possible == false.
    }
    return g_state;
}

}  // namespace acdb
