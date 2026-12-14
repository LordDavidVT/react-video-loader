param(
    [string]$ObsInstallDir = "C:\Program Files\obs-studio"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$DepsDir = Join-Path $RepoRoot ".deps"
$DownloadsDir = Join-Path $DepsDir "downloads"
$ToolsDir = Join-Path $DepsDir "tools"
$ObsLibDir = Join-Path $DepsDir "obs-lib"
$ObsGenDir = Join-Path $DepsDir "obs-gen"

New-Item -ItemType Directory -Force -Path $DepsDir, $DownloadsDir, $ToolsDir, $ObsLibDir, $ObsGenDir | Out-Null

Write-Host "=== 1. OBS Studio 33.0.3 Headers ===" -ForegroundColor Cyan
$ObsSrcDir = Join-Path $DepsDir "obs-studio"
if (-not (Test-Path $ObsSrcDir)) {
    git clone --depth 1 --branch 33.0.3 --filter=blob:none --sparse https://github.com/obsproject/obs-studio.git $ObsSrcDir
    git -C $ObsSrcDir sparse-checkout set libobs frontend/api cmake
}

Write-Host "=== 2. Prebuilt obs-deps (FFmpeg + libraries) ===" -ForegroundColor Cyan
$DepsZip = Join-Path $DownloadsDir "windows-deps-2026-10-23-x64.zip"
if (-not (Test-Path $DepsZip)) {
    curl.exe -fSL --retry 3 -o $DepsZip "https://github.com/obsproject/obs-deps/releases/download/2026-10-23/windows-deps-2026-10-23-x64.zip"
}
$ObsDepsDir = Join-Path $DepsDir "obs-deps"
if (-not (Test-Path (Join-Path $ObsDepsDir "include"))) {
    New-Item -ItemType Directory -Force -Path $ObsDepsDir | Out-Null
    tar.exe -xf $DepsZip -C $ObsDepsDir
}

Write-Host "=== 3. Prebuilt Qt6 (6.11.1) ===" -ForegroundColor Cyan
$QtZip = Join-Path $DownloadsDir "windows-deps-qt6-2026-10-23-x64.zip"
if (-not (Test-Path $QtZip)) {
    curl.exe -fSL --retry 3 -o $QtZip "https://github.com/obsproject/obs-deps/releases/download/2026-10-23/windows-deps-qt6-2026-10-23-x64.zip"
}
$QtDir = Join-Path $DepsDir "qt6"
if (-not (Test-Path (Join-Path $QtDir "include"))) {
    New-Item -ItemType Directory -Force -Path $QtDir | Out-Null
    tar.exe -xf $QtZip -C $QtDir
}

Write-Host "=== 4. Download yt-dlp.exe & deno.exe ===" -ForegroundColor Cyan
$YtDlpExe = Join-Path $ToolsDir "yt-dlp.exe"
if (-not (Test-Path $YtDlpExe)) {
    curl.exe -fSL --retry 3 -o $YtDlpExe "https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe"
}
$DenoExe = Join-Path $ToolsDir "deno.exe"
if (-not (Test-Path $DenoExe)) {
    $DenoZip = Join-Path $DownloadsDir "deno-x86_64-pc-windows-msvc.zip"
    if (-not (Test-Path $DenoZip)) {
        curl.exe -fSL --retry 3 -o $DenoZip "https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip"
    }
    tar.exe -xf $DenoZip -C $ToolsDir
}

Write-Host "=== 5. Generate obs.lib & obs-frontend-api.lib from installed OBS ===" -ForegroundColor Cyan
$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$VsPath = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsPath) {
    throw "Visual Studio with C++ build tools not found."
}
$VcToolsDir = Get-ChildItem (Join-Path $VsPath "VC\Tools\MSVC") | Sort-Object Name -Descending | Select-Object -First 1
$Dumpbin = Join-Path $VcToolsDir.FullName "bin\Hostx64\x64\dumpbin.exe"
$LibTool = Join-Path $VcToolsDir.FullName "bin\Hostx64\x64\lib.exe"

function New-ImportLibFromDll {
    param([string]$DllPath, [string]$OutLibPath, [string]$DllName)
    $DefPath = [System.IO.Path]::ChangeExtension($OutLibPath, ".def")
    $exports = & $Dumpbin /exports $DllPath
    $lines = [System.Collections.Generic.List[string]]::new()
    $lines.Add("LIBRARY $DllName")
    $lines.Add("EXPORTS")
    foreach ($line in $exports) {
        if ($line -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') {
            $sym = $Matches[1]
            if ($sym -ne "[NONAME]") {
                $lines.Add("    $sym")
            }
        }
    }
    Set-Content -Path $DefPath -Value $lines -Encoding ASCII
    & $LibTool /nologo /def:$DefPath /out:$OutLibPath /machine:x64
    if ($LASTEXITCODE -ne 0) {
        throw "lib.exe failed for $DllName"
    }
    Write-Host "Generated $OutLibPath ($($lines.Count - 2) exports)"
}

$ObsBinDir = Join-Path $ObsInstallDir "bin\64bit"
New-ImportLibFromDll -DllPath (Join-Path $ObsBinDir "obs.dll") -OutLibPath (Join-Path $ObsLibDir "obs.lib") -DllName "obs.dll"
New-ImportLibFromDll -DllPath (Join-Path $ObsBinDir "obs-frontend-api.dll") -OutLibPath (Join-Path $ObsLibDir "obs-frontend-api.lib") -DllName "obs-frontend-api.dll"

Write-Host "=== 6. Generate obsconfig.h ===" -ForegroundColor Cyan
$ObsConfigIn = Join-Path $ObsSrcDir "cmake\common\obsconfig.h.in"
if (-not (Test-Path $ObsConfigIn)) {
    $ObsConfigIn = Join-Path $ObsSrcDir "libobs\obsconfig.h.in"
}
$ObsConfigOut = Join-Path $ObsGenDir "obsconfig.h"
$obsConfigContent = @"
#pragma once

#ifndef ON
#define ON 1
#endif
#ifndef OFF
#define OFF 0
#endif

#define OBS_VERSION "33.0.3"
#define OBS_VERSION_CANONICAL "33.0.3"
#define OBS_DATA_PATH "../../data"
#define OBS_INSTALL_PREFIX ""
#define OBS_PLUGIN_PATH "../../obs-plugins/64bit"
#define OBS_PLUGIN_DESTINATION "obs-plugins/64bit"
#define OBS_RELATIVE_PREFIX "../../"
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
#define OBS_UNIX_STRUCTURE 0
#define BUILD_CAPTIONS 0
#define HAVE_DBUS 0
#define HAVE_PULSEAUDIO 0
#define USE_XDG 0
#define ENABLE_HEVC 1
"@
Set-Content -Path $ObsConfigOut -Value $obsConfigContent -Encoding ASCII

Write-Host "=== Setup Complete ===" -ForegroundColor Green
