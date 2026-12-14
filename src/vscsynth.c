// vscsynth.exe : starts VSC's own start-up program (vsc32cnf.exe, the helper icon) with the emulation layer,
// as Windows did at log-on (env/attach.c, env/attach_main.c, host.c). The host inside it receives MIDI from
// vscmidi.dll (any app, 32/64-bit) through shared memory.
// command line:
//   vscsynth.exe            start (log-on, Run key)
//   vscsynth.exe /bg        the same, without message boxes (started by the MIDI driver when needed)
//   vscsynth.exe /panel     open the VSC panel
//   vscsynth.exe /setup     open VSC's own settings (vsc32cnf.cpl) in the running host
//   vscsynth.exe /config    Legacy Synth Wrapper settings (options of the MT-32 map port, VSC3 start / restart / exit)
//   vscsynth.exe /panelclose  close the VSC panel (the host returns to VSC's resident program)
//   vscsynth.exe /quit      ask a running instance to exit (setup, uninstall)
#define _WIN32_WINNT 0x0601
#define WINVER 0x0601
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "ipc.h"

#include "env/env.h"
FILE *env_logf; int env_verbose = 1;
void env_log(const char *fmt, ...) { if (!env_logf) return; va_list a; va_start(a, fmt); vfprintf(env_logf, fmt, a); va_end(a); fflush(env_logf); }
static char g_dir[MAX_PATH], g_logDir[MAX_PATH];
static int g_bgMode;
static int fail(const WCHAR *msg) { char u[1024]; WideCharToMultiByte(CP_UTF8, 0, msg, -1, u, sizeof u, 0, 0); env_log("[vscsynth] %s\n", u); if (!g_bgMode) MessageBoxW(0, msg, VSCW_PRODUCT, MB_ICONERROR); return 1; }


// ---------------- Legacy Synth Wrapper settings (/config) ----------------
typedef struct { const WCHAR *reg, *title, *desc; DWORD def; } CFG_ITEM;
static const CFG_ITEM g_items[] = {
	{ L"Mt32IgnoreAllSoundOff", L"All Sound Off（CC#120）を無視する",
	  L"MT-32 は CC#120 を受け付けません。演奏停止時も最後の音の余韻が残ります。", 0 },
	{ L"Mt32Channels", L"MT-32 の MIDI チャンネル配置にする",
	  L"パート1〜8 を ch2〜9、リズムを ch10 で受け、それ以外のチャンネルは無視します。", 0 },
	{ L"Mt32SysEx", L"MT-32 の SysEx を変換して使う",
	  L"リバーブ、マスター音量、チャンネル配置、パートとリズムの設定、音色の割り当てを VSC で再現します。\n独自に作られた音色（音色データ）は再現できません。", 0 },
	{ L"Mt32Pan", L"パンの向きを MT-32 と同じにする",
	  L"MT-32 はパン（CC#10）の左右が GM と逆です。MT-32 向けの曲で左右が逆に聞こえるときに使います。", 0 },
	{ L"PanelMt32", L"VSC パネル内蔵の MIDI プレイヤーを MT-32 モードで鳴らす",
	  L"VSC パネル内蔵の MIDI プレイヤー（とコントローラー）の音を、MT-32 ポートと同じ設定で鳴らします。\n「MT-32 に近づけるオプション」でチェックした項目も反映されます。オフでは通常の VSC として鳴ります。", 0 },
	{ L"CleanShortMsg", L"MIDI メッセージの不要なデータを取り除く（推奨）",
	  L"一部のプレイヤーが MIDI メッセージの使われない部分に残すデータを取り除き、VSC3 の強制終了を防ぎます。\nオフにすると、受け取ったまま VSC3 に渡します。再生中のアプリにも約1秒で反映されます。", 1 },
};
// tabs of the settings window: items first..first+n-1 (a tab with n = 0 is the VSC3 engine tab)
static const struct { int first, n; const WCHAR *tab, *title; } g_tabs[] = {
	{ 0, 4, L"MT-32 ポート", L"MT-32 に近づけるオプション（「Legacy Synth Wrapper MT-32」ポート）" },
	{ 4, 2, L"VSC パネル内蔵プレイヤー・共通", 0 },
	{ 0, 0, L"VSC3 とパネル", L"Virtual Sound Canvas 3（VSC3）" },
};
#define NTABS (int)(sizeof g_tabs / sizeof g_tabs[0])
#define CFG_MT32_N 4   // items of the first group (MT-32 options)
#define CFG_N (int)(sizeof g_items / sizeof g_items[0])
#define ID_ALLOFF 3
#define ID_RESTART 4
#define ID_EXIT 5
#define ID_START 6
#define ID_PANEL_SHOW 8
#define ID_PANEL_HIDE 9
#define ID_TAB 7
#define WM_ENGINE_DONE (WM_APP + 1)
static HWND g_chk[CFG_N], g_status, g_btnRestart, g_btnExit, g_btnStart, g_tab, g_pstatus, g_btnShow, g_btnHide;
static int g_busy;
static HFONT g_font, g_bold;
static int g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }
static DWORD cfg_get(const CFG_ITEM *it) { DWORD v = it->def, sz = sizeof v; RegGetValueW(HKEY_CURRENT_USER, VSCW_REGKEY, it->reg, RRF_RT_REG_DWORD, 0, &v, &sz); return v; }
static void cfg_save(void) {
	for (int i = 0; i < CFG_N; i++) { DWORD v = SendMessageW(g_chk[i], BM_GETCHECK, 0, 0) == BST_CHECKED; RegSetKeyValueW(HKEY_CURRENT_USER, VSCW_REGKEY, g_items[i].reg, REG_DWORD, &v, sizeof v); }
	HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_CONFIG_EVENT); if (e) { SetEvent(e); CloseHandle(e); }   // a running host applies them now
}
static HWND ctl(HWND p, const WCHAR *cls, const WCHAR *txt, DWORD st, int x, int y, int w, int h, int id, HFONT f) {
	HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(w), S(h), p, (HMENU)(INT_PTR)id, GetModuleHandleW(0), 0);
	SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
	return c;
}

