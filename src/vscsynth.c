// vscsynth.exe : starts VSC's own start-up program (vsc32cnf.exe, the helper icon) with the emulation layer,
// as Windows did at log-on (env/attach.c, env/attach_main.c, host.c). The host inside it receives MIDI from
// vscmidi.dll (any app, 32/64-bit) through shared memory.
// command line:
//   vscsynth.exe            start (log-on, Run key)
//   vscsynth.exe /bg        the same, without message boxes (started by the MIDI driver when needed)
//   vscsynth.exe /panel     open the VSC panel
//   vscsynth.exe /setup     open VSC's own settings (vsc32cnf.cpl) in the running host
//   vscsynth.exe /config    Legacy Synth Wrapper settings (options of the MT-32 map port)
//   vscsynth.exe /quit      ask a running instance to exit (setup, uninstall)
#define _WIN32_WINNT 0x0601
#define WINVER 0x0601
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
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
typedef struct { const WCHAR *reg, *title, *desc; } CFG_ITEM;
static const CFG_ITEM g_items[] = {
	{ L"Mt32IgnoreAllSoundOff", L"All Sound Off（CC#120）を無視する",
	  L"MT-32 は CC#120 を受け付けません。演奏停止時も最後の音の余韻が残ります。" },
	{ L"Mt32Channels", L"MT-32 の MIDI チャンネル配置にする",
	  L"パート1〜8 を ch2〜9、リズムを ch10 で受け、それ以外のチャンネルは無視します。" },
	{ L"Mt32SysEx", L"MT-32 の SysEx を変換して使う",
	  L"リバーブ、マスター音量、チャンネル配置、パートとリズムの設定、音色の割り当てを VSC で再現します。\n独自に作られた音色（音色データ）は再現できません。" },
	{ L"Mt32Pan", L"パンの向きを MT-32 と同じにする",
	  L"MT-32 はパン（CC#10）の左右が GM と逆です。MT-32 向けの曲で左右が逆に聞こえるときに使います。" },
};
#define CFG_N (int)(sizeof g_items / sizeof g_items[0])
static HWND g_chk[CFG_N];
static HFONT g_font, g_bold;
static int g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }
static DWORD cfg_get(const WCHAR *n) { DWORD v = 0, sz = sizeof v; RegGetValueW(HKEY_CURRENT_USER, VSCW_REGKEY, n, RRF_RT_REG_DWORD, 0, &v, &sz); return v; }
static void cfg_save(void) {
	for (int i = 0; i < CFG_N; i++) { DWORD v = SendMessageW(g_chk[i], BM_GETCHECK, 0, 0) == BST_CHECKED; RegSetKeyValueW(HKEY_CURRENT_USER, VSCW_REGKEY, g_items[i].reg, REG_DWORD, &v, sizeof v); }
	HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_CONFIG_EVENT); if (e) { SetEvent(e); CloseHandle(e); }   // a running host applies them now
}
static HWND ctl(HWND p, const WCHAR *cls, const WCHAR *txt, DWORD st, int x, int y, int w, int h, int id, HFONT f) {
	HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(w), S(h), p, (HMENU)(INT_PTR)id, GetModuleHandleW(0), 0);
	SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
	return c;
}
static LRESULT CALLBACK cfg_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
	if (msg == WM_CREATE) {
		int y = 14;
		ctl(h, L"STATIC", L"「Legacy Synth Wrapper MT-32」ポートの動作を設定します。\nすべてオフのときは SC-55 の MT-32 モード相当です。チェックを入れると、MT-32 本来の動作に近づきます。\n「Legacy Synth Wrapper」ポートには影響しません。", 0, 16, y, 560, 52, 0, g_font);
		y += 62;
		ctl(h, L"BUTTON", L"MT-32 に近づけるオプション", BS_GROUPBOX, 10, y, 572, 30 + CFG_N * 62, 0, g_font);
		y += 26;
		for (int i = 0; i < CFG_N; i++) {
			g_chk[i] = ctl(h, L"BUTTON", g_items[i].title, BS_AUTOCHECKBOX | WS_TABSTOP, 24, y, 540, 22, 100 + i, g_bold);
			SendMessageW(g_chk[i], BM_SETCHECK, cfg_get(g_items[i].reg) ? BST_CHECKED : BST_UNCHECKED, 0);
			ctl(h, L"STATIC", g_items[i].desc, 0, 44, y + 23, 530, 34, 0, g_font);
			y += 62;
		}
		y += 16;
		ctl(h, L"BUTTON", L"すべてオフ（SC-55 相当）", WS_TABSTOP, 10, y, 170, 28, 3, g_font);
		ctl(h, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, 372, y, 100, 28, IDOK, g_font);
		ctl(h, L"BUTTON", L"キャンセル", WS_TABSTOP, 482, y, 100, 28, IDCANCEL, g_font);
		return 0;
	}
	if (msg == WM_COMMAND) {
		int id = LOWORD(wp);
		if (id == IDOK) { cfg_save(); DestroyWindow(h); }
		else if (id == IDCANCEL) DestroyWindow(h);
		else if (id == 3) for (int i = 0; i < CFG_N; i++) SendMessageW(g_chk[i], BM_SETCHECK, BST_UNCHECKED, 0);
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
	HDC dc = GetDC(0); g_dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(0, dc);
	NONCLIENTMETRICSW nm = { sizeof nm }; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
	g_font = CreateFontIndirectW(&nm.lfMessageFont);
	nm.lfMessageFont.lfWeight = FW_BOLD; g_bold = CreateFontIndirectW(&nm.lfMessageFont);
	WNDCLASSW wc = {0}; wc.lpfnWndProc = cfg_proc; wc.hInstance = hi; wc.lpszClassName = L"LegacySynthWrapperConfig";
	wc.hCursor = LoadCursor(0, IDC_ARROW); wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE); wc.hIcon = LoadIconW(hi, MAKEINTRESOURCEW(1));
	RegisterClassW(&wc);
	RECT r = { 0, 0, S(592), S(14 + 62 + 26 + CFG_N * 62 + 16 + 28 + 14) };
	DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
	AdjustWindowRect(&r, st, FALSE);
	HWND w = CreateWindowW(wc.lpszClassName, L"Legacy Synth Wrapper の設定", st, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, 0, 0, hi, 0);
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
		HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_QUIT_EVENT); if (q) { SetEvent(q); CloseHandle(q); }
		for (int i = 0; i < 100 && host_running(); i++) Sleep(100);
		if (host_running()) return fail(L"常駐中の Legacy Synth Wrapper を終了できませんでした。");
		char exe[MAX_PATH], pd[MAX_PATH], layer[MAX_PATH];
		snprintf(pd, MAX_PATH, "%s\\panel", g_dir); snprintf(exe, MAX_PATH, "%s\\Vsc88.exe", pd); snprintf(layer, MAX_PATH, "%s\\vscenv.dll", g_dir);
		const char *vars[] = { "VSC3W_ROLE=host", "VSC3W_MODE=panel", "VSC3W_BG=0", 0 };
		PROCESS_INFORMATION pi;
		if (!env_launch_attached(exe, "", pd, layer, vars, &pi)) return fail(L"VSC パネルを起動できませんでした。詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth_start.log を参照してください。");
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
