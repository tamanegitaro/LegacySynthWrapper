/*
 * waveout.c - playback device follow-up for the VSC renderer's wave output
 *
 * VSC was written for Windows 98/XP: it opens the wave output device once, polls each buffer's WHDR_DONE flag and
 * keeps the device open. On Windows 10/11 the device can go away (Bluetooth headphones disconnected, USB audio
 * unplugged) or the default device can change. The stream then stops returning buffers and VSC waits forever.
 *
 * The layer gives VSC a stand-in handle. Buffers VSC writes are copied to the real device (opened on WAVE_MAPPER,
 * i.e. the current default device). When the real device fails, stops returning buffers or is no longer the default
 * device, the layer closes it and opens the current default device (or the device chosen in VSC's settings, while it
 * exists); with no device at all VSC's buffers are
 * returned at real-time pace (silence) until one appears again.
 * waveOut* semantics follow the Windows SDK documentation (WHDR_PREPARED/WHDR_INQUEUE/WHDR_DONE,
 * WAVERR_UNPREPARED/WAVERR_STILLPLAYING); device notifications use IMMNotificationClient (mmdeviceapi.h).
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <mmdeviceapi.h>
#include <stdio.h>
#include "env.h"

#define NQ 64            /* buffers VSC can have queued at once */
#define NWO 4            /* open stand-in handles */
#define STALL_MS 500     /* no buffer returned for this long (plus one buffer's length) = the device stopped
                            (VSC itself gives up on a device that returns no buffer for about one and a half seconds) */
#define RETRY_MS 1000    /* with no device: try to open the default device again */
#define SWITCH_MS 300    /* default device changed: settle time before reopening */

typedef struct { WAVEHDR h; DWORD cap; } SLOT;
typedef struct WO {
	CRITICAL_SECTION cs;
	union { WAVEFORMATEX wf; BYTE raw[128]; } fmt;
	HWAVEOUT real; HANDLE revt; SLOT *slot;    /* real device, its event, its buffers (one per queue entry) */
	LPWAVEHDR q[NQ]; int qs[NQ]; int qn;          /* VSC's headers in queue order; qs = slot or -1 (not sent yet) */
	DWORD progress, nextTry, paceT, switchAt;     /* ticks */
	int paused, haveVol, quit, reopen;
	DWORD vol;
	ULONGLONG played, openBase;                   /* bytes returned to VSC; played when the real device was opened */
	ULONGLONG lastPos, shown; DWORD lastPosTick;  /* last position the device reported (absolute), when; last shown to VSC */
	HANDLE kick, thread;
	const char *why;
	WCHAR want[MAXPNAMELEN];   /* the device VSC asked for by number (its own device setting); empty = the default device */
	WCHAR cur[256];            /* endpoint ID of the device playing now */
} WO;
static WO *g_wo[NWO];
static CRITICAL_SECTION g_list; static LONG g_listInit;
volatile LONG g_defChanged;   /* bumped by the device notifications (default changed, device added/removed) */

static WO *find(HWAVEOUT h) {
	if (!h) return 0;
	for (int i = 0; i < NWO; i++) if (g_wo[i] && (HWAVEOUT)g_wo[i] == h) return g_wo[i];
	return 0;
}
static DWORD dur_ms(WO *w, DWORD bytes) { DWORD a = w->fmt.wf.nAvgBytesPerSec; return a ? (DWORD)((ULONGLONG)bytes * 1000 / a) : 0; }

#ifdef WO_TEST
/* test hook: C:\\lsw_wavetest.txt containing stall:<s>[:<nodev s>] - after <s> seconds the real device stops returning buffers,
 * and after that opening a device fails for <nodev s> more seconds */
static DWORD t_stallAt, t_nodevMs, t_nodevUntil; static HWAVEOUT t_dead;
static void test_init(void) {
	char v[64]; unsigned a = 0, b = 0;
	FILE *f = fopen("C:\\lsw_wavetest.txt", "r"); v[0] = 0;
	if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
	if (sscanf(v, "stall:%u:%u", &a, &b) >= 1) {
		t_stallAt = GetTickCount() + a * 1000; t_nodevMs = b * 1000; env_log("[wave] TEST stall after %us, no device for %us\n", a, b);
	}
}
static int test_dead(WO *w) {
	if (t_stallAt && (LONG)(GetTickCount() - t_stallAt) >= 0) { t_stallAt = 0; t_dead = w->real; t_nodevUntil = GetTickCount() + STALL_MS + 500 + t_nodevMs; env_log("[wave] TEST the device stops now\n"); }
	return t_dead && w->real == t_dead;
}
#endif

