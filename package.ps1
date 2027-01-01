# Builds a portable Sim-QVFR release from a commit: a clean checkout of it in a scratch
# folder (so nothing uncommitted or outside the repo gets in), a Release build, every offline test,
# then dist\sim-qvfr-<version>.zip and its folder.
#   powershell -ExecutionPolicy Bypass -File package.ps1 [-Version 1.0.0-beta] [-Commit HEAD] [-Sign]
# Without -Version it packages the commit's planned release (SIM_QVFR_RELEASE in CMakeLists.txt).
# -Sign Authenticode-signs the launcher and the layer DLL before they are hashed and zipped. The
# key is Certum's cloud key (SimplySign): log in to SimplySign Desktop first, so the certificate
# shows up in the CurrentUser\My store; signtool then asks the cloud to sign.
# DLSS in LMU: -NgxSdk <folder> builds with NVIDIA's DLSS SDK, from github.com/NVIDIA/DLSS and never
# in this repository: its include\, nvsdk_ngx_s.lib, LICENSE.txt and the release nvngx_dlss.dll
# (lib\Windows_x86_64\rel), side by side in one folder. The DLL ships beside the layer with NVIDIA's own signature (not
# re-signed: NGX checks it), NVIDIA's licence in licenses\. Or -NoDlss for a release without DLSS. One of the two is
# required, so no release leaves DLSS out by accident.
#   powershell -ExecutionPolicy Bypass -File package.ps1 -NgxSdk E:\path\to\dlss-sdk [-Sign]
# AMD FSR in LMU (an experiment, [experiment] lmu_fsr): -FfxSdk <folder> builds with AMD's FSR SDK headers (FidelityFX
# SDK 2.x: Kits\FidelityFX\..., never in this repository) and ships AMD's signed amd_fidelityfx_loader_dx12.dll and
# amd_fidelityfx_upscaler_dx12.dll from its bin\ beside the layer (AMD's signatures kept), AMD's licence
# (Kits\FidelityFX\docs\license.md) in licenses\. Optional: without it the layer has no FSR.
# The shader compiler for ACE's four views (src/engine/dxil_rewrite.h dxc_load: the core's folder, else the Windows SDK,
# which players don't have): -DxcDir <folder> ships Microsoft's signed dxcompiler.dll and dxil.dll (a DirectX Shader
# Compiler release from github.com/microsoft/DirectXShaderCompiler, unzipped: bin\x64\ and its LICENSE files; or a
# folder with the two DLLs and the licence files side by side) beside the layer, Microsoft's signatures kept, its
# licences in licenses\. Or -NoDxc for a package without them. A release (no -Nightly, no -FromBuild) needs one of the
# two, so no release leaves them out by accident again (2.0.5 did: ACE's four views had no compiler on players' PCs).
#   powershell -ExecutionPolicy Bypass -File package.ps1 -NgxSdk E:\path\to\dlss-sdk -DxcDir E:\path\to\dxc [-Sign]
# Since 2.0.0 every package is the mod line's: the SCS games, X-Plane, ACE, LMU, rF2 and ACC are their own mods, and
# the zip dist\sim-qvfr-<version>.zip (the name launchers' update checks take, 1.2.x ones too) is the core only
# (no mods\, none in its SHA256.txt). Players pick their games from the mods index at the first start; each mod is
# built, signed (with -Sign) and zipped on its own, dist\sqvfr-mod-<id>-<version>.zip, for its release.
# The SDK zip (dist\sqvfr-sdk-<version>.zip) is made with it.
# -Nightly names it as a nightly instead (no longer kept up beside the release): the version becomes <release>-nightly
# (the release's numbers from -Version, else SIM_QVFR_RELEASE's), the launcher's update channel nightly (it looks only
# at sqvfr-nightly-*.zip, and stable launchers never at those), the zip dist\sqvfr-nightly-<release>.zip. Nothing else
# differs.
# -IncludeMods (local test packages only; publish-nightly.ps1 refuses it): mods\ in the package too, as before.
# -Installer: also sim-qvfr-setup-<release>.exe, the package's files as a per-user install (Inno Setup 6,
# packaging\installer\sim-qvfr.iss; its ISCC.exe must be installed: https://jrsoftware.org/isdl.php). Signed with -Sign,
# its uninstaller too. Never named sim-qvfr-*.zip: no launcher's update check takes it.
# -FromBuild <build folder> (local test packages only): packages the binaries build.ps1 already built and tested in that
# folder, with the source tree it was configured from, instead of a clean checkout, a second build and a second test run
# (about 5 minutes less). The folder's last ctest run must be newer than every binary and have passed. No SDK zip. Pass
# the same -NgxSdk / -FfxSdk the folder was configured with: the checks below refuse a mismatch. Releases never use it.
# -NoModSign (with -Sign): a core-only release that republishes no mod. The mods' DLLs are built and tested as always but
# not signed, and no sqvfr-mod-*.zip is made, so no unsigned mod zip sits beside the release to be published by mistake.
# Each signature is counted: only what is published gets one (the launcher, the layer, the installer and its uninstaller).
# -TestBuild (local test packages only, never with -Sign): CMake SIM_QVFR_TEST_BUILD, so the launcher may take the
# game picker's mods from a local stand-in (test-releases.txt beside the launcher, src/launcher/mod_update.h) and says TEST BUILD.
param([string]$Version = '',
      [string]$Commit = 'HEAD',
      [string]$OutputDirectory = '',
      [string]$NgxSdk = '',
      [switch]$NoDlss,
      [string]$FfxSdk = '',
      [string]$DxcDir = '',  # Microsoft's DirectX Shader Compiler (dxcompiler.dll, dxil.dll, its licences): see above
      [switch]$NoDxc,
      [string]$NvofSdk = '',  # test builds: NVIDIA's Optical Flow SDK headers (its NvOFInterface folder); the driver's DLL at run time
      [string[]]$SkipTest = @(),  # test builds only: ctest names left out of the run (VERSION.txt says so)
      [switch]$Sign,
      [switch]$Nightly,
      [switch]$IncludeMods,  # local test packages only: mods\ inside the package too
      [switch]$TestBuild,    # local test packages only: SIM_QVFR_TEST_BUILD (the game picker's local stand-in)
      [switch]$Installer,    # also sim-qvfr-setup-<release>.exe (Inno Setup 6)
      [switch]$NoScan,  # local builds only: skips the Windows Defender scan before zipping
      [string]$FromBuild = '',  # local test packages only: a build folder build.ps1 built and tested (see above)
      [switch]$NoModSign,  # with -Sign: a core-only release, its mods not signed and not zipped (see above)
      [string]$CertificateThumbprint = '4683DA63C881A76D5A1E803751B481F621ADF9C1',  # Certum, until 2027-11-04
      [string]$TimestampUrl = 'http://time.certum.pl')
