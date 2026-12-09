# UI parity kit: proves a change to the launcher's look kept every function (docs in tools/ui_parity/README.md).
#
# Capture a build (its folder holds sim-qvfr-launcher.exe):
#   powershell -ExecutionPolicy Bypass -File tools\ui_parity\ui_parity.ps1 -Capture -Build build\Release -Name baseline-a
# Compare two captures (functional differences fail; screenshots side by side):
#   powershell -ExecutionPolicy Bypass -File tools\ui_parity\ui_parity.ps1 -Compare -Before <run folder> -After <run folder>
#
# A capture stages the build's launcher with the installed Sim-QVFR's mods, sim-qvfr.ini, games\*.ini, runtime.ini and
# sessions\ (copied, never changed there) and a test mod with five tabs of its own (fixture\parity-mod) into
# <Root>\stage, always the same folder, so the paths the launcher shows are the same in every run. It starts that
# launcher (never the installed one), drives it through UI Automation off screen, and kills only the process it started.
param(
    [switch]$Capture,
    [switch]$Compare,
    [string]$Build = '',
    [string]$Name = '',
    [string]$Before = '',
    [string]$After = '',
    [string]$Out = '',
    [string]$Root = 'E:\Development\ReverseEngineer\sim-qvfr-local\launcher-ui',
    [string]$Seed = "$env:LOCALAPPDATA\Programs\Sim-QVFR",
    # Passes to run (all by default): dumps (English dark and light: tree dumps and screenshots), tab (the keyboard's
    # Tab order, English dark: the window comes to the front, so only with -Interactive), languages (the 10 other
    # languages, dark), replay.
    [string[]]$Passes = @('dumps', 'tab', 'languages', 'replay'),
    # The Tab walk takes the foreground and the keyboard for a few minutes: only when the PC is left alone for it.
    [switch]$Interactive,
    # Up to this many captures side by side (each in its own stage under <Root>\par\, its own launcher, never the
    # focus), merged into the run: English dark, English light, the replay and the languages in pairs. 0: one after
    # the other.
    [int]$Parallel = 0,
    # In-between rounds: English at 1440 x 900 only, the replay, the Tab walk (with -Interactive) and only the languages
    # whose lang\<code>.ini changed since -Since (a git ref; none: all). The final proof stays the full capture.
    [switch]$Quick,
    [string]$Since = '',
    [string[]]$Themes = @('dark', 'light'),  # the dumps pass's themes (a parallel capture's part)
    [string[]]$Games = @(),  # only these rail indices, "3,7" (a quick trial); empty: every game
    [string[]]$Only = @(),   # the languages pass for only these ("ru,tr"): captures with their own -Root run side by side
    # The scale the launcher draws at, in percent, whatever the display's (0: the display's): screenshots of one client
    # size are then always the same pixels, so captures from different displays pair up. 150: 1440 x 900 is 2160 x 1350.
    [int]$Scale = 150,
    [switch]$NoShots
)
$ErrorActionPreference = 'Stop'
# powershell -File passes "a,b" as one string: split lists here
$Passes = @($Passes | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Themes = @($Themes | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
if (-not $Interactive) { $Passes = @($Passes | Where-Object { $_ -ne 'tab' }) }
$kit = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $kit '..\..')).Path

