# A signed release, made by hand on the maintainer's PC (docs/RELEASING.md). Since 2.0.0 the release is the mod line
# under the stable name:
#
#   powershell -ExecutionPolicy Bypass -File tools\publish-nightly.ps1 -Stable -NgxSdk <DLSS SDK folder> [-FfxSdk <folder>] [-DryRun]
#
# -Stable: version <release> (SIM_QVFR_RELEASE's numbers), tag v<release>, the package sim-qvfr-<release>.zip (what
# every launcher's update check takes, 1.2.x ones too), the installer sim-qvfr-setup-<release>.exe and
# sqvfr-sdk-<release>.zip; a full GitHub release (the mods' own releases and a nightly stay pre-releases). Notes: the commits since the last 2.x tag (a
# nightly's or a release's). Without -Stable it makes a signed nightly as before (v<release>-nightly,
# sqvfr-nightly-<release>.zip, a pre-release), which is no longer kept up beside the release. The rest is the same:
#
# 1. Refuses a dirty working tree; builds the commit of the local feature/mod-manager (which must be on GitHub to be
#    published), from clean checkouts (package.ps1).
# 2. The stable configuration of the same commit is built and its tests run (package.ps1, output thrown away), then the
#    nightly package itself: version <release>-nightly (SIM_QVFR_RELEASE's numbers in CMakeLists.txt, set by hand, no
#    date; refused when its tag v<release>-nightly exists already, here or on GitHub: raise the release first), every
#    test, Windows Defender's scan, the launcher, the layer and every mod DLL signed (package.ps1 -Sign: SimplySign
#    Desktop logged in), the package, the installer (sim-qvfr-setup-<release>.exe, Inno Setup 6), the SDK zip and one
#    zip per mod with their SHA256 lists.
# 3. Each signature checked: valid and Sim-QVFR's own certificate (the pinned thumbprint).
# 4. Release notes from the commit log since the last nightly tag; the mods changed since it (their sources, or the
#    core's mod ABI and engine) get a mod-<id>-v<version> release of their own, <version> the mod's own (its
#    mod.json): one whose version is released already is left out and named (tools\publish-mod.ps1 releases a mod
#    alone, after its version is raised). Each one released becomes its mod's latest in the mods index
#    (tools\mods-index.ps1), uploaded after the releases; a dry run writes the would-be index into the output folder.
# 5. Prints the tags, assets, sizes and SHA-256s it would publish, then waits for "yes" typed in full. Only then: the
#    tags pushed and the GitHub pre-releases made (gh). -DryRun stops before that and never signs (no SimplySign
#    needed; -SignDryRun signs it anyway, to try the signing too).
# Notes: the commits since the last nightly tag; the first nightly's are the nightly line's own (not in development).
# -NotesFile <file.md> publishes a hand-written summary instead.
param([string]$NgxSdk = '',
      [string]$FfxSdk = '',
      [string]$Branch = 'feature/mod-manager',
      [string]$NotesFile = '',  # a hand-written summary, in place of the generated notes (Markdown)
      [string]$OutputDirectory = '',
      [switch]$Stable,  # the release under the stable name (sim-qvfr-<release>.zip, tag v<release>), not a nightly
      [switch]$DryRun,
      [switch]$SignDryRun,
      [switch]$IncludeMods,  # refused: a published nightly is core only (package.ps1 -IncludeMods is for test packages)
      [string]$CertificateThumbprint = '4683DA63C881A76D5A1E803751B481F621ADF9C1')
$ErrorActionPreference = 'Stop'
if ($SignDryRun -and -not $DryRun) { throw '-SignDryRun is for dry runs: a published nightly is always signed' }
if ($IncludeMods) { throw '-IncludeMods is for local test packages only: a published nightly is core only, its mods released on their own' }
# A dry run builds unsigned unless asked: it needs no SimplySign login. A real run always signs.
$NoSign = $DryRun -and -not $SignDryRun
if (-not $NgxSdk) { throw 'Pass -NgxSdk <folder>: a signed nightly ships with DLSS (package.ps1 explains the folder)' }

