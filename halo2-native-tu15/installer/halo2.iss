; Inno Setup script for the Halo 2 recompilation (Windows 10/11, 64-bit), after Marvel vs. Capcom 2's mvc2.iss.
; Built by:
;   python scripts/build_installer.py --version <version> (it runs the steps below)
; Output: installer\Output\Halo2-Recomp-Setup-<version>.exe
; The install is portable: the game, its game files (game_files) and its data folder (settings, key map, saves,
; console identity, logs) are all in the install folder. There is no uninstaller, no Programs and Features entry and
; nothing in the registry; deleting the folder (and the shortcuts) removes the game. If the folder chosen on the folder
; page already holds the game, Setup only updates the program files: it does not ask for the disc and does not copy
; the 4.7 GB of game files again.
; The look is the Halo 2 manuals', as in Config.exe and the F1 menu: the pictures are made by build_installer.py.
#ifndef AppVersion
#define AppVersion "1.0.0"
#endif
#ifndef BuildDir
#define BuildDir "..\build-release"
#endif
; The hi-res texture pack (scripts/build_texture_pack.py writes texture_payload.iss): an optional task that downloads
; its .bin parts from the textures-<n> release, or uses the ones beside Setup, and extracts them into textures.
#if FileExists(AddBackslash(SourcePath) + "texture_payload.iss")
#define HasTextures
#include "texture_payload.iss"
#endif

