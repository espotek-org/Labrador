; Inno Setup script for the EspoTek Labrador Windows installer.
;
; FOSS replacement for the old Advanced Installer (.aip) pipeline. Produces a
; single self-contained "Labrador-for-Windows.exe" that installs the app (a
; fully static exe: MinGW runtime + libusb baked in; the x64 or x86 build
; matching the host - the Qt app always shipped 32-bit, so 32-bit Windows
; stays supported), the headless labrador-cli.exe beside it (same arch
; choice; see Unified_App/cli/README.md), its bundled assets + firmware hex,
; and the three unpacked USB driver packages, which it installs silently
; during setup.
;
; Built in CI with:
;   ISCC.exe /DMyAppVersion=... /DStagingDir=... /DOutputDir=... labrador.iss
; The staging dir must contain: labrador64.exe, labrador32.exe,
; labrador-cli64.exe, labrador-cli32.exe, assets\, driver\<package>\
; (unpacked dpinst packages)

#ifndef MyAppVersion
  #define MyAppVersion "2.0.0"
#endif
#ifndef StagingDir
  #define StagingDir "staging"
#endif
#ifndef OutputDir
  #define OutputDir "installer"
#endif

#define MyAppName "EspoTek Labrador"
; Earlier names used before dropping "Unified App" and "(Beta)" (see UsePreviousGroup & [InstallDelete]).
#define MyAppOldUnifiedName "EspoTek Labrador Unified App"
#define MyAppBetaName "EspoTek Labrador Unified App (Beta)"
#define MyAppPublisher "EspoTek"
#define MyAppURL "https://espotek.com"
#define MyAppExeName "labrador.exe"

