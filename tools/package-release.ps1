#requires -Version 5.1
[CmdletBinding()]
param(
    [string]$QtDir,
    [string]$OpenSslDir,
    [string]$VisualStudioDir,
    [string]$QtMsBuildDir,
    [string]$InnoSetupDir,
    [string]$CrashpadSourceDir,
    [string]$FastCopySourceDir,
    [string]$RcloneSourceDir,
    [string]$RcloneGoExe,
    [string]$RuntimeNoticesDir,
    [switch]$IncludeRclone,
    [switch]$Upload
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Assert-File {
    param([string]$FilePath)
    if ([string]::IsNullOrWhiteSpace($FilePath) -or !(Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        throw "Required file not found: $FilePath"
    }
}

function Resolve-Directory {
    param([string]$DirectoryPath)
    if ([string]::IsNullOrWhiteSpace($DirectoryPath) -or !(Test-Path -LiteralPath $DirectoryPath -PathType Container)) {
        throw "Required directory not found: $DirectoryPath"
    }
    return (Resolve-Path -LiteralPath $DirectoryPath).Path
}

function Invoke-Native {
    param([string]$FilePath, [string[]]$Arguments)
    Assert-File $FilePath
    & $FilePath @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed with exit code ${LASTEXITCODE}: $FilePath"
    }
}

function Assert-X64Binary {
    param([string]$FilePath)
    Assert-File $FilePath
    $reader = [System.IO.BinaryReader]::new([System.IO.File]::OpenRead($FilePath))
    try {
        if ($reader.BaseStream.Length -lt 64 -or $reader.ReadUInt16() -ne 0x5A4D) {
            throw "Invalid Windows binary: $FilePath"
        }
        $reader.BaseStream.Position = 60
        $headerOffset = $reader.ReadInt32()
        # Check the PE header boundary before reading its machine type.
        if ($headerOffset -lt 64 -or $headerOffset -gt ($reader.BaseStream.Length - 6)) {
            throw "Invalid PE header: $FilePath"
        }
        $reader.BaseStream.Position = $headerOffset
        if ($reader.ReadUInt32() -ne 0x00004550 -or $reader.ReadUInt16() -ne 0x8664) {
            throw "An x64 Windows binary is required: $FilePath"
        }
    } finally {
        $reader.Dispose()
    }
}

if ([System.Environment]::OSVersion.Platform -ne [System.PlatformID]::Win32NT) {
    throw 'This script requires Windows.'
}
$projectRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$repository = 'UUxxXxxUU/SyncTool'
$manifestPath = Join-Path $projectRoot 'update.json'
$projectPath = Join-Path $projectRoot 'RemoteReleaseSync.vcxproj'
Assert-File $manifestPath
Assert-File $projectPath
[xml]$projectXml = Get-Content -LiteralPath $projectPath -Raw -Encoding UTF8
$projectToolset = $projectXml.SelectSingleNode("//*[local-name()='PropertyGroup' and @Label='Configuration' and contains(@Condition, 'Release|x64')]/*[local-name()='PlatformToolset']")
if (!$projectToolset -or $projectToolset.InnerText -ne 'v142') {
    throw 'The project must use the existing v142 toolset. Toolset changes require updating the packaging configuration.'
}
$manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
foreach ($field in @('version', 'notes', 'downloadUrl')) {
    if ($manifest.PSObject.Properties.Name -notcontains $field -or
        $manifest.$field -isnot [string] -or [string]::IsNullOrWhiteSpace($manifest.$field)) {
        throw "update.json must contain a non-empty string: $field"
    }
}
$version = $manifest.version
if ($version -notmatch '^\d+\.\d+\.\d+$') {
    throw 'The release version must use the format major.minor.patch.'
}
$mainSource = Get-Content -LiteralPath (Join-Path $projectRoot 'src\main.cpp') -Raw -Encoding UTF8
$cmakeSource = Get-Content -LiteralPath (Join-Path $projectRoot 'CMakeLists.txt') -Raw -Encoding UTF8
$appVersion = [regex]::Match($mainSource, 'setApplicationVersion\("([^"]+)"\)')
$cmakeVersion = [regex]::Match($cmakeSource, 'project\(RemoteReleaseSync\s+VERSION\s+(\S+)')
if (!$appVersion.Success -or !$cmakeVersion.Success -or
    $appVersion.Groups[1].Value -ne $version -or $cmakeVersion.Groups[1].Value -ne $version) {
    throw 'Versions in main.cpp, CMakeLists.txt and update.json must match.'
}
$tag = "v$version"
$packageName = "RemoteReleaseSync-$version-windows-x64"
$installerName = "$packageName-setup.exe"
$expectedInstallerUrl = "https://github.com/$repository/releases/download/$tag/$installerName"
if ($manifest.PSObject.Properties.Name -contains 'installerUrl' -and $manifest.installerUrl -ne $expectedInstallerUrl) {
    throw "update.json installerUrl must be $expectedInstallerUrl"
}

# The installer is required for in-app updates, so locate Inno Setup before spending time on the build.
$installerScript = Join-Path $PSScriptRoot 'RemoteReleaseSync.iss'
Assert-File $installerScript
if ([string]::IsNullOrWhiteSpace($InnoSetupDir)) {
    $isccCommand = Get-Command ISCC.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($isccCommand) {
        $isccPath = $isccCommand.Source
    } else {
        $isccPath = @(
            (Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6\ISCC.exe'),
            (Join-Path $env:ProgramFiles 'Inno Setup 6\ISCC.exe'),
            (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe')
        ) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    }
    if (!$isccPath) { throw 'Inno Setup 6.3 or later is required. Install it with: winget install JRSoftware.InnoSetup' }
} else {
    $isccPath = Join-Path (Resolve-Directory $InnoSetupDir) 'ISCC.exe'
}
Assert-File $isccPath

if ([string]::IsNullOrWhiteSpace($QtDir)) {
    $qmakeCommand = Get-Command qmake.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$qmakeCommand) { throw 'qmake.exe was not found. Provide -QtDir.' }
    $QtDir = ((Invoke-Native $qmakeCommand.Source @('-query', 'QT_INSTALL_PREFIX')) -join "`n").Trim()
}
$QtDir = Resolve-Directory $QtDir
$qtBinDir = Join-Path $QtDir 'bin'
$qmakePath = Join-Path $qtBinDir 'qmake.exe'
$deployPath = Join-Path $qtBinDir 'windeployqt.exe'
Assert-File $deployPath
$qtVersion = ((Invoke-Native $qmakePath @('-query', 'QT_VERSION')) -join "`n").Trim()
if ($qtVersion -ne '5.12.3') {
    throw "This project uses Qt 5.12.3; found $qtVersion. Dependency versions are not changed automatically."
}
$qtConfig = Get-Content -LiteralPath (Join-Path $QtDir 'mkspecs\qconfig.pri') -Raw -Encoding UTF8
$networkConfig = Get-Content -LiteralPath (Join-Path $QtDir 'include\QtNetwork\qtnetwork-config.h') -Raw -Encoding UTF8
if ($qtConfig -notmatch '(?m)^QT_ARCH\s*=\s*x86_64\s*$' -or
    $qtConfig -notmatch '(?m)^QT_MSVC_MAJOR_VERSION\s*=\s*19\s*$' -or
    $networkConfig -notmatch '(?m)^#define QT_FEATURE_opensslv11 -1\s*$') {
    throw 'The Qt kit must be Qt 5.12.3 MSVC x64 with the OpenSSL 1.0 interface.'
}

if ([string]::IsNullOrWhiteSpace($OpenSslDir)) { $OpenSslDir = $qtBinDir }
$OpenSslDir = Resolve-Directory $OpenSslDir
$sslFiles = @('libeay32.dll', 'ssleay32.dll')
foreach ($name in $sslFiles) {
    $sslPath = Join-Path $OpenSslDir $name
    if (!(Test-Path -LiteralPath $sslPath -PathType Leaf)) {
        throw "Missing $name. Provide -OpenSslDir containing compatible OpenSSL 1.0.x x64 DLLs."
    }
    Assert-X64Binary $sslPath
    $sslVersion = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($sslPath).FileVersion
    if ($sslVersion -and $sslVersion -notmatch '^1\.0\.') {
        throw "An OpenSSL 1.0.x DLL is required: $sslPath ($sslVersion)"
    }
}

$vswherePath = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if ([string]::IsNullOrWhiteSpace($VisualStudioDir)) {
    $installations = ((Invoke-Native $vswherePath @('-all', '-products', '*', '-format', 'json')) -join "`n") | ConvertFrom-Json
    $installation = $installations | Where-Object {
        (Test-Path -LiteralPath (Join-Path $_.installationPath 'MSBuild\Current\Bin\MSBuild.exe')) -and
        (Test-Path -LiteralPath (Join-Path $_.installationPath 'VC\Auxiliary\Build\Microsoft.VCToolsVersion.v142.default.txt'))
    } | Sort-Object { [version]$_.installationVersion } -Descending | Select-Object -First 1
    if (!$installation) { throw 'Install Visual Studio C++ build tools, the v142 toolset and the project Windows SDK.' }
    $VisualStudioDir = $installation.installationPath
}
$VisualStudioDir = Resolve-Directory $VisualStudioDir
$msbuildPath = Join-Path $VisualStudioDir 'MSBuild\Current\Bin\MSBuild.exe'
Assert-File $msbuildPath
$toolsetVersion = (Get-Content -LiteralPath (Join-Path $VisualStudioDir 'VC\Auxiliary\Build\Microsoft.VCToolsVersion.v142.default.txt') -Raw -Encoding UTF8).Trim()
if ($toolsetVersion -notmatch '^14\.\d+\.\d+$') { throw 'Invalid v142 toolset version.' }
Assert-File (Join-Path $VisualStudioDir "VC\Tools\MSVC\$toolsetVersion\bin\Hostx64\x64\cl.exe")
$runtimeDir = Resolve-Directory (Join-Path $VisualStudioDir "VC\Redist\MSVC\$toolsetVersion\x64\Microsoft.VC142.CRT")
foreach ($name in @('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')) {
    Assert-X64Binary (Join-Path $runtimeDir $name)
}
if ([string]::IsNullOrWhiteSpace($QtMsBuildDir)) {
    if ($env:QtMsBuild) { $QtMsBuildDir = $env:QtMsBuild }
    else { $QtMsBuildDir = Join-Path $env:LOCALAPPDATA 'QtMsBuild' }
}
$QtMsBuildDir = Resolve-Directory $QtMsBuildDir
foreach ($name in @('Qt.props', 'qt.targets', 'qt_defaults.props')) {
    Assert-File (Join-Path $QtMsBuildDir $name)
}

$commit = $null
$ghPath = $null
$gitPath = $null
if ($Upload) {
    $ghCommand = Get-Command gh.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    $gitCommand = Get-Command git.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if (!$ghCommand -or !$gitCommand) { throw 'Upload requires Git and GitHub CLI (gh). Run gh auth login first.' }
    $ghPath = $ghCommand.Source
    $gitPath = $gitCommand.Source
    Invoke-Native $ghPath @('auth', 'status', '--hostname', 'github.com') | Out-Host
    $status = @(Invoke-Native $gitPath @('-C', $projectRoot, 'status', '--porcelain'))
    if ($status.Count -ne 0) { throw 'Commit and push all changes before using -Upload.' }
    $commit = ((Invoke-Native $gitPath @('-C', $projectRoot, 'rev-parse', 'HEAD')) -join '').Trim()
    $remoteCommit = ((Invoke-Native $ghPath @('api', "repos/$repository/commits/master", '--jq', '.sha')) -join '').Trim()
    if ($commit -notmatch '^[0-9a-f]{40}$' -or $commit -ne $remoteCommit) {
        throw "Local HEAD must match $repository master. Push your commit before uploading."
    }
    $releases = ((Invoke-Native $ghPath @('release', 'list', '--repo', $repository, '--limit', '100', '--json', 'tagName')) -join "`n") | ConvertFrom-Json
    if (@($releases | Where-Object { $_.tagName -eq $tag }).Count -ne 0) {
        throw "Release $tag already exists. Existing releases and assets are never overwritten."
    }
    $tagRefs = @(Invoke-Native $gitPath @('ls-remote', "https://github.com/$repository.git", "refs/tags/$tag", "refs/tags/$tag^{}"))
    if ($tagRefs.Count -gt 0) {
        $peeledRef = $tagRefs | Where-Object { $_.EndsWith('^{}') } | Select-Object -First 1
        if (!$peeledRef) { $peeledRef = $tagRefs[0] }
        if (($peeledRef -split '\s+')[0] -ne $commit) {
            throw "Existing tag $tag points to a different commit."
        }
    }
}

$runName = 'release-{0}-{1}-{2}' -f $version, (Get-Date -Format 'yyyyMMdd-HHmmss'), ([guid]::NewGuid().ToString('N').Substring(0, 8))
$runDir = Join-Path $projectRoot "artifacts\$runName"
$buildDir = Join-Path $runDir 'build'
$binDir = Join-Path $buildDir 'release'
$stageDir = Join-Path $runDir $packageName
New-Item -ItemType Directory -Path $buildDir, $stageDir | Out-Null

$crashpadBuildDir = Join-Path $projectRoot 'artifacts\dependencies\crashpad-build'
$cmakePath = Join-Path $VisualStudioDir 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (!(Test-Path -LiteralPath $cmakePath -PathType Leaf)) {
    $cmakePath = (Get-Command cmake.exe -CommandType Application -ErrorAction Stop).Source
}
& (Join-Path $PSScriptRoot 'build-crashpad.ps1') -CMakePath $cmakePath -BuildDir $crashpadBuildDir -SourceDir $CrashpadSourceDir

# The project fixes moc and object paths under Release; build an isolated source copy with those paths intact.
$buildProjectPath = Join-Path $buildDir 'RemoteReleaseSync.vcxproj'
Copy-Item -LiteralPath $projectPath -Destination $buildProjectPath
$sourceItems = @($projectXml.SelectNodes("//*[local-name()='ItemGroup']/*[@Include and (local-name()='ClCompile' or local-name()='ClInclude' or local-name()='QtMoc' or local-name()='QtUic')]"))
if ($sourceItems.Count -eq 0) { throw 'No source files were found in the Visual Studio project.' }
$rootPrefix = $projectRoot.TrimEnd([char[]]@('\', '/')) + '\'
foreach ($item in $sourceItems) {
    $sourceInclude = $item.GetAttribute('Include')
    if ([string]::IsNullOrWhiteSpace($sourceInclude) -or [System.IO.Path]::IsPathRooted($sourceInclude) -or
        $sourceInclude.IndexOfAny([char[]]@('*', '?', '$', ';')) -ge 0) {
        throw "Project inputs must use explicit relative file paths: $sourceInclude"
    }
    $sourcePath = [System.IO.Path]::GetFullPath((Join-Path $projectRoot $sourceInclude))
    if (!$sourcePath.StartsWith($rootPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Project inputs must be inside the repository: $sourcePath"
    }
    Assert-File $sourcePath
    $destinationPath = Join-Path $buildDir $sourcePath.Substring($rootPrefix.Length)
    New-Item -ItemType Directory -Path (Split-Path -Parent $destinationPath) -Force | Out-Null
    Copy-Item -LiteralPath $sourcePath -Destination $destinationPath
}
# .qrc and .rc files reference icons by relative path, so copy each resource directory as a whole.
$resourceItems = @($projectXml.SelectNodes("//*[local-name()='ItemGroup']/*[@Include and (local-name()='QtRcc' or local-name()='ResourceCompile')]"))
$resourceDirs = @($resourceItems | ForEach-Object {
    Split-Path -Parent ([System.IO.Path]::GetFullPath((Join-Path $projectRoot $_.GetAttribute('Include'))))
} | Select-Object -Unique)
foreach ($resourceDir in $resourceDirs) {
    if (!$resourceDir.StartsWith($rootPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Resource files must be in a subdirectory of the repository: $resourceDir"
    }
    $destinationDir = Join-Path $buildDir $resourceDir.Substring($rootPrefix.Length)
    New-Item -ItemType Directory -Path (Split-Path -Parent $destinationDir) -Force | Out-Null
    Copy-Item -LiteralPath $resourceDir -Destination $destinationDir -Recurse
}
$vendoredDir = Join-Path $buildDir 'third_party'
New-Item -ItemType Directory -Path $vendoredDir -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $projectRoot 'third_party\spdlog') -Destination $vendoredDir -Recurse

$previousPath = $env:PATH
try {
    $env:PATH = "$qtBinDir;$previousPath"
    $buildArguments = @(
        $buildProjectPath, '/t:Build', '/m', '/nologo', '/p:Configuration=Release', '/p:Platform=x64',
        '/p:PlatformToolset=v142', "/p:VCToolsVersion=$toolsetVersion", "/p:QtInstall=$QtDir", "/p:QtMsBuild=$QtMsBuildDir"
    )
    Write-Host "Building Release x64 with Qt $qtVersion and v142..."
    Push-Location -LiteralPath $buildDir
    try {
        Invoke-Native $msbuildPath $buildArguments | Out-Host
    } finally {
        Pop-Location
    }
    $builtExe = Join-Path $binDir 'RemoteReleaseSync.exe'
    Assert-X64Binary $builtExe
    $symbolsPath = Join-Path $runDir 'RemoteReleaseSync.pdb'
    $builtSymbols = Join-Path $binDir 'RemoteReleaseSync.pdb'
    Assert-File $builtSymbols
    Copy-Item -LiteralPath $builtSymbols -Destination $symbolsPath
    $packageExe = Join-Path $stageDir 'RemoteReleaseSync.exe'
    Copy-Item -LiteralPath $builtExe -Destination $packageExe
    # Copy the actual v142 runtime DLLs below instead of bundling an installer that still needs to run.
    Invoke-Native $deployPath @('--release', '--no-compiler-runtime', '--no-translations', '--dir', $stageDir, $packageExe) | Out-Host
} finally {
    $env:PATH = $previousPath
}
Get-ChildItem -LiteralPath $runtimeDir -Filter '*.dll' -File | ForEach-Object {
    Copy-Item -LiteralPath $_.FullName -Destination $stageDir
}
foreach ($name in $sslFiles) {
    Copy-Item -LiteralPath (Join-Path $OpenSslDir $name) -Destination $stageDir
}
foreach ($name in @('LICENSE', 'README.md', 'THIRD-PARTY-NOTICES.md')) {
    Copy-Item -LiteralPath (Join-Path $projectRoot $name) -Destination $stageDir
}
foreach ($name in @('SyncToolCrashReporter.dll', 'crashpad_handler.exe', 'crashpad_wer.dll')) {
    $binary = Join-Path $crashpadBuildDir "Release\$name"
    Assert-X64Binary $binary
    Copy-Item -LiteralPath $binary -Destination $stageDir
}
$fastCopyPackageDir = Join-Path $stageDir 'FastCopy'
& (Join-Path $PSScriptRoot 'build-fastcopy.ps1') -MSBuildPath $msbuildPath -SourceDir $FastCopySourceDir -OutputDir $fastCopyPackageDir
Assert-X64Binary (Join-Path $fastCopyPackageDir 'FastCopy.exe')
Assert-File (Join-Path $fastCopyPackageDir 'FastCopy-3.63-source.zip')

if ($IncludeRclone) {
    Add-Type -AssemblyName System.IO.Compression
    $rclonePackageDir = Join-Path $stageDir 'Rclone'
    & (Join-Path $PSScriptRoot 'build-rclone.ps1') -SourceDir $RcloneSourceDir -GoExe $RcloneGoExe -OutputDir $rclonePackageDir
    Assert-X64Binary (Join-Path $rclonePackageDir 'rclone.exe')
    foreach ($name in @('rclone-1.76.0-source.zip', 'COPYING', 'rclone-dependency-notices.zip', 'build-info.txt')) {
        Assert-File (Join-Path $rclonePackageDir $name)
    }
} else {
    Write-Host 'Skipping bundled Rclone (on-demand download enabled; pass -IncludeRclone to bundle it).'
}

# Build and bundle zero-dependency native C++ memory leak agent & optional precision hook DLL (~550 KB total)
$vcvarsPath = Join-Path $VisualStudioDir 'VC\Auxiliary\Build\vcvars64.bat'
$agentSrc = Join-Path $projectRoot 'agent\RrsMemAgent\RrsMemAgent.cpp'
$hookSrc = Join-Path $projectRoot 'agent\RrsMemHook\RrsMemHook64.cpp'
if ((Test-Path -LiteralPath $vcvarsPath) -and (Test-Path -LiteralPath $agentSrc) -and (Test-Path -LiteralPath $hookSrc)) {
    $agentBuildTmp = Join-Path $buildDir 'agent-obj'
    New-Item -ItemType Directory -Path $agentBuildTmp -Force | Out-Null
    $stagedAgent = Join-Path $stageDir 'RrsMemAgent.exe'
    $stagedHook = Join-Path $stageDir 'RrsMemHook64.dll'
    $hookObj = Join-Path $agentBuildTmp 'RrsMemHook64.obj'
    $agentObj = Join-Path $agentBuildTmp 'RrsMemAgent.obj'
    & cmd.exe /c "`"$vcvarsPath`" -vcvars_ver=$toolsetVersion >nul && cl.exe /nologo /utf-8 /EHsc /O2 /MT /std:c++17 /LD `"$hookSrc`" `"/Fo$hookObj`" `"/Fe$stagedHook`" /link Kernel32.lib Psapi.lib Ole32.lib Advapi32.lib"
    if ($LASTEXITCODE -ne 0) { throw 'Failed to build RrsMemHook64.dll' }
    & cmd.exe /c "`"$vcvarsPath`" -vcvars_ver=$toolsetVersion >nul && cl.exe /nologo /utf-8 /EHsc /O2 /MT /std:c++17 `"$agentSrc`" `"/Fo$agentObj`" `"/Fe$stagedAgent`" /link Kernel32.lib User32.lib Psapi.lib Advapi32.lib"
    if ($LASTEXITCODE -ne 0) { throw 'Failed to build RrsMemAgent.exe' }
    Assert-X64Binary $stagedAgent
    Assert-X64Binary $stagedHook
}

$licensesDir = Join-Path $stageDir 'LICENSES'
New-Item -ItemType Directory -Path $licensesDir | Out-Null
if ($RuntimeNoticesDir) {
    $RuntimeNoticesDir = Resolve-Directory $RuntimeNoticesDir
    Get-ChildItem -LiteralPath $RuntimeNoticesDir | Copy-Item -Destination $licensesDir -Recurse
}
Get-ChildItem -LiteralPath (Join-Path $crashpadBuildDir 'LICENSES') | Copy-Item -Destination $licensesDir
Get-ChildItem -LiteralPath (Join-Path $projectRoot 'third_party\qt-runtime-notices') -File |
    Copy-Item -Destination $licensesDir
Copy-Item -LiteralPath (Join-Path $projectRoot 'third_party\spdlog\LICENSE') -Destination (Join-Path $licensesDir 'spdlog.txt')
Copy-Item -LiteralPath (Join-Path $projectRoot 'third_party\qt-frameless-window\LICENSE') -Destination (Join-Path $licensesDir 'qt-frameless-window.txt')
Copy-Item -LiteralPath (Join-Path $projectRoot 'third_party\spdlog\include\spdlog\fmt\bundled\fmt.license.rst') -Destination (Join-Path $licensesDir 'fmt.license.rst')
if ($RuntimeNoticesDir) {
    $runtimeNotices = Join-Path (Split-Path -Parent $RuntimeNoticesDir) 'THIRD-PARTY-NOTICES.md'
    if (Test-Path -LiteralPath $runtimeNotices -PathType Leaf) {
        Copy-Item -LiteralPath $runtimeNotices -Destination (Join-Path $stageDir 'RUNTIME-NOTICES.md')
    }
}
Write-Host "Private symbols: $symbolsPath"
foreach ($name in @('Qt5Core.dll', 'Qt5Gui.dll', 'Qt5Widgets.dll', 'Qt5Network.dll', 'platforms\qwindows.dll')) {
    Assert-File (Join-Path $stageDir $name)
}
Get-ChildItem -LiteralPath $stageDir -Recurse -File | Where-Object { $_.Extension -in @('.dll', '.exe') } | ForEach-Object {
    Assert-X64Binary $_.FullName
}
if (Get-ChildItem -LiteralPath $stageDir -Recurse -Force -File | Where-Object { $_.Name -ieq 'test.exe' }) {
    throw 'The release package must not contain test.exe. Deploy that component separately.'
}
if (Get-ChildItem -LiteralPath $stageDir -Recurse -File -Filter 'sync_config.json') {
    throw 'The release package must not contain personal sync_config.json files.'
}

$zipPath = Join-Path $runDir "$packageName.zip"
$checksumPath = "$zipPath.sha256"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$uncheckedZipPath = "$zipPath.unchecked"
[System.IO.Compression.ZipFile]::CreateFromDirectory($stageDir, $uncheckedZipPath, [System.IO.Compression.CompressionLevel]::Optimal, $true)
$archive = [System.IO.Compression.ZipFile]::OpenRead($uncheckedZipPath)
try {
    if ($archive.Entries | Where-Object { $_.FullName -imatch '(^|[/\\])test\.exe$' }) {
        throw 'The generated ZIP contains test.exe and cannot be released.'
    }
} finally {
    $archive.Dispose()
}
Move-Item -LiteralPath $uncheckedZipPath -Destination $zipPath
$checksum = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText($checksumPath, "$checksum *$packageName.zip`n", [System.Text.Encoding]::ASCII)
Write-Host "ZIP:    $zipPath"
Write-Host "SHA256: $checksumPath"

$installerPath = Join-Path $runDir $installerName
$installerChecksumPath = "$installerPath.sha256"
Write-Host 'Building installer with Inno Setup...'
Invoke-Native $isccPath @('/Qp', "/DAppVersion=$version", "/DSourceDir=$stageDir", "/DOutputDir=$runDir", $installerScript) | Out-Host
Assert-File $installerPath
$installerChecksum = (Get-FileHash -LiteralPath $installerPath -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText($installerChecksumPath, "$installerChecksum *$installerName`n", [System.Text.Encoding]::ASCII)
Write-Host "Setup:  $installerPath"
Write-Host "SHA256: $installerChecksumPath"

# Also emit lightweight incremental patch zip (< 1 MB) for fast in-place upgrades
$patchName = "$packageName-patch.zip"
$patchStageDir = Join-Path $runDir 'patch-stage'
New-Item -ItemType Directory -Path $patchStageDir -Force | Out-Null
foreach ($patchFile in @('RemoteReleaseSync.exe', 'RrsMemAgent.exe', 'RrsMemHook64.dll', 'LICENSE', 'README.md', 'THIRD-PARTY-NOTICES.md')) {
    $srcFile = Join-Path $stageDir $patchFile
    if (Test-Path -LiteralPath $srcFile -PathType Leaf) {
        Copy-Item -LiteralPath $srcFile -Destination $patchStageDir
    }
}
$patchZipPath = Join-Path $runDir $patchName
$patchChecksumPath = "$patchZipPath.sha256"
[System.IO.Compression.ZipFile]::CreateFromDirectory($patchStageDir, $patchZipPath, [System.IO.Compression.CompressionLevel]::Optimal, $false)
$patchChecksum = (Get-FileHash -LiteralPath $patchZipPath -Algorithm SHA256).Hash.ToLowerInvariant()
[System.IO.File]::WriteAllText($patchChecksumPath, "$patchChecksum *$patchName`n", [System.Text.Encoding]::ASCII)
Write-Host "Patch:  $patchZipPath"
Write-Host "SHA256: $patchChecksumPath"

if ($Upload) {
    # Recheck after the build so edits or a changed remote branch cannot be published under the original commit.
    $status = @(Invoke-Native $gitPath @('-C', $projectRoot, 'status', '--porcelain'))
    $currentCommit = ((Invoke-Native $gitPath @('-C', $projectRoot, 'rev-parse', 'HEAD')) -join '').Trim()
    $remoteCommit = ((Invoke-Native $ghPath @('api', "repos/$repository/commits/master", '--jq', '.sha')) -join '').Trim()
    if ($status.Count -ne 0 -or $currentCommit -ne $commit -or $remoteCommit -ne $commit) {
        throw 'The source or GitHub master changed during packaging. Upload was cancelled; local artifacts are retained.'
    }
    $notesPath = Join-Path $runDir 'release-notes.md'
    $notesText = $manifest.notes + "`n"
    if ($manifest.PSObject.Properties.Name -contains 'sections') {
        foreach ($section in @($manifest.sections)) {
            $notesText += "`n### $($section.title)`n`n"
            foreach ($item in @($section.items)) { $notesText += "- $item`n" }
        }
    }
    $notesText += "`nCommit: $commit`n"
    [System.IO.File]::WriteAllText($notesPath, $notesText, [System.Text.UTF8Encoding]::new($false))
    Write-Host "Creating draft release $tag in $repository..."
    Invoke-Native $ghPath @('release', 'create', $tag, $zipPath, $checksumPath, $installerPath, $installerChecksumPath, $patchZipPath, $patchChecksumPath, '--repo', $repository,
        '--target', $commit, '--title', "RemoteReleaseSync $version", '--notes-file', $notesPath, '--draft') | Out-Host
    $publishedNotes = ((Invoke-Native $ghPath @('release', 'view', $tag, '--repo', $repository, '--json', 'body')) -join "`n") | ConvertFrom-Json
    $lineBreaks = [char[]]@([char]13, [char]10)
    if ($publishedNotes.body -isnot [string] -or
        $publishedNotes.body.Replace("`r`n", "`n").TrimEnd($lineBreaks) -cne $notesText.Replace("`r`n", "`n").TrimEnd($lineBreaks)) {
        throw "Draft release notes differ from the UTF-8 source. Do not publish. Verify $notesPath and repair the draft before continuing."
    }
    Write-Host 'Draft uploaded. Verify the package on a Windows machine without Qt before publishing it on GitHub.'
}