// VSC3 engine (the host: VSC's start-up program, or the VSC panel while it is open) - restart / exit
static int host_running(void);
static void status_update(void) {
	int run = host_running();
	SetWindowTextW(g_status, run ? L"状態：VSC3 は動作中です" : L"状態：VSC3 は終了しています");
	EnableWindow(g_btnStart, !g_busy && !run); EnableWindow(g_btnRestart, !g_busy && run); EnableWindow(g_btnExit, !g_busy && run);
	int pan = FindWindowA(0, "Roland VSC Panel") != 0;
	SetWindowTextW(g_pstatus, pan ? L"状態：パネルを表示しています" : L"状態：パネルは閉じています");
	EnableWindow(g_btnShow, !g_busy && !pan); EnableWindow(g_btnHide, !g_busy && pan);
}
/* the VSC panel is closed as its own close does it (WM_CLOSE); the host then returns to VSC's resident program */
static int panel_close(void) {
	HWND w = FindWindowA(0, "Roland VSC Panel");
	if (!w) return 1;
	PostMessageW(w, WM_CLOSE, 0, 0);
	for (int i = 0; i < 300 && FindWindowA(0, "Roland VSC Panel"); i++) Sleep(100);   // the panel may take a while to close
	if (FindWindowA(0, "Roland VSC Panel")) return 0;
	for (int i = 0; i < 300 && !host_running(); i++) Sleep(100);   // the resident host starts again
	return 1;
}
static int host_stop(void) {
	HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_QUIT_EVENT); if (q) { SetEvent(q); CloseHandle(q); }
	for (int i = 0; i < 150 && host_running(); i++) Sleep(100);
	return !host_running();
}
static DWORD WINAPI engine_thread(LPVOID p) {
	HWND h = p; int id = (int)GetWindowLongPtrW(h, GWLP_USERDATA), ok = 1;
	int start = id == ID_RESTART || id == ID_START;
	// while the engine is replaced, the MIDI driver of playing applications waits instead of starting one itself
	HANDLE sw = start ? CreateMutexW(0, FALSE, VSCW_SWITCH_MUTEX) : 0;
	if (id == ID_PANEL_SHOW || id == ID_PANEL_HIDE) {
		if (id == ID_PANEL_HIDE) ok = panel_close();
		else {
			char exe[MAX_PATH], dir[MAX_PATH]; GetModuleFileNameA(0, exe, MAX_PATH); strcpy(dir, exe); *strrchr(dir, '\\') = 0;
			char line[MAX_PATH + 16]; snprintf(line, sizeof line, "\"%s\" /panel", exe);
			STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
			ok = CreateProcessA(exe, line, 0, 0, FALSE, 0, 0, dir, &si, &pi);
			if (ok) { WaitForSingleObject(pi.hProcess, 60000); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); ok = FindWindowA(0, "Roland VSC Panel") != 0; }
		}
		PostMessageW(h, WM_ENGINE_DONE, ok, 0);
		return 0;
	}
	if (id != ID_START) ok = host_stop();
	if (ok && start && !host_running()) {
		char exe[MAX_PATH], dir[MAX_PATH]; GetModuleFileNameA(0, exe, MAX_PATH); strcpy(dir, exe); *strrchr(dir, '\\') = 0;
		char line[MAX_PATH + 8]; snprintf(line, sizeof line, "\"%s\"", exe);
		STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
		ok = CreateProcessA(exe, line, 0, 0, FALSE, 0, 0, dir, &si, &pi);
		if (ok) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); for (int i = 0; i < 300 && !host_running(); i++) Sleep(100); Sleep(500); ok = host_running(); }
	}
	if (sw) CloseHandle(sw);
	PostMessageW(h, WM_ENGINE_DONE, ok, 0);
	return 0;
}