[Setup]
; A stable, unified-app-specific AppId (distinct from the Qt app's GUID) so the
; two never collide in Add/Remove Programs.
AppId={{7F3B2C10-9E4D-4A6B-B1E2-4C7A9D0F5E31}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
DefaultDirName={autopf}\EspoTek Labrador
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
; Upgrading a beta install moves its Start menu folder to the new name;
; [InstallDelete] removes the old folder and desktop shortcut.
UsePreviousGroup=no
UninstallDisplayIcon={app}\{#MyAppExeName}
OutputDir={#OutputDir}
OutputBaseFilename=Labrador-for-Windows
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
SetupIconFile=appicon.ico
; x64-capable hosts (including ARM64 via emulation) install in 64-bit mode
; and get the x64 exe; 32-bit x86 hosts install the x86 exe.
ArchitecturesInstallIn64BitMode=x64compatible

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[InstallDelete]
; Earlier installers shipped the MinGW runtime + libusb as DLLs next to the
; exe; the exe is fully static now, so clear them out on upgrade.
Type: files; Name: "{app}\*.dll"
; Earlier installers' shortcuts, which carried "Unified App" or "(Beta)" in their names.
Type: filesandordirs; Name: "{autoprograms}\{#MyAppOldUnifiedName}"
Type: files; Name: "{autodesktop}\{#MyAppOldUnifiedName}.lnk"
Type: filesandordirs; Name: "{autoprograms}\{#MyAppBetaName}"
Type: files; Name: "{autodesktop}\{#MyAppBetaName}.lnk"

[Files]
Source: "{#StagingDir}\assets\*"; DestDir: "{app}\assets"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#StagingDir}\driver\*"; DestDir: "{app}\driver"; Flags: ignoreversion recursesubdirs createallsubdirs
; The firmware flasher reaches the bootloader through libusb0.dll
; (libdfuprog/win32), loaded by full path from System32, where
; dfu-programmer.exe has always found it.  When Windows sets the bootloader up
; with its driver package it copies libusb0.sys into System32\drivers, but in
; the QA tester's Windows 11 VM it did not copy libusb0.dll, so Setup puts it
; there.  Setup keeps a newer copy, replaces an older one that is in use at
; the next restart, and the uninstaller leaves it, since other libusb-win32
; devices may be using it.
Source: "{#StagingDir}\driver\Bootloader_Install\amd64\libusb0.dll"; DestDir: "{sys}"; Flags: uninsneveruninstall restartreplace; Check: IsX64OS
Source: "{#StagingDir}\driver\Bootloader_Install\x86\libusb0_x86.dll"; DestDir: "{sys}"; DestName: "libusb0.dll"; Flags: uninsneveruninstall restartreplace; Check: not Is64BitInstallMode
; labrador-cli.exe is the headless CLI (console app), run from a terminal as
; "{app}\labrador-cli.exe"; it shares {app}\assets\firmware with the GUI for
; update-firmware.  Each arch's pair sits in its own solid block so a 64-bit
; host never decompresses the 32-bit exes (and vice versa).
; labrador.exe comes last of all: an update that fails partway through the files
; then leaves the installed version, which runs with newer assets beside it.
Source: "{#StagingDir}\labrador-cli64.exe"; DestDir: "{app}"; DestName: "labrador-cli.exe"; Flags: ignoreversion solidbreak; Check: Is64BitInstallMode
Source: "{#StagingDir}\labrador64.exe"; DestDir: "{app}"; DestName: "labrador.exe"; Flags: ignoreversion; Check: Is64BitInstallMode
Source: "{#StagingDir}\labrador-cli32.exe"; DestDir: "{app}"; DestName: "labrador-cli.exe"; Flags: ignoreversion solidbreak; Check: not Is64BitInstallMode
Source: "{#StagingDir}\labrador32.exe"; DestDir: "{app}"; DestName: "labrador.exe"; Flags: ignoreversion; Check: not Is64BitInstallMode
; The same two files for PrepareToInstall, stored once.
Source: "{#StagingDir}\labrador64.exe"; Flags: dontcopy
Source: "{#StagingDir}\labrador32.exe"; Flags: dontcopy

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
; USB drivers, installed silently while Setup runs (Setup is elevated, so no
; extra prompts).  The staging step unpacks the three driver packages the Qt
; installer's prerequisites installed, so existing installs keep the drivers
; they already have (nothing moves to WinUSB):
;   Driver_Install      libusbK      running board          03EB:BA94
;   Bootloader_Install  libusb-win32 DFU bootloader         03EB:2FE4 (firmware updates, #450)
;   Gobindar_Install    libusbK      misconfigured board    03EB:A000 (recovery dialog)
; Each package: dpscat.exe self-signs the .cat and trusts the certificate,
; then dpinst pre-stages the package (/SW no wizard, /SA no Add/Remove entry).
; The board may be plugged in or not; Windows binds the driver on enumeration.
Filename: "{app}\driver\Driver_Install\dpscat.exe"; WorkingDir: "{app}\driver\Driver_Install"; StatusMsg: "Installing USB driver: Labrador board..."; Flags: runhidden waituntilterminated
Filename: "{app}\driver\Driver_Install\dpinst64.exe"; Parameters: "/SW /SA"; WorkingDir: "{app}\driver\Driver_Install"; StatusMsg: "Installing USB driver: Labrador board..."; Flags: runhidden waituntilterminated; Check: Is64BitInstallMode
Filename: "{app}\driver\Driver_Install\dpinst32.exe"; Parameters: "/SW /SA"; WorkingDir: "{app}\driver\Driver_Install"; StatusMsg: "Installing USB driver: Labrador board..."; Flags: runhidden waituntilterminated; Check: not Is64BitInstallMode
Filename: "{app}\driver\Bootloader_Install\dpscat.exe"; WorkingDir: "{app}\driver\Bootloader_Install"; StatusMsg: "Installing USB driver: firmware update (bootloader)..."; Flags: runhidden waituntilterminated
Filename: "{app}\driver\Bootloader_Install\dpinst64.exe"; Parameters: "/SW /SA"; WorkingDir: "{app}\driver\Bootloader_Install"; StatusMsg: "Installing USB driver: firmware update (bootloader)..."; Flags: runhidden waituntilterminated; Check: Is64BitInstallMode
Filename: "{app}\driver\Bootloader_Install\dpinst32.exe"; Parameters: "/SW /SA"; WorkingDir: "{app}\driver\Bootloader_Install"; StatusMsg: "Installing USB driver: firmware update (bootloader)..."; Flags: runhidden waituntilterminated; Check: not Is64BitInstallMode
Filename: "{app}\driver\Gobindar_Install\dpscat.exe"; WorkingDir: "{app}\driver\Gobindar_Install"; StatusMsg: "Installing USB driver: board recovery..."; Flags: runhidden waituntilterminated
Filename: "{app}\driver\Gobindar_Install\dpinst64.exe"; Parameters: "/SW /SA"; WorkingDir: "{app}\driver\Gobindar_Install"; StatusMsg: "Installing USB driver: board recovery..."; Flags: runhidden waituntilterminated; Check: Is64BitInstallMode
Filename: "{app}\driver\Gobindar_Install\dpinst32.exe"; Parameters: "/SW /SA"; WorkingDir: "{app}\driver\Gobindar_Install"; StatusMsg: "Installing USB driver: board recovery..."; Flags: runhidden waituntilterminated; Check: not Is64BitInstallMode
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#MyAppName}}"; Flags: postinstall skipifsilent nowait

[Code]
{ The app's updater (src/update/Install.cpp) runs Setup with two parameters, which
  every later Setup must keep:
    /Updating=<pid>   the running app that this Setup updates
    /TriedOut=<file>  created once the new version ran: the app then quits
  Before anything is replaced, the new version is unpacked to a temporary folder and
  has to draw there.  If it can't, Setup stops with exit code 7 and the app, still
  open, carries on.  Otherwise Setup waits until the app has quit by itself: it may
  first have to finish writing the board's firmware. }
function OpenProcess(Access: DWORD; Inherit: BOOL; Pid: DWORD): THandle;
  external 'OpenProcess@kernel32.dll stdcall';
function WaitForSingleObject(Handle: THandle; Milliseconds: DWORD): DWORD;
  external 'WaitForSingleObject@kernel32.dll stdcall';
function CloseHandle(Handle: THandle): BOOL;
  external 'CloseHandle@kernel32.dll stdcall';

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Pid, ExitCode: Integer;
  Name, Folder: String;
  App: THandle;
begin
  Result := '';
  Pid := StrToInt(ExpandConstant('{param:Updating|0}'));
  if Pid = 0 then
    Exit;

  if Is64BitInstallMode then
    Name := 'labrador64.exe'
  else
    Name := 'labrador32.exe';
  ExtractTemporaryFile(Name);
  // These land in a folder that is really called "{app}". The exe joins them there,
  // because the app looks for its assets beside itself.
  ExtractTemporaryFiles('{app}\assets\*');
  Folder := ExpandConstant('{tmp}\') + '{app}\';
  if not RenameFile(ExpandConstant('{tmp}\') + Name, Folder + Name) then
    RaiseException('could not move ' + Name);
  if not Exec(Folder + Name, '--try-start', Folder, SW_HIDE, ewWaitUntilTerminated, ExitCode) or (ExitCode <> 0) then
  begin
    Result := Format('The new version does not run on this computer (it stopped with code %d).', [ExitCode]);
    Exit;
  end;

  if not SaveStringToFile(ExpandConstant('{param:TriedOut}'), '', False) then
    RaiseException('could not tell the app that it can quit');
  App := OpenProcess($00100000 { SYNCHRONIZE }, False, Pid);
  if App <> 0 then  { 0: it has quit already }
  begin
    WaitForSingleObject(App, $FFFFFFFF);
    CloseHandle(App);
  end;
end;