/* ---- device notifications (default playback device changed) ---- */
static const GUID c_CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID c_IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID c_IID_IMMNotificationClient = {0x7991EEC9, 0x7E89, 0x4D85, {0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0}};
static const GUID c_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static HRESULT STDMETHODCALLTYPE nc_qi(IMMNotificationClient *t, REFIID r, void **o) {
	if (IsEqualGUID(r, &c_IID_IUnknown) || IsEqualGUID(r, &c_IID_IMMNotificationClient)) { *o = t; return S_OK; }
	*o = 0; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE nc_ref(IMMNotificationClient *t) { (void)t; return 1; }
static void devices_changed(const char *what) {
	env_log("[audio] Windows: %s\n", what);
	InterlockedIncrement(&g_defChanged);
	if (!g_listInit) return;
	EnterCriticalSection(&g_list);
	for (int i = 0; i < NWO; i++) if (g_wo[i]) SetEvent(g_wo[i]->kick);
	LeaveCriticalSection(&g_list);
}
static HRESULT STDMETHODCALLTYPE nc_state(IMMNotificationClient *t, LPCWSTR id, DWORD s) { (void)t; (void)id; devices_changed(s == DEVICE_STATE_ACTIVE ? "a device became available" : "a device is no longer available"); return S_OK; }
static HRESULT STDMETHODCALLTYPE nc_add(IMMNotificationClient *t, LPCWSTR id) { (void)t; (void)id; return S_OK; }
static HRESULT STDMETHODCALLTYPE nc_def(IMMNotificationClient *t, EDataFlow f, ERole r, LPCWSTR id) {
	(void)t; (void)id;
	if (f == eRender && r == eConsole) devices_changed(id ? "default playback device changed" : "no default playback device");
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE nc_prop(IMMNotificationClient *t, LPCWSTR id, const PROPERTYKEY k) { (void)t; (void)id; (void)k; return S_OK; }
static IMMNotificationClientVtbl c_ncv = {nc_qi, nc_ref, nc_ref, nc_state, nc_add, nc_add, nc_def, nc_prop};
static IMMNotificationClient c_nc = {&c_ncv};
static IMMDeviceEnumerator *g_en;
static DWORD WINAPI notify_thread(LPVOID p) {
	(void)p;
	HRESULT hr = CoInitializeEx(0, COINIT_MULTITHREADED);
	if (SUCCEEDED(hr)) hr = CoCreateInstance(&c_CLSID_MMDeviceEnumerator, 0, CLSCTX_ALL, &c_IID_IMMDeviceEnumerator, (void **)&g_en);
	if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_RegisterEndpointNotificationCallback(g_en, &c_nc);
	env_log("[wave] default device notifications: %s (%08lx)\n", SUCCEEDED(hr) ? "on" : "off", (unsigned long)hr);
	for (;;) Sleep(INFINITE);   /* keeps the MTA alive for the process lifetime */
	return 0;
}
void env_audio_watch(void) {
	static LONG once;
	if (InterlockedExchange(&once, 1)) return;
	HANDLE t = CreateThread(0, 0, notify_thread, 0, 0, 0);
	if (t) CloseHandle(t);
}

/* ---- real device ---- */
typedef struct { HWAVEOUT h; HANDLE evt; SLOT *slot; } OLD;
static DWORD WINAPI close_thread(LPVOID p) {
	OLD *o = p;
	waveOutReset(o->h);
	for (int i = 0; i < NQ; i++) if (o->slot[i].h.lpData) { waveOutUnprepareHeader(o->h, &o->slot[i].h, sizeof(WAVEHDR)); HeapFree(GetProcessHeap(), 0, o->slot[i].h.lpData); }
	waveOutClose(o->h);
	CloseHandle(o->evt); HeapFree(GetProcessHeap(), 0, o->slot); HeapFree(GetProcessHeap(), 0, o);
	return 0;
}
/* closes the real device on its own thread: a device that no longer exists may never answer */
static void real_close(WO *w, int wait) {
	if (!w->real) return;
	OLD *o = HeapAlloc(GetProcessHeap(), 0, sizeof *o);
	o->h = w->real; o->evt = w->revt; o->slot = w->slot;
	w->real = 0; w->revt = 0; w->slot = 0;
	HANDLE t = CreateThread(0, 0, close_thread, o, 0, 0);
	if (!t) return;
	if (wait && WaitForSingleObject(t, 1000) == WAIT_TIMEOUT) env_log("[wave] the old device does not answer; left behind\n");
	CloseHandle(t);
}
/* ---- which waveOut device to play on ----
 * Windows' default playback endpoint (IMMDeviceEnumerator::GetDefaultAudioEndpoint) and the waveOut device that
 * belongs to it (DRV_QUERYFUNCTIONINSTANCEID gives a waveOut device's endpoint ID; Windows SDK "Device Roles for
 * Legacy Windows Multimedia Applications"). Looked up on a thread of its own, so VSC's threads keep their COM state. */
static DWORD WINAPI defid_thread(LPVOID p) {
	WCHAR *out = p; out[0] = 0;
	if (FAILED(CoInitializeEx(0, COINIT_MULTITHREADED))) return 0;
	IMMDeviceEnumerator *en = 0; IMMDevice *dev = 0; LPWSTR id = 0;
	if (SUCCEEDED(CoCreateInstance(&c_CLSID_MMDeviceEnumerator, 0, CLSCTX_ALL, &c_IID_IMMDeviceEnumerator, (void **)&en))) {
		if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev))) {
			if (SUCCEEDED(IMMDevice_GetId(dev, &id))) { lstrcpynW(out, id, 256); CoTaskMemFree(id); }
			IMMDevice_Release(dev);
		}
		IMMDeviceEnumerator_Release(en);
	}
	CoUninitialize();
	return 0;
}
static void endpoint_of(HWAVEOUT dev, WCHAR *out) {   /* dev: a device number or an open handle */
	ULONG sz = 0; out[0] = 0;
	if (waveOutMessage(dev, DRV_QUERYFUNCTIONINSTANCEIDSIZE, (DWORD_PTR)&sz, 0) != MMSYSERR_NOERROR || !sz || sz > 256 * sizeof(WCHAR)) return;
	if (waveOutMessage(dev, DRV_QUERYFUNCTIONINSTANCEID, (DWORD_PTR)out, sz) != MMSYSERR_NOERROR) out[0] = 0;
}
/* the device to open now: the one VSC asked for when it exists, otherwise Windows' default playback device */
static UINT target(WO *w, WCHAR *ep, const char **kind) {
	UINT n = waveOutGetNumDevs();
	if (w->want[0]) {
		for (UINT i = 0; i < n; i++) {
			WAVEOUTCAPSW c;
			if (waveOutGetDevCapsW(i, &c, sizeof c) == MMSYSERR_NOERROR && !wcscmp(c.szPname, w->want)) { endpoint_of((HWAVEOUT)(UINT_PTR)i, ep); *kind = "the device chosen in VSC's settings"; return i; }
		}
	}
	WCHAR def[256];
	HANDLE t = CreateThread(0, 0, defid_thread, def, 0, 0);
	if (t) { if (WaitForSingleObject(t, 2000) == WAIT_TIMEOUT) def[0] = 0; CloseHandle(t); } else def[0] = 0;
	*kind = "Windows' default playback device";
	if (def[0]) for (UINT i = 0; i < n; i++) { endpoint_of((HWAVEOUT)(UINT_PTR)i, ep); if (!_wcsicmp(ep, def)) return i; }
	lstrcpynW(ep, def, 256);
	return WAVE_MAPPER;
}
static int real_open(WO *w) {
#ifdef WO_TEST
	if (t_dead && (LONG)(GetTickCount() - t_nodevUntil) < 0) return 0;
#endif
	HANDLE e = CreateEventA(0, FALSE, FALSE, 0);
	HWAVEOUT h = 0; WCHAR ep[256]; const char *kind;
	UINT id = target(w, ep, &kind);
	MMRESULT r = waveOutOpen(&h, id, &w->fmt.wf, (DWORD_PTR)e, 0, CALLBACK_EVENT);
	if (r != MMSYSERR_NOERROR && id != WAVE_MAPPER) { id = WAVE_MAPPER; kind = "WAVE_MAPPER"; r = waveOutOpen(&h, id, &w->fmt.wf, (DWORD_PTR)e, 0, CALLBACK_EVENT); }
	if (r != MMSYSERR_NOERROR) { CloseHandle(e); return 0; }
	w->real = h; w->revt = e;
	endpoint_of(h, w->cur); if (!w->cur[0]) lstrcpynW(w->cur, ep, 256);
#ifdef WO_TEST
	t_dead = 0;
#endif
	w->slot = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, NQ * sizeof(SLOT));
	if (w->haveVol) waveOutSetVolume(h, w->vol);
	if (w->paused) waveOutPause(h);
	w->openBase = w->played; w->progress = w->lastPosTick = GetTickCount();
	WAVEOUTCAPSW c; char name[MAXPNAMELEN * 3] = "?";
	if (waveOutGetDevCapsW((UINT_PTR)h, &c, sizeof c) == MMSYSERR_NOERROR) WideCharToMultiByte(CP_UTF8, 0, c.szPname, -1, name, sizeof name, 0, 0);
	env_log("[wave] playing on \"%s\" (%s, device %d)\n", name, kind, id == WAVE_MAPPER ? -1 : (int)id);
	return 1;
}
/* the device's position, kept absolute across device changes */
static void track_pos(WO *w, DWORD now) {
	MMTIME m = {0}; m.wType = TIME_BYTES;
	if (w->real && waveOutGetPosition(w->real, &m, sizeof m) == MMSYSERR_NOERROR && m.wType == TIME_BYTES && w->openBase + m.u.cb > w->lastPos) {
		w->lastPos = w->openBase + m.u.cb; w->lastPosTick = now;
	}
}
static void complete_front(WO *w) {
	LPWAVEHDR h = w->q[0];
	w->played += h->dwBufferLength;
	if (w->qs[0] >= 0 && w->slot) w->slot[w->qs[0]].h.dwUser = 0;   /* slot free */
	memmove(w->q, w->q + 1, (w->qn - 1) * sizeof w->q[0]); memmove(w->qs, w->qs + 1, (w->qn - 1) * sizeof w->qs[0]); w->qn--;
	h->dwFlags = (h->dwFlags & ~WHDR_INQUEUE) | WHDR_DONE;
}
/* the real device is gone, stopped or no longer the default: buffers it held are dropped, the default device is opened */
static void recover(WO *w, const char *why) {
	env_log("[wave] %s: reopening the default playback device\n", why);
	real_close(w, 0);
	while (w->qn && w->qs[0] >= 0) complete_front(w);
	for (int i = 0; i < w->qn; i++) w->qs[i] = -1;
	if (!real_open(w)) { env_log("[wave] no playback device; continuing silently\n"); w->nextTry = GetTickCount() + RETRY_MS; w->paceT = GetTickCount(); }
}
static int send_pending(WO *w) {
	for (int i = 0; i < w->qn; i++) {
		if (w->qs[i] >= 0) continue;
		int s; for (s = 0; s < NQ && w->slot[s].h.dwUser; s++) ;
		if (s == NQ) return 1;
		SLOT *sl = &w->slot[s]; LPWAVEHDR src = w->q[i];
		if (sl->cap < src->dwBufferLength) {
			if (sl->h.lpData) { waveOutUnprepareHeader(w->real, &sl->h, sizeof(WAVEHDR)); HeapFree(GetProcessHeap(), 0, sl->h.lpData); }
			memset(&sl->h, 0, sizeof sl->h);
			sl->cap = src->dwBufferLength;
			sl->h.lpData = HeapAlloc(GetProcessHeap(), 0, sl->cap); sl->h.dwBufferLength = sl->cap;
			waveOutPrepareHeader(w->real, &sl->h, sizeof(WAVEHDR));
		}
		memcpy(sl->h.lpData, src->lpData, src->dwBufferLength);
		sl->h.dwBufferLength = src->dwBufferLength; sl->h.dwFlags &= WHDR_PREPARED; sl->h.dwUser = 1;
		MMRESULT r = waveOutWrite(w->real, &sl->h, sizeof(WAVEHDR));
		if (r != MMSYSERR_NOERROR) { sl->h.dwUser = 0; env_log("[wave] the device refused a buffer (%u)\n", r); return 0; }
		if (!i) w->progress = GetTickCount();
		w->qs[i] = s;
	}
	return 1;
}
static DWORD WINAPI pump(LPVOID p) {
	WO *w = p; LONG seen = g_defChanged;
	for (;;) {
		HANDLE hs[2] = {w->kick, w->revt}; int n = w->revt ? 2 : 1;
		WaitForMultipleObjects(n, hs, FALSE, 20);
		EnterCriticalSection(&w->cs);
		if (w->quit) { LeaveCriticalSection(&w->cs); return 0; }
		DWORD now = GetTickCount();
		if (g_defChanged != seen) { seen = g_defChanged; w->switchAt = now + SWITCH_MS; if (!w->switchAt) w->switchAt = 1; }   /* settle first */
		const char *why = 0;
		if (w->switchAt && (LONG)(now - w->switchAt) >= 0) {
			w->switchAt = 0;
			WCHAR ep[256]; const char *kind; target(w, ep, &kind);
			if (!w->real || !ep[0] || _wcsicmp(ep, w->cur)) why = "the playback devices changed";
		}
		if (w->real) {
#ifdef WO_TEST
			int dead = test_dead(w);
#else
			int dead = 0;
#endif
			while (!dead && w->qn && w->qs[0] >= 0 && (w->slot[w->qs[0]].h.dwFlags & WHDR_DONE)) { complete_front(w); w->progress = now; }
			if (!why && w->reopen) why = w->why;
			if (!why && !w->paused && w->qn && w->qs[0] >= 0 && now - w->progress > STALL_MS + dur_ms(w, w->q[0]->dwBufferLength)) why = "the playback device stopped";
			if (why) { w->reopen = 0; recover(w, why); }
			if (w->real && !send_pending(w)) recover(w, "the playback device failed");
		} else {
			if (why || (LONG)(now - w->nextTry) >= 0) {
				if (real_open(w)) { send_pending(w); }
				else w->nextTry = now + RETRY_MS;
			}
			if (!w->real && !w->paused) {   /* no device: return buffers at real-time pace */
				if ((LONG)(now - w->paceT) > 1000) w->paceT = now;
				while (w->qn && (LONG)(now - w->paceT) >= 0) { w->paceT += dur_ms(w, w->q[0]->dwBufferLength); complete_front(w); }
			}
		}
		LeaveCriticalSection(&w->cs);
	}
}

