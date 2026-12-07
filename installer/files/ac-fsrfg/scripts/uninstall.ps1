<#
.SYNOPSIS
  Removes ac-fsrfg from the game folder it was installed into.
.DESCRIPTION
  Reads <game>\ac-fsrfg\install-manifest.json: removes the files the install put there (a file that
  was changed since stays, with a warning), puts ReShade.ini's [PROXY] keys back, and restores a file
  the install had backed up. -KeepSettings keeps ac-fsrfg.ini and the logs.
#>
param(
    [string]$GameDir,
    [switch]$KeepSettings,
    [switch]$NoPause,
    [switch]$Elevated
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'common.ps1')
$code = 0
try {
    Stop-IfGameRunning
    # Run from <game>\ac-fsrfg\scripts: the game folder is two levels up.
    if (-not $GameDir) {
        $up = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
        if ((Split-Path -Leaf (Split-Path -Parent $PSScriptRoot)) -eq 'ac-fsrfg' -and (Test-Path -LiteralPath (Join-Path $up 'acs.exe'))) { $GameDir = $up }
    }
    $game = Select-GameDir $GameDir 'Pick the Assetto Corsa folder ac-fsrfg is installed in'
    $dataDir = Join-Path $game 'ac-fsrfg'
    $manifestPath = Join-Path $dataDir 'install-manifest.json'
    if (-not (Test-Path -LiteralPath $manifestPath)) { Fail "No ac-fsrfg install is recorded in $game (no ac-fsrfg\install-manifest.json). Nothing was changed." }
    if (-not (Test-Writable $game)) {
        if ($Elevated -or (Test-Admin)) { Fail "Cannot write into $game, even with administrator rights." }
        Say 'The game folder needs administrator rights; asking Windows (UAC)...'
        $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', ('"' + $PSCommandPath + '"'), '-GameDir', ('"' + $game + '"'), '-Elevated')
        if ($KeepSettings) { $a += '-KeepSettings' }
        if ($NoPause) { $a += '-NoPause' }
        $p = Start-Process -FilePath 'powershell.exe' -ArgumentList $a -Verb RunAs -Wait -PassThru
        exit $p.ExitCode
    }
    $m = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json

    if ($m.mode -eq 'reshade' -and $m.reshade) {
        $ini = [string]$m.reshade.ini
        if ($ini -and (Test-Path -LiteralPath $ini)) {
            $doc = Read-IniLines $ini
            if ($m.reshade.enable) { Set-IniValue $doc 'PROXY' 'EnableProxyLibrary' ([string]$m.reshade.enable) } else { Remove-IniKey $doc 'PROXY' 'EnableProxyLibrary' }
            if ($m.reshade.library) { Set-IniValue $doc 'PROXY' 'ProxyLibrary' ([string]$m.reshade.library) } else { Remove-IniKey $doc 'PROXY' 'ProxyLibrary' }
            Write-IniLines $ini $doc
            Say "ReShade.ini: [PROXY] keys put back ($ini)"
        } else { Warn "ReShade.ini ($ini) is gone; its [PROXY] keys were not touched." }
    }

    foreach ($p in $m.files.PSObject.Properties) {
        $key = $p.Name
        $path = switch -Wildcard ($key) {
            'dxgi.dll' { Join-Path $game 'dxgi.dll' }
            'ac-fsrfg.dll' { Join-Path $game 'ac-fsrfg.dll' }
            'apps\*' { Join-Path $game $key }
            default { Join-Path $game $key }
        }
        if ($key -like 'ac-fsrfg\*') { $path = Join-Path $game $key }
        if (-not (Test-Path -LiteralPath $path)) { continue }
        if ((Get-FileSha256 $path) -ne $p.Value) { Warn "$path was changed after the install; left in place."; continue }
        # The running scripts live in ac-fsrfg\scripts: removed with the folder at the end.
        if ($key -like 'ac-fsrfg\scripts\*' -or $key -like 'ac-fsrfg\uninstall.bat') { continue }
        Remove-Item -LiteralPath $path -Force
        Say "removed $key"
    }
    # Restore what the install backed up (the oldest backup of each name is the original).
    $backup = Join-Path $dataDir 'install\backup'
    if (Test-Path -LiteralPath $backup) {
        $groups = Get-ChildItem -LiteralPath $backup -File | Group-Object { $_.Name -replace '\.\d{8}-\d{6}$', '' }
        foreach ($g in $groups) {
            $first = $g.Group | Sort-Object Name | Select-Object -First 1
            $dest = if ($g.Name -eq 'dxgi.dll' -or $g.Name -eq 'ac-fsrfg.dll') { Join-Path $game $g.Name } else { $null }
            if ($dest -and -not (Test-Path -LiteralPath $dest)) { Copy-Item -LiteralPath $first.FullName -Destination $dest; Say "restored $($g.Name) from the backup" }
        }
    }
    foreach ($d in @((Join-Path $game 'apps\lua\AcFsrfg'), (Join-Path $dataDir 'amd'))) {
        if ((Test-Path -LiteralPath $d) -and -not (Get-ChildItem -LiteralPath $d -Force)) { Remove-Item -LiteralPath $d -Force }
    }
    if ($KeepSettings) {
        Remove-Item -LiteralPath $manifestPath -Force
        Say "Kept $dataDir (settings and logs)."
    } else {
        # Our own scripts run from that folder: a hidden helper removes it once this window has closed.
        $quoted = $dataDir.Replace("'", "''")
        $helper = "Wait-Process -Id $PID -ErrorAction SilentlyContinue; Start-Sleep -Seconds 2; Remove-Item -LiteralPath '$quoted' -Recurse -Force -ErrorAction SilentlyContinue"
        Start-Process -FilePath 'powershell.exe' -ArgumentList @('-NoProfile', '-WindowStyle', 'Hidden', '-Command', $helper) -WindowStyle Hidden
        Say "Removed $dataDir (it disappears when this window closes)."
    }
    Say ''
    Say 'ac-fsrfg is uninstalled.'
}
catch [System.OperationCanceledException] { $code = 1 }
catch {
    Write-Host ""
    Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
    $code = 2
}
Wait-Exit $NoPause.IsPresent
exit $code
