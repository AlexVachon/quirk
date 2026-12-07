; QuirkSetup-<version>.exe: the Windows installer (Inno Setup 6), made from
; the Windows release tarball by tools/package_windows_setup.sh.
;
;   iscc /DAppVersion=7.102.0 /DSourceDir=<unpacked tarball> /DOutputDir=<dir>
;        /DLicenseFile=<LICENSE> windows_setup.iss
;
; Per user, no admin: into %USERPROFILE%\.quirk, where install.ps1 puts it
; and `quirk compiler update` updates it. The package is self-contained
; (quirk.exe, runtime.dll and every DLL they load), so installing is copying
; it, putting bin\ on the user PATH, Start-menu entries and an uninstaller.
; Optional: Microsoft's C++ Build Tools with winget, for `quirk -o` (the
; linker and the Windows SDK, which can't be bundled); quirk finds them by
; itself afterwards, in any terminal.
;
; Uninstalling removes what was installed (bin\, packages\, the docs) and
; the PATH entry, and keeps the rest of the folder: auth.json, the cache,
; aliases, the REPL history.

#ifndef AppVersion
  #error Pass /DAppVersion=X.Y.Z
#endif
#ifndef SourceDir
  #error Pass /DSourceDir=<the unpacked quirk-X.Y.Z-windows-x86_64 folder>
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif

[Setup]
AppId={{BCF49992-8779-47CC-A892-2E23ED0E611B}
AppName=Quirk
AppVersion={#AppVersion}
AppVerName=Quirk {#AppVersion}
AppPublisher=Quirk
AppPublisherURL=https://github.com/AlexVachon/quirk
AppSupportURL=https://github.com/AlexVachon/quirk/issues
AppUpdatesURL=https://github.com/AlexVachon/quirk/releases
VersionInfoVersion={#AppVersion}
DefaultDirName={%USERPROFILE}\.quirk
DefaultGroupName=Quirk
DisableProgramGroupPage=yes
UsePreviousAppDir=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17134
ChangesEnvironment=yes
CloseApplications=yes
OutputDir={#OutputDir}
OutputBaseFilename=QuirkSetup-{#AppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName=Quirk {#AppVersion}
UninstallDisplayIcon={app}\bin\quirk.exe
#ifdef LicenseFile
LicenseFile={#LicenseFile}
#endif

[Tasks]
Name: addtopath; Description: "Add Quirk to PATH (the quirk command in every new terminal)"
Name: buildtools; Description: "Also install Microsoft C++ Build Tools, to build executables with quirk -o (about 6 GB from Microsoft; asks for admin)"; Flags: unchecked

[InstallDelete]
; A reinstall / an older version replaced cleanly, as install.ps1 does
; (`libs` is the pre-1.0.8 name of packages).
Type: filesandordirs; Name: "{app}\bin"
Type: filesandordirs; Name: "{app}\packages"
Type: filesandordirs; Name: "{app}\lib"
Type: filesandordirs; Name: "{app}\libs"

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion

[UninstallDelete]
; What `quirk compiler update` put there since: removed with the rest.
Type: filesandordirs; Name: "{app}\bin"
Type: filesandordirs; Name: "{app}\packages"

[Icons]
Name: "{group}\Quirk"; Filename: "{app}\bin\quirk.exe"; WorkingDir: "{%USERPROFILE}"; Comment: "The Quirk REPL"
Name: "{group}\Quirk documentation"; Filename: "https://github.com/AlexVachon/quirk#readme"
Name: "{group}\Uninstall Quirk"; Filename: "{uninstallexe}"

[Run]
Filename: "{code:WingetPath}"; \
    Parameters: "install --id Microsoft.VisualStudio.2022.BuildTools --exact --accept-package-agreements --accept-source-agreements --override ""--passive --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"""; \
    StatusMsg: "Installing the C++ Build Tools (this can take a while)..."; \
    Tasks: buildtools; Check: HaveWinget; Flags: waituntilterminated
Filename: "https://visualstudio.microsoft.com/visual-cpp-build-tools/"; \
    Description: "Download the C++ Build Tools (winget isn't available here)"; \
    Tasks: buildtools; Check: not HaveWinget; Flags: shellexec postinstall skipifsilent
Filename: "https://github.com/AlexVachon/quirk#readme"; Description: "Open the Quirk documentation"; \
    Flags: shellexec postinstall skipifsilent unchecked

[Messages]
FinishedLabel=Quirk is installed. Open a new terminal and run:%n%n    quirk --version

[Code]
const
  EnvKey = 'Environment';

function BinDir(): String;
begin
  Result := ExpandConstant('{app}\bin');
end;

// winget (App Installer): on Windows 10 1809+ and 11, in the user's
// WindowsApps folder.
function WingetPath(Param: String): String;
begin
  Result := ExpandConstant('{localappdata}\Microsoft\WindowsApps\winget.exe');
end;

function HaveWinget(): Boolean;
begin
  Result := FileExists(WingetPath(''));
end;

// The user PATH, its entries compared without case and trailing '\'.
function PathHas(Path, Dir: String): Boolean;
var
  Rest, Entry: String;
  P: Integer;
begin
  Result := False;
  Rest := Path + ';';
  while Rest <> '' do begin
    P := Pos(';', Rest);
    Entry := RemoveBackslashUnlessRoot(Trim(Copy(Rest, 1, P - 1)));
    Rest := Copy(Rest, P + 1, Length(Rest));
    if CompareText(Entry, RemoveBackslashUnlessRoot(Dir)) = 0 then begin
      Result := True;
      Exit;
    end;
  end;
end;

procedure AddToPath();
var
  Path: String;
begin
  if not RegQueryStringValue(HKCU, EnvKey, 'Path', Path) then Path := '';
  if PathHas(Path, BinDir()) then Exit;
  if Path = '' then Path := BinDir() else Path := BinDir() + ';' + Path;
  RegWriteExpandStringValue(HKCU, EnvKey, 'Path', Path);
end;

procedure RemoveFromPath();
var
  Path, Rest, Entry, Kept: String;
  P: Integer;
begin
  if not RegQueryStringValue(HKCU, EnvKey, 'Path', Path) then Exit;
  Kept := '';
  Rest := Path + ';';
  while Rest <> '' do begin
    P := Pos(';', Rest);
    Entry := Copy(Rest, 1, P - 1);
    Rest := Copy(Rest, P + 1, Length(Rest));
    if (Trim(Entry) <> '') and
       (CompareText(RemoveBackslashUnlessRoot(Trim(Entry)), RemoveBackslashUnlessRoot(BinDir())) <> 0) then begin
      if Kept = '' then Kept := Entry else Kept := Kept + ';' + Entry;
    end;
  end;
  if Kept <> Path then RegWriteExpandStringValue(HKCU, EnvKey, 'Path', Kept);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('addtopath') then AddToPath();
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then RemoveFromPath();
end;
