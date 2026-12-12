/*
 * attach.c - start a program of an old installation with the Legacy Synth Wrapper emulation layer
 *
 * The program is started by Windows as its own process, exactly as on its original system (so an EXE without
 * relocations gets its image base, its imports are loaded by the system loader, its TLS and exception tables
 * are registered). Before its entry point runs, the layer DLL (vscenv.dll) is loaded into the process and
 * binds the program's imports (the import address table exists to be filled in at load time; Wine fills it
 * with its own DLLs in the same way). Nothing of the program is modified: no code byte is written.
 *
 * Getting control before the entry point uses the documented Windows debugging API: a process created with
 * DEBUG_ONLY_THIS_PROCESS stops at its initial breakpoint; there a hardware execution breakpoint (debug
 * register, no memory is written) is set on the program's entry point, and - as a second trigger - the page of
 * the entry point is made a guard page (its protection only; nothing in it changes); when that triggers, the thread
 * executes the entry point's first instruction with the trap flag set and is held at the trap. When the main thread reaches it, the
 * loader has finished; the thread is held, the layer is loaded with a remote thread and initialised, the
 * debugger detaches and the main thread continues into the program's entry point.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "env.h"

static WCHAR g_pipe[96];
const WCHAR *env_device_pipe_name(void) {   /* per log-on session */
	if (!g_pipe[0]) { DWORD s = 0; ProcessIdToSessionId(GetCurrentProcessId(), &s); _snwprintf(g_pipe, 95, L"\\\\.\\pipe\\VSC3W_Device_v1_%lu", s); }
	return g_pipe;
}
/* address of an export of a DLL in another process with the same layout (same file, own load address) */
static DWORD remote_export(const char *dllPath, const char *name, DWORD remoteBase) {
	HMODULE l = LoadLibraryExA(dllPath, 0, DONT_RESOLVE_DLL_REFERENCES);
	if (!l) return 0;
	BYTE *f = (BYTE *)GetProcAddress(l, name);
	DWORD r = f ? remoteBase + (DWORD)(f - (BYTE *)l) : 0;
	FreeLibrary(l);
	return r;
}
/* modules seen during start-up, to name the place of an exception in the log */
static struct { DWORD base; char name[48]; } g_mods[96]; static int g_nmods;
static void mod_add(DWORD base, const char *path) {
	if (g_nmods >= 96) return;
	const char *b = strrchr(path, '\\'); b = b ? b + 1 : path;
	g_mods[g_nmods].base = base; lstrcpynA(g_mods[g_nmods].name, b, 48); g_nmods++;
}
static void where(DWORD a, char *out, int n) {
	int best = -1; for (int i = 0; i < g_nmods; i++) if (g_mods[i].base <= a && (best < 0 || g_mods[i].base > g_mods[best].base)) best = i;
	if (best >= 0 && a - g_mods[best].base < 0x4000000) snprintf(out, n, "%s+%lx", g_mods[best].name, a - g_mods[best].base); else snprintf(out, n, "?");
}
static const char *role_of(DWORD tid, DWORD mainId, DWORD loaderId, DWORD initId) {
	return tid == mainId ? "main" : tid == loaderId ? "layer load" : tid == initId ? "layer init" : "other";
}

