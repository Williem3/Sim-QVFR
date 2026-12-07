# One of Sim-QVFR's own game mods released on its own (docs/architecture/mod-manager-plan.md "Releasing one mod"): a
# new sim-qvfr-<id>.dll for players to install from Settings > Mods > Update, without a whole Sim-QVFR release. Made by
# hand on the maintainer's PC, like a signed nightly (tools\publish-nightly.ps1).
#
#   powershell -ExecutionPolicy Bypass -File tools\publish-mod.ps1 -Mod lmu -NgxSdk <DLSS SDK folder> [-FfxSdk <folder>] [-DryRun]
#   powershell -ExecutionPolicy Bypass -File tools\publish-mod.ps1 -Mod lmu -FromCI [-RunId <n>] [-DryRun]
#
# Two ways to build it: -Local (the default) packages it on this PC (step 2 below); -FromCI has GitHub build it
# (.github/workflows/mod-build.yml, started by pushing the tag ci-mod-<id>-v<version> on the commit, deleted again once
# its artifact is here; or the run -RunId names) and only signs here:
#   - the run must have succeeded, be mod-build.yml of this repository, started by Williem3's push of that tag (or by
#     hand), on this very commit;
#   - its artifact (sqvfr-unsigned-mod-<id>-<version>.zip + build.json) is checked: build.json names this commit, mod,
#     version and floor, the zip is as build.json says, and every file in it as its SHA256.txt lists, nothing more;
#   - the mod's DLLs signed (the pinned thumbprint checked), Windows Defender's scan, SHA256.txt written again, zipped
#     as sqvfr-mod-<id>-<version>.zip; and a folder to try it in: the newest signed nightly package in dist\ with this
#     mod in it (its launcher's path printed), or none, said so;
#   then steps 4 and 5 as below. -ArtifactFolder <folder> (dry runs only) takes the artifact from a folder instead of a
#   run, to try all of it before the workflow is on GitHub.
#
# Before: raise the mod's "version" in its mod.json (src/games/<game>/mod.json), and its "minSimQvfr" if it now needs a
# newer Sim-QVFR (a host service appended since); commit and push. Then:
# 1. Refuses a dirty working tree, a mod without a version or minSimQvfr (plain release numbers: 2.0.0, never a
#    nightly's -nightly.<date>), and a version already released (its tag
#    mod-<id>-v<version>, here or on GitHub). The commit of the local feature/mod-manager must be on GitHub.
# 2. The nightly package of that commit (package.ps1 -Nightly): every test, Windows Defender's scan, every DLL signed
#    (-Sign: SimplySign Desktop logged in), and one zip per mod with its SHA256.txt. Only this mod's zip is published.
# 3. Its DLLs' signatures checked: valid and Sim-QVFR's own certificate (the pinned thumbprint).
# 4. Notes: the commits since the mod's last release that touched its own sources, then those that touched the code
#    built into every mod (the mod ABI, the engine). -NotesFile <file.md> publishes a hand-written summary instead.
# 5. Prints the tag, asset, size and SHA-256 it would publish, and the mods index with this release as the mod's latest
#    (tools\mods-index.ps1), and waits for "yes" typed in full. Only then: the tag pushed, the GitHub pre-release made
#    (gh) and the index uploaded over the mods-index release's. -DryRun stops before that and never signs (-SignDryRun signs anyway).
param([Parameter(Mandatory = $true)][string]$Mod,
      [switch]$Local,
      [switch]$FromCI,
      [long]$RunId = 0,
      [string]$ArtifactFolder = '',
      [string]$NgxSdk = '',
      [string]$FfxSdk = '',
      [string]$Branch = 'feature/mod-manager',
      [string]$NotesFile = '',
      [string]$OutputDirectory = '',
      [switch]$DryRun,
      [switch]$SignDryRun,
      [string]$CertificateThumbprint = '4683DA63C881A76D5A1E803751B481F621ADF9C1')
