; Legacy Synth Wrapper installer (NSIS 3, Unicode)
; Installs the wrapper and builds the VSC3 engine from the user's own VSC3 CD and VSC323U.exe.
Unicode true
ManifestDPIAware true
RequestExecutionLevel admin
SetCompressor /SOLID lzma

!define PRODUCT "Legacy Synth Wrapper"
!define VERSION "1.1.7"
!define UNINSTKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\LegacySynthWrapper"
!define BUILD "..\build"

!include "MUI2.nsh"
!include "nsDialogs.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"
!include "FileFunc.nsh"

Name "${PRODUCT}"
OutFile "${BUILD}\LegacySynthWrapper-Setup-${VERSION}.exe"
InstallDir "$PROGRAMFILES32\Legacy Synth Wrapper"
InstallDirRegKey HKLM "Software\LegacySynthWrapper" "InstallDir"
BrandingText "${PRODUCT} ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "${PRODUCT}"
VIAddVersionKey "FileDescription" "${PRODUCT} Setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "Unofficial tool, not affiliated with Roland Corporation. No Roland files are included."

Var CdPath
Var FinishMsg
Var UpdPath
Var hCd
Var hUpd

!define MUI_ABORTWARNING
!define MUI_ICON "..\res\app.ico"
!define MUI_UNICON "..\res\app.ico"
!define MUI_COMPONENTSPAGE_NODESC
!define MUI_WELCOMEPAGE_TITLE "${PRODUCT} セットアップ"
!define MUI_WELCOMEPAGE_TEXT "お手持ちの Roland Virtual Sound Canvas 3（VSC3）を、Windows 10 / 11 で当時のまま動かすための非公式ツールです。$\r$\n$\r$\nVSC3 のファイルは変更せず、エミュレーション層の上で動かします。このセットアップに Roland のファイルは含まれていません。お手持ちの次のものから VSC3 を取り出してインストールします。$\r$\n$\r$\n  ・VSC3 の CD-ROM$\r$\n  ・VSC3 アップデータ VSC323U.exe（任意・推奨）"
!define MUI_PAGE_HEADER_TEXT "ご使用の前に"
!define MUI_PAGE_HEADER_SUBTEXT "Legacy Synth Wrapper についての大切なお知らせです。"
!define MUI_LICENSEPAGE_TEXT_TOP "以下の注意事項をお読みください。"
!define MUI_LICENSEPAGE_TEXT_BOTTOM "注意事項に同意する場合は「同意する」を押してください。同意しない場合はインストールできません。"
!insertmacro MUI_PAGE_LICENSE "${BUILD}\notice_utf16.txt"
!insertmacro MUI_PAGE_WELCOME
Page custom SourcePage SourcePageLeave
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_TITLE "インストールが完了しました"
!define MUI_FINISHPAGE_TEXT "$FinishMsg"
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_FUNCTION RunUnelevated
!define MUI_FINISHPAGE_RUN_TEXT "VSC を開始する（ヘルパーアイコンを常駐）"
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "README を開く"
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "Japanese"

Function RunUnelevated
	; start via Explorer so the synth runs with normal user rights (not as administrator)
	Exec '"$WINDIR\explorer.exe" "$INSTDIR\vscsynth.exe"'
FunctionEnd

; ---------------------------------------------------------------- source page
; VSC3 folder: first next to this setup (the folder itself, VSC3\, VSC\, or any sub folder with data1.hdr), then CD drives
Function DetectCd
	StrCpy $CdPath ""
	${If} ${FileExists} "$EXEDIR\data1.hdr"
		StrCpy $CdPath "$EXEDIR"
		Return
	${EndIf}
	${If} ${FileExists} "$EXEDIR\VSC3\data1.hdr"
		StrCpy $CdPath "$EXEDIR\VSC3"
		Return
	${EndIf}
	${If} ${FileExists} "$EXEDIR\VSC\data1.hdr"
		StrCpy $CdPath "$EXEDIR\VSC"
		Return
	${EndIf}
	FindFirst $1 $2 "$EXEDIR\*.*"
	${DoWhile} $2 != ""
		${If} $2 != "."
		${AndIf} $2 != ".."
			${If} ${FileExists} "$EXEDIR\$2\data1.hdr"
				StrCpy $CdPath "$EXEDIR\$2"
				${Break}
			${ElseIf} ${FileExists} "$EXEDIR\$2\VSC3\data1.hdr"
				StrCpy $CdPath "$EXEDIR\$2\VSC3"
				${Break}
			${EndIf}
		${EndIf}
		FindNext $1 $2
	${Loop}
	FindClose $1
	${If} $CdPath != ""
		Return
	${EndIf}
	StrCpy $0 68 ; 'D'
	${Do}
		IntFmt $1 "%c" $0
		${If} ${FileExists} "$1:\VSC3\data1.hdr"
			StrCpy $CdPath "$1:\VSC3"
			${Break}
		${ElseIf} ${FileExists} "$1:\VSC\data1.hdr"
			StrCpy $CdPath "$1:\VSC"
			${Break}
		${EndIf}
		IntOp $0 $0 + 1
	${LoopUntil} $0 > 90
