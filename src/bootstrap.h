#pragma once
// One-time start-up on the first CreateDXGIFactory* call (spec 6.10).
// "possible" means: enabled in the config and the FidelityFX runtime loaded
// from <data_dir>\amd. Compatibility is evaluated per swap chain in
// FactoryHook, because it needs the swap chain size and the module state at
// that moment.
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "compat.h"
#include "config.h"

namespace acdb {

class FgBackend;

// How the bridge is loaded. Standalone: it is the process's dxgi.dll (in the
// game folder, without ReShade), bound by the loader for acs.exe, d3d11.dll,
// D3D12 and Streamline alike. Proxy: any other file name, i.e. ReShade's
// [PROXY] ProxyLibrary, or a test loading it by path.
enum class BridgeMode { Proxy, Standalone };

// Standalone when the file name part of modulePath is "dxgi.dll"
// (case-insensitive); Proxy otherwise, including for an empty path.
BridgeMode BridgeModeFromPath(const std::wstring& modulePath);
const char* BridgeModeName(BridgeMode mode);  // "standalone" or "proxy"

// The start banner's first line in bridge.log: "ac-fsrfg <ACDB_VERSION>
// (<what the bridge does>)", with no milestone text.
std::string BannerLine();

// The banner line about the game folder's dxgi.dll. isThisBridge: that file
// is this module (standalone), which is never called ReShade.
std::string GameFolderDxgiLine(bool loaded, bool isThisBridge, const std::string& path, const std::string& version);

// What the bootstrap starts (pure): the FidelityFX runtime and the camera
// section only when the bridge is enabled and the game is not in VR
// (VrRefusal); otherwise the game passes through with reason, "disabled in
// ac-fsrfg.ini" first.
struct BridgeStart {
    bool start = false;
    bool vr = false;     // VrRefusal refused (the bridge is enabled)
    std::string reason;  // empty when start
};
BridgeStart PlanBridgeStart(bool enabled, const CompatInputs& compat);

struct BootstrapState {
    bool possible = false;
    BridgeMode mode = BridgeMode::Proxy;  // from BridgeModule()'s file name
    std::string reason;         // why not possible; empty when possible
    Config config;
    std::wstring game_dir;      // directory of the host exe
    std::wstring data_dir;      // <game_dir>\ac-fsrfg
    std::wstring config_path;   // <data_dir>\ac-fsrfg.ini (read here; the panel's "Save as default" writes it)
    std::wstring docs_ac_dir;   // DocumentsAcDir()
    CompatInputs compat;        // files + registry HAGS read at bootstrap; module flags re-read and
                                // HAGS taken from the render adapter per swap chain (FactoryHook)
    bool ffx_ok = false;              // FfxRuntime::Init succeeded
    std::string ffx_error;            // why not, for the log and the decision line
    // Frame generation backend (fg_backend in ac-fsrfg.ini). AMD FSR (ffx_ok) is the default and the fallback;
    // XeFG is tried only when asked for.
    bool xefg_requested = false;      // fg_backend=xefg
    bool xefg_ok = false;             // XeFgRuntime::Init found the libraries
    std::string xefg_error;           // why not
    FgBackend* backend = nullptr;     // what the bridge starts with: XeFG when asked for and found, else FSR
    std::string backend_note;         // empty, or why XeFG is not the backend ("falling back to AMD FSR")
};

void SetBridgeModule(HMODULE module);
HMODULE BridgeModule();

// Runs once (std::call_once): loads <data_dir>\ac-fsrfg.ini, moves the
// previous run's <data_dir>\logs\bridge.log to bridge.prev.log, opens
// bridge.log at the configured level, logs a banner (bridge version
// ACDB_VERSION, host exe path, the bridge module and its mode ("mode:
// standalone: ..." or "mode: proxy: ..."), Windows build, the versions of
// version.dll and of the game folder's dxgi.dll (ReShade, or in standalone
// mode this bridge, GameFolderDxgiLine) and dwrite.dll (CSP), all DXGI
// adapters with vendor/device IDs, LUID, vendor and driver version), reads
// CompatInputs and logs them. Then, only when the config enables the bridge
// and the game is not in VR: CameraChannel::Get().Create (a failure is logged
// and leaves frame generation without a camera) and FfxRuntime::Get().Init(
// <data_dir>\amd) (a disabled bridge never loads FidelityFX: ffx_error is
// then "not loaded: the bridge is disabled", or "not loaded: VR" when
// PlanBridgeStart refused for VR, whose reason is then VrRefusal's);
// possible = enabled && ffx_ok, reason "disabled in ac-fsrfg.ini" or
// "FidelityFX: <error>" otherwise. Last, whether or not the bridge is enabled
// (spec 6.9): the panel's status and control sections
// (PanelStatusChannel::Get().Create and PanelControlChannel::Get().Create);
// when this process owns the status it publishes the bootstrap's part of it
// (mode, the config's switches and hotkey) with bridgeState kPanelNotLoaded
// ("waiting for the game's swap chain"), or kPanelPassThrough with the reason
// when the bridge is not possible, and logs "panel: status section <name> and
// control section <name> ready"; a status section of another process's bridge
// is logged at INFO and left alone.
// Must not be called from DllMain. Adapters are enumerated through
// GetSystemDxgi() under InternalCallScope.
const BootstrapState& BootstrapRunOnce();

}  // namespace acdb