$ErrorActionPreference = 'Stop'
if ($SignDryRun -and -not $DryRun) { throw '-SignDryRun is for dry runs: a published mod is always signed' }
$NoSign = $DryRun -and -not $SignDryRun
if ($Local -and $FromCI) { throw 'Pass -Local or -FromCI, not both' }
if ($ArtifactFolder -and -not $DryRun) { throw '-ArtifactFolder is for dry runs: a published mod is built by a checked GitHub run' }
if ($ArtifactFolder -or $RunId) { $FromCI = $true }
if (-not $FromCI -and -not $NgxSdk) { throw 'Pass -NgxSdk <folder>: Sim-QVFR''s mods are built with DLSS (package.ps1 explains the folder)' }
$ciRepo = 'Williem3/Sim-QVFR'
$ciWorkflow = '.github/workflows/mod-build.yml'
$ciActor = 'Williem3'

# Sim-QVFR's own mods: their sources (what makes a change theirs) beside the code built into every mod.
$modSources = @{
    scs    = @{ Folder = 'scssoftware'; Paths = @('src/games/scssoftware/') }
    xplane = @{ Folder = 'xplane'; Paths = @('src/games/xplane/') }
    ace    = @{ Folder = 'ace'; Paths = @('src/games/ace/', 'src/probe/focus_ngx.cpp', 'src/probe/d3d11_capture.cpp',
                                       'src/probe/d3d11_capture.h') }
    lmu    = @{ Folder = 'lmu'; Paths = @('src/games/lmu/') }
    rf2    = @{ Folder = 'rf2'; Paths = @('src/games/rf2/') }
    acc    = @{ Folder = 'acc'; Paths = @('src/games/acc/', 'src/quad/d3d11_view_resample.cpp', 'src/quad/d3d11_view_resample.h',
                                       'src/probe/d3d11_capture.cpp', 'src/probe/d3d11_capture.h', 'src/games/multi_view.cpp',
                                       'src/games/multi_view.h') }
}
$shared = @('src/mod_api/', 'src/engine/')
$Mod = $Mod.ToLowerInvariant()
if (-not $modSources.ContainsKey($Mod)) { throw "No first-party mod '$Mod': one of $(($modSources.Keys | Sort-Object) -join ', ')" }
$source = $modSources[$Mod]

$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $repo "dist\mod-release-$Mod" }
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
    $gitArgs = @($args | ForEach-Object { $_ })
    Invoke-Native "git $($gitArgs -join ' ')" { git.exe -C $repo @gitArgs }
}
# A version's numbers in order ("1.2.4-nightly.20261126" -> 1, 2, 4, 20261126), compared as the launcher does
# (update_check.h compare_versions).
function Compare-Version([string]$a, [string]$b) {
    $x = @([regex]::Matches($a, '\d+') | ForEach-Object { [long]$_.Value })
    $y = @([regex]::Matches($b, '\d+') | ForEach-Object { [long]$_.Value })
    for ($i = 0; $i -lt [math]::Max($x.Count, $y.Count); ++$i) {
        $p = if ($i -lt $x.Count) { $x[$i] } else { 0 }
        $q = if ($i -lt $y.Count) { $y[$i] } else { 0 }
        if ($p -ne $q) { return [math]::Sign($p - $q) }
    }
    return 0
}

