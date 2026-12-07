<#
.SYNOPSIS
  Collects ac-fsrfg's logs and the facts needed to debug a problem into one zip on the Desktop.
#>
param([string]$GameDir, [switch]$NoPause)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'common.ps1')
function Copy-LogTail([string]$Src, [string]$Dst) {
    # Whole file up to 4 MB, else its last 4 MB.
    $max = 4MB
    $len = (Get-Item -LiteralPath $Src).Length
    if ($len -le $max) { Copy-Item -LiteralPath $Src -Destination $Dst; return }
    $fs = [IO.File]::Open($Src, 'Open', 'Read', 'ReadWrite')
    try {
        $null = $fs.Seek(-$max, 'End')
        $out = [IO.File]::Create($Dst)
        try { $fs.CopyTo($out) } finally { $out.Dispose() }
    } finally { $fs.Dispose() }
}
function Get-LogChunk([string]$Src, [long]$Offset, [int]$Count) {
    $fs = [IO.File]::Open($Src, 'Open', 'Read', 'ReadWrite')
    try {
        $null = $fs.Seek($Offset, 'Begin')
        $buf = New-Object byte[] $Count
        $got = 0
        while ($got -lt $Count) {
            $r = $fs.Read($buf, $got, $Count - $got)
            if ($r -le 0) { break }
            $got += $r
        }
        $text = [Text.Encoding]::UTF8.GetString($buf, 0, $got)
    } finally { $fs.Dispose() }
    return ,@($text -split "`r?`n")
}
function Copy-FilteredLog([string]$Src, [string]$Dst) {
    # A log that repeats itself (OptiScaler writes thousands of identical lines): the first 400 and last 3000
    # lines that are not repetition, with a header saying when the file was last written.
    $spam = 'hkGetDesc|XeFGPacing::ReportStats|LogInputHealthSnapshotLocked'
    $item = Get-Item -LiteralPath $Src
    $len = $item.Length
    if ($len -le 24MB) {
        $h = Get-LogChunk $Src 0 ([int]$len)
        $t = @()
    } else {
        $h = @(Get-LogChunk $Src 0 512KB)
        if ($h.Count -gt 1) { $h = $h[0..($h.Count - 2)] }
        $t = @(Get-LogChunk $Src ($len - 16MB) 16MB)
        if ($t.Count -gt 1) { $t = $t[1..($t.Count - 1)] }
    }
    $total = @($h).Count + @($t).Count
    $keptH = @($h | Where-Object { $_ -notmatch $spam })
    $keptT = @($t | Where-Object { $_ -notmatch $spam })
    $dropped = $total - $keptH.Count - $keptT.Count
    $headOut = @($keptH | Select-Object -First 400)
    $rest = @($keptH | Select-Object -Skip 400) + $keptT
    $tailOut = @($rest | Select-Object -Last 3000)
    $out = New-Object System.Collections.Generic.List[string]
    $out.Add("# ac-fsrfg: filtered copy of $Src, last written $($item.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss')), $len bytes, $dropped repetitive lines dropped")
    $out.AddRange([string[]]$headOut)
    $out.Add('# ... middle omitted ...')
    $out.AddRange([string[]]$tailOut)
    [IO.File]::WriteAllLines($Dst, $out)
}
$code = 0
try {
    if (-not $GameDir) {
        $up = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
        if ((Split-Path -Leaf (Split-Path -Parent $PSScriptRoot)) -eq 'ac-fsrfg' -and (Test-Path -LiteralPath (Join-Path $up 'acs.exe'))) { $GameDir = $up }
    }
    $game = Select-GameDir $GameDir 'Pick the Assetto Corsa folder'
    $tmp = Join-Path ([IO.Path]::GetTempPath()) ('ac-fsrfg-logs-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $tmp | Out-Null
    $data = Join-Path $game 'ac-fsrfg'
    foreach ($f in @('logs\bridge.log', 'logs\bridge.prev.log', 'ac-fsrfg.ini', 'install-manifest.json')) {
        $p = Join-Path $data $f
        if (Test-Path -LiteralPath $p) { Copy-Item -LiteralPath $p -Destination (Join-Path $tmp ((Split-Path -Leaf $p))) }
    }
    $docs = [Environment]::GetFolderPath('MyDocuments')
    foreach ($f in @('Assetto Corsa\cfg\video.ini', 'Assetto Corsa\cfg\extension\graphics_adjustments.ini', 'Assetto Corsa\cfg\extension\dxgi_tweaks.ini', 'Assetto Corsa\cfg\extension\extra_fx.ini')) {
        $p = Join-Path $docs $f
        if (Test-Path -LiteralPath $p) { Copy-Item -LiteralPath $p -Destination (Join-Path $tmp ('docs-' + (Split-Path -Leaf $p))) }
    }
    # Mods that share the process and the swap chain: their settings and logs show hooks and conflicts.
    foreach ($f in @('OptiScaler.ini', 'OptiScaler\OptiScaler.ini', 'ReShade.log')) {
        $p = Join-Path $game $f
        if (Test-Path -LiteralPath $p) { Copy-LogTail $p (Join-Path $tmp ('game-' + ($f -replace '[\\/]', '-'))) }
    }
    # OptiScaler writes a log only with [Log] LogToFile = true; the newest two OptiScaler*.log files are taken.
    $optLogs = @()
    foreach ($d in @($game, (Join-Path $game 'OptiScaler'))) {
        if (Test-Path -LiteralPath $d) { $optLogs += @(Get-ChildItem -LiteralPath $d -Filter 'OptiScaler*.log' -File -ErrorAction SilentlyContinue) }
    }
    foreach ($f in @($optLogs | Sort-Object LastWriteTime -Descending | Select-Object -First 2)) {
        Copy-FilteredLog $f.FullName (Join-Path $tmp ('game-' + $f.Directory.Name + '-' + $f.Name))
    }
    foreach ($f in @('Assetto Corsa\logs\custom_shaders_patch.log', 'Assetto Corsa\logs\log.txt')) {
        $p = Join-Path $docs $f
        if (Test-Path -LiteralPath $p) { Copy-LogTail $p (Join-Path $tmp ('docs-' + (Split-Path -Leaf $p))) }
    }
    $lg = Join-Path $docs 'Assetto Corsa\logs'
    if (Test-Path -LiteralPath $lg) {
        # The newest three crash reports (small zips with the minidump and the call stack).
        $dmps = @(Get-ChildItem -LiteralPath $lg -Filter 'dmp-*.zip' -File -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 3)
        foreach ($dmp in $dmps) {
            if ($dmp.Length -le 8MB) { Copy-Item -LiteralPath $dmp.FullName -Destination (Join-Path $tmp ('docs-' + $dmp.Name)) }
        }
        $lines = Get-ChildItem -LiteralPath $lg -Recurse -File -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 60 |
            ForEach-Object { '{0:yyyy-MM-dd HH:mm:ss}  {1,12}  {2}' -f $_.LastWriteTime, $_.Length, $_.FullName }
        if ($lines) { [IO.File]::WriteAllLines((Join-Path $tmp 'docs-logs-listing.txt'), [string[]]$lines) }
    }
    $sys = New-Object System.Collections.Generic.List[string]
    $sys.Add("Windows: " + [Environment]::OSVersion.VersionString)
    $sys.Add("Collected: " + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss zzz'))
    foreach ($v in Get-CimInstance Win32_VideoController) { $sys.Add("GPU: $($v.Name), driver $($v.DriverVersion)") }
    try { $sys.Add("HAGS (HwSchMode): " + (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers').HwSchMode) } catch { $sys.Add('HAGS: not set') }
    foreach ($n in @('dxgi.dll', 'dwrite.dll', 'ac-fsrfg.dll', 'ReShade.ini', 'OptiScaler.ini', 'nvngx.dll', 'nvngx_dlss.dll')) {
        $p = Join-Path $game $n
        $sys.Add("$n in game folder: " + (Test-Path -LiteralPath $p))
    }
    [IO.File]::WriteAllLines((Join-Path $tmp 'system.txt'), $sys)
    $zip = Join-Path ([Environment]::GetFolderPath('Desktop')) ('ac-fsrfg-logs-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.zip')
    Compress-Archive -Path (Join-Path $tmp '*') -DestinationPath $zip -Force
    Remove-Item -LiteralPath $tmp -Recurse -Force
    Say "Saved: $zip"
}
catch [System.OperationCanceledException] { $code = 1 }
catch { Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red; $code = 2 }
Wait-Exit $NoPause.IsPresent
exit $code
