// host.c - the resident part of Legacy Synth Wrapper. It runs inside the process of VSC's own start-up program
// (vsc32cnf.exe), started with the emulation layer by vscsynth.exe (see env/attach.c).
//   * recreates, inside the emulation layer (env/), what the user's Windows XP did at log-on:
//     the kernel driver (vsc.sys) is started, winmm loads the MME driver (vscapi.dll), and VSC's own
//     start-up program (vsc32cnf.exe, registered by Roland's installer under ...\CurrentVersion\Run) runs.
//     All three are the user's unmodified files; nothing of them is called directly except the
//     documented MME driver entry points (DriverProc / modMessage).
//   * receives MIDI from vscmidi.dll (any app, 32/64-bit) through shared memory
//   * "MT-32 map" port: SC-55 style MT-32 mode (GS CM-64/32L map, from Roland's public GS documents)
//   * no user interface of its own: VSC's own helper icon, panel and settings are the user interface
//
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
#include <sddl.h>

// shared objects must be usable from normal (medium IL) apps even if this process runs elevated
static SECURITY_ATTRIBUTES *open_sa(void) {
	static SECURITY_ATTRIBUTES sa; static int done;
	if (!done) {
		PSECURITY_DESCRIPTOR sd = 0;
		if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)(A;;GA;;;SY)(A;;GA;;;BA)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &sd, 0)) {
			sa.nLength = sizeof sa; sa.lpSecurityDescriptor = sd; sa.bInheritHandle = FALSE;
		}
		done = 1;
	}
	return sa.lpSecurityDescriptor ? &sa : 0;
}

#include "env/env.h"
#define vsc_short env_mme_short
#define vsc_long env_mme_long
#define pump env_pump
#define w32_log env_log
#define verbose env_verbose
#define g_logf env_logf
static int g_panelMode;
static int launch_panel_process(void);
static int helper_spawn(const char *cmdline, int show);
static volatile LONG g_cplBusy;
#define WM_OPEN_PANEL_FAILED (WM_APP + 4)

static HANDLE g_map, g_mutex, g_event, g_quit;
static VSCW_RING *g_ring;
static HWND g_wnd;
static char g_dir[MAX_PATH];
static HINSTANCE g_hinst;
static int g_bgMode;
static char g_logDir[MAX_PATH];

// ---------------- the two ports ----------------
// "Legacy Synth Wrapper": passed to VSC unchanged. "Legacy Synth Wrapper MT-32": mt32map.c
void mt32map_load_options(void);
void mt32map_open(void);
void mt32map_gs_reset_seen(void);
void mt32map_short(DWORD m);
void mt32map_long(BYTE *d, DWORD n);
static volatile LONG g_cfgChanged, g_mtUsed;
static int g_clients;   // applications that have the ports open
static void send_short(BYTE port, DWORD m) { if (port == VSCW_PORT_MT32) mt32map_short(m); else vsc_short(m); }
static void send_long(BYTE port, BYTE *d, DWORD n) {
	if (port == VSCW_PORT_MT32) { mt32map_long(d, n); return; }
	vsc_long(d, n);
	if (n >= 9 && d[0] == 0xF0 && d[1] == 0x41 && d[3] == 0x42 && d[5] == 0x40 && d[6] == 0x00 && d[7] == 0x7F) mt32map_gs_reset_seen(); // GS reset
	if (n >= 6 && d[0] == 0xF0 && d[1] == 0x7E && d[3] == 0x09) mt32map_gs_reset_seen();                                                   // GM on/off
}

// ---------------- VSC's per-user settings ----------------
static void vsc_defaults(void) {
	// VSC's own per-user setting: 44.1kHz output (default would be 22.05kHz)
	HKEY k; DWORD v, sz = sizeof v;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Roland\\VSC Driver", 0, 0, 0, KEY_READ | KEY_WRITE, 0, &k, 0)) return;
	if (RegQueryValueExW(k, L"SamplingRate", 0, 0, (BYTE *)&v, &sz)) { v = 44100; RegSetValueExW(k, L"SamplingRate", 0, REG_DWORD, (BYTE *)&v, 4); }
	RegCloseKey(k);
}

