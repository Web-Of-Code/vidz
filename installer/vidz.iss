; Installs Vidz for the current user, which needs no administrator rights.
#define AppVersion "1.0.0"

[Setup]
AppId={{6F0C3A52-8E5B-4D0B-9B1E-2E7C4C1D7A10}
AppName=Vidz
AppVersion={#AppVersion}
AppPublisher=Vidz
DefaultDirName={autopf}\Vidz
DefaultGroupName=Vidz
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir=..\dist
OutputBaseFilename=Vidz-Setup-{#AppVersion}
SetupIconFile=..\assets\vidz.ico
UninstallDisplayIcon={app}\vidz.exe
UninstallDisplayName=Vidz
Compression=lzma2/max
SolidCompression=yes
ChangesAssociations=yes
WizardStyle=modern

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "french"; MessagesFile: "compiler:Languages\French.isl"
Name: "spanish"; MessagesFile: "compiler:Languages\Spanish.isl"

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"

[Files]
Source: "..\build\stage\*"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion

[Icons]
Name: "{group}\Vidz"; Filename: "{app}\vidz.exe"
Name: "{group}\Uninstall Vidz"; Filename: "{uninstallexe}"
Name: "{userdesktop}\Vidz"; Filename: "{app}\vidz.exe"; Tasks: desktopicon

[Registry]
; Double-clicking a project opens it in Vidz.
Root: HKA; Subkey: "Software\Classes\.vidz"; ValueType: string; ValueName: ""; ValueData: "Vidz.Project"; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\Classes\Vidz.Project"; ValueType: string; ValueName: ""; ValueData: "Vidz project"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\Vidz.Project\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\vidz.exe,0"
Root: HKA; Subkey: "Software\Classes\Vidz.Project\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\vidz.exe"" ""%1"""

[Run]
Filename: "{app}\vidz.exe"; Description: "Open Vidz now"; Flags: nowait postinstall skipifsilent