// each tab is a page window over the tab's display area: its controls report to the settings window
static HWND g_pg[NTABS], g_main;
static LRESULT CALLBACK page_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
	if (msg == WM_COMMAND || msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN || msg == WM_NOTIFY) return SendMessageW(g_main, msg, wp, lp);
	return DefWindowProcW(h, msg, wp, lp);
}
static void show_tab(int t) { for (int i = 0; i < NTABS; i++) ShowWindow(g_pg[i], i == t ? SW_SHOW : SW_HIDE); }
#define TAB_X 10
#define TAB_Y 10
#define TAB_W 632
#define TAB_H 344
static int layout(HWND h) {
	g_main = h;
	WNDCLASSW pc = {0}; pc.lpfnWndProc = page_proc; pc.hInstance = GetModuleHandleW(0); pc.lpszClassName = L"LegacySynthWrapperPage";
	pc.hCursor = LoadCursor(0, IDC_ARROW); pc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
	RegisterClassW(&pc);
	g_tab = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP, S(TAB_X), S(TAB_Y), S(TAB_W), S(TAB_H), h, (HMENU)ID_TAB, GetModuleHandleW(0), 0);
	SendMessageW(g_tab, WM_SETFONT, (WPARAM)g_font, TRUE);
	for (int t = 0; t < NTABS; t++) { TCITEMW ti = { TCIF_TEXT }; ti.pszText = (WCHAR *)g_tabs[t].tab; SendMessageW(g_tab, TCM_INSERTITEMW, t, (LPARAM)&ti); }
	RECT rc; GetClientRect(g_tab, &rc); SendMessageW(g_tab, TCM_ADJUSTRECT, FALSE, (LPARAM)&rc);
	const int w = MulDiv(rc.right - rc.left, 96, g_dpi) - 16, x0 = 8;
	for (int t = 0; t < NTABS; t++) {
		HWND pg = g_pg[t] = CreateWindowExW(WS_EX_CONTROLPARENT, pc.lpszClassName, L"", WS_CHILD, S(TAB_X) + rc.left, S(TAB_Y) + rc.top, rc.right - rc.left, rc.bottom - rc.top, h, 0, pc.hInstance, 0);
		SetWindowPos(pg, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		int y = 8;
		if (t == 0) {
			ctl(pg, L"STATIC", L"すべてオフのとき SC-55 の MT-32 モード相当です。チェックを入れると MT-32 本来の動作に近づきます。\n「Legacy Synth Wrapper」ポートには影響しません。", 0, x0 + 4, y, w - 8, 34, 0, g_font);
			y += 40;
		}
		if (g_tabs[t].n) {
			for (int i = g_tabs[t].first; i < g_tabs[t].first + g_tabs[t].n; i++) {
				// the second tab holds two settings of different scope: each gets its own frame
				if (t == 1) { ctl(pg, L"BUTTON", i == 4 ? L"VSC パネル内蔵の MIDI プレイヤー" : L"すべてのポート", BS_GROUPBOX, x0, y, w, 92, 0, g_font); y += 22; }
				g_chk[i] = ctl(pg, L"BUTTON", g_items[i].title, BS_AUTOCHECKBOX | WS_TABSTOP, x0 + 12, y, w - 24, 22, 100 + i, g_bold);
				SendMessageW(g_chk[i], BM_SETCHECK, cfg_get(&g_items[i]) ? BST_CHECKED : BST_UNCHECKED, 0);
				ctl(pg, L"STATIC", g_items[i].desc, 0, x0 + 32, y + 23, w - 40, 34, 0, g_font);
				y += t == 1 ? 82 : 60;
			}
			if (t == 0) ctl(pg, L"BUTTON", L"すべてオフ（SC-55 相当）", WS_TABSTOP, x0 + 12, y, 200, 28, ID_ALLOFF, g_font);
		} else {
			ctl(pg, L"BUTTON", g_tabs[t].title, BS_GROUPBOX, x0, y, w, 100, 0, g_font);
			y += 26;
			g_btnStart = ctl(pg, L"BUTTON", L"VSC3 を起動", WS_TABSTOP, x0 + 14, y, 120, 28, ID_START, g_font);
			g_btnRestart = ctl(pg, L"BUTTON", L"VSC3 を再起動", WS_TABSTOP, x0 + 144, y, 120, 28, ID_RESTART, g_font);
			g_btnExit = ctl(pg, L"BUTTON", L"VSC3 を終了", WS_TABSTOP, x0 + 274, y, 120, 28, ID_EXIT, g_font);
			g_status = ctl(pg, L"STATIC", L"", SS_CENTERIMAGE, x0 + 408, y, w - 418, 28, 0, g_font);
			ctl(pg, L"STATIC", L"再起動・終了のとき、VSC パネルが開いていればパネルも閉じます。終了しても、MIDI を送るアプリが\nあれば VSC3 は自動で起動します（音色などの設定は、そのアプリが送った内容で戻ります）。", 0, x0 + 14, y + 36, w - 28, 36, 0, g_font);
			y += 108;
			ctl(pg, L"BUTTON", L"VSC パネル", BS_GROUPBOX, x0, y, w, 110, 0, g_font);
			y += 26;
			g_btnShow = ctl(pg, L"BUTTON", L"パネルを表示", WS_TABSTOP, x0 + 14, y, 120, 28, ID_PANEL_SHOW, g_font);
			g_btnHide = ctl(pg, L"BUTTON", L"パネルを閉じる", WS_TABSTOP, x0 + 144, y, 120, 28, ID_PANEL_HIDE, g_font);
			g_pstatus = ctl(pg, L"STATIC", L"", SS_CENTERIMAGE, x0 + 278, y, w - 288, 28, 0, g_font);
			ctl(pg, L"STATIC", L"再生中のアプリの音色などの設定は、パネルを開閉しても引き継がれます。タスクトレイのアイコンを\n表示するかどうかは、VSC の設定（VSC3 本体の設定）に従います。ボタンはすぐに実行されます。", 0, x0 + 14, y + 36, w - 28, 36, 0, g_font);
			status_update();
		}
	}
	show_tab(0);
	int y = TAB_Y + TAB_H + 12;
	ctl(h, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, TAB_X + TAB_W - 210, y, 100, 28, IDOK, g_font);
	ctl(h, L"BUTTON", L"キャンセル", WS_TABSTOP, TAB_X + TAB_W - 100, y, 100, 28, IDCANCEL, g_font);
	return y + 28 + 12;
}
static LRESULT CALLBACK cfg_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
	if (msg == WM_CREATE) {
		int ch = layout(h);
		RECT r = { 0, 0, S(TAB_X * 2 + TAB_W), S(ch) };
		AdjustWindowRect(&r, GetWindowLongW(h, GWL_STYLE), FALSE);
		SetWindowPos(h, 0, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
		SetTimer(h, 1, 1000, 0);
		return 0;
	}
	if (msg == WM_TIMER) { if (!g_busy) status_update(); return 0; }
	if (msg == WM_NOTIFY && ((NMHDR *)lp)->idFrom == ID_TAB && ((NMHDR *)lp)->code == TCN_SELCHANGE) { show_tab((int)SendMessageW(g_tab, TCM_GETCURSEL, 0, 0)); return 0; }
	if (msg == WM_COMMAND) {
		int id = LOWORD(wp);
		if (id == IDOK) { cfg_save(); DestroyWindow(h); }
		else if (id == IDCANCEL) DestroyWindow(h);
		else if (id == ID_ALLOFF) for (int i = 0; i < CFG_MT32_N; i++) SendMessageW(g_chk[i], BM_SETCHECK, BST_UNCHECKED, 0);
		else if (id == ID_START || id == ID_RESTART || id == ID_EXIT || id == ID_PANEL_SHOW || id == ID_PANEL_HIDE) {
			g_busy = 1; status_update();
			if (id == ID_PANEL_SHOW || id == ID_PANEL_HIDE) SetWindowTextW(g_pstatus, id == ID_PANEL_SHOW ? L"状態：パネルを開いています…" : L"状態：パネルを閉じています…");
			else SetWindowTextW(g_status, id == ID_START ? L"状態：VSC3 を起動しています…" : id == ID_RESTART ? L"状態：VSC3 を再起動しています…" : L"状態：VSC3 を終了しています…");
			SetWindowLongPtrW(h, GWLP_USERDATA, id);
			HANDLE t = CreateThread(0, 0, engine_thread, h, 0, 0); if (t) CloseHandle(t);
		}
		return 0;
	}
	if (msg == WM_ENGINE_DONE) {
		int id = (int)GetWindowLongPtrW(h, GWLP_USERDATA);
		g_busy = 0; status_update();
		if (!wp && (id == ID_PANEL_SHOW || id == ID_PANEL_HIDE)) MessageBoxW(h, id == ID_PANEL_SHOW ? L"VSC パネルを表示できませんでした。\n詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth_start.log を確認してください。" : L"VSC パネルを閉じられませんでした。", VSCW_PRODUCT, MB_ICONWARNING);
		else if (!wp) MessageBoxW(h, id == ID_EXIT ? L"VSC3 を終了できませんでした。" : id == ID_START ? L"VSC3 を起動できませんでした。\n詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth.log を確認してください。" : L"VSC3 を再起動できませんでした。\n詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth.log を確認してください。", VSCW_PRODUCT, MB_ICONWARNING);
		return 0;
	}
	if (msg == WM_CLOSE) { DestroyWindow(h); return 0; }
	if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
	if (msg == WM_CTLCOLORSTATIC) { SetBkMode((HDC)wp, TRANSPARENT); return (LRESULT)GetSysColorBrush(COLOR_BTNFACE); }
	return DefWindowProcW(h, msg, wp, lp);
}
static int do_config(HINSTANCE hi) {
	HWND prev = FindWindowW(L"LegacySynthWrapperConfig", 0); if (prev) { SetForegroundWindow(prev); return 0; }
	BOOL (WINAPI *aware)(void) = (void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDPIAware"); if (aware) aware();
	INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_TAB_CLASSES }; InitCommonControlsEx(&icc);
	HDC dc = GetDC(0); g_dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(0, dc);
	NONCLIENTMETRICSW nm = { sizeof nm }; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
	g_font = CreateFontIndirectW(&nm.lfMessageFont);
	nm.lfMessageFont.lfWeight = FW_BOLD; g_bold = CreateFontIndirectW(&nm.lfMessageFont);
	WNDCLASSW wc = {0}; wc.lpfnWndProc = cfg_proc; wc.hInstance = hi; wc.lpszClassName = L"LegacySynthWrapperConfig";
	wc.hCursor = LoadCursor(0, IDC_ARROW); wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE); wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
	RegisterClassW(&wc);
	DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
	HWND w = CreateWindowW(wc.lpszClassName, L"Legacy Synth Wrapper の設定", st, CW_USEDEFAULT, CW_USEDEFAULT, S(640), S(600), 0, 0, hi, 0);
	ShowWindow(w, SW_SHOW);
	MSG m; while (GetMessageW(&m, 0, 0, 0)) { if (!IsDialogMessageW(w, &m)) { TranslateMessage(&m); DispatchMessageW(&m); } }
	return 0;
}