/* env: extra "NAME=VALUE" pairs for the child (role, install dir, ...), NUL-separated, double-NUL terminated */
int env_launch_attached(const char *exe, const char *args, const char *dir, const char *layerDll, const char *const *vars, PROCESS_INFORMATION *out) {
	char cmd[4096]; snprintf(cmd, sizeof cmd, "\"%s\"%s%s", exe, args && *args ? " " : "", args ? args : "");
	for (int i = 0; vars && vars[i]; i++) { char n[64]; const char *e = strchr(vars[i], '='); if (!e || e - vars[i] >= 63) continue; memcpy(n, vars[i], e - vars[i]); n[e - vars[i]] = 0; SetEnvironmentVariableA(n, e + 1); }
	SetEnvironmentVariableA("_NO_DEBUG_HEAP", "1");   /* normal heap although started under a debugger */
	STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
	if (!CreateProcessA(exe, cmd, 0, 0, FALSE, DEBUG_ONLY_THIS_PROCESS, 0, dir, &si, &pi)) { env_log("[attach] CreateProcess(%s) failed %lu\n", exe, GetLastError()); return 0; }
	DebugSetProcessKillOnExit(FALSE);
	int ok = 0, attached = 0, armed = 0; DWORD layerBase = 0, entry = 0, guardProt = 0, rearmThread = 0; int viaGuard = 0;
	char nd[4] = {0}; int noDr = GetEnvironmentVariableA("VSC3W_TEST_NODR", nd, sizeof nd) > 0;   /* test the guard-page path */ HANDLE loader = 0, initThread = 0; DWORD loaderId = 0, initId = 0;
	void *remoteName = 0;
	DEBUG_EVENT ev;
	while (WaitForDebugEvent(&ev, 30000)) {
		DWORD cont = DBG_CONTINUE;
		switch (ev.dwDebugEventCode) {
		case CREATE_PROCESS_DEBUG_EVENT: {
			if (ev.u.CreateProcessInfo.hFile) CloseHandle(ev.u.CreateProcessInfo.hFile);
			BYTE h[1024]; SIZE_T rd = 0; DWORD base = (DWORD)ev.u.CreateProcessInfo.lpBaseOfImage;
			if (ReadProcessMemory(pi.hProcess, (void *)base, h, sizeof h, &rd) && rd >= 0x200) {
				IMAGE_NT_HEADERS32 *nt = (IMAGE_NT_HEADERS32 *)(h + ((IMAGE_DOS_HEADER *)h)->e_lfanew);
				entry = base + nt->OptionalHeader.AddressOfEntryPoint;
			}
			env_log("[attach] %s at %08lx, entry point %08lx\n", exe, base, entry);
			mod_add(base, exe);
			break;
		}
		case LOAD_DLL_DEBUG_EVENT:
			if (ev.u.LoadDll.hFile) {
				char p[MAX_PATH]; DWORD n = GetFinalPathNameByHandleA(ev.u.LoadDll.hFile, p, MAX_PATH, 0);
				const char *b = strrchr(layerDll, '\\'); b = b ? b + 1 : layerDll;
				if (n && n < MAX_PATH) { const char *pb = strrchr(p, '\\'); pb = pb ? pb + 1 : p; if (!_stricmp(pb, b)) layerBase = (DWORD)ev.u.LoadDll.lpBaseOfDll; mod_add((DWORD)ev.u.LoadDll.lpBaseOfDll, p); }
				CloseHandle(ev.u.LoadDll.hFile);
			}
			break;
		case EXCEPTION_DEBUG_EVENT:
			cont = DBG_EXCEPTION_NOT_HANDLED;
			{ char w[96]; EXCEPTION_RECORD *er = &ev.u.Exception.ExceptionRecord; where((DWORD)er->ExceptionAddress, w, sizeof w);
			  env_log("[attach] exception %08lx at %08lx (%s) thread %lu [%s] first chance %lu", er->ExceptionCode, (DWORD)er->ExceptionAddress, w,
				ev.dwThreadId, role_of(ev.dwThreadId, pi.dwThreadId, loaderId, initId), ev.u.Exception.dwFirstChance);
			  if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) env_log(" (%s %08lx)", er->ExceptionInformation[0] == 8 ? "execute" : er->ExceptionInformation[0] ? "write" : "read", (DWORD)er->ExceptionInformation[1]);
			  env_log("\n"); }
			if (!attached && (ev.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_BREAKPOINT || ev.u.Exception.ExceptionRecord.ExceptionCode == 0x4000001F /* STATUS_WX86_BREAKPOINT */)) {
				/* initial breakpoint(s) (the loader is still initialising the process): arm a hardware execution
				   breakpoint (debug register DR0) on the program's entry point. A 32-bit program on 64-bit Windows
				   (WoW64) stops twice, once for the 64-bit and once for the 32-bit part of the loader; the 32-bit
				   thread context, which holds the debug registers that count, only exists at the second stop, so the
				   breakpoint is (re)armed at every such stop. */
				cont = DBG_CONTINUE; armed++;
				CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
				BOOL g = GetThreadContext(pi.hThread, &c);
				c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
				c.Dr0 = entry; c.Dr7 = (c.Dr7 & ~0xF0003UL) | 1;   /* local enable, execute, 1 byte */
				BOOL st = noDr ? FALSE : SetThreadContext(pi.hThread, &c);
				/* second, independent trigger: a guard page on the page of the entry point (only the page's
				   protection changes, never its contents); the system reports its first use to the debugger */
				MEMORY_BASIC_INFORMATION mi;
				if (!guardProt && VirtualQueryEx(pi.hProcess, (void *)entry, &mi, sizeof mi)) guardProt = mi.Protect & ~PAGE_GUARD;
				DWORD op; BOOL gp = guardProt && VirtualProtectEx(pi.hProcess, (void *)(entry & ~0xFFFUL), 1, guardProt | PAGE_GUARD, &op);
				env_log("[attach] entry point watched (stop %d: debug register get %d set %d, guard page %d)\n", armed, g, st, gp);
			} else if (armed && !attached && ev.dwThreadId == pi.dwThreadId && (DWORD)ev.u.Exception.ExceptionRecord.ExceptionAddress == entry &&
			           ev.u.Exception.ExceptionRecord.ExceptionCode == STATUS_GUARD_PAGE_VIOLATION) {
				/* the guard page caught the entry point: the thread is not held inside the guard-page fault;
				   it executes one instruction with the trap flag set and is held at the following trap */
				cont = DBG_CONTINUE; viaGuard = 1;
				CONTEXT c; c.ContextFlags = CONTEXT_CONTROL; GetThreadContext(pi.hThread, &c); c.EFlags |= 0x100; SetThreadContext(pi.hThread, &c);
			} else if (armed && !attached && ev.dwThreadId == pi.dwThreadId && ev.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_SINGLE_STEP &&
			           ((DWORD)ev.u.Exception.ExceptionRecord.ExceptionAddress == entry || viaGuard)) {
				/* the loader has finished; the entry point has not run yet */
				cont = DBG_CONTINUE; attached = 1;
				{ MEMORY_BASIC_INFORMATION mi; VirtualQueryEx(pi.hProcess, (void *)entry, &mi, sizeof mi);
				  env_log("[attach] entry point reached (%s), page protection now %lx, at first stop %lx\n", viaGuard ? "guard page, then one instruction" : "debug register", mi.Protect, guardProt); }
				CONTEXT c; c.ContextFlags = CONTEXT_DEBUG_REGISTERS | CONTEXT_CONTROL;
				GetThreadContext(pi.hThread, &c); c.Dr0 = 0; c.Dr7 &= ~0xF0003UL; c.EFlags &= ~0x100UL; SetThreadContext(pi.hThread, &c);
				DWORD op; VirtualProtectEx(pi.hProcess, (void *)(entry & ~0xFFFUL), 1, guardProt, &op);   /* page as it was */
				DWORD sc = SuspendThread(pi.hThread);
				env_log("[attach] main thread held (suspend count before %ld)\n", (long)sc);
				remoteName = VirtualAllocEx(pi.hProcess, 0, MAX_PATH, MEM_COMMIT, PAGE_READWRITE);
				WriteProcessMemory(pi.hProcess, remoteName, layerDll, strlen(layerDll) + 1, 0);
				DWORD ll = (DWORD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA");
				loader = CreateRemoteThread(pi.hProcess, 0, 0, (LPTHREAD_START_ROUTINE)ll, remoteName, 0, &loaderId);
				env_log("[attach] loading the layer: LoadLibraryA %08lx, thread %lu\n", ll, loaderId);
				if (!loader) { env_log("[attach] cannot load the layer (%lu)\n", GetLastError()); goto fail; }
			} else if (armed && !attached && ev.u.Exception.ExceptionRecord.ExceptionCode == STATUS_GUARD_PAGE_VIOLATION) {
				cont = DBG_CONTINUE; rearmThread = ev.dwThreadId;
				HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, ev.dwThreadId);
				if (t) { CONTEXT c; c.ContextFlags = CONTEXT_CONTROL; GetThreadContext(t, &c); c.EFlags |= 0x100; SetThreadContext(t, &c); CloseHandle(t); }
			} else if (armed && !attached && ev.u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_SINGLE_STEP && ev.dwThreadId == rearmThread) {
				cont = DBG_CONTINUE; rearmThread = 0;
				DWORD op; VirtualProtectEx(pi.hProcess, (void *)(entry & ~0xFFFUL), 1, guardProt | PAGE_GUARD, &op);
			}
			break;
		case EXIT_THREAD_DEBUG_EVENT:
			if (loader && ev.dwThreadId == loaderId) {
				/* the thread's result comes with the event (GetExitCodeThread may still say STILL_ACTIVE here);
				   the module's address is also known from its load event - both must agree */
				DWORD base = ev.u.ExitThread.dwExitCode; CloseHandle(loader); loader = 0;
				env_log("[attach] layer load finished: result %08lx, load event %08lx\n", base, layerBase);
				if (layerBase) base = layerBase;
				else if (base < 0x10000 || (base & 0xFFFF)) base = 0;
				if (!base) { env_log("[attach] layer did not load\n"); goto fail; }
				DWORD fn = remote_export(layerDll, "env_attach", base);
				env_log("[attach] layer at %08lx, env_attach %08lx\n", base, fn);
				initThread = CreateRemoteThread(pi.hProcess, 0, 1 << 20, (LPTHREAD_START_ROUTINE)fn, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, &initId);
				env_log("[attach] starting the layer, thread %lu\n", initId);
				if (!initThread) { env_log("[attach] cannot start the layer (%lu)\n", GetLastError()); goto fail; }
			} else if (initThread && ev.dwThreadId == initId) {
				DWORD r = ev.u.ExitThread.dwExitCode; CloseHandle(initThread); initThread = 0;
				ok = r == 1;
				if (!ok) env_log("[attach] layer initialisation failed (%lu)\n", r);
				ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
				DebugActiveProcessStop(pi.dwProcessId);
				if (ok) ResumeThread(pi.hThread); else TerminateProcess(pi.hProcess, 1);
				goto done;
			}
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			if (armed && !attached) env_log("[attach] the program ran without the layer: the entry point was not caught\n");
			env_log("[attach] %s ended during start-up (exit code %08lx)\n", exe, ev.u.ExitProcess.dwExitCode);
			ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
			goto closed;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
	}
	env_log("[attach] no answer from %s\n", exe);
fail:
	DebugActiveProcessStop(pi.dwProcessId);
	TerminateProcess(pi.hProcess, 1);
closed:
	CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
	return 0;
done:
	if (out) *out = pi; else { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
	return ok;
}
