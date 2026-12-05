#requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$MSBuildPath,
    [Parameter(Mandatory = $true)][string]$OutputDir,
    [string]$SourceDir
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$revision = '72655443c775af09a69cc2fd2aa6a602b4d987c9'
$upstream = 'https://github.com/shirouzu/FastCopy.git'
if (!$SourceDir) {
    $SourceDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'artifacts\dependencies\fastcopy-source'
}
$SourceDir = [IO.Path]::GetFullPath($SourceDir)
$OutputDir = [IO.Path]::GetFullPath($OutputDir)

function Invoke-FastCopyBuildCommand {
    param([string]$Command, [string[]]$Arguments)
    & $Command @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Command failed with exit code $LASTEXITCODE." }
}

if (!(Test-Path -LiteralPath $MSBuildPath -PathType Leaf)) {
    throw "MSBuild executable not found: $MSBuildPath"
}
if (!(Test-Path -LiteralPath (Join-Path $SourceDir '.git'))) {
    New-Item -ItemType Directory -Path $SourceDir -Force | Out-Null
    Invoke-FastCopyBuildCommand 'git.exe' @('-C', $SourceDir, 'init') | Out-Host
}
$head = & git.exe -C $SourceDir rev-parse --verify --quiet HEAD 2>$null
if ($LASTEXITCODE -ne 0) {
    Invoke-FastCopyBuildCommand 'git.exe' @('-C', $SourceDir, 'fetch', '--depth', '1', $upstream, $revision) | Out-Host
    Invoke-FastCopyBuildCommand 'git.exe' @('-C', $SourceDir, 'checkout', '--detach', $revision) | Out-Host
} elseif ($head -ne $revision) {
    throw "FastCopy source must be at $revision. Current HEAD: $head."
}
$dirty = Invoke-FastCopyBuildCommand 'git.exe' @('-C', $SourceDir, 'status', '--porcelain', '--untracked-files=no')
if ($dirty) { throw 'FastCopy has local changes to tracked source files.' }

$solution = Join-Path $SourceDir 'FastCopy.sln'
$buildArgs = @($solution, '/t:FastCopy', '/m', '/nologo', '/p:Configuration=Release', '/p:Platform=x64',
    '/p:PlatformToolset=v142', '/p:WindowsTargetPlatformVersion=10.0.26100.0')
Push-Location -LiteralPath $SourceDir
try {
    Invoke-FastCopyBuildCommand $MSBuildPath $buildArgs | Out-Host
} finally {
    Pop-Location
}
$exe = Join-Path $SourceDir 'x64\Release\FastCopy.exe'
if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw "FastCopy executable not found: $exe" }
New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
& robocopy.exe (Split-Path -Parent $exe) $OutputDir 'FastCopy.exe' '/COPY:DAT' '/IS' '/R:0' '/W:0' '/NFL' '/NDL' | Out-Host
if ($LASTEXITCODE -ge 8) { throw "Could not deploy FastCopy.exe (Robocopy exit code $LASTEXITCODE)." }
Copy-Item -LiteralPath (Join-Path $SourceDir 'doc\license-gpl3.txt') -Destination (Join-Path $OutputDir 'LICENSE-GPL-3.0.txt')
Copy-Item -LiteralPath (Join-Path $SourceDir 'external\xxhash\LICENSE') -Destination (Join-Path $OutputDir 'LICENSE-xxHash.txt')
# The corresponding source contains the unmodified upstream projects and sources used to build the companion.
$archive = Join-Path $OutputDir 'FastCopy-3.63-source.zip'
Invoke-FastCopyBuildCommand 'git.exe' @('-C', $SourceDir, 'archive', '--format=zip',
    '--prefix=FastCopy-3.63/', "--output=$archive", $revision) | Out-Host
Write-Host "FastCopy 3.63 and corresponding source: $OutputDir"
