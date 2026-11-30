# The artifact of .github/workflows/mod-build.yml, made from a nightly package's output folder (package.ps1 -Nightly
# -OutputDirectory <Dist>): only mod <Mod>'s zip, renamed sqvfr-unsigned-mod-<id>-<version>.zip, and build.json
# (the commit, the mod, its version and minSimQvfr, the core's version, the run, the zip's SHA-256 and its SHA256.txt),
# in <Out>. tools\publish-mod.ps1 -FromCI checks it all. Prints the artifact's name. The same script runs on the runner
# and on the maintainer's PC (publish-mod.ps1 -ArtifactFolder, to try the -FromCI path without a run).
#
#   powershell -ExecutionPolicy Bypass -File tools\mod-build-artifact.ps1 -Dist <folder> -Mod lmu -Out <folder> -Commit <sha> [-RunId <n>]
param([Parameter(Mandatory = $true)][string]$Dist,
      [Parameter(Mandatory = $true)][string]$Mod,
      [Parameter(Mandatory = $true)][string]$Out,
      [Parameter(Mandatory = $true)][string]$Commit,
      [string]$RunId = '')
$ErrorActionPreference = 'Stop'
if ($Mod -notmatch '^(scs|xplane|ace|lmu|rf2|acc)$') { throw "Not a first-party mod: $Mod" }
if ($Commit -notmatch '^[0-9a-f]{40}$') { throw "Not a full commit hash: $Commit" }
$stage = Get-ChildItem -LiteralPath $Dist -Directory -Filter 'sqvfr-nightly-*' | Select-Object -First 1
if (-not $stage) { throw "No sqvfr-nightly-* folder in ${Dist}: the package made none" }
$modJson = Get-Content -LiteralPath (Join-Path $stage.FullName "mods\$Mod\mod.json") -Raw | ConvertFrom-Json
$version = [string]$modJson.version
$zip = Join-Path $Dist "sqvfr-mod-$Mod-$version.zip"
if (-not (Test-Path -LiteralPath $zip)) { throw "No $zip" }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$name = "sqvfr-unsigned-mod-$Mod-$version"
$kept = Join-Path $Out "$name.zip"
Copy-Item -LiteralPath $zip -Destination $kept
Add-Type -AssemblyName System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::OpenRead($kept)
try {
    $entry = $archive.Entries | Where-Object { $_.FullName -eq 'SHA256.txt' } | Select-Object -First 1
    if (-not $entry) { throw "$zip has no SHA256.txt" }
    $reader = New-Object IO.StreamReader($entry.Open())
    $hashList = $reader.ReadToEnd()
    $reader.Dispose()
} finally { $archive.Dispose() }
$core = ((Get-Content -LiteralPath (Join-Path $stage.FullName 'VERSION.txt') -TotalCount 1) -replace '^Sim-QVFR\s+', '').Trim()
[pscustomobject][ordered]@{
    schema = 1; commit = $Commit; mod = $Mod; version = $version; minSimQvfr = [string]$modJson.minSimQvfr
    coreVersion = $core; runId = $RunId; zip = "$name.zip"
    zipSha256 = (Get-FileHash -LiteralPath $kept -Algorithm SHA256).Hash.ToLowerInvariant()
    sha256Txt = $hashList
} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $Out 'build.json') -Encoding UTF8
Get-ChildItem -LiteralPath $Out | ForEach-Object { Write-Host "$($_.Name)  $($_.Length) bytes" }
Write-Output $name
