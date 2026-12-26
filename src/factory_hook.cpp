#include "factory_hook.h"

#include <d3d11.h>
#include <intrin.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <string>
#include <type_traits>

#include "adapter_caps.h"
#include "bootstrap.h"
#include "compat.h"
#include "diag_util.h"
#include "gpu_info.h"
#include "internal_call.h"
#include "log.h"
#include "panel_status.h"
#include "proxy_swapchain.h"
#include "fg_backend.h"
#include "ffx_runtime.h"
#include "xefg_runtime.h"
#include "triple_diag.h"
#include "vtable_patch.h"

using Microsoft::WRL::ComPtr;

namespace acdb {
namespace {

using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*,
                                                        IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
                                                               const DXGI_SWAP_CHAIN_DESC1*,
                                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                               IDXGISwapChain1**);
using PFN_CreateSwapChainForCoreWindow = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*,
                                                                     const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
                                                                     IDXGISwapChain1**);
using PFN_CreateSwapChainForComposition = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*,
                                                                      const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
                                                                      IDXGISwapChain1**);

std::atomic<PFN_CreateSwapChain> g_orig_create{nullptr};
std::atomic<PFN_CreateSwapChainForHwnd> g_orig_hwnd{nullptr};
std::atomic<PFN_CreateSwapChainForCoreWindow> g_orig_core{nullptr};
std::atomic<PFN_CreateSwapChainForComposition> g_orig_comp{nullptr};

std::mutex g_install_mu;
bool g_install_done = false;  // guarded by g_install_mu
std::atomic<bool> g_installed{false};
std::atomic<void**> g_hooked_vtable{nullptr};

// Diagnostics (GitHub issue 10): the external CreateSwapChain and
// CreateSwapChainForHwnd calls are numbered; every main-window call and the
// first kDiagOtherCalls others are described at INFO with their caller,
// window and device, then with what they returned. Internal calls are not
// counted.
constexpr int kDiagOtherCalls = 4;
// XeFG could not start in this session: every later chain takes AMD FSR (no retry loop at every resize).
std::atomic<bool> g_xefg_failed{false};

std::atomic<int> g_diag_calls{0};
std::atomic<int> g_diag_other_calls{0};

struct DiagCall {
    int number = 0;          // "#<number>" in the log
    bool described = false;  // a main-window call, or one of the first kDiagOtherCalls others
};

DiagCall CountDiagCall(bool mainWindow) {
    DiagCall c;
    c.number = ++g_diag_calls;
    c.described = mainWindow || ++g_diag_other_calls <= kDiagOtherCalls;
    return c;
}

void DiagDescribeCall(const char* api, const DiagCall& c, bool mainWindow, const void* caller, HWND hwnd,
                      IUnknown* device) {
    if (!c.described) return;
    try {
        LOGI("diag: %s #%d%s from %s: window %s", api, c.number, mainWindow ? " (main window)" : "",
             ModuleAddressText(caller).c_str(), DescribeWindow(hwnd).c_str());
        ComPtr<ID3D11Device> device11;
        if (device)
            device->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(device11.GetAddressOf()));
        if (device11) {
            LOGI("diag: %s #%d device %s", api, c.number, DescribeD3D11Device(device11.Get()).c_str());
        } else {
            LOGI("diag: %s #%d device %p is not a D3D11 device (vtable %s)", api, c.number,
                 static_cast<void*>(device), VtableModuleText(device).c_str());
        }
    } catch (...) {
    }
}

void DiagDescribeResult(const char* api, const DiagCall& c, HRESULT hr, const char* by, IUnknown* chain) {
    if (!c.described) return;
    try {
        LOGI("diag: %s #%d returned 0x%08lX from %s, swap chain %p (vtable %s)", api, c.number,
             static_cast<unsigned long>(hr), by, static_cast<void*>(chain),
             chain ? VtableModuleText(chain).c_str() : "none");
    } catch (...) {
    }
}