/* ---- waveOut* as seen by VSC ---- */
static MMRESULT WINAPI wo_open(LPHWAVEOUT ph, UINT id, LPCWAVEFORMATEX fmt, DWORD_PTR cb, DWORD_PTR inst, DWORD fl) {
	/* Windows XP's wave device 0 was the user's preferred playback device; on Windows 10/11 that is WAVE_MAPPER */
	if (id == 0 && !(fl & WAVE_FORMAT_QUERY)) id = WAVE_MAPPER;
	if (fmt) env_log("[mme] waveOutOpen %lu Hz %u ch %u bit\n", (unsigned long)fmt->nSamplesPerSec, fmt->nChannels, fmt->wBitsPerSample);
	if (fmt) env_log("[wave] VSC asks for %s (flags %lx)\n", id == WAVE_MAPPER ? "the default device" : "a device by number", (unsigned long)fl);
	/* only the plain case VSC uses is followed up: no callback, PCM */
	if (!ph || !fmt || (fl & (WAVE_FORMAT_QUERY | CALLBACK_TYPEMASK)) || fmt->wFormatTag != WAVE_FORMAT_PCM)
		return waveOutOpen(ph, id, fmt, cb, inst, fl);
	WCHAR want[MAXPNAMELEN] = L"";
	WCHAR vset[256] = L""; DWORD vsz = sizeof vset;   /* VSC's own device setting (empty = not chosen: the default device) */
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\Roland\\VSC Driver", L"DeviceNameMME", RRF_RT_REG_SZ, 0, vset, &vsz);
	if (id != WAVE_MAPPER && !vset[0]) { env_log("[wave] no device chosen in VSC's settings: the default device\n"); id = WAVE_MAPPER; }
	if (id != WAVE_MAPPER) {   /* a device chosen in VSC's settings: kept while it exists (by name: numbers change as devices come and go) */
		WAVEOUTCAPSW c; if (waveOutGetDevCapsW(id, &c, sizeof c) == MMSYSERR_NOERROR) lstrcpynW(want, c.szPname, MAXPNAMELEN);
		char n[MAXPNAMELEN * 3]; WideCharToMultiByte(CP_UTF8, 0, want, -1, n, sizeof n, 0, 0); env_log("[wave] VSC's device setting: %u \"%s\"\n", id, n);
	}
	if (!InterlockedExchange(&g_listInit, 1)) InitializeCriticalSection(&g_list);
#ifdef WO_TEST
	static int t; if (!t++) test_init();
#endif
	WO *w = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *w);
	memcpy(&w->fmt, fmt, sizeof(WAVEFORMATEX));
	lstrcpyW(w->want, want);
	InitializeCriticalSection(&w->cs);
	if (!real_open(w)) {
		/* nothing to play on right now: report it as winmm does (VSC shows its own message) */
		MMRESULT r = waveOutOpen(ph, id, fmt, cb, inst, fl);
		DeleteCriticalSection(&w->cs); HeapFree(GetProcessHeap(), 0, w);
		return r;
	}
	w->kick = CreateEventA(0, FALSE, FALSE, 0);
	EnterCriticalSection(&g_list);
	int i; for (i = 0; i < NWO && g_wo[i]; i++) ;
	if (i == NWO) { LeaveCriticalSection(&g_list); real_close(w, 1); CloseHandle(w->kick); HeapFree(GetProcessHeap(), 0, w); return waveOutOpen(ph, id, fmt, cb, inst, fl); }
	g_wo[i] = w;
	LeaveCriticalSection(&g_list);
	w->thread = CreateThread(0, 0, pump, w, 0, 0);
	env_audio_watch();
	*ph = (HWAVEOUT)w;
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_prepare(HWAVEOUT h, LPWAVEHDR p, UINT n) {
	WO *w = find(h); if (!w) return waveOutPrepareHeader(h, p, n);
	if (!p || n < sizeof(WAVEHDR)) return MMSYSERR_INVALPARAM;
	p->dwFlags |= WHDR_PREPARED; return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_unprepare(HWAVEOUT h, LPWAVEHDR p, UINT n) {
	WO *w = find(h); if (!w) return waveOutUnprepareHeader(h, p, n);
	if (!p || n < sizeof(WAVEHDR)) return MMSYSERR_INVALPARAM;
	if (p->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
	p->dwFlags &= ~WHDR_PREPARED; return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_write(HWAVEOUT h, LPWAVEHDR p, UINT n) {
	WO *w = find(h); if (!w) return waveOutWrite(h, p, n);
	if (!p || n < sizeof(WAVEHDR)) return MMSYSERR_INVALPARAM;
	if (!(p->dwFlags & WHDR_PREPARED)) return WAVERR_UNPREPARED;
	if (p->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
	EnterCriticalSection(&w->cs);
	if (w->qn == NQ) { LeaveCriticalSection(&w->cs); return MMSYSERR_NOMEM; }
	p->dwFlags = (p->dwFlags & ~WHDR_DONE) | WHDR_INQUEUE;
	if (!w->qn) w->paceT = GetTickCount() + dur_ms(w, p->dwBufferLength);
	w->q[w->qn] = p; w->qs[w->qn] = -1; w->qn++;
	if (w->real && !send_pending(w)) { w->reopen = 1; w->why = "the playback device failed"; }
	LeaveCriticalSection(&w->cs);
	SetEvent(w->kick);
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_reset(HWAVEOUT h) {
	WO *w = find(h); if (!w) return waveOutReset(h);
	EnterCriticalSection(&w->cs);
	if (w->real) {
		/* a device that cannot even be reset is treated as gone */
		HWAVEOUT r = w->real; int ok = 0;
		HANDLE t = CreateThread(0, 0, (LPTHREAD_START_ROUTINE)(void *)waveOutReset, (LPVOID)r, 0, 0);
		if (t) { ok = WaitForSingleObject(t, 1000) == WAIT_OBJECT_0; CloseHandle(t); }
		if (ok) { for (int i = 0; i < NQ; i++) w->slot[i].h.dwUser = 0; }
		else { env_log("[wave] the device does not answer a reset\n"); w->real = 0; w->revt = 0; w->slot = 0; w->nextTry = GetTickCount(); }
	}
	while (w->qn) { w->qs[0] = -1; complete_front(w); }
	/* waveOutReset sets the position back to zero */
	w->played = w->openBase = w->lastPos = w->shown = 0; w->lastPosTick = GetTickCount();
	LeaveCriticalSection(&w->cs);
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_close(HWAVEOUT h) {
	WO *w = find(h); if (!w) return waveOutClose(h);
	EnterCriticalSection(&w->cs);
	if (w->qn) { LeaveCriticalSection(&w->cs); return WAVERR_STILLPLAYING; }
	w->quit = 1;
	LeaveCriticalSection(&w->cs);
	SetEvent(w->kick);
	WaitForSingleObject(w->thread, 2000); CloseHandle(w->thread);
	EnterCriticalSection(&g_list);
	for (int i = 0; i < NWO; i++) if (g_wo[i] == w) g_wo[i] = 0;
	LeaveCriticalSection(&g_list);
	real_close(w, 1);
	CloseHandle(w->kick); DeleteCriticalSection(&w->cs); HeapFree(GetProcessHeap(), 0, w);
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_pause(HWAVEOUT h) {
	WO *w = find(h); if (!w) return waveOutPause(h);
	EnterCriticalSection(&w->cs); w->paused = 1; if (w->real) waveOutPause(w->real); LeaveCriticalSection(&w->cs);
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_restart(HWAVEOUT h) {
	WO *w = find(h); if (!w) return waveOutRestart(h);
	EnterCriticalSection(&w->cs); w->paused = 0; w->progress = w->paceT = GetTickCount(); if (w->real) waveOutRestart(w->real); LeaveCriticalSection(&w->cs);
	return MMSYSERR_NOERROR;
}
/* while the device is being replaced (or there is none) the position keeps moving at real-time pace, up to what VSC
 * has written, as it would on a working device */
static MMRESULT WINAPI wo_position(HWAVEOUT h, LPMMTIME t, UINT n) {
	WO *w = find(h); if (!w) return waveOutGetPosition(h, t, n);
	if (!t || n < sizeof(MMTIME)) return MMSYSERR_INVALPARAM;
	EnterCriticalSection(&w->cs);
	DWORD now = GetTickCount();
	track_pos(w, now);
	ULONGLONG pos = w->lastPos, cap = w->played;
	for (int i = 0; i < w->qn; i++) cap += w->q[i]->dwBufferLength;
	if (w->played > pos) pos = w->played;
	/* a working device's own position is shown as it is; only a device that is gone or has stopped is stood in for */
	if (!w->paused && w->qn && (!w->real || now - w->progress > dur_ms(w, w->q[0]->dwBufferLength) + 100) && now - w->lastPosTick > 100) {
		ULONGLONG est = w->lastPos + (ULONGLONG)(now - w->lastPosTick) * w->fmt.wf.nAvgBytesPerSec / 1000;
		if (est > pos) pos = est;
	}
	if (pos > cap) pos = cap;
	if (pos < w->shown) pos = w->shown;
	pos -= pos % (w->fmt.wf.nBlockAlign ? w->fmt.wf.nBlockAlign : 1);
	w->shown = pos;
	LeaveCriticalSection(&w->cs);
	WAVEFORMATEX *f = &w->fmt.wf;
	switch (t->wType) {
	case TIME_SAMPLES: t->u.sample = (DWORD)(pos / (f->nBlockAlign ? f->nBlockAlign : 1)); break;
	case TIME_MS: t->u.ms = (DWORD)(f->nAvgBytesPerSec ? pos * 1000 / f->nAvgBytesPerSec : 0); break;
	default: t->wType = TIME_BYTES; t->u.cb = (DWORD)pos; break;
	}
	return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_getvol(HWAVEOUT h, LPDWORD v) {
	WO *w = find(h); if (!w) return waveOutGetVolume(h, v);
	EnterCriticalSection(&w->cs);
	MMRESULT r = w->real ? waveOutGetVolume(w->real, v) : (w->haveVol ? (*v = w->vol, MMSYSERR_NOERROR) : (*v = 0xFFFFFFFF, MMSYSERR_NOERROR));
	LeaveCriticalSection(&w->cs); return r;
}
static MMRESULT WINAPI wo_setvol(HWAVEOUT h, DWORD v) {
	WO *w = find(h); if (!w) return waveOutSetVolume(h, v);
	EnterCriticalSection(&w->cs); w->vol = v; w->haveVol = 1; MMRESULT r = w->real ? waveOutSetVolume(w->real, v) : MMSYSERR_NOERROR; LeaveCriticalSection(&w->cs);
	return r;
}
static MMRESULT WINAPI wo_getid(HWAVEOUT h, LPUINT id) {
	WO *w = find(h); if (!w) return waveOutGetID(h, id);
	if (!id) return MMSYSERR_INVALPARAM;
	*id = 0; return MMSYSERR_NOERROR;
}
static MMRESULT WINAPI wo_breakloop(HWAVEOUT h) { WO *w = find(h); return w ? MMSYSERR_NOERROR : waveOutBreakLoop(h); }
static MMRESULT WINAPI wo_getpitch(HWAVEOUT h, LPDWORD v) { WO *w = find(h); return w ? MMSYSERR_NOTSUPPORTED : waveOutGetPitch(h, v); }
static MMRESULT WINAPI wo_setpitch(HWAVEOUT h, DWORD v) { WO *w = find(h); return w ? MMSYSERR_NOTSUPPORTED : waveOutSetPitch(h, v); }
static MMRESULT WINAPI wo_getrate(HWAVEOUT h, LPDWORD v) { WO *w = find(h); return w ? MMSYSERR_NOTSUPPORTED : waveOutGetPlaybackRate(h, v); }
static MMRESULT WINAPI wo_setrate(HWAVEOUT h, DWORD v) { WO *w = find(h); return w ? MMSYSERR_NOTSUPPORTED : waveOutSetPlaybackRate(h, v); }
static MMRESULT WINAPI wo_message(HWAVEOUT h, UINT m, DWORD_PTR a, DWORD_PTR b) {
	WO *w = find(h); if (!w) return waveOutMessage(h, m, a, b);
	EnterCriticalSection(&w->cs); MMRESULT r = w->real ? waveOutMessage(w->real, m, a, b) : MMSYSERR_NODRIVER; LeaveCriticalSection(&w->cs);
	return r;
}
static MMRESULT WINAPI wo_capsA(UINT_PTR id, LPWAVEOUTCAPSA c, UINT n) { return waveOutGetDevCapsA(find((HWAVEOUT)id) ? WAVE_MAPPER : id, c, n); }
static MMRESULT WINAPI wo_capsW(UINT_PTR id, LPWAVEOUTCAPSW c, UINT n) { return waveOutGetDevCapsW(find((HWAVEOUT)id) ? WAVE_MAPPER : id, c, n); }

void env_wave_hooks(void) {
	static const struct { const char *n; void *f; } o[] = {
		{"waveOutOpen", wo_open}, {"waveOutClose", wo_close}, {"waveOutPrepareHeader", wo_prepare}, {"waveOutUnprepareHeader", wo_unprepare},
		{"waveOutWrite", wo_write}, {"waveOutReset", wo_reset}, {"waveOutPause", wo_pause}, {"waveOutRestart", wo_restart},
		{"waveOutGetPosition", wo_position}, {"waveOutGetVolume", wo_getvol}, {"waveOutSetVolume", wo_setvol}, {"waveOutGetID", wo_getid},
		{"waveOutBreakLoop", wo_breakloop}, {"waveOutGetPitch", wo_getpitch}, {"waveOutSetPitch", wo_setpitch},
		{"waveOutGetPlaybackRate", wo_getrate}, {"waveOutSetPlaybackRate", wo_setrate}, {"waveOutMessage", wo_message},
		{"waveOutGetDevCapsA", wo_capsA}, {"waveOutGetDevCapsW", wo_capsW}};
	for (unsigned i = 0; i < sizeof o / sizeof o[0]; i++) env_override("winmm", o[i].n, o[i].f);
}
