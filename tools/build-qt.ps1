<#
.SYNOPSIS
    Builds static Qt 6.8.3 x64 (/MT) into toolchains\qt-6.8.3-x64-static.
    Skips building if Qt 6 is already present locally or via MED9_QT_PREFIX, unless -Force is passed.
#>
param(
    [switch]$Force,
    [string]$Prefix
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$QtVersion = "6.8.3"
$LocalPrefix = if ($Prefix) { $Prefix } else { Join-Path $RepoRoot "toolchains\qt-$QtVersion-x64-static" }

if (-not $Force) {
    if ($env:MED9_QT_PREFIX -and (Test-Path (Join-Path $env:MED9_QT_PREFIX "lib\cmake\Qt6\Qt6Config.cmake"))) {
        Write-Host "Static Qt 6 x64 already configured via MED9_QT_PREFIX ($env:MED9_QT_PREFIX)."
        Write-Host "Pass -Force to build a separate copy into $LocalPrefix."
        exit 0
    }
    if (Test-Path (Join-Path $LocalPrefix "lib\cmake\Qt6\Qt6Config.cmake")) {
        Write-Host "Local static Qt $QtVersion x64 already present at $LocalPrefix"
        exit 0
    }
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found. Visual Studio 2022 with C++ x64 tools is required."
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw "Visual Studio 2022 C++ x64 tools not found." }
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars" }

function Find-Ninja {
    $localNinja = Join-Path $RepoRoot "toolchains\bin\ninja.exe"
    if (Test-Path $localNinja) { return $localNinja }
    $cmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $vsNinja = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    if (Test-Path $vsNinja) { return $vsNinja }
    throw "ninja.exe not found. Put ninja.exe on PATH, in toolchains\bin\, or install VS CMake tools."
}

$Ninja = Find-Ninja
$NinjaDir = Split-Path -Parent $Ninja

$WorkDir = Join-Path $RepoRoot "toolchains"
$Downloads = Join-Path $WorkDir "downloads"
$SrcRoot = Join-Path $WorkDir "src"
$BuildDir = Join-Path $WorkDir "qt6-build"
New-Item -ItemType Directory -Force -Path $Downloads, $SrcRoot, $BuildDir | Out-Null

$Tarball = Join-Path $Downloads "qtbase-everywhere-src-$QtVersion.tar.xz"
$Url = "https://download.qt.io/archive/qt/6.8/$QtVersion/submodules/qtbase-everywhere-src-$QtVersion.tar.xz"
if (-not (Test-Path $Tarball)) {
    Write-Host "Downloading Qt $QtVersion qtbase..."
    $TempTarball = "$Tarball.tmp"
    if (Test-Path $TempTarball) { Remove-Item -Force $TempTarball }
    $curl = Get-Command curl.exe -ErrorAction SilentlyContinue
    if ($curl) {
        & $curl.Source -fL --retry 3 --silent --show-error -o $TempTarball $Url
        if ($LASTEXITCODE -ne 0) { throw "curl download failed with exit code $LASTEXITCODE" }
    } else {
        Invoke-WebRequest -Uri $Url -OutFile $TempTarball -UseBasicParsing
    }
    Move-Item -Force $TempTarball $Tarball
}

$QtSrc = Join-Path $SrcRoot "qtbase-everywhere-src-$QtVersion"
if (-not (Test-Path $QtSrc)) {
    Write-Host "Extracting Qt $QtVersion qtbase..."
    & tar -xf $Tarball -C $SrcRoot
    if ($LASTEXITCODE -ne 0) { throw "tar extraction failed" }
}

if ($Force -and (Test-Path $BuildDir)) {
    Remove-Item -Recurse -Force $BuildDir
    New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
}

$QtSrcTrim = ($QtSrc -replace '\\', '/') + '/'
$ConfigureCmd = @"
call "$vcvars"
set "PATH=$NinjaDir;%PATH%"
cd /d "$BuildDir"
call "$QtSrc\configure.bat" -prefix "$LocalPrefix" -opensource -confirm-license -release -static -static-runtime -opengl desktop -no-dbus -no-icu -no-openssl -nomake examples -nomake tests -- -DCMAKE_MAKE_PROGRAM="$Ninja" -DCMAKE_C_COMPILER=cl.exe -DCMAKE_CXX_COMPILER=cl.exe -DCMAKE_C_FLAGS_INIT="/d1trimfile:$QtSrcTrim" -DCMAKE_CXX_FLAGS_INIT="/d1trimfile:$QtSrcTrim"
if errorlevel 1 exit /b 1
cmake --build . --parallel
if errorlevel 1 exit /b 1
cmake --install .
"@

$BatchFile = Join-Path $BuildDir "run-build.cmd"
Set-Content -Path $BatchFile -Value $ConfigureCmd -Encoding Ascii
& cmd.exe /c "`"$BatchFile`""
if ($LASTEXITCODE -ne 0) {
    throw "Static Qt $QtVersion build failed with exit code $LASTEXITCODE"
}
Write-Host "Static Qt $QtVersion x64 installed to $LocalPrefix"
