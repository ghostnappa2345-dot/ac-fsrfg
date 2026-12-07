#pragma once
// Class-wide patch of the real DXGI factory vtable (spec 6.2).
#include <windows.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <string>

#include "adapter_caps.h"
#include "compat.h"

namespace acdb {

// Slots in the IDXGIFactory2 vtable.
constexpr size_t kSlotCreateSwapChain = 10;
constexpr size_t kSlotCreateSwapChainForHwnd = 15;
constexpr size_t kSlotCreateSwapChainForCoreWindow = 16;
constexpr size_t kSlotCreateSwapChainForComposition = 24;

// Patches the four slots of the factory's IDXGIFactory2 vtable once per
// process (later calls do nothing). Must be called before the factory is
// handed back to ReShade, so that ReShade saves our functions as originals.
// Slot 15 may proxy; slots 10, 16 and 24 pass through and log at Debug.
void FactoryHookInstallOnce(IUnknown* factory);
bool FactoryHookInstalled();

// While alive (and enabled), the four patched slots of the factory vtable point to unpatched pass-through
// twins of this mod's hooks. OptiScaler puts a Detours inline patch on the code of the hook functions it
// finds in the vtable, so a call through the slots reaches it first; through the twins the swap chain this
// mod creates for itself does not pass through its code (it would wrap that chain as the game's). The slots
// get the previous pointers back when the scope ends. Logs what it did. Does nothing when the hook is not
// installed.
class FactoryHookIsolation {
public:
    explicit FactoryHookIsolation(bool enable);
    ~FactoryHookIsolation();
    FactoryHookIsolation(const FactoryHookIsolation&) = delete;
    FactoryHookIsolation& operator=(const FactoryHookIsolation&) = delete;
    int SwappedSlots() const { return swapped_; }

private:
    void** vtable_ = nullptr;
    int swapped_ = 0;
    size_t slots_[4] = {};
    void* ours_[4] = {};
    void* foreign_[4] = {};
};

struct ProxyDecisionInputs {
    bool internal_call = false;         // IsInternalCall()
    bool is_d3d11_device = false;       // pDevice QIs to ID3D11Device
    bool is_main_window = false;        // IsMainGameWindow(hWnd)
    bool bootstrap_possible = false;    // BootstrapRunOnce().possible
    bool compat_ok = false;             // EvaluateChainCompat(...).ok
    bool runtime_shut_down = false;     // FfxRuntime::Get().IsShutDown()
    bool adapter_ok = false;            // RenderAdapterRefusal(adapter of pDevice) is empty
};
// True only when !internal_call and every other condition holds.
bool ShouldProxy(const ProxyDecisionInputs& in);

struct RenderAdapter {
    bool known = false;  // IDXGIDevice::GetAdapter and GetDesc succeeded
    LUID luid{};
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    std::string description;  // UTF-8
    std::string error;        // why not known
};

// Pure: empty when the adapter is NVIDIA (vendor 0x10DE); otherwise the
// pass-through reason:
//   "CSP renders on <description> (vendor 0xVVVV), not an NVIDIA GPU: set
//    acs.exe to High performance in Windows Settings > System > Display > Graphics,
//    and check SELECT_ADAPTER in CSP's dxgi_tweaks.ini"
// or, for an unknown adapter, "the adapter of CSP's device is unknown (<error>)".
std::string RenderAdapterRefusal(const RenderAdapter& adapter);

// Pure: why a swap chain passes through, empty when ShouldProxy(in). In
// order: internal call, not a D3D11 device, not the main window, bootstrap
// not possible (bootstrapReason), Streamline already shut down, not an NVIDIA
// adapter (adapterReason), compatibility (compatReason).
std::string PassThroughReason(const ProxyDecisionInputs& in, const std::string& bootstrapReason,
                              const std::string& adapterReason, const std::string& compatReason);

// Window class name is exactly "acsW" (case-sensitive).
bool IsMainGameWindow(HWND hwnd);
// The name test of IsMainGameWindow: name[0..length) is exactly "acsW".
// Separate because GetClassNameW reports the spelling of the session-wide
// class atom, which another process may have registered first.
bool IsMainGameWindowClassName(const wchar_t* name, int length);

// The saved original slot 15, for pass-through and for creating the hidden
// chain. Valid after FactoryHookInstallOnce.
HRESULT CallOriginalCreateSwapChainForHwnd(IDXGIFactory2* self, IUnknown* device, HWND hwnd,
                                           const DXGI_SWAP_CHAIN_DESC1* desc,
                                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,
                                           IDXGIOutput* restrictToOutput, IDXGISwapChain1** swapChain);

}  // namespace acdb