$ErrorActionPreference = 'Stop'
if ($TestBuild -and $Sign) { throw '-TestBuild is never signed: a test package is for trying things on this PC' }
if ($FromBuild -and ($Sign -or $Nightly -or $Installer -or $TestBuild -or $SkipTest)) {
    throw '-FromBuild makes local test packages only: not with -Sign, -Nightly, -Installer, -TestBuild (a CMake option of the build) or -SkipTest'
}
if ($NoModSign -and -not $Sign) { throw '-NoModSign goes with -Sign: it leaves the mods out of the signing' }
if ($NoModSign -and $IncludeMods) { throw '-NoModSign with -IncludeMods would ship unsigned mods: pick one' }
if ($Installer -and $IncludeMods) { throw '-Installer installs the core only: not with -IncludeMods' }
# Inno Setup 6's compiler, checked before anything is built.
$iscc = ''
if ($Installer) {
    $iscc = @("${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe",
              "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe") + @((Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source) |
            Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -First 1
    if (-not $iscc) { throw 'Inno Setup 6 is not installed (no ISCC.exe): get it from https://jrsoftware.org/isdl.php, then run this again' }
}

# DLSS: the SDK checked before anything is built.
if ($NgxSdk -and $NoDlss) { throw 'Pass -NgxSdk or -NoDlss, not both' }
if (-not $NgxSdk -and -not $NoDlss) {
    throw 'Pass -NgxSdk <folder> (NVIDIA''s DLSS SDK: include\nvsdk_ngx.h, nvsdk_ngx_s.lib, LICENSE.txt, nvngx_dlss.dll) for a release with DLSS, or -NoDlss for one without'
}
if ($NgxSdk) {
    $NgxSdk = [IO.Path]::GetFullPath($NgxSdk)
    foreach ($needed in 'include\nvsdk_ngx.h', 'nvsdk_ngx_s.lib', 'LICENSE.txt', 'nvngx_dlss.dll') {
        if (-not (Test-Path -LiteralPath (Join-Path $NgxSdk $needed))) { throw "The DLSS SDK folder $NgxSdk has no $needed" }
    }
    if (-not (Select-String -LiteralPath (Join-Path $NgxSdk 'LICENSE.txt') -Pattern 'NVIDIA RTX SDKs LICENSE' -SimpleMatch -Quiet)) {
        throw "$NgxSdk\LICENSE.txt isn't NVIDIA's RTX SDKs licence"
    }
    # The DLL players get: NVIDIA's, signed by NVIDIA, DLSS 310 or newer (what Sim-QVFR is made for), and one of the
    # SDK's release DLLs (lib\Windows_x86_64\rel). The SDK's development DLL (dev) has the same signature and
    # version, so each release DLL is listed by its git blob hash in github.com/NVIDIA/DLSS (git ls-tree shows it,
    # git hash-object computes it): the list can be checked against NVIDIA's repository. A newer SDK: add its line.
    $dlssReleases = @{
        '875981984f56e71b4fde6605484ef767dadf9910' = '310.9.1'  # commit 3749594, 2026-09-08
    }
    $dlssDll = Join-Path $NgxSdk 'nvngx_dlss.dll'
    $dlssBytes = [IO.File]::ReadAllBytes($dlssDll)
    $blobHeader = [Text.Encoding]::ASCII.GetBytes("blob $($dlssBytes.Length)`0")
    $sha1 = [Security.Cryptography.SHA1]::Create()
    [void]$sha1.TransformBlock($blobHeader, 0, $blobHeader.Length, $null, 0)
    [void]$sha1.TransformFinalBlock($dlssBytes, 0, $dlssBytes.Length)
    $dlssBlob = -join ($sha1.Hash | ForEach-Object { $_.ToString('x2') })
    $sha1.Dispose()
    $dlssBytes = $null
    if (-not $dlssReleases.ContainsKey($dlssBlob)) {
        throw "$dlssDll (git blob $dlssBlob) isn't a release DLL of NVIDIA's DLSS SDK that package.ps1 lists: take lib\Windows_x86_64\rel\nvngx_dlss.dll from an SDK release (not dev) and add its blob hash to `$dlssReleases"
    }
    $dlssSdk = $dlssReleases[$dlssBlob]
    $dlssSignature = Get-AuthenticodeSignature -LiteralPath $dlssDll
    if ($dlssSignature.Status -ne 'Valid' -or $dlssSignature.SignerCertificate.Subject -notmatch 'O=NVIDIA Corporation') {
        throw "$dlssDll isn't signed by NVIDIA ($($dlssSignature.Status))"
    }
    $dlssInfo = (Get-Item -LiteralPath $dlssDll).VersionInfo
    if ($dlssInfo.FileMajorPart -lt 310) { throw "$dlssDll is DLSS $($dlssInfo.FileMajorPart): 310 or newer needed" }
    $dlssVersion = '{0}.{1}.{2}.{3}' -f $dlssInfo.FileMajorPart, $dlssInfo.FileMinorPart, $dlssInfo.FileBuildPart, $dlssInfo.FilePrivatePart
}

# FSR: the headers, AMD's signed DLLs and AMD's licence checked before anything is built.
$fsrDlls = @('amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll')
if ($FfxSdk) {
    $FfxSdk = [IO.Path]::GetFullPath($FfxSdk)
    foreach ($needed in @('Kits\FidelityFX\upscalers\include\ffx_upscale.h', 'Kits\FidelityFX\api\include\dx12\ffx_api_dx12.h',
                          'Kits\FidelityFX\docs\license.md') + ($fsrDlls | ForEach-Object { "bin\$_" })) {
        if (-not (Test-Path -LiteralPath (Join-Path $FfxSdk $needed))) { throw "The FSR SDK folder $FfxSdk has no $needed" }
    }
    $fsrVersions = foreach ($dll in $fsrDlls) {
        $path = Join-Path $FfxSdk "bin\$dll"
        $signature = Get-AuthenticodeSignature -LiteralPath $path
        if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch 'Advanced Micro Devices') {
            throw "$path isn't signed by AMD ($($signature.Status))"
        }
        '{0} {1}' -f $dll, (Get-Item -LiteralPath $path).VersionInfo.ProductVersion
    }
}

# The shader compiler (ACE's four views rewrite the game's shaders at run time): Microsoft's two signed DLLs and the
# release's licence files checked before anything is built.
$dxcDlls = @('dxcompiler.dll', 'dxil.dll')
if ($DxcDir -and $NoDxc) { throw 'Pass -DxcDir or -NoDxc, not both' }
if (-not $DxcDir -and -not $NoDxc -and -not $Nightly -and -not $FromBuild) {
    throw 'Pass -DxcDir <folder> (a DirectX Shader Compiler release unzipped: bin\x64\dxcompiler.dll, bin\x64\dxil.dll and its LICENSE files) for a release whose ACE four views have their shader compiler, or -NoDxc for one without'
}
$dxcFiles = @{}
$dxcLicences = @()
if ($DxcDir) {
    $DxcDir = [IO.Path]::GetFullPath($DxcDir)
    $dxcBin = @((Join-Path $DxcDir 'bin\x64'), $DxcDir) | Where-Object { Test-Path -LiteralPath (Join-Path $_ 'dxcompiler.dll') } |
        Select-Object -First 1
    if (-not $dxcBin) { throw "The shader compiler folder $DxcDir has no dxcompiler.dll (in bin\x64\ or beside the licences)" }
    foreach ($dll in $dxcDlls) {
        $path = Join-Path $dxcBin $dll
        if (-not (Test-Path -LiteralPath $path)) { throw "The shader compiler folder $dxcBin has no $dll (both ship: dxil.dll validates and signs the rewritten shaders)" }
        $signature = Get-AuthenticodeSignature -LiteralPath $path
        if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') {
            throw "$path isn't signed by Microsoft ($($signature.Status))"
        }
        $dxcFiles[$dll] = $path
    }
    $dxcLicences = @(Get-ChildItem -LiteralPath $DxcDir -File | Where-Object { $_.Name -match '^LICENSE.*\.(txt|md)$' })
    if (-not $dxcLicences) { throw "The shader compiler folder $DxcDir has no LICENSE*.txt (the release's licences ship with its DLLs)" }
    $dxcVersions = foreach ($dll in $dxcDlls) { '{0} {1}' -f $dll, (Get-Item -LiteralPath $dxcFiles[$dll]).VersionInfo.FileVersion }
}

