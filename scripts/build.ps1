<#
.SYNOPSIS
    Builds AudioBridge (AudioCore, AudioCoreTests, and AudioBridge.prm if Adobe Premiere Pro SDK is present).
    Automatically locates Visual Studio Build Tools (MSVC, CMake, Ninja), FFmpeg, and Premiere Pro SDK.
#>
[CmdletBinding()]
param(
    [ValidateSet("Release", "Debug", "RelWithDebInfo")]
    [string]$Config = "Release",
    [string]$PremiereSdkRoot = "",
    [string]$FfmpegRoot = "",
    [switch]$SkipTests,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $repoRoot "build"

# 1. Ensure FFmpeg dev libs exist
if ([string]::IsNullOrWhiteSpace($FfmpegRoot)) {
    $FfmpegRoot = Join-Path $repoRoot "third_party\ffmpeg"
}
if (-not (Test-Path (Join-Path $FfmpegRoot "include\libavformat\avformat.h"))) {
    Write-Host "[build] FFmpeg dev libraries not found; running setup_ffmpeg.ps1..." -ForegroundColor Yellow
    & (Join-Path $PSScriptRoot "setup_ffmpeg.ps1") -DestDir $FfmpegRoot
    if ($LASTEXITCODE -ne 0) { throw "setup_ffmpeg.ps1 failed." }
}

# 2. Locate Visual Studio x64 toolchain via vswhere
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found. Please install Visual Studio or Visual Studio Build Tools with C++ Desktop workload."
}
$vsInstall = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ([string]::IsNullOrWhiteSpace($vsInstall)) {
    throw "No Visual Studio installation with MSVC x64 C++ tools was found."
}
Write-Host "[build] Visual Studio: $vsInstall" -ForegroundColor Cyan

$vcvars = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) {
    throw "vcvars64.bat not found at $vcvars"
}

# Find CMake & Ninja (prefer PATH, fallback to VS bundled)
$cmakeExe = (Get-Command cmake.exe -ErrorAction SilentlyContinue).Source
if (-not $cmakeExe) {
    $cmakeExe = Join-Path $vsInstall "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
}
if (-not (Test-Path $cmakeExe)) {
    throw "cmake.exe not found in PATH or Visual Studio."
}

$ninjaExe = (Get-Command ninja.exe -ErrorAction SilentlyContinue).Source
if (-not $ninjaExe) {
    $ninjaExe = Join-Path $vsInstall "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
}
$useNinja = (Test-Path $ninjaExe)

if ($Clean -and (Test-Path $buildDir)) {
    Write-Host "[build] Cleaning $buildDir..." -ForegroundColor Yellow
    Remove-Item -Recurse -Force $buildDir
}

# 3. Resolve optional Premiere Pro SDK
if ([string]::IsNullOrWhiteSpace($PremiereSdkRoot)) {
    if (-not [string]::IsNullOrWhiteSpace($env:PREMIERE_SDK_ROOT)) {
        $PremiereSdkRoot = $env:PREMIERE_SDK_ROOT
    } elseif (Test-Path (Join-Path $repoRoot "third_party\PremiereSDK")) {
        $PremiereSdkRoot = Join-Path $repoRoot "third_party\PremiereSDK"
    } else {
        $sdkCand = Get-ChildItem (Join-Path $repoRoot "third_party") -Directory -Filter "*Premiere*SDK*" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($sdkCand) {
            $PremiereSdkRoot = $sdkCand.FullName
        }
    }
}

# 4. Run CMake configure & build inside MSVC x64 Developer environment via temp cmd script
$cmakeArgs = @(
    "-S", "`"$repoRoot`"",
    "-B", "`"$buildDir`"",
    "-DFFMPEG_ROOT=`"$FfmpegRoot`"",
    "-DCMAKE_BUILD_TYPE=$Config"
)
if ($useNinja) {
    $cmakeArgs += @("-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=`"$ninjaExe`"")
}
if (-not [string]::IsNullOrWhiteSpace($PremiereSdkRoot)) {
    $cmakeArgs += @("-DPREMIERE_SDK_ROOT=`"$PremiereSdkRoot`"")
}

$cmdLines = @(
    "@echo off",
    "chcp 65001 >nul",
    "call `"$vcvars`" >nul",
    "if errorlevel 1 exit /b 1",
    "`"$cmakeExe`" $($cmakeArgs -join ' ')",
    "if errorlevel 1 exit /b 1",
    "`"$cmakeExe`" --build `"$buildDir`" --config $Config --parallel",
    "if errorlevel 1 exit /b 1"
)

$tmpBat = Join-Path $env:TEMP "audiobridge_build_$PID.cmd"
try {
    [System.IO.File]::WriteAllLines($tmpBat, $cmdLines, (New-Object System.Text.UTF8Encoding($false)))
    & cmd.exe /c "`"$tmpBat`""
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed with exit code $LASTEXITCODE"
    }
} finally {
    if (Test-Path $tmpBat) { Remove-Item -Force $tmpBat }
}

# 5. Summary & optional test run
$testExe = Join-Path $buildDir "AudioCoreTests.exe"
if (-not (Test-Path $testExe)) {
    $testExe = Join-Path $buildDir "$Config\AudioCoreTests.exe"
}
if (-not $SkipTests -and (Test-Path $testExe)) {
    Write-Host "`n[build] Running AudioCoreTests..." -ForegroundColor Cyan
    & $testExe
    if ($LASTEXITCODE -ne 0) {
        throw "AudioCoreTests failed with exit code $LASTEXITCODE"
    }
}

$distPrm = Join-Path $buildDir "dist\AudioBridge\AudioBridge.prm"
if (Test-Path $distPrm) {
    Write-Host "`n[build] SUCCESS! Native MediaCore plugin staged at:" -ForegroundColor Green
    Write-Host "  $distPrm" -ForegroundColor Green
    Write-Host "  Run scripts\install.ps1 to deploy to Adobe Premiere Pro / After Effects / Media Encoder." -ForegroundColor Cyan
} else {
    Write-Host "`n[build] AudioCore + AudioCoreTests built successfully." -ForegroundColor Green
    Write-Host "  Note: AudioBridge.prm was skipped because Adobe Premiere Pro C++ SDK was not found." -ForegroundColor Yellow
    Write-Host "  Extract the official Premiere Pro SDK into third_party\PremiereSDK and re-run scripts\build.ps1." -ForegroundColor Yellow
}
