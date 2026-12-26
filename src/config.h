#pragma once
// ac-fsrfg.ini, section [bridge] (spec 6.10). Missing keys keep their
// defaults; an invalid value keeps the default and is reported in warnings.
#include <string>
#include <vector>

#include "ini.h"
#include "log.h"

namespace acdb {

struct Hotkey {
    unsigned vk = 0x79;  // VK_F10
    bool ctrl = true;
    bool shift = false;
    bool alt = false;
};

// fg_backend: the frame generation library. FSR is the default and the fallback.
enum class FgBackendChoice { Fsr, XeFg };
const char* FgBackendChoiceName(FgBackendChoice choice);  // "fsr" / "xefg"

struct Config {
    bool enabled = true;           // enabled=1
    bool start_with_fg = true;     // start_with_fg=1
    Hotkey hotkey;                 // hotkey=ctrl+f10
    unsigned max_frame_latency = 0;  // 0 = unset; 1..16 overrides CSP's value
    LogLevel log_level = LogLevel::Info;  // log_level=error|warn|info|debug
    // M3. Camera A/B switches of spec 6.7 (FrameConstantsOptions).
    bool camera_flip_handedness = false;  // camera_flip_handedness=0|1 (flipHandedness)
    bool camera_negate_side = false;      // camera_negate_side=0|1 (negateSide)
    // When AMD frame generation cannot start (missing DLL, context creation
    // refused): 0 fails the presenter, so the chain passes through to the
    // game's own swap chain; 1 keeps the bridge's D3D12 chain without frame
    // generation.
    bool proxy_without_fg = false;  // proxy_without_fg=0|1
    // 1 sets tags and constants every frame with a capture and a fresh camera
    // even while FSR FG is unsupported or off (test app).
    bool tag_without_fg = false;  // tag_without_fg=0|1
    // Video memory guard (spec 6.11): free budget must cover the FSR FG
    // estimate plus a headroom. fg_vram_headroom_mib=auto (the default) sets
    // fg_vram_headroom_auto: the headroom follows the render adapter's budget
    // (AutoVramHeadroomMib), and a 2X shortfall within VramTightToleranceMib
    // turns FSR FG on anyway as "tight". A number 0..65536 clears it and is
    // the headroom, with the guard as before auto existed (a 512 kept FSR FG
    // off on the 4 GB RTX 3050 Ti laptop: 346 MiB free for 283 MiB). A
    // number that keeps FSR FG off where auto would run it is switched to
    // auto by the presenter and saved as auto (DecideVramHeadroom).
    bool fg_vram_headroom_auto = true;  // fg_vram_headroom_mib=auto
    unsigned fg_vram_headroom_mib = 0;  // fg_vram_headroom_mib=<MiB>, used when not auto
    // 2, 3 or 4: the frame rate multiplier asked for. AMD FSR frame generation presents one generated
    // frame between two real ones (2X): the bridge clamps a higher number to 2 there. Intel XeFG
    // (fg_backend=xefg) can generate more when its libxess_fg.dll allows it (3X and 4X).
    unsigned fg_multiplier = 2;  // fg_multiplier=2|3|4
    // The frame generation library: fsr = AMD FidelityFX (default), xefg = Intel XeSS frame generation
    // (experimental; runs on AMD GPUs too). XeFG that cannot start falls back to FSR. Applies at the next
    // start of the game.
    FgBackendChoice fg_backend = FgBackendChoice::Fsr;  // fg_backend=fsr|xefg
    // XeFG's folder for libxess_fg.dll and libxell.dll, tried after the copies that OptiScaler already loaded
    // (absolute path; empty: <game>\OptiScaler, <data_dir>\xess, the game folder).
    std::string xefg_dir;  // xefg_dir=<path>
    // XeFG's initialization flags cannot change while its swap chain lives: the game's depth and motion
    // vector conventions are settings here (Assetto Corsa: depth not inverted, motion vectors not jittered).
    bool xefg_depth_inverted = false;  // xefg_depth_inverted=0|1
    bool xefg_mv_jittered = false;     // xefg_mv_jittered=0|1
    // Intel's libxess_fg.dll allows one generated frame (2X) on a GPU that is not Intel's. With this on, the
    // bridge lifts that limit itself in the library's memory (the file is not changed), for the one build it
    // knows byte for byte, when OptiScaler or a plugin has not done it already (xefg_unlock.h).
    bool xefg_unlock = true;  // xefg_unlock=0|1
    // AMD frame generation inputs (spec 6.7). NGX's jitter reaches AMD's API
    // negated, as in AMD's reference sample (fsr_jitter_sign=-1); 1 passes it
    // as NGX gives it. fsr_flip_mv negates the motion vector scale: try it
    // when the generated frames show doubled or sliding edges. fsr_async_compute
    // lets AMD's pacing code run interpolation on the async compute queue.
    float fsr_jitter_sign = -1.0f;  // fsr_jitter_sign=-1|1
    bool fsr_flip_mv = false;       // fsr_flip_mv=0|1
    bool fsr_async_compute = false; // fsr_async_compute=0|1
    // Another mod (OptiScaler) can put detours on the ffx* exports of the FidelityFX loader this mod shares with
    // it. ffx_bypass_hooks=1 (default) makes this mod call the original code instead of going through them.
    // fg_provider picks the frame generation provider version of the SDK: auto = its choice and, when the SDK
    // refuses that one, the other providers in order; 0, 1, 2 ... = only the n-th version of the list that
    // bridge.log prints when frame generation starts (with AMD's own names).
    bool ffx_bypass_hooks = true;  // ffx_bypass_hooks=0|1
    // amdxc_unhook=1 (default): when another mod (OptiScaler) has a detour on the AMD driver's
    // AmdExtD3DCreateInterface, the original code is put back before the frame generation context
    // is created, so AMD's FidelityFX DLLs talk to the real driver interfaces.
    bool amdxc_unhook = true;  // amdxc_unhook=0|1
    // factory_isolate=1 (default): another mod (OptiScaler) patches the code of this mod's DXGI factory hooks,
    // so it sees every swap chain created through the factory. While this mod creates its own internal
    // frame generation swap chain, the factory runs unpatched twins of the hooks instead, so that the other
    // mod does not wrap that chain (overlay, flip meter, command list proxies) as if it were the game's.
    bool factory_isolate = true;  // factory_isolate=0|1
    int fg_provider = -1;          // fg_provider=auto|0..15 (-1 = auto)
    // Section [debug]. The triple-screen diagnostics of 1.3.0
    // (triple_diag.h): in triple-screen mode the bridge proxies the swap
    // chain with frame generation off and logs CSP's DLSS evaluates; 0 keeps
    // triple-screen mode refused.
    bool triple_diag = false;  // [debug] triple_diag=0|1
    // [debug] fg_synthetic_inputs=1|2: frames without a DLSS evaluate (1) or every frame (2) are generated from
    // empty depth / motion vector textures and a fixed camera. A bisection tool for crashes (1 needs no
    // OptiScaler); the picture is not right.
    // [debug] d3d12_unhook=1: another module's inline detours on the D3D12 device, queue and command list functions
    // (OptiScaler's) are undone, once, before frame generation starts. Crash hunting; it breaks what that module does.
    bool d3d12_unhook = false;
    int fg_synthetic_inputs = 0;  // 0 off, 1 only without a DLSS evaluate, 2 always (ignore the game's inputs)
    // Section [experimental]. Frame generation in triple-screen mode (1.3.0):
    // compat lets triple-screen mode through, and the CSP app writes one
    // camera for the whole frame of flat, symmetric screens; triple_diag=1
    // wins and keeps frame generation off.
    bool triple_fg = false;  // [experimental] triple_fg=0|1
    // MSAA (video.ini AASAMPLES > 1): the game's swap chain has samples, which a flip-model chain cannot have.
    // With msaa=1 the proxy gives the game a private multisampled buffer 0 and resolves it into the shared
    // texture on every Present, and compat no longer refuses MSAA. Untested in the wild; off by default.
    bool msaa = false;  // [experimental] msaa=0|1
    std::vector<std::string> warnings;    // human-readable parse problems
};

// Accepts "ctrl+f10", "Ctrl+Shift+G", "alt+5", "f9". Key names: F1..F24,
// A..Z, 0..9. Modifiers: ctrl, shift, alt. Case-insensitive, no spaces.
bool ParseHotkey(const std::string& text, Hotkey* out);

Config ParseConfig(const IniFile& ini);
// Defaults when the file is missing.
Config LoadConfig(const std::wstring& path);

}  // namespace acdb
