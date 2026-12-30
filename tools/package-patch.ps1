#requires -Version 5.1
[CmdletBinding()]
param(
    [string]$QtDir = 'C:\Qt\Qt5.12.3\5.12.3\msvc2017_64',
    [string]$CMakeExe = 'C:\Program Files\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe',
    [string]$BuildDir = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $projectRoot '.build-poller-cache'
}

$manifestPath = Join-Path $projectRoot 'update.json'
$manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
$version = [string]$manifest.version
if ([string]::IsNullOrWhiteSpace($version)) {
    throw 'update.json missing version'
}

if (!(Test-Path -LiteralPath (Join-Path $BuildDir 'CMakeCache.txt'))) {
    & $CMakeExe -S $projectRoot -B $BuildDir -G 'Visual Studio 17 2022' -A x64 -T v142 "-DCMAKE_PREFIX_PATH=$QtDir" -DSYNC_BUILD_TESTS=ON | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed' }
}

& $CMakeExe --build $BuildDir --config Release --target RemoteReleaseSync --parallel | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Incremental Release build failed' }

$exePath = Join-Path $BuildDir 'Release\RemoteReleaseSync.exe'
if (!(Test-Path -LiteralPath $exePath -PathType Leaf)) {
    throw "Built executable not found: $exePath"
}

# Hard guard: verify PE Subsystem == 2 (IMAGE_SUBSYSTEM_WINDOWS_GUI) so a console window can never ship
$fs = [System.IO.File]::OpenRead($exePath)
try {
    $br = New-Object System.IO.BinaryReader($fs)
    $fs.Seek(0x3C, [System.IO.SeekOrigin]::Begin) | Out-Null
    $peOffset = $br.ReadInt32()
    $fs.Seek($peOffset + 24 + 68, [System.IO.SeekOrigin]::Begin) | Out-Null
    $subsystem = $br.ReadUInt16()
    if ($subsystem -ne 2) {
        throw "Refusing to package patch: $exePath PE Subsystem is $subsystem (expected 2 = WINDOWS_GUI)."
    }
} finally {
    $fs.Dispose()
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$outDir = Join-Path $projectRoot "artifacts\patch-$version-$stamp"
$stageDir = Join-Path $outDir 'stage'
New-Item -ItemType Directory -Path $stageDir -Force | Out-Null
Copy-Item -LiteralPath $exePath -Destination $stageDir
foreach ($probeName in @('RrsMemAgent.exe', 'RrsMemHook64.dll')) {
    $probePath = Join-Path $BuildDir "Release\$probeName"
    if (!(Test-Path -LiteralPath $probePath -PathType Leaf)) {
        throw "Built native memory monitor binary not found: $probePath"
    }
    $pfs = [System.IO.File]::OpenRead($probePath)
    try {
        $pbr = New-Object System.IO.BinaryReader($pfs)
        if ($pfs.Length -lt 64 -or $pbr.ReadUInt16() -ne 0x5A4D) { throw "Invalid PE binary: $probePath" }
        $pfs.Seek(0x3C, [System.IO.SeekOrigin]::Begin) | Out-Null
        $pOffset = $pbr.ReadInt32()
        $pfs.Seek($pOffset, [System.IO.SeekOrigin]::Begin) | Out-Null
        if ($pbr.ReadUInt32() -ne 0x00004550 -or $pbr.ReadUInt16() -ne 0x8664) {
            throw "Expected x64 PE binary: $probePath"
        }
    } finally {
        $pfs.Dispose()
    }
    Copy-Item -LiteralPath $probePath -Destination $stageDir
}
foreach ($doc in @('LICENSE', 'README.md', 'THIRD-PARTY-NOTICES.md')) {
    $p = Join-Path $projectRoot $doc
    if (Test-Path -LiteralPath $p -PathType Leaf) { Copy-Item -LiteralPath $p -Destination $stageDir }
}

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$patchName = "RemoteReleaseSync-$version-windows-x64-patch.zip"
$patchZip = Join-Path $outDir $patchName
$patchSha = "$patchZip.sha256"
[System.IO.Compression.ZipFile]::CreateFromDirectory($stageDir, $patchZip, [System.IO.Compression.CompressionLevel]::Optimal, $false)
$hash = (Get-FileHash -LiteralPath $patchZip -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText($patchSha, "$hash *$patchName`n", [System.Text.Encoding]::ASCII)

Write-Output "PATCH_DIR=$outDir"
Write-Output "PATCH_ZIP=$patchZip"
Write-Output "PATCH_SHA256_FILE=$patchSha"
Write-Output "PATCH_SHA256=$hash"
