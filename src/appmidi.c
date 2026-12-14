// appmidi.c - MIDI output as the programs of the old installation saw it (part of vscenv.dll, app role)
//
// On the original system Roland's MME driver (vscapi.dll, Drivers32 "midi" entry) appeared in every program's
// winmm device list. The layer shows it the same way to programs it runs: device 0 is that driver, named and
// described by the driver itself (winmm-style DRV_LOAD/DRV_ENABLE/DRV_OPEN/DRVM_INIT, then MODM_GETDEVCAPS),
// and the devices of the current Windows follow.
//  - in the host process (the VSC panel while it is open) each midiOutOpen is a MODM_OPEN instance of the driver;
//  - in other processes MIDI goes to the host through the wrapper's MIDI channel (the same shared memory as
//    the "Legacy Synth Wrapper" port), where the one running VSC engine plays it.
// Only documented winmm/mmddk interfaces are used.
//
// Copyright (C) 2026 Legacy Synth Wrapper contributors
// SPDX-License-Identifier: LGPL-2.1-or-later   (see env/env.h and LICENSES/LGPL-2.1.txt)
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <string.h>
#include "ipc.h"
#include "env/env.h"

int host_wait_ready(DWORD ms);
static HANDLE g_map, g_mutex, g_event;
static VSCW_RING *g_ring;
static MIDIOUTCAPSW g_caps;
static int g_capsOk;
#define VSC_HMO_BASE 0x56534300
#define NMO 8
static struct { DWORD_PTR cb, inst; DWORD flags; int open; DWORD_PTR port; int mt; } g_mo[NMO];
static int slot(HMIDIOUT h) { ULONG_PTR v = (ULONG_PTR)h; return (v >= VSC_HMO_BASE + 1 && v <= VSC_HMO_BASE + NMO && g_mo[v - VSC_HMO_BASE - 1].open) ? (int)(v - VSC_HMO_BASE - 1) : -1; }
#define IS_OURS(h) (slot(h) >= 0)

static void get_caps(void) {
	if (g_capsOk) return;
	/* as winmm did in every process: the installed driver is opened (DRV_LOAD, DRV_ENABLE, DRV_OPEN, DRVM_INIT,
	   which do not touch the device) and asked for its capabilities */
	memset(&g_caps, 0, sizeof g_caps);
	DWORD r = MMSYSERR_NODRIVER;
	if (env_mme_load("vscapi.dll")) { env_mme_caps(&g_caps); r = g_caps.szPname[0] ? 0 : MMSYSERR_ERROR; }
	env_log("[midi] driver caps: result %lu, \"%ls\" mid %u pid %u tech %u voices %u support %lx\n", r, g_caps.szPname, g_caps.wMid, g_caps.wPid, g_caps.wTechnology, g_caps.wVoices, g_caps.dwSupport);
	if (r) {
		lstrcpyW(g_caps.szPname, L"Roland VSC"); g_caps.wTechnology = MOD_SWSYNTH; g_caps.wVoices = 64; g_caps.wNotes = 64; g_caps.wChannelMask = 0xffff;
	}
	g_capsOk = 1;
}
static int g_direct;   /* 1: the host (driver + renderer) is in this process */
static int direct(void) { return g_direct; }
static int ring(void) {
	if (g_ring && g_ring->ready && g_ring->magic == VSCW_MAGIC) return 1;
	for (int i = 0; i < 300; i++) {
		if (!g_map) g_map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, VSCW_MAP_NAME);
		if (g_map && !g_ring) g_ring = MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(VSCW_RING));
		if (!g_mutex) g_mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, VSCW_MUTEX_NAME);
		if (!g_event) g_event = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_EVENT_NAME);
		if (g_ring && g_mutex && g_event && g_ring->ready && g_ring->magic == VSCW_MAGIC) return 1;
		Sleep(100);
	}
	return 0;
}
// "VSC panel in MT-32 mode" (Legacy Synth Wrapper settings): the panel's MIDI goes through the MT-32 map,
// as on the "Legacy Synth Wrapper MT-32" port
int mt32map_panel(void);
void mt32map_open_on(DWORD_PTR port);
void mt32map_short_on(DWORD_PTR port, DWORD m);
void mt32map_long_on(DWORD_PTR port, BYTE *d, DWORD n);
static const BYTE g_gsReset[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};
static int mt_mode(int k) {   // follows the setting; switching sets the map up, or back to GS
	int want = mt32map_panel();
	if (want != g_mo[k].mt) {
		g_mo[k].mt = want;
		env_log("[midi] VSC panel: %s\n", want ? "MT-32 mode" : "normal mode");
		if (want) mt32map_open_on(g_mo[k].port);
		else if (direct()) { env_mme_sysex(g_mo[k].port, (BYTE *)g_gsReset, sizeof g_gsReset); Sleep(60); }
	}
	return want;
}
static void put(int k, BYTE type, const void *p, WORD len) {
	if (direct()) {
		DWORD_PTR u = g_mo[k].port;
		if (type == VSCW_REC_SHORT) { if (mt_mode(k)) mt32map_short_on(u, *(DWORD *)p); else env_mme_send(u, *(DWORD *)p); }
		else if (type == VSCW_REC_LONG) { if (mt_mode(k)) mt32map_long_on(u, (BYTE *)p, len); else env_mme_sysex(u, (BYTE *)p, len); }
		else if (type == VSCW_REC_RESET) for (int ch = 0; ch < 16; ch++) env_mme_send(u, 0xB0 | ch | (123 << 8));
		else if (type == VSCW_REC_CLOSE) { env_mme_close_port(u); g_mo[k].port = 0; }
		return;
	}
	if (!ring()) return;
	WaitForSingleObject(g_mutex, INFINITE);
	for (int tries = 0; !vscw_ring_put(g_ring, type, VSCW_PORT_GS, p, len) && tries < 500; tries++) { ReleaseMutex(g_mutex); SetEvent(g_event); Sleep(2); WaitForSingleObject(g_mutex, INFINITE); }
	ReleaseMutex(g_mutex);
	SetEvent(g_event);
}
static void cb(int k, UINT msg, DWORD_PTR p1) { if (g_mo[k].cb) DriverCallback(g_mo[k].cb, HIWORD(g_mo[k].flags), (HDRVR)(ULONG_PTR)(VSC_HMO_BASE + 1 + k), msg, g_mo[k].inst, p1, 0); }
static int is_vsc(UINT_PTR id) { return id == 0 || IS_OURS((HMIDIOUT)id); }

