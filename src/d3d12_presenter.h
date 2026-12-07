#pragma once
// D3D12 side of the bridge: device, queue, flip-model swap chain on the game
// window (Streamline's proxy chain in production, a plain chain without
// Streamline in unit tests), shared back buffer, fences, stall watchdog, GPU
// timing and per-second statistics (spec 6.4, 7, 9).
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <memory>
#include <string>
#include <vector>

#include "config.h"
#include "fence_pair.h"
#include "gpu_timers.h"
#include "stall_watchdog.h"

namespace acdb {

// ReShade's private IID for unwrapping its proxies (source/com_utils.hpp).
// {7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42}
extern const GUID IID_ReShadeUnwrappedObject;

class FgBackend;
class CameraChannel;
class NgxEvaluateSink;
class PanelStatusChannel;
class PanelControlChannel;

// What FactoryHook knows from the bootstrap (M3). The defaults are what the
// unit tests need: no NGX hook, the process-wide camera channel.
struct PresenterEnvironment {
    // Install NgxHook once per process (first presenter) and attach this
    // presenter's capture coordinator with NgxHook::SetSink.
    bool install_ngx_hook = false;
    bool allow_stretching = false;  // dxgi_tweaks.ini ALLOW_STRETCHING=1 (runtime aspect test)
    // The triple-screen diagnostics run (TripleDiagActive, triple_diag.h):
    // FSR FG stays off, and CSP's DLSS evaluates are logged.
    bool triple_diag = false;
    // Experimental triple-screen frame generation runs (TripleFgActive): the
    // gate lets triple-screen mode through, and the panel shows a note.
    bool triple_fg = false;
    const CameraChannel* camera = nullptr;  // nullptr: CameraChannel::Get()
    // Spec 6.9, the in-game panel: the status section the presenter publishes
    // into and the control section it reads the Lua app's requests from, and
    // ac-fsrfg.ini for "Save as default". nullptr (the default, and the unit
    // tests') publishes nothing and reads no request.
    PanelStatusChannel* status = nullptr;
    const PanelControlChannel* control = nullptr;
    std::wstring config_path;
};

struct PresenterCreateInfo {
    ID3D11Device* device11 = nullptr;   // CSP's native device
    HWND hwnd = nullptr;                // the game window
    DXGI_SWAP_CHAIN_DESC1 game_desc{};  // CSP's requested desc
    // The initialised frame generation backend (AMD FSR or Intel XeFG) creates
    // the D3D12 chain; nullptr keeps the plain D3D12 chain (production never
    // proxies without one).
    FgBackend* fg = nullptr;
    Config config;              // M3: start_with_fg, hotkey, camera switches, FSR FG policy
    PresenterEnvironment env;   // M3
};

// AMD frame generation path (the FidelityFX runtime), differences from the
// plain path:
//  - creation: native D3D12CreateDevice, the direct queue on it, the DXGI
//    factory of the adapter; then FgBackend::CreateSwapChain creates the
//    D3D12 chain (R8G8B8A8_UNORM, flip-model) through AMD's swap chain
//    replacement, always with the frame-latency waitable flag (AMD's advice).
//    Shared resources, fences, allocators and command lists use the same
//    device and queue. The frame generation context is created with the first
//    frame that has inputs (its creation flags come from CSP's DLSS feature)
//    and again when the display size or those flags change.
//  - frames: per Present, the gate decides (DecideFg, see below); with frame
//    generation on, Prepare records depth, motion vectors and the camera on
//    the frame's command list, Configure(enabled, frameID) sets the state for
//    the Present, and the Present generates the frame. With it off, Configure
//    (disabled) keeps the frame ids rising and the chain presents the game's
//    frames only. The runtime's lock covers Prepare, Configure and Present.
//  - shutdown and swap chain changes: Configure(disabled) (it waits for the
//    generated frames in flight), destroy the frame generation context; for
//    the final release also destroy the swap chain context, then release the
//    chain. There is no frame token, Reflex or latency marker: the chain's
//    waitable object paces the CPU.
//
// Frame generation (M3):
//  - creation: when the runtime is not loaded and config.proxy_without_fg is 0,
//    creation fails, and the chain passes through to the game's own. Both
//    paths create CaptureSlots on the device pair and a CaptureCoordinator;
//    with env.install_ngx_hook the first presenter of the process installs
//    NgxHook, and every presenter attaches its coordinator (SetSink) as the
//    last step of creation and detaches it first thing in the destructor.
//  - PresentFrame: NgxHook::ProcessPendingRescan first; the hotkey (Ctrl+F10
//    by default, only while the game window is in the foreground) toggles
//    frame generation; the coordinator's frame ends (EndFrame); the D3D12
//    queue's wait for the Present's value V also covers the capture, whose
//    copy precedes V's signal on the immediate context; the gate (DecideFg)
//    with BuildFrameParams (frame N-1's snapshot as prev, the subrect as the
//    render size when the camera's aspect differs by more than 0.5%, reset
//    when originShift changed or frame N-1 had no frame generation inputs)
//    and the video memory guard decide frame generation for this Present.
//    A failed context creation, Prepare or Configure keeps it off and is
//    retried by itself (FgFailureRetry), or at the next toggle or resize.
//  - Resize, SetFullscreenState, ResizeTarget: frame generation off and its
//    context destroyed; the camera latch restarts.
//  - stalls: entering stalled mode turns frame generation off.
//  - fg_multiplier: only 2 (one generated frame between two real ones).
//
class D3D12Presenter {
public:
    // Order (spec 6.4, without the Streamline steps of M2):
    //  1. adapter = IDXGIDevice(device11)->GetAdapter; its LUID.
    //  2. D3D12CreateDevice (resolved at runtime from System32\d3d12.dll) on
    //     that adapter at D3D_FEATURE_LEVEL_12_0. If the result answers
    //     QueryInterface(IID_ReShadeUnwrappedObject), use the unwrapped device.
    //  3. Direct command queue.
    //  4. factory = adapter->GetParent(IDXGIFactory4). Tearing support from
    //     IDXGIFactory5::CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING).
    //  5. CreateSwapChainForHwnd(queue, hwnd, desc) under InternalCallScope,
    //     desc = game size, R8G8B8A8_UNORM, BufferCount 3, FLIP_DISCARD,
    //     STRETCH, ALPHA_MODE_IGNORE, Flags = ALLOW_TEARING if supported, plus
    //     FRAME_LATENCY_WAITABLE_OBJECT when the game's desc has it (M1 only:
    //     it paces the game like its own chain would; M2 drops it, because
    //     Streamline's pacer must not be starved, spec 6.3). Latency 1 until
    //     SetMaximumFrameLatency.
    //  6. MakeWindowAssociation(hwnd, NO_WINDOW_CHANGES | NO_ALT_ENTER).
    //  7. FencePair, shared back buffer (created on device11 with
    //     MISC_SHARED | MISC_SHARED_NTHANDLE, BIND_RENDER_TARGET |
    //     BIND_SHADER_RESOURCE, opened with OpenSharedHandle), per-buffer
    //     command allocators and lists, GpuTimer11/12, StallWatchdog started.
    //  8. Logs the render adapter's local video memory (IDXGIAdapter3::
    //     QueryVideoMemoryInfo(0, LOCAL)): "presenter: VRAM (local) budget
    //     <b> MiB, usage <u> MiB". The per-second stats line ends with
    //     "vram_mib=<usage>/<budget>" (n/a when the adapter cannot tell).
    // Any failure releases everything and returns nullptr with *error set. On
    // the Streamline path, a failure after SetDevice first calls
    // StreamlineRuntime::Shutdown (after the drain, before any release, as in
    // the destructor): Streamline must be shut down before the device it was
    // given is destroyed, and every later chain then passes through.
    static std::unique_ptr<D3D12Presenter> Create(const PresenterCreateInfo& info, std::string* error);
    ~D3D12Presenter();  // CPU-signals pending_wait, drains (500 ms max), stops the watchdog, releases

