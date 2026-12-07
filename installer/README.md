# Installer sources

The release zip is this folder plus four things that are not stored in git:

| Put here | What |
|----------|------|
| `files/ac-fsrfg.dll` | the bridge, built from `src` (`tools/zbuild.sh` with Zig, or CMake with MSVC) |
| `files/ac-fsrfg/amd/amd_fidelityfx_loader_dx12.dll`, `amd_fidelityfx_framegeneration_dx12.dll` | AMD's FidelityFX SDK DLLs (MIT, `deps/ffx/LICENSE-AMD-FidelityFX-SDK.md`) |
| `files/apps/lua/AcFsrfg` | a copy of `apps/lua/AcFsrfg` |
| `LICENSE`, `EXCEPTIONS.md`, `README.md`, `CHANGELOG.md`, `THIRD_PARTY_NOTICES.txt` | copies of the files of the repository root |

`install.bat` runs `scripts/install.ps1`; the installed copies of the uninstaller and log collector are in
`files/ac-fsrfg`. Keep `files/ac-fsrfg/scripts` identical to `scripts` (except `install.ps1`, which is not installed).

This project is a fork of [ac-dlssg](https://github.com/flopsy2iqq/ac-dlssg) by flopsy2iqq.
