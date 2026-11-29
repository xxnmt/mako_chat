param(
    [string]$TestFunction = "realActionAcceptance",
    [string]$SettingPath = "D:/QtProject/Windows_AI/build/Desktop_Qt_6_11_1_MinGW_64_bit_Debug/app_data/config/setting.json",
    [string]$LogPath = "D:/QtProject/Windows_AI/build/stage-b/c3-real-action.txt",
    [switch]$DebugExpression
)

$ErrorActionPreference = "Stop"

try {
    $setting = Get-Content -LiteralPath $SettingPath -Raw | ConvertFrom-Json
    $apiKey = [string]$setting.api.deepseek_api_key
    if ([string]::IsNullOrWhiteSpace($apiKey)) {
        throw "DeepSeek API key is not configured."
    }

    $env:MAKO_R12_ACCEPTANCE_KEY = $apiKey
    $env:MAKO_R12_ACCEPTANCE_URL = "https://api.deepseek.com/chat/completions"
    $env:PATH = "D:/QT/6.11.1/mingw_64/bin;D:/QT/Tools/mingw1310_64/bin"
    if ($DebugExpression) {
        $env:MAKO_C3_DEBUG_EXPRESSION = "1"
    }

    $testExe = "D:/QtProject/Windows_AI/build/stage-b/tests/memory-agent/tst_memoryagent.exe"
    & $testExe $TestFunction -o "$LogPath,txt"
    $exitCode = $LASTEXITCODE

    Write-Output "Acceptance log: $LogPath"
    Get-Content -LiteralPath $LogPath | Select-String -Pattern "^Totals:|^FAIL!" |
        ForEach-Object { $_.Line }
    exit $exitCode
}
finally {
    Remove-Item Env:MAKO_R12_ACCEPTANCE_KEY, Env:MAKO_R12_ACCEPTANCE_URL, `
        Env:MAKO_C3_DEBUG_EXPRESSION `
        -ErrorAction SilentlyContinue
}
