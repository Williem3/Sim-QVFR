# ACC graphics profiles for Sim-QVFR's settings resilience runs: Assetto Corsa Competizione's menuSettings.json switched
# to one of a few graphics setups and back again. Called by backup-and-switch.cmd and restore-mine.cmd beside it.
#   acc-profiles.ps1 -Switch <profile>   the first time: your own menuSettings.json kept as menuSettings.user-backup.json
#                                        (never overwritten afterwards); then the profile, made from that backup with
#                                        only its listed keys changed, written over menuSettings.json
#   acc-profiles.ps1 -Restore            your backup copied back over menuSettings.json (the backup is kept)
#   acc-profiles.ps1 -List               the profiles and the keys each changes
#   acc-profiles.ps1 -Switch <p> -OutFile <file> -From <file>   (checks: the profile made from <From> into <OutFile>, no
#                                        backup, ACC's own file untouched)
#   acc-profiles.ps1 -Switch launch-<n> -Start <launcher>   the numbered launch files (package root): the profile made
#                                        from the backup, its keys read back from the written file, one line of what was
#                                        set, then Sim-QVFR's launcher started straight into ACC (-acc)
# Phase 8 (accset7): ACC also keeps its scalability groups in AppData\Local\AC2\Saved\Config\WindowsNoEditor\
# GameUserSettings.ini [ScalabilityGroups]; accset5's "Effects one step down" left sg.EffectsQuality=0 there and the next
# launches started at Effects Low. A launch file and the restore also back that file up (once, GameUserSettings.user-
# backup.ini beside it, never overwritten) and set that section to the baseline: accset1's first snapshot (2026-12-02
# 06:56, before any test changed it: sg.ShadingQuality=3 alone; no copy of the file from before the tests exists), every
# other section left as it is, read back. A launch also writes games\acc\acc-launch-expected.txt beside the steps files:
# every graphics key the launch set up, which the session compares with what ACC reads (the "Settings not as intended"
# card names each difference).
# Each profile changes its keys in graphicOptions and in customGraphicOptions, wherever the key is in that block, and
# nothing else: the file's text stays as ACC wrote it except for those values. Refuses while ACC is running (it writes
# the file itself when it closes).
param([string]$Switch = '',
      [switch]$Restore,
      [switch]$List,
      [string]$From = '',
      [string]$OutFile = '',
      [string]$ConfigDir = '',  # checks only: another folder in place of ACC's Config
      [string]$GusDir = '',     # checks only: another folder in place of ACC's AppData ...\WindowsNoEditor
      [string]$ExpectedFile = '',  # checks only: where the launch's expected keys go (else beside the launcher's games\acc)
      [string]$Start = '')      # the launcher to start once the profile is written and read back (-acc: into ACC)
$ErrorActionPreference = 'Stop'

# Every profile also sets skipIntroSequence (top level), and pre-selects Monza practice in the single player menu for
# the season the menu has selected (singlePlayerSeason): seasonGameMode.<season> = "Practice" and
# globalSeasonTrackName.<season> = "monza". The game still starts in its menu: a session is started by hand.
$common = [ordered]@{ 'skipIntroSequence' = 'true' }
$quality32 = 'viewDistanceQuality', 'antiAliasingQuality', 'shadowQuality', 'postProcessQuality', 'textureQuality',
             'effectsQuality', 'foliageQuality', 'foliageLodQuality', 'shadowDistanceQuality', 'volumetricFog'
