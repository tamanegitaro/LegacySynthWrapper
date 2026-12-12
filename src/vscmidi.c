// vscmidi.c - user-mode WinMM MIDI output driver for Legacy Synth Wrapper (built for x86 and x64).
// Exposes two MIDI OUT devices and forwards everything to vscsynth.exe through shared memory.
//   device 0: "Legacy Synth Wrapper"             (GS / GM as-is)
//   device 1: "Legacy Synth Wrapper MT-32" (MT-32 software -> GS CM-64/32L map)
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include "ipc.h"
#include <stdarg.h>
#ifndef RRF_SUBKEY_WOW6464KEY
#define RRF_SUBKEY_WOW6464KEY 0x00010000
#endif
#ifndef RRF_SUBKEY_WOW6432KEY
#define RRF_SUBKEY_WOW6432KEY 0x00020000
#endif
#ifndef MM_UNMAPPED
#define MM_UNMAPPED 0xffff
#endif
#ifndef MM_PID_UNMAPPED
#define MM_PID_UNMAPPED 0xffff
#endif

static HANDLE g_map, g_mutex, g_event;
static VSCW_RING *g_ring;
static CRITICAL_SECTION g_cs;
static HINSTANCE g_hinst;

typedef struct {
	UINT dev;
	DWORD_PTR cb, cbInst;
	DWORD flags;
	HMIDIOUT hmo;
	DWORD nShort, nLong, nFail;
} INSTANCE;

// ---------------- logging: %LOCALAPPDATA%\LegacySynthWrapper\driver.log ----------------
static void dlog(const char *fmt, ...) {
	char dir[MAX_PATH], path[MAX_PATH], exe[MAX_PATH], line[1024];
	if (!GetEnvironmentVariableA("LOCALAPPDATA", dir, MAX_PATH)) return;
	lstrcatA(dir, "\\LegacySynthWrapper"); CreateDirectoryA(dir, 0);
	wsprintfA(path, "%s\\driver.log", dir);
	GetModuleFileNameA(0, exe, MAX_PATH);
	const char *b = exe; for (const char *p = exe; *p; p++) if (*p == '\\') b = p + 1;
	SYSTEMTIME t; GetLocalTime(&t);
	int n = wsprintfA(line, "%02d/%02d %02d:%02d:%02d.%03d [%s pid %lu %dbit] ", t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, b, GetCurrentProcessId(), (int)sizeof(void *) * 8);
	va_list a; va_start(a, fmt); n += wvsprintfA(line + n, fmt, a); va_end(a);
	line[n++] = '\r'; line[n++] = '\n';
	HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS, 0, 0);
	if (f == INVALID_HANDLE_VALUE) return;
	if (GetFileSize(f, 0) > 2 * 1024 * 1024) { CloseHandle(f); DeleteFileA(path); f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS, 0, 0); if (f == INVALID_HANDLE_VALUE) return; }
	DWORD w; WriteFile(f, line, n, &w, 0); CloseHandle(f);
}

static const WCHAR *devName[VSCW_NUM_PORTS] = { L"Legacy Synth Wrapper", L"Legacy Synth Wrapper MT-32" };

BOOL WINAPI DllMain(HINSTANCE h, DWORD r, LPVOID p) {
	(void)p;
	if (r == DLL_PROCESS_ATTACH) { g_hinst = h; DisableThreadLibraryCalls(h); InitializeCriticalSection(&g_cs); }
	return TRUE;
}

static int attach_ring(void) {
	if (g_ring && g_ring->ready && g_ring->magic == VSCW_MAGIC) return 1;
	if (g_ring) { UnmapViewOfFile(g_ring); g_ring = 0; }
	if (g_map) { CloseHandle(g_map); g_map = 0; }
	g_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, VSCW_MAP_NAME);
	if (!g_map) return 0;
	g_ring = MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VSCW_RING));
	if (!g_ring || g_ring->magic != VSCW_MAGIC || !g_ring->ready) return 0;
	if (!g_mutex) g_mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, VSCW_MUTEX_NAME);
	if (!g_event) g_event = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_EVENT_NAME);
	return g_mutex && g_event;
}

static int host_alive(void) {
	if (!g_ring || !g_ring->ready) return 0;
	HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, g_ring->hostPid);
	if (!h) return 0;
	int alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
	CloseHandle(h);
	return alive;
}

static int get_install_dir(WCHAR *out, DWORD cch) {
	DWORD sz = cch * sizeof(WCHAR);
	if (!RegGetValueW(HKEY_LOCAL_MACHINE, VSCW_REGKEY, L"InstallDir", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, 0, out, &sz)) return 1;
	sz = cch * sizeof(WCHAR);
	return !RegGetValueW(HKEY_LOCAL_MACHINE, VSCW_REGKEY, L"InstallDir", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, 0, out, &sz);
}

