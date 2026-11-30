# Checks Sim-QVFR's installer (packaging\installer\sim-qvfr.iss) against the package it was built from:
#   powershell -ExecutionPolicy Bypass -File tools\installer-check.ps1 -Setup <sim-qvfr-setup-<v>.exe> -Stage <package folder>
# 1. The package has no mods\, and the script installs nothing but the package folder's files.
# 2. A silent per-user install into a scratch folder (/VERYSILENT /CURRENTUSER /DIR=...) installs exactly the package's
#    files, registers an uninstall entry (HKCU) and a Start menu shortcut, and needs no admin.
# 3. As if used and updated: settings, profiles, a game's settings, logs, a mod, an update's backup and a file a later
#    release added. A silent uninstall (keeping data, the default) removes the program, mods\, update\ and the added file,
#    keeps sim-qvfr.ini, profiles\, games\ and logs\, and removes its uninstall entry and shortcut.
# 4. A second silent install with /COPYFROM=<a portable folder> copies its settings (sim-qvfr.ini, profiles\, games\),
#    never its mods\ or program files, and leaves the portable folder as it was; /KEEPDATA=0 then removes everything.
# Refuses to run while Sim-QVFR is installed for this user (the same AppId would be replaced, then removed).
param([Parameter(Mandatory = $true)][string]$Setup,
      [Parameter(Mandatory = $true)][string]$Stage)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$appId = '{A15D5C86-8B48-4FC6-87CF-4C414F94F710}_is1'
$uninstallKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\$appId"
$failures = 0
function Check([bool]$ok, [string]$what) {
    if ($ok) { Write-Host "ok   $what" } else { Write-Host "FAIL $what"; $script:failures++ }
}
function Files([string]$root) {
    @(Get-ChildItem -LiteralPath $root -Recurse -File -Force | ForEach-Object { $_.FullName.Substring($root.Length + 1) } | Sort-Object)
}
function Wait-Gone([scriptblock]$still, [int]$seconds = 60) {
    for ($i = 0; $i -lt $seconds * 4 -and (& $still); ++$i) { Start-Sleep -Milliseconds 250 }
}

# Windows keeps one uninstall entry per AppId: a test install takes it over, and its uninstall removes it, leaving a
# real install without its Apps entry. So never beside one, registered or not.
if (Test-Path -LiteralPath $uninstallKey) { throw "Sim-QVFR is installed for this user ($uninstallKey): uninstall it first, or test on another account" }
$defaultInstall = Join-Path $env:LOCALAPPDATA 'Programs\Sim-QVFR\unins000.exe'
if (Test-Path -LiteralPath $defaultInstall) { throw "Sim-QVFR is installed in $(Split-Path -Parent $defaultInstall): uninstall it first, or test on another account" }
$Setup = (Resolve-Path -LiteralPath $Setup).Path
$Stage = (Resolve-Path -LiteralPath $Stage).Path

# 1. Static.
Check (-not (Test-Path -LiteralPath (Join-Path $Stage 'mods'))) 'the package has no mods\'
$sources = @(Select-String -LiteralPath (Join-Path $repo 'packaging\installer\sim-qvfr.iss') -Pattern '^\s*Source:' | ForEach-Object { $_.Line })
Check (($sources | Where-Object { $_ -notmatch 'Source: "\{#StageDir\}' }).Count -eq 0 -and $sources.Count -gt 0) 'the installer takes files from the package folder only'