$profiles = [ordered]@{
    'mine-skip-intro' = [ordered]@{}
    'dlss-off-taa'    = [ordered]@{ 'dLSSEnable' = 'false'; 'aMDFSREnable' = 'false'; 'isAATemporal' = 'true' }
    'dlss-off-fsr'    = [ordered]@{ 'dLSSEnable' = 'false'; 'aMDFSREnable' = 'true' }
    'dlss-off-no-aa'  = [ordered]@{ 'dLSSEnable' = 'false'; 'aMDFSREnable' = 'false'; 'isAATemporal' = 'false';
                                    'temporalUpsampling' = 'false'; 'antiAliasingQuality' = '0' }
    'dlss-on-res80'   = [ordered]@{ 'resolutionQuality' = '80' }
    'dlss-on-pd120'   = [ordered]@{ 'pixelDensity' = '1.2' }
    'one-step-down'   = [ordered]@{}  # (3 -> 2 for the quality keys, mirrorQualityLevel 4 -> 3, bloomQuality 5 -> 4)
    # The three launches of a test run (the numbered files in the package root), each from the backup, your own Epic
    # settings otherwise
    'launch-1'        = [ordered]@{ 'dLSSEnable' = 'true'; 'aMDFSREnable' = 'false' }
    'launch-2'        = [ordered]@{ 'dLSSEnable' = 'false'; 'aMDFSREnable' = 'false'; 'isAATemporal' = 'false' }
    'launch-3'        = [ordered]@{ 'dLSSEnable' = 'false'; 'aMDFSREnable' = 'true'; 'aMDFSRQuality' = '1' }
}
$descriptions = [ordered]@{
    'mine-skip-intro' = 'your settings, the intro skipped'
    'dlss-off-taa'    = 'DLSS and FSR off, UE temporal AA on (isAATemporal)'
    'dlss-off-fsr'    = 'DLSS off, AMD FSR on'
    'dlss-off-no-aa'  = 'DLSS and FSR off, temporal AA and temporal upsampling off, antiAliasingQuality 0 (no AA)'
    'dlss-on-res80'   = 'your settings with resolutionQuality 80'
    'dlss-on-pd120'   = 'your settings with pixelDensity 1.2'
    'one-step-down'   = 'every quality key at 3 set to 2, mirrorQualityLevel 4 -> 3, bloomQuality 5 -> 4 (gfxPreset as is)'
    'launch-1'        = 'launch 1 of 3: DLSS on, FSR off'
    'launch-2'        = 'launch 2 of 3: DLSS off, FSR off, AA FXAA'
    'launch-3'        = 'launch 3 of 3: DLSS off, FSR on (Quality)'
}

$config = if ($ConfigDir) { $ConfigDir } else { Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'Assetto Corsa Competizione\Config' }
$menu = Join-Path $config 'menuSettings.json'
$backup = Join-Path $config 'menuSettings.user-backup.json'
$utf8 = New-Object Text.UTF8Encoding($false)
$gusFolder = if ($GusDir) { $GusDir } elseif ($ConfigDir) { $ConfigDir } else { Join-Path $env:LOCALAPPDATA 'AC2\Saved\Config\WindowsNoEditor' }
$gus = Join-Path $gusFolder 'GameUserSettings.ini'
$gusBackup = Join-Path $gusFolder 'GameUserSettings.user-backup.ini'
# accset1's first snapshot (2026-12-02 06:56): the scalability groups before any test changed them
$gusBaseline = [ordered]@{ 'sg.ShadingQuality' = '3' }

# GameUserSettings.ini's [ScalabilityGroups] set to the baseline (its other sections as they are); the lines that changed.
function Set-GusBaseline {
    if (-not (Test-Path -LiteralPath $gus)) { return @("  GameUserSettings.ini not found at $gus (left alone)") }
    if (-not (Test-Path -LiteralPath $gusBackup)) { Copy-Item -LiteralPath $gus -Destination $gusBackup }
    $text = [IO.File]::ReadAllText($gus)
    $eol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $lines = $text -split "`r?`n"
    $start = -1
    for ($i = 0; $i -lt $lines.Count; $i++) { if ($lines[$i].Trim() -eq '[ScalabilityGroups]') { $start = $i; break } }
    $body = @($gusBaseline.Keys | ForEach-Object { "$_=$($gusBaseline[$_])" })
    $before = @()
    if ($start -lt 0) {
        $lines = @('[ScalabilityGroups]') + $body + @('') + $lines
    } else {
        $end = $start + 1
        while ($end -lt $lines.Count -and -not $lines[$end].StartsWith('[')) { $end++ }
        $before = @($lines[($start + 1)..($end - 1)] | Where-Object { $_.Trim() -ne '' })
        $lines = @($lines[0..$start]) + $body + @('') + @(if ($end -lt $lines.Count) { $lines[$end..($lines.Count - 1)] } else { @() })
    }
    [IO.File]::WriteAllText($gus, ($lines -join $eol), (New-Object Text.ASCIIEncoding))
    # read back
    $back = [IO.File]::ReadAllText($gus) -split "`r?`n"
    $s = [array]::IndexOf($back, '[ScalabilityGroups]')
    $got = @()
    for ($i = $s + 1; $i -lt $back.Count -and -not $back[$i].StartsWith('['); $i++) { if ($back[$i].Trim()) { $got += $back[$i].Trim() } }
    if (($got -join ',') -ne ($body -join ',')) { throw "GameUserSettings.ini's [ScalabilityGroups] didn't read back as set ($($got -join ', '))" }
    return @("  GameUserSettings.ini [ScalabilityGroups]: $(if ($before.Count) { $before -join ', ' } else { '(empty)' }) -> $($body -join ', ') (accset1's first snapshot; read back)")
}