$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $repo 'dist\nightly-release' }
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)

function Invoke-Native([string]$What, [scriptblock]$Command) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { $output = & $Command 2>&1 } finally { $ErrorActionPreference = $previous }
    if ($LASTEXITCODE -ne 0) {
        $output | ForEach-Object { Write-Host $_ }
        throw "$What failed (exit $LASTEXITCODE)"
    }
    return $output
}
function Invoke-Git {  # not "Git": PowerShell names are case-insensitive, git would call itself
    $gitArgs = @($args | ForEach-Object { $_ })  # nested arrays flattened
    Invoke-Native "git $($gitArgs -join ' ')" { git.exe -C $repo @gitArgs }
}

# 1. A clean tree, the branch's commit, on GitHub.
$dirty = Invoke-Git status --porcelain --untracked-files=no
if ($dirty) { throw "The working tree has uncommitted changes; commit or set them aside first:`n$($dirty -join "`n")" }
$commit = (Invoke-Git rev-parse --verify "$Branch^{commit}" | Select-Object -Last 1).ToString().Trim()
$short = $commit.Substring(0, 7)
Invoke-Git fetch --quiet --tags origin | Out-Null
$onGitHub = $true
$previousEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
git.exe -C $repo merge-base --is-ancestor $commit "origin/$Branch" 2>$null
$onGitHub = $LASTEXITCODE -eq 0
$ErrorActionPreference = $previousEap
if (-not $onGitHub) {
    if (-not $DryRun) { throw "$short ($Branch) isn't on GitHub's $Branch yet: push it first, then publish" }
    Write-Warning "$short isn't on GitHub's $Branch yet: a real run would refuse until it is pushed"
}

# This nightly's version, set by hand: SIM_QVFR_RELEASE's numbers + "-nightly" (package.ps1 -Nightly makes the same).
# Each signed nightly has its own: one already tagged here or on GitHub is refused.
$cmake = (Invoke-Git show "${commit}:CMakeLists.txt") -join "`n"
if ($cmake -notmatch 'set\(SIM_QVFR_RELEASE "([0-9]+(\.[0-9]+)*)[^"]*"\)') { throw "No SIM_QVFR_RELEASE numbers in $short's CMakeLists.txt" }
$version = if ($Stable) { $Matches[1] } else { "$($Matches[1])-nightly" }
$kind = if ($Stable) { 'release' } else { 'nightly' }
$stagePattern = if ($Stable) { "sim-qvfr-$version" } else { 'sqvfr-nightly-*' }
$tag = "v$version"
$localTag = @(Invoke-Git tag --list $tag | ForEach-Object { $_.ToString().Trim() } | Where-Object { $_ })
$remoteTag = @(Invoke-Git ls-remote --tags origin "refs/tags/$tag" | ForEach-Object { $_.ToString().Trim() } | Where-Object { $_ })
if ($localTag -or $remoteTag) {
    throw ("$tag is released already$(if ($remoteTag) { ' (on GitHub)' } else { ' (a local tag)' }): raise SIM_QVFR_RELEASE in " +
           "CMakeLists.txt (now $($Matches[1])), commit and push, then publish again")
}

# The last signed nightly (tags v<release>-nightly, and the older dated v<release>-nightly.<date>[.<n>]). For a stable
# release: the last tag of the mod line, a 2.x release's or a nightly's (never 1.2.x's: that line's history isn't this one's).
$tags = @(Invoke-Git tag --list $(if ($Stable) { 'v[2-9]*' } else { 'v*-nightly*' }) --sort=-version:refname |
          ForEach-Object { $_.ToString().Trim() } | Where-Object { $_ })
if ($Stable) {
    # Only the mod line's own version tags (v2.0.0, v2.0.1-nightly): the repository's oldest tags are dates
    # (v2026.11.4.1-alpha), which a 'v[2-9]*' pattern takes too.
    $tags = @($tags | Where-Object { $_ -match '^v([2-9]|[1-9][0-9])\.[0-9]+\.[0-9]+(-nightly.*)?$' })
    $tags = @(@($tags | Where-Object { $_ -notmatch '-nightly' }) + @($tags | Where-Object { $_ -match '-nightly' }) | Select-Object -First 1)
}
$lastTag = if ($tags.Count) { $tags[0] } else { '' }

# The mods to release, decided before anything is built, so only what is published gets signed: a mod whose sources
# (or the core's mod ABI and engine) changed since the last tag, at a version (its mod.json) not released yet.
$range = if ($lastTag) { "$lastTag..$commit" } else { $commit }
$modSources = @{
    scs    = @('src/games/scssoftware/')
    xplane = @('src/games/xplane/')
    ace    = @('src/games/ace/', 'src/probe/focus_ngx.cpp', 'src/probe/d3d11_capture.cpp', 'src/probe/d3d11_capture.h')
    lmu    = @('src/games/lmu/')
    rf2    = @('src/games/rf2/')
    acc    = @('src/games/acc/', 'src/quad/d3d11_view_resample.cpp', 'src/quad/d3d11_view_resample.h',
               'src/probe/d3d11_capture.cpp', 'src/probe/d3d11_capture.h', 'src/games/multi_view.cpp', 'src/games/multi_view.h')
}
$shared = @('src/mod_api/', 'src/engine/')  # what every mod links or is built against
$changed = @(Invoke-Git diff --name-only $(if ($lastTag) { $range } else { "$commit~1..$commit" }) |
             ForEach-Object { $_.ToString().Trim() })
$modsChanged = foreach ($id in $modSources.Keys | Sort-Object) {
    if (-not $lastTag) { $id; continue }
    $paths = $modSources[$id] + $shared
    if ($changed | Where-Object { $p = $_; $paths | Where-Object { $p.StartsWith($_) } }) { $id }
}
$modDirs = @{ scs = 'scssoftware'; xplane = 'xplane'; ace = 'ace'; lmu = 'lmu'; rf2 = 'rf2'; acc = 'acc' }
$modReleased = @(Invoke-Git tag --list 'mod-*-v*' | ForEach-Object { $_.ToString().Trim() })
$modUnchanged = @()
$modVersions = @{}
$modsToRelease = @(foreach ($id in $modsChanged) {
    $modVersion = ((Invoke-Git show "${commit}:src/games/$($modDirs[$id])/mod.json") -join "`n" | ConvertFrom-Json).version
    if ($modReleased -contains "mod-$id-v$modVersion") { $modUnchanged += "$id $modVersion"; continue }
    $modVersions[$id] = $modVersion
    $id
})
Write-Host "== To release: the core$(if ($modsToRelease) { ' and the mods ' + (($modsToRelease | ForEach-Object { "$_ $($modVersions[$_])" }) -join ', ') } else { ', no mod' })$(if ($modUnchanged) { "; changed but released already: $($modUnchanged -join ', ')" })"

# 2. The stable configuration, then the nightly package (signed).
$package = Join-Path $repo 'package.ps1'
$common = @('-Commit', $commit, '-NgxSdk', $NgxSdk)
if ($FfxSdk) { $common += @('-FfxSdk', $FfxSdk) }
# The two channels build the same code since 2.0.0 (the channel only names the package), so a nightly still builds the
# stable configuration once as a check, and a stable release builds only itself.
if (-not $Stable) {
    Write-Host "== Stable configuration of ${short}: build and tests"
    $stableOut = Join-Path ([IO.Path]::GetTempPath()) "sqvfr-publish-stable-check-$short"
    & powershell -ExecutionPolicy Bypass -File $package @common -OutputDirectory $stableOut
    if ($LASTEXITCODE -ne 0) { throw 'The stable configuration failed to build or test: nothing is published' }
    Remove-Item -LiteralPath $stableOut -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "== The $kind package of $short ($version)"
if (Test-Path -LiteralPath $OutputDirectory) { Remove-Item -LiteralPath $OutputDirectory -Recurse -Force }
$nightlyArgs = $common + @('-Installer', '-OutputDirectory', $OutputDirectory)  # the setup too (Inno Setup 6)
if (-not $Stable) { $nightlyArgs += '-Nightly' }
if (-not $NoSign) { $nightlyArgs += @('-Sign', '-SignOnly', ((@('core') + $modsToRelease) -join ',')) }  # only what is published
& powershell -ExecutionPolicy Bypass -File $package @nightlyArgs
if ($LASTEXITCODE -ne 0) { throw "The $kind package failed (build, tests, scan or signing): nothing is published" }

$stage = Get-ChildItem -LiteralPath $OutputDirectory -Directory -Filter $stagePattern | Select-Object -First 1
if (-not $stage) { throw "No $stagePattern folder in $OutputDirectory" }
$packaged = ((Get-Content -LiteralPath (Join-Path $stage.FullName 'VERSION.txt') -TotalCount 1) -replace '^Sim-QVFR\s+', '' -replace '\s*\(.*$', '').Trim()
if ($packaged -ne $version) { throw "The package says $packaged, not $version" }

if (Test-Path -LiteralPath (Join-Path $stage.FullName 'mods')) { throw "The $kind package has mods\ in it: it must be core only" }
# The released mods from their own zips (sqvfr-mod-<id>-<version>.zip), unpacked to be checked: <modsRoot>\mods\<id>.
# The other mods' zips (built for the tests, unsigned, not published) are deleted, so no local zip stands beside a
# published one of the same version with other contents.
$modsRoot = Join-Path $OutputDirectory 'mods-unpacked'
foreach ($modZip in Get-ChildItem -LiteralPath $OutputDirectory -Filter 'sqvfr-mod-*.zip') {
    if ($modZip.Name -notmatch '^sqvfr-mod-([a-z0-9]+)-(.+)\.zip$') { continue }
    if ($modsToRelease -notcontains $Matches[1]) { Remove-Item -LiteralPath $modZip.FullName; continue }
    Expand-Archive -LiteralPath $modZip.FullName -DestinationPath (Join-Path $modsRoot "mods\$($Matches[1])")
}

# 3. Every binary of ours signed with Sim-QVFR's own certificate.
$ours = @('sim-qvfr-launcher.exe', 'layer\sim-qvfr.dll') +
        @(Get-ChildItem -LiteralPath (Join-Path $modsRoot 'mods') -Recurse -Filter '*.dll' -ErrorAction SilentlyContinue |
          ForEach-Object { $_.FullName.Substring($modsRoot.Length + 1) })
$signatures = foreach ($rel in $ours) {
    $s = Get-AuthenticodeSignature -LiteralPath (Join-Path $(if ($rel -like 'mods\*') { $modsRoot } else { $stage.FullName }) $rel)
    $ok = $s.Status -eq 'Valid' -and $s.SignerCertificate -and $s.SignerCertificate.Thumbprint -eq $CertificateThumbprint
    if (-not $ok -and -not $NoSign) { throw "$rel isn't signed with Sim-QVFR's certificate ($($s.Status)): nothing is published" }
    [pscustomobject]@{ File = $rel; Signature = if ($ok) { 'signed' } else { "UNSIGNED ($($s.Status))" } }
}

# 4. Release notes.
# The first nightly (no tag yet): the nightly line's own commits, those development doesn't have (the mod manager
# work), not development's history merged in.
$base = ''
if (-not $lastTag) {
    foreach ($candidate in 'development', 'origin/development') {  # the local one first: it is what the nightly merged
        $previousEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
        git.exe -C $repo rev-parse --verify --quiet "$candidate^{commit}" *> $null
        $found = $LASTEXITCODE -eq 0
        $ErrorActionPreference = $previousEap
        if ($found) { $base = $candidate; break }
    }
}
$logRange = if ($lastTag) { $range } elseif ($base) { "$base..$commit" } else { @('-n', '40', $commit) }
$log = @(Invoke-Git log --no-merges --format='- %s (%h)' $logRange)
$intro = if ($Stable) {
    "Sim-QVFR $version (commit $short), signed. Every game is a mod now: pick yours at the first start, or later in " +
    'Settings > Mods. Launchers offer it in Check for Updates; Settings > Mods goes back to the previous release.'
} else {
    "Signed nightly $version (commit $short) of the nightly line: mods, the SDK and the newest work, tested less " +
    'than a stable release. Nightly launchers offer it in Check for Updates; Settings > Mods goes back to the previous release.'
}
$heading = if ($lastTag) { "Changes since $($lastTag):" } elseif ($base) { $(if ($Stable) { 'Changes since the 1.2.x line (the mod line''s own commits):' } else { 'Changes on the nightly line (not in development):' }) } else { 'Changes (the last 40 commits):' }
$notes = @($intro, '', $heading) + $log
if ($NotesFile) {  # the maintainer's own summary instead
    if (-not (Test-Path -LiteralPath $NotesFile)) { throw "No notes file $NotesFile" }
    $notes = @(Get-Content -LiteralPath $NotesFile -Encoding UTF8)
}
$notesFile = Join-Path $OutputDirectory 'release-notes.md'
Set-Content -LiteralPath $notesFile -Value ($notes -join "`r`n") -Encoding UTF8

# 5. What would be published.
function Asset([string]$file) {
    $item = Get-Item -LiteralPath $file
    [pscustomobject]@{ Asset = $item.Name; MB = [math]::Round($item.Length / 1MB, 1)
                       SHA256 = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant(); Path = $file }
}
$mainAssets = @(Asset (Join-Path $OutputDirectory "$($stage.Name).zip")) +
              @(Get-ChildItem -LiteralPath $OutputDirectory -Filter "sqvfr-sdk-$version.zip" | ForEach-Object { Asset $_.FullName }) +
              @(Get-ChildItem -LiteralPath $OutputDirectory -Filter "sim-qvfr-setup-$($version -replace '-nightly$', '').exe" | ForEach-Object { Asset $_.FullName })
$modReleases = foreach ($id in $modsToRelease) {
    $modVersion = (Get-Content -LiteralPath (Join-Path $modsRoot "mods\$id\mod.json") -Raw | ConvertFrom-Json).version
    if ($modVersion -ne $modVersions[$id]) { throw "The packaged $id mod says $modVersion, its source $($modVersions[$id])" }
    $zip = Join-Path $OutputDirectory "sqvfr-mod-$id-$modVersion.zip"
    if (-not (Test-Path -LiteralPath $zip)) { throw "No $zip for the changed mod $id" }
    [pscustomobject]@{ Tag = "mod-$id-v$modVersion"; Asset = Asset $zip }
}
# The mods index (tools\mods-index.ps1): each mod released here becomes its mod's latest. A dry run only writes it into
# the output folder (an index it can't read from GitHub: it starts from an empty one).
. (Join-Path $PSScriptRoot 'mods-index.ps1')
$indexPath = Join-Path $OutputDirectory 'sqvfr-mods-index.json'
$indexChanges = @()
if ($modReleases) {
    $index = Get-ModsIndex -Folder (Join-Path $OutputDirectory 'mods-index-github') -AllowMissing:$DryRun
    foreach ($m in $modReleases) {
        $id = $m.Tag -replace '^mod-([^-]+)-v.*$', '$1'
        $modJson = Get-Content -LiteralPath (Join-Path $modsRoot "mods\$id\mod.json") -Raw | ConvertFrom-Json
        $indexChanges += Update-ModsIndex -Index $index -ModJson $modJson -Zip $m.Asset.Path -Version ([string]$modJson.version)
    }
    Save-ModsIndex -Index $index -Path $indexPath
}

Write-Host ''
Write-Host "==== Would publish (commit $short, $Branch) ===="
Write-Host "$(if ($Stable) { 'Release' } else { 'Pre-release' }) $tag$(if ($Stable) { ' (a full release under the stable name: every launcher offers it)' })"
$mainAssets | Format-Table Asset, MB, SHA256 -AutoSize | Out-String -Width 200 | Write-Host
foreach ($m in $modReleases) { Write-Host "Pre-release $($m.Tag): $($m.Asset.Asset)  $($m.Asset.MB) MB  $($m.Asset.SHA256)" }
if (-not $modReleases) { Write-Host 'No mod changed since the last nightly: no mod releases' }
foreach ($u in $modUnchanged) { Write-Host "Changed, but its version ($u) is released already: raise it in its mod.json to release it" }
if ($indexChanges) {
    Write-Host "Mods index ($indexPath):"
    $indexChanges | ForEach-Object { Write-Host "  $_" }
}
Write-Host ''
$signatures | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
Write-Host "Release notes ($notesFile):"
$notes | Select-Object -First 25 | ForEach-Object { Write-Host "  $_" }
if ($notes.Count -gt 25) { Write-Host "  ... ($($notes.Count - 25) more lines)" }

if ($DryRun) {
    Write-Host ''
    Write-Host "Dry run: nothing tagged, pushed or published.$(if ($NoSign) { ' Signing skipped (a dry run doesn''t sign; -SignDryRun does): the files are UNSIGNED.' })"
    return
}

# 6. Published only on an explicit yes.
# gh is told the repository by name: without it gh asks git in the current folder, and from any folder but the
# checkout every "gh release create" failed after the tags were pushed (the 2.0.0 publish, 2026-12-03).
$gitHubRepo = 'Williem3/Sim-QVFR'
Invoke-Native 'gh auth status' { gh auth status } | Out-Null
Invoke-Native "gh repo view $gitHubRepo" { gh repo view $gitHubRepo --json nameWithOwner } | Out-Null  # before any tag is pushed
$answer = Read-Host "Publish $tag and $(@($modReleases).Count) mod release(s) to GitHub? Type yes to publish"
if ($answer -cne 'yes') { Write-Host 'Not published.'; return }
$allTags = @($tag) + @($modReleases | ForEach-Object { $_.Tag })
foreach ($t in $allTags) { Invoke-Git tag -a $t $commit -m "Sim-QVFR $t" | Out-Null }
Invoke-Git push origin @allTags | Out-Null
# The mods first, the release itself last: GitHub lists releases newest first, and launchers before 2.0.0 read only the
# first ten (1.2.x's update check), so the release they should offer must not sit under its own mods' releases.
foreach ($m in $modReleases) {
    Invoke-Native "gh release create $($m.Tag)" {
        gh release create $m.Tag $m.Asset.Path -R $gitHubRepo --prerelease --verify-tag --title "Sim-QVFR mod $($m.Tag)" `
            --notes "The $($m.Tag.Split('-')[1]) mod $($m.Tag -replace '^mod-[^-]+-v', '') of Sim-QVFR $version, signed. The launcher installs and updates it from Settings > Mods."
    } | Out-Null
}
Invoke-Native "gh release create $tag" {
    if ($Stable) {
        gh release create $tag @($mainAssets | ForEach-Object { $_.Path }) -R $gitHubRepo --verify-tag --title "Sim-QVFR $version" `
            --notes-file $notesFile
    } else {
        gh release create $tag @($mainAssets | ForEach-Object { $_.Path }) -R $gitHubRepo --prerelease --verify-tag `
            --title "Sim-QVFR $version (nightly)" --notes-file $notesFile
    }
} | Out-Null
if ($modReleases) { Publish-ModsIndex -Path $indexPath }
Write-Host "Published $tag$(if ($modReleases) { ' and ' + (($modReleases | ForEach-Object { $_.Tag }) -join ', ') })."
