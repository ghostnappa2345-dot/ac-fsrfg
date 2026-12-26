# Changelog

## [0.2.6]

### Added
- **XeFG 3X and 4X on a Radeon without a second mod doing the unlocking: `xefg_unlock=1` in `ac-fsrfg.ini`
  (default).** Intel's `libxess_fg.dll` allows one generated frame (2X) on a GPU that is not Intel's.
  OptiScaler patches the neighbouring `libxell.dll` but not `libxess_fg.dll` unless OptiScaler itself runs XeFG
  (`FGOutput = XeFG`), so with this mod's XeFG backend the library still reported 1 and 3X and 4X stayed off. The
  mod now changes four places in the code of the `libxess_fg.dll` it loaded, in memory only (the file on disk is
  not touched), the same kind of change OptiScaler and the XeFGUnlock plugin make. It only does so for the build
  it knows (1.3.1.78, PE time stamp `0x69CB0F4D`, image size `0x15ED000`) and only while every one of those
  places still holds the original code; a mixed or unknown state changes nothing. Every change is read back and
  undone if it did not stick. `bridge.log` lines starting `xefg: unlock:` say what happened. On an RX 9060 XT
  the log then shows `the library allows 3 generated frame(s) per real one (up to 4X)` and `fg_mult=4` with no
  failed frames and no stalls.

### Changed
- The log line and the window text that said OptiScaler patches `libxess_fg.dll` when it loads it are replaced
  by the actual reason 3X and 4X are off (unlock switched off, unknown build, code already modified, unlock
  failed).
- The `[experimental] msaa=1` start-up line and the README say that the private multisampled buffer exists
  when the game's swap chain really is multisampled, not always.

### Known
- Above 2X the mod does not space the generated frames the way OptiScaler's XeFG output does, so 3X and 4X can
  look less even than 2X. Not measured yet.

## [0.2.5]

### Added
- **[Experimental, off by default] MSAA: `[experimental] msaa=1` in `ac-fsrfg.ini`.** MSAA makes the game's swap
  chain a multisampled one, which a flip-model chain cannot be, so the bridge used to refuse it ("MSAA is on").
  With `msaa=1` the compat rule lets it through, the game's `CreateSwapChain` of the main window (legacy, with
  samples) goes to the proxy like a `CreateSwapChainForHwnd` chain, the hidden chain gives the game a private
  multisampled buffer 0 (the flip chain stays single-sampled and unused), and the presenter resolves it with
  `ResolveSubresource` into the shared texture instead of `CopyResource`. Multisampled depth or motion vectors in
  CSP's DLSS call are still refused ("MSAA sources are not supported"), and the log says so. Written without a
  way to run the game: untested.

### Changed
- The "MSAA is on" reason now names `msaa=1` as the other way out.

## [0.2.4]

