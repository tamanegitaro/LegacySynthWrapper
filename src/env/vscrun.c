/*
 * vscrun.c - start a program of an old installation with the Legacy Synth Wrapper emulation layer
 *
 *   vscrun.exe [/winver xp|2k|nt4|98|95|host] [/relay] <program.exe> [arguments]
 *
 * A program is started by Windows as its own process; the layer (vscenv.dll) is loaded into it before its
 * entry point (see attach.c). Its device I/O goes to the host process through the layer's device pipe
 * (buffered requests only). vscrun waits until the program ends.
 * Control Panel applets of the installation run inside the host process (see host.c), not here.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "env.h"

FILE *env_logf; int env_verbose = 1;
void env_log(const char *fmt, ...) { if (!env_logf) return; va_list a; va_start(a, fmt); vfprintf(env_logf, fmt, a); va_end(a); fflush(env_logf); }

static const char *skip_token(const char *c) {
	while (*c == ' ') c++;
	if (*c == '"') { const char *e = strchr(c + 1, '"'); c = e ? e + 1 : c + strlen(c); } else while (*c && *c != ' ') c++;
	while (*c == ' ') c++;
	return c;
}
static int ensure_host(const char *dir) {   /* the host process owns the driver */
	if (WaitNamedPipeW(env_device_pipe_name(), 0) || GetLastError() == ERROR_SEM_TIMEOUT) return 1;
	char line[MAX_PATH + 16]; snprintf(line, sizeof line, "\"%s\\vscsynth.exe\" /bg", dir);
	STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi;
	if (!CreateProcessA(0, line, 0, 0, FALSE, 0, 0, dir, &si, &pi)) return 0;
	CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
	for (int i = 0; i < 150; i++) { if (WaitNamedPipeW(env_device_pipe_name(), 0) || GetLastError() == ERROR_SEM_TIMEOUT) return 1; Sleep(100); }
	return 0;
}
int main(void) {
	char self[MAX_PATH], dir[MAX_PATH], winver[16] = "xp", layer[MAX_PATH]; int relay = 0;
	GetModuleFileNameA(0, self, MAX_PATH); snprintf(dir, MAX_PATH, "%s", self); *strrchr(dir, '\\') = 0;
	snprintf(layer, MAX_PATH, "%s\\vscenv.dll", dir);
	int argc; LPWSTR *wv = CommandLineToArgvW(GetCommandLineW(), &argc);
	const char *cl = skip_token(GetCommandLineA()); int i = 1;
	for (; i < argc; i++) {
		if (!_wcsicmp(wv[i], L"/winver") && i + 1 < argc) { WideCharToMultiByte(CP_ACP, 0, wv[++i], -1, winver, sizeof winver, 0, 0); cl = skip_token(skip_token(cl)); }
		else if (!_wcsicmp(wv[i], L"/relay")) { relay = 1; cl = skip_token(cl); }
		else break;
	}
	if (i >= argc) { MessageBoxW(0, L"使い方: vscrun.exe <プログラム> [引数]", L"Legacy Synth Wrapper", MB_ICONINFORMATION); return 1; }
	SetEnvironmentVariableA("VSC3W_WINVER", winver);
	SetEnvironmentVariableA("VSC3W_RELAY", relay ? "1" : 0);
	char la[MAX_PATH], logp[MAX_PATH];
	if (!GetEnvironmentVariableA("LOCALAPPDATA", la, MAX_PATH)) GetTempPathA(MAX_PATH, la);
	snprintf(logp, MAX_PATH, "%s\\LegacySynthWrapper", la); CreateDirectoryA(logp, 0);
	strncat(logp, "\\vscrun.log", MAX_PATH - strlen(logp) - 1);
	env_logf = fopen(logp, "a");
	env_log("---- %s\n", GetCommandLineA());
	if (!ensure_host(dir)) env_log("[vscrun] host process not available\n");
	if (StrStrIA(cl, "Control_RunDLL")) {   /* applets run in the host process: ask it through its tray command */
		char line[MAX_PATH * 2]; snprintf(line, sizeof line, "\"%s\\vscsynth.exe\" /setup", dir);
		STARTUPINFOA si = {sizeof si}; PROCESS_INFORMATION pi;
		if (CreateProcessA(0, line, 0, 0, FALSE, 0, 0, dir, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
		return 0;
	}
	char prog[MAX_PATH]; WideCharToMultiByte(CP_ACP, 0, wv[i], -1, prog, MAX_PATH, 0, 0);
	char pdir[MAX_PATH]; snprintf(pdir, MAX_PATH, "%s", prog); char *s = strrchr(pdir, '\\'); if (s) *s = 0; else GetCurrentDirectoryA(MAX_PATH, pdir);
	const char *vars[] = { "VSC3W_ROLE=app", 0 };
	PROCESS_INFORMATION pi;
	if (!env_launch_attached(prog, skip_token(cl), pdir, layer, vars, &pi)) {
		MessageBoxW(0, L"プログラムを起動できませんでした。詳細はログフォルダの vscrun.log を参照してください。", L"Legacy Synth Wrapper", MB_ICONERROR);
		return 3;
	}
	CloseHandle(pi.hThread);
	if (env_logf) { fclose(env_logf); env_logf = 0; }
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD ec = 0; GetExitCodeProcess(pi.hProcess, &ec); CloseHandle(pi.hProcess);
	return (int)ec;
}