# Pressed or chosen never, whatever page they are on: anything that leaves the launcher (a browser, Explorer, a file
# picker), sends or exports something, installs, removes or restores, changes Windows (OpenXR layers, OpenXR Toolkit),
# writes the game's own files (LMU's In-game settings), asks to accept the anti-cheat risk, or launches a game.
$Denylist = @(
    'kLaunch', 'kSupport', 'kDiscord', 'kKofiTile',                       # Launch; Ko-fi and Discord links
    'kUpdateCheck', 'kUpdateNow', 'kUpdateDownload', 'kUpdateInstall',    # the update check (network), download, install
    'kUpdateRollback', 'kUpdateSkip', 'kUpdateUnskip', 'kUpdateBadge', 'kGoStable', 'kImportSettings',
    'kDiagReport', 'kDiagExport', 'kDiagZip', 'kDiagLogs', 'kDiagCopy', 'kDiagClearCaptures', 'kDiagDescription',  # Report, logs
    'kReportOpen',
    'kModsOpenFolder', 'kModsAdd', 'kModsCheck', 'kModsReload', 'kModRemove0', 'kModInstall0', 'kModRestore0', 'kModSource0',
    'kModApprove0', 'kModOnline0', 'kModDetails0', 'kModDetailClose', 'kModDetailTech', 'kModDetailCopy',
    'kModDetailFolder', 'kModDetailSource', 'kModDetailRemove', 'kModDetailApprove', 'kModDetailSettings',
    'kMoreInstall0', 'kMoreRestore0', 'kPickerTick0', 'kPickerRetry0', 'kPickerSelectFound', 'kPickerSkip',
    'kPickerInstall', 'kPickerRetryIndex',
    'kProfileDelete', 'kProfileShare', 'kProfilePaste', 'kProfileSave', 'kProfileUpdate', 'kProfileUse', 'kProfileRevert',
    'kLayerApply', 'kLayerRevert', 'kLayerReset', 'kLayerOn', 'kLayerUp', 'kLayerDown', 'kLayerList',  # Windows' OpenXR layers (admin)
    'kDlssFolder', 'kNrFolder', 'kDlssIncluded', 'kHelmetFolder',          # Choose… file pickers, Explorer
    'kAntiCheat',                                                          # Run with anti-cheat: accept the risk
    'kCheckFix', 'kChecksBadge', 'kLaunchBadge',                           # a launch check's fix can change OpenXR Toolkit
    'kLmuSetting', 'kLmuReload', 'kLmuOpenFolder', 'kLmuRestore', 'kLmuFovReset',  # LMU's own files
    'kHotkeyKey', 'kHotkeyPad',                                            # catching a key from the real keyboard
    'kDevStock', 'kDevAbTable', 'kDevSwitch0',
    'kSearch', 'kSearchField', 'kSearchResult', 'kSheetField', 'kThemeToggle',
    'kUndoChange', 'kUndoBadge',  # the undo bar's Undo shows for 8 s after a change: pressing it would depend on timing
    'kVersion', 'kSettings', 'kPanelClose', 'kTopTab', 'kPage', 'kGameTab', 'kTabMenu', 'kMore', 'kOverviewCard'  # navigation
)
# Pop-up items never chosen (English names, as regular expressions).
$DenyItems = @('^Paste a shared profile', '^Manage profiles', '^Custom')  # Custom…: the colour panel over Settings
# Buttons the replay presses (setting buttons; every other button is left alone).
$ReplayButtons = @('kRestore', 'kShapeReset', 'kShapeRemove', 'kHotkeysReset', 'kColorReset', 'kColorPreset', 'kCheckOff',
                   'kCardMenu', 'kColorGame', 'kModSetting0')
$Languages = @('cs', 'de', 'es', 'fr', 'it', 'pl', 'pt-BR', 'ru', 'tr', 'zh-CN')
# The games' processes (the Tab walk waits while one runs).
$GameProcesses = @('Le Mans Ultimate', 'acs', 'AssettoCorsa', 'AC2-Win64-Shipping', 'acc', 'amerikatruck', 'eurotrucks2', 'rFactor2',
                   'X-Plane')
$ShotLanguages = @('zh-CN', 'de', 'ru')
$Sizes = @(@(1024, 768), @(1440, 900), @(1920, 1080))
if ($Quick) { $Sizes = @(, @(1440, 900)) }

function Import-Kit {
    if (-not ('UiParity.Session' -as [type])) {
        Add-Type -Path (Join-Path $kit 'UiParity.cs') -ReferencedAssemblies @(
            'UIAutomationClient', 'UIAutomationTypes', 'WindowsBase', 'System.Drawing', 'System.Core')
    }
    $h = Get-Content -Raw (Join-Path $repo 'src\launcher\mod_catalog.h')
    $m = Get-Content -Raw (Join-Path $repo 'src\mod_api\mod_settings.h')
    $consts = New-Object 'System.Collections.Generic.Dictionary[string,int]'
    $consts['kModsMax'] = [int]([regex]::Match($h, 'kModsMax\s*=\s*(\d+)').Groups[1].Value)
    $consts['kModSettingsMax'] = [int]([regex]::Match($m, 'kModSettingsMax\s*=\s*(\d+)').Groups[1].Value)
    [UiParity.Names]::Load((Join-Path $repo 'src\launcher\ui\window_state.h'), $consts)
    [UiParity.Session]::InitIds()
    [UiParity.Session]::PinDpi = [uint32]([Math]::Round($Scale * 96 / 100.0))
}