# Every graphics key of a menuSettings.json text as the session's snapshot names them (menu.<block>.<key>=<value>, the
# value's JSON text), and the scalability baseline (gus.ScalabilityGroups.<key>=<value>).
function Get-ExpectedKeys([string]$text) {
    $out = @()
    foreach ($block in 'graphicOptions', 'customGraphicOptions') {
        $span = Find-Block $text $block
        if (-not $span) { continue }
        $inner = $text.Substring($span[0], $span[1] - $span[0] + 1)
        foreach ($m in [regex]::Matches($inner, '(?m)^\t\t"([^"]+)":\s*([^,\r\n{]+?)\s*,?\s*$')) {
            $out += "menu.$block.$($m.Groups[1].Value)=$($m.Groups[2].Value.Trim())"
        }
    }
    foreach ($k in 'texCap', 'texDDS', 'texMips', 'skipIntroSequence') {
        $m = [regex]::Match($text, '(?m)^\t"' + $k + '":\s*([^,\r\n]+)')
        if ($m.Success) { $out += "menu.$k=$($m.Groups[1].Value.Trim())" }
    }
    foreach ($k in $gusBaseline.Keys) { $out += "gus.ScalabilityGroups.$k=$($gusBaseline[$k])" }
    $out += 'gus.ScalabilityGroups.sg.EffectsQuality=(none)'  # (the baseline has none: ACC takes the menu's)
    return $out
}

function Test-AccRunning { return [bool](Get-Process -Name 'AC2-Win64-Shipping' -ErrorAction SilentlyContinue) }

