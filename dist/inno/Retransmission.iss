; Built by the "pack-inno" target, which passes in the #defines used below.

#if Ver < EncodeVer(6, 7, 1)
  #error Inno Setup 6.7.1 or newer is required
#endif

[Setup]
AppId={{4A2B8C93-3FFB-4EEB-97D2-D19D4C6CE075}
AppName={#AppName}
AppVersion={#VersionFull}
AppPublisher=The {#AppName} Project
AppPublisherURL=https://retransmission.org/
AppSupportURL=https://github.com/retransmission/retransmission/discussions
VersionInfoVersion={#Version}
UninstallDisplayName={#AppName}

#if QtMajorVer != "5"
; Windows 10 1809, the oldest that Qt 6 supports
MinVersion=10.0.17763
#endif
#if Arch == "arm64"
ArchitecturesAllowed=arm64
ArchitecturesInstallIn64BitMode=arm64
#elif Arch == "x64"
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
#else
ArchitecturesAllowed=x86compatible
#endif

DefaultDirName={autopf}\{#AppName}
DisableProgramGroupPage=yes
DisableReadyPage=yes
; [InstallDelete] removes files that a cancelled upgrade would not put back
AllowCancelDuringInstall=no
ShowLanguageDialog=no
ChangesAssociations=yes
SolidCompression=yes
LZMANumBlockThreads=4

WizardStyle=modern dynamic windows11
WizardImageFile=wizard.png
WizardSmallImageFile=wizard-small.png
SetupIconFile=..\..\icons\transmission.ico
UninstallDisplayIcon={uninstallexe}
#ifdef Signed
SignedUninstaller=yes
#endif

; [Languages]: English and every translation that comes with Inno Setup
#expr EmitLanguagesSection

[Types]
; Setup hides the list of types if there's only one
Name: "custom"; Description: "Custom"; Flags: iscustom

[Components]
Name: "qt"; Description: "Desktop app"; Types: custom; Flags: disablenouninstallwarning
Name: "daemon"; Description: "Background service (daemon)"; Flags: disablenouninstallwarning
Name: "cli"; Description: "Command-line tools"; Flags: disablenouninstallwarning
Name: "web"; Description: "Web interface"; Flags: disablenouninstallwarning

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; Components: qt

[InstallDelete]
Type: files; Name: "{app}\libcrypto-*.dll"
Type: files; Name: "{app}\libssl-*.dll"
Type: files; Name: "{app}\Qt*.dll"
Type: filesandordirs; Name: "{app}\imageformats"
Type: filesandordirs; Name: "{app}\platforms"
Type: filesandordirs; Name: "{app}\styles"
Type: filesandordirs; Name: "{app}\tls"
Type: filesandordirs; Name: "{app}\translations"
Type: filesandordirs; Name: "{app}\public_html"
Type: files; Name: "{app}\retransmission-qt.exe"; Components: not qt
Type: files; Name: "{app}\qt.conf"; Components: not qt
Type: files; Name: "{app}\dbus-1.dll"; Components: not qt
Type: files; Name: "{autoprograms}\{#AppName}.lnk"; Components: not qt
Type: files; Name: "{autodesktop}\{#AppName}.lnk"; Tasks: not desktopicon
Type: files; Name: "{app}\retransmission-daemon.exe"; Components: not daemon
Type: files; Name: "{app}\retransmission-remote.exe"; Components: not cli
Type: files; Name: "{app}\retransmission-create.exe"; Components: not cli
Type: files; Name: "{app}\retransmission-edit.exe"; Components: not cli
Type: files; Name: "{app}\retransmission-show.exe"; Components: not cli

[Dirs]
; without this flag, a folder that PrepareToInstall made would stay after an uninstall
Name: "{app}"; Flags: uninsalwaysuninstall

[Files]
; a signed installer must not contain an unsigned program
#define ProgramFlags "ignoreversion" + (Defined(Signed) ? " signcheck" : "")

Source: "..\..\COPYING"; DestDir: "{app}"; DestName: "COPYING.txt"; Flags: ignoreversion
Source: "{#RuntimeDir}\*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ThirdPartyDir}\bin\libcurl.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ThirdPartyDir}\bin\libcrypto-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ThirdPartyDir}\bin\libssl-*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#ThirdPartyDir}\bin\z.dll"; DestDir: "{app}"; Flags: ignoreversion

; Keep the programs together so solid compression can deduplicate libtransmission across them,
; and before Qt so daemon- or CLI-only installs don't decompress Qt first.
Source: "{#BinDir}\retransmission-qt.exe"; DestDir: "{app}"; Components: qt; Flags: {#ProgramFlags}
Source: "{#BinDir}\retransmission-daemon.exe"; DestDir: "{app}"; Components: daemon; Flags: {#ProgramFlags}
Source: "{#BinDir}\retransmission-remote.exe"; DestDir: "{app}"; Components: cli; Flags: {#ProgramFlags}
Source: "{#BinDir}\retransmission-create.exe"; DestDir: "{app}"; Components: cli; Flags: {#ProgramFlags}
Source: "{#BinDir}\retransmission-edit.exe"; DestDir: "{app}"; Components: cli; Flags: {#ProgramFlags}
Source: "{#BinDir}\retransmission-show.exe"; DestDir: "{app}"; Components: cli; Flags: {#ProgramFlags}

Source: "{#DataDir}\public_html\*"; DestDir: "{app}\public_html"; Components: web; Flags: ignoreversion recursesubdirs

Source: "{#SysConfDir}\qt.conf"; DestDir: "{app}"; Components: qt; Flags: ignoreversion
Source: "{#ThirdPartyDir}\bin\dbus-1.dll"; DestDir: "{app}"; Components: qt; Flags: ignoreversion
#define QtLib(str Name) \
  'Source: "' + QtDir + '\bin\Qt' + QtMajorVer + Name + '.dll"; DestDir: "{app}"; Components: qt; Flags: ignoreversion'
#define QtPlugin(str Dir, str Name) \
  'Source: "' + QtDir + '\plugins\' + Dir + '\' + Name + '.dll"; DestDir: "{app}\' + Dir + '"; Components: qt; Flags: ignoreversion'
{#QtLib("Core")}
{#QtLib("DBus")}
{#QtLib("Gui")}
{#QtLib("Network")}
{#QtLib("Svg")}
{#QtLib("Widgets")}
{#QtPlugin("imageformats", "qgif")}
{#QtPlugin("imageformats", "qico")}
{#QtPlugin("imageformats", "qjpeg")}
{#QtPlugin("imageformats", "qsvg")}
{#QtPlugin("platforms", "qwindows")}
{#QtPlugin("styles", "q*windows*style")}
#if QtMajorVer == "5"
{#QtLib("WinExtras")}
#else
{#QtPlugin("tls", "qopensslbackend")}
#endif
#ifdef EnableNls
Source: "{#DataDir}\translations\*.qm"; DestDir: "{app}\translations"; Components: qt; Flags: ignoreversion
#endif
Source: "{#QtDir}\translations\qtbase_*.qm"; DestDir: "{app}\translations"; Components: qt; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\retransmission-qt.exe"; Components: qt
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\retransmission-qt.exe"; Components: qt; Tasks: desktopicon

[Registry]
#define AppKey "Software\Classes\Applications\retransmission-qt.exe"
#define TorrentId AppName + ".TorrentFile.1"
#define MagnetId AppName + ".MagnetUri.1"
#define OpenCommand '"""{app}\retransmission-qt.exe"" ""%1"""'
#define AppIcon '"""{app}\retransmission-qt.exe"",0"'

Root: HKLM; Subkey: "{#AppKey}"; Components: not qt; Flags: deletekey
Root: HKLM; Subkey: "Software\RegisteredApplications"; ValueType: none; ValueName: "{#AppName}"; Components: not qt; Flags: deletevalue
Root: HKLM; Subkey: "Software\Classes\.torrent\OpenWithProgids"; ValueType: none; ValueName: "{#TorrentId}"; Components: not qt; Flags: deletevalue
Root: HKLM; Subkey: "Software\Classes\{#TorrentId}"; Components: not qt; Flags: deletekey
Root: HKLM; Subkey: "Software\Classes\{#MagnetId}"; Components: not qt; Flags: deletekey

; "Capabilities" is under Classes because 32-bit and 64-bit apps share this key. In Software\Retransmission,
; 64-bit Windows wouldn't see what the x86 installer writes.
Root: HKLM; Subkey: "{#AppKey}"; Components: qt; Flags: uninsdeletekey
Root: HKLM; Subkey: "{#AppKey}\Capabilities"; ValueType: string; ValueName: "ApplicationDescription"; ValueData: "A fast and easy BitTorrent client."; Components: qt
Root: HKLM; Subkey: "{#AppKey}\Capabilities"; ValueType: string; ValueName: "ApplicationIcon"; ValueData: {#AppIcon}; Components: qt
Root: HKLM; Subkey: "{#AppKey}\Capabilities"; ValueType: string; ValueName: "ApplicationName"; ValueData: "{#AppName}"; Components: qt
Root: HKLM; Subkey: "{#AppKey}\Capabilities\FileAssociations"; ValueType: string; ValueName: ".torrent"; ValueData: "{#TorrentId}"; Components: qt
Root: HKLM; Subkey: "{#AppKey}\Capabilities\MIMEAssociations"; ValueType: string; ValueName: "application/x-bittorrent"; ValueData: "{#TorrentId}"; Components: qt
Root: HKLM; Subkey: "{#AppKey}\Capabilities\URLAssociations"; ValueType: string; ValueName: "magnet"; ValueData: "{#MagnetId}"; Components: qt
Root: HKLM; Subkey: "{#AppKey}\SupportedTypes"; ValueType: string; ValueName: ".torrent"; ValueData: ""; Components: qt
Root: HKLM; Subkey: "{#AppKey}\shell\open\command"; ValueType: string; ValueData: {#OpenCommand}; Components: qt
; this name must match "ApplicationName"
Root: HKLM; Subkey: "Software\RegisteredApplications"; ValueType: string; ValueName: "{#AppName}"; ValueData: "{#AppKey}\Capabilities"; Components: qt; Flags: uninsdeletevalue

Root: HKLM; Subkey: "Software\Classes\.torrent\OpenWithProgids"; ValueType: string; ValueName: "{#TorrentId}"; ValueData: ""; Components: qt; Flags: uninsdeletevalue
Root: HKLM; Subkey: "Software\Classes\{#TorrentId}"; ValueType: string; ValueData: "Torrent Metadata File"; Components: qt; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\{#TorrentId}\DefaultIcon"; ValueType: string; ValueData: {#AppIcon}; Components: qt
Root: HKLM; Subkey: "Software\Classes\{#TorrentId}\shell\open\command"; ValueType: string; ValueData: {#OpenCommand}; Components: qt

Root: HKLM; Subkey: "Software\Classes\{#MagnetId}"; ValueType: string; ValueData: "Magnet URI"; Components: qt; Flags: uninsdeletekey
Root: HKLM; Subkey: "Software\Classes\{#MagnetId}"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""; Components: qt
Root: HKLM; Subkey: "Software\Classes\{#MagnetId}\DefaultIcon"; ValueType: string; ValueData: {#AppIcon}; Components: qt
Root: HKLM; Subkey: "Software\Classes\{#MagnetId}\shell\open\command"; ValueType: string; ValueData: {#OpenCommand}; Components: qt

; These stay after an uninstall, because other torrent clients still need them.
; Without "URL Protocol", browsers ignore magnet links.
Root: HKLM; Subkey: "Software\Classes\.torrent"; ValueType: string; ValueName: "Content Type"; ValueData: "application/x-bittorrent"; Components: qt
Root: HKLM; Subkey: "Software\Classes\magnet"; ValueType: string; ValueData: "URL:magnet"; Components: qt
Root: HKLM; Subkey: "Software\Classes\magnet"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""; Components: qt
Root: HKLM; Subkey: "Software\Classes\MIME\Database\Content Type\application/x-bittorrent"; ValueType: string; ValueName: "Extension"; ValueData: ".torrent"; Components: qt

[Run]
; on an upgrade "create" fails because the service exists
Filename: "{sys}\sc.exe"; Parameters: "create {#AppName} binPath= ""\""{app}\retransmission-daemon.exe\"""" start= auto obj= ""NT AUTHORITY\LocalService"" DisplayName= ""{#AppName} Daemon"""; Components: daemon; Flags: runhidden logoutput
; "config" updates the path and keeps the user's account and startup type
Filename: "{sys}\sc.exe"; Parameters: "config {#AppName} binPath= ""\""{app}\retransmission-daemon.exe\"""" DisplayName= ""{#AppName} Daemon"""; Components: daemon; Flags: runhidden logoutput
Filename: "{sys}\sc.exe"; Parameters: "description {#AppName} ""Background BitTorrent service accessible with the desktop app, web interface, or command-line tools."""; Components: daemon; Flags: runhidden logoutput
Filename: "{sys}\sc.exe"; Parameters: "failure {#AppName} reset= 86400 actions= restart/5000/restart/5000//0"; Components: daemon; Flags: runhidden logoutput
Filename: "{sys}\net.exe"; Parameters: "start {#AppName}"; Components: daemon; Flags: runhidden logoutput
Filename: "{app}\retransmission-qt.exe"; Description: "{cm:LaunchProgram,{#AppName}}"; Components: qt; Flags: postinstall nowait skipifsilent

[Code]
const
  AppUninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{4A2B8C93-3FFB-4EEB-97D2-D19D4C6CE075}_is1';
  MsiUpgradeCode = '{E860A89D-037F-4412-B381-4EDE55B93BC7}';

  ERROR_SERVICE_DOES_NOT_EXIST = 1060;
  SC_MANAGER_CONNECT = $0001;
  SERVICE_QUERY_STATUS = $0004;
  SERVICE_STOP = $0020;
  DELETE_ACCESS = $00010000;
  SERVICE_STOPPED = 1;
  SERVICE_CONTROL_STOP = 1;
  SC_STATUS_PROCESS_INFO = 0;
  SYNCHRONIZE = $00100000;
  FILE_PERSISTENT_ACLS = $00000008;

type
  TServiceStatusProcess = record
    dwServiceType: DWORD;
    dwCurrentState: DWORD;
    dwControlsAccepted: DWORD;
    dwWin32ExitCode: DWORD;
    dwServiceSpecificExitCode: DWORD;
    dwCheckPoint: DWORD;
    dwWaitHint: DWORD;
    dwProcessId: DWORD;
    dwServiceFlags: DWORD;
  end;

var
  RestartNeeded: Boolean;

function MsiEnumRelatedProducts(UpgradeCode: String; Reserved, Index: Cardinal; ProductCode: String): Cardinal;
  external 'MsiEnumRelatedProductsW@msi.dll stdcall setuponly';
function OpenSCManager(MachineName, DatabaseName: THandle; DesiredAccess: DWORD): THandle;
  external 'OpenSCManagerW@advapi32.dll stdcall';
function OpenService(SCManager: THandle; ServiceName: String; DesiredAccess: DWORD): THandle;
  external 'OpenServiceW@advapi32.dll stdcall';
// fills only the record's first seven fields, which are a SERVICE_STATUS
function ControlService(Service: THandle; Control: DWORD; var ServiceStatus: TServiceStatusProcess): BOOL;
  external 'ControlService@advapi32.dll stdcall';
function DeleteService(Service: THandle): BOOL;
  external 'DeleteService@advapi32.dll stdcall';
function QueryServiceStatusEx(Service: THandle; InfoLevel: DWORD; var Buffer: TServiceStatusProcess; BufSize: DWORD; var BytesNeeded: DWORD): BOOL;
  external 'QueryServiceStatusEx@advapi32.dll stdcall';
function CloseServiceHandle(SCObject: THandle): BOOL;
  external 'CloseServiceHandle@advapi32.dll stdcall';
function OpenProcess(DesiredAccess: DWORD; InheritHandle: BOOL; ProcessId: DWORD): THandle;
  external 'OpenProcess@kernel32.dll stdcall';
function WaitForSingleObject(Handle: THandle; Milliseconds: DWORD): DWORD;
  external 'WaitForSingleObject@kernel32.dll stdcall';
function CloseHandle(ObjectHandle: THandle): BOOL;
  external 'CloseHandle@kernel32.dll stdcall';
function GetVolumeInformation(RootPathName: String; VolumeName: THandle; VolumeNameSize: DWORD; SerialNumber, MaxComponentLength: THandle; var FileSystemFlags: DWORD; FileSystemName: THandle; FileSystemNameSize: DWORD): BOOL;
  external 'GetVolumeInformationW@kernel32.dll stdcall';

#if QtMajorVer == "5"
function InitializeSetup(): Boolean;
var
  MS, LS: Cardinal;
begin
  Result := GetVersionNumbers(ExpandConstant('{sys}\ucrtbase.dll'), MS, LS) and (MS >= $00060002);
  if not Result then
    SuppressibleMsgBox('{#AppName} requires the Windows Universal C Runtime (KB2999226). Install available Windows Updates and try again.', mbCriticalError, MB_OK, IDOK);
end;
#endif

function RunAndLog(const Filename, Params: String): Boolean;
var
  ResultCode: Integer;
begin
  // without SW_HIDE, the console window shows unless Setup is logging
  Result := ExecAndLogOutput(ExpandConstant('{sys}\') + Filename, ExpandConstant(Params), '', SW_HIDE, ewWaitUntilTerminated, ResultCode, nil) and (ResultCode = 0);
  if not Result then
    Log(Format('%s %s failed (%d)', [Filename, Params, ResultCode]));
end;

// FAT drives have none to set
function DriveHasPermissions(const Dir: String): Boolean;
var
  Flags: DWORD;
begin
  Result := False;
  if GetVolumeInformation(AddBackslash(ExtractFileDrive(Dir)), 0, 0, 0, 0, Flags, 0, 0) then
    Result := (Flags and FILE_PERSISTENT_ACLS) <> 0;
end;

// Set fixed permissions, because inherited ones vary with the install location
function SetAppDirPermissions(): Boolean;
begin
  // a folder that already existed can have its own owner and permissions
  Result := RunAndLog('takeown.exe', '/f "{app}" /a');
  // on an upgrade, this would briefly undo what the last install set
  if Result and (CompareText(WizardForm.PrevAppDir, ExpandConstant('{app}')) <> 0) then
    Result := RunAndLog('icacls.exe', '"{app}" /reset');
  if Result then
    Result := RunAndLog('icacls.exe', '"{app}" /inheritance:r /grant:r' +
      ' *S-1-5-18:(OI)(CI)F' + // SYSTEM
      ' *S-1-5-32-544:(OI)(CI)F' + // Administrators
      ' *S-1-5-32-545:(OI)(CI)RX' + // Users
      // Program Files gives its subfolders the next two, and sandboxed apps have no access without them
      ' *S-1-15-2-1:(OI)(CI)RX' + // ALL APPLICATION PACKAGES
      ' *S-1-15-2-2:(OI)(CI)RX'); // ALL RESTRICTED APPLICATION PACKAGES
end;

// False if the folder is missing or unreadable
function IsEmptyDir(const Dir: String): Boolean;
var
  FindRec: TFindRec;
begin
  Result := FindFirst(Dir + '\*', FindRec);
  if not Result then
    Exit;
  repeat
    Result := (FindRec.Name = '.') or (FindRec.Name = '..');
  until not Result or not FindNext(FindRec);
  FindClose(FindRec);
end;

// True if the folder is in use, but not by an earlier install
function HasOtherFiles(const Dir: String): Boolean;
begin
  // PrevAppDir doesn't know about the MSI or the other architecture's installer, so look for their programs:
  // one per component, by full name because "retransmission-*.exe" also matches Setup's own file.
  Result := (CompareText(WizardForm.PrevAppDir, Dir) <> 0) and DirExists(Dir) and not IsEmptyDir(Dir) and
    not FileExists(Dir + '\retransmission-qt.exe') and
    not FileExists(Dir + '\retransmission-daemon.exe') and
    not FileExists(Dir + '\retransmission-remote.exe');
end;

function StopDaemonService(const RemoveService: Boolean): Boolean;
var
  Access, BytesNeeded: DWORD;
  Manager, Service, Process: THandle;
  Status: TServiceStatusProcess;
  Step: Integer;
  StopSent: Boolean;
begin
  Result := False;
  Manager := OpenSCManager(0, 0, SC_MANAGER_CONNECT);
  if Manager = 0 then
    Exit;
  try
    Access := SERVICE_QUERY_STATUS or SERVICE_STOP;
    if RemoveService then
      Access := Access or DELETE_ACCESS;
    Service := OpenService(Manager, '{#AppName}', Access);
    if Service = 0 then
    begin
      Result := DLLGetLastError = ERROR_SERVICE_DOES_NOT_EXIST;
      Exit;
    end;
    Process := 0;
    StopSent := False;
    try
      for Step := 1 to 600 do // two minutes
      begin
        if not QueryServiceStatusEx(Service, SC_STATUS_PROCESS_INFO, Status, SizeOf(Status), BytesNeeded) then
          Break;
        Result := Status.dwCurrentState = SERVICE_STOPPED;
        if Result then
          Break;
        if (Process = 0) and (Status.dwProcessId <> 0) then
          Process := OpenProcess(SYNCHRONIZE, False, Status.dwProcessId);
        // a service that is still starting refuses to stop, so ask until it accepts
        if not StopSent then
          StopSent := ControlService(Service, SERVICE_CONTROL_STOP, Status);
        Sleep(200);
      end;
      // the service reports that it stopped shortly before its process exits and lets go of its files
      if Result and (Process <> 0) then
        WaitForSingleObject(Process, 15000);
      if RemoveService then
        DeleteService(Service);
    finally
      if Process <> 0 then
        CloseHandle(Process);
      CloseServiceHandle(Service);
    end;
  finally
    CloseServiceHandle(Manager);
  end;
end;

function UninstallOtherArch(): String;
var
  OtherRoot, ResultCode, Steps: Integer;
  Flags, UninstallExe: String;
begin
  Result := '';
  if not IsWin64 then
    Exit;
  if Is64BitInstallMode then
    OtherRoot := HKLM32
  else
    OtherRoot := HKLM64;
  if not RegQueryStringValue(OtherRoot, AppUninstallKey, 'UninstallString', UninstallExe) then
    Exit;
  UninstallExe := RemoveQuotes(UninstallExe);
  if not FileExists(UninstallExe) then
    Exit;
  if WizardSilent() then
    Flags := '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART'
  else
    Flags := '/SILENT /NORESTART';
  if not Exec(UninstallExe, Flags, '', SW_HIDE, ewWaitUntilTerminated, ResultCode) or (ResultCode <> 0) then
  begin
    Result := Format('Removing the previous version failed (exit code %d).', [ResultCode]);
    Exit;
  end;
  // the uninstaller exits before it deletes itself and then its folder
  Steps := 0;
  while (FileExists(UninstallExe) or IsEmptyDir(ExtractFileDir(UninstallExe))) and (Steps < 50) do
  begin
    Sleep(200);
    Steps := Steps + 1;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  AppDir, PrevProductCode, ProductCode: String;
  ResultCode: Integer;
begin
  AppDir := ExpandConstant('{app}');
  if not DriveHasPermissions(AppDir) then
  begin
    Result := Format('{#AppName} can''t be installed in "%s" because that drive doesn''t support file permissions. Choose a folder on an NTFS drive. If {#AppName} is already installed there, uninstall it first.', [AppDir]);
    Exit;
  end;

  // everything in the folder gets its new permissions
  if HasOtherFiles(AppDir) then
  begin
    Result := Format('The folder "%s" has other files in it. Choose a new or empty folder. If an older version is installed there, uninstall it first.', [AppDir]);
    Exit;
  end;

  // the daemon's files can't be replaced while the service runs
  if not StopDaemonService(False) then
  begin
    Result := 'Stopping the {#AppName} service timed out.';
    Exit;
  end;

  // 32-bit and 64-bit installs have separate Uninstall keys but share the service and file associations
  Result := UninstallOtherArch();
  if Result <> '' then
    Exit;

  // early nightly builds were MSI packages
  PrevProductCode := '';
  while True do
  begin
    ProductCode := '';
    SetLength(ProductCode, 38);
    if MsiEnumRelatedProducts(MsiUpgradeCode, 0, 0, ProductCode) <> 0 then
      Break;
    if ProductCode = PrevProductCode then
    begin
      Result := 'Removing the previous version failed.';
      Exit;
    end;
    PrevProductCode := ProductCode;
    if not Exec(ExpandConstant('{sys}\msiexec.exe'), '/x ' + ProductCode + ' /qn /norestart', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then
    begin
      Result := 'Removing the previous version: ' + SysErrorMessage(ResultCode);
      Exit;
    end;
    if ResultCode = 3010 then // ERROR_SUCCESS_REBOOT_REQUIRED
      RestartNeeded := True
    else if ResultCode <> 0 then
    begin
      Result := 'Removing the previous version: ' + SysErrorMessage(ResultCode);
      Exit;
    end;
  end;

  // the removals above can delete the folder, and [Files] inherits its permissions
  if not ForceDirectories(AppDir) then
    Result := Format('Creating the folder "%s" failed.', [AppDir])
  else if not SetAppDirPermissions() then
    Result := Format('Setting the permissions of "%s" failed.', [AppDir]);
end;

function NeedRestart(): Boolean;
begin
  Result := RestartNeeded;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssInstall) and not WizardIsComponentSelected('daemon') then
    StopDaemonService(True);
end;

function IsRunning(const Filename: String): Boolean;
var
  Locator, Processes, Service: Variant;
  QueryPath: String;
begin
  Result := False;
  if not FileExists(Filename) then
    Exit;
  QueryPath := ExpandFileName(Filename);
  StringChangeEx(QueryPath, '\', '\\', True);
  try
    Locator := CreateOleObject('WbemScripting.SWbemLocator');
    Service := Locator.ConnectServer('', 'root\CIMV2');
    Processes := Service.ExecQuery(Format('SELECT ProcessId FROM Win32_Process WHERE ExecutablePath="%s"', [QueryPath]));
    Result := Processes.Count > 0;
  except
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  // Unlike Setup, the uninstaller doesn't close a running app, and would leave its files behind.
  // AppMutex would make this check itself, but needs a mutex that the app doesn't create.
  if CurUninstallStep = usAppMutexCheck then
    while IsRunning(ExpandConstant('{app}\retransmission-qt.exe')) do
      if SuppressibleMsgBox(FmtMessage(SetupMessage(msgUninstallAppRunningError), ['{#AppName}']), mbError, MB_OKCANCEL, IDCANCEL) <> IDOK then
        Abort;
  if CurUninstallStep = usUninstall then
    StopDaemonService(True);
end;