# A key in an ini's section set (added when missing), its line endings and encoding (UTF-8, no BOM) kept.
function Set-IniKey([string]$Path, [string]$Section, [string]$Key, [string]$Value) {
    $text = [IO.File]::ReadAllText($Path)
    $nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $lines = [Collections.Generic.List[string]]($text -split "`r?`n")
    $in = $false; $sectionAt = -1; $done = $false
    for ($i = 0; $i -lt $lines.Count; ++$i) {
        $l = $lines[$i]
        if ($l -match '^\s*\[(.+)\]\s*$') {
            if ($in -and -not $done) { $lines.Insert($i, "$Key=$Value"); $done = $true; break }
            $in = $Matches[1] -eq $Section
            if ($in) { $sectionAt = $i }
            continue
        }
        if ($in -and $l -match "^\s*$([regex]::Escape($Key))\s*=") { $lines[$i] = "$Key=$Value"; $done = $true; break }
    }
    if (-not $done) {
        if ($sectionAt -ge 0) { $lines.Add("$Key=$Value") }
        else { $lines.Add("[$Section]"); $lines.Add("$Key=$Value") }
    }
    [IO.File]::WriteAllText($Path, ($lines -join $nl), (New-Object Text.UTF8Encoding $false))
}

function Copy-Tree([string]$From, [string]$To, [string[]]$Skip = @()) {
    New-Item -ItemType Directory -Force $To | Out-Null
    Get-ChildItem -LiteralPath $From -Force | Where-Object { $Skip -notcontains $_.Name } | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination $To -Recurse -Force
    }
}

function New-Stage([string]$BuildFolder, [string]$RunFolder) {
    $stage = Join-Path $Root 'stage'
    if (Test-Path $stage) {
        if (-not (Test-Path (Join-Path $stage '.ui-parity-stage'))) { throw "$stage exists and is not a parity stage: not touched" }
        Get-Process -Name 'sim-qvfr-launcher' -ErrorAction SilentlyContinue |
            Where-Object { $_.Path -and $_.Path.StartsWith($stage, [StringComparison]::OrdinalIgnoreCase) } |
            ForEach-Object { Stop-Process -Id $_.Id -Force }
        Remove-Item -LiteralPath $stage -Recurse -Force
    }
    New-Item -ItemType Directory -Force $stage | Out-Null
    Set-Content -LiteralPath (Join-Path $stage '.ui-parity-stage') 'a UI parity kit stage: rebuilt by every capture'
    # the build: the launcher, the layer beside it (a development build's layout), lang\, helmet\, vulkan\
    $skipExt = @('.lib', '.exp', '.pdb', '.map', '.ilk', '.log')
    Get-ChildItem -LiteralPath $BuildFolder -File | Where-Object {
        $skipExt -notcontains $_.Extension.ToLowerInvariant() -and $_.Name -notmatch '^(sim_qvfr_tests|hang_watch_test)' -and
        @('sim-qvfr.ini', 'runtime.ini') -notcontains $_.Name
    } | ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination $stage }
    foreach ($d in 'lang', 'helmet', 'vulkan') {
        if (Test-Path (Join-Path $BuildFolder $d)) { Copy-Tree (Join-Path $BuildFolder $d) (Join-Path $stage $d) }
    }
    # the installed mods (their updates' and backups' folders left), and the parity test mod with a stand-in DLL (the
    # launcher never loads a mod's DLL: it hashes it)
    Copy-Tree (Join-Path $Seed 'mods') (Join-Path $stage 'mods') @('.backup', '.update')
    $mod = Join-Path $stage 'mods\parity-mod'
    Copy-Tree (Join-Path $kit 'fixture\parity-mod') $mod
    Copy-Item (Join-Path $repo 'sdk\examples\demo-mod\icon.png'), (Join-Path $repo 'sdk\examples\demo-mod\views.png') $mod
    [IO.File]::WriteAllBytes((Join-Path $mod 'sim-qvfr-parity-mod.dll'), [Text.Encoding]::ASCII.GetBytes("UI parity kit stand-in DLL`n"))
    $dllSha = (Get-FileHash -Algorithm SHA256 (Join-Path $mod 'sim-qvfr-parity-mod.dll')).Hash.ToLowerInvariant()
    # the seed: the installed settings, copied; the stage's own are put back from it before each launcher start
    $seedOut = Join-Path $RunFolder 'seed'
    New-Item -ItemType Directory -Force (Join-Path $seedOut 'games') | Out-Null
    Copy-Item -LiteralPath (Join-Path $Seed 'sim-qvfr.ini') $seedOut
    Get-ChildItem -LiteralPath (Join-Path $Seed 'games') -Filter *.ini | Copy-Item -Destination (Join-Path $seedOut 'games')
    if (Test-Path (Join-Path $Seed 'runtime.ini')) { Copy-Item -LiteralPath (Join-Path $Seed 'runtime.ini') $seedOut }
    if (Test-Path (Join-Path $Seed 'sessions')) { Copy-Tree (Join-Path $Seed 'sessions') (Join-Path $seedOut 'sessions') }
    $ini = Join-Path $seedOut 'sim-qvfr.ini'
    Set-IniKey $ini 'launcher' 'update_check' '0'       # no network
    Set-IniKey $ini 'launcher' 'update_asked' '1'       # no first-start question
    Set-IniKey $ini 'mods' 'parity-mod_sha256' $dllSha  # the test mod approved, so its game has a tab
    # No running game: runtime.ini's live_pid and live_ini name the game a Sim-QVFR launch is running (its live settings
    # file in the installed Sim-QVFR's logs). Left in, a replayed change would be pushed live into a game someone is
    # driving, as the launcher sends any change to a running game. Cleared, the stage's launchers never find one.
    $rt = Join-Path $seedOut 'runtime.ini'
    if (Test-Path $rt) {
        Set-IniKey $rt 'runtime' 'live_pid' '0'
        Set-IniKey $rt 'runtime' 'live_ini' ''
    }
    return $stage
}