$scratch = Join-Path $env:TEMP ('sqvfr-installer-check-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
$app = Join-Path $scratch 'app'
New-Item -ItemType Directory -Path $scratch | Out-Null
try {
    # 2. Install.
    $p = Start-Process -FilePath $Setup -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/CURRENTUSER',
                                                          "/DIR=`"$app`"", '/TASKS=""', "/LOG=`"$scratch\install.log`"") -PassThru -Wait
    Check ($p.ExitCode -eq 0) "silent install exits 0 ($($p.ExitCode))"
    $installed = Files $app | Where-Object { $_ -notlike 'unins000.*' }
    $packaged = Files $Stage
    $diff = Compare-Object $packaged $installed
    Check (-not $diff) "installed files = the package's files ($($packaged.Count))$(if ($diff) { ': ' + (($diff | ForEach-Object { $_.SideIndicator + $_.InputObject }) -join ', ') })"
    $hashOk = $true
    foreach ($f in $packaged) {
        if ((Get-FileHash -LiteralPath (Join-Path $Stage $f)).Hash -ne (Get-FileHash -LiteralPath (Join-Path $app $f)).Hash) { $hashOk = $false }
    }
    Check $hashOk 'every installed file as packaged'
    Check (Test-Path -LiteralPath (Join-Path $app 'unins000.exe')) 'an uninstaller'
    $entry = Get-ItemProperty -LiteralPath $uninstallKey -ErrorAction SilentlyContinue
    Check ($entry -and $entry.DisplayName -eq 'Sim-QVFR' -and $entry.InstallLocation.TrimEnd('\') -eq $app) 'the uninstall entry in Apps (per-user, HKCU)'
    $shortcut = Join-Path ([Environment]::GetFolderPath('Programs')) 'Sim-QVFR.lnk'
    Check (Test-Path -LiteralPath $shortcut) 'the Start menu shortcut'
    Check (-not (Test-Path -LiteralPath (Join-Path ([Environment]::GetFolderPath('Desktop')) 'Sim-QVFR.lnk'))) 'no desktop shortcut unless asked'

    # 3. Used and updated, then uninstalled keeping data.
    Add-Content -LiteralPath (Join-Path $app 'sim-qvfr.ini') -Value "`r`n[test]`r`nmine=1"
    foreach ($f in 'profiles\Night.ini', 'games\lmu\sim-qvfr-lmu.ini', 'logs\session-1.log', 'mods\lmu\mod.json',
                   'update\backup-1.9.0\sim-qvfr-launcher.exe', 'layer\added-by-update.dll') {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent (Join-Path $app $f)) | Out-Null
        Set-Content -LiteralPath (Join-Path $app $f) -Value 'x'
    }
    $p = Start-Process -FilePath (Join-Path $app 'unins000.exe') -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART') -PassThru -Wait
    Wait-Gone { Test-Path -LiteralPath $uninstallKey }
    Wait-Gone { Test-Path -LiteralPath (Join-Path $app 'unins000.exe') }
    Start-Sleep -Seconds 1
    $left = Files $app
    Check (($left | Where-Object { $_ -notmatch '^(sim-qvfr\.ini|profiles\\|games\\|logs\\)' }).Count -eq 0) "uninstall removes the program, mods\, update\ and an update's new file (left: $($left -join ', '))"
    Check ((Select-String -LiteralPath (Join-Path $app 'sim-qvfr.ini') -Pattern 'mine=1' -Quiet) -and
           (Test-Path (Join-Path $app 'profiles\Night.ini')) -and (Test-Path (Join-Path $app 'games\lmu\sim-qvfr-lmu.ini')) -and
           (Test-Path (Join-Path $app 'logs\session-1.log'))) 'it keeps sim-qvfr.ini, profiles\, games\ and logs\ (the default)'
    Check (-not (Test-Path -LiteralPath $uninstallKey) -and -not (Test-Path -LiteralPath $shortcut)) 'its uninstall entry and shortcut are gone'

    # 4. A portable folder's settings copied on install; then everything removed.
    Remove-Item -LiteralPath $app -Recurse -Force
    $portable = Join-Path $scratch 'portable'
    foreach ($f in 'sim-qvfr-launcher.exe', 'sim-qvfr.ini', 'profiles\Race.ini', 'games\ats\sim-qvfr-ats.ini', 'mods\scs\mod.json', 'logs\old.log') {
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent (Join-Path $portable $f)) | Out-Null
        Set-Content -LiteralPath (Join-Path $portable $f) -Value "portable $f"
    }
    $before = Files $portable | ForEach-Object { $_ + '=' + (Get-FileHash -LiteralPath (Join-Path $portable $_)).Hash }
    $p = Start-Process -FilePath $Setup -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/CURRENTUSER',
                                                          "/DIR=`"$app`"", '/TASKS=""', "/COPYFROM=`"$portable`"") -PassThru -Wait
    Check ($p.ExitCode -eq 0) 'install with /COPYFROM exits 0'
    Check ((Get-Content -LiteralPath (Join-Path $app 'sim-qvfr.ini') -Raw) -match 'portable sim-qvfr\.ini' -and
           (Test-Path (Join-Path $app 'profiles\Race.ini')) -and (Test-Path (Join-Path $app 'games\ats\sim-qvfr-ats.ini'))) 'the portable folder''s settings copied'
    Check (-not (Test-Path (Join-Path $app 'mods')) -and -not (Test-Path (Join-Path $app 'logs\old.log')) -and
           ((Get-Content -LiteralPath (Join-Path $app 'sim-qvfr-launcher.exe') -Raw -Encoding Byte).Length -gt 1000)) 'never its mods, logs or program files'
    $after = Files $portable | ForEach-Object { $_ + '=' + (Get-FileHash -LiteralPath (Join-Path $portable $_)).Hash }
    Check (-not (Compare-Object $before $after)) 'the portable folder left as it was'
    $p = Start-Process -FilePath (Join-Path $app 'unins000.exe') -ArgumentList @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/KEEPDATA=0') -PassThru -Wait
    Wait-Gone { Test-Path -LiteralPath $uninstallKey }
    Wait-Gone { Test-Path -LiteralPath $app }
    Check (-not (Test-Path -LiteralPath $app)) 'uninstall with /KEEPDATA=0 removes the whole folder'
    Check ((Test-Path (Join-Path $portable 'mods\scs\mod.json')) -and (Test-Path (Join-Path $portable 'sim-qvfr-launcher.exe'))) 'and never touches the portable folder'
} finally {
    if (Test-Path -LiteralPath $uninstallKey) {  # a failed run: its install removed, nothing of this user's touched
        $u = (Get-ItemProperty -LiteralPath $uninstallKey).UninstallString -replace '"', ''
        if ($u -and (Test-Path -LiteralPath $u)) { Start-Process -FilePath $u -ArgumentList '/VERYSILENT', '/SUPPRESSMSGBOXES', '/KEEPDATA=0' -Wait }
    }
    Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue
}
if ($failures) { Write-Host "installer-check: $failures failure(s)"; exit 1 }
Write-Host 'installer-check: ok'