    // One CSP frame (spec 7 steps 4-7 without Streamline):
    //  - stall handling first (TakeStallPending / stalled mode / 4 s rule);
    //  - ctx4->Wait(shared11, previous frame value) so the shared texture is
    //    free, record pending_wait; CopyResource(shared tex, source) bracketed
    //    by GpuTimer11; ctx4->Signal(shared11, V); ctx->Flush();
    //  - queue->Wait(shared12, V); idx = chain->GetCurrentBackBufferIndex();
    //    wait until progress >= the value recorded for idx (500 ms max, then
    //    stall path); reset allocator/list; barrier back buffer PRESENT ->
    //    COPY_DEST; CopyResource(back buffer, shared tex) bracketed by
    //    GpuTimer12; barrier back; Close; Execute;
    //  - Present with PlanPresent(cspSync, cspFlags, tearing, windowed,
    //    fgOn=false, fgVsyncSupported=true);
    //  - V' = Next(); queue->Signal(shared12, V'); queue->Signal(progress, V');
    //    record V' for idx and as the value the next frame's ctx4->Wait uses;
    //  - waitable chain: CPU-wait (500 ms max) on its frame-latency object, so
    //    that the game starts its next frame when DXGI would let it. A timeout
    //    while the queue is behind takes the stall path.
    // Returns the Present HRESULT (or the device error in the stopped state).
    HRESULT PresentFrame(ID3D11DeviceContext* ctx, ID3D11Texture2D* source, UINT cspSync, UINT cspFlags);

