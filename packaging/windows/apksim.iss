; Inno Setup 6 installer script for apksim (Win32 native x64)
; Produces a self-contained Windows x64 installer with bundled Temurin 24 JRE,
; Android 17 (API 37) framework + native runtime DLLs, and zero external dependencies.

#ifndef AppVersion
  #define AppVersion "0.105.0-win32"
#endif
#ifndef StageDir
  #define StageDir "..\..\work\dist-win32"
#endif
#ifndef OutputDir
  #define OutputDir "..\..\work\installer"
#endif

[Setup]
AppId={{8D6B4F7A-9C3E-4F4A-A3B2-6C5E2D8A1B47}
AppName=apksim
AppVersion={#AppVersion}
AppVerName=apksim {#AppVersion} (Win32 x64)
AppPublisher=apksim Win32
AppSupportURL=https://github.com/aglose/apksim
DefaultDirName={localappdata}\Programs\apksim
DefaultGroupName=apksim
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutputDir}
OutputBaseFilename=apksim-{#AppVersion}-x64-setup
Compression=lzma2/normal
SolidCompression=yes
WizardStyle=modern
ChangesEnvironment=yes
LicenseFile={#StageDir}\LICENSE
UninstallDisplayIcon={app}\apksim.exe

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "addtopath"; Description: "Add apksim.exe to user PATH"; GroupDescription: "Integration:"
Name: "apkassoc"; Description: "Add 'Run with apksim' to .apk context menu"; GroupDescription: "Integration:"

[Files]
Source: "{#StageDir}\apksim.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#StageDir}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#StageDir}\NOTICE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#StageDir}\THIRD-PARTY-NOTICES.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#StageDir}\work\*"; DestDir: "{app}\work"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#StageDir}\jre\*"; DestDir: "{app}\jre"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\apksim Command Prompt"; Filename: "{sys}\cmd.exe"; Parameters: "/k ""set PATH={app};%PATH% && apksim.exe --help"""; WorkingDir: "{app}"
Name: "{group}\Uninstall apksim"; Filename: "{uninstallexe}"

[Registry]
; Optional "Run with apksim" Explorer context menu for .apk files (per-user HKCU, no admin needed)
Root: HKCU; Subkey: "Software\Classes\.apk\shell\RunWithApksim"; ValueType: string; ValueName: ""; ValueData: "Run with apksim"; Tasks: apkassoc; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\.apk\shell\RunWithApksim\command"; ValueType: string; ValueName: ""; ValueData: """{app}\apksim.exe"" ""%1"""; Tasks: apkassoc; Flags: uninsdeletekey

[Code]
const
  EnvKey = 'Environment';

procedure AddToUserPath(Dir: String);
var
  OldPath, NewPath: String;
begin
  if not RegQueryStringValue(HKCU, EnvKey, 'Path', OldPath) then
    OldPath := '';
  if Pos(';' + Lowercase(Dir) + ';', ';' + Lowercase(OldPath) + ';') > 0 then
    Exit;
  if OldPath <> '' then
    NewPath := OldPath + ';' + Dir
  else
    NewPath := Dir;
  RegWriteExpandStringValue(HKCU, EnvKey, 'Path', NewPath);
end;

procedure RemoveFromUserPath(Dir: String);
var
  OldPath, LowerOld, LowerDir, Res: String;
  P: Integer;
begin
  if not RegQueryStringValue(HKCU, EnvKey, 'Path', OldPath) then
    Exit;
  LowerOld := ';' + Lowercase(OldPath) + ';';
  LowerDir := ';' + Lowercase(Dir) + ';';
  P := Pos(LowerDir, LowerOld);
  if P = 0 then
    Exit;
  Res := Copy(OldPath, 1, P - 1);
  if (Length(Res) > 0) and (Res[Length(Res)] = ';') then
    Delete(Res, Length(Res), 1);
  if P + Length(Dir) <= Length(OldPath) then
  begin
    if (Res <> '') and (Copy(OldPath, P + Length(Dir), 1) <> ';') then
      Res := Res + ';';
    Res := Res + Copy(OldPath, P + Length(Dir) + 1, MaxInt);
  end;
  RegWriteExpandStringValue(HKCU, EnvKey, 'Path', Res);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('addtopath') then
    AddToUserPath(ExpandConstant('{app}'));
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    RemoveFromUserPath(ExpandConstant('{app}'));
end;