// Stores the original before the slot changes, because another thread may
// enter the hook as soon as the slot is patched. Fn comes from the atomic
// only: the hooks are noexcept, a different function type.
template <typename Fn>
bool PatchSlot(void** vtable, size_t index, std::type_identity_t<Fn> hook, std::atomic<Fn>* original) {
    void* const current = vtable[index];
    if (current == reinterpret_cast<void*>(hook)) return true;
    original->store(reinterpret_cast<Fn>(current));
    void* const previous = PatchVtableSlot(vtable, index, reinterpret_cast<void*>(hook));
    if (!previous) {
        original->store(nullptr);
        return false;
    }
    if (previous != current) original->store(reinterpret_cast<Fn>(previous));
    return true;
}

// DXGI semantics: a zero Width or Height takes the window's client size.
void ResolveSize(HWND hwnd, DXGI_SWAP_CHAIN_DESC1* desc) {
    if (desc->Width != 0 && desc->Height != 0) return;
    RECT rc{};
    if (!hwnd || !GetClientRect(hwnd, &rc)) return;
    if (desc->Width == 0) desc->Width = static_cast<UINT>(rc.right - rc.left);
    if (desc->Height == 0) desc->Height = static_cast<UINT>(rc.bottom - rc.top);
}

std::string ToUtf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n) - 1);
    return s;
}

RenderAdapter AdapterOf(ID3D11Device* device) {
    RenderAdapter a;
    if (!device) {
        a.error = "the device is not a D3D11 device";
        return a;
    }
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    HRESULT hr = device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter);
    DXGI_ADAPTER_DESC d{};
    if (SUCCEEDED(hr)) hr = adapter->GetDesc(&d);
    if (FAILED(hr)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "IDXGIDevice::GetAdapter/GetDesc failed: 0x%08lX", static_cast<unsigned long>(hr));
        a.error = buf;
        return a;
    }
    a.known = true;
    a.luid = d.AdapterLuid;
    a.vendor_id = d.VendorId;
    a.device_id = d.DeviceId;
    a.description = ToUtf8(d.Description);
    return a;
}

// Hardware-accelerated GPU scheduling, from the registry, logged with the
// render adapter for every main-window swap chain. AMD's frame pacing is tuned
// for it on Windows 11 but does not need it, so it never refuses a chain.
void LogRenderAdapter(const RenderAdapter& adapter, bool hagsRegistryOn) {
    if (adapter.known) {
        LOGI("render adapter: %s, vendor 0x%04X device 0x%04X, LUID %s; HAGS %s (registry HwSchMode)",
             adapter.description.c_str(), adapter.vendor_id, adapter.device_id, LuidText(adapter.luid).c_str(),
             hagsRegistryOn ? "on" : "off");
    } else {
        LOGI("render adapter: unknown (%s); HAGS %s (registry HwSchMode)", adapter.error.c_str(),
             hagsRegistryOn ? "on" : "off");
    }
    if (!hagsRegistryOn)
        LOGW("HAGS is off: AMD's frame pacing works best with Hardware-accelerated GPU scheduling on (Windows 11, "
             "Settings > System > Display > Graphics > Default graphics settings); frame generation runs without it");
}

// Spec 6.9: the game's main window passes through; the panel shows why.
void PublishPassThrough(const std::string& reason, const RenderAdapter& adapter) {
    PanelStatusChannel::Get().Update([&](StatusLayout& s) {
        s.bridgeState = kPanelPassThrough;
        s.fgOn = 0;
        s.fgPaused = 0;
        s.rtx30 = 0;  // NVIDIA-only fields of the panel layout, unused here
        s.rtx40 = 0;
        CopyText(s.gpuName, adapter.known ? adapter.description : std::string());
        CopyText(s.reason, reason);
        CopyText(s.stateReason, reason);
    });
}