    // The game's frame latency (1..16) for the D3D12 chain's waitable object.
    // No-op when the chain has none.
    void SetMaximumFrameLatency(UINT latency);

    // DXGI_PRESENT_TEST semantics (spec 6.3): the last device error if any;
    // else DXGI_STATUS_OCCLUDED if the last real Present returned it and
    // IsIconic(hwnd); else S_OK. No D3D12 call.
    HRESULT TestPresent() const;

    // Drains (500 ms, then stall path), releases every back-buffer reference,
    // ResizeBuffers(3, w, h, R8G8B8A8_UNORM, chain flags), re-fetches buffers,
    // recreates the shared back buffer when the size changed.
    HRESULT Resize(UINT width, UINT height);

    HRESULT SetFullscreenState(BOOL fullscreen, IDXGIOutput* target);
    HRESULT GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target);
    HRESULT ResizeTarget(const DXGI_MODE_DESC* params);
    IDXGISwapChain4* Chain() const { return chain_.Get(); }
    bool Stopped() const { return stopped_; }
    bool HasLatencyWaitable() const;
    bool UsesFrameGeneration() const;  // created with the FidelityFX runtime

    // M3. The capture coordinator NgxHook reports to (tests feed it directly).
    NgxEvaluateSink* CaptureSink() const;
    // The FidelityFX runtime is loaded (frame generation can start).
    bool DlssgSupported() const;
    // Counts since creation, the per-second stats fields' totals (tests).
    struct FgTotals {
        uint32_t captures = 0;          // Presents paired with a capture
        uint32_t camera_fresh = 0;      // ... whose camera snapshot was fresh
        uint32_t tagged = 0;            // Presents whose tags and constants Streamline accepted
        uint32_t fg_frames = 0;         // Presents with FSR FG on
        uint32_t double_evaluates = 0;  // frames with more than one counted evaluate
    };
    FgTotals Totals() const;

    // Multi frame generation (spec 6.8): asks for 2X, 3X or 4X. Thread-safe;
    // applied on the presenting thread at the start of the next PresentFrame
    // (the last request before it wins). False, with a WARN and nothing
    // changed, for anything but 2, 3 and 4.
    bool SetFgMultiplier(int multiplier);
    struct FgMultiplierStatus {
        unsigned requested = 2;  // config.fg_multiplier, then SetFgMultiplier
        unsigned used = 2;       // what the FSR FG options carry (fg_mult in the stats line)
        uint32_t framesMax = 0;  // Streamline's numFramesToGenerateMax; 0 until it was queried
        bool maxKnown = false;   // framesMax is Streamline's answer (0 then means a failed query: 2X only)
        std::string note;        // why used < requested (the clamp and the video memory fallback); empty otherwise
    };
    // The presenting thread's view (tests, and the status the panel shows).
    FgMultiplierStatus FgMultiplier() const;

private:
    D3D12Presenter() = default;
    // (Implementation-private members are declared in the .cpp task.)
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Microsoft::WRL::ComPtr<IDXGISwapChain4> chain_;
    bool stopped_ = false;
};

}  // namespace acdb
