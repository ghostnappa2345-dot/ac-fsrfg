<#
.SYNOPSIS
  Installs ac-fsrfg (AMD FSR frame generation for Assetto Corsa with Custom Shaders Patch).

.DESCRIPTION
  Layout of the package this script is in:
    install.bat, uninstall.bat   start the scripts
    files\ac-fsrfg.dll           the bridge
    files\ac-fsrfg\              ac-fsrfg.ini, amd\ (AMD FidelityFX DLLs), uninstall and log scripts
    files\apps\lua\AcFsrfg       the CSP app (status window and camera writer)

  What it does:
   1. Refuses while acs.exe runs; asks for the Assetto Corsa folder (found through Steam when it can).
   2. Refuses without Custom Shaders Patch (dwrite.dll) and when Windows Smart App Control would block
      the unsigned bridge DLL.
   3. Installs the bridge: standalone as <game>\dxgi.dll when the game has no dxgi.dll, or next to
      ReShade as <game>\ac-fsrfg.dll with ReShade's [PROXY] ProxyLibrary set. Any other dxgi.dll is
      refused. Replaced files are copied to <game>\ac-fsrfg\install\backup.
   4. Copies the AMD DLLs to <game>\ac-fsrfg\amd, the CSP app to <game>\apps\lua\AcFsrfg, and a default
      ac-fsrfg.ini (only when there is none).
   5. Writes <game>\ac-fsrfg\install-manifest.json, which uninstall.bat uses.
  Undo with <game>\ac-fsrfg\uninstall.bat.
#>
param(
    [string]$GameDir,
    [switch]$NoPause,
    [switch]$Elevated
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'common.ps1')