// Decides, and on "proxy" creates the ProxySwapChain. False means the caller
// passes through. Exceptions propagate to the hook, which also passes through.
bool TryProxy(IDXGIFactory2* self, IUnknown* device, HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& requested,
              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGISwapChain1** out) {
    ProxyDecisionInputs in;
    in.internal_call = IsInternalCall();
    ComPtr<ID3D11Device> device11;
    in.is_d3d11_device =
        device &&
        SUCCEEDED(device->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(device11.GetAddressOf()))) &&
        device11;
    in.is_main_window = IsMainGameWindow(hwnd);
    const BootstrapState& bs = BootstrapRunOnce();
    in.bootstrap_possible = bs.possible;

    DXGI_SWAP_CHAIN_DESC1 desc = requested;
    ResolveSize(hwnd, &desc);

    CompatResult compat;
    std::string adapterReason;
    RenderAdapter adapter;
    if (in.is_main_window) {
        // CSP's own adapter: any GPU that runs D3D12 works with AMD's frame
        // generation; the registry's HAGS state is logged only.
        adapter = AdapterOf(device11.Get());
        adapterReason = RenderAdapterRefusal(adapter);
        in.adapter_ok = adapterReason.empty();
        LogRenderAdapter(adapter, bs.compat.hags_on);
        // Files come from the bootstrap; add-ons may have loaded since.
        CompatInputs ci = bs.compat;
        ci.dlss5_bridge_file = LoadedDlss5BridgeFile();
        ci.dlss5_bridge_loaded = !ci.dlss5_bridge_file.empty();
        ci.renodx_dlss5_loaded = GetModuleHandleW(L"renodx-dlss5.addon64") != nullptr;
        compat = EvaluateCompat(ci, desc.Width, desc.Height);
        in.compat_ok = compat.ok;
    }
    in.runtime_shut_down = bs.backend ? bs.backend->IsShutDown() : FfxRuntime::Get().IsShutDown();

    const bool proxy = ShouldProxy(in);
    const std::string reason = proxy ? std::string() : PassThroughReason(in, bs.reason, adapterReason, compat.reason);
    const LogLevel level = in.is_main_window ? LogLevel::Info : LogLevel::Debug;
    LogWrite(level,
             "CreateSwapChainForHwnd: hwnd %p%s, %ux%u format %d, %u buffers, swap effect %d, flags 0x%X, samples %u, "
             "%s: %s%s",
             static_cast<void*>(hwnd), in.is_main_window ? " (main window)" : "", desc.Width, desc.Height,
             static_cast<int>(desc.Format), desc.BufferCount, static_cast<int>(desc.SwapEffect), desc.Flags,
             desc.SampleDesc.Count,
             fullscreenDesc ? "fullscreen desc" : "no fullscreen desc", proxy ? "proxy" : "pass-through: ",
             reason.c_str());
    if (!proxy) {
        if (in.is_main_window) PublishPassThrough(reason, adapter);
        return false;
    }

    ComPtr<IDXGISwapChain1> created;
    std::string error;
    HRESULT hr = E_FAIL;
    {
        // Everything the proxy creates (D3D12 device, chains) must not re-enter our hooks.
        InternalCallScope internal;
        // bootstrap_possible implies a backend: AMD FSR, or Intel XeFG when ac-fsrfg.ini asks for it and its
        // libraries were found. After an XeFG failure in this session it is FSR again.
        FgBackend* backend = bs.backend;
        if (g_xefg_failed.load() && bs.ffx_ok) backend = &FfxRuntime::Get();
        // M3: CSP's DLSS evaluates reach the presenter through NgxHook; the
        // camera is the process-wide channel the bootstrap created.
        PresenterEnvironment env;
        env.install_ngx_hook = true;
        env.allow_stretching = bs.compat.allow_stretching.value_or(0) == 1;
        env.triple_diag = TripleDiagActive(bs.config.triple_diag, bs.compat.camera_mode);
        env.triple_fg = TripleFgActive(bs.config.triple_fg, bs.config.triple_diag, bs.compat.camera_mode);
        // Spec 6.9: only a process that owns the panel's status reads its requests.
        if (PanelStatusChannel::Get().Owned()) {
            env.status = &PanelStatusChannel::Get();
            if (PanelControlChannel::Get().Ready()) env.control = &PanelControlChannel::Get();
        }
        env.config_path = bs.config_path;
        hr = ProxySwapChain::Create(self, device11.Get(), hwnd, desc, fullscreenDesc, bs.config, backend,
                                    created.GetAddressOf(), &error, env);
        if ((FAILED(hr) || !created) && backend && backend != &FfxRuntime::Get() && bs.ffx_ok) {
            // XeFG did not start (the XeLL or XeFG context, the swap chain): AMD FSR takes over.
            const std::string why = error.empty() ? std::string("no details") : error;
            LOGW("%s could not start (%s); falling back to AMD FSR for this session", backend->DisplayName(),
                 why.c_str());
            g_xefg_failed.store(true);
            const std::string note = std::string(backend->DisplayName()) + " could not start (" + why +
                                     "): using AMD FSR";
            PanelStatusChannel::Get().Update([&](StatusLayout& st) { CopyText(st.backendNote, note); });
            created.Reset();
            error.clear();
            hr = ProxySwapChain::Create(self, device11.Get(), hwnd, desc, fullscreenDesc, bs.config,
                                        &FfxRuntime::Get(), created.GetAddressOf(), &error, env);
        }
    }
    if (FAILED(hr) || !created) {
        LOGE("proxy swap chain creation failed (0x%08lX): %s; passing through", static_cast<unsigned long>(hr),
             error.empty() ? "no details" : error.c_str());
        PublishPassThrough(error.empty() ? std::string("the proxy swap chain could not be created") : error, adapter);
        return false;
    }
    LOGI("proxy swap chain created %ux%u", desc.Width, desc.Height);
    *out = created.Detach();
    return true;
}