if ($Sign) {
    # Checked before the build, so a missing login fails in seconds, not after the tests.
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
    $signtool = Get-ChildItem -LiteralPath $kits -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
        Where-Object { $_.Directory.Name -eq 'x64' } | Sort-Object FullName -Descending | Select-Object -First 1
    if (-not $signtool) { throw "signtool.exe not found under $kits (install the Windows SDK)" }
    $signtool = $signtool.FullName
    $certificate = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Thumbprint -eq $CertificateThumbprint }
    if (-not $certificate) {
        throw "Certificate $CertificateThumbprint is not in CurrentUser\My. Log in to SimplySign Desktop (its tray icon) and try again."
    }
    if ($certificate.NotAfter -lt (Get-Date)) { throw "Certificate $CertificateThumbprint expired on $($certificate.NotAfter)" }
}
$repo = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
# -FromBuild: the build folder's binaries and the source tree CMake configured it from, checked before anything else:
# every binary built before the folder's last test run, and that run passed.
$fromBuildNote = ''
$managed = $false
if ($FromBuild) {
    $FromBuild = [IO.Path]::GetFullPath($FromBuild)
    $cacheFile = Join-Path $FromBuild 'CMakeCache.txt'
    if (-not (Test-Path -LiteralPath $cacheFile)) { throw "-FromBuild: $FromBuild has no CMakeCache.txt (not a build folder)" }
    $cacheText = Get-Content -LiteralPath $cacheFile
    $cacheValue = { param($key) ($cacheText | Where-Object { $_ -like "${key}:*=*" } | Select-Object -First 1) -replace '^[^=]*=', '' }
    $repo = [IO.Path]::GetFullPath((& $cacheValue 'CMAKE_HOME_DIRECTORY'))
    $lastTest = Join-Path $FromBuild 'Testing\Temporary\LastTest.log'
    if (-not (Test-Path -LiteralPath $lastTest)) { throw "-FromBuild: $FromBuild has no test run (build.ps1 -Test, or -Filter <area>, first)" }
    $tested = (Get-Item -LiteralPath $lastTest).LastWriteTime
    $newest = Get-ChildItem -LiteralPath (Join-Path $FromBuild 'Release') -Recurse -File -Include *.exe, *.dll |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $newest) { throw "-FromBuild: $FromBuild\Release holds no binaries" }
    if ($newest.LastWriteTime -gt $tested) {
        throw "-FromBuild: $($newest.FullName) was built after the last test run ($tested): run build.ps1 -Test (or -Filter <area>) first"
    }
    $failedLog = Get-ChildItem -LiteralPath (Split-Path -Parent $lastTest) -Filter 'LastTestsFailed*.log' -File |
        Where-Object { $_.LastWriteTime -ge $tested.AddSeconds(-5) }
    if ($failedLog) { throw "-FromBuild: the last test run in $FromBuild failed ($($failedLog[0].FullName))" }
    $passed = @(Select-String -LiteralPath $lastTest -SimpleMatch 'Test Passed.').Count
    $fromBuildNote = "binaries: build folder $FromBuild (CMake SIM_QVFR_VERSION '$(& $cacheValue 'SIM_QVFR_VERSION')'), " +
                     "its last test run $($tested.ToString('s')): $passed passed"
    # A managed run can contain several CTest invocations. LastTest alone may be a tiny retry.
    if (Test-Path -LiteralPath (Join-Path $FromBuild 'verification')) {
        $managed = $true
        $note = & python -B (Join-Path $PSScriptRoot 'tools\verify.py') --build $FromBuild --note
        if ($LASTEXITCODE -ne 0 -or !$note) { throw 'Run tools\verify.ps1 -Stage integration successfully before packaging this managed build.' }
        $fromBuildNote = "binaries: $note"
    }
}
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $repo 'dist' }
# Visual Studio's build environment for Ninja and the MSVC x64 tools, checked before anything is checked out.
. (Join-Path $repo 'tools\vs_env.ps1')
Import-VsEnvironment

function Invoke-Native([string]$What, [scriptblock]$Command) {
    # Native tools write progress to stderr; only the exit code decides.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { $output = & $Command 2>&1 } finally { $ErrorActionPreference = $previous }
    if ($LASTEXITCODE -ne 0) {
        $output | ForEach-Object { Write-Host $_ }
        throw "$What failed (exit $LASTEXITCODE)"
    }
    return $output
}