# The stage's settings from the seed, before a launcher starts: each pass starts the same.
function Reset-Stage([string]$Stage, [string]$RunFolder, [string]$Language) {
    $seedOut = Join-Path $RunFolder 'seed'
    foreach ($d in 'games', 'sessions', 'profiles', 'logs') {
        $p = Join-Path $Stage $d
        if (Test-Path $p) { Remove-Item -LiteralPath $p -Recurse -Force }
    }
    Copy-Item -LiteralPath (Join-Path $seedOut 'sim-qvfr.ini') $Stage -Force
    Copy-Tree (Join-Path $seedOut 'games') (Join-Path $Stage 'games')
    if (Test-Path (Join-Path $seedOut 'sessions')) { Copy-Tree (Join-Path $seedOut 'sessions') (Join-Path $Stage 'sessions') }
    if (Test-Path (Join-Path $seedOut 'runtime.ini')) { Copy-Item -LiteralPath (Join-Path $seedOut 'runtime.ini') $Stage -Force }
    else { Remove-Item -LiteralPath (Join-Path $Stage 'runtime.ini') -ErrorAction SilentlyContinue }
    Set-IniKey (Join-Path $Stage 'sim-qvfr.ini') 'launcher' 'language' $Language
}

function Write-Log([string]$RunFolder, [string]$Text) {
    $line = '{0:HH:mm:ss} {1}' -f (Get-Date), $Text
    Write-Host $line
    Add-Content -LiteralPath (Join-Path $RunFolder 'capture.log') $line -Encoding UTF8
}

function Invoke-Pass([string]$Stage, [string]$RunFolder, [string]$Language, [string]$Theme, [scriptblock]$Body) {
    Reset-Stage $Stage $RunFolder $Language
    $s = [UiParity.Session]::Start((Join-Path $Stage 'sim-qvfr-launcher.exe'), $Theme)
    try {
        $s.SetSize(1440, 900)
        [void]$s.Settle()
        & $Body $s
    } finally {
        $s.Kill()  # this process only (Close would hide it to the tray)
        if ($s.Log) { Write-Log $RunFolder ("  session notes: " + $s.Log.Trim()) }
    }
}

