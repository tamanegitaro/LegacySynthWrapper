/*
 * attach_main.c - entry points of vscenv.dll (Legacy Synth Wrapper emulation layer)
 *
 *   env_attach   - called by the launcher (attach.c) in a newly started program, before its entry point:
 *                  VSC3W_ROLE=host  -> the resident host (host.c) in VSC's start-up program
 *                  VSC3W_ROLE=app   -> any other program of the installation (e.g. the VSC panel)
 *   env_run_cpl  - Control_RunDLL for an applet of the installation, in the calling process
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <shlwapi.h>
#include <cpl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "env.h"

int host_role_init(const char *dir, int bg, int panelMode);
void appmidi_install(int inProcessDriver);
static char g_selfDir[MAX_PATH], g_self[MAX_PATH], g_winver[16] = "xp";
static int g_relayFlag;

static void open_log(const char *name) {
	char la[MAX_PATH], p[MAX_PATH];
	if (!GetEnvironmentVariableA("LOCALAPPDATA", la, MAX_PATH)) GetTempPathA(MAX_PATH, la);
	snprintf(p, MAX_PATH, "%s\\LegacySynthWrapper", la); CreateDirectoryA(p, 0);
	snprintf(p + strlen(p), MAX_PATH - strlen(p), "\\vscrun_%s.log", name);
	env_logf = fopen(p, "w"); env_verbose = 1;
}
static void common_setup(void) {
	char e[16] = {0};
	if (GetEnvironmentVariableA("VSC3W_WINVER", e, sizeof e)) snprintf(g_winver, sizeof g_winver, "%s", e);
	if (GetEnvironmentVariableA("VSC3W_RELAY", e, sizeof e) && e[0] == '1') g_relayFlag = 1;
	env_set_winver(g_winver);
	char d[MAX_PATH];
	snprintf(d, MAX_PATH, "%s\\engine", g_selfDir); env_add_search_dir(d);
	snprintf(d, MAX_PATH, "%s\\panel", g_selfDir); env_add_search_dir(d);
}
static int is_local_file(const char *path) {   /* a file inside the wrapper's folders */
	char full[MAX_PATH]; if (!GetFullPathNameA(path, MAX_PATH, full, 0)) return 0;
	size_t n = strlen(g_selfDir);
	return !_strnicmp(full, g_selfDir, n) && (full[n] == '\\');
}
/* run another program/applet of the installation through vscrun */
static int spawn(const char *cmdline, int show) {
	char first[MAX_PATH] = ""; const char *p = cmdline; while (*p == ' ') p++;
	if (*p == '"') { const char *e = strchr(p + 1, '"'); if (e) { lstrcpynA(first, p + 1, (int)(e - p)); } }
	else { int k = 0; while (p[k] && p[k] != ' ' && k < MAX_PATH - 1) { first[k] = p[k]; k++; } first[k] = 0; }
	int cpl = StrStrIA(cmdline, "Control_RunDLL") && StrStrIA(cmdline, ".cpl");
	char exe[MAX_PATH];
	if (!cpl) {   /* resolve a bare name against the program's folders */
		if (!SearchPathA(0, first, 0, MAX_PATH, exe, 0)) {
			char d[MAX_PATH]; snprintf(d, MAX_PATH, "%s", env_program_path()); char *s = strrchr(d, '\\'); if (s) *s = 0;
			snprintf(exe, MAX_PATH, "%s\\%s", d, first);
		}
		if (!is_local_file(exe) || GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) return 0;
	}
	char line[4096];
	snprintf(line, sizeof line, "\"%s\" /winver %s%s %s", g_self, g_winver, g_relayFlag ? " /relay" : "", cmdline);
	STARTUPINFOA si = {sizeof si}; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = (WORD)show; PROCESS_INFORMATION pi;
	if (!CreateProcessA(0, line, 0, 0, FALSE, 0, 0, 0, &si, &pi)) return 0;
	env_log("[vscrun] started %s\n", line);
	CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
	return 1;
}
int env_control_rundll(const char *spec);
static int control_rundll(const char *spec) { return env_control_rundll(spec); }
int env_control_rundll(const char *spec) {   /* "<file.cpl>[,@n[,params]]" */
	char file[MAX_PATH], params[260] = ""; int index = 0;
	lstrcpynA(file, spec, MAX_PATH);
	char *c = strchr(file, ',');
	if (c) { *c++ = 0; if (*c == '@') { index = atoi(c + 1); c = strchr(c, ','); if (c) c++; } if (c) lstrcpynA(params, c, sizeof params); }
	while (*file == ' ' || *file == '"') memmove(file, file + 1, strlen(file));
	for (char *e = file + strlen(file); e > file && (e[-1] == ' ' || e[-1] == '"'); ) *--e = 0;
	BYTE *m = env_load_library(file);
	APPLET_PROC cpl = m ? (APPLET_PROC)env_export(m, "CPlApplet") : 0;
	env_log("[vscrun] Control_RunDLL %s applet %d params '%s' -> %p\n", file, index, params, cpl);
	if (!cpl) { MessageBoxW(0, L"コントロールパネル項目を読み込めませんでした。", L"Legacy Synth Wrapper", MB_ICONWARNING); return 1; }
	HWND owner = 0;
	if (!cpl(owner, CPL_INIT, 0, 0)) return 1;
	LONG n = cpl(owner, CPL_GETCOUNT, 0, 0);
	if (index >= n) index = 0;
	CPLINFO ci = {0}; cpl(owner, CPL_INQUIRE, index, (LPARAM)&ci);
	/* as Wine's shell32 Control_RunDLL: CPL_DBLCLK only when there are no parameters or CPL_STARTWPARMS declines */
	if (!params[0] || !cpl(owner, CPL_STARTWPARMSA, index, (LPARAM)params)) cpl(owner, CPL_DBLCLK, index, ci.lData);
	cpl(owner, CPL_STOP, index, ci.lData);
	cpl(owner, CPL_EXIT, 0, 0);
	return 0;
}
static BOOL WINAPI dllmain_dummy(void) { return TRUE; }
/* very first steps, written before any other log exists (diagnostics for start-up problems) */
static void early(const char *what) {
	char la[MAX_PATH], f[MAX_PATH];
	if (!GetEnvironmentVariableA("LOCALAPPDATA", la, MAX_PATH)) GetTempPathA(MAX_PATH, la);
	snprintf(f, MAX_PATH, "%s\\LegacySynthWrapper\\vscenv_start.log", la);
	FILE *o = fopen(f, "a"); if (!o) return;
	SYSTEMTIME t; GetLocalTime(&t);
	fprintf(o, "%02d:%02d:%02d.%03d pid %lu thread %lu: %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId(), what);
	fclose(o);
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID p) { (void)h; (void)p; if (r == DLL_PROCESS_ATTACH) early("vscenv.dll loaded"); return TRUE; }
__declspec(dllexport) DWORD WINAPI env_attach(LPVOID p) {
	(void)p; (void)dllmain_dummy;
	early("env_attach started");
	HMODULE me = GetModuleHandleA("vscenv.dll");
	GetModuleFileNameA(me, g_selfDir, MAX_PATH); *strrchr(g_selfDir, '\\') = 0;
	snprintf(g_self, MAX_PATH, "%s\\vscrun.exe", g_selfDir);
	char role[16] = {0}, bg[4] = {0};
	GetEnvironmentVariableA("VSC3W_ROLE", role, sizeof role);
	GetEnvironmentVariableA("VSC3W_BG", bg, sizeof bg);
	SetEnvironmentVariableA("VSC3W_ROLE", 0);   /* not inherited by programs it starts */
	SetEnvironmentVariableA("_NO_DEBUG_HEAP", 0);
	char mode[16] = {0}; GetEnvironmentVariableA("VSC3W_MODE", mode, sizeof mode); SetEnvironmentVariableA("VSC3W_MODE", 0);
	if (!_stricmp(role, "host")) { early(mode[0] ? "role: host (panel)" : "role: host"); DWORD r = (DWORD)host_role_init(g_selfDir, bg[0] == '1', !_stricmp(mode, "panel")); char m[64]; snprintf(m, sizeof m, "host initialisation returned %lu", r); early(m); return r; }
	early("role: program");
	char exe[MAX_PATH]; GetModuleFileNameA(0, exe, MAX_PATH);
	const char *b = strrchr(exe, '\\'); open_log(b ? b + 1 : exe);
	env_log("[vscrun] Legacy Synth Wrapper emulation layer %s, pid %lu, %s\n", ENV_VERSION, GetCurrentProcessId(), GetCommandLineA());
	common_setup();
	char d[MAX_PATH]; snprintf(d, MAX_PATH, "%s", exe); char *s = strrchr(d, '\\'); if (s) { *s = 0; env_add_search_dir(d); }
	env_iomgr_init(1);
	env_dpi_shim_install();
	env_mme_hooks();
	appmidi_install(0);
	env_set_spawn_handler(spawn);
	env_bind_process();
	return 1;
}
__declspec(dllexport) int env_run_cpl(const char *spec) {
	HMODULE me = GetModuleHandleA("vscenv.dll");
	GetModuleFileNameA(me, g_selfDir, MAX_PATH); *strrchr(g_selfDir, '\\') = 0;
	snprintf(g_self, MAX_PATH, "%s\\vscrun.exe", g_selfDir);
	open_log("control");
	env_log("[vscrun] Legacy Synth Wrapper emulation layer %s, Control_RunDLL %s\n", ENV_VERSION, spec);
	common_setup();
	env_iomgr_init(1);
	env_set_spawn_handler(spawn);
	return control_rundll(spec);
}
