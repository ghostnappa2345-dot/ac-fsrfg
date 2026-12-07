# ac-fsrfg: AMD FSR Frame Generation for Assetto Corsa

Frame generation for Assetto Corsa (DX11 + Custom Shaders Patch) on **AMD Radeon** GPUs, using AMD's
**FidelityFX Frame Generation** (FidelityFX SDK 2.x).

**This is a fork of [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) by [flopsy2iqq](https://github.com/flopsy2iqq)**
(GPL-3.0), ported to AMD. The DX11 to DX12 bridge, the CSP camera app and the capture logic are flopsy2iqq's
work; this fork replaces the NVIDIA Streamline / DLSS-G runtime, the NVIDIA driver tricks (dlssg_for_sm86,
MFG-Unlocker, Smooth Motion handling, NVAPI profile) and the NVIDIA-only checks with AMD's FFX API. The source
code is open under the same GPL-3.0. **With an NVIDIA RTX card, use the original
[ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) instead.**

> **Status:** tested by the author on a Radeon RX 9060 XT (AMD FSR and Intel XeFG) and reported running on an
> RX 6500 XT (2X). Other cards are untested. Expect to read `ac-fsrfg\logs\bridge.log` and to adjust the
> tuning switches below when something looks wrong. Please send the log (`collect-logs.bat`) when something
> does not work.

## How it works

Assetto Corsa renders with DX11. FSR frame generation is a DX12 feature that needs the game's final
image, depth, motion vectors and camera. The bridge sits between the game and DXGI:

1. It replaces the game's swap chain with a proxy. The game still draws into a DX11 back buffer.
2. It reads depth, motion vectors and jitter from CSP's DLSS call (CSP's DLSS upscaler, see requirements),
   and the camera from a small CSP Lua app (`apps\lua\AcFsrfg`).
3. It copies the frame, depth and motion vectors to a DX12 device through shared textures and fences.
4. It presents through AMD's frame generation swap chain (`ffxCreateContext` on a DX12 swap chain), which
   inserts one generated frame between two real ones: **2X** output.

## Requirements

- Windows 10/11, AMD Radeon RX 6000 series or newer (RDNA 2/3/4). RDNA 4 uses the machine-learning
  frame generation; RDNA 2/3 use AMD's analytical path. Hardware-accelerated GPU scheduling (HAGS) is
  recommended on Windows 11, not required.
- Assetto Corsa with Custom Shaders Patch (recent build), running in **DX11**, windowed or borderless
  (exclusive fullscreen, HDR, MSAA, VR and CSP's custom rendering modes are refused).
- **CSP's DLSS upscaler must be active** (`[FSR] ACTIVE=1`, `OLD_IMPLEMENTATION=3` in
  `graphics_adjustments.ini`; Content Manager: Custom Shaders Patch > Graphics adjustments > upscaling =
  DLSS). The bridge reads depth and motion vectors from that call. On a Radeon this means an
  **OptiScaler** setup that provides the NGX/DLSS interface for CSP (the bridge hooks CSP's NGX calls
  in whichever module answers them, including OptiScaler's). Set CSP's DLSS mode to DLAA/Quality as you
  like; the upscaler itself can be OptiScaler's FSR/XeSS.
- OptiScaler puts detours on the FidelityFX functions this mod calls; the mod steps around them
  (`ffx_bypass_hooks=1`). If the game still crashes when frame generation starts, set in `OptiScaler.ini`
  `[Inputs] EnableFfxInputs = false` and `UseFfxInputs = false`, and `[FrameGen] FGOutput = nofg` (its XeFG
  stays unloaded), and try `fg_provider=1` in `ac-fsrfg\ac-fsrfg.ini`.
  OptiScaler also hooks the AMD driver's own interfaces (`Amdxc64Hooks`); the mod puts them back before frame
  generation starts (`amdxc_unhook=1`). `Fsr4DoNotLoadAmdxc64` does not stop those hooks.
- In Content Manager: Anti-aliasing **Off**.

No NVIDIA files are needed or installed. AMD's DLLs need the Microsoft Visual C++ 2015-2022 x64 runtime (almost every gaming PC has it). The AMD DLLs (`amd_fidelityfx_loader_dx12.dll`,
`amd_fidelityfx_framegeneration_dx12.dll`, from the FidelityFX SDK, MIT license) are in the package.

