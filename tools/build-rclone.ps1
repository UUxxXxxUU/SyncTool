#requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$OutputDir,
    [string]$SourceDir,
    [string]$GoExe
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$version = 'v1.76.0'
$revision = 'e982ff36668f5130d94b4f70409babb3d964df42'
$upstream = 'https://github.com/rclone/rclone.git'
$goVersion = 'go1.27.4'
$goChecksum = '178ab98950ac69ab25069307dc6ade79f3816e414cce95b4da166a115cde1e7e'
$dependencies = Join-Path (Split-Path -Parent $PSScriptRoot) 'artifacts\dependencies'
if (!$SourceDir) { $SourceDir = Join-Path $dependencies 'rclone-source' }
$SourceDir = [IO.Path]::GetFullPath($SourceDir)
$OutputDir = [IO.Path]::GetFullPath($OutputDir)

function Invoke-RcloneBuildCommand {
    param([string]$Command, [string[]]$Arguments)
    & $Command @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Command failed with exit code $LASTEXITCODE." }
}

function Add-RcloneNotices {
    param($Archive, [string]$Root, [string]$Prefix, [string[]]$PackageDirs)
    $rootPath = [IO.Path]::GetFullPath($Root).TrimEnd([char]'\', [char]'/')
    $rootPrefix = $rootPath + '\'
    $visited = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $foundLicense = $false
    foreach ($dir in @($rootPath) + $PackageDirs) {
        $path = [IO.Path]::GetFullPath($dir)
        while ($path -ieq $rootPath -or $path.StartsWith($rootPrefix, [StringComparison]::OrdinalIgnoreCase)) {
            if (!$visited.Add($path)) { break }
            foreach ($file in (Get-ChildItem -LiteralPath $path -File)) {
                if ($file.Name -notmatch '^(LICENSE|LICENCE|COPYING|COPYRIGHTS?|NOTICES?|PATENTS|AUTHORS|CONTRIBUTORS)([._ -]|$)') { continue }
                $relative = $file.FullName.Substring($rootPrefix.Length).Replace('\', '/')
                $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($Archive, $file.FullName, "$Prefix/$relative")
                if ($file.Name -match '^(LICENSE|LICENCE|COPYING)([._ -]|$)') { $foundLicense = $true }
            }
            if ($path -ieq $rootPath) { break }
            $path = Split-Path -Parent $path
        }
    }
    if (!$foundLicense) { throw "No license was found for $Prefix." }
}

if (!$GoExe) {
    $toolchainDir = Join-Path $dependencies $goVersion
    $GoExe = Join-Path $toolchainDir 'go\bin\go.exe'
    if (!(Test-Path -LiteralPath $GoExe -PathType Leaf)) {
        New-Item -ItemType Directory -Path $dependencies -Force | Out-Null
        $archiveName = "$goVersion.windows-amd64.zip"
        $goArchive = Join-Path $dependencies $archiveName
        if (!(Test-Path -LiteralPath $goArchive -PathType Leaf)) {
            $partial = "$goArchive.download"
            Invoke-RcloneBuildCommand 'curl.exe' @('--fail', '--location', '--silent', '--show-error', '--retry', '3',
                '--output', $partial, "https://dl.google.com/go/$archiveName") | Out-Host
            if ((Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ine $goChecksum) { throw 'Go download SHA-256 mismatch.' }
            Move-Item -LiteralPath $partial -Destination $goArchive
        }
        if ((Get-FileHash -LiteralPath $goArchive -Algorithm SHA256).Hash -ine $goChecksum) { throw 'Cached Go archive SHA-256 mismatch.' }
        New-Item -ItemType Directory -Path $toolchainDir -Force | Out-Null
        Invoke-RcloneBuildCommand 'tar.exe' @('-xf', $goArchive, '-C', $toolchainDir) | Out-Host
    }
}
$GoExe = [IO.Path]::GetFullPath($GoExe)
$goRoot = Split-Path -Parent (Split-Path -Parent $GoExe)
if (!(Test-Path -LiteralPath $GoExe -PathType Leaf)) { throw "Go executable not found: $GoExe" }

if (!(Test-Path -LiteralPath (Join-Path $SourceDir '.git'))) {
    New-Item -ItemType Directory -Path $SourceDir -Force | Out-Null
    Invoke-RcloneBuildCommand 'git.exe' @('-C', $SourceDir, 'init') | Out-Host
}
$head = & git.exe -C $SourceDir rev-parse --verify --quiet HEAD 2>$null
if ($LASTEXITCODE -ne 0) {
    Invoke-RcloneBuildCommand 'git.exe' @('-C', $SourceDir, 'fetch', '--depth', '1', $upstream, $revision) | Out-Host
    Invoke-RcloneBuildCommand 'git.exe' @('-C', $SourceDir, 'checkout', '--detach', $revision) | Out-Host
    $head = Invoke-RcloneBuildCommand 'git.exe' @('-C', $SourceDir, 'rev-parse', 'HEAD')
}
if ($head -ne $revision) { throw "rclone source must be at $revision. Current HEAD: $head." }
if (Invoke-RcloneBuildCommand 'git.exe' @('-C', $SourceDir, 'status', '--porcelain', '--untracked-files=all', '--ignored=matching')) {
    throw 'rclone requires a clean checkout of the pinned source.'
}

New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
$exe = Join-Path $OutputDir 'rclone.exe'
$envSettings = @{
    GOOS = 'windows'; GOARCH = 'amd64'; GOAMD64 = 'v1'; CGO_ENABLED = '0'; GOROOT = $goRoot
    GOENV = 'off'; GOTOOLCHAIN = 'local'; GOWORK = 'off'; GOFLAGS = ''; GOEXPERIMENT = ''
    GOMODCACHE = (Join-Path $dependencies 'rclone-gomod'); GOCACHE = (Join-Path $dependencies 'rclone-gocache')
}
$previous = @{}
Push-Location -LiteralPath $SourceDir
try {
    foreach ($name in $envSettings.Keys) {
        $previous[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
        [Environment]::SetEnvironmentVariable($name, $envSettings[$name], 'Process')
    }
    if ((Invoke-RcloneBuildCommand $GoExe @('version')) -cne "go version $goVersion windows/amd64") {
        throw "The pinned Go toolchain is $goVersion for Windows x64."
    }
    Invoke-RcloneBuildCommand $GoExe @('build', '-mod=readonly', '-trimpath', '-ldflags',
        "-s -w -X github.com/rclone/rclone/fs.Version=$version", '-o', $exe, '.') | Out-Host
    $versionInfo = @(Invoke-RcloneBuildCommand $exe @('version'))
    if ($versionInfo[0] -cne "rclone $version" -or $versionInfo -notcontains '- os/arch: amd64') {
        throw "Unexpected rclone executable version or platform: $versionInfo"
    }
    $buildInfo = @(Invoke-RcloneBuildCommand $GoExe @('version', '-m', $exe))
    $packages = @(Invoke-RcloneBuildCommand $GoExe @('list', '-mod=readonly', '-deps', '-f',
        '{{.Dir}}|{{if .Module}}{{.Module.Path}}|{{.Module.Version}}|{{.Module.Dir}}{{end}}', '.'))
} finally {
    foreach ($name in $previous.Keys) { [Environment]::SetEnvironmentVariable($name, $previous[$name], 'Process') }
    Pop-Location
}

Copy-Item -LiteralPath (Join-Path $SourceDir 'COPYING') -Destination (Join-Path $OutputDir 'COPYING')
$sourceArchive = Join-Path $OutputDir 'rclone-1.76.0-source.zip'
Invoke-RcloneBuildCommand 'git.exe' @('-C', $SourceDir, 'archive', '--format=zip', '--prefix=rclone-1.76.0/',
    "--output=$sourceArchive", $revision) | Out-Host
[IO.File]::WriteAllLines((Join-Path $OutputDir 'build-info.txt'),
    @("Source: $upstream", "Revision: $revision", "Go: $goVersion") + $versionInfo + ($buildInfo | Select-Object -Skip 1),
    [Text.UTF8Encoding]::new($false))

Add-Type -AssemblyName System.IO.Compression.FileSystem
$noticesPath = Join-Path $OutputDir 'rclone-dependency-notices.zip'
$temporaryNotices = "$noticesPath.$([Guid]::NewGuid().ToString('N')).tmp"
$archive = [IO.Compression.ZipFile]::Open($temporaryNotices, [IO.Compression.ZipArchiveMode]::Create)
try {
    $stdVendor = Join-Path $goRoot 'src\vendor\'
    $goPackages = @($packages | Where-Object { $_.StartsWith($stdVendor, [StringComparison]::OrdinalIgnoreCase) } |
        ForEach-Object { ($_ -split '\|', 2)[0] })
    Add-RcloneNotices $archive $goRoot $goVersion $goPackages
    $modules = $packages | Where-Object { $_ -match '\|[^|]+\|[^|]+\|[^|]+$' } |
        Group-Object -Property { ($_ -split '\|', 2)[1] } | Sort-Object Name
    # Collect notices from the exact packages selected by the Windows build.
    foreach ($module in $modules) {
        $name, $resolvedVersion, $moduleDir = $module.Name -split '\|'
        $usedDirs = @($module.Group | ForEach-Object { ($_ -split '\|', 2)[0] })
        Add-RcloneNotices $archive $moduleDir "$name@$resolvedVersion" $usedDirs
    }
} finally {
    $archive.Dispose()
}
Move-Item -LiteralPath $temporaryNotices -Destination $noticesPath -Force
Write-Host "rclone $version, corresponding source and dependency notices: $OutputDir"
