#define MyAppName "React Video Loader"
#ifndef MyAppVersion
  #define MyAppVersion "0.1.0-alpha"
#endif
#define MyAppPublisher "LordDavidVT"
#define MyPluginDir "{commonappdata}\obs-studio\plugins\obs-ram-react"

[Setup]
AppId={{8E9A71B2-5E1B-4C94-9D08-6F2417E2A9B1}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={#MyPluginDir}
DisableDirPage=yes
DisableProgramGroupPage=yes
LicenseFile=..\..\LICENSE
OutputDir=..\..\dist
OutputBaseFilename=ReactVideoLoader-{#MyAppVersion}-Windows-Installer
Compression=lzma2/fast
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Files]
Source: "..\..\stage\windows\obs-ram-react.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\stage\windows\data\locale\en-US.ini"; DestDir: "{app}\data\locale"; Flags: ignoreversion
Source: "..\..\stage\windows\data\tools\yt-dlp.exe"; DestDir: "{app}\data\tools"; Flags: ignoreversion
Source: "..\..\stage\windows\data\tools\deno.exe"; DestDir: "{app}\data\tools"; Flags: ignoreversion

[UninstallDelete]
Type: filesandordirs; Name: "{app}\data\tools"
Type: files; Name: "{app}\obs-ram-react.dll.*.old"

[Messages]
FinishedLabel=React Video Loader has been installed for OBS Studio!%n%nRestart OBS Studio, then open Docks -> React Video Loader or add a "React Video Loader" source to any scene.
