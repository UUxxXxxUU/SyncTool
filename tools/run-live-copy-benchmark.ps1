param(
    [string]$TargetDir = '\\DESKTOP-U6HE6A0\share\LHJ\ReleaseTest',
    [string]$FixturePath = (Join-Path (Split-Path -Parent $PSScriptRoot) 'tests\fixtures\benchmark-1g.zip'),
    [int]$Rounds = 5,
    [double]$MinMiBs = 9.5,
    [long]$RemoteLinkBps = 100000000,
    [string]$ConfigFile = '',
    [string]$OutputFile = '',
    [string]$BuildDir = (Join-Path (Split-Path -Parent $PSScriptRoot) '.build-poller-cache'),
    [string]$QtDir = 'C:\Qt\Qt5.12.3\5.12.3\msvc2017_64',
    [string]$OpenSslDir = 'D:\Test\yuanchengkaobei\artifacts\release-1.1.10-20261127-102036-a1f80e2f\RemoteReleaseSync-1.1.10-windows-x64'
)

$ErrorActionPreference = 'Stop'
$testExe = Join-Path $BuildDir 'Release\SyncToolTests.exe'
if (-not (Test-Path -LiteralPath $testExe)) {
    throw "未找到测试程序：$testExe，请先编译 SyncToolTests。"
}
if (-not (Test-Path -LiteralPath $FixturePath)) {
    throw "未找到 1 GiB 测试夹具：$FixturePath"
}

$tempOutput = $false
if ([string]::IsNullOrWhiteSpace($OutputFile)) {
    $OutputFile = Join-Path $env:TEMP ("synctool-live-bench-" + [Guid]::NewGuid().ToString('N') + ".txt")
    $tempOutput = $true
} else {
    $parent = Split-Path -Parent $OutputFile
    if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
}

$env:PATH = "$QtDir\bin;$OpenSslDir;$env:PATH"
$env:QT_PLUGIN_PATH = "$QtDir\plugins"
$env:QT_QPA_PLATFORM = 'offscreen'
# QtTest 默认单用例看门狗为 300 秒，5 轮百兆 1 GiB 实测需约 8~10 分钟，显式放宽至 30 分钟。
$env:QTEST_FUNCTION_TIMEOUT = '1800000'
$env:SYNC_QA_LIVE_COPY_TARGET = $TargetDir
$env:SYNC_QA_LIVE_COPY_ALLOW_CLEAN = '1'
$env:SYNC_QA_LIVE_COPY_FIXTURE = $FixturePath
$env:SYNC_QA_LIVE_COPY_ROUNDS = "$Rounds"
$env:SYNC_QA_LIVE_COPY_MIN_MIB_S = "$MinMiBs"
if ($RemoteLinkBps -gt 0) {
    $env:SYNC_QA_LIVE_COPY_LINK_BPS = "$RemoteLinkBps"
}
if (-not [string]::IsNullOrWhiteSpace($ConfigFile)) {
    $env:SYNC_QA_LIVE_COPY_CONFIG = $ConfigFile
}

Write-Host "Running $Rounds-round live 1 GiB SMB benchmark -> $TargetDir (threshold >= $MinMiBs MiB/s)..."
& $testExe liveSmbCopyThroughputBenchmark -v2 -o "$OutputFile,txt"
$ec = $LASTEXITCODE
if (Test-Path -LiteralPath $OutputFile) {
    Get-Content -LiteralPath $OutputFile -Encoding UTF8
    if ($tempOutput) { Remove-Item -LiteralPath $OutputFile -Force -ErrorAction SilentlyContinue }
}
exit $ec