static UINT WINAPI am_midiOutGetNumDevs(void) { return midiOutGetNumDevs() + 1; }
static MMRESULT WINAPI am_midiOutGetDevCapsW(UINT_PTR id, LPMIDIOUTCAPSW c, UINT sz) {
	if (id == (UINT_PTR)-1 || id == MIDI_MAPPER) return midiOutGetDevCapsW(id, c, sz);
	if (!is_vsc(id)) return midiOutGetDevCapsW(id - 1, c, sz);
	get_caps(); memcpy(c, &g_caps, sz < sizeof g_caps ? sz : sizeof g_caps); return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI am_midiOutGetDevCapsA(UINT_PTR id, LPMIDIOUTCAPSA c, UINT sz) {
	if (id == (UINT_PTR)-1 || id == MIDI_MAPPER) return midiOutGetDevCapsA(id, c, sz);
	if (!is_vsc(id)) return midiOutGetDevCapsA(id - 1, c, sz);
	get_caps();
	MIDIOUTCAPSA a; memset(&a, 0, sizeof a);
	a.wMid = g_caps.wMid; a.wPid = g_caps.wPid; a.vDriverVersion = g_caps.vDriverVersion; a.wTechnology = g_caps.wTechnology;
	a.wVoices = g_caps.wVoices; a.wNotes = g_caps.wNotes; a.wChannelMask = g_caps.wChannelMask; a.dwSupport = g_caps.dwSupport;
	WideCharToMultiByte(CP_ACP, 0, g_caps.szPname, -1, a.szPname, MAXPNAMELEN, 0, 0);
	memcpy(c, &a, sz < sizeof a ? sz : sizeof a); return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI am_midiOutOpen(LPHMIDIOUT ph, UINT id, DWORD_PTR c, DWORD_PTR inst, DWORD fl) {
	env_log("[midi] midiOutOpen(%d, flags %lx)\n", (int)id, fl);
	if (id != 0) return midiOutOpen(ph, id == MIDI_MAPPER ? id : id - 1, c, inst, fl);
	int k = 0; while (k < NMO && g_mo[k].open) k++;
	if (k == NMO) return MMSYSERR_ALLOCATED;
	if (direct()) {   /* the host in this process opens the port once VSC's start-up program has made it usable */
		if (!host_wait_ready(30000)) return MMSYSERR_NOTENABLED;
		get_caps();
	}
	else if (!ring()) return MMSYSERR_NODRIVER;
	g_mo[k].port = 0;
	if (direct() && !(g_mo[k].port = env_mme_open_port())) return MMSYSERR_NOTENABLED;
	g_mo[k].cb = (fl & CALLBACK_TYPEMASK) ? c : 0; g_mo[k].inst = inst; g_mo[k].flags = fl; g_mo[k].open = 1; g_mo[k].mt = 0;
	DWORD pid = GetCurrentProcessId(); put(k, VSCW_REC_OPEN, &pid, 4);
	*ph = (HMIDIOUT)(ULONG_PTR)(VSC_HMO_BASE + 1 + k); cb(k, MOM_OPEN, 0);
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI am_midiOutClose(HMIDIOUT h) {
	int k = slot(h); if (k < 0) return midiOutClose(h);
	DWORD pid = GetCurrentProcessId(); put(k, VSCW_REC_CLOSE, &pid, 4);
	cb(k, MOM_CLOSE, 0); g_mo[k].open = 0; return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI am_midiOutShortMsg(HMIDIOUT h, DWORD m) { if (!IS_OURS(h)) return midiOutShortMsg(h, m); put(slot(h), VSCW_REC_SHORT, &m, 4); return MMSYSERR_NOERROR; }
static MMRESULT WINAPI am_midiOutPrepareHeader(HMIDIOUT h, LPMIDIHDR hd, UINT sz) { if (!IS_OURS(h)) return midiOutPrepareHeader(h, hd, sz); hd->dwFlags |= MHDR_PREPARED; return MMSYSERR_NOERROR; }
static MMRESULT WINAPI am_midiOutUnprepareHeader(HMIDIOUT h, LPMIDIHDR hd, UINT sz) { if (!IS_OURS(h)) return midiOutUnprepareHeader(h, hd, sz); hd->dwFlags &= ~MHDR_PREPARED; return MMSYSERR_NOERROR; }
static MMRESULT WINAPI am_midiOutLongMsg(HMIDIOUT h, LPMIDIHDR hd, UINT sz) {
	int k = slot(h); if (k < 0) return midiOutLongMsg(h, hd, sz);
	if (!(hd->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
	DWORD n = hd->dwBufferLength; if (n > 60000) n = 60000;
	put(k, VSCW_REC_LONG, hd->lpData, (WORD)n);
	hd->dwFlags = (hd->dwFlags & ~MHDR_INQUEUE) | MHDR_DONE;
	cb(k, MOM_DONE, (DWORD_PTR)hd);
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI am_midiOutReset(HMIDIOUT h) { if (!IS_OURS(h)) return midiOutReset(h); put(slot(h), VSCW_REC_RESET, 0, 0); return MMSYSERR_NOERROR; }
static MMRESULT WINAPI am_midiOutSetVolume(HMIDIOUT h, DWORD v) { if (!IS_OURS(h) && (UINT_PTR)h != 0) return midiOutSetVolume(h, v); return MMSYSERR_NOTSUPPORTED; }
static MMRESULT WINAPI am_midiOutGetVolume(HMIDIOUT h, LPDWORD v) { if (!IS_OURS(h) && (UINT_PTR)h != 0) return midiOutGetVolume(h, v); return MMSYSERR_NOTSUPPORTED; }
static MMRESULT WINAPI am_midiOutGetID(HMIDIOUT h, LPUINT id) { if (!IS_OURS(h)) { MMRESULT r = midiOutGetID(h, id); if (!r) (*id)++; return r; } *id = 0; return MMSYSERR_NOERROR; }
static MMRESULT WINAPI am_midiOutMessage(HMIDIOUT h, UINT m, DWORD_PTR a, DWORD_PTR b) { if (!IS_OURS(h)) return midiOutMessage(h, m, a, b); return MMSYSERR_NOTSUPPORTED; }

void appmidi_install(int inProcessDriver) {
	if (inProcessDriver) g_direct = 1;
	env_override("winmm", "midiOutGetNumDevs", am_midiOutGetNumDevs);
	env_override("winmm", "midiOutGetDevCapsA", am_midiOutGetDevCapsA);
	env_override("winmm", "midiOutGetDevCapsW", am_midiOutGetDevCapsW);
	env_override("winmm", "midiOutOpen", am_midiOutOpen);
	env_override("winmm", "midiOutClose", am_midiOutClose);
	env_override("winmm", "midiOutShortMsg", am_midiOutShortMsg);
	env_override("winmm", "midiOutLongMsg", am_midiOutLongMsg);
	env_override("winmm", "midiOutPrepareHeader", am_midiOutPrepareHeader);
	env_override("winmm", "midiOutUnprepareHeader", am_midiOutUnprepareHeader);
	env_override("winmm", "midiOutReset", am_midiOutReset);
	env_override("winmm", "midiOutSetVolume", am_midiOutSetVolume);
	env_override("winmm", "midiOutGetVolume", am_midiOutGetVolume);
	env_override("winmm", "midiOutGetID", am_midiOutGetID);
	env_override("winmm", "midiOutMessage", am_midiOutMessage);
}
