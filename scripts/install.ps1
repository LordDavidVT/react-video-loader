param(
    [string]$BuildConfig = "Release",
    [string]$InstallRoot = "C:\ProgramData\obs-studio\plugins\obs-ram-react"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$DllPath = Join-Path $RepoRoot "build\$BuildConfig\obs-ram-react.dll"

if (-not (Test-Path $DllPath)) {
    throw "Built plugin DLL not found at $DllPath. Build first!"
}

$DataDest = Join-Path $InstallRoot "data"
$LocaleDest = Join-Path $DataDest "locale"
$ToolsDest = Join-Path $DataDest "tools"

New-Item -ItemType Directory -Force -Path $InstallRoot, $LocaleDest, $ToolsDest | Out-Null

# Clean up any prior .old files from earlier hot-installs while OBS was running
Get-ChildItem $InstallRoot -Filter "*.old" -ErrorAction SilentlyContinue | ForEach-Object {
    Remove-Item -Force $_.FullName -ErrorAction SilentlyContinue
}

$DestDll = Join-Path $InstallRoot "obs-ram-react.dll"
try {
    Copy-Item -Force $DllPath $DestDll -ErrorAction Stop
} catch {
    # Windows allows renaming an in-use DLL so the next OBS restart loads the new build immediately
    $Stamp = Get-Date -Format "yyyyMMddHHmmss"
    $BackupDll = Join-Path $InstallRoot "obs-ram-react.dll.$Stamp.old"
    Write-Host "obs-ram-react.dll is currently loaded by OBS; staging replacement for next OBS restart..." -ForegroundColor Yellow
    Move-Item -Force $DestDll $BackupDll
    Copy-Item -Force $DllPath $DestDll
}

Copy-Item -Force (Join-Path $RepoRoot "data\locale\en-US.ini") (Join-Path $LocaleDest "en-US.ini")

$YtDlpSrc = Join-Path $RepoRoot ".deps\tools\yt-dlp.exe"
$DenoSrc = Join-Path $RepoRoot ".deps\tools\deno.exe"
if ((Test-Path $YtDlpSrc) -and -not (Test-Path (Join-Path $ToolsDest "yt-dlp.exe"))) {
    Copy-Item -Force $YtDlpSrc (Join-Path $ToolsDest "yt-dlp.exe")
}
if ((Test-Path $DenoSrc) -and -not (Test-Path (Join-Path $ToolsDest "deno.exe"))) {
    Copy-Item -Force $DenoSrc (Join-Path $ToolsDest "deno.exe")
}

Write-Host "Installed obs-ram-react to $InstallRoot" -ForegroundColor Green
Get-ChildItem -Recurse $InstallRoot | Select-Object FullName, Length