$hash = (Invoke-Native 'git rev-parse' { git -C $repo rev-parse --verify "$Commit^{commit}" } | Select-Object -Last 1).ToString().Trim()
$short = $hash.Substring(0, 7)
# NVIDIA's DLSS SDK is never in the repository (.gitignore): a commit with any of its files isn't packaged.
$sdkCommitted = Invoke-Native 'git ls-tree' { git -C $repo ls-tree -r --name-only $hash } | Where-Object {
    $_ -match '(^|/)(nvsdk_ngx[^/]*\.(h|lib)|nvngx_[^/]*\.dll|NVIDIA-RTX-SDKs-LICENSE\.txt)$|^third_party/(nvidia-dlss-sdk|ngx-sdk)/'
}
if ($sdkCommitted) { throw "Commit $short has NVIDIA SDK files in it, which must never be committed: $($sdkCommitted -join ', ')" }
# The local analysis tools (src/probe/local_analysis.h) are the developer's own: never committed, never released.
$localCommitted = Invoke-Native 'git ls-tree' { git -C $repo ls-tree -r --name-only $hash } | Where-Object {
    $_ -match '(^|/)(image_dump[^/]*|local_analysis\.cpp)$|^local/'
}
if ($localCommitted) { throw "Commit $short has local analysis tools in it, which must never be committed: $($localCommitted -join ', ')" }
if (Invoke-Native 'git status' { git -C $repo status --porcelain --untracked-files=no }) {
    if ($FromBuild) { Write-Warning "The working tree has uncommitted changes: what $FromBuild built of them IS in this package." }
    else { Write-Warning "The working tree has uncommitted changes; they are NOT in this package (it is built from $short)." }
    if ($FromBuild) { $fromBuildNote += ", with uncommitted changes" }
}
if (-not $Version) {
    $cmake = (Invoke-Native 'git show' { git -C $repo show "${hash}:CMakeLists.txt" }) -join "`n"
    if ($cmake -notmatch 'set\(SIM_QVFR_RELEASE "([^"]+)"\)') { throw "No SIM_QVFR_RELEASE in $short's CMakeLists.txt; pass -Version" }
    $Version = $Matches[1]
}
if ($Version -notmatch '^[0-9A-Za-z.\-]+$') { throw "Version '$Version' may only hold letters, digits, dots and dashes" }
if ($Nightly) {
    # The release's numbers ("2.0.0-beta" -> "2.0.0"), set by hand: "2.0.0-nightly", no date. The next nightly raises
    # them (2.0.1-nightly), which the launcher's compare_versions orders after this one.
    if ($Version -notmatch '^([0-9]+(\.[0-9]+)*)') { throw "Version '$Version' has no release numbers for a nightly" }
    $release = $Matches[1]
    $Version = "$release-nightly"
    $name = "sqvfr-nightly-$release"  # never sim-qvfr-*: launchers out there take those as stable updates
    $channel = 'nightly'
} else {
    $name = "sim-qvfr-$Version"
    $channel = 'stable'
}
Write-Host "Packaging Sim-QVFR $Version ($channel)"
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
$stage = Join-Path $OutputDirectory $name
$archive = "$stage.zip"
if ((Test-Path -LiteralPath $stage) -or (Test-Path -LiteralPath $archive)) { throw "$stage(.zip) already exists" }