// ---------------- ring processing ----------------
// the host's instance of VSC's MIDI driver is open only while applications use the ports, as each application
// had its own instance on Windows XP: VSC's audio conversion (VSC panel) needs every instance closed
static void inst_need(void) {
	if (env_mme_is_open()) return;
	if (env_mme_open()) { w32_log("[synth] MIDI instance opened (applications)\n"); mt32map_gs_reset_seen(); }
	else w32_log("[synth] MIDI instance could not be opened\n");
}
static void inst_release(void) {
	if (!env_mme_is_open()) return;
	env_mme_close_main();
	w32_log("[synth] MIDI instance closed (no applications)\n");
}
static void process_ring(void) {
	BYTE buf[65536 + 8];
	if (InterlockedExchange(&g_cfgChanged, 0)) { mt32map_load_options(); if (g_mtUsed && env_mme_is_open()) mt32map_open(); }
	while (g_ring->rpos != g_ring->wpos) {
		DWORD r = (DWORD)g_ring->rpos, sz = g_ring->size;
		VSCW_REC h; BYTE *hp = (BYTE *)&h;
		for (DWORD i = 0; i < sizeof h; i++) hp[i] = g_ring->data[(r + i) % sz];
		r += sizeof h;
		for (DWORD i = 0; i < h.len; i++) buf[i] = g_ring->data[(r + i) % sz];
		r += h.len;
		MemoryBarrier();
		g_ring->rpos = (LONG)r;
		switch (h.type) {
		case VSCW_REC_SHORT: inst_need(); send_short(h.port, *(DWORD *)buf); break;
		case VSCW_REC_LONG: inst_need(); send_long(h.port, buf, h.len); break;
		case VSCW_REC_OPEN: g_clients++; inst_need(); if (h.port == VSCW_PORT_MT32) { g_mtUsed = 1; mt32map_open(); } break;
		// one VSC instance is shared by all applications: midiOutReset / midiOutClose of an application become
		// MODM_RESET of that instance, handled by VSC's own driver
		case VSCW_REC_RESET: env_mme_reset(); break;
		case VSCW_REC_CLOSE:
			env_mme_reset();
			if (g_clients > 0) g_clients--;
			if (!g_clients) inst_release();
			break;
		}
	}
}

// ---------------- hidden window (the hosted MME driver sends messages to windows of this thread) ----------------
static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
	if (msg == WM_OPEN_PANEL_FAILED) { MessageBoxW(h, L"VSC パネルを起動できませんでした。\n詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth.log を確認してください。", VSCW_PRODUCT, MB_ICONWARNING); return 0; }
	if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
	return DefWindowProcW(h, msg, wp, lp);
}

