# One of Sim-QVFR's own game mods released on its own (docs/architecture/mod-manager-plan.md "Releasing one mod"): a
# new sim-qvfr-<id>.dll for players to install from Settings > Mods > Update, without a whole Sim-QVFR release. Made by
# hand on the maintainer's PC, like a signed nightly (tools\publish-nightly.ps1).
#
#   powershell -ExecutionPolicy Bypass -File tools\publish-mod.ps1 -Mod lmu -NgxSdk <DLSS SDK folder> [-FfxSdk <folder>] [-DryRun]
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
if (-not $NgxSdk) { throw 'Pass -NgxSdk <folder>: Sim-QVFR''s mods are built with DLSS (package.ps1 explains the folder)' }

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

# 2. The nightly package of that commit, signed.
$package = Join-Path $repo 'package.ps1'
$packageArgs = @('-Commit', $commit, '-NgxSdk', $NgxSdk, '-Nightly', '-OutputDirectory', $OutputDirectory)
if ($FfxSdk) { $packageArgs += @('-FfxSdk', $FfxSdk) }
if (-not $NoSign) { $packageArgs += '-Sign' }
if (Test-Path -LiteralPath $OutputDirectory) { Remove-Item -LiteralPath $OutputDirectory -Recurse -Force }
Write-Host "== The nightly package of $short (for the $Mod mod $version)"
& powershell -ExecutionPolicy Bypass -File $package @packageArgs
if ($LASTEXITCODE -ne 0) { throw 'The package failed (build, tests, scan or signing): nothing is published' }
$stage = Get-ChildItem -LiteralPath $OutputDirectory -Directory -Filter 'sqvfr-nightly-*' | Select-Object -First 1
if (-not $stage) { throw "No sqvfr-nightly-* folder in $OutputDirectory" }
$coreVersion = ((Get-Content -LiteralPath (Join-Path $stage.FullName 'VERSION.txt') -TotalCount 1) -replace '^Sim-QVFR\s+', '').Trim()
if ((Compare-Version $floor $coreVersion) -gt 0) {
    throw "$manifestPath's minSimQvfr $floor is newer than the Sim-QVFR it was built with ($coreVersion)"
}
$zip = Join-Path $OutputDirectory "sqvfr-mod-$Mod-$version.zip"
if (-not (Test-Path -LiteralPath $zip)) { throw "No ${zip}: the package didn't make this mod's zip" }
$staged = Get-Content -LiteralPath (Join-Path $stage.FullName "mods\$Mod\mod.json") -Raw | ConvertFrom-Json
if ($staged.version -ne $version -or $staged.minSimQvfr -ne $floor) { throw "The packaged mod.json says $($staged.version) / $($staged.minSimQvfr), not $version / $floor" }

# 3. The mod's DLLs signed with Sim-QVFR's own certificate.
$signatures = foreach ($dll in Get-ChildItem -LiteralPath (Join-Path $stage.FullName "mods\$Mod") -Filter '*.dll') {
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
    gh release create $tag $zip --prerelease --verify-tag --title "Sim-QVFR mod: $($manifest.name) $version" --notes-file $notesPath
} | Out-Null
Publish-ModsIndex -Path $indexPath
Write-Host "Published $tag and the mods index."
