# The mods index: Sim-QVFR's own mods' releases in one small file (docs/architecture/mod-manager-plan.md "Releasing one
# mod on its own"), sqvfr-mods-index.json, the only asset of the rolling pre-release tagged "mods-index" in
# Williem3/Sim-QVFR. Never named sim-qvfr-*: stable launchers take those as Sim-QVFR updates. The launcher reads it
# (src/launcher/mod_update.h parse_mods_index) to offer each mod the newest release that Sim-QVFR can run.
#
#   {"schema":1,"updated":"<ISO UTC>","mods":[{"id","name","game","description",
#     "latest":{"version","tag","asset","url","size","sha256","minSimQvfr"},"history":[up to 5 older, the same shape]}]}
#
# Dot-sourced by tools\publish-mod.ps1 and tools\publish-nightly.ps1:
#   . tools\mods-index.ps1
#   $index = Get-ModsIndex -Folder <work folder>          # GitHub's copy, or an empty one when there is none yet
#   $change = Update-ModsIndex -Index $index -ModJson <mod.json object> -Zip <the mod's zip> -Version <v>
#   Save-ModsIndex -Index $index -Path <file>              # checked first (Test-ModsIndex)
#   Publish-ModsIndex -Path <file>                         # gh release upload --clobber (the release made on first use)

$script:ModsIndexRepo = 'Williem3/Sim-QVFR'
$script:ModsIndexTag = 'mods-index'
$script:ModsIndexAsset = 'sqvfr-mods-index.json'
$script:ModsIndexHistory = 5
$script:ModsIndexMaxBytes = 256KB

function New-ModsIndex { [pscustomobject]@{ schema = 1; updated = ''; mods = @() } }

# GitHub's current index (gh release download), or a new empty one when the mods-index release or its asset isn't
# there yet. A download that fails otherwise (gh not logged in, offline) stops: a publish never overwrites an index it
# couldn't read. -AllowMissing (dry runs): any failure gives an empty index, with a warning.
function Get-ModsIndex([string]$Folder, [switch]$AllowMissing) {
    New-Item -ItemType Directory -Force -Path $Folder | Out-Null
    $file = Join-Path $Folder $script:ModsIndexAsset
    Remove-Item -LiteralPath $file -ErrorAction SilentlyContinue
    $previous = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    $out = & gh release download $script:ModsIndexTag -R $script:ModsIndexRepo -p $script:ModsIndexAsset -D $Folder --clobber 2>&1
    $code = $LASTEXITCODE
    $ErrorActionPreference = $previous
    if ($code -ne 0 -or -not (Test-Path -LiteralPath $file)) {
        $text = ($out | Out-String)
        if ($text -match 'release not found|no assets? (to download|match)|HTTP 404') {
            Write-Host "The mods index isn't on GitHub yet: starting an empty one"
            return New-ModsIndex
        }
        if ($AllowMissing) {
            Write-Warning "The mods index couldn't be read from GitHub ($($text.Trim())): the dry run starts from an empty one"
            return New-ModsIndex
        }
        throw "The mods index couldn't be read from GitHub: $($text.Trim())"
    }
    if ((Get-Item -LiteralPath $file).Length -gt $script:ModsIndexMaxBytes) { throw "GitHub's mods index is larger than 256 KB" }
    $index = Get-Content -LiteralPath $file -Raw -Encoding UTF8 | ConvertFrom-Json
    Test-ModsIndex $index
    return $index
}

function ConvertTo-ModsIndexRelease($r) {
    [pscustomobject][ordered]@{
        version = [string]$r.version; tag = [string]$r.tag; asset = [string]$r.asset; url = [string]$r.url
        size = [long]$r.size; sha256 = ([string]$r.sha256).ToLowerInvariant(); minSimQvfr = [string]$r.minSimQvfr
    }
}

