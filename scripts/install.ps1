<#
.SYNOPSIS
    Installs AudioBridge.prm and its isolated FFmpeg LGPL runtime DLLs into
    C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\AudioBridge\
    so Premiere Pro, After Effects, and Adobe Media Encoder load it natively.
#>
[CmdletBinding()]
param(
    [string]$DistDir = "",
    [string]$MediaCoreDir = "C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore",
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($DistDir)) {
    $DistDir = Join-Path $repoRoot "build\dist\AudioBridge"
}

$prmPath = Join-Path $DistDir "AudioBridge.prm"
if (-not (Test-Path $prmPath)) {
    throw "AudioBridge.prm not found at '$prmPath'. Please build the plugin first using scripts\build.ps1 (with Adobe Premiere Pro SDK)."
}

# Warn / abort if Adobe host apps are currently running (DLL files may be locked)
$runningAdobe = Get-Process -Name "Adobe Premiere Pro", "AfterFX", "Adobe Media Encoder" -ErrorAction SilentlyContinue
if ($runningAdobe -and -not $Force) {
    $names = ($runningAdobe | Select-Object -ExpandProperty ProcessName -Unique) -join ", "
    throw "Adobe host application(s) are currently running ($names). Please close them before installing, or pass -Force."
}

# Check Administrator privilege (Program Files requires elevation)
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
$isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "[install] Requesting Administrator privilege (UAC) to write into Program Files..." -ForegroundColor Yellow
    $argList = @(
        "-ExecutionPolicy", "Bypass",
        "-File", "`"$PSCommandPath`"",
        "-DistDir", "`"$DistDir`"",
        "-MediaCoreDir", "`"$MediaCoreDir`""
    )
    if ($Force) { $argList += "-Force" }
    $proc = Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

$targetDir = Join-Path $MediaCoreDir "AudioBridge"
$targetFfmpegDir = Join-Path $targetDir "ffmpeg"

Write-Host "[install] Installing AudioBridge to: $targetDir" -ForegroundColor Cyan
New-Item -ItemType Directory -Force -Path $targetFfmpegDir | Out-Null

Copy-Item -Path $prmPath -Destination $targetDir -Force
$ffmpegDlls = Get-ChildItem -Path (Join-Path $DistDir "ffmpeg\*.dll") -ErrorAction Stop
foreach ($dll in $ffmpegDlls) {
    Copy-Item -Path $dll.FullName -Destination $targetFfmpegDir -Force
}

Write-Host "`n[install] Installation complete!" -ForegroundColor Green
Get-ChildItem -Path $targetDir -Recurse -File | Select-Object FullName, Length | Format-Table -AutoSize
Write-Host "Restart Adobe Premiere Pro / After Effects / Media Encoder to load AudioBridge." -ForegroundColor Cyan