static int fail(const WCHAR *msg) {
	if (!g_bgMode) MessageBoxW(0, msg, VSCW_PRODUCT, MB_ICONERROR);
	w32_log("[synth] FATAL: %ls\n", msg);
	return 1;
}
// ---------------- programs of the installation: run through vscrun.exe (emulation layer) ----------------
static HANDLE run_in_layer(const char *cmdline, int show) {
	char line[4096]; snprintf(line, sizeof line, "\"%s\\vscrun.exe\" %s", g_dir, cmdline);
	STARTUPINFOA si = { sizeof si }; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = (WORD)show; PROCESS_INFORMATION pi;
	if (!CreateProcessA(0, line, 0, 0, FALSE, 0, 0, g_dir, &si, &pi)) { w32_log("[synth] cannot start %s (%lu)\n", line, GetLastError()); return 0; }
	w32_log("[synth] started %s\n", line);
	CloseHandle(pi.hThread);
	return pi.hProcess;
}
// Only one process can own the VSC engine (driver + renderer). While the panel is open, the panel's process is
// that process (as when the panel was the program that opened "Roland VSC" on the original system):
// vscsynth.exe /panel ends this host and starts the panel with the host inside it.
static int launch_panel_process(void) {
	if (g_panelMode) { HWND w = FindWindowA(0, "Roland VSC Panel"); if (w) SetForegroundWindow(w); return 1; }
	char line[MAX_PATH * 2]; snprintf(line, sizeof line, "\"%s\\vscsynth.exe\" /panel", g_dir);
	STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
	if (!CreateProcessA(0, line, 0, 0, FALSE, 0, 0, g_dir, &si, &pi)) { w32_log("[synth] panel start failed: %s (error %lu)\n", line, GetLastError()); return 0; }
	w32_log("[synth] panel start: %s\n", line);
	CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
	return 1;
}
// the start-up program may open VSC's panel or settings; they run in the layer like everything else
int env_control_rundll(const char *spec);
static DWORD WINAPI cpl_thread(LPVOID p) {
	if (InterlockedExchange(&g_cplBusy, 1)) return 0;
	w32_log("[synth] Control_RunDLL %s\n", (char *)p);
	env_control_rundll((const char *)p);
	InterlockedExchange(&g_cplBusy, 0);
	return 0;
}
static int is_file(const char *p) { DWORD a = GetFileAttributesA(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static int helper_spawn(const char *cmdline, int show) {
	char first[MAX_PATH] = ""; const char *p = cmdline; while (*p == ' ') p++;
	if (*p == '"') { const char *e = strchr(p + 1, '"'); if (e) lstrcpynA(first, p + 1, (int)(e - p)); }
	else {   // unquoted: as CreateProcess does, take the shortest space-delimited prefix that names an existing file
		int k = 0, n = (int)strlen(p);
		for (;;) {
			while (k < n && p[k] != ' ') k++;
			if (k >= MAX_PATH - 5) break;
			char t[MAX_PATH]; memcpy(t, p, k); t[k] = 0; lstrcpynA(first, t, MAX_PATH);
			if (is_file(t)) break;
			strcat(t, ".exe"); if (is_file(t)) { lstrcpynA(first, t, MAX_PATH); break; }
			if (k >= n) { k = 0; while (p[k] && p[k] != ' ' && k < MAX_PATH - 1) k++; memcpy(first, p, k); first[k] = 0; break; }
			k++;
		}
	}
	const char *b = strrchr(first, '\\'); b = b ? b + 1 : first;
	w32_log("[synth] program start requested: %s (program %s)\n", cmdline, first);
	if (!_stricmp(b, "Vsc88.exe") || !_stricmp(b, "Vsc88")) {   // never let the panel start outside the layer
		if (!launch_panel_process()) PostMessageW(g_wnd, WM_OPEN_PANEL_FAILED, 0, 0);
		return 1;
	}
	const char *cr = strstr(cmdline, "Control_RunDLL"); if (!cr) cr = strstr(cmdline, "control_rundll");
	if (cr) {   // the applet uses the driver, so it runs here, in the process that owns it (as rundll32 did next to the kernel driver)
		static char spec[300]; lstrcpynA(spec, cr + 14, sizeof spec);
		HANDLE t = CreateThread(0, 1 << 20, cpl_thread, spec, STACK_SIZE_PARAM_IS_A_RESERVATION, 0);
		if (t) CloseHandle(t);
		return t != 0;
	}
	char path[MAX_PATH]; snprintf(path, MAX_PATH, "%s\\engine\\%s", g_dir, b);
	if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) { char c[MAX_PATH + 4]; snprintf(c, sizeof c, "\"%s\"", path); HANDLE h = run_in_layer(c, show); if (h) CloseHandle(h); return h != 0; }
	return 0;
}
static HANDLE g_hostThread;
static volatile LONG g_exiting;
static HANDLE g_ready;
int host_wait_ready(DWORD ms) { return !g_ready || WaitForSingleObject(g_ready, ms) == WAIT_OBJECT_0; }
static void helper_exit(UINT code) {
	w32_log("[synth] %s ended (%u); the host ends with it\n", g_panelMode ? "the panel" : "VSC start-up program", code);
	InterlockedExchange(&g_exiting, 1);
	if (g_quit) SetEvent(g_quit);
	if (g_hostThread && GetCurrentThreadId() != GetThreadId(g_hostThread)) WaitForSingleObject(g_hostThread, 5000);
	if (g_panelMode) {   // back to the normal resident host
		char line[MAX_PATH + 16]; snprintf(line, sizeof line, "\"%s\\vscsynth.exe\" /bg", g_dir);
		STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
		if (CreateProcessA(0, line, 0, 0, FALSE, 0, 0, g_dir, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
	}
}

// ---------------- MIDI receive thread ----------------
static DWORD WINAPI ring_thread(LPVOID p) {
	(void)p;
	HANDLE waits[2] = { g_event, g_quit };
	for (;;) {
		DWORD r = WaitForMultipleObjectsEx(2, waits, FALSE, 500, TRUE);
		if (r == WAIT_OBJECT_0 + 1) break;
		process_ring();
	}
	return 0;
}


// ---------------- host role ----------------
static DWORD WINAPI host_thread(LPVOID p) {
	(void)p;
	// window first: the hosted MME driver sends messages to windows of this thread
	WNDCLASSW wc = {0}; wc.lpfnWndProc = wndproc; wc.hInstance = g_hinst; wc.lpszClassName = L"LegacySynthWrapperHost";
	RegisterClassW(&wc);
	g_wnd = CreateWindowW(wc.lpszClassName, VSCW_PRODUCT, 0, 0, 0, 0, 0, 0, 0, g_hinst, 0);
	if (g_panelMode) {
		// Panel mode: VSC's start-up program (vsc32cnf.exe) cannot run in this process - the panel already occupies
		// the address both programs are built for, and the step it performs must happen in the process that owns the
		// driver. So the layer performs that step itself, exactly as observed from outside (relay trace of
		// vsc32cnf.exe at log-on): it calls VSCAPI.DLL's export "createSubWnd" with no arguments (the callee
		// removes 0 argument bytes, returns 1) from its GUI thread, which then keeps processing messages.
		DWORD (WINAPI *startup)(void) = (void *)env_export(env_load_library("vscapi.dll"), "createSubWnd");
		DWORD sr = startup ? startup() : 0;
		w32_log("[synth] start-up step (as done by vsc32cnf.exe): createSubWnd() -> %lu\n", sr);
		int opened = 0;
		for (int i = 0; i < 150 && !(opened = env_mme_open()); i++) pump(100);
		if (!opened) { fail(L"VSC3 エンジンの初期化に失敗しました。詳細は vscsynth.log を参照してください。"); ExitProcess(1); }
		SetEvent(g_ready);
	} else {
		// log-on: VSC's start-up program runs (its main thread was released by the launcher); wait for its message loop
		if (!env_wait_program_idle(15000)) w32_log("[synth] WARNING: start-up program did not reach its message loop\n");
		// an application opens the MIDI port
		int opened = 0;
		for (int i = 0; i < 50 && !(opened = env_mme_open()); i++) pump(100);
		if (!opened) { fail(L"VSC3 エンジンの初期化に失敗しました。\nオーディオ出力デバイスが有効か確認してください。\n詳細は %LOCALAPPDATA%\\LegacySynthWrapper の vscsynth.log を参照してください。"); ExitProcess(1); }
		env_device_server_start();
	}
	w32_log("[synth] engine ready\n");
	env_mme_close_main();   // opened again when an application uses the ports

	// shared memory server (if apps still hold the old section, the same memory is reused)
	g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, open_sa(), PAGE_READWRITE, 0, sizeof(VSCW_RING), VSCW_MAP_NAME);
	if (!g_map) { fail(L"共有メモリを作成できませんでした。"); ExitProcess(1); }
	g_ring = MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VSCW_RING));
	g_mutex = CreateMutexW(open_sa(), FALSE, VSCW_MUTEX_NAME);
	g_event = CreateEventW(open_sa(), FALSE, FALSE, VSCW_EVENT_NAME);
	WaitForSingleObject(g_mutex, INFINITE);
	g_ring->magic = VSCW_MAGIC; g_ring->size = VSCW_RING_SIZE; g_ring->rpos = g_ring->wpos = 0;
	g_ring->hostPid = GetCurrentProcessId(); g_ring->dropped = 0;
	MemoryBarrier(); g_ring->ready = 1;
	ReleaseMutex(g_mutex);
	HANDLE rt = CreateThread(0, 1 << 20, ring_thread, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, 0);
	SetThreadPriority(rt, THREAD_PRIORITY_TIME_CRITICAL);

	// resident like VSC's helper icon: it ends only with the session, on /quit (setup, uninstall) or when the program ends
	HANDLE setupEv = CreateEventW(open_sa(), FALSE, FALSE, VSCW_SETUP_EVENT);
	HANDLE cfgEv = CreateEventW(open_sa(), FALSE, FALSE, VSCW_CONFIG_EVENT);
	HANDLE waits[3] = { g_quit, setupEv, cfgEv };
	const char *why = "WM_QUIT";
	for (;;) {
		DWORD r = MsgWaitForMultipleObjectsEx(3, waits, 1000, QS_ALLINPUT, MWMO_ALERTABLE | MWMO_INPUTAVAILABLE);
		if (r == WAIT_OBJECT_0) { why = g_exiting ? "the program ended" : "quit request (/quit, /panel, setup)"; break; }
		if (r == WAIT_OBJECT_0 + 1) helper_spawn("RUNDLL32.EXE SHELL32.DLL,Control_RunDLL vsc32cnf.cpl,@0", SW_SHOWNORMAL);
		if (r == WAIT_OBJECT_0 + 2) { InterlockedExchange(&g_cfgChanged, 1); SetEvent(g_event); }   // settings changed (applied by the MIDI thread)
		MSG m; int quitMsg = 0;
		while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) { if (m.message == WM_QUIT) quitMsg = 1; TranslateMessage(&m); DispatchMessageW(&m); }
		if (quitMsg) break;
	}
	w32_log("[synth] exiting: %s\n", why);
	g_ring->ready = 0;
	SetEvent(g_quit); WaitForSingleObject(rt, 3000);
	env_mme_close();
	if (!g_exiting) ExitProcess(0);   // ends the program the host lives in, as logging off did
	return 0;
}
// ---------------- why a host ends (written to vscsynth.log) ----------------
// Serious exceptions anywhere in the process (first chance: before any handler runs), and the process ending.
// Only the code, the thread and the module + offset of the address are recorded (exceptions in VSC's driver are
// recorded by the layer as "[kern] exception").
static volatile LONG g_excLogged;
static void addr_where(void *a, char *out, int n) {
	HMODULE m = 0; char path[MAX_PATH] = "?";
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) {
		GetModuleFileNameA(m, path, MAX_PATH); const char *b = strrchr(path, '\\');
		snprintf(out, n, "%s+%lx", b ? b + 1 : path, (unsigned long)((BYTE *)a - (BYTE *)m));
	} else snprintf(out, n, "%p (no module)", a);
}
static LONG CALLBACK watch_veh(EXCEPTION_POINTERS *e) {
	DWORD c = e->ExceptionRecord->ExceptionCode;
	if (c < 0xC0000000 || c == 0xC0000096 /* privileged instruction: emulated by the layer */) return EXCEPTION_CONTINUE_SEARCH;
	if (InterlockedIncrement(&g_excLogged) > 30) return EXCEPTION_CONTINUE_SEARCH;
	char w[MAX_PATH + 32]; addr_where(e->ExceptionRecord->ExceptionAddress, w, sizeof w);
	char acc[48] = "";
	if (c == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2)
		snprintf(acc, sizeof acc, " (%s %08lx)", e->ExceptionRecord->ExceptionInformation[0] ? "write" : "read", (unsigned long)e->ExceptionRecord->ExceptionInformation[1]);
	w32_log("[watch] exception %08lx at %s, thread %lu%s\n", c, w, GetCurrentThreadId(), acc);
	if (c != 0xC0000096 && g_excLogged <= 5) {   // return addresses on the stack: which module called (module + offset only)
		DWORD *sp = (DWORD *)e->ContextRecord->Esp; char line[600] = ""; int k = 0;
		for (int i = 0; i < 256 && k < 10; i++) {
			MEMORY_BASIC_INFORMATION mi; if (!VirtualQuery(sp + i, &mi, sizeof mi) || mi.State != MEM_COMMIT) break;
			DWORD v = sp[i]; HMODULE m = 0;
			if (v > 0x10000 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)v, &m) && m) {
				char w2[MAX_PATH + 32]; addr_where((void *)v, w2, sizeof w2);
				if (strlen(line) + strlen(w2) + 4 < sizeof line) { strcat(line, " "); strcat(line, w2); } k++;
			}
		}
		w32_log("[watch]   stack:%s\n", line);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}