// make sure vscsynth.exe is running and its shared memory is ready (it may take a few seconds to load the wave table)
static int ensure_host(void) {
	if (attach_ring() && host_alive()) return 1;
	WCHAR dir[MAX_PATH], exe[MAX_PATH + 32], cmd[MAX_PATH + 64];
	if (!get_install_dir(dir, MAX_PATH)) { dlog("ensure_host: InstallDir not found in registry"); return 0; }
	wsprintfW(exe, L"%s\\%s", dir, VSCW_HOST_EXE);
	wsprintfW(cmd, L"\"%s\" /bg", exe);
	HANDLE inst = OpenMutexW(SYNCHRONIZE, FALSE, VSCW_HOST_MUTEX);   // already starting?
	if (inst) CloseHandle(inst);
	else {
		STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
		if (!CreateProcessW(exe, cmd, 0, 0, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, 0, dir, &si, &pi)) { dlog("ensure_host: CreateProcess failed (%lu) %ls", GetLastError(), exe); return 0; }
		dlog("ensure_host: started vscsynth pid %lu", pi.dwProcessId);
		CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
	}
	for (int i = 0; i < 300; i++) {            // up to 30 s
		Sleep(100);
		if (attach_ring() && host_alive()) { dlog("ensure_host: synth ready after %d ms", (i + 1) * 100); return 1; }
	}
	dlog("ensure_host: synth did not become ready within 30 s (see vscsynth.log)");
	return 0;
}

static DWORD g_lastCheck;
static int put(BYTE type, BYTE port, const void *p, WORD len) {
	DWORD now = GetTickCount();
	if (!g_ring || !g_ring->ready || now - g_lastCheck > 1000) {
		g_lastCheck = now;
		if (!g_ring || !g_ring->ready || !host_alive()) { dlog("synth not running - restarting"); if (!ensure_host()) return 0; }
	}
	DWORD w = WaitForSingleObject(g_mutex, 2000);
	if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) return 0;
	int ok = 1;
	for (int tries = 0; !vscw_ring_put(g_ring, type, port, p, len); tries++) {   // ring full: let the host drain
		ReleaseMutex(g_mutex); SetEvent(g_event); Sleep(2);
		if (tries > 500) { ok = 0; WaitForSingleObject(g_mutex, 2000); break; }
		w = WaitForSingleObject(g_mutex, 2000);
		if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) return 0;
	}
	ReleaseMutex(g_mutex);
	SetEvent(g_event);
	return ok;
}

static void notify(INSTANCE *in, UINT msg, DWORD_PTR p1) {
	DriverCallback(in->cb, HIWORD(in->flags), (HDRVR)in->hmo, msg, in->cbInst, p1, 0);
}

static DWORD getcaps(UINT dev, MIDIOUTCAPSW *c, DWORD_PTR size) {
	MIDIOUTCAPSW caps; ZeroMemory(&caps, sizeof caps);
	caps.wMid = MM_UNMAPPED; caps.wPid = (WORD)(0x5600 + dev);
	caps.vDriverVersion = 0x0100;
	lstrcpynW(caps.szPname, devName[dev], MAXPNAMELEN);
	caps.wTechnology = MOD_SWSYNTH;
	caps.wVoices = 64; caps.wNotes = 64; caps.wChannelMask = 0xFFFF; caps.dwSupport = 0;
	CopyMemory(c, &caps, size < sizeof caps ? size : sizeof caps);
	return MMSYSERR_NOERROR;
}

__declspec(dllexport) LRESULT WINAPI DriverProc(DWORD_PTR id, HDRVR h, UINT msg, LPARAM p1, LPARAM p2) {
	(void)id; (void)h; (void)p1; (void)p2;
	switch (msg) {
	case DRV_LOAD: dlog("DRV_LOAD"); return 1;
	case DRV_FREE: case DRV_ENABLE: case DRV_DISABLE: case DRV_OPEN: case DRV_CLOSE: return 1;
	case DRV_QUERYCONFIGURE: return 0;
	case DRV_INSTALL: case DRV_REMOVE: return DRVCNF_OK;
	}
	return DefDriverProc(id, h, msg, p1, p2);
}