### Fixed
- **Frame generation never started on some setups: `ffxCreateContext(frame generation) returned
  FFX_API_RETURN_ERROR_PARAMETER (6)` with `fg_provider=auto`.** Reported on an RX 9060 XT (driver 32.0.31044.16,
  FidelityFX DLLs from OptiScaler's folder) where the SDK listed the providers `4.0.1` and `3.1.6`: its own choice
  was refused and `fg_provider=1` (3.1.6) worked. With `fg_provider=auto` the other providers are now tried one
  by one when the SDK's own choice fails, the first one that works is used (and remembered for the next context),
  and `bridge.log` says so. A provider set by number in the ini is still used alone, as before.

### Changed
- `bridge.log` now names the provider each frame generation context really uses (`fsr: frame generation provider in
  use: id 0x... '4.0.2'`), also with `fg_provider=auto`, and every failed try.
- README, `ac-fsrfg.ini` and the install guide describe the error 6 case.

## [0.2.3]

### Changed
- **Credit and link to the original in every place.** AC FSR FG is a fork of
  [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) by flopsy2iqq, and now says so in the README (top and
  credits), `THIRD_PARTY_NOTICES.txt`, the installer, the AC FSR FG window (a line and a link at the bottom),
  the CSP app's description and the first lines of `bridge.log`.
- README: the status note no longer says "untested on real hardware"; it names the cards the mod has run on.
- The source is published as a GitHub fork of the original repository (GPL-3.0, as before).
- **README redesigned and an install guide added.** A banner and button row at the top (the layout follows the
  original's README), a Russian README, and `docs/INSTALL.md` / `docs/INSTALL.ru.md`: the original's install guide
  adapted for this fork (OptiScaler as `WINMM.dll`, `install.bat`, the Content Manager settings, the common problems).
- No change to how frame generation works.

## [0.2.2]

### Fixed
- **The bridge now does nothing in any program except `acs.exe`.** Windows loads a `dxgi.dll` from a program's own
  folder first, so a stray copy of the bridge (for example next to a downloaded tool) was loaded there, ran the
  whole startup, and took over the window's status and the camera sections before the game started. The window
  then showed another process's state, or "belongs to the bridge of process N" appeared in the log. Outside
  `acs.exe` the bridge now forwards to the system DXGI and creates no log, data folder, hook or shared memory.

### Changed
- The pass-through message "the device is not a D3D11 device" now says the likely cause and the fix in the window
  and in `bridge.log`: OptiScaler's own frame generation is on; set `[FrameGen] FGInput = auto` and
  `FGOutput = auto` in `OptiScaler.ini`.
- Clearer NGX diagnostics. If no NGX provider is hooked ten seconds after the first frame, the log says so once and
  names what to check (OptiScaler in the game folder, DLSS selected in CSP). A DLSS call without depth or motion
  vectors now reads "the DLSS call carried no depth buffer" (or "no motion vectors") and points to the
  `ngx probe` line in the log, instead of "NGX reported no depth".
- README: three new troubleshooting entries for the cases above.

## [0.2.1]

### Fixed
- **The installer no longer stops with "Cannot find drive. A drive with the name 'D' does not exist".** Steam
  lists every library folder it has ever known; when one of them is on a drive that is not connected (or was
  removed), PowerShell's `Join-Path` failed before the game folder was even looked for. `install.bat`,
  `uninstall.bat` and `collect-logs.bat` now skip such libraries, find the game in the others, and open the folder
  window if none has it. With 0.2.0 or earlier the workaround is `install.bat -GameDir "<path to assettocorsa>"`.
- The log collector that the installer puts into `<game>\ac-fsrfg` now bundles the newest three crash reports, like
  the one next to `install.bat` (the installed copy of 0.2.0 still took only one).

### Changed
- README: new entry for the window message "Passing the game through: the device is not a D3D11 device". It means
  OptiScaler's own frame generation is on (`[FrameGen] FGInput` and `FGOutput` in `OptiScaler.ini`) and gives the
  game a DX12 swap chain; set both to `auto` and restart.
- README: the XeFG path has now run on a Radeon (RX 9060 XT: 2X, 3X and 4X presented without errors); other cards
  are untested.
- No change to `ac-fsrfg.dll` except the version number.

## [0.2.0]

### Added
- **Intel XeFG as a second frame generation library (experimental).** `fg_backend=xefg` in `ac-fsrfg.ini`, or the
  new **Frame generation library** buttons in the AC FSR-FG window (AMD FSR | Intel XeFG, applied after a restart of
  the game). AMD FSR stays the default. XeFG runs on Radeon GPUs and supports `fg_multiplier` 2, 3 and 4 when the
  `libxess_fg.dll` in use allows more than one generated frame; the 3X and 4X buttons appear in the window then.
- XeFG uses the `libxess_fg.dll` and `libxell.dll` that OptiScaler already loaded (its patched copy is what allows
  3X and 4X on a non-Intel GPU), else the files in `xefg_dir`, `<game>\OptiScaler`, `<game>\ac-fsrfg\xess` or the game
  folder. The libraries are not part of this package (Intel's SDK headers are MIT licensed and bundled in `source`
  only).
- If XeFG cannot start (libraries missing, XeLL or XeFG refuses the GPU or driver, swap chain creation fails), the
  mod falls back to AMD FSR for that session and says why in `bridge.log` and in the window.
- New keys `fg_backend`, `xefg_dir`, `xefg_depth_inverted`, `xefg_mv_jittered`; `fg_multiplier` accepts 2..4 (AMD FSR
  runs a higher number as 2X, as before).

### Changed
- The window shows the 3X/4X buttons whenever the running library reports it can make them (XeFG with a patched
  `libxess_fg.dll`); with AMD FSR nothing changes.
- Not run on a Radeon yet: the XeFG path follows Intel's documentation and sample. If anything looks wrong or
  crashes, choose AMD FSR in the window (or `fg_backend=fsr`); 0.1.16 stays the known-good version.

## [0.1.16]

### Changed
- The AC FSR-FG window no longer shows the 3X and 4X buttons. AMD's frame generation (FSR 4.0.2) makes exactly one
  generated frame between two real ones; its API has no way to ask for more, and AMD's multi frame generation is not
  released yet. The window now says "AMD FSR frame generation is 2X only" instead, and keeps the note that explains
  it when `fg_multiplier` in `ac-fsrfg.ini` was set above 2 (the mod then runs 2X, as before). The buttons come back
  only if a later version of the library reports that it can generate more.
- No change to frame generation itself: the same code as 0.1.15 (only the version number differs).

## [0.1.15]

### Fixed
- 0.1.14 did not change anything: its log says `factory isolation: the factory slots hold this mod's hooks; nothing
  to bypass`, and OptiScaler still wrapped this mod's frame generation chain (`WrappedIDXGISwapChain4 1 created`).
  OptiScaler's source explains why: it hooks the DXGI factory with Microsoft Detours, an inline patch of the code
  behind the vtable entries it finds (here: this mod's own hook functions), not with a vtable overwrite. The vtable
  looks untouched while every call still reaches OptiScaler first. While the mod creates its own chain, the four
  factory slots now point to unpatched twins of the hooks that call the system's functions directly, and are put
  back afterwards. `bridge.log` says which slots it switched, and how often the twins ran.

## [0.1.14]

### Fixed
- OptiScaler's own log showed what the earlier runs did not: it treats this mod's internal D3D12 frame generation
  swap chain as the game's swap chain (`WrappedIDXGISwapChain4 1 created`, then `lmxxf ProxyWrap after swapchain 1`
  and `IAmdExtFlipMeter created for swapchain`), which is also why it proxy-wrapped this mod's command lists. It
  replaces the swap chain functions of the DXGI factory above this mod's hooks, and AMD's SDK calls those when it
  creates the chain. Every run that crashed had that in common; the run without OptiScaler did not. While the mod
  creates its own chain it now puts its own functions back in the factory's vtable slots and hands the others'
  back afterwards (`bridge.log`: `factory isolation: ...`). `[bridge] factory_isolate=0` turns it off.

### Changed
- The OptiScaler crash was not caused by its FSR 4 upscaler: with `Dx11Upscaler = fsr31` (no FSR 4, no D3D12
  upscaler) the game crashed the same way, in the same driver thread.

## [0.1.13]

### Added
- The test with `fg_synthetic_inputs=1` and `WINMM.dll` (OptiScaler) renamed ran frame generation for minutes without
  a crash; with OptiScaler loaded and `fg_synthetic_inputs=2` it crashed. So the crash needs OptiScaler in the
  process, not its depth and motion vectors. OptiScaler's log shows it hooks D3D12 devices and proxies command lists
  (`HookToDevice ... CreateCommandList ProxyWrap`). `bridge.log` now lists, three times (when the presenter is
  created, before the frame generation context, when frame generation is active), which module implements this mod's
  D3D12 device, queue, command list, allocator and swap chain, and which of their functions another module detoured
  (`detour: ...` lines).
- `[debug] d3d12_unhook=1` undoes those inline detours once, before frame generation starts (crash hunting).

## [0.1.12]

### Added
- `[debug] fg_synthetic_inputs=0|1|2` in `ac-fsrfg.ini`, for finding the crash that stays after frame generation
  starts in the game: `1` runs frame generation also when the game gives no DLSS inputs (so without OptiScaler's
  `WINMM.dll`), `2` ignores the game's inputs. Both feed AMD's frame generation empty depth and motion vector
  textures, so the generated frames look wrong; it is a test, not a mode to play with.
- The stand-alone `ac-fsrfg-smoke-test` (separate download) showed AMD frame generation runs for 20 s without a
  crash on this PC with both providers, so the crash needs something of the game process.

## [0.1.11]

### Fixed
- The 0.1.10 logs show the original driver entry point was put back (`amdxc: AmdExtD3DCreateInterface was hooked ...
  the original code is back`) but only when the frame generation context was created, 26 s after the swap chain.
  OptiScaler's log shows it had already wrapped the swap chain's flip-meter interface at that point (`IAmdExtFlipMeter
  created for swapchain`, `Flip meter requested mode: 2 ... flags: 5`). The restore now also runs right before the
  swap chain context is created, so the swap chain talks to the real driver from the start.

## [0.1.10]

### Fixed
- 0.1.9 could not put the driver's `AmdExtD3DCreateInterface` back: it read the whole driver DLL into memory and
  gave up on files over 64 MB (`amdxc: could not read the original ... from the driver file`). It now reads only the
  parts of the file it needs, and `bridge.log` says why when it still cannot.

## [0.1.9]

### Changed
- The crash that stays with OptiScaler installed: your 0.1.8 logs show OptiScaler's `Amdxc64Hooks` still active with
  `Fsr4DoNotLoadAmdxc64 = true` (that setting only stops it loading its own copy of the driver DLL). It answers the
  driver queries of AMD's frame generation DLLs with its own objects ("custom AmdExtFfxApi", "custom
  AmdExtD3DShaderIntrinsics"), 4 times within 20 ms of frame generation starting, and the process dies in the AMD
  driver right after. Before the frame generation context is created, this mod now puts the original code of the
  driver's `AmdExtD3DCreateInterface` back (one atomic 8-byte write, only when its first five bytes are a plain jump
  to another module). `bridge.log` says what it did (`amdxc: AmdExtD3DCreateInterface was hooked ...`).
  `amdxc_unhook=0` in `ac-fsrfg.ini` turns it off.

## [0.1.8]

### Added
- `collect-logs.bat` now takes the newest three crash reports (not only the newest one), so a crash shown in a
  screenshot is in the bundle even when the game was started again afterwards.
- `bridge.log` says which module implements the mod's D3D12 device (`presenter: D3D12 device vtable in ...`).
  No change to frame generation itself; this build exists to collect more evidence about the crash that stays with
  OptiScaler installed (see README, OptiScaler note).

## [0.1.7]

### Fixed
- Crash a fraction of a second after frame generation starts, with OptiScaler installed: the 0.1.6 logs and crash
  report showed that OptiScaler puts detours on all five `ffx*` functions of the FidelityFX loader it shares with
  this mod, and the process dies with a heap corruption error (0xC0000374) in an AMD driver thread. The mod now
  calls the original code of those functions (a private stub that runs the function's first instructions and
  continues in the loader), so its calls no longer pass through OptiScaler's detours. `bridge.log` says per
  function what it did (`fsr: export ... hooked by another module; this mod calls the original code instead`).
  `ffx_bypass_hooks=0` in `ac-fsrfg.ini` turns it off.

### Added
- `fg_provider=auto|0|1|...` in `ac-fsrfg.ini` chooses which frame generation provider version of AMD's SDK is
  used (FSR 4's machine-learning frame generation or FSR 3.1's); `bridge.log` lists them with AMD's names when frame
  generation starts (`fsr: frame generation provider [n] ...`). Try `fg_provider=1` if the crash stays.
- `collect-logs.bat` takes the newest `OptiScaler*.log` files (OptiScaler only writes one with `[Log] LogToFile = true`).

## [0.1.6]

### Added
- `bridge.log` now says where the first instruction of each `ffx*` export goes (`fsr: export ffxCreateContext: ...`).
  A jump into another module (OptiScaler's `WINMM.dll`) means that mod hooks the FidelityFX calls this mod makes.
- `bridge.log` lists the related modules loaded in the process (XeSS / XeFG, DLSS-G, the AMD driver's FFX provider,
  D3D proxies) and warns when another frame generation is loaded.
- `collect-logs.bat` also collects the newest crash report zip (`dmp-*.zip`) and the local time of the collection.

### Changed
- `collect-logs.bat` keeps OptiScaler.log's first 400 and last 3000 lines without its repeating lines (adapter
  queries, XeFG pacing reports, input notes), with a header that says when the file was last written. Before, the
  last 4 MB of that log were all repetition.

## [0.1.5]

### Fixed
- Jitter and motion-vector scale read as 0: OptiScaler's parameter block answers the float getter with Success and 0
  for them. The first plausible non-zero answer of any numeric getter is used now (float, double, int, unsigned,
  raw bits), within sane limits (jitter at most 8 px). The "ngx probe" lines show every getter's raw answer.

### Added
- `bridge.log`: after the six detailed frames, `step: frame N begin` / `presented` lines for 400 more frame
  generation frames, so the last line shows whether a crash came before or after Present.
- `collect-logs.bat` also collects OptiScaler.ini / OptiScaler.log, ReShade.log, CSP's custom_shaders_patch.log
  and a listing of the Assetto Corsa logs folder (crash dumps).

### Changed
- The note that the FidelityFX DLLs come from another mod's folder (OptiScaler loads the same file name first) is
  an info line now, not a warning.

## [0.1.4]

### Added
- Step log for the first six frame generation frames (`step:` lines in `bridge.log`): context creation, the
  PrepareV2 inputs, Configure, command list execute, Present and the swap chain's interpolation callback, each
  written before and after the call. If the driver crashes, the last `step:` line names the call.

## [0.1.3]

### Fixed
- "Off: MV scale missing": the NGX layer in between (OptiScaler) did not hand back `MV.Scale.X/Y`. The bridge now
  tries every numeric getter, falls back to the value CSP set before the evaluate ran, and as a last resort uses
  `-(render size)`, which is what CSP always sets. Jitter is read the same way.

## [0.1.2]

### Fixed
- "Off: no capture: NGX reported no depth": the depth and motion-vector resources are now read from CSP's DLSS
  parameter block *before* the NGX evaluate runs (a replacement NGX layer such as OptiScaler may rewrite or clear
  the block while it evaluates), and through the untyped getter as well when the typed one fails.
- An evaluate that has no `Depth` but carries the DLSS NR inputs (`DLSSNR.Depth`, `DLSSNR.MVec`) is CSP's neural
  rendering pass, not the upscaler. It is no longer counted, so it cannot mask the real upscaler evaluate.

### Added
- `bridge.log` now records the first NGX creates (feature id, sizes, flags, whether counted) and, for the first
  three evaluates, which input keys the parameter block holds before and after the call ("ngx probe" lines).

## [0.1.1]

### Fixed
- "FidelityFX: amd_fidelityfx_loader_dx12.dll does not export the five ffx functions": AMD's `ffxLoadFunctions`
  helper compiles to nothing unless `_WINDOWS` is defined, so no function was resolved. The five exports are now
  looked up directly.

## [0.1.0] - AMD port, first build (untested on hardware)

Based on ac-dlssg 1.3.0 by flopsy2iqq (GPL-3.0).

### Changed
- Frame generation runtime: NVIDIA Streamline / DLSS-G replaced by AMD FidelityFX Frame Generation (FFX API,
  SDK 2.x): FFX swap chain on the bridge's DX12 queue, per-frame `PrepareV2` (depth, motion vectors, camera,
  jitter), per-frame `Configure`, `Present`. 2X only.
- Dropped: NVIDIA vendor check, HAGS refusal, NVIDIA Smooth Motion detection, dlssg_for_sm86, MFG-Unlocker,
  NVAPI driver profile, Reflex/PCL, 3X/4X.
- New settings: `fsr_jitter_sign`, `fsr_flip_mv`, `fsr_async_compute`.
- Installer rewritten (no downloads, no NVIDIA steps); CSP app renamed AC FSR FG.
- The depth-blit shader can be compiled at start-up (`d3dcompiler_47.dll`) when the build has no `fxc`.