static LPTOP_LEVEL_EXCEPTION_FILTER g_prevFilter;
static LONG WINAPI watch_unhandled(EXCEPTION_POINTERS *e) {
	char w[MAX_PATH + 32]; addr_where(e->ExceptionRecord->ExceptionAddress, w, sizeof w);
	w32_log("[watch] UNHANDLED exception %08lx at %s, thread %lu - the process ends\n", e->ExceptionRecord->ExceptionCode, w, GetCurrentThreadId());
	return g_prevFilter ? g_prevFilter(e) : EXCEPTION_CONTINUE_SEARCH;
}
static void watch_atexit(void) { w32_log("[watch] process exit (ExitProcess)\n"); }
static void host_watch_install(void) {
	AddVectoredExceptionHandler(0, watch_veh);   // after the layer's handlers
	g_prevFilter = SetUnhandledExceptionFilter(watch_unhandled);
	atexit(watch_atexit);
}

// called by the layer (env_attach) in the start-up program's process, before the program's entry point runs
void appmidi_install(int inProcessDriver);
int host_role_init(const char *dir, int bg, int panelMode) {
	g_panelMode = panelMode;
	g_hinst = GetModuleHandleA("vscenv.dll");
	g_bgMode = bg;
	snprintf(g_dir, MAX_PATH, "%s", dir);
	if (!GetEnvironmentVariableA("LOCALAPPDATA", g_logDir, MAX_PATH)) GetTempPathA(MAX_PATH, g_logDir);
	strncat(g_logDir, "\\LegacySynthWrapper", MAX_PATH - strlen(g_logDir) - 1);
	CreateDirectoryA(g_logDir, 0);
	HANDLE inst = CreateMutexW(open_sa(), TRUE, VSCW_HOST_MUTEX);
	if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(inst); return 2; }   // a host is already running
	// keep the logs of the previous hosts (vscsynth.1.log is the one before this, up to vscsynth.9.log):
	// when a host ends unexpectedly, the MIDI driver starts a new one, and its log must not replace the old one
	char logp[MAX_PATH], from[MAX_PATH], to[MAX_PATH];
	for (int i = 9; i >= 1; i--) {
		if (i == 1) snprintf(from, MAX_PATH, "%s\\vscsynth.log", g_logDir); else snprintf(from, MAX_PATH, "%s\\vscsynth.%d.log", g_logDir, i - 1);
		snprintf(to, MAX_PATH, "%s\\vscsynth.%d.log", g_logDir, i);
		MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
	}
	snprintf(logp, MAX_PATH, "%s\\vscsynth.log", g_logDir);
	g_logf = fopen(logp, "w");
	host_watch_install();
	if (!verbose) verbose = 1;
	{ OSVERSIONINFOW v = { sizeof v }; LONG (WINAPI *rgv)(OSVERSIONINFOW *) = (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
	  if (rgv) rgv(&v); w32_log("[synth] Legacy Synth Wrapper %s, Windows %lu.%lu.%lu, pid %lu (%s)\n", ENV_VERSION, v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, GetCurrentProcessId(), GetCommandLineA()); }
	vsc_defaults();
	mt32map_load_options();
	g_quit = CreateEventW(open_sa(), TRUE, FALSE, VSCW_QUIT_EVENT);
	ResetEvent(g_quit);

	char engDir[MAX_PATH], sysp[MAX_PATH];
	snprintf(engDir, MAX_PATH, "%s\\engine", g_dir); snprintf(sysp, MAX_PATH, "%s\\vsc.sys", engDir);
	env_add_search_dir(engDir);
	env_set_winver("xp");
	env_iomgr_init(0);
	env_set_spawn_handler(helper_spawn);
	env_set_exit_handler(helper_exit);
	env_mme_hooks();
	{ char d[MAX_PATH]; snprintf(d, MAX_PATH, "%s\\panel", g_dir); env_add_search_dir(d); }
	if (g_panelMode) {
		env_dpi_shim_install();
		appmidi_install(1);   // the panel's "Roland VSC" is the driver in this process
	}
	// Windows start-up: the kernel driver, as the system started the VSC service
	LONG st = env_start_driver(sysp, "vsc");
	if (st < 0) { fail(L"VSC3 のドライバ（vsc.sys）を開始できませんでした。詳細は vscsynth.log を参照してください。"); return 3; }
	// the program and the DLLs Windows loaded with it get their imports from the layer
	env_bind_process();
	// winmm loads the MME driver (Drivers32 "midi" entry) in the session
	if (!env_mme_load("vscapi.dll")) { fail(L"VSC3 の MIDI ドライバ（vscapi.dll）を初期化できませんでした。詳細は vscsynth.log を参照してください。"); return 4; }
	if (g_panelMode) { env_device_server_start(); g_ready = CreateEventA(0, TRUE, FALSE, 0); }
	g_hostThread = CreateThread(0, 1 << 20, host_thread, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, 0);
	return g_hostThread ? 1 : 5;
}
