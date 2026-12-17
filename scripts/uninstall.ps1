<#
.SYNOPSIS
    Removes the AudioBridge plugin folder from Adobe's shared MediaCore plug-ins directory.
#>
[CmdletBinding()]
param(
    [string]$MediaCoreDir = "C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore",
    [switch]$Force
)

$ErrorActionPreference = "Stop"

$targetDir = Join-Path $MediaCoreDir "AudioBridge"
if (-not (Test-Path $targetDir)) {
    Write-Host "[uninstall] AudioBridge is not installed at: $targetDir" -ForegroundColor Yellow
    exit 0
}

$runningAdobe = Get-Process -Name "Adobe Premiere Pro", "AfterFX", "Adobe Media Encoder" -ErrorAction SilentlyContinue
if ($runningAdobe -and -not $Force) {
    $names = ($runningAdobe | Select-Object -ExpandProperty ProcessName -Unique) -join ", "
    throw "Adobe host application(s) are currently running ($names). Please close them before uninstalling, or pass -Force."
}

$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
$isAdmin = $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "[uninstall] Requesting Administrator privilege (UAC)..." -ForegroundColor Yellow
    $argList = @(
        "-ExecutionPolicy", "Bypass",
        "-File", "`"$PSCommandPath`"",
        "-MediaCoreDir", "`"$MediaCoreDir`""
    )
    if ($Force) { $argList += "-Force" }
    $proc = Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs -Wait -PassThru
    exit $proc.ExitCode
}

Remove-Item -Recurse -Force -Path $targetDir
Write-Host "[uninstall] Removed: $targetDir" -ForegroundColor Green