// The legacy CreateSwapChain description as the DXGI 1.2 pair the proxy takes.
void LegacyToDesc1(const DXGI_SWAP_CHAIN_DESC& d, DXGI_SWAP_CHAIN_DESC1* out, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs) {
    *out = {};
    out->Width = d.BufferDesc.Width;
    out->Height = d.BufferDesc.Height;
    out->Format = d.BufferDesc.Format;
    out->SampleDesc = d.SampleDesc;
    out->BufferUsage = d.BufferUsage;
    out->BufferCount = d.BufferCount;
    out->Scaling = DXGI_SCALING_STRETCH;
    out->SwapEffect = d.SwapEffect;
    out->AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    out->Flags = d.Flags;
    *fs = {};
    fs->RefreshRate = d.BufferDesc.RefreshRate;
    fs->ScanlineOrdering = d.BufferDesc.ScanlineOrdering;
    fs->Scaling = d.BufferDesc.Scaling;
    fs->Windowed = d.Windowed;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                              IDXGISwapChain** swapChain) noexcept {
    const auto original = g_orig_create.load();
    if (!original) return DXGI_ERROR_INVALID_CALL;
    const bool external = !IsInternalCall();
    if (external && desc) {
        // The game's own window at INFO: with MSAA, CSP's chain is not a
        // flip-model one, and the sample count shows it.
        LogWrite(IsMainGameWindow(desc->OutputWindow) ? LogLevel::Info : LogLevel::Debug,
                 "CreateSwapChain (legacy): hwnd %p%s, %ux%u, windowed %d, swap effect %d, samples %u: pass-through",
                 static_cast<void*>(desc->OutputWindow), IsMainGameWindow(desc->OutputWindow) ? " (main window)" : "",
                 desc->BufferDesc.Width, desc->BufferDesc.Height, desc->Windowed ? 1 : 0,
                 static_cast<int>(desc->SwapEffect), desc->SampleDesc.Count);
    }
    const HWND hwnd = desc ? desc->OutputWindow : nullptr;
    DiagCall diag;  // diagnostics (GitHub issue 10)
    if (external) {
        const bool mainWindow = IsMainGameWindow(hwnd);
        diag = CountDiagCall(mainWindow);
        DiagDescribeCall("CreateSwapChain (legacy)", diag, mainWindow, _ReturnAddress(), hwnd, device);
    }
    // [experimental] msaa=1: with MSAA the game's chain is a legacy, multisampled one. The proxy takes it like a
    // CreateSwapChainForHwnd chain: the game renders into a private multisampled buffer 0 that is resolved on
    // every Present. Without msaa=1 (or without samples) the legacy chain passes through as before.
    if (external && self && desc && swapChain && hwnd && desc->SampleDesc.Count > 1 && IsMainGameWindow(hwnd) &&
        BootstrapRunOnce().config.msaa) {
        try {
            ComPtr<IDXGIFactory2> factory2;
            if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(factory2.GetAddressOf()))) && factory2) {
                DXGI_SWAP_CHAIN_DESC1 desc1{};
                DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
                LegacyToDesc1(*desc, &desc1, &fullscreen);
                LOGI("msaa: the main window's legacy CreateSwapChain (%u samples) is handled like "
                     "CreateSwapChainForHwnd ([experimental] msaa=1)", desc->SampleDesc.Count);
                IDXGISwapChain1* proxy = nullptr;
                if (TryProxy(factory2.Get(), device, hwnd, desc1, &fullscreen, &proxy)) {
                    *swapChain = proxy;
                    DiagDescribeResult("CreateSwapChain (legacy)", diag, S_OK, "the proxy", proxy);
                    return S_OK;
                }
            } else {
                LOGW("msaa: the factory has no IDXGIFactory2; the legacy chain passes through");
            }
        } catch (...) {
            LOGE("CreateSwapChain hook: unexpected exception in the MSAA path; passing through");
        }
    }
    const HRESULT hr = original(self, device, desc, swapChain);
    if (external) {
        NotePassThroughDevice(device, hwnd, diag.number);
        DiagDescribeResult("CreateSwapChain (legacy)", diag, hr, "the original",
                           SUCCEEDED(hr) && swapChain ? *swapChain : nullptr);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* device, HWND hwnd,
                                                     const DXGI_SWAP_CHAIN_DESC1* desc,
                                                     const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
                                                     IDXGIOutput* restrictToOutput,
                                                     IDXGISwapChain1** swapChain) noexcept {
    const auto original = g_orig_hwnd.load();
    if (!original) return DXGI_ERROR_INVALID_CALL;
    const bool external = !IsInternalCall();
    DiagCall diag;  // diagnostics (GitHub issue 10)
    if (external) {
        const bool mainWindow = IsMainGameWindow(hwnd);
        diag = CountDiagCall(mainWindow);
        DiagDescribeCall("CreateSwapChainForHwnd", diag, mainWindow, _ReturnAddress(), hwnd, device);
    }
    // Invalid arguments are left for DXGI to report.
    if (external && self && desc && hwnd && swapChain) {
        try {
            IDXGISwapChain1* proxy = nullptr;
            if (TryProxy(self, device, hwnd, *desc, fullscreenDesc, &proxy)) {
                *swapChain = proxy;
                DiagDescribeResult("CreateSwapChainForHwnd", diag, S_OK, "the proxy", proxy);
                return S_OK;
            }
        } catch (...) {
            LOGE("CreateSwapChainForHwnd hook: unexpected exception; passing through");
        }
    }
    const HRESULT hr = original(self, device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain);
    if (external) {
        NotePassThroughDevice(device, hwnd, diag.number);
        DiagDescribeResult("CreateSwapChainForHwnd", diag, hr, "the original",
                           SUCCEEDED(hr) && swapChain ? *swapChain : nullptr);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForCoreWindow(IDXGIFactory2* self, IUnknown* device, IUnknown* window,
                                                           const DXGI_SWAP_CHAIN_DESC1* desc,
                                                           IDXGIOutput* restrictToOutput,
                                                           IDXGISwapChain1** swapChain) noexcept {
    const auto original = g_orig_core.load();
    if (!original) return DXGI_ERROR_INVALID_CALL;
    if (!IsInternalCall()) LOGD("CreateSwapChainForCoreWindow: pass-through");
    return original(self, device, window, desc, restrictToOutput, swapChain);
}

HRESULT STDMETHODCALLTYPE HookCreateSwapChainForComposition(IDXGIFactory2* self, IUnknown* device,
                                                            const DXGI_SWAP_CHAIN_DESC1* desc,
                                                            IDXGIOutput* restrictToOutput,
                                                            IDXGISwapChain1** swapChain) noexcept {
    const auto original = g_orig_comp.load();
    if (!original) return DXGI_ERROR_INVALID_CALL;
    if (!IsInternalCall()) LOGD("CreateSwapChainForComposition: pass-through");
    return original(self, device, desc, restrictToOutput, swapChain);
}

// Pass-through twins of the four hooks. Another mod (OptiScaler) puts a Microsoft Detours inline patch on the
// code of the hook functions it finds in the vtable, so every call through the slots reaches that mod first,
// including the calls AMD's SDK makes for this mod's own swap chain. While this mod creates that chain the
// slots point to these twins, whose code nobody patched, and they call the system's functions directly. The
// bodies differ on purpose (separate counters) so that the linker cannot fold them into the hooks above.
std::atomic<int> g_clean_calls[4] = {};

HRESULT STDMETHODCALLTYPE CleanCreateSwapChain(IDXGIFactory* self, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                               IDXGISwapChain** swapChain) noexcept {
    g_clean_calls[0].fetch_add(1);
    const auto original = g_orig_create.load();
    return original ? original(self, device, desc, swapChain) : DXGI_ERROR_INVALID_CALL;
}

HRESULT STDMETHODCALLTYPE CleanCreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* device, HWND hwnd,
                                                      const DXGI_SWAP_CHAIN_DESC1* desc,
                                                      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
                                                      IDXGIOutput* restrictToOutput, IDXGISwapChain1** swapChain) noexcept {
    g_clean_calls[1].fetch_add(1);
    const auto original = g_orig_hwnd.load();
    return original ? original(self, device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain)
                    : DXGI_ERROR_INVALID_CALL;
}

HRESULT STDMETHODCALLTYPE CleanCreateSwapChainForCoreWindow(IDXGIFactory2* self, IUnknown* device, IUnknown* window,
                                                            const DXGI_SWAP_CHAIN_DESC1* desc,
                                                            IDXGIOutput* restrictToOutput,
                                                            IDXGISwapChain1** swapChain) noexcept {
    g_clean_calls[2].fetch_add(1);
    const auto original = g_orig_core.load();
    return original ? original(self, device, window, desc, restrictToOutput, swapChain) : DXGI_ERROR_INVALID_CALL;
}

HRESULT STDMETHODCALLTYPE CleanCreateSwapChainForComposition(IDXGIFactory2* self, IUnknown* device,
                                                             const DXGI_SWAP_CHAIN_DESC1* desc,
                                                             IDXGIOutput* restrictToOutput,
                                                             IDXGISwapChain1** swapChain) noexcept {
    g_clean_calls[3].fetch_add(1);
    const auto original = g_orig_comp.load();
    return original ? original(self, device, desc, restrictToOutput, swapChain) : DXGI_ERROR_INVALID_CALL;
}

// Where an inline jump at the start of fn goes (outside its own module), or "" when there is none.
std::string InlineJumpTargetText(const void* fn) {
    const unsigned char* p = static_cast<const unsigned char*>(fn);
    if (!p || IsBadReadPtr(p, 16)) return {};
    const void* target = nullptr;
    if (p[0] == 0xE9) {
        int32_t rel;
        std::memcpy(&rel, p + 1, 4);
        target = p + 5 + rel;
    } else if (p[0] == 0xFF && p[1] == 0x25) {
        int32_t rel;
        std::memcpy(&rel, p + 2, 4);
        const void* const* slot = reinterpret_cast<const void* const*>(p + 6 + rel);
        if (!IsBadReadPtr(slot, 8)) target = *slot;
    } else if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0) {
        std::memcpy(&target, p + 2, 8);
    }
    return target ? ModuleAddressText(target) : std::string();
}

