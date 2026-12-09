<#
.SYNOPSIS
    Builds static Qt 5.15.19 x86 (/MT) into toolchains\qt-5.15.19-x86-static.
    Skips building if Qt is already present locally or via MED9_QT_PREFIX, unless -Force is passed.
#>
param(
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$LocalPrefix = Join-Path $RepoRoot "toolchains\qt-5.15.19-x86-static"

if (-not $Force) {
    if ($env:MED9_QT_PREFIX -and (Test-Path (Join-Path $env:MED9_QT_PREFIX "lib\cmake\Qt5\Qt5Config.cmake"))) {
        Write-Host "Static Qt 5.15.19 x86 already configured via MED9_QT_PREFIX ($env:MED9_QT_PREFIX)."
        Write-Host "Pass -Force to build a separate copy into $LocalPrefix."
        exit 0
    }
    if (Test-Path (Join-Path $LocalPrefix "lib\cmake\Qt5\Qt5Config.cmake")) {
        Write-Host "Local static Qt 5.15.19 x86 already present at $LocalPrefix"
        exit 0
    }
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw "Visual Studio 2022 C++ x86 tools not found." }
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars32.bat"

$WorkDir = Join-Path $RepoRoot "toolchains"
$Downloads = Join-Path $WorkDir "downloads"
$SrcRoot = Join-Path $WorkDir "src"
$BuildDir = Join-Path $WorkDir "qt-build"
New-Item -ItemType Directory -Force -Path $Downloads, $SrcRoot, $BuildDir | Out-Null

$Tarball = Join-Path $Downloads "qtbase-everywhere-opensource-src-5.15.19.tar.xz"
$Url = "https://download.qt.io/archive/qt/5.15/5.15.19/submodules/qtbase-everywhere-opensource-src-5.15.19.tar.xz"
if (-not (Test-Path $Tarball)) {
    Write-Host "Downloading Qt 5.15.19 qtbase..."
    Invoke-WebRequest -Uri $Url -OutFile $Tarball
}

$QtSrc = Join-Path $SrcRoot "qtbase-everywhere-src-5.15.19"
if (-not (Test-Path $QtSrc)) {
    Write-Host "Extracting Qt 5.15.19 qtbase..."
    & tar -xf $Tarball -C $SrcRoot
    if ($LASTEXITCODE -ne 0) { throw "tar extraction failed" }
}

$ConfigureCmd = @"
call "$vcvars"
cd /d "$BuildDir"
call "$QtSrc\configure.bat" -prefix "$LocalPrefix" -opensource -confirm-license -release -static -static-runtime -platform win32-msvc -opengl desktop -no-dbus -no-icu -no-openssl -no-qml-debug -nomake examples -nomake tests -skip qt3d -skip qtwebengine
if errorlevel 1 exit /b 1
nmake
if errorlevel 1 exit /b 1
nmake install
"@

$BatchFile = Join-Path $BuildDir "run-build.cmd"
Set-Content -Path $BatchFile -Value $ConfigureCmd -Encoding Ascii
& cmd.exe /c "`"$BatchFile`""
if ($LASTEXITCODE -ne 0) {
    throw "Static Qt build failed with exit code $LASTEXITCODE"
}
Write-Host "Static Qt 5.15.19 x86 installed to $LocalPrefix"