$buildDrive = $null
if ($FromBuild) {
    $work = $repo  # the source tree the build folder was configured from (manifests, assets, licences, lang)
    $releaseFolder = Join-Path $FromBuild 'Release'
} else {
    # Outside the repo's folder tree, so a sibling folder cannot stand in for a missing file. Under %TEMP%, not
    # %LOCALAPPDATA%: Defender's MpCmdRun can't scan folders directly under %LOCALAPPDATA% (fails with 0x80508023).
    $work = Join-Path (Join-Path $env:TEMP 'sim-qvfr-package') ([Guid]::NewGuid().ToString('N').Substring(0, 8))
    Invoke-Native 'git worktree add' { git -C $repo worktree add --detach $work $hash } | Out-Null
    # Built through a drive letter of its own (subst), so what the compiler and linker record of the build folder (the debug
    # symbols' object file names, the SDK's symbols\) is that letter alone, never the user's profile folder in %TEMP%.
    foreach ($letter in [char[]]'QRSTUVWXYP') {
        if (-not (Test-Path -LiteralPath "${letter}:\")) {
            & subst "${letter}:" $work
            if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath "${letter}:\CMakeLists.txt")) { $buildDrive = "${letter}:"; break }
        }
    }
    if (-not $buildDrive) { Invoke-Native 'git worktree remove' { git -C $repo worktree remove --force $work } | Out-Null; throw 'No free drive letter to build on (subst)' }
    $src = "$buildDrive\"
    $releaseFolder = Join-Path $work 'build\Release'
}
try {
    if ($FromBuild) {
        Write-Host "Packaging the build in $FromBuild (built and tested by build.ps1: no second build or test run)"
    } else {
        Write-Host "Building $short in $work (as $buildDrive)"
        # The build and the tests at normal priority (the compilers and tests inherit it): several agents build at once,
        # and a raised or lowered build makes them starve or crash one another (CONTRIBUTING.md, Build).
        $self = [Diagnostics.Process]::GetCurrentProcess()
        $priority = $self.PriorityClass
        $self.PriorityClass = 'Normal'
        try {
            # Never the local analysis tools, whatever the environment says (SIM_QVFR_LOCAL_DIR).
            $env:SIM_QVFR_LOCAL_DIR = $null
            $configure = @('-S', $src, '-B', (Join-Path $src 'build'), '-G', 'Ninja Multi-Config', "-DSIM_QVFR_VERSION=$Version ($short)",
                           '-DSIM_QVFR_LOCAL_DIR=', "-DSIM_QVFR_CHANNEL=$channel")  # the package's name only: every game is its own mod DLL
            if ($NgxSdk) { $configure += "-DNGX_SDK_DIR=$NgxSdk" }
            $configure += "-DSIM_QVFR_TEST_BUILD=$(if ($TestBuild) { 'ON' } else { 'OFF' })"
            $configure += "-DFFX_SDK_DIR=$FfxSdk"  # empty: no FSR (a local FFX_SDK_DIR never leaks in)
            $configure += "-DNVOF_SDK_DIR=$NvofSdk"  # empty: no optical flow
            Invoke-Native 'cmake configure' { cmake @configure } | Out-Null
            $build = Invoke-Native 'cmake build' { cmake --build (Join-Path $src 'build') --config Release }
            $warnings = $build | Where-Object { $_ -match ': warning ' }
            if ($warnings) { $warnings | ForEach-Object { Write-Host $_ }; throw 'The build has warnings' }

            # Every offline test, side by side, each with its own TEMP folder and log (the ctest suite in CMakeLists.txt).
            # -SkipTest: ctest leaves those tests out.
            $ctestSkip = @()
            if ($SkipTest) {
                foreach ($t in $SkipTest) {
                    if ($t -notmatch '^[a-z0-9_]+_test$') { throw "-SkipTest takes test names (name_test), not '$t'" }
                    Write-Warning "Test $t is SKIPPED in this package"
                }
                $ctestSkip = @('-E', ('^(' + ($SkipTest -join '|') + ')$'))
            }
            # The tests that use the GPU (label gpu) under a PC-wide lock (tools\gpu_test_lock.ps1): one package at a time
            # runs them, so two packages side by side don't each run them at a quarter speed into their timeouts. The rest
            # first, without it.
            $tests = Invoke-Native 'ctest (not the GPU tests)' {
                ctest --test-dir (Join-Path $src 'build') -C Release -j $env:NUMBER_OF_PROCESSORS --output-on-failure --no-tests=error -LE gpu @ctestSkip
            }
            . (Join-Path $src 'tools\gpu_test_lock.ps1')  # (the packaged commit's own)
            Invoke-WithGpuTestLock {
                $script:gpuTests = Invoke-Native 'ctest (the GPU tests)' {
                    ctest --test-dir (Join-Path $src 'build') -C Release -j $env:NUMBER_OF_PROCESSORS --output-on-failure --no-tests=error -L gpu @ctestSkip
                }
            } "the GPU tests of a package of $short"
            $tests = @($tests) + @($script:gpuTests)
            $tests | Where-Object { $_ -match 'Test +#|tests passed' } | ForEach-Object { Write-Host "  $($_.ToString().Trim())" }
        } finally {
            $self.PriorityClass = $priority
        }
    }

    New-Item -ItemType Directory -Path $stage, (Join-Path $stage 'layer'), (Join-Path $stage 'layer\helmet'), (Join-Path $stage 'layer\vulkan'), (Join-Path $stage 'licenses') | Out-Null
    $files = [ordered]@{
        'build\Release\sim-qvfr-launcher.exe'              = 'sim-qvfr-launcher.exe'
        'build\Release\sim-qvfr.dll'                       = 'layer\sim-qvfr.dll'
        'manifest\XR_APILAYER_SIM_qvfr.json'               = 'layer\XR_APILAYER_SIM_qvfr.json'
        'manifest\VkLayer_SIM_qvfr_early.json'             = 'layer\vulkan\VkLayer_SIM_qvfr_early.json'
        'assets\helmet\top.png'                            = 'layer\helmet\top.png'
        'assets\helmet\bottom.png'                         = 'layer\helmet\bottom.png'
        'assets\helmet\visor.png'                          = 'layer\helmet\visor.png'
        'manifest\sim-qvfr.ini'                            = 'sim-qvfr.ini'
        'packaging\README.txt'                             = 'README.txt'
        'docs\LMU-OPTIMIZATION-GUIDE.md'                   = 'LMU-OPTIMIZATION-GUIDE.md'
        'LICENSE.md'                                       = 'LICENSE.md'
        'THIRD_PARTY_NOTICES.md'                           = 'THIRD_PARTY_NOTICES.md'
        'third_party\minhook\LICENSE.txt'                  = 'licenses\MinHook-LICENSE.txt'
        'third_party\openxr\LICENSES\Apache-2.0.txt'       = 'licenses\OpenXR-Apache-2.0.txt'
        'third_party\openxr\LICENSES\MIT.txt'              = 'licenses\OpenXR-MIT.txt'
        'third_party\fidelityfx-cas\LICENSE.txt'           = 'licenses\FidelityFX-CAS-LICENSE.txt'
        'third_party\acevoperf\LICENSE.txt'                = 'licenses\ACEvoPerf-LICENSE.txt'
        'third_party\miniz\LICENSE'                        = 'licenses\miniz-LICENSE.txt'
        'third_party\nvidia-optical-flow\NOTICE.txt'       = 'licenses\NVIDIA-Optical-Flow-headers-NOTICE.txt'
        'third_party\fonts\jost\OFL.txt'                   = 'licenses\Jost-OFL.txt'
        'third_party\fonts\inter\LICENSE.txt'              = 'licenses\Inter-OFL.txt'
    }
    foreach ($source in $files.Keys) {
        $from = if ($source -like 'build\Release\*') { Join-Path $releaseFolder $source.Substring(14) } else { Join-Path $work $source }
        Copy-Item -LiteralPath $from -Destination (Join-Path $stage $files[$source])
    }
    # The players' guides (docs\guides\*.md), beside the launcher in docs\guides\: the launcher's cards open the
    # package's own copy before GitHub's (src/launcher/preflight.h local_guide; a game's guide that isn't on GitHub's
    # main branch yet, Assetto Corsa's, would be a 404 there). The ones the cards open must be there.
    $guidesStaged = Join-Path $stage 'docs\guides'
    New-Item -ItemType Directory -Path $guidesStaged | Out-Null
    $guides = @(Get-ChildItem -LiteralPath (Join-Path $work 'docs\guides') -Filter '*.md' -File)
    foreach ($needed in @('assetto-corsa.md')) {
        if (-not ($guides | Where-Object { $_.Name -eq $needed })) { throw "docs\guides\$needed is missing: the launcher's card opens it" }
    }
    foreach ($guide in $guides) { Copy-Item -LiteralPath $guide.FullName -Destination (Join-Path $guidesStaged $guide.Name) }
    Write-Host "  guides: $($guides.Count) in docs\guides"
    # Sim-QVFR's own game mods, each from this build (mods\<id>\, src/mod_api).
    $firstPartyMods = @('mods\scs\sim-qvfr-scs.dll', 'mods\scs\mod.json', 'mods\scs\layout.json',
                        'mods\xplane\sim-qvfr-xplane.dll', 'mods\xplane\mod.json', 'mods\xplane\layout.json',
                        'mods\ace\sim-qvfr-ace.dll', 'mods\ace\mod.json', 'mods\ace\layout.json',
                        'mods\lmu\sim-qvfr-lmu.dll', 'mods\lmu\mod.json', 'mods\lmu\layout.json',
                        'mods\rf2\sim-qvfr-rf2.dll', 'mods\rf2\mod.json', 'mods\rf2\layout.json',
                        'mods\acc\sim-qvfr-acc.dll', 'mods\acc\mod.json', 'mods\acc\layout.json',
                        'mods\acc\settings.json',
                        'mods\ac\sim-qvfr-ac.dll', 'mods\ac\mod.json', 'mods\ac\settings.json')
    foreach ($file in $firstPartyMods) {
        $target = Join-Path $stage $file
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
        Copy-Item -LiteralPath (Join-Path $releaseFolder $file) -Destination $target
    }
    if ($managed) {
        $copyNote = & python -B (Join-Path $PSScriptRoot 'tools\verify.py') --build $FromBuild --note --staged $stage
        if ($LASTEXITCODE -ne 0 -or $copyNote -ne $note) { throw 'The staged files do not match the verified build.' }
    }
    # Each mod keeps its own version (its mod.json in src/games/<game>/: bumped when that mod is released on its own,
    # tools/publish-mod.ps1); the package stamps the SDK it was built with. A first-party mod.json must have a
    # version and the oldest Sim-QVFR it needs (minSimQvfr), or the package stops.
    foreach ($manifest in ($firstPartyMods | Where-Object { $_ -like '*mod.json' })) {
        $path = Join-Path $stage $manifest
        $text = [IO.File]::ReadAllText($path)
        if ($text -notmatch '"version"\s*:\s*"\d+\.\d+\.\d+[^"]*"') { throw "$manifest has no version of its own (""version"": ""1.0.0"")" }
        if ($text -notmatch '"minSimQvfr"\s*:\s*"\d[^"]*"') { throw "$manifest has no minSimQvfr (the oldest Sim-QVFR it needs)" }
        $text = $text -replace '("version"\s*:\s*"[^"]*")', ('$1, "sdk": "' + $Version + '"')
        [IO.File]::WriteAllText($path, $text)
    }
    # Nothing under mods\ but this build's own mods: a file from anywhere else would be zipped, and its DLL signed, as ours.
    $modsStaged = Join-Path $stage 'mods'
    if (Test-Path -LiteralPath $modsStaged) {
        $foreign = Get-ChildItem -LiteralPath $modsStaged -Recurse -File | Where-Object {
            $_.FullName.Substring($stage.Length).TrimStart('\') -notin $firstPartyMods
        }
        if ($foreign) { throw "mods\ holds files this build didn't make, which must never ship or be signed: $($foreign.FullName -join ', ')" }
    }
    # The launcher's languages (src/lang.h): each lang\<code>.ini and the template translators start from.
    New-Item -ItemType Directory -Path (Join-Path $stage 'lang') | Out-Null
    Get-ChildItem -LiteralPath (Join-Path $work 'lang') -Filter '*.ini' | ForEach-Object {
        Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $stage "lang\$($_.Name)")
    }
    # DLSS: the layer has NGX in it exactly when it was asked for (NGX's library names its entry points in its own
    # strings, which Sim-QVFR's code never spells out), and NVIDIA's licence goes with it (the RTX SDKs licence's
    # distribution terms; THIRD_PARTY_NOTICES.md).
    $layerBytes = [IO.File]::ReadAllBytes((Join-Path $stage 'layer\sim-qvfr.dll'))
    # The code that runs DLSS and FSR: the layer's, and on the nightly LMU's mod too (its DLSS views moved with it; the
    # NVIDIA and AMD DLLs still go in layer\, where the mod looks for them: core_dir).
    $upscalerBytes = $layerBytes
    $lmuMod = Join-Path $stage 'mods\lmu\sim-qvfr-lmu.dll'
    if (Test-Path -LiteralPath $lmuMod) { $upscalerBytes = $layerBytes + [IO.File]::ReadAllBytes($lmuMod) }
    $accMod = Join-Path $stage 'mods\acc\sim-qvfr-acc.dll'  # (ACC's DLSS views moved with it too)
    if (Test-Path -LiteralPath $accMod) { $upscalerBytes = $upscalerBytes + [IO.File]::ReadAllBytes($accMod) }
    $scsMod = Join-Path $stage 'mods\scs\sim-qvfr-scs.dll'  # (the SCS games' DLSS in their own chain, too)
    if (Test-Path -LiteralPath $scsMod) { $upscalerBytes = $upscalerBytes + [IO.File]::ReadAllBytes($scsMod) }
    $hasNgx = [Text.Encoding]::ASCII.GetString($upscalerBytes).Contains('NVSDK_NGX_D3D11_Init')
    # No local analysis tool in a release: the layer has none of their log text, and the launcher removes what older
    # versions left in the logs folder (leftovers.h; compiled out in a build with the tools).
    if ([Text.Encoding]::ASCII.GetString($layerBytes).Contains('image dump')) { throw 'The layer has a local analysis tool in it' }
    $launcherBytes = [IO.File]::ReadAllBytes((Join-Path $stage 'sim-qvfr-launcher.exe'))
    $latin1 = [Text.Encoding]::GetEncoding(28591)  # byte for byte, so a UTF-16 string is found at any offset
    $leftoverText = $latin1.GetString([Text.Encoding]::Unicode.GetBytes("of the game's program left by an older Sim-QVFR"))
    if (-not $latin1.GetString($launcherBytes).Contains($leftoverText)) {
        throw 'The launcher lacks the removal of older versions'' leftovers (built with the local analysis tools?)'
    }
    if ($NgxSdk -and -not $hasNgx) { throw 'Built with -NgxSdk, but the layer has no NGX in it (CMake did not take the SDK)' }
    if ($NoDlss -and $hasNgx) { throw 'Built with -NoDlss, but the layer has NGX in it' }
    if ($NgxSdk) {
        Copy-Item -LiteralPath (Join-Path $NgxSdk 'LICENSE.txt') -Destination (Join-Path $stage 'licenses\NVIDIA-RTX-SDKs-LICENSE.txt')
        Copy-Item -LiteralPath $dlssDll -Destination (Join-Path $stage 'layer\nvngx_dlss.dll')
        Write-Host "  DLSS: built with the NGX SDK; NVIDIA's nvngx_dlss.dll $dlssVersion (DLSS SDK $dlssSdk) in layer\, NVIDIA's licence in licenses\"
    } else {
        Write-Host '  DLSS: not in this release (-NoDlss)'
    }
    $hasFsr = $latin1.GetString($upscalerBytes).Contains($latin1.GetString([Text.Encoding]::Unicode.GetBytes('amd_fidelityfx_upscaler_dx12.dll')))
    if ($FfxSdk -and -not $hasFsr) { throw 'Built with -FfxSdk, but the layer has no FSR in it (CMake did not take the headers)' }
    if (-not $FfxSdk -and $hasFsr) { throw 'Built without -FfxSdk, but the layer has FSR in it' }
    if ($FfxSdk) {
        foreach ($dll in $fsrDlls) { Copy-Item -LiteralPath (Join-Path $FfxSdk "bin\$dll") -Destination (Join-Path $stage "layer\$dll") }
        Copy-Item -LiteralPath (Join-Path $FfxSdk 'Kits\FidelityFX\docs\license.md') -Destination (Join-Path $stage 'licenses\AMD-FidelityFX-SDK-LICENSE.md')
        Write-Host "  FSR: built with AMD's FSR SDK headers; $($fsrVersions -join ', ') in layer\, AMD's licence in licenses\"
    }
    # The shader compiler beside the layer (dxil_rewrite.cpp dxc_load: the core's own folder), Microsoft's signatures
    # kept (not ours to sign), its licences in licenses\.
    if ($DxcDir) {
        foreach ($dll in $dxcDlls) { Copy-Item -LiteralPath $dxcFiles[$dll] -Destination (Join-Path $stage "layer\$dll") }
        foreach ($licence in $dxcLicences) {
            Copy-Item -LiteralPath $licence.FullName -Destination (Join-Path $stage "licenses\DXC-$($licence.Name)")
        }
        Write-Host "  shader compiler: $($dxcVersions -join ', ') in layer\, $($dxcLicences.Count) licence file(s) in licenses\"
    } else {
        Write-Warning 'No shader compiler in this package (-NoDxc, or none given): ACE''s four views rewrite no shader on a PC without the Windows SDK'
    }
    # Of the SDK, only what its licence lets a release carry: its library compiled into sim-qvfr.dll, nvngx_dlss.dll
    # and the licence. No header, no .lib, no other NVIDIA file.
    $dlssShipped = Join-Path $stage 'layer\nvngx_dlss.dll'
    $sdkStaged = Get-ChildItem -LiteralPath $stage -Recurse -File | Where-Object {
        $_.Extension -in '.h', '.hpp', '.lib' -or $_.Name -like 'nvsdk_ngx*' -or
        ($_.Name -like 'nvngx_*' -and $_.FullName -ne $dlssShipped)
    }
    if ($sdkStaged) { throw "The package has SDK files it must never carry: $($sdkStaged.FullName -join ', ')" }
    if ($Sign) {
        # Signed before SHA256.txt is written, so its hashes are of the signed files. Ours only: nvngx_dlss.dll keeps
        # NVIDIA's signature.
        # The first-party mod DLLs too: the guard above made sure mods\ holds nothing else.
        $ours = @('sim-qvfr-launcher.exe', 'layer\sim-qvfr.dll')
        if (-not $NoModSign) { $ours += $firstPartyMods | Where-Object { $_ -like '*.dll' } }
        $binaries = $ours | ForEach-Object { Join-Path $stage $_ }
        foreach ($binary in $binaries) {
            Invoke-Native "signing $binary" {
                & $signtool sign /sha1 $CertificateThumbprint /fd sha256 /tr $TimestampUrl /td sha256 /d 'Sim-QVFR' $binary
            } | Out-Null
            Invoke-Native "verifying $binary" { & $signtool verify /pa $binary } | Out-Null
            Write-Host "  signed $(Split-Path -Leaf $binary)"
        }
    }
    $dlssLine = if ($NgxSdk) { "DLSS: built with NVIDIA's DLSS SDK $dlssSdk, its nvngx_dlss.dll $dlssVersion included" } else { 'DLSS: not built in' }
    $versionText = "Sim-QVFR $Version`r`ncommit $hash`r`n$dlssLine"
    $versionText += "`r`nchannel: $channel (game mods: $(($firstPartyMods | Where-Object { $_ -like '*.dll' }) -join ', '))"
    $versionText += $(if ($IncludeMods) { "`r`nmods: in this package (a test package, -IncludeMods)" } else { "`r`nmods: none (core only; each from its own release)" })
    if ($TestBuild) { $versionText += "`r`ntest build: the game picker may read a local stand-in (test-releases.txt beside the launcher); never published" }
    if ($FfxSdk) { $versionText += "`r`nFSR (experiment): AMD's $($fsrVersions -join ', ') included" }
    $versionText += $(if ($DxcDir) { "`r`nshader compiler: Microsoft's $($dxcVersions -join ', ') included" } else { "`r`nshader compiler: not included" })
    if ($SkipTest) { $versionText += "`r`ntests skipped: $($SkipTest -join ', ')" }
    if ($FromBuild) { $versionText += "`r`n$fromBuildNote" }
    Set-Content -LiteralPath (Join-Path $stage 'VERSION.txt') -Value $versionText -Encoding ASCII
    # The mods out of the package (core only) unless -IncludeMods: built, checked and signed above, then kept
    # beside it for their own zips below. The package's SHA256.txt then lists no mods\.
    $modsRoot = $stage
    if (-not $IncludeMods) {
        $modsRoot = "$stage.mods"  # beside it (the same drive: a move), removed once the mods are zipped
        New-Item -ItemType Directory -Force -Path $modsRoot | Out-Null
        Move-Item -LiteralPath (Join-Path $stage 'mods') -Destination (Join-Path $modsRoot 'mods')
        if (Test-Path -LiteralPath (Join-Path $stage 'mods')) { throw 'mods\ is still in the core-only package' }
    }
    Get-ChildItem -LiteralPath $stage -Recurse -File | Sort-Object FullName | ForEach-Object {
        $relative = $_.FullName.Substring($stage.Length).TrimStart('\', '/').Replace('\', '/')
        '{0}  {1}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash, $relative
    } | Set-Content -LiteralPath (Join-Path $stage 'SHA256.txt') -Encoding ASCII
    # Windows Defender's verdict on what ships and on the build the suite ran (this repository's
    # tools\defender_scan.ps1, whichever commit is packaged): a flagged file stops the package, false positive or not.
    $scanner = Join-Path $PSScriptRoot 'tools\defender_scan.ps1'
    foreach ($scanned in $(if ($NoScan) { @() } else { @($stage, $releaseFolder) + @($modsRoot | Where-Object { $_ -ne $stage }) })) {
        & $scanner -Folder $scanned
        if ($LASTEXITCODE -ne 0) { throw "Windows Defender flagged a file under $scanned (defender_scan above)" }
    }
    Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $archive
    # The installer: the package folder's files (core only) as a per-user install, beside the zip.
    if ($Installer) {
        $setupVersion = $Version -replace '-nightly$', ''  # sim-qvfr-setup-2.0.0.exe for 2.0.0-nightly
        $isccArgs = @('/Q', "/DAppVersion=$Version", "/DSetupVersion=$setupVersion", "/DStageDir=$stage",
                      "/DOutputDir=$(Split-Path -Parent $archive)")
        if ($Sign) {
            $isccArgs += @('/DSignSetup=1',
                           "/Ssqvfrsign=`$q$signtool`$q sign /sha1 $CertificateThumbprint /fd sha256 /tr $TimestampUrl /td sha256 /d `$qSim-QVFR`$q `$f")
        }
        Invoke-Native 'ISCC' { & $iscc @isccArgs (Join-Path $work 'packaging\installer\sim-qvfr.iss') } | Out-Null
        $setup = Join-Path (Split-Path -Parent $archive) "sim-qvfr-setup-$setupVersion.exe"
        if (-not (Test-Path -LiteralPath $setup)) { throw "ISCC made no $setup" }
        if ($Sign) {
            $s = Get-AuthenticodeSignature -LiteralPath $setup
            if ($s.Status -ne 'Valid' -or $s.SignerCertificate.Thumbprint -ne $CertificateThumbprint) { throw "$setup isn't signed ($($s.Status))" }
        }
        if (-not $NoScan) {  # Windows Defender's verdict on the setup too
            $setupScan = Join-Path $work 'setup-scan'
            New-Item -ItemType Directory -Force -Path $setupScan | Out-Null
            Copy-Item -LiteralPath $setup -Destination $setupScan
            & $scanner -Folder $setupScan
            if ($LASTEXITCODE -ne 0) { throw "Windows Defender flagged $setup (defender_scan above)" }
        }
        Write-Output "Installer:       $setup"
    }
    # Each first-party mod on its own too (src/launcher/mod_update.h): sqvfr-mod-<id>-<version>.zip, the mod folder's
    # (signed) files and their SHA256.txt, for a release tagged mod-<id>-v<version>.
    $modIds = $firstPartyMods | ForEach-Object { ($_ -split '\\')[1] } | Sort-Object -Unique
    if ($NoModSign) {
        Write-Host "  mods: not signed and not zipped (-NoModSign: this release republishes no mod)"
        $modIds = @()
    }
    foreach ($id in $modIds) {
        $modFolder = Join-Path $modsRoot "mods\$id"
        Get-ChildItem -LiteralPath $modFolder -Recurse -File | Where-Object { $_.Name -ne 'SHA256.txt' } |
            Sort-Object FullName | ForEach-Object {
                $relative = $_.FullName.Substring($modFolder.Length).TrimStart('\', '/').Replace('\', '/')
                '{0}  {1}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash, $relative
            } | Set-Content -LiteralPath (Join-Path $modFolder 'SHA256.txt') -Encoding ASCII
        $modVersion = (Get-Content -LiteralPath (Join-Path $modFolder 'mod.json') -Raw | ConvertFrom-Json).version
        $modArchive = Join-Path (Split-Path -Parent $archive) "sqvfr-mod-$id-$modVersion.zip"
        Compress-Archive -Path (Join-Path $modFolder '*') -DestinationPath $modArchive
        Remove-Item -LiteralPath (Join-Path $modFolder 'SHA256.txt')
        Write-Output "Mod archive:     $modArchive"
    }
    if ($modsRoot -ne $stage) { Remove-Item -LiteralPath $modsRoot -Recurse -Force }
    if ($FromBuild) {
        Write-Host '  SDK zip: not made for a -FromBuild test package'
    } else {
        # The mod SDK (sdk/README.md): sdk\ as committed, with the core's ABI headers in its include\.
        $sdkStage = Join-Path ([System.IO.Path]::GetTempPath()) "sqvfr-sdk-$Version"
        if (Test-Path -LiteralPath $sdkStage) { Remove-Item -LiteralPath $sdkStage -Recurse -Force }
        Copy-Item -LiteralPath (Join-Path $work 'sdk') -Destination $sdkStage -Recurse
        New-Item -ItemType Directory -Force -Path (Join-Path $sdkStage 'include') | Out-Null
        foreach ($header in 'mod_api.h', 'mod.hpp', 'mod_status.hpp', 'mod_multi_view.hpp') {
            Copy-Item -LiteralPath (Join-Path $work "src\mod_api\$header") -Destination (Join-Path $sdkStage 'include')
        }
        # OpenXR's headers (Khronos, Apache-2.0 OR MIT) for the demo game (examples\demo-game), with their licences.
        Copy-Item -LiteralPath (Join-Path $work 'third_party\openxr\include\openxr') -Destination (Join-Path $sdkStage 'include') -Recurse
        New-Item -ItemType Directory -Force -Path (Join-Path $sdkStage 'licenses') | Out-Null
        Copy-Item -LiteralPath (Join-Path $work 'third_party\openxr\LICENSE') -Destination (Join-Path $sdkStage 'licenses\OpenXR-LICENSE.txt')
        if (Test-Path -LiteralPath (Join-Path $work 'third_party\openxr\LICENSES')) {
            Get-ChildItem -LiteralPath (Join-Path $work 'third_party\openxr\LICENSES') -File | ForEach-Object {
                Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $sdkStage "licenses\OpenXR-$($_.Name)")
            }
        }
        Set-Content -LiteralPath (Join-Path $sdkStage 'VERSION') -Value $Version -Encoding ASCII  # stamped into each mod.json
        # The debug symbols of what this package ships (public symbols: CMakeLists.txt sim_qvfr_public_pdb), so an
        # author's debugger or crash dump names Sim-QVFR's frames: sdk\symbols\<the binary's own path in the package>.
        # The stripped PDBs (<name>.public.pdb: public symbols and frame data), each under the name its binary asks for.
        $symbols = @{ 'layer\sim-qvfr.pdb' = 'sim-qvfr.public.pdb'; 'sim-qvfr-launcher.pdb' = 'sim-qvfr-launcher.public.pdb' }
        foreach ($mod in ($firstPartyMods | Where-Object { $_ -like '*.dll' })) {
            $symbols[[IO.Path]::ChangeExtension($mod, '.pdb')] = [IO.Path]::ChangeExtension($mod, '.public.pdb')
        }
        $latin1 = [Text.Encoding]::GetEncoding(28591)
        foreach ($entry in $symbols.GetEnumerator()) {
            $from = Join-Path $releaseFolder $entry.Value
            if (-not (Test-Path -LiteralPath $from)) { throw "No debug symbols for the SDK: $from" }
            # Nothing of the build machine's user in what ships: built on its own drive letter (above).
            $bytes = [IO.File]::ReadAllBytes($from)
            foreach ($text in $latin1.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes)) {
                if ($text.IndexOf($env:USERPROFILE, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or
                    $text.IndexOf("\$env:USERNAME\", [StringComparison]::OrdinalIgnoreCase) -ge 0) {
                    throw "The debug symbols name this machine's user folder: $from"
                }
            }
            $to = Join-Path (Join-Path $sdkStage 'symbols') $entry.Key
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $to) | Out-Null
            Copy-Item -LiteralPath $from -Destination $to
        }
        $sdkArchive = Join-Path (Split-Path -Parent $archive) "sqvfr-sdk-$Version.zip"
        Compress-Archive -Path $sdkStage -DestinationPath $sdkArchive
        Remove-Item -LiteralPath $sdkStage -Recurse -Force
        # The SDK proves itself: the example mod built from the zip alone, outside the repository, as sdk\README.md says
        # an author does it. A package whose SDK can't build its own example isn't made.
        $selfTest = Join-Path ([System.IO.Path]::GetTempPath()) ('sqvfr-sdk-selftest-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
        try {
            Expand-Archive -LiteralPath $sdkArchive -DestinationPath $selfTest
            $sdkRoot = Join-Path $selfTest "sqvfr-sdk-$Version"
            if (-not (Test-Path -LiteralPath (Join-Path $sdkRoot 'include\mod_api.h'))) { throw "The SDK zip has no include\mod_api.h at its root folder" }
            $example = Join-Path $sdkRoot 'examples\hello'
            $exampleBuild = Join-Path $selfTest 'build'
            Invoke-Native 'SDK self-test configure' { cmake -S $example -B $exampleBuild -A x64 } | Out-Null
            Invoke-Native 'SDK self-test build' { cmake --build $exampleBuild --config Release --target sqvfr_mod_zip_hello } | Out-Null
            $built = Get-ChildItem -LiteralPath $exampleBuild -Filter 'sqvfr-mod-hello-*.zip' -File
            if (-not $built) { throw 'SDK self-test: the example built no sqvfr-mod-hello-*.zip' }
            Write-Host "  SDK self-test: examples\hello built from the SDK zip alone ($($built[0].Name))"
            # The demo game and its mod (the new-game walkthrough), from the zip alone too.
            $demoGame = Join-Path $selfTest 'build-game'
            Invoke-Native 'SDK self-test configure (demo game)' { cmake -S (Join-Path $sdkRoot 'examples\demo-game') -B $demoGame -A x64 } | Out-Null
            Invoke-Native 'SDK self-test build (demo game)' { cmake --build $demoGame --config Release } | Out-Null
            if (-not (Test-Path -LiteralPath (Join-Path $demoGame 'Release\SqvfrDemoGame.exe'))) { throw 'SDK self-test: no SqvfrDemoGame.exe' }
            $demoMod = Join-Path $selfTest 'build-mod'
            Invoke-Native 'SDK self-test configure (demo mod)' { cmake -S (Join-Path $sdkRoot 'examples\demo-mod') -B $demoMod -A x64 } | Out-Null
            Invoke-Native 'SDK self-test build (demo mod)' { cmake --build $demoMod --config Release --target sqvfr_mod_zip_demo } | Out-Null
            $demoZip = Get-ChildItem -LiteralPath $demoMod -Filter 'sqvfr-mod-sqvfr-demo-*.zip' -File
            if (-not $demoZip) { throw 'SDK self-test: the demo mod built no sqvfr-mod-sqvfr-demo-*.zip' }
            Write-Host "  SDK self-test: examples\demo-game and examples\demo-mod built from the SDK zip alone ($($demoZip[0].Name))"
        } finally {
            Remove-Item -LiteralPath $selfTest -Recurse -Force -ErrorAction SilentlyContinue
        }
        Write-Output "SDK archive:     $sdkArchive"
    }
} finally {
    if ($buildDrive) {
        & subst $buildDrive /D | Out-Null
        Invoke-Native 'git worktree remove' { git -C $repo worktree remove --force $work } | Out-Null
    }
}
Write-Output "Package folder:  $stage"
Write-Output "Package archive: $archive"
