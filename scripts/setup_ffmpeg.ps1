<#
.SYNOPSIS
    Downloads and extracts the FFmpeg Windows x64 LGPL Shared development package
    (headers, MSVC .lib import libraries, and runtime DLLs) into third_party/ffmpeg.
#>
[CmdletBinding()]
param(
    [string]$Version = "8.1",
    [string]$DestDir = "",
    [switch]$UseSystemProxy,
    [switch]$Force
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($DestDir)) {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $DestDir = Join-Path $repoRoot "third_party\ffmpeg"
}

$headerCheck = Join-Path $DestDir "include\libavformat\avformat.h"
$libCheck    = Join-Path $DestDir "lib\avformat.lib"
if (-not $Force -and (Test-Path $headerCheck) -and (Test-Path $libCheck)) {
    Write-Host "[setup_ffmpeg] FFmpeg dev package already present at: $DestDir" -ForegroundColor Green
    exit 0
}

Write-Host "[setup_ffmpeg] Querying BtbN/FFmpeg-Builds latest release..." -ForegroundColor Cyan
$release = Invoke-RestMethod -Uri "https://api.github.com/repos/BtbN/FFmpeg-Builds/releases/latest" -Headers @{ "User-Agent" = "AudioBridge-Setup" }

$pattern = "ffmpeg-n$([regex]::Escape($Version))-latest-win64-lgpl-shared-$([regex]::Escape($Version))\.zip$"
$asset = $release.assets | Where-Object { $_.name -match $pattern } | Select-Object -First 1

if (-not $asset) {
    Write-Host "[setup_ffmpeg] Version $Version not found, falling back to latest LGPL shared release..." -ForegroundColor Yellow
    $asset = $release.assets | Where-Object { $_.name -match 'win64-lgpl-shared.*\.zip$' } | Select-Object -First 1
}

if (-not $asset) {
    throw "Could not find a win64-lgpl-shared zip asset in BtbN/FFmpeg-Builds latest release."
}

$thirdPartyDir = Split-Path -Parent $DestDir
New-Item -ItemType Directory -Force -Path $thirdPartyDir | Out-Null
$zipPath = Join-Path $thirdPartyDir $asset.name
$extractTmp = Join-Path $thirdPartyDir "_ffmpeg_extract_tmp"

Write-Host "[setup_ffmpeg] Downloading $($asset.name) ($([math]::Round($asset.size / 1MB, 1)) MB)..." -ForegroundColor Cyan
if (Test-Path $zipPath) { Remove-Item -Force $zipPath }

$proxyArgs = @()
if ($UseSystemProxy -and -not $env:HTTPS_PROXY -and -not $env:ALL_PROXY) {
    $inet = Get-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Internet Settings' -ErrorAction SilentlyContinue
    if ($inet -and $inet.ProxyEnable -eq 1 -and -not [string]::IsNullOrWhiteSpace($inet.ProxyServer)) {
        $proxyStr = $inet.ProxyServer
        if ($proxyStr -notmatch '://') { $proxyStr = "http://$proxyStr" }
        $proxyArgs = @("--proxy", $proxyStr)
    }
}

$curl = Get-Command curl.exe -ErrorAction SilentlyContinue
if ($curl) {
    & $curl.Source -L --fail --retry 3 --connect-timeout 20 -sS @proxyArgs -o $zipPath $asset.browser_download_url
    if ($LASTEXITCODE -ne 0) {
        throw "curl.exe failed with exit code $LASTEXITCODE"
    }
} else {
    $wc = New-Object System.Net.WebClient
    $wc.DownloadFile($asset.browser_download_url, $zipPath)
}

if (Test-Path $extractTmp) { Remove-Item -Recurse -Force $extractTmp }
if (Test-Path $DestDir)    { Remove-Item -Recurse -Force $DestDir }

Write-Host "[setup_ffmpeg] Extracting archive..." -ForegroundColor Cyan
Expand-Archive -Path $zipPath -DestinationPath $extractTmp -Force

$innerRoot = Get-ChildItem -Path $extractTmp -Directory | Select-Object -First 1
if (-not $innerRoot) {
    throw "Unexpected FFmpeg archive layout (no root directory found)."
}

Move-Item -Path $innerRoot.FullName -Destination $DestDir
Remove-Item -Recurse -Force $extractTmp
Remove-Item -Force $zipPath

if (-not (Test-Path $headerCheck) -or -not (Test-Path $libCheck)) {
    throw "FFmpeg extraction succeeded, but expected headers/libs were not found in $DestDir."
}

Write-Host "[setup_ffmpeg] Ready: $DestDir" -ForegroundColor Green
Get-ChildItem (Join-Path $DestDir "bin\*.dll") | Select-Object Name, Length | Format-Table -AutoSize