## Install

Unzip the package anywhere, run `install.bat`, pick the Assetto Corsa folder. It installs:

| File | Where |
|------|-------|
| bridge | `<game>\dxgi.dll` (no ReShade) or `<game>\ac-fsrfg.dll` as ReShade's `[PROXY] ProxyLibrary` |
| AMD DLLs | `<game>\ac-fsrfg\amd\` |
| settings | `<game>\ac-fsrfg\ac-fsrfg.ini` |
| CSP app | `<game>\apps\lua\AcFsrfg` |
| uninstaller, log collector | `<game>\ac-fsrfg\uninstall.bat`, `collect-logs.bat` |

It refuses while the game runs, without CSP, with Windows Smart App Control on (it blocks the unsigned
DLL), and next to a `dxgi.dll` that is neither ReShade nor an earlier ac-fsrfg. Replaced files are backed
up in `<game>\ac-fsrfg\install\backup`.

The installer finds the game through Steam; if it does not (or the game is not from Steam) it opens a folder
window. To skip that, run it from a command prompt: `install.bat -GameDir "D:\Games\assettocorsa"`.

## Use

Start the game. The in-game window: move the mouse to the right screen edge, click the **AC FSR FG** logo
in CSP's app bar. It shows base fps, output fps and why frame generation is off if it is. **Ctrl+F10**
toggles frame generation.

Frame pacing: leave the game on its normal frame limit (or VSync off); the bridge uses the swap chain's
waitable object. If the output fps does not roughly double the base fps, see the log.

## If generated frames look wrong

The bridge gets motion vector and jitter conventions from CSP's DLSS call, and these have not been
verified against FSR on real hardware. In `ac-fsrfg.ini` try, one at a time (restart the game):

- `fsr_jitter_sign=1` instead of `-1`: shimmering or doubled edges while the camera moves.
- `fsr_flip_mv=1`: generated frames slide against the real motion.
- `camera_flip_handedness=1` or `camera_negate_side=1`: the camera lies in a rotated or mirrored frame
  (rare; the generated frames wobble when turning).

The HUD is part of the game's image, so FSR interpolates it too; thin text can shimmer on generated frames.

## If frame generation does not start

Open `<game>\ac-fsrfg\logs\bridge.log` (or the window's status line). Common reasons:

- `CSP upscaler is not DLSS`: set the upscaler as described in the requirements.
- `MSAA is on`, `HDR`, `exclusive fullscreen`, `OLD_SWAPCHAIN=1`: turn them off.
- `FidelityFX: not available: missing ...amd_fidelityfx_...dll`: the AMD DLLs are not in `<game>\ac-fsrfg\amd`.
- `ffxCreateContext ... returned ...`: the runtime refused the swap chain or device; send the log.
- `NGX hook: installation failed` or no `fg: first frame inputs prepared`: CSP made no DLSS evaluate; check
  Extra FX is on and the DLSS upscaler is active.
- `NGX hook: no NGX provider found in this process` (about ten seconds after the first frame): nothing in the game
  provides DLSS, so there are no depth or motion vectors to capture. OptiScaler (`WINMM.dll` and its
  `OptiScaler` folder) has to be installed in the game folder, and DLSS has to be the upscaler in CSP's graphics
  settings. A working log says `NGX hook: installed on 2 module(s): WINMM.dll, _nvngx.dll`.
- Window or log says `no capture: the DLSS call carried no depth buffer` (or `no motion vectors`): the DLSS call
  arrived without inputs. The line `ngx probe before ...` in `bridge.log` shows it (`Depth{... v=0}`). Usually a
  second or older OptiScaler install is answering instead of the one in the game folder; keep exactly one.
- The window shows another state than the game does, or `bridge.log` says `belongs to the bridge of process N`:
  a copy of `dxgi.dll` is lying next to another program (the Downloads folder, a tool's folder). Since 0.2.2 the
  bridge ignores every program except `acs.exe`; with 0.2.1 or earlier, delete that stray `dxgi.dll`.
- A mod that already hooks CSP's NGX functions (DLSS 5 Bridge, RenoDX DLSS5) cannot run together with this.
- Window says **Passing the game through: the device is not a D3D11 device; OptiScaler's own frame generation is
  probably on** (log: `pass-through: the device is not a D3D11 device ...`; older versions stop after "D3D11
  device"): OptiScaler's own frame generation is on and gives the game a DX12 swap chain. In
  `OptiScaler.ini`, section `[FrameGen]`, set `FGInput = auto` and `FGOutput = auto` (the default), save, and
  restart the game. The window of OptiScaler (Insert) has the same switches, but the ini is the sure way.

## Intel XeFG (experimental, optional)

AMD's frame generation makes 2X only. The window's **Frame generation library** buttons (or
`fg_backend=xefg` in `ac-fsrfg.ini`) switch the mod to Intel's XeSS frame generation (XeFG), which runs on
Radeon GPUs too and can make **3X and 4X** when its `libxess_fg.dll` allows more than one generated frame.
The choice applies after a restart of the game. AMD FSR stays the default and the fallback: if XeFG cannot
start, the mod runs FSR for that session and `bridge.log` says why.

- XeFG needs `libxess_fg.dll` and `libxell.dll` (Intel's XeSS SDK; not part of this package). The mod uses
  the copies OptiScaler already loaded (a patched `libxess_fg.dll` is what unlocks 3X and 4X on a non-Intel
  GPU); otherwise it looks in `xefg_dir`, `<game>\OptiScaler`, `<game>\ac-fsrfg\xess` and the game folder.
  Intel's own unpatched copies make 2X only; the window then says so and hides 3X and 4X.
- OptiScaler's `[FrameGen] FGOutput = nofg` may keep it from loading those two DLLs. Then put them in one of
  the folders above.
- XeFG fixes its depth and motion vector conventions when it starts: `xefg_depth_inverted` and
  `xefg_mv_jittered` in `ac-fsrfg.ini` (defaults `0` and `0` for CSP's DLSS inputs). The log warns if the
  game's inputs disagree with them.
- This path follows Intel's documentation and sample. It has run on one Radeon (RX 9060 XT: 2X, 3X and 4X
  presented without errors); other cards are untested. If it crashes or looks wrong, switch back to AMD FSR
  (window or `fg_backend=fsr`) and send `collect-logs.bat`.

## No-mod alternative

AMD's driver-level **AFMF** (Adrenalin > Gaming > Graphics > AMD Fluid Motion Frames) works with any game
and needs none of this, at lower quality and with no access to motion vectors.

## Uninstall

`<game>\ac-fsrfg\uninstall.bat`. It removes the files the install put there, puts ReShade.ini back and
restores a file the install replaced.

## Build

MSVC 2022 and CMake 3.24+: `cmake -S . -B build -A x64` then `cmake --build build --config Release`. The
shader is compiled by the Windows SDK's `fxc`, or at start-up by `d3dcompiler_47.dll` when `fxc` is
missing. The package's DLL was cross-compiled with Zig/MinGW (`tools/zbuild.sh`), not with MSVC.

## License and credits

GPL-3.0 with the open-shaders modding exceptions (`LICENSE`, `EXCEPTIONS.md`), as the original.
This project is a fork of [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) by
[flopsy2iqq](https://github.com/flopsy2iqq); the original design and code are theirs (see
`THIRD_PARTY_NOTICES.txt`). AMD FidelityFX SDK: MIT. Intel XeSS frame generation: Intel's SDK (see
`THIRD_PARTY_NOTICES.txt`). OptiScaler is a separate project. This is not an AMD, NVIDIA or Intel product.
