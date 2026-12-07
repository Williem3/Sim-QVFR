; Sim-QVFR's installer (docs/architecture/mod-manager-plan.md "The installer"): the core-only nightly package as a
; per-user install, no admin. package.ps1 -Nightly -Installer compiles it with Inno Setup 6's ISCC:
;   ISCC /DAppVersion=<version> /DStageDir=<the package's folder> /DOutputDir=<dist> sim-qvfr.iss
; (with -Sign also /DSignSetup=1 /Ssqvfrsign=<signtool command>: the setup and its uninstaller signed).
;
; - Installs exactly the package folder's files (no mods\: the first start's game picker brings the games) into
;   %LOCALAPPDATA%\Programs\Sim-QVFR, with a Start menu shortcut, a desktop one if ticked, and an uninstall entry in
;   Apps (per-user).
; - Optionally copies the settings of an existing portable Sim-QVFR folder (sim-qvfr.ini, profiles\, games\, sessions\), never
;   its program files or mods. /COPYFROM="<folder>" does the same from the command line (silent installs).
; - Updates stay the launcher's own (update_check.h, install.h): the install folder is the user's own, so it can.
; - The uninstaller removes the program, everything an update left (update\, new files), mods\ included; it asks
;   whether to keep the settings and logs (sim-qvfr.ini, profiles\, games\, logs\; kept by default and in a silent
;   uninstall). It never touches another folder (a portable install).

#ifndef AppVersion
  #error Pass /DAppVersion=<version>
#endif
#ifndef StageDir
  #error Pass /DStageDir=<the package's folder>
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif
; The setup's name: sim-qvfr-setup-<SetupVersion>.exe (the release's numbers for a nightly: 2.0.0).
#ifndef SetupVersion
  #define SetupVersion AppVersion
#endif

