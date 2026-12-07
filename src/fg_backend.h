#pragma once
// What the presenter needs of a frame generation library. Two implement it:
//  - FfxRuntime  (ffx_runtime.h): AMD FSR frame generation, the default. One
//    generated frame per real one (2X).
//  - XeFgRuntime (xefg_runtime.h): Intel XeSS frame generation (XeFG), an
//    option (fg_backend=xefg in ac-fsrfg.ini). It runs on AMD GPUs too; more
//    than one generated frame (3X, 4X) needs a libxess_fg.dll that allows it
//    (OptiScaler patches one in memory).
//
// Both create the D3D12 swap chain themselves (a proxy chain that presents the
// generated frames), take depth and motion vectors on the frame's command
// list, and are told once per frame whether the Present that follows
// generates. One process-wide instance of each; create, destroy, prepare and
// present are not thread safe: callers hold Mutex() around them.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace acdb {

// Everything frame generation needs for one frame besides the two textures.
// BuildFrameParams (frame_constants.h) fills it from the camera snapshots and
// CSP's DLSS inputs.
struct FfxFrameParams {
    float cameraPos[3] = {};
    float cameraUp[3] = {};
    float cameraRight[3] = {};
    float cameraFwd[3] = {};
    float cameraNear = 0, cameraFar = 0;
    float cameraFovY = 0;              // vertical field of view, radians
    float jitterX = 0, jitterY = 0;    // already in the sign the SDK wants, render pixels
    float mvScaleX = 0, mvScaleY = 0;  // pixelMV = mv * scale (the SDK's motionVectorScale)
    uint32_t renderW = 0, renderH = 0;
    bool reset = false;                // history is not usable: start over
    // Context creation flags (they cannot change while a context lives):
    bool depthInverted = false;
    bool mvJittered = false;       // motion vectors carry the jitter
    bool mvDisplayRes = false;     // motion vectors are display-sized, not render-sized
};

// The context creation flags FfxFrameParams asks for (FFX_FRAMEGENERATION_ENABLE_*).
uint32_t FfxCreateFlagsFor(const FfxFrameParams& p, bool asyncCompute);

struct FfxContextKey {
    uint32_t displayW = 0, displayH = 0;
    uint32_t createFlags = 0;
    bool operator==(const FfxContextKey& o) const {
        return displayW == o.displayW && displayH == o.displayH && createFlags == o.createFlags;
    }
};

class FgBackend {
public:
    virtual ~FgBackend() = default;

    // "fsr" or "xefg": the fg_backend value, for logs.
    virtual const char* Name() const = 0;
    // The name for the window and the log: "AMD FSR" / "Intel XeFG".
    virtual const char* DisplayName() const = 0;

    virtual bool Initialized() const = 0;
    virtual bool IsShutDown() const = 0;

    // The lock around create, destroy, prepare, configure and present.
    virtual std::mutex& Mutex() = 0;

    // Creates the D3D12 swap chain on the game window (replaces
    // IDXGIFactory::CreateSwapChainForHwnd). *out receives one reference.
    virtual bool CreateSwapChain(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd,
                                 const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain4** out, std::string* error) = 0;
    virtual bool HasSwapChain() const = 0;

    // The frame generation context for key on device; created when there is
    // none or the key changed. true when one exists afterwards; *recreated
    // tells that it is new (it has no history).
    virtual bool EnsureContext(ID3D12Device* device, IDXGISwapChain4* chain, const FfxContextKey& key,
                               bool* recreated, std::string* error) = 0;
    virtual bool HasContext() const = 0;

    // The context's video memory for key; false when it is not known.
    virtual bool QueryMemory(ID3D12Device* device, const FfxContextKey& key, uint64_t* totalBytes,
                             std::string* error) = 0;

    // Depth and motion vectors (shared textures in D3D12_RESOURCE_STATE_COMMON)
    // and the camera, on cmdList. The caller holds Mutex().
    virtual bool Prepare(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* depth, ID3D12Resource* mvec,
                         const FfxFrameParams& p, uint64_t frameId, std::string* error) = 0;

    // The state for the Present that follows: with enabled false the chain
    // presents the game's frames only. The caller holds Mutex().
    virtual bool Configure(IDXGISwapChain4* chain, bool enabled, uint64_t frameId, std::string* error) = 0;

    // Right after the chain's Present (still under the lock), with its result.
    virtual void OnPresented(HRESULT presentResult) { (void)presentResult; }

    // Shutdown: frame generation off and its context destroyed (waits for the
    // generated frames in flight), then the swap chain context.
    virtual void DisableAndDestroyContext(IDXGISwapChain4* chain) = 0;
    virtual void DestroySwapChainContext() = 0;
    // true: DestroySwapChainContext runs after the last reference to the chain
    // was released (XeFG); false: before (FSR).
    virtual bool DestroyAfterChainRelease() const { return false; }

    // Rises by exactly one per call; back to 0 after a swap chain was recreated.
    virtual uint64_t NextFrameId() = 0;
    virtual void ResetFrameId() = 0;

    // The most generated frames per real one that this library allows (1: 2X);
    // known once the swap chain exists. SetGeneratedFrames asks for n (1..max).
    virtual uint32_t MaxGeneratedFrames() const { return 1; }
    virtual bool SetGeneratedFrames(uint32_t n, std::string* error) {
        if (n == 1) return true;
        if (error) *error = "this frame generation makes one generated frame";
        return false;
    }

    // Frames the last Present generated (FSR: 1; XeFG: what its present status says).
    virtual uint32_t GeneratedFramesLastPresent() const { return 1; }

    // The libraries in use (path and version), logged once.
    virtual void LogLoadedModules() const = 0;
    virtual uint32_t ErrorsLogged() const = 0;
};

}  // namespace acdb