FunctionEnd

; updater: VSC323U.exe next to this setup or in a sub folder
Function DetectUpd
	${If} ${FileExists} "$EXEDIR\VSC323U.exe"
		StrCpy $UpdPath "$EXEDIR\VSC323U.exe"
		Return
	${EndIf}
	FindFirst $1 $2 "$EXEDIR\*.*"
	${DoWhile} $2 != ""
		${If} $2 != "."
		${AndIf} $2 != ".."
		${AndIf} ${FileExists} "$EXEDIR\$2\VSC323U.exe"
			StrCpy $UpdPath "$EXEDIR\$2\VSC323U.exe"
			${Break}
		${EndIf}
		FindNext $1 $2
	${Loop}
	FindClose $1
FunctionEnd

Function SourcePage
	!insertmacro MUI_HEADER_TEXT "VSC3 の取り出し元" "お手持ちの VSC3 CD とアップデータを指定してください。"
	${If} $CdPath == ""
		Call DetectCd
	${EndIf}
	${If} $UpdPath == ""
		Call DetectUpd
	${EndIf}
	nsDialogs::Create 1018
	Pop $0
	${NSD_CreateLabel} 0 0 100% 24u "VSC3 の CD-ROM（ドライブ、または CD 内の VSC3 フォルダ。CD の中身をコピーしたフォルダでも可）"
	Pop $0
	${NSD_CreateText} 0 26u 82% 13u "$CdPath"
	Pop $hCd
	${NSD_CreateButton} 84% 25u 16% 15u "参照..."
	Pop $0
	${NSD_OnClick} $0 BrowseCd
	${NSD_CreateLabel} 0 52u 100% 24u "VSC3 アップデータ VSC323U.exe（任意。指定するとバージョン 3.23 のエンジンを使います。推奨）"
	Pop $0
	${NSD_CreateText} 0 78u 82% 13u "$UpdPath"
	Pop $hUpd
	${NSD_CreateButton} 84% 77u 16% 15u "参照..."
	Pop $0
	${NSD_OnClick} $0 BrowseUpd
	${NSD_CreateLabel} 0 104u 100% 36u "※ CD からは波形データ（vsc88pro / vsc88 / vsc55.dat）とエンジンを取り出します。元の CD・ファイルは変更しません。"
	Pop $0
	nsDialogs::Show
FunctionEnd

Function BrowseCd
	${NSD_GetText} $hCd $0
	nsDialogs::SelectFolderDialog "VSC3 の CD-ROM（または VSC3 フォルダ）を選択" "$0"
	Pop $0
	${If} $0 != error
		${NSD_SetText} $hCd "$0"
	${EndIf}
FunctionEnd

Function BrowseUpd
	nsDialogs::SelectFileDialog open "" "VSC3 アップデータ (VSC323U.exe)|VSC323U.exe|実行ファイル (*.exe)|*.exe"
	Pop $0
	${If} $0 != ""
		${NSD_SetText} $hUpd "$0"
	${EndIf}
FunctionEnd

Function SourcePageLeave
	${NSD_GetText} $hCd $CdPath
	${NSD_GetText} $hUpd $UpdPath
	${If} $CdPath == ""
	${OrIfNot} ${FileExists} "$CdPath\*.*"
		MessageBox MB_ICONEXCLAMATION "VSC3 の CD-ROM（または VSC3 フォルダ）を指定してください。"
		Abort
	${EndIf}
	${If} $UpdPath != ""
	${AndIfNot} ${FileExists} "$UpdPath"
		MessageBox MB_ICONEXCLAMATION "アップデータのファイルが見つかりません。$\r$\n$UpdPath"
		Abort
	${EndIf}
	${If} $UpdPath == ""
		MessageBox MB_YESNO|MB_ICONQUESTION "アップデータ（VSC323U.exe）が指定されていません。$\r$\nCD の VSC 3.2 エンジンでインストールしますか？$\r$\n（3.23 では一部の不具合が修正されています）" IDYES +2
		Abort
	${EndIf}
FunctionEnd