void** VtableOf(IUnknown* object) { return *reinterpret_cast<void***>(object); }

void Install(IUnknown* factory) {
    std::lock_guard<std::mutex> lock(g_install_mu);
    if (g_install_done) return;

    ComPtr<IDXGIFactory2> factory2;
    if (FAILED(factory->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(factory2.GetAddressOf()))) ||
        !factory2) {
        // Not a factory we can hook; a later factory gets the attempt.
        LOGW("factory hook: the factory does not implement IDXGIFactory2; not hooked");
        return;
    }
    g_install_done = true;

    void** vtable = VtableOf(factory2.Get());
    // The patch assumes one vtable for every factory interface of the class.
    ComPtr<IDXGIFactory> factory0;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory), reinterpret_cast<void**>(factory0.GetAddressOf()))) &&
        factory0 && VtableOf(factory0.Get()) != vtable) {
        LOGW("factory hook: IDXGIFactory and IDXGIFactory2 use different vtables; legacy CreateSwapChain may be missed");
    }

    const bool ok10 = PatchSlot(vtable, kSlotCreateSwapChain, &HookCreateSwapChain, &g_orig_create);
    const bool ok15 = PatchSlot(vtable, kSlotCreateSwapChainForHwnd, &HookCreateSwapChainForHwnd, &g_orig_hwnd);
    const bool ok16 =
        PatchSlot(vtable, kSlotCreateSwapChainForCoreWindow, &HookCreateSwapChainForCoreWindow, &g_orig_core);
    const bool ok24 =
        PatchSlot(vtable, kSlotCreateSwapChainForComposition, &HookCreateSwapChainForComposition, &g_orig_comp);
    if (ok15) g_hooked_vtable.store(vtable);
    g_installed.store(ok15);

    if (ok10 && ok15 && ok16 && ok24) {
        LOGI("factory hook installed on vtable %p (slots 10, 15, 16, 24)", static_cast<void*>(vtable));
    } else {
        LOGE("factory hook on vtable %p incomplete: slot 10 %s, 15 %s, 16 %s, 24 %s", static_cast<void*>(vtable),
             ok10 ? "ok" : "failed", ok15 ? "ok" : "failed", ok16 ? "ok" : "failed", ok24 ? "ok" : "failed");
    }
    // Diagnostics (GitHub issue 10): the module the factory class belongs to,
    // and the code slot 15 held before the patch (another hook installed
    // before ours would show here).
    LOGI("diag: the hooked factory vtable %p is in %s; slot 15 held %s", static_cast<void*>(vtable),
         ModuleAddressText(vtable).c_str(), ModuleAddressText(reinterpret_cast<const void*>(g_orig_hwnd.load())).c_str());
}

}  // namespace

