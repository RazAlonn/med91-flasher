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
        throw "vswhere.exe not found. Visual Studio 2022 with C++ x64 tools is required."
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        throw "Visual Studio 2022 with C++ x64 tools not found."
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at $vcvars"
    }
    return $vcvars
}

function Import-Vcvars64 {
    $vcvars = Find-VsDevCmd
    $cmd = "`"$vcvars`" >nul && set"
    $lines = & cmd.exe /c $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "vcvars64.bat failed with exit code $LASTEXITCODE"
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
    if ($env:VSINSTALLDIR) {
        $vsNinja = Join-Path $env:VSINSTALLDIR "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
        if (Test-Path $vsNinja) { return $vsNinja }
    }
    throw "ninja.exe not found. Put ninja.exe on PATH, in toolchains\bin\, or install VS CMake tools."
}

function Find-ClangTidy {
    $cmd = Get-Command clang-tidy.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $candidates = @()
    if ($env:VSINSTALLDIR) {
        $candidates += Join-Path $env:VSINSTALLDIR "VC\Tools\Llvm\x64\bin\clang-tidy.exe"
        $candidates += Join-Path $env:VSINSTALLDIR "VC\Tools\Llvm\bin\clang-tidy.exe"
    }
    $candidates += "${env:ProgramFiles}\LLVM\bin\clang-tidy.exe"
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    throw "clang-tidy.exe not found on PATH, Visual Studio LLVM, or Program Files\LLVM."
}

function Find-Python {
    $py = Get-Command py.exe -ErrorAction SilentlyContinue
    if ($py) { return @{ Exe = $py.Source; Args = @("-3") } }
    foreach ($name in @("python3.exe", "python.exe")) {
        $cmd = Get-Command $name -ErrorAction SilentlyContinue
        if ($cmd) { return @{ Exe = $cmd.Source; Args = @() } }
    }
    throw "Python 3 not found on PATH."
}

function Find-QtPrefix {
    $candidates = @()
    if ($env:MED9_QT_PREFIX) { $candidates += $env:MED9_QT_PREFIX }
    $candidates += (Join-Path $RepoRoot "toolchains\qt-6.8.3-x64-static")
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c "lib\cmake\Qt6\Qt6Config.cmake")) {
            return $c
        }
    }
    throw "Static Qt 6 x64 not found. Run tools\build-qt.ps1 or set MED9_QT_PREFIX."
}

function Invoke-Checked {
    param([string]$Exe, [string[]]$ArgList)
    & $Exe @ArgList
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed (exit $LASTEXITCODE): $Exe $($ArgList -join ' ')"
    }
}

Import-Vcvars64
$Ninja = Find-Ninja

switch ($Preset) {
    "asan" {
        $BuildDir = Join-Path $RepoRoot "build\asan"
        $MsvcAsanLib = if ($env:VCToolsInstallDir) {
            Join-Path $env:VCToolsInstallDir "lib\x64\clang_rt.asan_dynamic_runtime_thunk-x86_64.lib"
        } else {
            ""
        }
        $CompilerArgs = @()
        if ($MsvcAsanLib -and (Test-Path $MsvcAsanLib)) {
            $ExpectedCompiler = "cl.exe"
        } else {
            $clangxx = Get-Command clang++.exe -ErrorAction SilentlyContinue
            if (-not $clangxx) {
                throw "MSVC x64 AddressSanitizer libraries not found and clang++.exe is not on PATH. Install the Visual Studio C++ AddressSanitizer component."
            }
            Write-Host "Note: MSVC x64 ASan library not installed; using $($clangxx.Source) for x64 ASan+UBSan."
            $CompilerArgs += "-DCMAKE_CXX_COMPILER=$($clangxx.Source)"
            $ExpectedCompiler = "clang++.exe"
        }

        $CachePath = Join-Path $BuildDir "CMakeCache.txt"
        if (Test-Path $CachePath) {
            $CacheText = Get-Content -Raw $CachePath
            if ($CacheText -notmatch [regex]::Escape($ExpectedCompiler)) {
                Remove-Item -Recurse -Force $BuildDir
            }
        }

        Invoke-Checked cmake (@(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "-DMED9_BUILD_UI=OFF",
            "-DMED9_ENABLE_ASAN=ON",
            "-DMED9_BUILD_TESTS=ON"
        ) + $CompilerArgs)
        Invoke-Checked cmake @("--build", $BuildDir)
        Invoke-Checked ctest @("--test-dir", $BuildDir, "--output-on-failure")
        Write-Host "=== ASan build & tests PASSED ==="
    }

    "tidy" {
        $clangTidy = Find-ClangTidy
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
            Invoke-Checked $clangTidy @("-p", $BuildDir, "--extra-arg=--target=x86_64-pc-windows-msvc", $f)
        }
        Write-Host "=== clang-tidy PASSED ($($cppFiles.Count) files) ==="
    }

    "release" {
        $QtPrefix = Find-QtPrefix
        $Python = Find-Python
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
        $checkArgs = @() + $Python.Args + @(
            (Join-Path $RepoRoot "tools\check_binary.py"),
            "--repo-root", $RepoRoot,
            $ExePath
        )
        Invoke-Checked $Python.Exe $checkArgs
        Write-Host "=== Release build & verification PASSED ==="
    }
}