if ($Capture) {
    if (-not $Build -or -not $Name) { throw '-Capture needs -Build <folder with sim-qvfr-launcher.exe> and -Name <run name>' }
    $buildFolder = (Resolve-Path $Build).Path
    if (-not (Test-Path (Join-Path $buildFolder 'sim-qvfr-launcher.exe'))) { throw "no sim-qvfr-launcher.exe in $buildFolder" }
    $run = Join-Path $Root "run-$Name"
    if (Test-Path $run) { throw "$run exists: pick another -Name" }
    New-Item -ItemType Directory -Force $run | Out-Null
    Import-Kit
    [IO.File]::WriteAllText((Join-Path $run 'ctl-names.json'), [UiParity.Names]::Map())
    $stage = New-Stage $buildFolder $run
    $exeSha = (Get-FileHash -Algorithm SHA256 (Join-Path $stage 'sim-qvfr-launcher.exe')).Hash
    $commit = ''
    try { $commit = (& git -C $repo -c safe.directory=* rev-parse HEAD 2>$null) } catch {}
    Write-Log $run "capture $Name of $buildFolder (launcher sha256 $exeSha; kit at $commit; scale $Scale%); stage $stage"
    $gameList = New-Object 'System.Collections.Generic.List[int]'
    foreach ($g in ($Games | ForEach-Object { $_ -split ',' } | Where-Object { $_ })) { $gameList.Add([int]$g) }
    $stats = [ordered]@{}
    $unreached = New-Object 'System.Collections.Generic.List[string]'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    if ($Quick -and $Passes -contains 'languages' -and $Only.Count -eq 0 -and $Since) {
        $changed = @(& git -C $repo -c safe.directory=* diff --name-only $Since HEAD -- lang 2>$null |
                     ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) } | Where-Object { $Languages -contains $_ })
        $Only = if ($changed.Count) { $changed } else { @('none') }
        Write-Log $run "quick: languages whose strings changed since $Since`: $($changed -join ', ')"
    }
    if ($Parallel -gt 0) {
        # The parts, each a capture of its own (this script again) under <Root>\par\<part>, then merged into $run.
        $langs = @($Languages | Where-Object { $Only.Count -eq 0 -or $Only -contains $_ })
        $parts = New-Object 'System.Collections.Generic.List[object]'
        if ($Passes -contains 'dumps') { foreach ($t in $Themes) { $parts.Add(@("en-$t", @('-Passes', 'dumps', '-Themes', $t))) } }
        if ($Passes -contains 'replay') { $parts.Add(@('replay', @('-Passes', 'replay'))) }
        if ($Passes -contains 'languages') {
            for ($i = 0; $i -lt $langs.Count; $i += 2) {
                $pair = @($langs[$i..([Math]::Min($i + 1, $langs.Count - 1))])
                $parts.Add(@(($pair -join '+'), @('-Passes', 'languages', '-Only', ($pair -join ','))))
            }
        }
        $running = New-Object 'System.Collections.Generic.List[object]'
        $queue = New-Object 'System.Collections.Generic.Queue[object]'
        foreach ($p in $parts) { $queue.Enqueue($p) }
        $parRoot = Join-Path $Root 'par'
        while ($queue.Count -gt 0 -or $running.Count -gt 0) {
            while ($queue.Count -gt 0 -and $running.Count -lt $Parallel) {
                $p = $queue.Dequeue()
                $proot = Join-Path $parRoot $p[0]
                if (Test-Path $proot) { Remove-Item -LiteralPath $proot -Recurse -Force }
                New-Item -ItemType Directory -Force $proot | Out-Null
                $a = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $PSCommandPath, '-Capture', '-Build', $buildFolder,
                       '-Name', 'part', '-Root', $proot, '-Seed', $Seed, '-Scale', $Scale) + $p[1]
                if ($Games.Count) { $a += @('-Games', ($Games -join ',')) }
                if ($NoShots) { $a += '-NoShots' }
                if ($Quick) { $a += '-Quick' }
                $proc = Start-Process powershell -ArgumentList $a -WindowStyle Hidden -PassThru `
                    -RedirectStandardOutput (Join-Path $proot 'out.log') -RedirectStandardError (Join-Path $proot 'err.log')
                $running.Add([object[]]@($p[0], $proc, $proot))
                Write-Log $run "part $($p[0]) started"
            }
            Start-Sleep -Seconds 5
            for ($k = $running.Count - 1; $k -ge 0; --$k) {
                $r = $running[$k]
                if (-not $r[1].HasExited) { continue }
                $running.RemoveAt($k)
                $part = Join-Path $r[2] 'run-part'
                foreach ($d in 'dumps', 'geometry', 'shots', 'replay') {
                    if (Test-Path (Join-Path $part $d)) { Copy-Tree (Join-Path $part $d) (Join-Path $run $d) }
                }
                if (Test-Path (Join-Path $part 'replay-skipped.txt')) { Copy-Item (Join-Path $part 'replay-skipped.txt') $run }
                $md = if (Test-Path (Join-Path $part 'capture.md')) { Get-Content (Join-Path $part 'capture.md') } else { @() }
                foreach ($l in $md) {
                    if ($l -match '^- (\S+): (\d+ (states|recorded).*)$') { $stats[$Matches[1]] = $Matches[2] }
                }
                $notes = $false
                foreach ($l in $md) {
                    if ($l -match '^## (Not reached|Stopped by the kit)') { $notes = $true; continue }
                    if ($l -match '^## ') { $notes = $false }
                    if ($notes -and $l -match '^- ' -and $l -notmatch '^- nothing') { $unreached.Add("$($r[0]): " + $l.Substring(2)) }
                }
                if (-not (Test-Path (Join-Path $part 'capture.md'))) { $unreached.Add("$($r[0]): the part stopped (see $($r[2])\err.log)") }
                Write-Log $run "part $($r[0]) done (exit $($r[1].ExitCode); $([int]$sw.Elapsed.TotalMinutes) min)"
            }
        }
        $Passes = @($Passes | Where-Object { $_ -eq 'tab' })  # the parts did the rest; the Tab walk, if asked, here
    }

    if ($Passes -contains 'dumps') {
        foreach ($theme in $Themes) {
            Invoke-Pass $stage $run 'en' $theme {
                param($s)
                $cap = New-Object UiParity.Capture
                $cap.Out = $run; $cap.Tag = "en-$theme"
                if (-not $NoShots) { $cap.Sizes = [int[][]]$Sizes }
                $ex = New-Object UiParity.Explorer($s, $cap)
                $ex.Run($gameList)
                $stats["en-$theme"] = "$($cap.States) states, $($cap.Elements) elements, $($cap.Shots) screenshots"
                $ex.Unreached | ForEach-Object { $unreached.Add("en-$($theme): $_") }
                $cap.Notes | ForEach-Object { $unreached.Add("en-$($theme): $_") }
                Write-Log $run "pass en-$theme`: $($stats["en-$theme"]) ($([int]$sw.Elapsed.TotalMinutes) min)"
            }
        }
    }
    # The Tab walk brings its window to the front (keys are posted, but the focus has to be its): never while a game
    # runs, so nothing typed for the game lands in it. Up to an hour's wait, else the pass is left out (said below).
    $gamesRunning = {
        @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $GameProcesses -contains $_.ProcessName -or $_.ProcessName -like 'AC2*' })
    }
    $tabWait = [Diagnostics.Stopwatch]::StartNew()
    while ($Passes -contains 'tab' -and (& $gamesRunning).Count -gt 0 -and $tabWait.Elapsed.TotalMinutes -lt 60) { Start-Sleep -Seconds 15 }
    if ($Passes -contains 'tab' -and (& $gamesRunning).Count -gt 0) {
        $unreached.Add('tab: left out, a game ran for the whole hour the pass waited')
    } elseif ($Passes -contains 'tab') {
        Invoke-Pass $stage $run 'en' 'dark' {
            param($s)
            $cap = New-Object UiParity.Capture
            $cap.Out = $run; $cap.Tag = 'en-dark'; $cap.Dumps = $false; $cap.TabWalk = $true
            $ex = New-Object UiParity.Explorer($s, $cap)
            $ex.Mores = $false; $ex.CardMenus = $false
            $ex.Run($gameList)
            $stats['tab'] = "$($cap.States) states walked"
            $cap.Notes | ForEach-Object { $unreached.Add("tab: $_") }
            Write-Log $run "pass tab order: $($stats['tab']) ($([int]$sw.Elapsed.TotalMinutes) min)"
        }
    }
    if ($Passes -contains 'languages') {
        foreach ($lang in ($Languages | Where-Object { $Only.Count -eq 0 -or $Only -contains $_ })) {
            Invoke-Pass $stage $run $lang 'dark' {
                param($s)
                $cap = New-Object UiParity.Capture
                $cap.Out = $run; $cap.Tag = "$lang-dark"
                if (-not $NoShots -and $ShotLanguages -contains $lang) { $cap.Sizes = [int[][]]@(, @(1440, 900)); $cap.ShotMores = $false }
                $ex = New-Object UiParity.Explorer($s, $cap)
                $ex.CardMenus = $false  # each card's menu is the same one item: read in English
                $ex.Run($gameList)
                $stats["$lang-dark"] = "$($cap.States) states, $($cap.Elements) elements, $($cap.Shots) screenshots"
                $ex.Unreached | ForEach-Object { $unreached.Add("$lang`: $_") }
                Write-Log $run "pass $lang-dark: $($stats["$lang-dark"]) ($([int]$sw.Elapsed.TotalMinutes) min)"
            }
        }
    }
    if ($Passes -contains 'replay') {
        Invoke-Pass $stage $run 'en' 'dark' {
            param($s)
            $r = New-Object UiParity.Replay
            $r.S = $s; $r.IniFolder = $stage
            foreach ($d in $Denylist) { [void]$r.Deny.Add($d) }
            foreach ($d in $DenyItems) { $r.DenyItems.Add($d) }
            foreach ($b in $ReplayButtons) { [void]$r.Buttons.Add($b) }
            $r.Open((Join-Path $run 'replay\replay.jsonl'))
            try {
                $ex = New-Object UiParity.Explorer($s, $null)
                $r.RunAll($ex, $gameList)
            } finally { $r.Close() }
            [IO.File]::WriteAllLines((Join-Path $run 'replay-skipped.txt'), $r.Skipped)
            $stats['replay'] = "$($r.Actions) recorded actions ($($r.Menus) pop-ups opened, $($r.Sheets) sheets cancelled), $($r.Skipped.Count) controls skipped"
            $ex.Unreached | ForEach-Object { $unreached.Add("replay: $_") }
            Write-Log $run "pass replay: $($stats['replay']) ($([int]$sw.Elapsed.TotalMinutes) min)"
        }
    }
    # what was normalised, and what could not be reached
    $norm = [UiParity.Norm]::Used
    $md = @("# Capture $Name", '', "Build: $buildFolder", "Launcher SHA-256: $exeSha", "Kit commit: $commit",
            "Scale: $Scale% ($([UiParity.Session]::PinDpi) DPI; 0: the display's)",
            "Took $([int]$sw.Elapsed.TotalMinutes) min", '', '## Passes', '')
    foreach ($k in $stats.Keys) { $md += "- $k`: $($stats[$k])" }
    $md += @('', '## Normalised in names, help and values', '')
    if ($norm.Count) { foreach ($n in $norm) { $md += "- $n" } } else { $md += '- nothing matched' }
    $md += '- left out of the replay''s tree changes: the undo bar (its text and Undo: kUndoChange, kUndoBadge), shown for 8 s after a change'
    $md += '- geometry (each element''s rectangle, IsOffscreen) kept apart in geometry\: never a failure'
    $md += @('', '## Stopped by the kit', '')
    $md += if ([UiParity.Session]::WatchdogLog) { [UiParity.Session]::WatchdogLog.Trim() -split "`n" | ForEach-Object { "- $_" } } else { '- nothing: no launcher started a process' }
    $md += @('', '## Not reached', '')
    if ($unreached.Count) { foreach ($u in $unreached) { $md += "- $u" } } else { $md += '- nothing' }
    [IO.File]::WriteAllLines((Join-Path $run 'capture.md'), [string[]]$md)
    Write-Log $run "done: $run"
}

if ($Compare) {
    if (-not $Before -or -not $After) { throw '-Compare needs -Before and -After run folders' }
    Import-Kit
    $b = (Resolve-Path $Before).Path; $a = (Resolve-Path $After).Path
    if (-not $Out) { $Out = Join-Path $Root ('compare-{0}-vs-{1}' -f (Split-Path $b -Leaf), (Split-Path $a -Leaf)) }
    $fails = [UiParity.Compare]::Run($b, $a, $Out, '')
    Write-Host "compare: $Out\summary.md ($fails functional differences)"
    Get-Content (Join-Path $Out 'summary.md')
    exit ([int]($fails -gt 0))
}
