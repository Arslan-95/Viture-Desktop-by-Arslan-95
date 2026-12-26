; Built by package.ps1 with Inno Setup 6
[Setup]
AppId={{6E1C7B0B-5B0F-4B52-9B1E-A95D0F2C7A95}
AppName=Viture Desktop By Arslan-95
AppVersion=0.1.0 beta
VersionInfoVersion=0.1.0
AppPublisher=Arslan-95
AppPublisherURL=https://github.com/Arslan-95
; Only for this user: no administrator rights, and the app can write its settings next to itself
PrivilegesRequired=lowest
DefaultDirName={localappdata}\Programs\Viture-Desktop-By-Arslan-95
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
OutputDir=dist
OutputBaseFilename=Viture-Desktop-Setup
SetupIconFile=app.ico
UninstallDisplayIcon={app}\Viture-Desktop-By-Arslan-95.exe
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
AppMutex=VitureScreen.Once

[Tasks]
Name: desktopicon; Description: "{cm:CreateDesktopIcon}"

[Files]
Source: "dist\Viture-Desktop-By-Arslan-95\*"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion

[Icons]
Name: "{autoprograms}\Viture Desktop By Arslan-95"; Filename: "{app}\Viture-Desktop-By-Arslan-95.exe"
Name: "{autodesktop}\Viture Desktop By Arslan-95"; Filename: "{app}\Viture-Desktop-By-Arslan-95.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\Viture-Desktop-By-Arslan-95.exe"; Description: "{cm:LaunchProgram,Viture Desktop By Arslan-95}"; Flags: nowait postinstall skipifsilent

[UninstallDelete]
Type: files; Name: "{app}\log.txt"
Type: files; Name: "{app}\motion.csv"
Type: files; Name: "{app}\settings.ini"