void FactoryHookInstallOnce(IUnknown* factory) {
    if (!factory) return;
    try {
        Install(factory);
    } catch (...) {
        LOGE("factory hook installation failed with an exception");
    }
}

bool FactoryHookInstalled() { return g_installed.load(); }

FactoryHookIsolation::FactoryHookIsolation(bool enable) {
    if (!enable || !g_installed.load()) return;
    void** const vtable = g_hooked_vtable.load();
    if (!vtable) return;
    struct SlotInfo {
        size_t slot;
        void* ours;   // the hook installed at startup
        void* clean;  // its unpatched twin
    };
    const SlotInfo slots[4] = {
        {kSlotCreateSwapChain, reinterpret_cast<void*>(&HookCreateSwapChain),
         reinterpret_cast<void*>(&CleanCreateSwapChain)},
        {kSlotCreateSwapChainForHwnd, reinterpret_cast<void*>(&HookCreateSwapChainForHwnd),
         reinterpret_cast<void*>(&CleanCreateSwapChainForHwnd)},
        {kSlotCreateSwapChainForCoreWindow, reinterpret_cast<void*>(&HookCreateSwapChainForCoreWindow),
         reinterpret_cast<void*>(&CleanCreateSwapChainForCoreWindow)},
        {kSlotCreateSwapChainForComposition, reinterpret_cast<void*>(&HookCreateSwapChainForComposition),
         reinterpret_cast<void*>(&CleanCreateSwapChainForComposition)},
    };
    try {
        for (const SlotInfo& s : slots) {
            void* const current = vtable[s.slot];
            if (current == s.clean) continue;
            const std::string jump = InlineJumpTargetText(s.ours);
            LOGI("factory isolation: vtable slot %u holds %s%s%s; this mod's own swap chain creation goes through "
                 "an unpatched twin instead",
                 static_cast<unsigned>(s.slot), ModuleAddressText(current).c_str(),
                 jump.empty() ? "" : ", whose code starts with a jump to ", jump.c_str());
            void* const previous = PatchVtableSlot(vtable, s.slot, s.clean);
            if (!previous) {
                LOGW("factory isolation: slot %u could not be patched", static_cast<unsigned>(s.slot));
                continue;
            }
            vtable_ = vtable;
            slots_[swapped_] = s.slot;
            ours_[swapped_] = s.clean;
            foreign_[swapped_] = previous;
            ++swapped_;
        }
    } catch (...) {
        LOGE("factory isolation: unexpected exception");
    }
}