$root = Split-Path -Parent $PSScriptRoot
$files = Join-Path $root 'files'
$code = 0
try {
    Say 'ac-fsrfg installer: AMD FSR frame generation for Assetto Corsa'
    Say 'A fork of ac-dlssg by flopsy2iqq: https://github.com/flopsy2iqq/ac-dlssg'
    Say ''
    foreach ($need in @('ac-fsrfg.dll', 'ac-fsrfg\amd\amd_fidelityfx_loader_dx12.dll',
                        'ac-fsrfg\amd\amd_fidelityfx_framegeneration_dx12.dll', 'apps\lua\AcFsrfg\AcFsrfg.lua')) {
        if (-not (Test-Path -LiteralPath (Join-Path $files $need))) { Fail "The package is incomplete: files\$need is missing. Unzip the whole package again." }
    }
    # Files from a downloaded zip carry a "downloaded from the internet" mark that can block the DLLs.
    Get-ChildItem -LiteralPath $root -Recurse -File -ErrorAction SilentlyContinue | Unblock-File -ErrorAction SilentlyContinue

    Stop-IfGameRunning
    $game = Select-GameDir $GameDir 'Pick the Assetto Corsa folder (the one with acs.exe)'
    Say "Game folder: $game"

    if (-not (Test-Writable $game)) {
        if ($Elevated -or (Test-Admin)) { Fail "Cannot write into $game, even with administrator rights." }
        Say 'The game folder needs administrator rights; asking Windows (UAC)...'
        $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $PSCommandPath + '"'), '-GameDir', ('"' + $game + '"'), '-Elevated')
        if ($NoPause) { $argList += '-NoPause' }
        $p = Start-Process -FilePath 'powershell.exe' -ArgumentList $argList -Verb RunAs -Wait -PassThru
        exit $p.ExitCode
    }

    # --- requirements --------------------------------------------------------------------------------
    if (-not (Test-Path -LiteralPath (Join-Path $game 'dwrite.dll'))) {
        Fail 'Custom Shaders Patch is not installed (no dwrite.dll in the game folder). Install CSP first (Content Manager > Settings > Custom Shaders Patch).'
    }
    try {
        $sac = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Policy' -ErrorAction Stop).VerifiedAndReputablePolicyState
        if ($sac -eq 1) { Fail 'Windows Smart App Control is on and blocks the unsigned bridge DLL. Turn it off (Windows Security > App & browser control > Smart App Control), then run this again.' }
        if ($sac -eq 2) { Warn 'Windows Smart App Control is in evaluation mode; it may block ac-fsrfg.dll when it switches on.' }
    } catch [System.OperationCanceledException] { throw } catch { }

    $docs = [Environment]::GetFolderPath('MyDocuments')
    $gfx = Join-Path $docs 'Assetto Corsa\cfg\extension\graphics_adjustments.ini'
    if (Test-Path -LiteralPath $gfx) {
        $gdoc = Read-IniLines $gfx
        $a = Get-IniValue $gdoc 'FSR' 'ACTIVE'; $b = Get-IniValue $gdoc 'FSR' 'OLD_IMPLEMENTATION'
        if ($a -ne '1' -or $b -ne '3') {
            Warn 'CSP is not set to use its DLSS upscaler yet ([FSR] ACTIVE=1, OLD_IMPLEMENTATION=3 in graphics_adjustments.ini). The bridge needs it; see the README (OptiScaler on Radeon).'
        }
    }

    # --- manifest of an earlier install ----------------------------------------------------------------
    $dataDir = Join-Path $game 'ac-fsrfg'
    $manifestPath = Join-Path $dataDir 'install-manifest.json'
    $old = $null
    if (Test-Path -LiteralPath $manifestPath) { $old = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json }

    # --- mode ------------------------------------------------------------------------------------------------
    $dxgi = Join-Path $game 'dxgi.dll'
    $mode = 'standalone'
    $reshadeIni = $null
    if (Test-Path -LiteralPath $dxgi) {
        $product = (Get-Item -LiteralPath $dxgi).VersionInfo.ProductName
        $oursStandalone = $old -and $old.mode -eq 'standalone' -and ((Get-FileSha256 $dxgi) -eq $old.files.'dxgi.dll')
        $isOldBridge = (Get-Item -LiteralPath $dxgi).VersionInfo.FileDescription -match 'ac-fsrfg'
        if ($oursStandalone -or $isOldBridge) { $mode = 'standalone' }
        elseif ($product -eq 'ReShade') { $mode = 'reshade' }
        else { Fail "$dxgi exists and is neither ReShade nor an earlier ac-fsrfg. Move it away (or uninstall the mod it belongs to) and run this again." }
    }
    if ($old -and $old.mode -ne $mode) { Fail "The earlier install used mode '$($old.mode)', but the game now needs '$mode'. Run uninstall.bat first, then install again." }
    Say "Mode: $mode"

    $targetDll = if ($mode -eq 'standalone') { Join-Path $game 'dxgi.dll' } else { Join-Path $game 'ac-fsrfg.dll' }
    $rsOld = $null
    if ($mode -eq 'reshade') {
        $reshadeIni = Get-ReShadeIni $game
        if (-not $reshadeIni) { Fail 'ReShade.ini was not found. Start the game once with ReShade so that it writes ReShade.ini, then run this again.' }
        Say "ReShade.ini: $reshadeIni"
        $doc = Read-IniLines $reshadeIni
        $proxy = Get-IniValue $doc 'PROXY' 'ProxyLibrary'
        if ($proxy -and $proxy -ne 'ac-fsrfg.dll' -and ($proxy -ne '')) { Fail "ReShade's [PROXY] ProxyLibrary is already '$proxy'. The bridge cannot be chained behind another DLL; clear it first." }
        $rsOld = @{ ini = $reshadeIni; enable = (Get-IniValue $doc 'PROXY' 'EnableProxyLibrary'); library = $proxy }
        if ($old -and $old.reshade) { $rsOld = @{ ini = $old.reshade.ini; enable = $old.reshade.enable; library = $old.reshade.library } }
    }

    # --- copy files ----------------------------------------------------------------------------------------
    $backup = Join-Path $dataDir 'install\backup'
    New-Item -ItemType Directory -Force -Path $dataDir, (Join-Path $dataDir 'amd'), (Join-Path $dataDir 'logs'), (Join-Path $dataDir 'scripts') | Out-Null
    $recorded = [ordered]@{}
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'

    function Install-One([string]$Src, [string]$Dst, [string]$Key) {
        if (Test-Path -LiteralPath $Dst) {
            $same = (Get-FileSha256 $Dst) -eq (Get-FileSha256 $Src)
            $ours = $old -and $old.files.PSObject.Properties[$Key] -and ((Get-FileSha256 $Dst) -eq $old.files.$Key)
            if (-not $same -and -not $ours) {
                New-Item -ItemType Directory -Force -Path $backup | Out-Null
                Copy-Item -LiteralPath $Dst -Destination (Join-Path $backup ((Split-Path -Leaf $Dst) + ".$stamp")) -Force
                Say "  backed up the existing $(Split-Path -Leaf $Dst)"
            }
        }
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Dst) | Out-Null
        Copy-Item -LiteralPath $Src -Destination $Dst -Force
        $recorded[$Key] = Get-FileSha256 $Dst
    }

    Say 'Copying files...'
    Install-One (Join-Path $files 'ac-fsrfg.dll') $targetDll (Split-Path -Leaf $targetDll)
    foreach ($n in @('amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll')) {
        Install-One (Join-Path $files "ac-fsrfg\amd\$n") (Join-Path $dataDir "amd\$n") "ac-fsrfg\amd\$n"
    }
    foreach ($n in @('LICENSE-AMD-FidelityFX-SDK.md')) {
        $src = Join-Path $files "ac-fsrfg\amd\$n"
        if (Test-Path -LiteralPath $src) { Install-One $src (Join-Path $dataDir "amd\$n") "ac-fsrfg\amd\$n" }
    }
    foreach ($n in @('uninstall.bat', 'collect-logs.bat', 'scripts\uninstall.ps1', 'scripts\collect-logs.ps1', 'scripts\common.ps1')) {
        Install-One (Join-Path $files "ac-fsrfg\$n") (Join-Path $dataDir $n) "ac-fsrfg\$n"
    }
    $luaDst = Join-Path $game 'apps\lua\AcFsrfg'
    foreach ($f in Get-ChildItem -LiteralPath (Join-Path $files 'apps\lua\AcFsrfg') -File) {
        Install-One $f.FullName (Join-Path $luaDst $f.Name) "apps\lua\AcFsrfg\$($f.Name)"
    }
    $iniDst = Join-Path $dataDir 'ac-fsrfg.ini'
    $iniCreated = $false
    if (-not (Test-Path -LiteralPath $iniDst)) {
        Copy-Item -LiteralPath (Join-Path $files 'ac-fsrfg\ac-fsrfg.ini') -Destination $iniDst
        $iniCreated = $true
    }

    # --- ReShade proxy keys ---------------------------------------------------------------------------------
    if ($mode -eq 'reshade') {
        $doc = Read-IniLines $reshadeIni
        Set-IniValue $doc 'PROXY' 'EnableProxyLibrary' '1'
        Set-IniValue $doc 'PROXY' 'ProxyLibrary' 'ac-fsrfg.dll'
        Write-IniLines $reshadeIni $doc
        Say '  ReShade.ini: [PROXY] EnableProxyLibrary=1, ProxyLibrary=ac-fsrfg.dll'
    }

    # --- manifest --------------------------------------------------------------------------------------------
    $manifest = [ordered]@{
        schema = 1; package = 'ac-fsrfg'; installedAt = (Get-Date).ToString('s'); gameDir = $game; mode = $mode
        files = $recorded; iniCreated = $iniCreated
    }
    if ($mode -eq 'reshade') { $manifest.reshade = $rsOld }
    [IO.File]::WriteAllText($manifestPath, ($manifest | ConvertTo-Json -Depth 6), (New-Object System.Text.UTF8Encoding($false)))

    Say ''
    Say 'Done. ac-fsrfg is installed.'
    Say ''
    Say 'Before you start the game:'
    Say '  - Assetto Corsa must run through DX11 with CSP, and CSP must use its DLSS upscaler'
    Say '    ([FSR] ACTIVE=1, OLD_IMPLEMENTATION=3). On a Radeon, OptiScaler provides the DLSS interface.'
    Say '  - Set Anti-aliasing to Off in Content Manager (MSAA is refused).'
    Say '  - After the first start, read <game>\ac-fsrfg\logs\bridge.log if frame generation does not run.'
    Say '  - Window: move the mouse to the right screen edge, click the AC FSR FG logo. Hotkey: Ctrl+F10.'
    Say ''
    Say "Undo with $dataDir\uninstall.bat"
}
catch [System.OperationCanceledException] { $code = 1 }
catch {
    Write-Host ""
    Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host $_.ScriptStackTrace
    $code = 2
}
Wait-Exit $NoPause.IsPresent
exit $code