[Setup]
AppId={{A15D5C86-8B48-4FC6-87CF-4C414F94F710}
AppName=Sim-QVFR
AppVersion={#AppVersion}
AppVerName=Sim-QVFR {#AppVersion}
AppPublisher=Williem3
AppPublisherURL=https://github.com/Williem3/Sim-QVFR
AppSupportURL=https://github.com/Williem3/Sim-QVFR/issues
DefaultDirName={localappdata}\Programs\Sim-QVFR
DefaultGroupName=Sim-QVFR
DisableProgramGroupPage=yes
UsePreviousAppDir=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutputDir}
OutputBaseFilename=sim-qvfr-setup-{#SetupVersion}
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\sim-qvfr-launcher.exe
UninstallDisplayName=Sim-QVFR
SetupIconFile=..\..\src\launcher\res\app.ico
CloseApplications=yes
RestartApplications=no
#ifdef SignSetup
SignTool=sqvfrsign
SignedUninstaller=yes
#endif

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
; The package's files as they are; its sim-qvfr.ini only where there is none yet (a reinstall keeps the user's).
Source: "{#StageDir}\*"; DestDir: "{app}"; Excludes: "\sim-qvfr.ini,\mods\*"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#StageDir}\sim-qvfr.ini"; DestDir: "{app}"; Flags: onlyifdoesntexist uninsneveruninstall

[Icons]
Name: "{autoprograms}\Sim-QVFR"; Filename: "{app}\sim-qvfr-launcher.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\Sim-QVFR"; Filename: "{app}\sim-qvfr-launcher.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\sim-qvfr-launcher.exe"; WorkingDir: "{app}"; Description: "Start Sim-QVFR"; Flags: nowait postinstall skipifsilent

[Code]
var
  CopyPage: TInputOptionWizardPage;
  FolderPage: TInputDirWizardPage;
  KeepUserData: Boolean;

// A portable Sim-QVFR folder: its launcher or its settings file is there.
function IsPortableFolder(const Dir: String): Boolean;
begin
  Result := (Dir <> '') and (FileExists(AddBackslash(Dir) + 'sim-qvfr-launcher.exe') or
                             FileExists(AddBackslash(Dir) + 'sim-qvfr.ini'));
end;

// Every file under From copied to To (folders made as needed).
procedure CopyTree(const From, ToDir: String);
var
  Rec: TFindRec;
begin
  ForceDirectories(ToDir);
  if FindFirst(AddBackslash(From) + '*', Rec) then
  try
    repeat
      if (Rec.Name <> '.') and (Rec.Name <> '..') then
      begin
        if Rec.Attributes and FILE_ATTRIBUTE_DIRECTORY <> 0 then
          CopyTree(AddBackslash(From) + Rec.Name, AddBackslash(ToDir) + Rec.Name)
        else
          FileCopy(AddBackslash(From) + Rec.Name, AddBackslash(ToDir) + Rec.Name, False);
      end;
    until not FindNext(Rec);
  finally
    FindClose(Rec);
  end;
end;

// The settings of a portable folder into the install: sim-qvfr.ini, profiles\, games\ and the session history
// (sessions\). Never program files or mods. The launcher's first start then upgrades a 1.2.x ini (settings_upgrade.h:
// backup, each game's settings moved, what moved shown).
procedure CopySettings(const From: String);
var
  App: String;
begin
  App := ExpandConstant('{app}');
  if FileExists(AddBackslash(From) + 'sim-qvfr.ini') then
    FileCopy(AddBackslash(From) + 'sim-qvfr.ini', AddBackslash(App) + 'sim-qvfr.ini', False);
  if DirExists(AddBackslash(From) + 'profiles') then
    CopyTree(AddBackslash(From) + 'profiles', AddBackslash(App) + 'profiles');
  if DirExists(AddBackslash(From) + 'games') then
    CopyTree(AddBackslash(From) + 'games', AddBackslash(App) + 'games');
  if DirExists(AddBackslash(From) + 'sessions') then
    CopyTree(AddBackslash(From) + 'sessions', AddBackslash(App) + 'sessions');
  Log('Settings copied from ' + From);
end;

procedure InitializeWizard;
begin
  CopyPage := CreateInputOptionPage(wpSelectTasks, 'Settings from a portable Sim-QVFR',
    'Already use Sim-QVFR from a folder of its own?',
    'Sim-QVFR can copy your settings, profiles, each game''s settings and session history from it. Without this the ' +
    'install starts with default settings (the launcher''s Settings can import them later). Its program files and ' +
    'mods are not copied, and the folder itself is left as it is.', False, False);
  CopyPage.Add('Copy settings from an existing portable Sim-QVFR folder');
  FolderPage := CreateInputDirPage(CopyPage.ID, 'Settings from a portable Sim-QVFR',
    'Which folder?', 'Choose the folder with sim-qvfr-launcher.exe or sim-qvfr.ini in it.', False, '');
  FolderPage.Add('');
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := (PageID = FolderPage.ID) and not CopyPage.Values[0];
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if (CurPageID = FolderPage.ID) and not IsPortableFolder(FolderPage.Values[0]) then
  begin
    MsgBox('That folder has no sim-qvfr-launcher.exe or sim-qvfr.ini. Choose the folder your portable Sim-QVFR is in.',
      mbError, MB_OK);
    Result := False;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  From: String;
begin
  if CurStep <> ssPostInstall then
    exit;
  From := ExpandConstant('{param:COPYFROM|}');
  if (From = '') and not WizardSilent and CopyPage.Values[0] then
    From := FolderPage.Values[0];
  if From <> '' then
  begin
    if IsPortableFolder(From) then
      CopySettings(From)
    else
      Log('Not a portable Sim-QVFR folder, nothing copied: ' + From);
  end;
end;

function InitializeUninstall: Boolean;
begin
  Result := True;
  // /KEEPDATA=0 or 1 answers it (scripted uninstalls, tools\installer-check.ps1); else asked, kept by default and in a
  // silent uninstall.
  if ExpandConstant('{param:KEEPDATA|}') <> '' then
  begin
    KeepUserData := ExpandConstant('{param:KEEPDATA|}') <> '0';
    exit;
  end;
  KeepUserData := MsgBox('Keep your Sim-QVFR settings and logs?' + #13#10#13#10 +
    'Yes keeps sim-qvfr.ini, profiles, each game''s settings and the logs in the install folder, for a later install. ' +
    'No removes them too.', mbConfirmation, MB_YESNO or MB_DEFBUTTON1) <> IDNO;
end;

// What the user keeps: their settings and logs.
function IsUserData(const Name: String): Boolean;
begin
  Result := (CompareText(Name, 'sim-qvfr.ini') = 0) or (CompareText(Name, 'profiles') = 0) or
            (CompareText(Name, 'games') = 0) or (CompareText(Name, 'logs') = 0);
end;

// After the files Setup installed are gone: everything else the program or its updates left in the install folder
// (update\, mods\, files a later release added), all but the user's data when kept.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  App: String;
  Rec: TFindRec;
begin
  if CurUninstallStep <> usPostUninstall then
    exit;
  App := ExpandConstant('{app}');
  if not KeepUserData then
  begin
    DelTree(App, True, True, True);
    exit;
  end;
  if FindFirst(AddBackslash(App) + '*', Rec) then
  try
    repeat
      if (Rec.Name <> '.') and (Rec.Name <> '..') and not IsUserData(Rec.Name) then
      begin
        if Rec.Attributes and FILE_ATTRIBUTE_DIRECTORY <> 0 then
          DelTree(AddBackslash(App) + Rec.Name, True, True, True)
        else
          DeleteFile(AddBackslash(App) + Rec.Name);
      end;
    until not FindNext(Rec);
  finally
    FindClose(Rec);
  end;
end;
