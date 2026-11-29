# Run in a fresh local PowerShell with the two acceptance variables already set.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build/stage-b'
$run = Join-Path $build ('c2-acceptance/' + [Guid]::NewGuid().ToString('N'))
$originalPath = $env:Path
try {
    $env:Path = 'D:/QT/6.11.1/mingw_64/bin;D:/QT/Tools/mingw1310_64/bin;D:/QT/Tools/CMake_64/bin;' + $originalPath
    New-Item -ItemType Directory -Path $run | Out-Null
    Write-Host "Acceptance logs: $run"
    $exe = Join-Path $run 'tst_memoryagent.exe'
    Copy-Item -LiteralPath (Join-Path $build 'tests/memory-agent/tst_memoryagent.exe') -Destination $exe
    $configDir = New-Item -ItemType Directory -Force -Path (Join-Path $run "app_data/config")
    Copy-Item -LiteralPath (Join-Path $root "image/default_config/prompt.txt") -Destination $configDir.FullName
    try {
        $test = Start-Process -FilePath $exe -WorkingDirectory $run -WindowStyle Hidden -Wait -PassThru -ArgumentList 'realModelActualToolRecall','-o','real.log,txt'
    } finally {
        Remove-Item Env:MAKO_R12_ACCEPTANCE_KEY,Env:MAKO_R12_ACCEPTANCE_URL -ErrorAction SilentlyContinue
    }
    $passed = $test.ExitCode -eq 0 -and (Select-String -LiteralPath (Join-Path $run 'real.log') -Pattern '^PASS\s+: .*::realModelActualToolRecall\(' -Quiet)
    ctest --test-dir $build --output-on-failure --output-log (Join-Path $run 'ctest.log')
    if ($LASTEXITCODE -ne 0) { throw 'CTest failed. See ctest.log.' }
    if (!$passed) { throw 'Real recall failed or skipped. See real.log.' }
} finally {
    Remove-Item Env:MAKO_R12_ACCEPTANCE_KEY,Env:MAKO_R12_ACCEPTANCE_URL -ErrorAction SilentlyContinue
    $env:Path = $originalPath
}