; ---------------------------------------------------------------- install
Section "Legacy Synth Wrapper 本体（必須）" SecMain
	SectionIn RO
	; reinstall: the shortcuts are created again by the sections below
	SetShellVarContext all
	RMDir /r "$SMPROGRAMS\${PRODUCT}"
	Delete "$DESKTOP\VSC パネル.lnk"
	SetDetailsPrint both
	SetOutPath "$INSTDIR"
	; stop a running instance (reinstall)
	${If} ${FileExists} "$INSTDIR\vsc3setup.exe"
		nsExec::ExecToLog '"$INSTDIR\vsc3setup.exe" stop'
		Pop $0
	${EndIf}
	File "${BUILD}\vscsynth.exe"
	File "${BUILD}\vsc3setup.exe"
	File "${BUILD}\vscenv.dll"
	File "${BUILD}\vscrun.exe"
	File "..\doc\README.txt"
	File "..\doc\LICENSES.txt"
	File "..\doc\SOURCES.txt"
	File "..\doc\NOTICE.txt"
	SetOutPath "$INSTDIR\LICENSES"
	File "..\doc\LICENSES\LGPL-2.1.txt"
	SetOutPath "$INSTDIR"

	DetailPrint "VSC3 を取り出しています..."
	nsExec::ExecToLog '"$INSTDIR\vsc3setup.exe" extract "$CdPath" "$UpdPath" "$INSTDIR\engine"'
	Pop $0
	${If} $0 != 0
		DetailPrint "VSC3 の取り出しに失敗しました（$0）"
		MessageBox MB_ICONSTOP "VSC3 の取り出しに失敗したため、インストールを中止します。"
		RMDir /r "$INSTDIR\engine"
		RMDir /r "$INSTDIR\panel"
		Abort
	${EndIf}

	DetailPrint "MIDI ドライバをコピーしています..."
	${If} ${RunningX64}
		${DisableX64FSRedirection}
		IfFileExists "$SYSDIR\lsynwrap.dll" 0 +3
			Rename "$SYSDIR\lsynwrap.dll" "$SYSDIR\lsynwrap.old"
			Delete /REBOOTOK "$SYSDIR\lsynwrap.old"
		SetOutPath "$SYSDIR"
		File "/oname=lsynwrap.dll" "${BUILD}\vscmidi_x86_64.dll"
		${EnableX64FSRedirection}
		IfFileExists "$WINDIR\SysWOW64\lsynwrap.dll" 0 +3
			Rename "$WINDIR\SysWOW64\lsynwrap.dll" "$WINDIR\SysWOW64\lsynwrap.old"
			Delete /REBOOTOK "$WINDIR\SysWOW64\lsynwrap.old"
		SetOutPath "$WINDIR\SysWOW64"
		File "/oname=lsynwrap.dll" "${BUILD}\vscmidi_i686.dll"
	${Else}
		IfFileExists "$SYSDIR\lsynwrap.dll" 0 +3
			Rename "$SYSDIR\lsynwrap.dll" "$SYSDIR\lsynwrap.old"
			Delete /REBOOTOK "$SYSDIR\lsynwrap.old"
		SetOutPath "$SYSDIR"
		File "/oname=lsynwrap.dll" "${BUILD}\vscmidi_i686.dll"
	${EndIf}
	SetOutPath "$INSTDIR"

	DetailPrint "MIDI ドライバを登録しています..."
	nsExec::ExecToLog '"$INSTDIR\vsc3setup.exe" register "$INSTDIR"'
	Pop $0
	; vsc3setup.exe has already explained a failure (which slots are in use)
	StrCpy $FinishMsg "アプリの MIDI 出力に「Legacy Synth Wrapper」または「Legacy Synth Wrapper MT-32」を選ぶと VSC3 で鳴ります。$\r$\n$\r$\nサインイン時に VSC のヘルパーアイコンが常駐します。"
	${If} $0 != 0
		StrCpy $FinishMsg "インストールは完了しましたが、MIDI ポートは登録していません（Windows の MIDI ドライバ枠 midi2〜midi9 に空きがないため）。$\r$\n$\r$\nVSC パネルのプレイヤーとしては使えます。アプリから使うには、使っていない MIDI ドライバをアンインストールしてから、セットアップをもう一度実行してください。"
	${EndIf}

	; at sign-in, as Roland's setup registered VSC's helper icon (vsc32cnf.exe) under Run
	WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "LegacySynthWrapper" '"$INSTDIR\vscsynth.exe" /bg'

	; uninstaller + Apps & features entry
	WriteUninstaller "$INSTDIR\uninstall.exe"
	${If} ${RunningX64}
		SetRegView 64
	${EndIf}
	WriteRegStr HKLM "${UNINSTKEY}" "DisplayName" "${PRODUCT}"
	WriteRegStr HKLM "${UNINSTKEY}" "DisplayVersion" "${VERSION}"
	WriteRegStr HKLM "${UNINSTKEY}" "Publisher" "Legacy Synth Wrapper contributors"
	WriteRegStr HKLM "${UNINSTKEY}" "DisplayIcon" "$INSTDIR\vscsynth.exe"
	WriteRegStr HKLM "${UNINSTKEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
	WriteRegStr HKLM "${UNINSTKEY}" "InstallLocation" "$INSTDIR"
	WriteRegDWORD HKLM "${UNINSTKEY}" "NoModify" 1
	WriteRegDWORD HKLM "${UNINSTKEY}" "NoRepair" 1
	${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
	WriteRegDWORD HKLM "${UNINSTKEY}" "EstimatedSize" $0
	SetRegView 32
SectionEnd

Section "スタートメニューにショートカットを作成" SecStartMenu
	SetShellVarContext all
	CreateDirectory "$SMPROGRAMS\${PRODUCT}"
	${If} ${FileExists} "$INSTDIR\panel\Vsc88.exe"
		CreateShortCut "$SMPROGRAMS\${PRODUCT}\VSC パネル.lnk" "$INSTDIR\vscsynth.exe" "/panel" "$INSTDIR\panel\Vsc88.exe" 0
	${EndIf}
	CreateShortCut "$SMPROGRAMS\${PRODUCT}\VSC の設定.lnk" "$INSTDIR\vscsynth.exe" "/setup" "$INSTDIR\vscsynth.exe" 0
	CreateShortCut "$SMPROGRAMS\${PRODUCT}\Legacy Synth Wrapper の設定.lnk" "$INSTDIR\vscsynth.exe" "/config" "$INSTDIR\vscsynth.exe" 0
	CreateShortCut "$SMPROGRAMS\${PRODUCT}\README.lnk" "$INSTDIR\README.txt"
	CreateShortCut "$SMPROGRAMS\${PRODUCT}\アンインストール.lnk" "$INSTDIR\uninstall.exe"
SectionEnd

Section "デスクトップに VSC パネルのショートカットを作成" SecDesktop
	SetShellVarContext all
	${If} ${FileExists} "$INSTDIR\panel\Vsc88.exe"
		CreateShortCut "$DESKTOP\VSC パネル.lnk" "$INSTDIR\vscsynth.exe" "/panel" "$INSTDIR\panel\Vsc88.exe" 0
	${EndIf}
SectionEnd

; ---------------------------------------------------------------- uninstall
Section "Uninstall"
	SetShellVarContext all
	nsExec::ExecToLog '"$INSTDIR\vsc3setup.exe" stop'
	Pop $0
	nsExec::ExecToLog '"$INSTDIR\vsc3setup.exe" unregister'
	Pop $0
	DeleteRegValue HKLM "Software\Microsoft\Windows\CurrentVersion\Run" "LegacySynthWrapper"
	Delete "$DESKTOP\VSC パネル.lnk"
	${If} ${RunningX64}
		${DisableX64FSRedirection}
		Delete /REBOOTOK "$SYSDIR\lsynwrap.dll"
		Delete /REBOOTOK "$SYSDIR\lsynwrap.old"
		${EnableX64FSRedirection}
		Delete /REBOOTOK "$WINDIR\SysWOW64\lsynwrap.dll"
		Delete /REBOOTOK "$WINDIR\SysWOW64\lsynwrap.old"
	${Else}
		Delete /REBOOTOK "$SYSDIR\lsynwrap.dll"
		Delete /REBOOTOK "$SYSDIR\lsynwrap.old"
	${EndIf}
	RMDir /r "$INSTDIR\engine"
	RMDir /r "$INSTDIR\panel"
	Delete "$INSTDIR\vscenv.dll"
	Delete "$INSTDIR\vscrun.exe"
	Delete "$INSTDIR\SOURCES.txt"
	Delete "$INSTDIR\NOTICE.txt"
	RMDir /r "$INSTDIR\LICENSES"
	Delete "$INSTDIR\vscsynth.exe"
	Delete "$INSTDIR\vscsynth.log"
	Delete "$INSTDIR\vsc3setup.exe"
	Delete "$INSTDIR\README.txt"
	Delete "$INSTDIR\LICENSES.txt"
	Delete "$INSTDIR\uninstall.exe"
	RMDir "$INSTDIR"
	RMDir /r "$SMPROGRAMS\${PRODUCT}"
	Delete "$DESKTOP\Legacy Synth Wrapper.lnk"
	SetShellVarContext current
	RMDir /r "$SMPROGRAMS\${PRODUCT}"
	Delete "$DESKTOP\Legacy Synth Wrapper.lnk"
	SetShellVarContext all
	${If} ${RunningX64}
		SetRegView 64
	${EndIf}
	DeleteRegKey HKLM "${UNINSTKEY}"
	SetRegView 32
SectionEnd
