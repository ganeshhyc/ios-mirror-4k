param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release"
)

$ErrorActionPreference = "Stop"

$vsPaths = @(
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools",
    "C:\Program Files\Microsoft Visual Studio\2022\Community",
    "C:\Program Files\Microsoft Visual Studio\2022\Professional",
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
)
$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $found = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath
    if ($found) { $vsPaths = @($found) + $vsPaths }
}

$cmake = Get-Command cmake -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
$ninja = Get-Command ninja -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
$vcvars = $null

foreach ($vsPath in $vsPaths) {
    if (-not $cmake) {
        $c = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        if (Test-Path $c) { $cmake = $c }
    }
    if (-not $ninja) {
        $n = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
        if (Test-Path $n) { $ninja = $n }
    }
    if (-not $vcvars) {
        $v = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $v) { $vcvars = $v }
    }
}

if (-not $cmake) { throw "CMake not found." }
if (-not $vcvars) { throw "vcvars64.bat not found." }

$srcDir = $PSScriptRoot
$buildDir = Join-Path $srcDir "build"
$outDir = Join-Path $buildDir $Config

# Clear stale generator cache if switching from VS generator to Ninja.
$cacheFile = Join-Path $buildDir "CMakeCache.txt"
if ((Test-Path $cacheFile) -and ($ninja)) {
    $cacheText = Get-Content $cacheFile -Raw
    if ($cacheText -match "CMAKE_GENERATOR:INTERNAL=Visual Studio") {
        Remove-Item -Recurse -Force $buildDir
    }
}

if ($ninja) {
    Write-Host "Building ($Config) with Ninja + MSVC ..." -ForegroundColor Cyan
    $cmdLine = "`"$vcvars`" && `"$cmake`" -S `"$srcDir`" -B `"$buildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Config -DCMAKE_POLICY_DEFAULT_CMP0141=NEW -DCMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded `"-DCMAKE_MAKE_PROGRAM=$ninja`" `"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=$outDir`" && `"$cmake`" --build `"$buildDir`" --parallel"
    cmd.exe /c $cmdLine
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    Write-Host "Building ($Config) with Visual Studio generator ..." -ForegroundColor Cyan
    & $cmake -S $srcDir -B $buildDir -G "Visual Studio 17 2022" -A x64
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $cmake --build $buildDir --config $Config --parallel
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "Done! Binaries are in $outDir\" -ForegroundColor Green
