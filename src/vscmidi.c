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
#include <stdlib.h>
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
	BYTE running;     // last channel status (running status, as midiOutShortMsg allows)
	BYTE cleaned;     // logged once: unused bytes were cleared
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
	HANDLE sw = OpenMutexW(SYNCHRONIZE, FALSE, VSCW_SWITCH_MUTEX);   // moving to the VSC panel: wait for it
	if (sw) { CloseHandle(sw); dlog("ensure_host: the host is moving to the VSC panel - waiting"); }
	if (inst || sw) { if (inst) CloseHandle(inst); }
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
// A short message uses 1 to 3 bytes; the rest of the DWORD is not used (midiOutShortMsg). Some players leave other
// values there (e.g. c50000c0 for a program change); VSC's MIDI driver does not ignore them (observed: a following
// transfer to its kernel driver pointed outside vscapi.dll, and the engine process ended), so only the bytes the
// message uses are passed on, as a MIDI cable would carry them.
static void dlog(const char *fmt, ...);
// setting "CleanShortMsg" (Legacy Synth Wrapper settings, on unless turned off): read again at most once a second,
// so a change reaches applications that are already playing
static volatile LONG g_clean = 1; static DWORD g_cleanAt; static int g_cleanRead;
static int clean_on(void) {
	DWORD now = GetTickCount();
	if (!g_cleanRead || now - g_cleanAt > 1000) {
		DWORD v = 1, sz = sizeof v;
		RegGetValueW(HKEY_CURRENT_USER, VSCW_REGKEY, L"CleanShortMsg", RRF_RT_REG_DWORD, 0, &v, &sz);
		if (g_cleanRead && (LONG)(v != 0) != g_clean) dlog("CleanShortMsg -> %lu", v);
		g_clean = v != 0; g_cleanAt = now; g_cleanRead = 1;
	}
	return g_clean;
}
static DWORD short_clean(void *inp, DWORD m) {
	INSTANCE *in = inp; BYTE st = (BYTE)m;
	if (!clean_on()) {   // passed on as received (running status is still tracked for when it is turned on again)
		if (st >= 0x80 && st < 0xF0) in->running = st; else if (st >= 0xF0 && st < 0xF8) in->running = 0;
		return m;
	}
	if (st < 0x80) {   // running status: the data bytes of the last channel message
		if (!in->running) return m;
		m = in->running | ((m & 0xFFFF) << 8); st = in->running;
	} else if (st < 0xF0) in->running = st;
	else if (st < 0xF8) in->running = 0;   // system common messages cancel running status (real-time ones do not)
	int len = st >= 0xF8 ? 1 : (st & 0xF0) == 0xC0 || (st & 0xF0) == 0xD0 || st == 0xF1 || st == 0xF3 ? 2 : st == 0xF2 ? 3 : st >= 0xF0 ? 1 : 3;
	DWORD c = m & (len == 1 ? 0xFF : len == 2 ? 0xFFFF : 0xFFFFFF);
	if (len >= 2) c &= ~0x8000UL;
	if (len == 3) c &= ~0x800000UL;   // data bytes are 7-bit
	if (c != m && !in->cleaned) { in->cleaned = 1; dlog("MODM_DATA %08lx: unused bytes cleared -> %08lx (logged once)", (unsigned long)m, (unsigned long)c); }
	return c;
}

// ---------------- sound state, restored when the host process changes ----------------
// VSC's engine lives in the host process (the resident helper, or the VSC panel while it is open). Switching between
// them starts a new engine with default settings, while applications go on playing. So this driver keeps the state
// each port was given (since the last reset) and sends it again, in the original order, when it finds a new host.
// Notes are not replayed. Kept per port, per process (what this application sent).
#define ST_MAXPARAM 512
#define ST_MAXSYX   512
#define ST_SYXMAX   4096
#define ST_START_WAIT 150   // ms before the state is sent to a new host
#define ST_RESET_WAIT 100   // ms after a reset message while the state is sent
typedef struct { DWORD seq; BYTE ch, nrpn, msb, lsb, v6, v38, has38; } ST_PARAM;
typedef struct { DWORD seq, key; WORD len; BYTE *d; } ST_SYX;
typedef struct {
	DWORD cc[16][128]; DWORD ccSeq[16][128];
	BYTE pc[16], pcBank[16][2]; DWORD pcSeq[16];
	DWORD bend[16], bendSeq[16], press[16], pressSeq[16];
	BYTE sel[16][3]; DWORD selSeq[16];   // current RPN/NRPN selection: kind (0 RPN, 1 NRPN), msb, lsb
	ST_PARAM prm[ST_MAXPARAM]; int nPrm;
	ST_SYX syx[ST_MAXSYX]; int nSyx;
	BYTE bank[16][2];
	DWORD hostPid;   // the host that has received this state
	int open;        // open instances of this port in this process
} PORTSTATE;
static PORTSTATE g_st[VSCW_NUM_PORTS];
static DWORD g_seq;

static void st_clear(PORTSTATE *s) {
	for (int i = 0; i < s->nSyx; i++) HeapFree(GetProcessHeap(), 0, s->syx[i].d);
	DWORD pid = s->hostPid; int open = s->open;
	ZeroMemory(s, sizeof *s); s->hostPid = pid; s->open = open;
	for (int c = 0; c < 16; c++) { s->sel[c][1] = s->sel[c][2] = 0x7F; }
}
static void st_param_data(PORTSTATE *s, int ch, int cc, BYTE v) {   // data entry for the selected RPN/NRPN
	BYTE *sel = s->sel[ch];
	if (!s->selSeq[ch] || (sel[1] == 0x7F && sel[2] == 0x7F)) return;
	ST_PARAM *p = 0;
	for (int i = 0; i < s->nPrm; i++) if (s->prm[i].ch == ch && s->prm[i].nrpn == sel[0] && s->prm[i].msb == sel[1] && s->prm[i].lsb == sel[2]) { p = &s->prm[i]; break; }
	if (!p) { if (s->nPrm >= ST_MAXPARAM) return; p = &s->prm[s->nPrm++]; ZeroMemory(p, sizeof *p); p->ch = (BYTE)ch; p->nrpn = sel[0]; p->msb = sel[1]; p->lsb = sel[2]; }
	if (cc == 6) { p->v6 = v; p->has38 = 0; } else { p->v38 = v; p->has38 = 1; }
	p->seq = ++g_seq;
}
static void st_short(UINT port, DWORD m) {
	PORTSTATE *s = &g_st[port]; BYTE st = (BYTE)m, d1 = (BYTE)(m >> 8), d2 = (BYTE)(m >> 16); int ch = st & 15;
	switch (st & 0xF0) {
	case 0xB0:
		if (d1 == 0 || d1 == 32) s->bank[ch][d1 == 32] = d2;
		if (d1 == 6 || d1 == 38) { st_param_data(s, ch, d1, d2); return; }
		if (d1 == 96 || d1 == 97) return;   // data increment/decrement: not kept
		if (d1 == 101 || d1 == 100 || d1 == 99 || d1 == 98) {
			int nrpn = d1 == 99 || d1 == 98; BYTE *sel = s->sel[ch];
			if (sel[0] != nrpn) { sel[0] = (BYTE)nrpn; sel[1] = sel[2] = 0x7F; }
			sel[d1 == 101 || d1 == 99 ? 1 : 2] = d2; s->selSeq[ch] = ++g_seq; return;
		}
		if (d1 == 121) {   // reset all controllers (GS): these return to their defaults
			static const BYTE rc[] = { 1, 11, 64, 65, 66, 67 };
			for (unsigned i = 0; i < sizeof rc; i++) s->ccSeq[ch][rc[i]] = 0;
			s->bendSeq[ch] = s->pressSeq[ch] = 0; s->selSeq[ch] = 0; s->sel[ch][1] = s->sel[ch][2] = 0x7F; return;
		}
		if (d1 >= 120 && d1 <= 125) return;   // sound/notes off, local control, omni: not state to restore
		s->cc[ch][d1] = d2; s->ccSeq[ch][d1] = ++g_seq; return;
	case 0xC0: s->pc[ch] = d1; s->pcBank[ch][0] = s->bank[ch][0]; s->pcBank[ch][1] = s->bank[ch][1]; s->pcSeq[ch] = ++g_seq; return;
	case 0xD0: s->press[ch] = d1; s->pressSeq[ch] = ++g_seq; return;
	case 0xE0: s->bend[ch] = m & 0xFFFF00; s->bendSeq[ch] = ++g_seq; return;
	}
}
// 1: a reset of a GS module (GS reset, GM System On/Off, GM2, MT-32 all parameters reset); 2: XG System On
static int st_is_reset(const BYTE *d, DWORD n) {
	if ((n >= 11 && d[1] == 0x41 && d[3] == 0x42 && d[4] == 0x12 && d[5] == 0x40 && d[6] == 0x00 && d[7] == 0x7F)
	 || (n >= 6 && d[1] == 0x7E && d[3] == 0x09)
	 || (n >= 10 && d[1] == 0x41 && d[3] == 0x16 && d[4] == 0x12 && d[5] == 0x7F)) return 1;
	if (n >= 9 && d[1] == 0x43 && d[3] == 0x4C && d[4] == 0 && d[5] == 0 && d[6] == 0x7E) return 2;
	return 0;
}
static void st_long(UINT port, const BYTE *d, DWORD n) {
	PORTSTATE *s = &g_st[port];
	if (n < 4 || d[0] != 0xF0 || d[n - 1] != 0xF7) return;
	// resets VSC (a GS sound module) carries out: everything sent before no longer applies. XG System On is not one of
	// them (VSC is not an XG module): it is kept like other messages, so a GS reset sent before it is restored too
	if (st_is_reset(d, n) == 1) st_clear(s);
	if (n > ST_SYXMAX) return;
	// the same parameter written again replaces the earlier message: Roland DT1 by model and address, others by header
	DWORD key = (n >= 10 && d[1] == 0x41 && d[4] == 0x12) ? (0x01000000u ^ ((DWORD)d[3] << 24) ^ ((DWORD)d[5] << 16) ^ ((DWORD)d[6] << 8) ^ d[7]) ^ (n << 4) : 0;
	if (!key) { key = 0x80000000u ^ n; for (DWORD i = 1; i < n && i < 6; i++) key = key * 31 + d[i]; }
	ST_SYX *x = 0;
	for (int i = 0; i < s->nSyx; i++) if (s->syx[i].key == key) { x = &s->syx[i]; HeapFree(GetProcessHeap(), 0, x->d); break; }
	if (!x) { if (s->nSyx >= ST_MAXSYX) return; x = &s->syx[s->nSyx++]; }
	x->d = HeapAlloc(GetProcessHeap(), 0, n); if (!x->d) { x->len = 0; x->seq = 0; return; }
	CopyMemory(x->d, d, n); x->len = (WORD)n; x->key = key; x->seq = ++g_seq;
}

// send the kept state to a new host (caller holds g_cs and the ring is attached)
typedef struct { DWORD seq; BYTE kind, ch; WORD i; } ST_ITEM;
static int st_cmp(const void *a, const void *b) { DWORD x = ((const ST_ITEM *)a)->seq, y = ((const ST_ITEM *)b)->seq; return x < y ? -1 : x > y; }
static int raw_put(BYTE type, BYTE port, const void *p, WORD len);
static void raw_short(BYTE port, DWORD m) { raw_put(VSCW_REC_SHORT, port, &m, 4); }
static void st_replay(UINT port) {
	PORTSTATE *s = &g_st[port];
	Sleep(ST_START_WAIT);   // the new engine has just started: it gets a moment before the state arrives
	int cap = 16 * 128 + 16 * 4 + s->nPrm + s->nSyx, n = 0;
	ST_ITEM *it = HeapAlloc(GetProcessHeap(), 0, cap * sizeof *it); if (!it) return;
	for (int c = 0; c < 16; c++) {
		for (int k = 0; k < 128; k++) if (s->ccSeq[c][k]) it[n++] = (ST_ITEM){ s->ccSeq[c][k], 1, (BYTE)c, (WORD)k };
		if (s->pcSeq[c]) it[n++] = (ST_ITEM){ s->pcSeq[c], 2, (BYTE)c, 0 };
		if (s->bendSeq[c]) it[n++] = (ST_ITEM){ s->bendSeq[c], 3, (BYTE)c, 0 };
		if (s->pressSeq[c]) it[n++] = (ST_ITEM){ s->pressSeq[c], 4, (BYTE)c, 0 };
		if (s->selSeq[c]) it[n++] = (ST_ITEM){ s->selSeq[c], 5, (BYTE)c, 0 };
	}
	for (int i = 0; i < s->nPrm; i++) it[n++] = (ST_ITEM){ s->prm[i].seq, 6, s->prm[i].ch, (WORD)i };
	for (int i = 0; i < s->nSyx; i++) if (s->syx[i].seq) it[n++] = (ST_ITEM){ s->syx[i].seq, 7, 0, (WORD)i };
	qsort(it, n, sizeof *it, st_cmp);
	BYTE p = (BYTE)port; int nShort = 0, nLong = 0;
	for (int i = 0; i < n; i++) {
		DWORD b = 0xB0 | it[i].ch; int c = it[i].ch;
		switch (it[i].kind) {
		case 1: raw_short(p, b | (it[i].i << 8) | (s->cc[c][it[i].i] << 16)); nShort++; break;
		case 2: raw_short(p, b | (0 << 8) | (s->pcBank[c][0] << 16)); raw_short(p, b | (32 << 8) | (s->pcBank[c][1] << 16));
		        raw_short(p, 0xC0 | c | (s->pc[c] << 8)); nShort += 3;
		        break;
		case 3: raw_short(p, 0xE0 | c | s->bend[c]); nShort++; break;
		case 4: raw_short(p, 0xD0 | c | (s->press[c] << 8)); nShort++; break;
		case 5: { BYTE *sel = s->sel[c]; raw_short(p, b | ((sel[0] ? 99 : 101) << 8) | (sel[1] << 16)); raw_short(p, b | ((sel[0] ? 98 : 100) << 8) | (sel[2] << 16)); nShort += 2; break; }
		case 6: { ST_PARAM *q = &s->prm[it[i].i];
		          raw_short(p, b | ((q->nrpn ? 99 : 101) << 8) | (q->msb << 16)); raw_short(p, b | ((q->nrpn ? 98 : 100) << 8) | (q->lsb << 16));
		          raw_short(p, b | (6 << 8) | (q->v6 << 16)); nShort += 3;
		          if (q->has38) { raw_short(p, b | (38 << 8) | (q->v38 << 16)); nShort++; }
		          break; }
		case 7: raw_put(VSCW_REC_LONG, p, s->syx[it[i].i].d, s->syx[it[i].i].len); nLong++;
		        // a module needs time to carry out a reset; what arrives meanwhile can be lost (players wait after
		        // one as well), so the rest follows a little later
		        if (st_is_reset(s->syx[it[i].i].d, s->syx[it[i].i].len)) Sleep(ST_RESET_WAIT);
		        break;
		}
	}
	// the selection in effect at the end is the last one the application made
	for (int c = 0; c < 16; c++) if (s->selSeq[c]) {
		int later = 0; for (int i = 0; i < s->nPrm; i++) if (s->prm[i].ch == c && s->prm[i].seq > s->selSeq[c]) later = 1;
		if (later) { BYTE *sel = s->sel[c]; raw_short(p, 0xB0 | c | ((sel[0] ? 99 : 101) << 8) | (sel[1] << 16)); raw_short(p, 0xB0 | c | ((sel[0] ? 98 : 100) << 8) | (sel[2] << 16)); }
	}
	HeapFree(GetProcessHeap(), 0, it);
	dlog("state restored on port %u for the new host (pid %lu): %d messages, %d SysEx", port, g_ring->hostPid, nShort, nLong);
}

static int raw_put(BYTE type, BYTE port, const void *p, WORD len) {   // the ring is attached; caller holds g_cs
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
static int put(BYTE type, BYTE port, const void *p, WORD len) {
	DWORD now = GetTickCount();
	if (!g_ring || !g_ring->ready || now - g_lastCheck > 1000) {
		g_lastCheck = now;
		if (!g_ring || !g_ring->ready || !host_alive()) { dlog("synth not running - restarting"); if (!ensure_host()) return 0; }
	}
	// a new host (the VSC panel was opened or closed, or the host was restarted): it has VSC's default settings,
	// so tell it which ports are open here and send the state the application had set
	for (UINT k = 0; k < VSCW_NUM_PORTS; k++) {
		PORTSTATE *s = &g_st[k];
		if (s->open > 0 && s->hostPid && s->hostPid != g_ring->hostPid) {
			DWORD pid = GetCurrentProcessId();
			if (!(type == VSCW_REC_OPEN && port == k)) for (int i = 0; i < s->open; i++) raw_put(VSCW_REC_OPEN, (BYTE)k, &pid, 4);
			st_replay(k);
		}
		s->hostPid = g_ring->hostPid;
	}
	return raw_put(type, port, p, len);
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
#ifdef TEST_AS_MAPPER   // test harness only (Wine's winmm loads a MIDI driver only as the mapper): one device
	if (msg == MODM_GETNUMDEVS) return 1;
	dev = TEST_AS_MAPPER;
#endif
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
		EnterCriticalSection(&g_cs); put(VSCW_REC_OPEN, (BYTE)dev, &pid, 4); if (g_st[dev].open++ == 0) st_clear(&g_st[dev]); LeaveCriticalSection(&g_cs);
		notify(n, MOM_OPEN, 0);
		return MMSYSERR_NOERROR;
	}
	case MODM_CLOSE: {
		if (!in) return MMSYSERR_INVALHANDLE;
		dlog("MODM_CLOSE dev %u (short msgs %lu, sysex %lu, failed %lu)", in->dev, in->nShort, in->nLong, in->nFail);
		DWORD pid = GetCurrentProcessId();
		EnterCriticalSection(&g_cs); put(VSCW_REC_CLOSE, (BYTE)in->dev, &pid, 4); if (g_st[in->dev].open > 0) g_st[in->dev].open--; LeaveCriticalSection(&g_cs);
		notify(in, MOM_CLOSE, 0);
		HeapFree(GetProcessHeap(), 0, in);
		return MMSYSERR_NOERROR;
	}
	case MODM_DATA: {
		if (!in) return MMSYSERR_INVALHANDLE;
		DWORD m = short_clean(in, (DWORD)p1);
		EnterCriticalSection(&g_cs); int ok = put(VSCW_REC_SHORT, (BYTE)in->dev, &m, 4); st_short(in->dev, m); LeaveCriticalSection(&g_cs);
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
		st_long(in->dev, (BYTE *)h->lpData, n);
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