FactoryHookIsolation::~FactoryHookIsolation() {
    if (!vtable_) return;
    for (int i = 0; i < swapped_; ++i) {
        // Only if the slot still holds what this scope put there; anything else is a newer hook to keep.
        if (vtable_[slots_[i]] == ours_[i]) PatchVtableSlot(vtable_, slots_[i], foreign_[i]);
    }
    LOGI("factory isolation: %d slot(s) handed back; unpatched twins ran %d time(s) (CreateSwapChain %d, ForHwnd %d, "
         "ForCoreWindow %d, ForComposition %d)",
         swapped_, g_clean_calls[0].load() + g_clean_calls[1].load() + g_clean_calls[2].load() + g_clean_calls[3].load(),
         g_clean_calls[0].load(), g_clean_calls[1].load(), g_clean_calls[2].load(), g_clean_calls[3].load());
}

bool ShouldProxy(const ProxyDecisionInputs& in) {
    return !in.internal_call && in.is_d3d11_device && in.is_main_window && in.bootstrap_possible && in.compat_ok &&
           !in.runtime_shut_down && in.adapter_ok;
}

std::string RenderAdapterRefusal(const RenderAdapter& adapter) {
    if (!adapter.known) return "the adapter of CSP's device is unknown (" + adapter.error + ")";
    return {};
}