# 1. A clean tree, the branch's commit, on GitHub; the mod's version, new.
$dirty = Invoke-Git status --porcelain --untracked-files=no
if ($dirty) { throw "The working tree has uncommitted changes; commit or set them aside first:`n$($dirty -join "`n")" }
$commit = (Invoke-Git rev-parse --verify "$Branch^{commit}" | Select-Object -Last 1).ToString().Trim()
$short = $commit.Substring(0, 7)
Invoke-Git fetch --quiet --tags origin | Out-Null
$previousEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
git.exe -C $repo merge-base --is-ancestor $commit "origin/$Branch" 2>$null
$onGitHub = $LASTEXITCODE -eq 0
$ErrorActionPreference = $previousEap
if (-not $onGitHub) {
    if (-not $DryRun) { throw "$short ($Branch) isn't on GitHub's $Branch yet: push it first, then publish" }
    Write-Warning "$short isn't on GitHub's $Branch yet: a real run would refuse until it is pushed"
}

$manifestPath = "src/games/$($source.Folder)/mod.json"
$manifest = (Invoke-Git show "${commit}:$manifestPath") -join "`n" | ConvertFrom-Json
$version = [string]$manifest.version
$floor = [string]$manifest.minSimQvfr
if ($version -notmatch '^\d+\.\d+\.\d+([.-][0-9A-Za-z.-]+)?$') { throw "$manifestPath has no release version (""version"": ""1.0.1""), it has '$version'" }
if (-not $floor -or $floor -notmatch '^\d') { throw "$manifestPath has no minSimQvfr (the oldest Sim-QVFR this mod needs)" }
# A floor names a release by its plain numbers (2.0.0), never a nightly or a date: versions compare by their numbers
# alone, so a floor of 1.2.5-nightly.20261201 reads as 1.2.5.20261201 and would refuse the 1.2.5 release itself, and a
# nightly's date says nothing to a stable install.
if ($floor -notmatch '^\d+\.\d+\.\d+$') {
    throw ("$manifestPath's minSimQvfr is '$floor': it must be plain release numbers like 2.0.0 (no -nightly, no date). " +
           "Versions compare by their numbers alone, so a nightly's date counts as a fourth number: a floor like " +
           "1.2.5-nightly.20261201 would refuse the 1.2.5 release itself. Name the first release with what the mod needs.")
}
$tag = "mod-$Mod-v$version"
$released = @(Invoke-Git tag --list "mod-$Mod-v*" --sort=-version:refname | ForEach-Object { $_.ToString().Trim() } | Where-Object { $_ })
if ($released -contains $tag) {
    throw "$tag is released already: raise ""version"" in $manifestPath (now $version), commit and push, then run this again"
}
$lastTag = if ($released.Count) { $released[0] } else { '' }
if ($lastTag -and (Compare-Version $version ($lastTag -replace "^mod-$Mod-v", '')) -le 0) {
    throw "$version isn't newer than the last release ($lastTag): the launcher would never offer it"
}

# 4 (before the build: a release with nothing in it isn't worth one). The commits that make this release.
$range = if ($lastTag) { "$lastTag..$commit" } else { $commit }
$ownLog = @(Invoke-Git log --no-merges --format='- %s (%h)' $(if ($lastTag) { $range } else { @('-n', '40', $commit) }) -- @($source.Paths))
$sharedLog = @(Invoke-Git log --no-merges --format='- %s (%h)' $(if ($lastTag) { $range } else { @('-n', '20', $commit) }) -- @($shared))
if (-not $ownLog -and -not $sharedLog) {
    if (-not $DryRun) { throw "Nothing touched the $Mod mod since $($lastTag): no release" }
    Write-Warning "Nothing touched the $Mod mod since $($lastTag): a real run would refuse"
}

if (-not $FromCI) {
    # 2. The nightly package of that commit, signed (-Local, the default).
    $package = Join-Path $repo 'package.ps1'
    $packageArgs = @('-Commit', $commit, '-NgxSdk', $NgxSdk, '-Nightly', '-OutputDirectory', $OutputDirectory)
    if ($FfxSdk) { $packageArgs += @('-FfxSdk', $FfxSdk) }
    if (-not $NoSign) { $packageArgs += @('-Sign', '-SignOnly', $Mod) }  # only this mod: nothing else is published
    if (Test-Path -LiteralPath $OutputDirectory) { Remove-Item -LiteralPath $OutputDirectory -Recurse -Force }
    Write-Host "== The nightly package of $short (for the $Mod mod $version)"
    & powershell -ExecutionPolicy Bypass -File $package @packageArgs
    if ($LASTEXITCODE -ne 0) { throw 'The package failed (build, tests, scan or signing): nothing is published' }
    $stage = Get-ChildItem -LiteralPath $OutputDirectory -Directory -Filter 'sqvfr-nightly-*' | Select-Object -First 1
    if (-not $stage) { throw "No sqvfr-nightly-* folder in $OutputDirectory" }
    $coreVersion = ((Get-Content -LiteralPath (Join-Path $stage.FullName 'VERSION.txt') -TotalCount 1) -replace '^Sim-QVFR\s+', '').Trim()
    $zip = Join-Path $OutputDirectory "sqvfr-mod-$Mod-$version.zip"
    if (-not (Test-Path -LiteralPath $zip)) { throw "No ${zip}: the package didn't make this mod's zip" }
    # The package's other zips (the core's, the other mods'): built for the tests, unsigned, never published. Deleted, so
    # no local zip stands beside a published one of the same version with other contents.
    Get-ChildItem -LiteralPath $OutputDirectory -Filter '*.zip' | Where-Object { $_.FullName -ne $zip } | Remove-Item
    $modDir = Join-Path $OutputDirectory "mod\$Mod"  # the mod's zip unpacked (the package is core only)
    Expand-Archive -LiteralPath $zip -DestinationPath $modDir
    Remove-Item -LiteralPath (Join-Path $modDir 'SHA256.txt') -ErrorAction SilentlyContinue
} else {
    # 2 (-FromCI). GitHub's build of this commit (mod-build.yml), checked, then signed here.
    if (Test-Path -LiteralPath $OutputDirectory) { Remove-Item -LiteralPath $OutputDirectory -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
    $artifact = Join-Path $OutputDirectory 'ci-artifact'
    if ($ArtifactFolder) {
        Write-Warning "The artifact is taken from $ArtifactFolder, not a GitHub run: no run checked (dry runs only)"
        Copy-Item -Recurse -LiteralPath ([IO.Path]::GetFullPath($ArtifactFolder)) -Destination $artifact
    } else {
        Invoke-Native 'gh auth status' { gh auth status } | Out-Null
        # The build starts from a pushed tag ci-mod-<id>-v<version> on the commit (mod-build.yml: GitHub starts a
        # workflow_dispatch only from the default branch, which the nightly line never reaches). The tag is a trigger
        # only, deleted again once the artifact is here; releases stay mod-<id>-v<version>. A ci-mod-* tag matches no
        # launcher pattern (mod-<id>-v, v*-nightly, nightly-unsigned), and nightly-package.yml runs on branches only.
        $ciTag = "ci-mod-$Mod-v$version"
        $pushedTag = $false
        if (-not $onGitHub) { throw "$short isn't on GitHub's $Branch yet: push it first (a ci-mod tag would upload it otherwise)" }
        try {
            if (-not $RunId) {
                $remote = @(Invoke-Git ls-remote --tags origin "refs/tags/$ciTag" | ForEach-Object { $_.ToString().Trim() } | Where-Object { $_ })
                if ($remote) {
                    $remoteSha = ($remote[0] -split '\s+')[0]
                    if ($remoteSha -ne $commit) { throw "$ciTag is on GitHub already, on $($remoteSha.Substring(0, 7)), not $($short): delete it there first (git push origin :refs/tags/$ciTag)" }
                    Write-Host "== $ciTag is on GitHub already, on $($short): looking for its run"
                    $pushedTag = $true  # deleted after, as one this run pushed
                } else {
                    Write-Host "== GitHub's build of $short ($Mod $version): pushing the trigger tag $ciTag"
                    Invoke-Git tag -f $ciTag $commit | Out-Null
                    Invoke-Git push origin "refs/tags/${ciTag}:refs/tags/$ciTag" | Out-Null
                    $pushedTag = $true
                }
                for ($i = 0; $i -lt 45 -and -not $RunId; ++$i) {
                    Start-Sleep -Seconds 4
                    $runs = (Invoke-Native 'gh run list' {
                        gh run list -R $ciRepo --workflow mod-build.yml --event push --commit $commit -L 10 --json databaseId,headSha,headBranch,event
                    }) -join "`n" | ConvertFrom-Json
                    $mine = @($runs | Where-Object { $_.headSha -eq $commit -and $_.headBranch -eq $ciTag -and $_.event -eq 'push' }) | Select-Object -First 1
                    if ($mine) { $RunId = [long]$mine.databaseId }
                }
                if (-not $RunId) { throw "No mod-build.yml run for $ciTag showed up on GitHub: look at its Actions page, then pass -RunId" }
            }
            Write-Host "== Waiting for run $RunId (gh run watch)"
            $resume = "tools\publish-mod.ps1 -Mod $Mod -FromCI -RunId $RunId -Branch $Branch$(if ($DryRun) { ' -DryRun' })"
            & gh run watch $RunId -R $ciRepo --exit-status
            # gh run watch can return before the run has finished (2026-11-30: it came back while the run was
            # in_progress): GitHub's own state decides, polled until completed.
            $deadline = (Get-Date).AddMinutes(90)
            for (;;) {
                try {
                    $run = (Invoke-Native 'gh api run' { gh api "repos/$ciRepo/actions/runs/$RunId" }) -join "`n" | ConvertFrom-Json
                } catch {
                    throw "Run $RunId couldn't be read from GitHub ($_). The run goes on there: once it has finished, carry on with: $resume"
                }
                if ($run.status -eq 'completed') { break }
                if ((Get-Date) -gt $deadline) {
                    throw ("Run $RunId is still $($run.status) after 90 minutes ($($run.html_url)). Once it has finished, " +
                           "carry on with: $resume")
                }
                Write-Host "  run $RunId is $($run.status): checking again in 15 s"
                Start-Sleep -Seconds 15
            }
            $problems = @()
            if ($run.status -ne 'completed' -or $run.conclusion -ne 'success') { $problems += "it ended $($run.status) / $($run.conclusion)" }
            if ($run.path -ne $ciWorkflow) { $problems += "it ran $($run.path), not $ciWorkflow" }
            if ($run.repository.full_name -ne $ciRepo -or $run.head_repository.full_name -ne $ciRepo) { $problems += "it ran in $($run.head_repository.full_name), not $ciRepo" }
            if ($run.triggering_actor.login -ne $ciActor -or $run.actor.login -ne $ciActor) { $problems += "$($run.triggering_actor.login) started it, not $ciActor" }
            if ($run.head_sha -ne $commit) { $problems += "it ran on $($run.head_sha), not $commit" }
            if (-not (($run.event -eq 'push' -and $run.head_branch -eq $ciTag) -or $run.event -eq 'workflow_dispatch')) {
                $problems += "it was started by $($run.event) of $($run.head_branch), not the tag $ciTag"
            }
            if ($problems) { throw "Run $RunId can't be used: $($problems -join '; ')" }
            Invoke-Native 'gh run download' { gh run download $RunId -R $ciRepo -n "sqvfr-unsigned-mod-$Mod-$version" -D $artifact } | Out-Null
        } finally {
            # The trigger goes again, here and on GitHub (one this run pushed, or one found on this commit).
            if ($pushedTag -or (Invoke-Git tag --list $ciTag)) {
                $previousEap = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
                git.exe -C $repo push origin ":refs/tags/$ciTag" 2>&1 | Out-Null
                if ($LASTEXITCODE -ne 0) { Write-Warning "$ciTag couldn't be deleted on GitHub: git push origin :refs/tags/$ciTag" }
                git.exe -C $repo tag -d $ciTag 2>&1 | Out-Null
                $ErrorActionPreference = $previousEap
            }
        }
    }

    # The artifact: build.json names this commit, mod, version and floor; the zip is the one it names; every file in the
    # zip is as its SHA256.txt lists, and nothing else is there.
    $build = Get-Content -LiteralPath (Join-Path $artifact 'build.json') -Raw -Encoding UTF8 | ConvertFrom-Json
    $expected = @{ commit = $commit; mod = $Mod; version = $version; minSimQvfr = $floor }
    foreach ($k in $expected.Keys) {
        if ([string]$build.$k -ne $expected[$k]) { throw "build.json's $k is '$($build.$k)', not '$($expected[$k])'" }
    }
    if (-not $ArtifactFolder -and [string]$build.runId -ne [string]$RunId) { throw "build.json is of run $($build.runId), not $RunId" }
    $unsignedZip = Join-Path $artifact "sqvfr-unsigned-mod-$Mod-$version.zip"
    if ($build.zip -ne (Split-Path -Leaf $unsignedZip) -or -not (Test-Path -LiteralPath $unsignedZip)) { throw "The artifact has no $(Split-Path -Leaf $unsignedZip)" }
    if ((Get-FileHash -LiteralPath $unsignedZip -Algorithm SHA256).Hash -ne $build.zipSha256) { throw 'The zip isn''t the one build.json names (its SHA-256 differs)' }
    $modDir = Join-Path $OutputDirectory "mod\$Mod"
    New-Item -ItemType Directory -Force -Path $modDir | Out-Null
    Expand-Archive -LiteralPath $unsignedZip -DestinationPath $modDir
    $listText = Get-Content -LiteralPath (Join-Path $modDir 'SHA256.txt') -Raw
    if (($listText -replace "`r", '').Trim() -ne ([string]$build.sha256Txt -replace "`r", '').Trim()) { throw 'The zip''s SHA256.txt isn''t the one build.json holds' }
    $listed = @{}
    foreach ($line in ($listText -split "`r?`n" | Where-Object { $_ })) {
        if ($line -notmatch '^([0-9A-Fa-f]{64})  (.+)$') { throw "SHA256.txt has a line that isn't '<sha256>  <file>': $line" }
        $listed[$Matches[2].Replace('/', '\')] = $Matches[1].ToUpperInvariant()
    }
    $present = Get-ChildItem -LiteralPath $modDir -Recurse -File | Where-Object { $_.Name -ne 'SHA256.txt' -or $_.DirectoryName -ne $modDir }
    foreach ($f in $present) {
        $rel = $f.FullName.Substring($modDir.Length + 1)
        if (-not $listed.ContainsKey($rel)) { throw "$rel is in the zip but not in its SHA256.txt" }
        if ((Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash -ne $listed[$rel]) { throw "$rel isn't as its SHA256.txt lists" }
        $listed.Remove($rel)
    }
    if ($listed.Count) { throw "SHA256.txt lists what the zip hasn't: $($listed.Keys -join ', ')" }
    $coreVersion = [string]$build.coreVersion
    Write-Host "== GitHub's build checked: $($build.zip) of $short (core $coreVersion$(if ($build.runId) { ", run $($build.runId)" }))"

    # Signed here: only the mod's own DLLs, with the pinned certificate.
    $dlls = @(Get-ChildItem -LiteralPath $modDir -Recurse -Filter '*.dll' | ForEach-Object { $_.FullName })
    if (-not $dlls) { throw 'The mod has no DLL' }
    if (-not $NoSign) {
        $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
        $signtool = Get-ChildItem -LiteralPath $kits -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.Directory.Name -eq 'x64' } | Sort-Object FullName -Descending | Select-Object -First 1
        if (-not $signtool) { throw "signtool.exe not found under $kits (install the Windows SDK)" }
        if (-not (Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Thumbprint -eq $CertificateThumbprint })) {
            throw "Certificate $CertificateThumbprint is not in CurrentUser\My. Log in to SimplySign Desktop (its tray icon) and try again."
        }
        foreach ($dll in $dlls) {
            Invoke-Native "signing $dll" {
                & $signtool.FullName sign /sha1 $CertificateThumbprint /fd sha256 /tr 'http://time.certum.pl' /td sha256 /d 'Sim-QVFR' $dll
            } | Out-Null
            Invoke-Native "verifying $dll" { & $signtool.FullName verify /pa $dll } | Out-Null
        }
    }
    # Windows Defender's verdict on the files as they ship (runners skip it).
    & (Join-Path $repo 'tools\defender_scan.ps1') -Folder $modDir
    if ($LASTEXITCODE -ne 0) { throw 'Windows Defender flagged a file of the mod (defender_scan above): nothing is published' }
    # SHA256.txt again (the signed DLLs' hashes), as package.ps1 writes it, and the zip players get.
    Get-ChildItem -LiteralPath $modDir -Recurse -File | Where-Object { $_.Name -ne 'SHA256.txt' } | Sort-Object FullName | ForEach-Object {
        $relative = $_.FullName.Substring($modDir.Length).TrimStart('\', '/').Replace('\', '/')
        '{0}  {1}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash, $relative
    } | Set-Content -LiteralPath (Join-Path $modDir 'SHA256.txt') -Encoding ASCII
    $zip = Join-Path $OutputDirectory "sqvfr-mod-$Mod-$version.zip"
    Compress-Archive -Path (Join-Path $modDir '*') -DestinationPath $zip

    # A folder to try it in before publishing: the newest signed nightly package with this mod in its place, from dist\
    # (this checkout's and the main checkout's) or a sqvfr-nightly-* folder beside the main checkout.
    $mainCheckout = Split-Path -Parent ((Invoke-Git rev-parse --path-format=absolute --git-common-dir | Select-Object -Last 1).ToString().Trim())
    $places = @((Join-Path $repo 'dist'), (Join-Path $mainCheckout 'dist')) | Select-Object -Unique
    $candidates = @($places | ForEach-Object { Get-ChildItem -LiteralPath $_ -Recurse -Directory -Filter 'sqvfr-nightly-*' -ErrorAction SilentlyContinue }) +
                  @($places | ForEach-Object { Get-ChildItem -LiteralPath $_ -Recurse -Directory -Filter 'sim-qvfr-*' -ErrorAction SilentlyContinue }) +
                  @(Get-ChildItem -LiteralPath (Split-Path -Parent $mainCheckout) -Directory -Filter 'sqvfr-nightly-*' -ErrorAction SilentlyContinue)
    $cores = @($candidates |
               Where-Object { $_.FullName -notlike "$OutputDirectory*" -and (Test-Path -LiteralPath (Join-Path $_.FullName 'sim-qvfr-launcher.exe')) } |
               Where-Object { $s = Get-AuthenticodeSignature -LiteralPath (Join-Path $_.FullName 'sim-qvfr-launcher.exe')
                              $s.Status -eq 'Valid' -and $s.SignerCertificate.Thumbprint -eq $CertificateThumbprint } |
               # A package of the mod line (VERSION.txt's channel line names its game mods; a 1.2.x package has none
               # and loads no mods) at least as new as the floor.
               Where-Object { $v = Get-Content -LiteralPath (Join-Path $_.FullName 'VERSION.txt') -ErrorAction SilentlyContinue
                              $v -and ($v -match '^channel: (nightly|stable) \(game mods') -and
                              (Compare-Version $floor (($v[0] -replace '^Sim-QVFR\s+', '' -replace '\s*\(.*$', '').Trim())) -le 0 } |
               Sort-Object LastWriteTime -Descending)
    if ($cores) {
        $tryFolder = Join-Path $OutputDirectory "try-$Mod-$version"
        Copy-Item -Recurse -LiteralPath $cores[0].FullName -Destination $tryFolder
        $target = Join-Path $tryFolder "mods\$Mod"
        if (Test-Path -LiteralPath $target) { Remove-Item -LiteralPath $target -Recurse -Force }
        Copy-Item -Recurse -LiteralPath $modDir -Destination $target
        Write-Host "Ready to test (the signed core $($cores[0].Name) with this mod): $(Join-Path $tryFolder 'sim-qvfr-launcher.exe')"
        if ($NoSign) { Write-Host '  (the mod is UNSIGNED in a dry run: that core takes it as a community mod, to approve)' }
    } else {
        Write-Host "No signed nightly package of Sim-QVFR $floor or newer in $($places -join ', ') or $(Split-Path -Parent $mainCheckout)\sqvfr-nightly-*: nothing to try it in here. The mod is in $modDir"
    }
}
if ((Compare-Version $floor $coreVersion) -gt 0) {
    throw "$manifestPath's minSimQvfr $floor is newer than the Sim-QVFR it was built with ($coreVersion)"
}
$staged = Get-Content -LiteralPath (Join-Path $modDir 'mod.json') -Raw | ConvertFrom-Json
if ($staged.version -ne $version -or $staged.minSimQvfr -ne $floor) { throw "The packaged mod.json says $($staged.version) / $($staged.minSimQvfr), not $version / $floor" }

# 3. The mod's DLLs signed with Sim-QVFR's own certificate.
$signatures = foreach ($dll in Get-ChildItem -LiteralPath $modDir -Recurse -Filter '*.dll') {
    $s = Get-AuthenticodeSignature -LiteralPath $dll.FullName
    $ok = $s.Status -eq 'Valid' -and $s.SignerCertificate -and $s.SignerCertificate.Thumbprint -eq $CertificateThumbprint
    if (-not $ok -and -not $NoSign) { throw "$($dll.Name) isn't signed with Sim-QVFR's certificate ($($s.Status)): nothing is published" }
    [pscustomobject]@{ File = "mods\$Mod\$($dll.Name)"; Signature = if ($ok) { 'signed' } else { "UNSIGNED ($($s.Status))" } }
}

$since = if ($lastTag) { "since $lastTag" } else { '(its first release on its own)' }
$notes = @("The $($manifest.name) mod of Sim-QVFR, version $version (commit $short), signed. Nightly launchers install it " +
           "from Settings > Mods > Update; it needs Sim-QVFR $floor or newer.", '',
           "Changes to the mod $($since):") + $(if ($ownLog) { $ownLog } else { @('- none of its own') })
if ($sharedLog) { $notes += @('', 'Changes to the code built into every mod (the mod ABI, the engine):') + $sharedLog }
if ($NotesFile) {
    if (-not (Test-Path -LiteralPath $NotesFile)) { throw "No notes file $NotesFile" }
    $notes = @(Get-Content -LiteralPath $NotesFile -Encoding UTF8)
}
$notesPath = Join-Path $OutputDirectory 'release-notes.md'
Set-Content -LiteralPath $notesPath -Value ($notes -join "`r`n") -Encoding UTF8

# The mods index (tools\mods-index.ps1): GitHub's copy with this release as the mod's latest. A dry run only writes it
# into the output folder (an index it can't read from GitHub: it starts from an empty one).
. (Join-Path $PSScriptRoot 'mods-index.ps1')
$index = Get-ModsIndex -Folder (Join-Path $OutputDirectory 'mods-index-github') -AllowMissing:$DryRun
$indexChange = Update-ModsIndex -Index $index -ModJson $staged -Zip $zip -Version $version
$indexPath = Join-Path $OutputDirectory 'sqvfr-mods-index.json'
Save-ModsIndex -Index $index -Path $indexPath

# 5. What would be published.
$item = Get-Item -LiteralPath $zip
$sha = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
Write-Host ''
Write-Host "==== Would publish (commit $short, $Branch) ===="
Write-Host "Pre-release ${tag}: $($item.Name)  $([math]::Round($item.Length / 1MB, 1)) MB  $sha"
Write-Host "Needs Sim-QVFR $floor or newer (built with $coreVersion)"
Write-Host "Mods index ($indexPath): $indexChange"
Get-Content -LiteralPath $indexPath | ForEach-Object { Write-Host "  $_" }
$signatures | Format-Table -AutoSize | Out-String -Width 200 | Write-Host
Write-Host "Release notes ($notesPath):"
$notes | Select-Object -First 30 | ForEach-Object { Write-Host "  $_" }
if ($notes.Count -gt 30) { Write-Host "  ... ($($notes.Count - 30) more lines)" }
if ($DryRun) {
    Write-Host ''
    Write-Host "Dry run: nothing tagged, pushed or published.$(if ($NoSign) { ' Signing skipped (a dry run doesn''t sign; -SignDryRun does): the files are UNSIGNED.' })"
    return
}

# 6. Published only on an explicit yes.
Invoke-Native 'gh auth status' { gh auth status } | Out-Null
$answer = Read-Host "Publish $tag to GitHub? Type yes to publish"
if ($answer -cne 'yes') { Write-Host 'Not published.'; return }
Invoke-Git tag -a $tag $commit -m "Sim-QVFR mod $tag" | Out-Null
Invoke-Git push origin $tag | Out-Null
Invoke-Native "gh release create $tag" {
    gh release create $tag $zip -R 'Williem3/Sim-QVFR' --prerelease --verify-tag --title "Sim-QVFR mod: $($manifest.name) $version" --notes-file $notesPath
} | Out-Null
Publish-ModsIndex -Path $indexPath
Write-Host "Published $tag and the mods index."