# The text span of the object that follows "<name>": at the top level (its braces), or $null.
function Find-Block([string]$text, [string]$name) {
    $m = [regex]::Match($text, '(?m)^\t"' + [regex]::Escape($name) + '":\s*\{')
    if (-not $m.Success) { return $null }
    $start = $m.Index + $m.Length - 1
    $depth = 0; $inString = $false
    for ($i = $start; $i -lt $text.Length; $i++) {
        $c = $text[$i]
        if ($inString) {
            if ($c -eq '\') { $i++ } elseif ($c -eq '"') { $inString = $false }
            continue
        }
        if ($c -eq '"') { $inString = $true }
        elseif ($c -eq '{') { $depth++ }
        elseif ($c -eq '}') { $depth--; if ($depth -eq 0) { return @($start, $i) } }
    }
    return $null
}

# Sets "key": value (a scalar) at the block's own level (one tab deeper than the block's name). Returns the text and
# whether the key was there.
function Set-InBlock([string]$text, [object[]]$span, [string]$key, [string]$value) {
    $inner = $text.Substring($span[0], $span[1] - $span[0] + 1)
    $pattern = '(?m)^(\t\t"' + [regex]::Escape($key) + '":\s*)([^,\r\n]+)'
    $m = [regex]::Match($inner, $pattern)
    if (-not $m.Success) { return @($text, $false) }
    $inner = $inner.Substring(0, $m.Groups[2].Index) + $value + $inner.Substring($m.Groups[2].Index + $m.Groups[2].Length)
    return @(($text.Substring(0, $span[0]) + $inner + $text.Substring($span[1] + 1)), $true)
}

function Get-InBlock([string]$text, [object[]]$span, [string]$key) {
    $inner = $text.Substring($span[0], $span[1] - $span[0] + 1)
    $m = [regex]::Match($inner, '(?m)^\t\t"' + [regex]::Escape($key) + '":\s*([^,\r\n]+)')
    if ($m.Success) { return $m.Groups[1].Value.Trim() } else { return $null }
}

function Set-TopLevel([string]$text, [string]$key, [string]$value) {
    $m = [regex]::Match($text, '(?m)^(\t"' + [regex]::Escape($key) + '":\s*)([^,\r\n]+)')
    if (-not $m.Success) { throw "menuSettings.json has no $key" }
    return $text.Substring(0, $m.Groups[2].Index) + $value + $text.Substring($m.Groups[2].Index + $m.Groups[2].Length)
}

# The keys a profile changes in each graphics block, from the file's own values (one-step-down reads them).
function Get-ProfileChanges([string]$text, [string]$name, [string]$block) {
    $span = Find-Block $text $block
    $changes = [ordered]@{}
    if (-not $span) { return $changes }
    if ($name -eq 'one-step-down') {
        foreach ($k in $quality32) { if ((Get-InBlock $text $span $k) -eq '3') { $changes[$k] = '2' } }
        if ((Get-InBlock $text $span 'mirrorQualityLevel') -eq '4') { $changes['mirrorQualityLevel'] = '3' }
        if ((Get-InBlock $text $span 'bloomQuality') -eq '5') { $changes['bloomQuality'] = '4' }
    } else {
        foreach ($k in $profiles[$name].Keys) { if ($null -ne (Get-InBlock $text $span $k)) { $changes[$k] = $profiles[$name][$k] } }
    }
    return $changes
}

function New-Profile([string]$text, [string]$name) {
    $report = @()
    foreach ($block in 'graphicOptions', 'customGraphicOptions') {
        $changes = Get-ProfileChanges $text $name $block
        foreach ($k in $changes.Keys) {
            $span = Find-Block $text $block
            $old = Get-InBlock $text $span $k
            $r = Set-InBlock $text $span $k $changes[$k]
            $text = $r[0]
            $report += "  $block.$k $old -> $($changes[$k])"
        }
    }
    foreach ($k in $common.Keys) { $text = Set-TopLevel $text $k $common[$k]; $report += "  $k -> $($common[$k])" }
    # Monza practice pre-selected for the season the single player menu has selected
    $season = [regex]::Match($text, '(?m)^\t"singlePlayerSeason":\s*"([^"]*)"').Groups[1].Value
    if ($season) {
        foreach ($pair in @(@('seasonGameMode', '"Practice"'), @('globalSeasonTrackName', '"monza"'))) {
            $span = Find-Block $text $pair[0]
            if (-not $span) { continue }
            $r = Set-InBlock $text $span $season $pair[1]
            if ($r[1]) { $text = $r[0] }
            else {  # the season not in that block yet: added as its first entry
                $open = $span[0] + 1
                $nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
                $text = $text.Substring(0, $open) + $nl + "`t`t`"$season`": $($pair[1])," + $text.Substring($open)
            }
            $report += "  $($pair[0]).$season -> $($pair[1])"
        }
    }
    # Still JSON, or nothing is written
    try { $null = $text | ConvertFrom-Json } catch { throw "the profile $name didn't come out as JSON: nothing written ($_)" }
    return @($text, $report)
}

if ($List) {
    foreach ($p in $profiles.Keys) { "{0,-16} {1}" -f $p, $descriptions[$p] }
    return
}

if ($Restore) {
    if (Test-AccRunning) { throw 'ACC is running: close it first (it writes menuSettings.json when it closes)' }
    if (-not (Test-Path -LiteralPath $backup)) { throw "No backup to restore: $backup isn't there (no profile was switched to yet)" }
    Copy-Item -LiteralPath $backup -Destination $menu -Force
    $same = (Get-FileHash -LiteralPath $backup).Hash -eq (Get-FileHash -LiteralPath $menu).Hash
    if (-not $same) { throw 'The copy back did not take: menuSettings.json differs from your backup' }
    "Restored: your own settings are back in $menu"
    Set-GusBaseline
    "(your backup stays as $backup)"
    return
}

if (-not $Switch) { throw 'Name a profile (-Switch <name>, or -List to see them)' }
if (-not $profiles.Contains($Switch)) { throw "No profile named $Switch. Profiles: $($profiles.Keys -join ', ')" }

if ($OutFile) {  # a check: from a given file into another, nothing of ACC's touched
    $source = [IO.File]::ReadAllText($From, $utf8)
    $made = New-Profile $source $Switch
    [IO.File]::WriteAllText($OutFile, $made[0], $utf8)
    "$Switch made from $From into $OutFile"
    $made[1]
    return
}

if (Test-AccRunning) {
    if ($Start) { 'ACC is running: quit it first (it writes its settings when it quits), then run this file again. Nothing was changed.'; exit 1 }
    throw 'ACC is running: close it first (it writes menuSettings.json when it closes)'
}
if (-not (Test-Path -LiteralPath $menu)) { throw "ACC's settings aren't at $menu" }
if (-not (Test-Path -LiteralPath $backup)) {
    Copy-Item -LiteralPath $menu -Destination $backup
    "Your own settings kept as $backup (used for every profile, never overwritten; restore-mine.cmd puts them back)"
}
$source = [IO.File]::ReadAllText($backup, $utf8)
$made = New-Profile $source $Switch
[IO.File]::WriteAllText($menu, $made[0], $utf8)
if ($Start) {
    # Read back from the written file: every key of the profile in both graphics blocks, and the intro skipped
    $written = [IO.File]::ReadAllText($menu, $utf8)
    $bad = @()
    foreach ($block in 'graphicOptions', 'customGraphicOptions') {
        $span = Find-Block $written $block
        foreach ($k in $profiles[$Switch].Keys) {
            $v = if ($span) { Get-InBlock $written $span $k } else { $null }
            if ($null -ne $v -and $v -ne $profiles[$Switch][$k]) { $bad += "$block.$k is $v" }
        }
    }
    if ($written -notmatch '(?m)^\t"skipIntroSequence":\s*true') { $bad += 'skipIntroSequence is not true' }
    if ($bad.Count) { "The written settings don't read back as set ($($bad -join '; ')): your backup is untouched, ACC not started."; exit 1 }
    $gusLines = Set-GusBaseline
    $gusLines
    $expected = if ($ExpectedFile) { $ExpectedFile } else { Join-Path (Split-Path -Parent $Start) 'games\acc\acc-launch-expected.txt' }
    $lines = @("# written by acc-profiles.ps1 -Switch $Switch at $((Get-Date).ToString('yyyy-MM-dd HH:mm:ss')): the graphics keys this launch set up",
               "launch=$Switch", "written=$([DateTimeOffset]::Now.ToUnixTimeSeconds())") + (Get-ExpectedKeys $written)
    [IO.File]::WriteAllText($expected, ($lines -join "`r`n") + "`r`n", $utf8)
    "  the launch's graphics keys ($((Get-ExpectedKeys $written).Count)) written to $expected for the session's check"
    $keys = ($profiles[$Switch].Keys | ForEach-Object { "$_=$($profiles[$Switch][$_])" }) -join ', '
    "$($descriptions[$Switch]): set $keys (read back), intro skipped, Monza practice; starting Sim-QVFR into ACC"
    Start-Process -FilePath $Start -ArgumentList '-acc' -WorkingDirectory (Split-Path -Parent $Start)
    exit 0
}
"Switched to $Switch ($($descriptions[$Switch])), made from your backup:"
$made[1]
'Start ACC now. restore-mine.cmd puts your own settings back.'
