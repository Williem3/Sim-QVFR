# One package (or test run) at a time on the GPU tests: a PC-wide lock around ctest's tests labelled gpu (CMakeLists.txt
# SIM_QVFR_GPU_TESTS: every test that makes a D3D11/D3D12 device, WARP or hardware). Two packages side by side ran
# their warp and framegen replays at once and each took 4-6x as long (accfg14, 2026-12-03: framegen_vectors_test past
# its 120 s timeout, warp_replay_test and framegen_test at 119.5 s, all three 20-30 s alone). Builds aren't locked.
#   . tools\gpu_test_lock.ps1; Invoke-WithGpuTestLock { ctest ... -L gpu }
#   powershell -File tools\gpu_test_lock.ps1 -Command "ctest --test-dir build -C Release -L gpu"   (a run of its own)
# The lock is a named mutex (Global\SimQvfrGpuTests): Windows lets it go when its holder exits, crashed or not (the
# next waiter then takes it: no stale lock). The holder's PID and what it runs go into %TEMP%\sim-qvfr-gpu-tests.owner
# for the waiting message only.
param([string]$Command = '')

function Invoke-WithGpuTestLock([scriptblock]$Body, [string]$What = 'the GPU tests') {
    $mutex = New-Object System.Threading.Mutex($false, 'Global\SimQvfrGpuTests')
    $ownerFile = Join-Path ([IO.Path]::GetTempPath()) 'sim-qvfr-gpu-tests.owner'
    $held = $false
    try {
        while (-not $held) {
            try {
                $held = $mutex.WaitOne(5000)
            } catch [System.Threading.AbandonedMutexException] {
                $held = $true  # its holder exited without letting go: ours now
                Write-Host 'GPU test lock: the last holder exited without releasing it; taken over'
            }
            if (-not $held) {
                $owner = if (Test-Path -LiteralPath $ownerFile) { (Get-Content -LiteralPath $ownerFile -Raw).Trim() } else { 'unknown' }
                Write-Host "waiting for the GPU test lock (held by PID $owner)"
            }
        }
        Set-Content -LiteralPath $ownerFile -Value "$PID ($What)" -Encoding ASCII
        Write-Host "GPU test lock taken by PID $PID for $What"
        & $Body
    } finally {
        if ($held) {
            Remove-Item -LiteralPath $ownerFile -ErrorAction SilentlyContinue
            $mutex.ReleaseMutex()
            Write-Host "GPU test lock released by PID $PID"
        }
        $mutex.Dispose()
    }
}

if ($Command) {
    Invoke-WithGpuTestLock ([scriptblock]::Create($Command)) $Command
    exit $LASTEXITCODE
}