[Setup]
AppId={{6C1E2B7A-93D4-4F0E-B5A8-2D7F1C9E4A63}
AppName=Halo 2 Recomp
AppVersion={#AppVersion}
AppPublisher=dalves408/halo2-recomp
AppPublisherURL=https://github.com/dalves408/halo2-recomp
DefaultDirName=C:\Games\Halo 2 Recomp
DefaultGroupName=Halo 2 Recomp
DisableProgramGroupPage=yes
; portable: no uninstaller and no Programs and Features entry, so no previous folder is remembered either. The folder
; page always shows and an existing install is recognised in the folder chosen.
DisableDirPage=no
UsePreviousAppDir=no
Uninstallable=no
CreateUninstallRegKey=no
DirExistsWarning=no
; a running game or settings program is closed so its exe can be replaced
CloseApplications=yes
CloseApplicationsFilter=halo2_recomp.exe,halo2_downloader.exe,config.exe,Insignia Setup.exe,Halo2 Updater.exe,halo2_texture_download.exe
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
SetupIconFile=..\res\halo2.ico
; The Halo 2 manuals' look: dark blue pages over the menus' gradient, the angled side panel on the first and last
; pages, the icon at the top right, and the menus' font.
WizardStyle=modern dark polar hidebevels
WizardBackImageFile=wizard_back.png
WizardImageFile=wizard_image.png
WizardSmallImageFile=wizard_small_55.png,wizard_small_64.png,wizard_small_80.png,wizard_small_96.png,wizard_small_128.png
DefaultDialogFontName=Bahnschrift
OutputBaseFilename=Halo2-Recomp-Setup-{#AppVersion}
Compression=lzma2/max
SolidCompression=yes
ExtraDiskSpaceRequired=4800000000

[Messages]
WelcomeLabel1=Halo 2 Recomp
WelcomeLabel2=This installs Halo 2 (title update 1.5), recompiled to run natively on Windows.%n%nThe game's own files are not included. You need your own copy of the Xbox disc (a disc image or a folder with its files). Setup copies the files it needs, brings the game to title update 1.5 and checks each file.
FinishedHeadingLabel=Halo 2 Recomp is ready

[Files]
Source: "{#BuildDir}\halo2_recomp.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\halo2_downloader.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\Config.exe"; DestDir: "{app}"; DestName: "config.exe"; Flags: ignoreversion
Source: "{#BuildDir}\Halo2 Updater.exe"; DestDir: "{app}"; Flags: ignoreversion
; the Multiplayer Map Pack disc's maps and videos: run by Setup and by config.exe's EXTRAS page
Source: "{#BuildDir}\halo2_mappack.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}\halo2_voices.exe"; DestDir: "{app}"; Flags: ignoreversion
; Uplift and District built from the player's Halo 2 for Windows Vista disc: run by Setup and by config.exe's EXTRAS page
Source: "{#BuildDir}\halo2_vista.exe"; DestDir: "{app}"; Flags: ignoreversion
; the hi-res texture pack's helper: config.exe and the F1 menu run it to download and install the pack
Source: "{#BuildDir}\halo2_texture_download.exe"; DestDir: "{app}"; Flags: ignoreversion
; controllers (SDL3, zlib license): the game needs it beside halo2_recomp.exe
Source: "{#BuildDir}\SDL3.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\third_party\SDL3-3.4.20\LICENSE.txt"; DestDir: "{app}"; DestName: "SDL3-LICENSE.txt"; Flags: ignoreversion skipifsourcedoesntexist
; the default keyboard and mouse layout (a player's own changes are in data\keymap.ini)
Source: "..\keymap.ini"; DestDir: "{app}"; Flags: ignoreversion
; the shader starter list, recorded in play: built in the background at the first start (shipped, never committed)
Source: "shader_keys.bin"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
; the bots' starter memory (what they learned on our PCs): each map's file is copied to data\bot_memory the first
; time a PC has none for that map (src/h2_bot.c mem_seed), so a player's own learning is never replaced
Source: "bot_starter\*.txt"; DestDir: "{app}\bot_starter"; Flags: ignoreversion skipifsourcedoesntexist
; the System Link dedicated server: the same game exe with -server (the Halo 2 Recomp Server shortcut), or
; h2server.exe in a terminal. It keeps everything of its own in {app}\server (settings, profiles, bots, logs),
; never in the player's data folder; its web page and the profile its first start copies ship there too.
Source: "{#BuildDir}\h2server.exe"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "..\src\webui\index.html"; DestDir: "{app}\server\webui"; Flags: ignoreversion
Source: "..\linux-server\docker\profile-template\profile"; DestDir: "{app}\server\profile-template"; Flags: ignoreversion
; the import tool only runs during setup; it is not installed (title update 1.5's patches are inside it)
Source: "{#BuildDir}\halo2_import.exe"; DestDir: "{tmp}"; Flags: ignoreversion deleteafterinstall
#ifdef HasTextures
; the hi-res texture pack's download helper, run from Setup's temp folder when the texture task is chosen
Source: "{#BuildDir}\halo2_texture_download.exe"; Flags: dontcopy
#endif

[InstallDelete]
; Insignia Setup became config.exe's XBOX LIVE tab in 1.1.8
Type: files; Name: "{app}\Insignia Setup.exe"
Type: files; Name: "{autoprograms}\Halo 2 Recomp Insignia Setup.lnk"

[Dirs]
Name: "{app}\data"

[Icons]
Name: "{autoprograms}\Halo 2 Recomp"; Filename: "{app}\halo2_recomp.exe"; WorkingDir: "{app}"
Name: "{autoprograms}\Halo 2 Recomp Settings"; Filename: "{app}\config.exe"; WorkingDir: "{app}"
Name: "{autoprograms}\Halo 2 Recomp Server"; Filename: "{app}\halo2_recomp.exe"; Parameters: "-server"; WorkingDir: "{app}"; Comment: "System Link dedicated server (tray icon); its own data is in the server folder"
Name: "{autodesktop}\Halo 2 Recomp"; Filename: "{app}\halo2_recomp.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Tasks]
Name: "desktopicon"; Description: "Create a desktop shortcut"; Flags: unchecked
#ifdef HasTextures
#ifdef TexturePatchFrom
Name: "hires"; Description: "Install the hi-res texture pack (4x textures, about {#TextureDownloadBytes / 1000000} MB download; only a small update if an earlier pack is installed)"; Flags: unchecked; Check: TexturePackNeedsInstall
#else
Name: "hiresupdate"; Description: "Update your hi-res texture pack to v{#TextureVersion} (about {#TextureDownloadBytes / 1000000} MB download). Your older pack has textures with wrong transparency and is removed either way: untick this to play with the original textures"; Check: TextureOlderPackInstalled
Name: "hires"; Description: "Install the hi-res texture pack v{#TextureVersion} (4x textures, about {#TextureDownloadBytes / 1000000} MB download)"; Flags: unchecked; Check: TextureNewPackOffer
#endif
#endif

[Run]
; System Link over a VPN (2026-12-10): VPN adapters (ZeroTier, Hamachi, Radmin VPN...) are often public networks, where
; Windows' own firewall prompt blocks the game. The game's inbound rules become one that allows it on every network
; (admin: Windows asks). config.exe's Network tab has the same button.
Filename: "{cmd}"; Parameters: "/c netsh advfirewall firewall delete rule name=all dir=in program=""{app}\halo2_recomp.exe"" & netsh advfirewall firewall add rule name=""Halo 2 Recomp"" dir=in action=allow program=""{app}\halo2_recomp.exe"" enable=yes profile=any"; Description: "Allow System Link through Windows Firewall on every network (for VPNs such as ZeroTier, Hamachi, Radmin VPN; asks for admin)"; Verb: runas; Flags: postinstall shellexec runhidden waituntilterminated skipifsilent unchecked
Filename: "{app}\halo2_recomp.exe"; Description: "Play Halo 2 now"; Flags: nowait postinstall skipifsilent unchecked; Check: GameFilesPresent(ExpandConstant('{app}'))

[Code]
var
  SrcPage, UpdatePage, MapPage, VistaPage: TWizardPage;
  SrcEdit, MapEdit, VistaEdit: TNewEdit;
  MapVideos: TNewCheckBox;
  MapError, VistaError: String;
  UpdateOnly, UpdateMode: Boolean;
  OldDir, OldVer, NewVer: String;
  VerRel: Integer;          { -1: the installed version is older, 0: same, 1: newer than this Setup }
  RepairRadio, QuitRadio: TNewRadioButton;
  QuitNow: Boolean;
  ImportError: String;

#ifdef HasTextures
#define TextureOptional
#include "texture_download_code.iss"
#else
function WantTexturePack: Boolean; begin Result := False; end;
function TexturePackInstalled: Boolean; begin Result := False; end;
#endif

{ The game files are in place: the title update's default.xbe and a few of the largest maps, so an install that was
  interrupted halfway is not mistaken for a finished one. }
function GameFilesPresent(Dir: String): Boolean;
begin
  Result := FileExists(Dir + '\game_files\default.xbe') and
            FileExists(Dir + '\game_files\downloader.xbe') and
            FileExists(Dir + '\game_files\maps\shared.map') and
            FileExists(Dir + '\game_files\maps\mainmenu.map');
end;

{ The Map Pack disc was installed (data\mappack.txt, halo2_mappack's marker), or its three packs (Bonus, Killtacular,
  Maptacular) are already in Dir's data folder, from an earlier
  Setup, config.exe's EXTRAS page or an Xbox Live download: an update or repair does not ask for the disc again (its
  videos, if wanted later, come from the EXTRAS page). }
function MapPacksPresent(Dir: String): Boolean;
var
  I: Integer;
begin
  Result := FileExists(Dir + '\data\mappack.txt');   { halo2_mappack's marker }
  if Result then Exit;
  Result := True;
  for I := 1 to 3 do
    if not FileExists(Dir + '\data\TDATA\4d530064\$c\4d5300640000000' + IntToStr(I) + '\ContentMeta.xbx') then
      Result := False;
end;

{ Uplift and District from the Halo 2 Vista disc are already in Dir's data folder (halo2_vista's package) }
function VistaMapsPresent(Dir: String): Boolean;
var
  Meta: String;
begin
  { Those version 1.2.4 made have mistakes: built again from the disc (src\vista_maps.h). Uplift's SHA-1 is its 1.2.4 one }
  Meta := Dir + '\data\TDATA\4d530064\$c\4d530064000000a0\';
  Result := FileExists(Meta + 'ContentMeta.xbx') and
    (not FileExists(Meta + 'needle.map') or
     (CompareText(GetSHA1OfFile(Meta + 'needle.map'), 'f6e981e73a3e02a6e12864c3fda6dc763233d99c') <> 0));
end;

{ The version of the game in Dir, from its exe ('' when unknown) }
function InstalledVersion(Dir: String): String;
var
  V: String;
begin
  Result := '';
  if GetVersionNumbersString(Dir + '\halo2_recomp.exe', V) then Result := V;
end;

{ Saves, settings and the console identity live in the install folder (data), so it must be writable: Program Files
  is not, without administrator rights. A folder that did not exist is removed again after the test. }
function DirWritable(Dir: String): Boolean;
var
  F: String;
  Made: Boolean;
begin
  Made := not DirExists(Dir);
  Result := ForceDirectories(Dir);
  if not Result then Exit;
  F := AddBackslash(Dir) + 'halo2_setup_write_test.tmp';
  Result := SaveStringToFile(F, 'x', False);
  DeleteFile(F);
  if Made then RemoveDir(Dir);
end;

function VerPart(V: String; N: Integer): Integer;
var
  I, P: Integer;
begin
  for I := 1 to N do
  begin
    P := Pos('.', V);
    if P = 0 then begin V := ''; Break; end;
    V := Copy(V, P + 1, Length(V));
  end;
  P := Pos('.', V);
  if P > 0 then V := Copy(V, 1, P - 1);
  Result := StrToIntDef(V, 0);
end;

{ -1 if A is older than B, 0 if the same, 1 if newer }
function CompareVer(A, B: String): Integer;
var
  I: Integer;
begin
  Result := 0;
  for I := 0 to 3 do
    if VerPart(A, I) <> VerPart(B, I) then
    begin
      if VerPart(A, I) < VerPart(B, I) then Result := -1 else Result := 1;
      Exit;
    end;
end;

var
  UpdY: Integer;
  UpdPanel: TPanel;

procedure AddLine(Text: String; Bold: Boolean);
var
  L: TNewStaticText;
begin
  L := TNewStaticText.Create(UpdatePage);
  L.Parent := UpdPanel;
  L.AutoSize := False;
  L.WordWrap := True;
  L.Left := 0;
  L.Top := UpdY;
  L.Width := UpdatePage.SurfaceWidth;
  if Bold then L.Font.Style := [fsBold];
  L.Caption := Text;
  L.Height := ScaleY(18) * (1 + Length(Text) div 70);
  UpdY := UpdY + L.Height + ScaleY(6);
end;

procedure RadioClick(Sender: TObject);
begin
  if QuitRadio.Checked then
    WizardForm.NextButton.Caption := 'Quit'
  else
    WizardForm.NextButton.Caption := 'Repair';
end;

procedure AddChoice(var R: TNewRadioButton; Text: String; Checked: Boolean);
begin
  R := TNewRadioButton.Create(UpdatePage);
  R.Parent := UpdPanel;
  R.Left := 0;
  R.Top := UpdY;
  R.Width := UpdatePage.SurfaceWidth;
  R.Height := ScaleY(20);
  R.Caption := Text;
  R.Checked := Checked;
  R.OnClick := @RadioClick;
  UpdY := UpdY + R.Height + ScaleY(6);
end;

{ What players changed in game_files (halo2_import --check, which moves nothing): voice files of another disc copied
  over the game's own go to the Voices folder while installing; files that are missing or another size can be put
  back from the disc. Only the sizes are looked at, so this takes no time. }
var
  MovedVoices, ChangedList: String;
  ChangedFiles: Integer;
  RestoreFiles: Boolean;

function SlashToBack(S: String): String;
begin
  StringChangeEx(S, '/', '\', True);
  Result := S;
end;

procedure CheckLog(const S: String; const Error, FirstLine: Boolean);
var
  L: String;
begin
  if Error then Exit;
  Log('game files: ' + S);
  if Copy(S, 1, 8) = 'CHANGED ' then
  begin
    ChangedFiles := ChangedFiles + 1;
    if ChangedFiles <= 4 then
    begin
      if ChangedList <> '' then ChangedList := ChangedList + ', ';
      ChangedList := ChangedList + ExtractFileName(SlashToBack(Copy(S, 9, Length(S))));
    end;
  end
  else if Copy(S, 1, 5) = 'MOVE ' then
  begin
    L := Copy(S, 6, Length(S));
    L := Copy(L, 1, Pos(' ', L) - 1);
    if L <> 'English' then
    begin
      if MovedVoices <> '' then MovedVoices := MovedVoices + ', ';
      MovedVoices := MovedVoices + L;
    end;
  end;
end;

procedure CheckGameFiles(Verb, Dir: String);
var
  Code: Integer;
begin
  MovedVoices := '';
  ChangedList := '';
  ChangedFiles := 0;
  try
    if not FileExists(ExpandConstant('{tmp}\halo2_import.exe')) then ExtractTemporaryFile('halo2_import.exe');
    if not ExecAndLogOutput(ExpandConstant('{tmp}\halo2_import.exe'), Verb + ' "' + Dir + '"', '', SW_HIDE,
        ewWaitUntilTerminated, Code, @CheckLog) then
      Log('The game files could not be checked.');
  except
    Log('The game files could not be checked: ' + GetExceptionMessage);
  end;
end;

procedure FillUpdatePage;
var
  Extra: String;
begin
  { Rebuilt each time it is shown: Back on the folder page can choose another folder. }
  if UpdPanel <> nil then UpdPanel.Free;
  UpdPanel := TPanel.Create(UpdatePage);
  UpdPanel.Parent := UpdatePage.Surface;
  UpdPanel.BevelOuter := bvNone;
  UpdPanel.ParentBackground := True;
  UpdPanel.Left := 0;
  UpdPanel.Top := 0;
  UpdPanel.Width := UpdatePage.SurfaceWidth;
  UpdPanel.Height := UpdatePage.SurfaceHeight;
  RepairRadio := nil;
  QuitRadio := nil;
  if VerRel = 0 then
  begin
    WizardForm.PageNameLabel.Caption := 'This version is already installed';
    WizardForm.PageDescriptionLabel.Caption := 'The folder you chose has the same version of Halo 2 Recomp.';
  end else
  begin
    WizardForm.PageNameLabel.Caption := 'Halo 2 Recomp is already installed';
    WizardForm.PageDescriptionLabel.Caption := 'The folder you chose already has the game.';
  end;
  UpdY := 0;
  AddLine('Installed in:  ' + OldDir, False);
  if OldVer <> '' then
    AddLine('Installed version:  ' + OldVer, False)
  else
    AddLine('Installed version:  (not recorded)', False);
  AddLine('This Setup:  version ' + NewVer, True);
  Extra := '';
  if MovedVoices <> '' then
    Extra := MovedVoices + ' campaign voices in game_files are moved to the Voices folder. ';
  if (ChangedFiles > 0) and (Trim(SrcEdit.Text) <> '') then
    Extra := Extra + Format('%d changed game file(s) are put back from your disc.', [ChangedFiles])
  else if ChangedFiles > 0 then
    Extra := Extra + Format('%d changed game file(s) stay as they are (Back: put them back from your disc).', [ChangedFiles]);
  if Extra <> '' then AddLine(Extra, False);
  UpdY := UpdY + ScaleY(10);
  if VerRel = 0 then
  begin
    AddLine('The installed version matches this Setup. You can repair the installation, which reinstalls the ' +
            'program files and shortcuts. Your game files, saves, settings and console identity are kept, and you ' +
            'do not need your disc.', False);
    UpdY := UpdY + ScaleY(10);
    AddChoice(RepairRadio, 'Repair the installation', True);
    AddChoice(QuitRadio, 'Quit (leave everything as it is)', False);
    Exit;
  end;
  if VerRel < 0 then
    AddLine('Setup will update the program files from version ' + OldVer + ' to version ' + NewVer +
            '. Your game files, saves, settings and console identity are kept, and you do not need your disc.', False)
  else
    AddLine('A NEWER version than this Setup is installed. Continuing will replace it with the older version ' +
            NewVer + '. Your game files, saves, settings and console identity are kept.', False);
  UpdY := UpdY + ScaleY(10);
  AddLine('Click Update to continue, or Cancel to leave the installed version as it is.', False);
end;

procedure BrowseFile(Sender: TObject);
var
  F: String;
begin
  F := SrcEdit.Text;
  if GetOpenFileName('Select the disc image', F, '', 'Xbox disc images (*.iso;*.xiso)|*.iso;*.xiso|All files (*.*)|*.*', 'iso') then
    SrcEdit.Text := F;
end;

procedure BrowseFolder(Sender: TObject);
var
  D: String;
begin
  D := SrcEdit.Text;
  if BrowseForFolder('Select the folder that holds the game''s files (the one with default.xbe)', D, False) then
    SrcEdit.Text := D;
end;

procedure BrowseMapFile(Sender: TObject);
var
  F: String;
begin
  F := MapEdit.Text;
  if GetOpenFileName('Select the Map Pack disc image', F, '', 'Xbox disc images (*.iso;*.xiso)|*.iso;*.xiso|All files (*.*)|*.*', 'iso') then
    MapEdit.Text := F;
end;

procedure BrowseMapFolder(Sender: TObject);
var
  D: String;
begin
  D := MapEdit.Text;
  if BrowseForFolder('Select the folder that holds the Map Pack disc''s files', D, False) then
    MapEdit.Text := D;
end;

procedure BrowseVistaFile(Sender: TObject);
var
  F: String;
begin
  F := VistaEdit.Text;
  if GetOpenFileName('Select the Halo 2 Vista disc image', F, '', 'Disc images (*.iso)|*.iso|All files (*.*)|*.*', 'iso') then
    VistaEdit.Text := F;
end;

procedure BrowseVistaFolder(Sender: TObject);
var
  D: String;
begin
  D := VistaEdit.Text;
  if BrowseForFolder('Select the Halo 2 Vista disc drive, a folder with its files, or the installed game''s folder', D, False) then
    VistaEdit.Text := D;
end;

function WantVista: Boolean;
begin
  Result := (VistaEdit <> nil) and (Trim(VistaEdit.Text) <> '');
end;

function WantMapPack: Boolean;
begin
  Result := (MapEdit <> nil) and (Trim(MapEdit.Text) <> '');
end;

function MakeLabel(Page: TWizardPage; Text: String; Top: Integer): TNewStaticText;
begin
  Result := TNewStaticText.Create(Page);
  Result.Parent := Page.Surface;
  Result.AutoSize := False;
  Result.WordWrap := True;
  Result.Width := Page.SurfaceWidth;
  Result.Caption := Text;
  Result.Left := 0;
  Result.Top := Top;
  Result.Height := ScaleY(16) * (1 + Length(Text) div 80);
end;

{ A disc image beside Setup (or in the folder it was started from) fills the disc fields, the same way every build
  looks for the discs (2026-12-15): MapPack False = the Halo 2 disc, True = the Map Pack's. Told apart by name
  (the Map Pack's has "map pack" or "mappack" in it); the import checks the disc either way. }
function DiscIn(Dir: String; MapPack: Boolean): String;
var
  F: TFindRec;
  N: String;
  K: Integer;
  Pat: String;
begin
  Result := '';
  for K := 0 to 1 do begin
    if K = 0 then Pat := '*.iso' else Pat := '*.xiso';
    if FindFirst(AddBackslash(Dir) + Pat, F) then begin
      try
        repeat
          N := Lowercase(F.Name);
          if (F.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0 then
            if ((Pos('map pack', N) > 0) or (Pos('mappack', N) > 0)) = MapPack then begin
              { another region's disc (the campaign's voices in Spanish or German) only when it is the only one }
              if (Result = '') or ((Pos('(spain)', Lowercase(Result)) > 0) or (Pos('(germany)', Lowercase(Result)) > 0)) then
                Result := AddBackslash(Dir) + F.Name;
              if (Pos('(spain)', N) = 0) and (Pos('(germany)', N) = 0) then exit;
            end;
        until not FindNext(F);
      finally
        FindClose(F);
      end;
    end;
  end;
end;
function DiscBeside(MapPack: Boolean): String;
begin
  Result := DiscIn(ExpandConstant('{src}'), MapPack);
  if Result = '' then Result := DiscIn(GetCurrentDir, MapPack);
end;

procedure InitializeWizard;
var
  L: TNewStaticText;
  B1, B2: TNewButton;
begin
  NewVer := '{#AppVersion}';
  { Shown after the folder page, only when that folder already holds the game (filled by FillUpdatePage). }
  UpdatePage := CreateCustomPage(wpSelectDir, 'Halo 2 Recomp is already installed', 'The folder you chose already has the game.');
  SrcPage := CreateCustomPage(wpSelectDir, 'Your copy of the game',
    'Select your Halo 2 disc. Setup copies the game files from it, brings them to title update 1.5 and checks each one.');
  L := MakeLabel(SrcPage, 'Halo 2 disc (USA, Europe; Spain; Germany): an image (.iso, .xiso) or a folder containing default.xbe:', 0);
  SrcEdit := TNewEdit.Create(SrcPage);
  SrcEdit.Parent := SrcPage.Surface;
  SrcEdit.Left := 0; SrcEdit.Top := L.Top + L.Height + ScaleY(4);
  SrcEdit.Width := SrcPage.SurfaceWidth;
  SrcEdit.Text := ExpandConstant('{param:SOURCE|}');   { setup /SOURCE=<image or folder> for silent installs }
  if SrcEdit.Text = '' then SrcEdit.Text := DiscBeside(False);   { a disc image beside Setup }
  B1 := TNewButton.Create(SrcPage);
  B1.Parent := SrcPage.Surface;
  B1.Caption := 'Disc image...';
  B1.Left := 0; B1.Top := SrcEdit.Top + SrcEdit.Height + ScaleY(6);
  B1.Width := ScaleX(110);
  B1.OnClick := @BrowseFile;
  B2 := TNewButton.Create(SrcPage);
  B2.Parent := SrcPage.Surface;
  B2.Caption := 'Folder...';
  B2.Left := B1.Left + B1.Width + ScaleX(8); B2.Top := B1.Top;
  B2.Width := ScaleX(110);
  B2.OnClick := @BrowseFolder;

  L := MakeLabel(SrcPage, 'Title update 1.5 is included: Setup brings the game to 1.5 from your disc''s own files.',
    B1.Top + B1.Height + ScaleY(18));

  { Optional: the Halo 2 Multiplayer Map Pack disc. Its maps are always installed from it; its videos only when
    ticked. config.exe's EXTRAS page can add the disc later too. }
  MapPage := CreateCustomPage(SrcPage.ID, 'Multiplayer Map Pack (optional)',
    'If you have the Halo 2 Multiplayer Map Pack disc, Setup can add its maps and bonus videos.');
  L := MakeLabel(MapPage, 'Halo 2 Multiplayer Map Pack disc: a disc image (.iso, .xiso) or a folder with its files. ' +
    'Leave this empty to skip it.', 0);
  MapEdit := TNewEdit.Create(MapPage);
  MapEdit.Parent := MapPage.Surface;
  MapEdit.Left := 0; MapEdit.Top := L.Top + L.Height + ScaleY(4);
  MapEdit.Width := MapPage.SurfaceWidth;
  MapEdit.Text := ExpandConstant('{param:MAPPACK|}');   { setup /MAPPACK=<image or folder> }
  if MapEdit.Text = '' then MapEdit.Text := DiscBeside(True);    { a Map Pack disc image beside Setup }
  B1 := TNewButton.Create(MapPage);
  B1.Parent := MapPage.Surface;
  B1.Caption := 'Disc image...';
  B1.Left := 0; B1.Top := MapEdit.Top + MapEdit.Height + ScaleY(6);
  B1.Width := ScaleX(110);
  B1.OnClick := @BrowseMapFile;
  B2 := TNewButton.Create(MapPage);
  B2.Parent := MapPage.Surface;
  B2.Caption := 'Folder...';
  B2.Left := B1.Left + B1.Width + ScaleX(8); B2.Top := B1.Top;
  B2.Width := ScaleX(110);
  B2.OnClick := @BrowseMapFolder;
  L := MakeLabel(MapPage, 'Maps: Bonus Map Pack (Containment, Warlock), Killtacular (Sanctuary, Turf) and Maptacular ' +
    '(Backwash, Elongation, Gemini, Relic, Terminal), about 430 MB. Blastacular was never on a disc: download it ' +
    'in the game through Xbox Live (Insignia).', B1.Top + B1.Height + ScaleY(16));
  MapVideos := TNewCheckBox.Create(MapPage);
  MapVideos.Parent := MapPage.Surface;
  MapVideos.Left := 0; MapVideos.Top := L.Top + L.Height + ScaleY(14);
  MapVideos.Width := MapPage.SurfaceWidth; MapVideos.Height := ScaleY(20);
  MapVideos.Caption := 'Also copy the bonus videos (about 2.8 GB)';
  MapVideos.Checked := ExpandConstant('{param:MAPVIDEOS|0}') = '1';
  L := MakeLabel(MapPage, 'Another Day at the Beach, Halo 2: Killtacular, the audio test, the Halo 2 announcement ' +
    'trailer and Halo E3 2000. Watch them on the EXTRAS page of Halo 2 Recomp Settings, which can also re-encode ' +
    'them to H.264 to save space.', MapVideos.Top + MapVideos.Height + ScaleY(6));

  { Optional: Uplift and District, the two maps only Halo 2 for Windows Vista had. They are built on this PC from the
    player's Vista disc and the game files just installed (nothing of them ships with Setup). }
  VistaPage := CreateCustomPage(MapPage.ID, 'Halo 2 Vista maps (optional)',
    'If you have Halo 2 for Windows Vista, Setup can add its two extra multiplayer maps.');
  L := MakeLabel(VistaPage, 'Halo 2 for Windows Vista disc: a disc image (.iso), the DVD drive, or a folder with its ' +
    'files (the installed PC game''s folder works too). Leave this empty to skip it.', 0);
  VistaEdit := TNewEdit.Create(VistaPage);
  VistaEdit.Parent := VistaPage.Surface;
  VistaEdit.Left := 0; VistaEdit.Top := L.Top + L.Height + ScaleY(4);
  VistaEdit.Width := VistaPage.SurfaceWidth;
  VistaEdit.Text := ExpandConstant('{param:VISTA|}');   { setup /VISTA=<image, drive or folder> }
  B1 := TNewButton.Create(VistaPage);
  B1.Parent := VistaPage.Surface;
  B1.Caption := 'Disc image...';
  B1.Left := 0; B1.Top := VistaEdit.Top + VistaEdit.Height + ScaleY(6);
  B1.Width := ScaleX(110);
  B1.OnClick := @BrowseVistaFile;
  B2 := TNewButton.Create(VistaPage);
  B2.Parent := VistaPage.Surface;
  B2.Caption := 'Folder...';
  B2.Left := B1.Left + B1.Width + ScaleX(8); B2.Top := B1.Top;
  B2.Width := ScaleX(110);
  B2.OnClick := @BrowseVistaFolder;
  L := MakeLabel(VistaPage, 'Maps: Uplift and District, about 140 MB. Setup converts them from your Vista disc for ' +
    'this game, which takes under a minute. Everyone in a match needs them to play them.', B1.Top + B1.Height + ScaleY(16));
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if UpdateMode and (CurPageID = SrcPage.ID) then
  begin
    WizardForm.PageNameLabel.Caption := 'Some game files were changed';
    WizardForm.PageDescriptionLabel.Caption := Format('%d file(s) in game_files are missing or not the disc''s own: ', [ChangedFiles]) + ChangedList +
      '. Select your disc to put them back, or leave this empty to keep them.';
  end;
  if UpdateMode and (CurPageID = UpdatePage.ID) then
  begin
    FillUpdatePage;
    if VerRel = 0 then RadioClick(nil) else WizardForm.NextButton.Caption := 'Update';
  end
  else if (CurPageID = wpFinished) and UpdateMode and UpdateOnly then
  begin
    if VerRel = 0 then
      WizardForm.FinishedLabel.Caption := 'Halo 2 Recomp ' + NewVer + ' was repaired.' + #13#10#13#10 +
        'Your game files, saves, settings and console identity were kept.'
    else
      WizardForm.FinishedLabel.Caption := 'Halo 2 Recomp was updated to version ' + NewVer + '.' + #13#10#13#10 +
        'Your game files, saves, settings and console identity were kept.';
  end
  else if (CurPageID = wpFinished) and (ImportError = '') then
    WizardForm.FinishedLabel.Caption := 'Halo 2 Recomp ' + NewVer + ' is installed.' + #13#10#13#10 +
      'Settings and controls: the Halo 2 Recomp Settings shortcut, or F1 in the game. ' +
      'For Xbox Live through Insignia, open Halo 2 Recomp Settings (config.exe), XBOX LIVE tab, first.';
  if (CurPageID = wpFinished) and WantMapPack and (MapError = '') then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'The Multiplayer Map Pack maps are installed.';
  if (CurPageID = wpFinished) and WantVista and (VistaError = '') then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'Uplift and District (Halo 2 Vista maps) are installed.';
  if (CurPageID = wpFinished) and WantTexturePack and TexturePackInstalled then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'The hi-res texture pack is installed in the textures folder and loads when the game starts.';
end;

function MapPackMemo(Space, NewLine: String): String;
begin
  Result := 'Multiplayer Map Pack maps from:' + NewLine + Space + Trim(MapEdit.Text);
  if MapVideos.Checked then Result := Result + NewLine + 'Bonus videos: copied (about 2.8 GB)';
end;

{ The "Ready to install" page says what is about to happen. }
function UpdateReadyMemo(Space, NewLine, MemoUserInfoInfo, MemoDirInfo, MemoTypeInfo, MemoComponentsInfo,
  MemoGroupInfo, MemoTasksInfo: String): String;
var
  S: String;
begin
  if UpdateMode and GameFilesPresent(WizardDirValue) then
  begin
    if VerRel = 0 then
      S := 'Repair Halo 2 Recomp ' + NewVer + ' in:'
    else
    begin
      S := 'Update Halo 2 Recomp';
      if OldVer <> '' then S := S + ' from version ' + OldVer;
      S := S + ' to version ' + NewVer + ' in:';
    end;
    S := S + NewLine + Space + WizardDirValue + NewLine + NewLine +
         'Only the program files are replaced. Your game files, saves, settings and console identity are kept.';
    if MovedVoices <> '' then
      S := S + NewLine + NewLine + 'Campaign voices to move to the Voices folder: ' + MovedVoices;
    if (ChangedFiles > 0) and (Trim(SrcEdit.Text) <> '') then
      S := S + NewLine + NewLine + 'Changed game files to put back from:' + NewLine + Space + Trim(SrcEdit.Text);
    if MemoTasksInfo <> '' then S := S + NewLine + NewLine + MemoTasksInfo;
    if WantMapPack then S := S + NewLine + NewLine + MapPackMemo(Space, NewLine);
    if WantVista then S := S + NewLine + NewLine + 'Halo 2 Vista maps from:' + NewLine + Space + Trim(VistaEdit.Text);
#ifdef HasTextures
    if WantTexturePack and TexturePackNeedsInstall then
      S := S + NewLine + NewLine + 'Hi-res texture pack: ' + TextureDownloadPlanText;
#endif
    Result := S;
  end else
  begin
    S := '';
    if MemoDirInfo <> '' then S := S + MemoDirInfo + NewLine + NewLine;
    S := S + 'Game files (about 4.7 GB) from:' + NewLine + Space + Trim(SrcEdit.Text) + NewLine;
    S := S + 'Title update 1.5: made from your disc' + NewLine;
    if MemoTasksInfo <> '' then S := S + NewLine + MemoTasksInfo + NewLine;
    if WantMapPack then S := S + NewLine + MapPackMemo(Space, NewLine) + NewLine;
    if WantVista then S := S + NewLine + 'Halo 2 Vista maps from:' + NewLine + Space + Trim(VistaEdit.Text) + NewLine;
#ifdef HasTextures
    if WantTexturePack and TexturePackNeedsInstall then
      S := S + NewLine + 'Hi-res texture pack: ' + TextureDownloadPlanText;
#endif
    Result := S;
  end;
end;

{ No disc is needed when the game files are already in the chosen folder, and no Map Pack disc when its maps are. }
function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := ((PageID = SrcPage.ID) and GameFilesPresent(WizardDirValue) and (ChangedFiles = 0)) or
            ((PageID = UpdatePage.ID) and not GameFilesPresent(WizardDirValue)) or
            ((PageID = MapPage.ID) and MapPacksPresent(RemoveBackslashUnlessRoot(WizardDirValue))) or
            ((PageID = VistaPage.ID) and VistaMapsPresent(RemoveBackslashUnlessRoot(WizardDirValue)));
end;

procedure CancelButtonClick(CurPageID: Integer; var Cancel, Confirm: Boolean);
begin
  if QuitNow then Confirm := False;      { Quit on the matching-version page: no "Exit Setup?" question }
#ifdef HasTextures
  TextureCancelButtonClick(Cancel, Confirm);
#endif
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if CurPageID = wpSelectDir then
  begin
    if not DirWritable(RemoveBackslashUnlessRoot(WizardDirValue)) then
    begin
      MsgBox('Setup cannot write to this folder. The game keeps its saves, settings and console identity inside its ' +
             'own folder, so choose one you can write to, such as C:\Games\Halo 2 Recomp (not Program Files).', mbError, MB_OK);
      Result := False;
      Exit;
    end;
    OldDir := RemoveBackslashUnlessRoot(WizardDirValue);
    UpdateMode := GameFilesPresent(OldDir);
    if UpdateMode then
    begin
      OldVer := InstalledVersion(OldDir);
      if OldVer <> '' then VerRel := CompareVer(OldVer, NewVer) else VerRel := -1;
      CheckGameFiles('--check', OldDir);
      if (ChangedFiles > 0) and (ExpandConstant('{param:SOURCE|}') = '') then SrcEdit.Text := '';   { asked, never assumed }
    end else
      ChangedFiles := 0;
  end;
  if UpdateMode and (VerRel = 0) and (CurPageID = UpdatePage.ID) and (QuitRadio <> nil) and QuitRadio.Checked then
  begin
    QuitNow := True;
    WizardForm.Close;
    Result := False;
    Exit;
  end;
  if (CurPageID = MapPage.ID) and WantMapPack and
     not (FileExists(Trim(MapEdit.Text)) or DirExists(Trim(MapEdit.Text))) then
  begin
    MsgBox('Select an existing Map Pack disc image or folder, or leave the box empty.', mbError, MB_OK);
    Result := False;
    Exit;
  end;
  if (CurPageID = VistaPage.ID) and WantVista and
     not (FileExists(Trim(VistaEdit.Text)) or DirExists(Trim(VistaEdit.Text))) then
  begin
    MsgBox('Select an existing Halo 2 Vista disc image, drive or folder, or leave the box empty.', mbError, MB_OK);
    Result := False;
    Exit;
  end;
  if (CurPageID = SrcPage.ID) and UpdateMode and (Trim(SrcEdit.Text) = '') then
    { changed files are kept as they are: a mod may be meant to be there }
  else if CurPageID = SrcPage.ID then
  begin
    if (Trim(SrcEdit.Text) = '') or not (FileExists(Trim(SrcEdit.Text)) or DirExists(Trim(SrcEdit.Text))) then
    begin
      MsgBox('Select an existing disc image or folder.', mbError, MB_OK);
      Result := False;
    end;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := '';
#ifdef HasTextures
  { The texture parts are downloaded and checked before anything is installed; new game files need room too. }
  if GameFilesPresent(RemoveBackslashUnlessRoot(WizardDirValue)) then
    Result := PrepareTexturePayload(104857600)
  else
    Result := PrepareTexturePayload(4800000000);
  { A failed or stopped download need not stop the game install (2026-12-18, the user): say why, and offer to go on
    without the pack. It can be downloaded later from the game (F1) or config.exe; an installed pack is kept. }
  if (Result <> '') and not WizardSilent then
    if MsgBox(Result + #13#10#13#10 +
              'Install Halo 2 Recomp without the hi-res texture pack?' + #13#10 +
              'You can download it later in the game (F1 menu) or in config.exe.' + #13#10#13#10 +
              'Choose No to go back and retry the download.', mbConfirmation, MB_YESNO) = IDYES then begin
      Log('Texture pack skipped after: ' + Result);
      TextureSkipped := True;
      Result := '';
    end;
#endif
end;

{ The importer's "PROGRESS done total" lines move the progress bar. }
var
  LastError: String;

procedure ImportLog(const S: String; const Error, FirstLine: Boolean);
var
  P, Q: Integer;
  Rest: String;
  Done, Total: Int64;
begin
  if Error then Exit;
  if Copy(S, 1, 9) = 'PROGRESS ' then
  begin
    Rest := Copy(S, 10, Length(S));
    P := Pos(' ', Rest);
    if P > 0 then
    begin
      Done := StrToInt64Def(Copy(Rest, 1, P - 1), 0);
      Total := StrToInt64Def(Copy(Rest, P + 1, Length(Rest)), 0);
      if Total > 0 then
      begin
        Q := Integer((Done * 1000) div Total);
        WizardForm.ProgressGauge.Max := 1000;
        WizardForm.ProgressGauge.Position := Q;
        WizardForm.FilenameLabel.Caption := Format('%d of %d MB', [Integer(Done div 1048576), Integer(Total div 1048576)]);
      end;
    end;
  end
  else if Copy(S, 1, 6) = 'ERROR ' then
    LastError := Copy(S, 7, Length(S))
  else
    Log(S);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
  Msg, Params: String;
begin
#ifdef HasTextures
  { An earlier official texture pack is not kept (2026-11-26, the user's rule): with the update
    unticked it is removed here; with it ticked the new revision replaces it (texture_download_code.iss). }
  if (CurStep = ssPostInstall) and TextureOlderPackInstalled and not WantTexturePack and not TextureSkipped then
  begin
    if DelTree(ExpandConstant('{app}\textures'), True, True, True) then
      Log('The earlier official texture pack was removed (the update was not chosen).')
    else
      Log('The earlier official texture pack could not be removed completely.');
  end;
#endif
  if CurStep = ssInstall then
  begin
    UpdateOnly := GameFilesPresent(ExpandConstant('{app}'));
    RestoreFiles := UpdateOnly and (ChangedFiles > 0) and (Trim(SrcEdit.Text) <> '');
    { the changed files' own disc is about to be copied: any voice files in the way are kept as a voice pack }
    if RestoreFiles then CheckGameFiles('--tidy-all', ExpandConstant('{app}'))
    else if UpdateOnly then CheckGameFiles('--tidy', ExpandConstant('{app}'));
  end;
  if (CurStep = ssPostInstall) and (RestoreFiles or not UpdateOnly) then
  begin
    WizardForm.StatusLabel.Caption := 'Copying and checking the game files from your disc (about 4.7 GB, a few minutes)...';
    WizardForm.FilenameLabel.Caption := '';
    WizardForm.ProgressGauge.Position := 0;
    LastError := '';
    Params := '"' + Trim(SrcEdit.Text) + '" "' + ExpandConstant('{app}\game_files') + '"';
    if not ExecAndLogOutput(ExpandConstant('{tmp}\halo2_import.exe'), Params, '', SW_SHOWNORMAL,
        ewWaitUntilTerminated, Code, @ImportLog) then
      Code := 99;
    if Code <> 0 then
    begin
      case Code of
        2: Msg := 'The disc image or folder could not be found.';
        3: Msg := 'That file is not an Xbox disc image.';
        4: Msg := 'That is not a supported Halo 2 disc (USA, Europe; Spain; Germany).';
        5: Msg := 'Some game files are missing or damaged. The dump may be incomplete.';
        6: Msg := 'The game files could not be written to the install folder.';
        7: Msg := 'Title update 1.5 could not be made from your disc''s files. Your disc image may be damaged.';
      else
        Msg := 'The game files could not be copied.';
      end;
      ImportError := Msg;
      if LastError <> '' then Log('importer: ' + LastError);
      if RestoreFiles then
        MsgBox(Msg + #13#10#13#10 + 'Halo 2 Recomp was updated, but the changed game files were not all put back. ' +
          'Run Setup again and select a correct disc image or folder.', mbError, MB_OK)
      else
      MsgBox(Msg + #13#10#13#10 + 'Halo 2 Recomp was installed but cannot start yet. ' +
        'Run Setup again with the same folder and select a correct disc image or folder.', mbError, MB_OK);
    end;
  end;
  if (CurStep = ssPostInstall) and WantMapPack and GameFilesPresent(ExpandConstant('{app}')) then
  begin
    if MapVideos.Checked then
      WizardForm.StatusLabel.Caption := 'Copying the Multiplayer Map Pack maps and videos from your disc...'
    else
      WizardForm.StatusLabel.Caption := 'Copying the Multiplayer Map Pack maps from your disc...';
    WizardForm.FilenameLabel.Caption := '';
    WizardForm.ProgressGauge.Position := 0;
    LastError := '';
    Params := '"' + Trim(MapEdit.Text) + '" "' + ExpandConstant('{app}\data') + '"';
    if MapVideos.Checked then Params := Params + ' --videos "' + ExpandConstant('{app}\extras') + '"';
    if not ExecAndLogOutput(ExpandConstant('{app}\halo2_mappack.exe'), Params, '', SW_SHOWNORMAL,
        ewWaitUntilTerminated, Code, @ImportLog) then
      Code := 99;
    if Code <> 0 then
    begin
      case Code of
        2: Msg := 'The Map Pack disc image or folder could not be found.';
        3: Msg := 'That file is not an Xbox disc image.';
        4: Msg := 'That is not the Halo 2 Multiplayer Map Pack disc.';
        5: Msg := 'Some Map Pack files are missing or damaged. The dump may be incomplete.';
        6: Msg := 'The Map Pack files could not be written to the install folder.';
      else
        Msg := 'The Map Pack files could not be copied.';
      end;
      MapError := Msg;
      if LastError <> '' then Log('map pack: ' + LastError);
      MsgBox(Msg + #13#10#13#10 + 'The game is installed and plays without them. You can add the Map Pack disc ' +
        'later on the EXTRAS page of Halo 2 Recomp Settings.', mbError, MB_OK);
    end;
  end;
  if (CurStep = ssPostInstall) and WantVista and GameFilesPresent(ExpandConstant('{app}')) then
  begin
    WizardForm.StatusLabel.Caption := 'Building Uplift and District from your Halo 2 Vista disc...';
    WizardForm.FilenameLabel.Caption := '';
    WizardForm.ProgressGauge.Position := 0;
    LastError := '';
    Params := '"' + RemoveBackslashUnlessRoot(Trim(VistaEdit.Text)) + '" "' + ExpandConstant('{app}\game_files\maps') + '" "' +
              ExpandConstant('{app}\data') + '"';
    if not ExecAndLogOutput(ExpandConstant('{app}\halo2_vista.exe'), Params, '', SW_SHOWNORMAL,
        ewWaitUntilTerminated, Code, @ImportLog) then
      Code := 99;
    if Code <> 0 then
    begin
      case Code of
        2: Msg := 'The Halo 2 Vista disc image, drive or folder could not be opened.';
        3: Msg := 'That is not the Halo 2 for Windows Vista disc (its maps folder was not found), or the game''s own maps are missing.';
        4: Msg := 'Uplift and District could not be converted from that disc.';
        6: Msg := 'The maps could not be written to the install folder.';
      else
        Msg := 'Uplift and District could not be built.';
      end;
      VistaError := Msg;
      if LastError <> '' then Log('vista maps: ' + LastError);
      MsgBox(Msg + #13#10#13#10 + 'The game is installed and plays without them. You can add them later on the ' +
        'EXTRAS page of Halo 2 Recomp Settings.', mbError, MB_OK);
    end;
  end;
#ifdef HasTextures
  if (CurStep = ssPostInstall) and GameFilesPresent(ExpandConstant('{app}')) then InstallTexturePack;
  if CurStep = ssDone then TextureFinishCacheChoice;
#endif
end;

#ifdef HasTextures
procedure DeinitializeSetup;
begin
  TextureCleanupOnExit;
end;
#endif

function GetCustomSetupExitCode: Integer;
begin
  Result := 0;
  if not GameFilesPresent(ExpandConstant('{app}')) or (WantTexturePack and not TexturePackInstalled) then
    Result := 1;
end;