static int host_running(void);
static int host_running_impl(void) { HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, VSCW_HOST_MUTEX); if (m) { CloseHandle(m); return 1; } return 0; }
static int host_running(void) { return host_running_impl(); }
static int start_host(void) {
	if (host_running()) return 1;
	char helper[MAX_PATH], eng[MAX_PATH], layer[MAX_PATH];
	snprintf(eng, MAX_PATH, "%s\\engine", g_dir); snprintf(helper, MAX_PATH, "%s\\vsc32cnf.exe", eng); snprintf(layer, MAX_PATH, "%s\\vscenv.dll", g_dir);
	if (GetFileAttributesA(helper) == INVALID_FILE_ATTRIBUTES || GetFileAttributesA(layer) == INVALID_FILE_ATTRIBUTES)
		return !fail(L"VSC3 のファイル（engine\\vsc32cnf.exe）または vscenv.dll が見つかりません。インストーラーをもう一度実行してください。");
	const char *vars[] = { "VSC3W_ROLE=host", g_bgMode ? "VSC3W_BG=1" : "VSC3W_BG=0", 0 };
	PROCESS_INFORMATION pi;
	if (!env_launch_attached(helper, "", eng, layer, vars, &pi))
		return !fail(L"Legacy Synth Wrapper を開始できませんでした。詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth.log / vscsynth_start.log を参照してください。");
	CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
	return 1;
}
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show) {
	(void)hp; (void)show; (void)cmd;
	int argc; LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	int quit = 0, panel = 0, setup = 0, config = 0;
	for (int i = 1; i < argc; i++) {
		if (!_wcsicmp(argv[i], L"/bg")) g_bgMode = 1;
		else if (!_wcsicmp(argv[i], L"/quit")) quit = 1;
		else if (!_wcsicmp(argv[i], L"/panel")) panel = 1;
		else if (!_wcsicmp(argv[i], L"/setup")) setup = 1;
		else if (!_wcsicmp(argv[i], L"/config")) config = 1;
		else if (!_wcsicmp(argv[i], L"/panelclose")) return panel_close() ? 0 : 1;
	}
	if (config) return do_config(hi);
	if (quit) { HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_QUIT_EVENT); if (q) { SetEvent(q); CloseHandle(q); } return 0; }
	GetModuleFileNameA(hi, g_dir, MAX_PATH); *strrchr(g_dir, '\\') = 0;
	if (!GetEnvironmentVariableA("LOCALAPPDATA", g_logDir, MAX_PATH)) GetTempPathA(MAX_PATH, g_logDir);
	strncat(g_logDir, "\\LegacySynthWrapper", MAX_PATH - strlen(g_logDir) - 1);
	CreateDirectoryA(g_logDir, 0);
	if (panel) {   // the panel becomes the host while it is open (see host.c)
		char lp2[MAX_PATH]; snprintf(lp2, MAX_PATH, "%s\\vscsynth_start.log", g_logDir); env_logf = fopen(lp2, "w");
		env_log("[vscsynth] Legacy Synth Wrapper %s, %s\n", ENV_VERSION, GetCommandLineA());
		HWND w = FindWindowA(0, "Roland VSC Panel"); if (w) { SetForegroundWindow(w); return 0; }
		// while the host moves to the panel, the MIDI driver must not start a new resident host for the
		// applications that are playing (it waits for the panel instead)
		HANDLE sw = CreateMutexW(0, FALSE, VSCW_SWITCH_MUTEX);
		HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_QUIT_EVENT); if (q) { SetEvent(q); CloseHandle(q); }
		for (int i = 0; i < 100 && host_running(); i++) Sleep(100);
		if (host_running()) { if (sw) CloseHandle(sw); return fail(L"常駐中の Legacy Synth Wrapper を終了できませんでした。"); }
		char exe[MAX_PATH], pd[MAX_PATH], layer[MAX_PATH];
		snprintf(pd, MAX_PATH, "%s\\panel", g_dir); snprintf(exe, MAX_PATH, "%s\\Vsc88.exe", pd); snprintf(layer, MAX_PATH, "%s\\vscenv.dll", g_dir);
		const char *vars[] = { "VSC3W_ROLE=host", "VSC3W_MODE=panel", "VSC3W_BG=0", 0 };
		PROCESS_INFORMATION pi;
		if (!env_launch_attached(exe, "", pd, layer, vars, &pi)) { if (sw) CloseHandle(sw); return fail(L"VSC パネルを起動できませんでした。詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth_start.log を参照してください。"); }
		for (int i = 0; i < 300 && !host_running() && WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT; i++) Sleep(100);
		Sleep(500);   // the panel's host has the shared memory ready shortly after its instance mutex
		if (sw) CloseHandle(sw);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess); return 0;
	}
	char lp[MAX_PATH]; snprintf(lp, MAX_PATH, "%s\\vscsynth_start.log", g_logDir); env_logf = fopen(lp, "w");
	env_log("[vscsynth] Legacy Synth Wrapper %s, %s\n", ENV_VERSION, GetCommandLineA());
	if (!start_host()) return 1;
	if (setup) {   // VSC's settings applet runs inside the host (it uses the driver)
		for (int i = 0; i < 300; i++) { HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_SETUP_EVENT); if (e) { SetEvent(e); CloseHandle(e); return 0; } Sleep(100); }
		return fail(L"常駐中の Legacy Synth Wrapper に接続できませんでした。");
	}
	return 0;
}
