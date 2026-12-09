param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet("asan", "tidy", "release")]
    [string]$Preset
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Find-VsDevCmd {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        throw "vswhere.exe not found. Visual Studio 2022 with C++ x86 tools is required."
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        throw "Visual Studio 2022 with C++ x86/x64 tools not found."
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars32.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars32.bat not found at $vcvars"
    }
    return $vcvars
}

function Import-Vcvars32 {
    $vcvars = Find-VsDevCmd
    $cmd = "`"$vcvars`" >nul && set"
    $lines = & cmd.exe /c $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "vcvars32.bat failed with exit code $LASTEXITCODE"
    }
    foreach ($line in $lines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $name = $line.Substring(0, $eq)
            $val = $line.Substring($eq + 1)
            [Environment]::SetEnvironmentVariable($name, $val, "Process")
        }
    }
}

function Find-Ninja {
    $localNinja = Join-Path $RepoRoot "toolchains\bin\ninja.exe"
    if (Test-Path $localNinja) { return $localNinja }
    $cmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw "ninja.exe not found. Put ninja.exe on PATH or in toolchains\bin\."
}

function Find-QtPrefix {
    $candidates = @()
    if ($env:MED9_QT_PREFIX) { $candidates += $env:MED9_QT_PREFIX }
    $candidates += (Join-Path $RepoRoot "toolchains\qt-5.15.19-x86-static")
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c "lib\cmake\Qt5\Qt5Config.cmake")) {
            return $c
        }
    }
    throw "Static Qt 5.15.19 x86 not found. Run tools\build-qt.ps1 or set MED9_QT_PREFIX."
}

function Invoke-Checked {
    param([string]$Exe, [string[]]$ArgList)
    & $Exe @ArgList
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed (exit $LASTEXITCODE): $Exe $($ArgList -join ' ')"
    }
}

Import-Vcvars32
$Ninja = Find-Ninja

switch ($Preset) {
    "asan" {
        $BuildDir = Join-Path $RepoRoot "build\asan"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "-DMED9_BUILD_UI=OFF",
            "-DMED9_ENABLE_ASAN=ON",
            "-DMED9_BUILD_TESTS=ON"
        )
        Invoke-Checked cmake @("--build", $BuildDir)
        Invoke-Checked ctest @("--test-dir", $BuildDir, "--output-on-failure")
        Write-Host "=== ASan build & tests PASSED ==="
    }

    "tidy" {
        $clangTidy = Get-Command clang-tidy.exe -ErrorAction SilentlyContinue
        if (-not $clangTidy) {
            throw "clang-tidy.exe not found on PATH."
        }
        $QtPrefix = Find-QtPrefix
        $BuildDir = Join-Path $RepoRoot "build\tidy"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
            "-DCMAKE_PREFIX_PATH=$QtPrefix",
            "-DMED9_BUILD_UI=ON",
            "-DMED9_ENABLE_ASAN=OFF",
            "-DMED9_BUILD_TESTS=ON"
        )

        $cppFiles = @()
        $compileFailDir = (Join-Path $RepoRoot "tests\compile_fail") + "\"
        foreach ($root in @("src", "tests")) {
            $dir = Join-Path $RepoRoot $root
            if (Test-Path $dir) {
                $cppFiles += Get-ChildItem -Path $dir -Recurse -Filter "*.cpp" |
                    Where-Object { -not $_.FullName.StartsWith($compileFailDir, [System.StringComparison]::OrdinalIgnoreCase) } |
                    ForEach-Object { $_.FullName }
            }
        }
        if ($cppFiles.Count -eq 0) {
            throw "No .cpp files found under src/ or tests/."
        }

        foreach ($f in $cppFiles) {
            Write-Host "clang-tidy: $f"
            Invoke-Checked $clangTidy.Source @("-p", $BuildDir, $f)
        }
        Write-Host "=== clang-tidy PASSED ($($cppFiles.Count) files) ==="
    }

    "release" {
        $QtPrefix = Find-QtPrefix
        $BuildDir = Join-Path $RepoRoot "build\release"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_PREFIX_PATH=$QtPrefix",
            "-DMED9_BUILD_UI=ON",
            "-DMED9_ENABLE_ASAN=OFF",
            "-DMED9_BUILD_TESTS=OFF"
        )
        Invoke-Checked cmake @("--build", $BuildDir)
        $ExePath = Join-Path $BuildDir "med91-flasher.exe"
        Invoke-Checked py @("-3.13", (Join-Path $RepoRoot "tools\check_binary.py"), "--repo-root", $RepoRoot, $ExePath)
        Write-Host "=== Release build & verification PASSED ==="
    }
}
