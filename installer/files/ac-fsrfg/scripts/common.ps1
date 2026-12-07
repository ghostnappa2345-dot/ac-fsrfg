# Shared helpers of install.ps1 and uninstall.ps1 (ASCII only, Windows PowerShell 5.1).
Set-StrictMode -Version 2.0

function Say([string]$Message) { Write-Host $Message }
function Warn([string]$Message) { Write-Host "WARNING: $Message" -ForegroundColor Yellow }
function Fail([string]$Message) {
    Write-Host ""
    Write-Host "ERROR: $Message" -ForegroundColor Red
    throw [System.OperationCanceledException]::new($Message)
}

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return ([Security.Principal.WindowsPrincipal]$id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-Writable([string]$Dir) {
    $probe = Join-Path $Dir (".ac-fsrfg-write-test-" + [guid]::NewGuid().ToString('N'))
    try { [IO.File]::WriteAllText($probe, 'x'); Remove-Item -LiteralPath $probe -Force; return $true }
    catch { return $false }
}

# Join-Path, Test-Path and Get-Content look for the drive first and stop with "Cannot find drive. A drive
# with the name 'D' does not exist" when a Steam library is on a drive that is not connected (or was
# removed). The helpers below use [IO.Path] and [IO.File], which only look at the text of the path.
function Test-GameDir([string]$Dir) {
    if (-not $Dir) { return $false }
    try { return [IO.File]::Exists([IO.Path]::Combine($Dir, 'acs.exe')) } catch { return $false }
}

function Get-SteamGameDirs {
    $found = New-Object System.Collections.Generic.List[string]
    $steam = $null
    try { $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction Stop).SteamPath } catch { }
    if (-not $steam) {
        try { $steam = (Get-ItemProperty 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam' -ErrorAction Stop).InstallPath } catch { }
    }
    if ($steam) {
        $steam = ($steam -replace '/', '\')
        $libs = New-Object System.Collections.Generic.List[string]
        $libs.Add($steam)
        try {
            $vdf = [IO.Path]::Combine($steam, 'steamapps\libraryfolders.vdf')
            if ([IO.File]::Exists($vdf)) {
                foreach ($line in [IO.File]::ReadAllLines($vdf)) {
                    if ($line -match '^\s*"path"\s+"(.+)"\s*$') { $libs.Add(($Matches[1] -replace '\\\\', '\')) }
                }
            }
        } catch { }
        foreach ($lib in $libs) {
            try {
                $g = [IO.Path]::Combine($lib, 'steamapps\common\assettocorsa')
                if ((Test-GameDir $g) -and -not $found.Contains($g)) { $found.Add($g) }
            } catch { }
        }
    }
    return ,$found
}

function Select-GameDir([string]$Given, [string]$Title) {
    if ($Given) {
        if (-not (Test-GameDir $Given)) { Fail "$Given has no acs.exe: that is not the Assetto Corsa folder (or the drive is not connected)." }
        return (Resolve-Path -LiteralPath $Given).Path
    }
    $start = $null
    $steamDirs = Get-SteamGameDirs
    if ($steamDirs.Count -gt 0) { $start = $steamDirs[0] }
    try {
        Add-Type -AssemblyName System.Windows.Forms
        while ($true) {
            $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
            $dlg.Description = $Title
            if ($start) { $dlg.SelectedPath = $start }
            if ($dlg.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { Fail 'Cancelled. Nothing was changed.' }
            if (Test-GameDir $dlg.SelectedPath) { return $dlg.SelectedPath }
            [void][System.Windows.Forms.MessageBox]::Show("There is no acs.exe in:`n$($dlg.SelectedPath)`n`nPick the Assetto Corsa folder (the one with acs.exe).", 'ac-fsrfg')
            $start = $dlg.SelectedPath
        }
    } catch [System.OperationCanceledException] { throw }
    catch {
        if ($start) { Say "Game folder (found through Steam): $start"; return $start }
        Fail 'Could not open a folder window. Run again with -GameDir "<path to assettocorsa>".'
    }
}

function Get-FileSha256([string]$Path) { return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash }

# ReShade.ini helpers: text lines in, text lines out, every other byte kept.
function Read-IniLines([string]$Path) {
    $text = [IO.File]::ReadAllText($Path)
    $eol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    return @{ Lines = [System.Collections.Generic.List[string]]([regex]::Split($text, "\r?\n")); Eol = $eol }
}
function Write-IniLines([string]$Path, $Doc) {
    [IO.File]::WriteAllText($Path, ($Doc.Lines -join $Doc.Eol), (New-Object System.Text.UTF8Encoding($false)))
}
# Returns the value of Key under [Section], $null when absent.
function Get-IniValue($Doc, [string]$Section, [string]$Key) {
    $in = $false
    foreach ($l in $Doc.Lines) {
        if ($l -match '^\s*\[(.+?)\]\s*$') { $in = ($Matches[1] -ieq $Section); continue }
        if ($in -and $l -match ('^\s*' + [regex]::Escape($Key) + '\s*=(.*)$')) { return $Matches[1].Trim() }
    }
    return $null
}
# Sets Key under [Section] in place; adds the key (or the whole section) when missing.
function Set-IniValue($Doc, [string]$Section, [string]$Key, [string]$Value) {
    $lines = $Doc.Lines
    $secStart = -1; $secEnd = $lines.Count
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match '^\s*\[(.+?)\]\s*$') {
            if ($secStart -ge 0) { $secEnd = $i; break }
            if ($Matches[1] -ieq $Section) { $secStart = $i }
        }
    }
    if ($secStart -lt 0) {
        if ($lines.Count -gt 0 -and $lines[$lines.Count - 1] -ne '') { $lines.Add('') }
        $lines.Add("[$Section]"); $lines.Add("$Key=$Value"); $lines.Add('')
        return
    }
    for ($i = $secStart + 1; $i -lt $secEnd; $i++) {
        if ($lines[$i] -match ('^\s*' + [regex]::Escape($Key) + '\s*=')) { $lines[$i] = "$Key=$Value"; return }
    }
    $at = $secEnd
    while ($at -gt $secStart + 1 -and $lines[$at - 1].Trim() -eq '') { $at-- }
    $lines.Insert($at, "$Key=$Value")
}
function Remove-IniKey($Doc, [string]$Section, [string]$Key) {
    $lines = $Doc.Lines; $in = $false
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match '^\s*\[(.+?)\]\s*$') { $in = ($Matches[1] -ieq $Section); continue }
        if ($in -and $lines[$i] -match ('^\s*' + [regex]::Escape($Key) + '\s*=')) { $lines.RemoveAt($i); return }
    }
}

# <game>\ReShade.ini, or the one under [INSTALL] BasePath of it.
function Get-ReShadeIni([string]$Game) {
    $ini = Join-Path $Game 'ReShade.ini'
    if (-not (Test-Path -LiteralPath $ini)) { return $null }
    $doc = Read-IniLines $ini
    $base = Get-IniValue $doc 'INSTALL' 'BasePath'
    if ($base) {
        $other = Join-Path $base 'ReShade.ini'
        if (Test-Path -LiteralPath $other) { return $other }
    }
    return $ini
}

function Stop-IfGameRunning {
    if (Get-Process -Name 'acs' -ErrorAction SilentlyContinue) { Fail 'Assetto Corsa (acs.exe) is running. Close the game first.' }
}

function Wait-Exit([bool]$NoPause) {
    if ($NoPause) { return }
    try { if ([Console]::IsInputRedirected) { return } } catch { return }
    Write-Host ""
    Write-Host 'Press Enter to exit' -NoNewline
    [void][Console]::ReadLine()
}