std::string PassThroughReason(const ProxyDecisionInputs& in, const std::string& bootstrapReason,
                              const std::string& adapterReason, const std::string& compatReason) {
    if (in.internal_call) return "internal call";
    if (!in.is_d3d11_device) {
        // CSP's main window only gets a non-D3D11 device when OptiScaler's own
        // frame generation (FGInput/FGOutput other than auto) moved the swap
        // chain to D3D12. Name that cause and the fix on the panel and in the log.
        if (in.is_main_window)
            return "the device is not a D3D11 device; OptiScaler's own frame generation is probably on. In "
                   "OptiScaler.ini set [FrameGen] FGInput = auto, FGOutput = auto";
        return "the device is not a D3D11 device";
    }
    if (!in.is_main_window) return "not the main game window (class acsW)";
    if (!in.bootstrap_possible) return bootstrapReason.empty() ? std::string("bridge not possible") : bootstrapReason;
    // Spec 8: once the runtime is shut down the bridge stays off for the rest of the process.
    if (in.runtime_shut_down) return "the frame generation runtime was shut down";
    if (!in.adapter_ok) return adapterReason.empty() ? std::string("unusable adapter") : adapterReason;
    if (!in.compat_ok) return compatReason;
    return {};
}

bool IsMainGameWindow(HWND hwnd) {
    if (!hwnd) return false;
    // Full-size buffer: a truncated longer name such as "acsWindow" must not match.
    wchar_t name[257] = {};
    const int n = GetClassNameW(hwnd, name, static_cast<int>(std::size(name)));
    return IsMainGameWindowClassName(name, n);
}

bool IsMainGameWindowClassName(const wchar_t* name, int length) {
    return name && length == 4 && std::wmemcmp(name, L"acsW", 4) == 0;
}

HRESULT CallOriginalCreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* device, HWND hwnd,
                                           const DXGI_SWAP_CHAIN_DESC1* desc,
                                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
                                           IDXGIOutput* restrictToOutput, IDXGISwapChain1** swapChain) {
    if (!self) return DXGI_ERROR_INVALID_CALL;
    // The saved original belongs to the patched class only; a factory of any
    // other class still has its own original in its vtable.
    const auto original = g_orig_hwnd.load();
    if (original && VtableOf(self) == g_hooked_vtable.load())
        return original(self, device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain);
    return self->CreateSwapChainForHwnd(device, hwnd, desc, fullscreenDesc, restrictToOutput, swapChain);
}

}  // namespace acdb
