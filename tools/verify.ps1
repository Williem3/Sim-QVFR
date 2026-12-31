# Opt-in local verification. Python 3.10+ and the same Visual Studio tools as build.ps1.
[CmdletBinding()]
param(
    [ValidateSet('iterate','area','integration','merge','release')][string]$Stage = 'iterate',
    [string]$Base = 'origin/development',
    [string]$BuildDirectory = '',
    [ValidateRange(0,1024)][int]$Jobs = 0,
    [ValidateRange(1,1024)][int]$TestJobs = 12,
    [switch]$Plan,
    [string]$RetryFailed = '',
    [string]$Case = '',
    [string]$Scene = ''
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if (!$BuildDirectory) { $BuildDirectory = Join-Path $repo 'build' }
$BuildDirectory = [IO.Path]::GetFullPath($BuildDirectory)
. (Join-Path $PSScriptRoot 'vs_env.ps1')
Import-VsEnvironment
$verifyArgs = @('-B', (Join-Path $PSScriptRoot 'verify.py'), '--build', $BuildDirectory,
    '--stage', $Stage.ToLowerInvariant(), '--base', $Base, '--jobs', $Jobs, '--test-jobs', $TestJobs)
if ($RetryFailed) { $verifyArgs += @('--retry', $RetryFailed) }
if ($Case) { $verifyArgs += @('--case', $Case) }
if ($Scene) { $verifyArgs += @('--scene', $Scene) }
if ($Plan) {
    python @verifyArgs --plan
    exit $LASTEXITCODE
}
# Reuse the same machine-wide GPU lock as packaging. Keep compilation away from timing runs.
. (Join-Path $PSScriptRoot 'gpu_test_lock.ps1')
$self = [Diagnostics.Process]::GetCurrentProcess()
$priority = $self.PriorityClass
try {
    $self.PriorityClass = 'Normal'
    $script:verifyExit = 1
    Invoke-WithGpuTestLock {
        python @verifyArgs
        $script:verifyExit = $LASTEXITCODE
    } -What "offline verification $Stage in $BuildDirectory"
} finally {
    $self.PriorityClass = $priority
}
exit $script:verifyExit