# Mod $ModJson.id's entry made or moved on to $Version (its zip $Zip, published as mod-<id>-v<version> with asset
# sqvfr-mod-<id>-<version>.zip): the old latest goes to the front of its history (at most 5 kept; a release of the same
# version is replaced, not repeated). Returns a line saying what changed.
function Update-ModsIndex($Index, $ModJson, [string]$Zip, [string]$Version) {
    $id = [string]$ModJson.id
    $tag = "mod-$id-v$Version"
    $asset = "sqvfr-mod-$id-$Version.zip"
    if ((Split-Path -Leaf $Zip) -ne $asset) { throw "$Zip isn't $asset" }
    $release = ConvertTo-ModsIndexRelease ([pscustomobject]@{
        version = $Version; tag = $tag; asset = $asset; url = "https://github.com/$($script:ModsIndexRepo)/releases/download/$tag/$asset"
        size = (Get-Item -LiteralPath $Zip).Length; sha256 = (Get-FileHash -LiteralPath $Zip -Algorithm SHA256).Hash
        minSimQvfr = [string]$ModJson.minSimQvfr })
    $game = @($ModJson.games | ForEach-Object { [string]$_.id } | Where-Object { $_ }) | Select-Object -First 1
    # Sim-QVFR's own mods carry it in mod.json; one without falls back to the same wording, by its name.
    $description = if ($ModJson.description) { [string]$ModJson.description } else { "Williem3's (Honest) own mod for $($ModJson.name)" }
    $mods = @($Index.mods | Where-Object { $_ })
    $entry = $mods | Where-Object { $_.id -eq $id } | Select-Object -First 1
    if (-not $entry) {
        $entry = [pscustomobject][ordered]@{ id = $id; name = [string]$ModJson.name; game = [string]$game; description = $description
                                             latest = $release; history = @() }
        $Index.mods = @($mods + $entry)
        $change = "$id`: new in the index, $Version (needs Sim-QVFR $($release.minSimQvfr))"
    } else {
        $old = $entry.latest
        $history = @(@($entry.history | Where-Object { $_ }) | Where-Object { $_.version -ne $Version })
        if ($old -and $old.version -ne $Version) { $history = @((ConvertTo-ModsIndexRelease $old)) + $history }
        $entry.name = [string]$ModJson.name
        $entry.game = [string]$game
        $entry.description = $description
        $entry.latest = $release
        $entry.history = @($history | Select-Object -First $script:ModsIndexHistory)
        $change = if ($old.version -eq $Version) { "$id`: $Version replaced (same version)" }
                  else { "$id`: $($old.version) -> $Version (needs Sim-QVFR $($release.minSimQvfr)); $($old.version) into its history" }
    }
    $Index.updated = [DateTime]::UtcNow.ToString('yyyy-MM-ddTHH:mm:ssZ')
    return $change
}

# The rules the launcher reads it by (mod_update.cpp parse_mods_index), so nothing it would refuse is published.
function Test-ModsIndex($Index) {
    if ($Index.schema -ne 1) { throw "The mods index's schema isn't 1" }
    foreach ($m in @($Index.mods | Where-Object { $_ })) {
        if ($m.id -notmatch '^[a-z0-9_-]{1,40}$') { throw "A mod in the index has no id ('$($m.id)')" }
        $releases = @($m.latest) + @($m.history | Where-Object { $_ })
        if (-not $m.latest) { throw "Mod $($m.id) has no latest release" }
        if (@($m.history | Where-Object { $_ }).Count -gt $script:ModsIndexHistory) { throw "Mod $($m.id) keeps more than $($script:ModsIndexHistory) older releases" }
        foreach ($r in $releases) {
            $v = [string]$r.version
            if ($v -notmatch '^\d+(\.\d+)*') { throw "A release of $($m.id) has no version ('$v')" }
            if ($r.tag -ne "mod-$($m.id)-v$v" -or $r.asset -ne "sqvfr-mod-$($m.id)-$v.zip") { throw "$($m.id) $v isn't tagged and named as Sim-QVFR's own" }
            if ($r.url -ne "https://github.com/$($script:ModsIndexRepo)/releases/download/$($r.tag)/$($r.asset)") { throw "$($m.id) $v isn't downloaded from Sim-QVFR's releases" }
            if ($r.sha256 -notmatch '^[0-9a-f]{64}$') { throw "$($m.id) $v has no SHA-256" }
            if ([long]$r.size -le 0 -or [long]$r.size -gt 64MB) { throw "$($m.id) $v has no size" }
            if ($r.minSimQvfr -and $r.minSimQvfr -notmatch '^\d+\.\d+\.\d+$') { throw "$($m.id) $v's minSimQvfr isn't plain release numbers ('$($r.minSimQvfr)')" }
        }
    }
}

function Save-ModsIndex($Index, [string]$Path) {
    Test-ModsIndex $Index
    $json = [pscustomobject][ordered]@{ schema = 1; updated = $Index.updated; mods = @($Index.mods | Where-Object { $_ } | Sort-Object id) } |
            ConvertTo-Json -Depth 8
    if ($json.Length -gt $script:ModsIndexMaxBytes) { throw 'The mods index would be larger than 256 KB' }
    [IO.File]::WriteAllText($Path, $json, (New-Object Text.UTF8Encoding $false))
}

# Uploaded over GitHub's copy (gh release upload --clobber); the first time, the rolling pre-release made with it. Never
# GitHub's "latest" release (that stays Sim-QVFR's own).
function Publish-ModsIndex([string]$Path) {
    if ((Split-Path -Leaf $Path) -ne $script:ModsIndexAsset) { throw "$Path isn't $($script:ModsIndexAsset)" }
    $previous = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
    & gh release view $script:ModsIndexTag -R $script:ModsIndexRepo *> $null
    $exists = $LASTEXITCODE -eq 0
    if ($exists) {
        & gh release upload $script:ModsIndexTag $Path -R $script:ModsIndexRepo --clobber
    } else {
        & gh release create $script:ModsIndexTag $Path -R $script:ModsIndexRepo --prerelease --latest=false `
            --title 'Sim-QVFR mods index' `
            --notes 'The index of Sim-QVFR''s own mods'' releases, read by nightly launchers'' Settings > Mods. Updated with each mod release; not for downloading by hand.'
    }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $previous
    if ($code -ne 0) { throw "The mods index couldn't be published (gh exit $code)" }
    Write-Host "Published the mods index ($($script:ModsIndexTag)/$($script:ModsIndexAsset))"
}
