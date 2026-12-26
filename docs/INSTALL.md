[![English](https://img.shields.io/badge/lang-English-blue)](INSTALL.md) [![Русский](https://img.shields.io/badge/lang-Русский-red)](INSTALL.ru.md)

# How to install ac-fsrfg

It takes about 10 minutes, most of it for OptiScaler.

ac-fsrfg is a fork of [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) by flopsy2iqq for **AMD Radeon** cards. The installer works the same way as the original's. **With an NVIDIA RTX card, use [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) and its [install guide](https://github.com/flopsy2iqq/ac-dlssg/blob/main/docs/INSTALL.md) instead.**

## What you need

- An **AMD Radeon RX 6000 series or newer** (RDNA 2, 3 or 4). RDNA 4 (RX 9000) uses AMD's machine-learning frame generation, RDNA 2 and 3 use the analytical one. Intel's XeFG, an optional second backend, runs on Radeon cards too.
- **Windows 10 or 11.** The Microsoft Visual C++ 2015-2022 x64 runtime, which almost every gaming PC has.
- **Assetto Corsa** with a recent **Custom Shaders Patch (CSP)**, running in **DX11**, windowed or borderless.
- **[OptiScaler](https://github.com/optiscaler/OptiScaler)** in the game folder. It gives CSP the DLSS interface that the mod reads depth and motion vectors from. Install it **as `WINMM.dll`** (see step 2).
- Nothing to download besides the zip: AMD's DLLs are inside it.

## Install

1. **Close the game.**
2. **Install OptiScaler first**, following [its own instructions](https://github.com/optiscaler/OptiScaler), into the game folder (the one with `acs.exe`). One rule for this mod: name OptiScaler's DLL **`WINMM.dll`**, not `dxgi.dll`. `dxgi.dll` is the file ac-fsrfg itself uses, and two mods cannot both be that file. In `OptiScaler.ini`, leave `[FrameGen] FGInput = auto` and `FGOutput = auto`: OptiScaler's own frame generation must stay off.
3. **Download** `ac-fsrfg-amd-0.2.6.zip` from the [latest release](https://github.com/ghostnappa2345-dot/ac-fsrfg/releases/latest).
4. **Unpack it.** Right-click the zip and choose **Extract All**.
5. **Double-click `install.bat`.**
   - A window opens with the game folder the installer found selected: check it and click **Select folder** (or choose the folder with `acs.exe`). **Cancel** stops without changing anything.
   - If Windows asks "Do you want to allow this app to make changes?", click **Yes**. It only asks when the game folder needs it (a game under `C:\Program Files` does).
   - Wait until the window says it is done, then press **Enter**.
   - Done. You can now delete the unpacked folder and the zip. Everything the mod needs, its uninstaller too, is in the game folder (`ac-fsrfg`).
   - The installer refuses while the game runs, without CSP, with Windows **Smart App Control** on (it blocks the unsigned DLL) and next to a `dxgi.dll` that is neither ReShade nor an earlier ac-fsrfg. It says which one it found. Files it replaces are backed up in `ac-fsrfg\install\backup`.
6. **Turn on the DLSS upscaler before you start the game.** The mod reads depth and motion vectors from CSP's DLSS call.
   - In Content Manager, open Settings, then Custom Shaders Patch, and click **ADJUSTMENTS** (under Graphics) in the list on the left.
   - Under **Upscaling**, tick **Active** and set **Method** to **NVIDIA DLSS**. This works on a Radeon because OptiScaler answers CSP's DLSS calls and runs FSR or XeSS behind them. **EXTRA FX** (also under Graphics) must be active too.
   - Turn **MSAA off**: in Content Manager, open Settings, then Assetto Corsa, then Video, and set **Anti-aliasing** (MSAA) to **Off**. The game's own video menu starts at x2 and has no Off, so use Content Manager for this. With MSAA on, frame generation stays off. (`[experimental] msaa=1` in `ac-fsrfg\ac-fsrfg.ini` tries MSAA anyway; it is untested, see the README.)
   - **Using DLAA** (Quality: **DLAA (100%)**)? Then also untick **FXAA** there, or moving things can leave a ghost trail (a tip from the original mod's guide). Keep **Enable post-processing effects** ticked.
7. **Start the game** as usual and drive. Frame generation turns on by itself.

## Check that it works

- Press **Ctrl+F10** while driving. Frame generation switches off, and pressing it again switches it back on.
- Open the **AC FSR FG** window from CSP's app bar: in the game, move the mouse to the right edge of the screen, the app bar slides out, and click the AC FSR FG logo. It shows whether frame generation is on, the base fps and the output fps, and it has the settings. If frame generation is off, it says why.
- CSP's own FPS counter shows only the real frames. The output fps in the window is what is presented. With AMD's frame generation (2X) it should be about double.

## Something is wrong?

The window's status line and `<game>\ac-fsrfg\logs\bridge.log` say what is going on. The README's sections "If frame generation does not start" and "If generated frames look wrong" list every message. The usual ones:

- **The window says "Bridge not running":** the mod's `dxgi.dll` is not the one the game loads. The usual cause is OptiScaler installed as `dxgi.dll`, which replaced it (or replaced ReShade's `dxgi.dll`). Rename OptiScaler's DLL to `WINMM.dll` and run `install.bat` again.
- **The window says "Passing the game through: the device is not a D3D11 device":** OptiScaler's own frame generation is on. In `OptiScaler.ini`, section `[FrameGen]`, set `FGInput = auto` and `FGOutput = auto`, save, restart the game.
- **"CSP upscaler is not DLSS":** step 6, set the upscaler to NVIDIA DLSS.
- **"MSAA is on", "HDR", "exclusive fullscreen":** turn them off. The game must run windowed or borderless.
- **No depth buffer or no motion vectors, or "no NGX provider found":** nothing in the game answers CSP's DLSS calls. OptiScaler (`WINMM.dll` and its `OptiScaler` folder) has to be in the game folder, exactly once. A working `bridge.log` says `NGX hook: installed on 2 module(s): WINMM.dll, _nvngx.dll`.
- **The window shows another state than the game does:** a stray copy of `dxgi.dll` lies next to another program (the Downloads folder, a tool's folder). Delete it. Since 0.2.2 the mod ignores every program except `acs.exe`.
- **Generated frames shimmer or slide:** try the switches `fsr_jitter_sign` and `fsr_flip_mv` in `ac-fsrfg\ac-fsrfg.ini`, one at a time (see the README).
- **Crash when frame generation starts:** see the OptiScaler hook notes in the README's requirements (`EnableFfxInputs`, `UseFfxInputs`, `FGOutput = nofg`, `fg_provider=1`).
- **A mod that hooks CSP's DLSS calls** (DLSS 5 Bridge, RenoDX DLSS5) cannot run together with this one.
- **VR** is not supported.
- **Ask for help:** close the game, open the game folder, open `ac-fsrfg` and double-click **`collect-logs.bat`**. Attach the zip it makes next to it to a [new issue](https://github.com/ghostnappa2345-dot/ac-fsrfg/issues/new). Bugs in the bridge, the CSP app or the capture logic may be the original's too: [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) is where that code comes from.

## Update

Download the new zip, unpack it and double-click its `install.bat`, as above. It replaces the old version by itself and keeps your `ac-fsrfg.ini`.

## Uninstall

1. **Open the game folder.** In Steam, right-click **Assetto Corsa**, choose **Manage**, then **Browse local files**.
2. **Open the `ac-fsrfg` folder** and double-click **`uninstall.bat`**.
3. Wait until the window says it is done, then press **Enter**. It removes the files the install put there, puts ReShade.ini back, restores a file the install replaced and removes the `ac-fsrfg` folder itself, with your settings and logs. To keep those, run `uninstall.bat -KeepSettings` from a command prompt. OptiScaler stays: it is a separate project.