__declspec(dllexport) DWORD WINAPI modMessage(UINT dev, UINT msg, DWORD_PTR user, DWORD_PTR p1, DWORD_PTR p2) {
	INSTANCE *in = (INSTANCE *)user;
	switch (msg) {
	case DRVM_INIT: case DRVM_EXIT: case DRVM_ENABLE: case DRVM_DISABLE: return MMSYSERR_NOERROR;
	case MODM_GETNUMDEVS: { static int once; if (!once++) dlog("MODM_GETNUMDEVS"); return VSCW_NUM_PORTS; }
	case MODM_GETDEVCAPS: return dev < VSCW_NUM_PORTS ? getcaps(dev, (MIDIOUTCAPSW *)p1, p2) : MMSYSERR_BADDEVICEID;
	case MODM_OPEN: {
		if (dev >= VSCW_NUM_PORTS) return MMSYSERR_BADDEVICEID;
		MIDIOPENDESC *od = (MIDIOPENDESC *)p1;
		DWORD t0 = GetTickCount();
		dlog("MODM_OPEN dev %u flags %lx", dev, (DWORD)p2);
		EnterCriticalSection(&g_cs);
		int ok = ensure_host();
		LeaveCriticalSection(&g_cs);
		dlog("MODM_OPEN dev %u -> %s (%lu ms)", dev, ok ? "OK" : "FAILED", GetTickCount() - t0);
		if (!ok) return MMSYSERR_NODRIVER;
		INSTANCE *n = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *n);
		if (!n) return MMSYSERR_NOMEM;
		n->dev = dev; n->cb = od->dwCallback; n->cbInst = od->dwInstance; n->flags = (DWORD)p2; n->hmo = (HMIDIOUT)od->hMidi;
		*(DWORD_PTR *)user = (DWORD_PTR)n;
		DWORD pid = GetCurrentProcessId();
		EnterCriticalSection(&g_cs); put(VSCW_REC_OPEN, (BYTE)dev, &pid, 4); LeaveCriticalSection(&g_cs);
		notify(n, MOM_OPEN, 0);
		return MMSYSERR_NOERROR;
	}
	case MODM_CLOSE: {
		if (!in) return MMSYSERR_INVALHANDLE;
		dlog("MODM_CLOSE dev %u (short msgs %lu, sysex %lu, failed %lu)", in->dev, in->nShort, in->nLong, in->nFail);
		DWORD pid = GetCurrentProcessId();
		EnterCriticalSection(&g_cs); put(VSCW_REC_CLOSE, (BYTE)in->dev, &pid, 4); LeaveCriticalSection(&g_cs);
		notify(in, MOM_CLOSE, 0);
		HeapFree(GetProcessHeap(), 0, in);
		return MMSYSERR_NOERROR;
	}
	case MODM_DATA: {
		if (!in) return MMSYSERR_INVALHANDLE;
		DWORD m = (DWORD)p1;
		EnterCriticalSection(&g_cs); int ok = put(VSCW_REC_SHORT, (BYTE)in->dev, &m, 4); LeaveCriticalSection(&g_cs);
		in->nShort++;
		if (in->nShort <= 3) dlog("MODM_DATA %08lx -> %s", m, ok ? "ok" : "fail");
		if (!ok && in->nFail++ < 5) dlog("MODM_DATA failed (synth not reachable)");
		return MMSYSERR_NOERROR;   // never fail: some apps stop playback on errors
	}
	case MODM_LONGDATA: {
		if (!in) return MMSYSERR_INVALHANDLE;
		MIDIHDR *h = (MIDIHDR *)p1;
		if (!h || !(h->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
		DWORD n = h->dwBufferLength;
		EnterCriticalSection(&g_cs);
		for (DWORD off = 0; off < n; off += 60000) {
			DWORD chunk = n - off > 60000 ? 60000 : n - off;
			put(VSCW_REC_LONG, (BYTE)in->dev, h->lpData + off, (WORD)chunk);
		}
		LeaveCriticalSection(&g_cs);
		if (in->nLong++ < 3) dlog("MODM_LONGDATA %lu bytes", n);
		h->dwFlags &= ~MHDR_INQUEUE; h->dwFlags |= MHDR_DONE;
		notify(in, MOM_DONE, (DWORD_PTR)h);
		return MMSYSERR_NOERROR;
	}
	case MODM_PREPARE: case MODM_UNPREPARE: return MMSYSERR_NOTSUPPORTED;   // let winmm handle it
	case MODM_RESET: {
		if (!in) return MMSYSERR_INVALHANDLE;
		dlog("MODM_RESET dev %u", in->dev);
		EnterCriticalSection(&g_cs); put(VSCW_REC_RESET, (BYTE)in->dev, 0, 0); LeaveCriticalSection(&g_cs);
		return MMSYSERR_NOERROR;
	}
	case MODM_GETVOLUME: case MODM_SETVOLUME: return MMSYSERR_NOTSUPPORTED;
	}
	{ static int unk; if (unk++ < 10) dlog("unhandled message %u", msg); }
	return MMSYSERR_NOTSUPPORTED;
}
