#define MyAppName "TCH iOS Cam"
#define MyAppVersion "1.0.0"
#define MyAppExeName "tch_ios_cam.exe"

[Setup]
AppId={{7F3C2B10-9E4A-4C61-B2D8-54434843414D}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
DefaultDirName={autopf}\TCH iOS Cam
DefaultGroupName={#MyAppName}
AllowNoIcons=yes
OutputBaseFilename=tch_ios_cam-Setup
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
WizardStyle=modern

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#DistDir}\tch_ios_cam.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#DistDir}\TchVirtualCam.ax"; DestDir: "{app}"; Flags: ignoreversion regserver
Source: "{#DistDir}\*.dll"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\{cm:UninstallProgram,{#MyAppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent
