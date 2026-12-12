/*
 * mmdrv.c - MME (winmm installable) driver host of the Legacy Synth Wrapper emulation layer
 *
 * Does what winmm did when it loaded a "midi" driver listed under Drivers32 (Windows DDK
 * "Audio Device Messages for MIDI", mmddk.h; Wine dlls/winmm/driver.c and lolvldrv.c):
 *   OpenDriver: DriverProc(0, hdrvr, DRV_LOAD), (DRV_ENABLE), dwDriverID = (DRV_OPEN, 0, 0)
 *   MMDRV_Install: modMessage(0, DRVM_INIT, 0, 0, 0), then MODM_GETNUMDEVS / MODM_GETDEVCAPS
 *   midiOutOpen: MODM_OPEN with a MIDIOPENDESC; midiOutLongMsg: MODM_PREPARE (winmm prepares the
 *   header itself when the driver answers MMSYSERR_NOTSUPPORTED), MODM_LONGDATA, MODM_UNPREPARE.
 * GetDriverModuleHandle(hdrvr) returns the driver's module, as in Wine's driver.c.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include "env.h"

typedef DWORD (WINAPI *MSGPROC)(UINT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);
typedef LRESULT (WINAPI *DPROC)(DWORD_PTR, HDRVR, UINT, LPARAM, LPARAM);
static struct { BYTE *module; DPROC proc; MSGPROC mod; DWORD_PTR id; } g_drv;
#define MY_HDRVR ((HDRVR)&g_drv)

static HMODULE WINAPI mm_GetDriverModuleHandle(HDRVR h) { return h == MY_HDRVR ? (HMODULE)g_drv.module : GetDriverModuleHandle(h); }
static LRESULT WINAPI mm_SendDriverMessage(HDRVR h, UINT msg, LPARAM a, LPARAM b) { return h == MY_HDRVR ? g_drv.proc(g_drv.id, h, msg, a, b) : SendDriverMessage(h, msg, a, b); }
static LRESULT WINAPI mm_DefDriverProc(DWORD_PTR id, HDRVR h, UINT msg, LPARAM a, LPARAM b) { return DefDriverProc(id, h, msg, a, b); }
/* Windows XP's wave device 0 was the user's preferred playback device; on Windows 10/11 that is WAVE_MAPPER */
static MMRESULT WINAPI mm_waveOutOpen(LPHWAVEOUT ph, UINT id, LPCWAVEFORMATEX fmt, DWORD_PTR cb, DWORD_PTR inst, DWORD fl) {
	if (id == 0 && !(fl & WAVE_FORMAT_QUERY)) id = WAVE_MAPPER;
	if (fmt) env_log("[mme] waveOutOpen %lu Hz %u ch %u bit\n", (unsigned long)fmt->nSamplesPerSec, fmt->nChannels, fmt->wBitsPerSample);
	return waveOutOpen(ph, id, fmt, cb, inst, fl);
}

void env_pump(DWORD ms) {
	DWORD t0 = GetTickCount(); MSG m;
	do { while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
		MsgWaitForMultipleObjectsEx(0, 0, 2, QS_ALLINPUT, MWMO_ALERTABLE); } while (GetTickCount() - t0 < ms);
}
static int g_hooks;
void env_mme_hooks(void) {
	if (g_hooks++) return;
	env_override("winmm", "GetDriverModuleHandle", mm_GetDriverModuleHandle);
	env_override("winmm", "DrvGetModuleHandle", mm_GetDriverModuleHandle);
	env_override("winmm", "SendDriverMessage", mm_SendDriverMessage);
	env_override("winmm", "DefDriverProc", mm_DefDriverProc);
	env_override("winmm", "waveOutOpen", mm_waveOutOpen);
}
int env_mme_load(const char *dll) {
	env_mme_hooks();
	if (g_drv.module) return 1;
	g_drv.module = env_load_library(dll);
	if (!g_drv.module) { env_log("[mme] cannot load %s\n", dll); return 0; }
	g_drv.proc = env_export(g_drv.module, "DriverProc");
	g_drv.mod = env_export(g_drv.module, "modMessage");
	if (!g_drv.proc || !g_drv.mod) { env_log("[mme] %s is not a MIDI output driver\n", dll); return 0; }
	LRESULT l = g_drv.proc(0, MY_HDRVR, DRV_LOAD, 0, 0);
	LRESULT e = g_drv.proc(0, MY_HDRVR, DRV_ENABLE, 0, 0);
	g_drv.id = g_drv.proc(0, MY_HDRVR, DRV_OPEN, 0, 0);
	DWORD i = g_drv.mod(0, DRVM_INIT, 0, 0, 0);
	DWORD n = g_drv.mod(0, MODM_GETNUMDEVS, 0, 0, 0);
	env_log("[mme] %s: DRV_LOAD=%ld DRV_ENABLE=%ld DRV_OPEN=%lx DRVM_INIT=%lu devices=%lu\n", dll, (long)l, (long)e, (unsigned long)g_drv.id, i, n);
	return l != 0 && g_drv.id != 0 && n > 0;
}
void env_mme_caps(MIDIOUTCAPSW *c) { memset(c, 0, sizeof *c); if (g_drv.mod) g_drv.mod(0, MODM_GETDEVCAPS, 0, (DWORD_PTR)c, sizeof *c); }
/* every midiOutOpen is its own driver instance (dwUser), as with winmm */
DWORD_PTR env_mme_open_port(void) {
	if (!g_drv.mod) return 0;
	DWORD_PTR user = 0;
	MIDIOPENDESC od = {0}; od.hMidi = (HMIDI)MY_HDRVR;
	DWORD r = g_drv.mod(0, MODM_OPEN, (DWORD_PTR)&user, (DWORD_PTR)&od, CALLBACK_NULL);
	MIDIOUTCAPSW caps; env_mme_caps(&caps);
	env_log("[mme] MODM_OPEN \"%ls\" -> %lu\n", caps.szPname, r);
	return r == MMSYSERR_NOERROR ? (user ? user : (DWORD_PTR)-1) : 0;
}
#define U(u) ((u) == (DWORD_PTR)-1 ? 0 : (u))
void env_mme_send(DWORD_PTR u, DWORD m) { if (u) g_drv.mod(0, MODM_DATA, U(u), m, 0); }
void env_mme_sysex(DWORD_PTR u, BYTE *d, DWORD n) {
	if (!u) return;
	MIDIHDR h = {0}; h.lpData = (LPSTR)d; h.dwBufferLength = n; h.dwBytesRecorded = n;
	DWORD rp = g_drv.mod(0, MODM_PREPARE, U(u), (DWORD_PTR)&h, sizeof h);
	if (rp == MMSYSERR_NOTSUPPORTED) h.dwFlags |= MHDR_PREPARED;   /* winmm prepares it */
	DWORD rl = g_drv.mod(0, MODM_LONGDATA, U(u), (DWORD_PTR)&h, sizeof h);
	DWORD t0 = GetTickCount();
	if (rl == 0) while (!(h.dwFlags & MHDR_DONE) && GetTickCount() - t0 < 50) env_pump(0);
	if (rl || GetTickCount() - t0 > 20) env_log("[mme] sysex %lu bytes: prepare=%lu longdata=%lu flags=%lx\n", n, rp, rl, h.dwFlags);
	if (rp == MMSYSERR_NOTSUPPORTED) h.dwFlags &= ~MHDR_PREPARED;
	else g_drv.mod(0, MODM_UNPREPARE, U(u), (DWORD_PTR)&h, sizeof h);
}
void env_mme_close_port(DWORD_PTR u) { if (u) { g_drv.mod(0, MODM_RESET, U(u), 0, 0); g_drv.mod(0, MODM_CLOSE, U(u), 0, 0); } }
/* the host's own port */
static DWORD_PTR g_port;
int env_mme_open(void) { if (!g_port) g_port = env_mme_open_port(); return g_port != 0; }
void env_mme_short(DWORD m) { env_mme_send(g_port, m); }
void env_mme_long(BYTE *d, DWORD n) { env_mme_sysex(g_port, d, n); }
void env_mme_reset(void) { if (g_port) g_drv.mod(0, MODM_RESET, U(g_port), 0, 0); }
void env_mme_close(void) {
	env_mme_close_port(g_port); g_port = 0;
	if (g_drv.proc) { g_drv.proc(g_drv.id, MY_HDRVR, DRV_CLOSE, 0, 0); g_drv.proc(g_drv.id, MY_HDRVR, DRV_DISABLE, 0, 0); g_drv.proc(g_drv.id, MY_HDRVR, DRV_FREE, 0, 0); }
}
