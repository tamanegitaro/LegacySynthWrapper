/*
 * dsound.c - playback device follow-up for the VSC renderer's DirectSound output ("Use DirectSound" in VSC's settings)
 *
 * The DirectSound counterpart of waveout.c. VSC (Windows 98/XP era) creates its DirectSound object once and keeps
 * it. On Windows 10/11 the device can go away or the default device can change, and the sound stays on the old
 * device (or stops). The layer gives VSC stand-in objects for IDirectSound and its buffers and keeps their state:
 * cooperative level, speaker configuration, each buffer's description, format, volume, pan, frequency, play state,
 * notification positions and a copy of the buffer's contents (VSC's Lock gives it this copy; Unlock copies the
 * written part to the real buffer). When the device fails, stops playing, or another device should play (Windows'
 * default device changed, or the device chosen in VSC's settings came back), the layer creates everything again on
 * that device and continues at the same play position. With no device at all, positions keep moving at real-time
 * pace (and notification events are set) until a device appears.
 * Interfaces and semantics: Windows SDK dsound.h / DirectSound documentation.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>
#include <stdio.h>
#include "env.h"

#define STALL_MS 500     /* a playing buffer whose play position does not move for this long: the device stopped */
#define RETRY_MS 1000
#define SWITCH_MS 300

static const GUID c_GUID_NULL = {0};
static const GUID c_CLSID_DirectSound = {0x47D4D946, 0x62E8, 0x11CF, {0x93, 0xBC, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
static const GUID c_CLSID_DirectSound8 = {0x3901CC3F, 0x84B5, 0x4FA4, {0xBA, 0x35, 0xAA, 0x81, 0x72, 0xB8, 0xA0, 0x9B}};
static const GUID c_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID c_IID_IDirectSound = {0x279AFA83, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID c_IID_IDirectSound8 = {0xC50A7E93, 0xF395, 0x4834, {0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66}};
static const GUID c_IID_IDirectSoundBuffer = {0x279AFA85, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID c_IID_IDirectSoundBuffer8 = {0x6825A449, 0x7524, 0x4D82, {0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E}};
static const GUID c_IID_IDirectSoundNotify = {0xB0210783, 0x89CD, 0x11D0, {0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16}};
static const GUID c_DSDEVID_DefaultPlayback = {0xDEF00000, 0x9C6D, 0x47ED, {0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03}};
static const GUID c_DSDEVID_DefaultVoicePlayback = {0xDEF00002, 0x9C6D, 0x47ED, {0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03}};

typedef HRESULT (WINAPI *PCREATE)(LPCGUID, void **, LPUNKNOWN);
typedef HRESULT (WINAPI *PGETID)(LPCGUID, LPGUID);
typedef HRESULT (WINAPI *PENUMW)(LPDSENUMCALLBACKW, LPVOID);
static PCREATE p_create, p_create8; static PGETID p_getid; static PENUMW p_enumw;
static CRITICAL_SECTION g_cs; static LONG g_init;

typedef struct DSO DSO;
typedef struct BUF BUF;
typedef struct { const void *vt; LONG ref; BUF *b; } NOTI;
struct BUF {
	const void *vt; LONG ref; DSO *ds; BUF *next;
	IDirectSoundBuffer *real; IDirectSoundNotify *realN;
	DSBUFFERDESC desc; union { WAVEFORMATEX wf; BYTE raw[128]; } fmt; int haveFmt;   /* creation format; primary: SetFormat */
	BYTE *shadow; DWORD size;
	int primary, playing; DWORD playFlags;
	LONG vol, pan; DWORD freq; int haveVol, havePan, haveFreq;
	DSBPOSITIONNOTIFY *np; DWORD nn;
	DWORD lastPlay, lastTick, lastMove, lastWrite;     /* last real play position, when read, when it last moved */
	DWORD lockOff, notePos;
	NOTI *noti;
};
struct DSO {
	const void *vt; LONG ref; int is8;
	IDirectSound8 *real;
	GUID want; int haveWant; WCHAR wantName[128];      /* the device VSC asked for (other than the default) */
	GUID cur;                                           /* device playing now */
	HWND coopWnd; DWORD coop; int haveCoop; DWORD spk; int haveSpk;
	BUF *bufs;
	int bad; const char *why; DWORD nextTry, switchAt; LONG seen;
	int inited;   /* created through COM: Initialize() chooses the device */
	DSO *next;
};
static DSO *g_dsos;
static DWORD g_logged;   /* first call of each kind is logged (what VSC uses) */
#define FIRST(bit, ...) do { if (!(g_logged & (1u << (bit)))) { g_logged |= 1u << (bit); env_log(__VA_ARGS__); } } while (0)

static void guid_str(const GUID *g, char *s) { snprintf(s, 40, "{%08lX-%04X-%04X-%02X%02X-...}", (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1]); }
static DWORD bps(BUF *b) {   /* bytes per second at the buffer's current frequency */
	WAVEFORMATEX *f = &b->fmt.wf;
	if (!f->nBlockAlign) return 0;
	DWORD rate = b->haveFreq && b->freq ? b->freq : f->nSamplesPerSec;
	return rate * f->nBlockAlign;
}
static void release_later(IUnknown **objs, int n);

/* ---- devices ---- */
typedef struct { const WCHAR *name; GUID g; int found; } FINDN;
static BOOL CALLBACK find_cb(LPGUID g, LPCWSTR desc, LPCWSTR mod, LPVOID p) { (void)mod; FINDN *f = p; if (g && desc && !wcscmp(desc, f->name)) { f->g = *g; f->found = 1; return FALSE; } return TRUE; }
typedef struct { const GUID *g; WCHAR name[128]; } FINDG;
static BOOL CALLBACK name_cb(LPGUID g, LPCWSTR desc, LPCWSTR mod, LPVOID p) { (void)mod; FINDG *f = p; if (g && desc && IsEqualGUID(g, f->g)) { lstrcpynW(f->name, desc, 128); return FALSE; } return TRUE; }
/* the device to play on now: the one VSC asked for while it exists (found by its name: VSC remembers devices by
 * name), otherwise Windows' default playback device */
static void target(DSO *d, GUID *g, int *isDefault) {
	if (d->haveWant && p_enumw) {
		FINDN f = { d->wantName }; p_enumw(find_cb, &f);
		if (f.found) { *g = f.g; *isDefault = 0; return; }
	}
	*isDefault = 1;
	if (!p_getid || FAILED(p_getid(&c_DSDEVID_DefaultPlayback, g))) memset(g, 0, sizeof *g);
}

#ifdef WO_TEST
/* test hook (as in waveout.c): C:\\lsw_wavetest.txt "stall:<s>:<nodev s>" - after <s> seconds the device stops,
 * then no device can be opened for <nodev s> seconds */
static DWORD t_at, t_nodev, t_until; static int t_state;
static void test_init(void) {
	FILE *f = fopen("C:\\lsw_wavetest.txt", "r"); char v[64] = ""; unsigned a = 0, b = 0;
	if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
	if (sscanf(v, "stall:%u:%u", &a, &b) >= 1) { t_at = GetTickCount() + a * 1000; t_nodev = b * 1000; t_state = 1; env_log("[dsound] TEST stall after %us, no device for %us\n", a, b); }
}
#endif
/* ---- rebuilding on a device ---- */
static void copy_to_real(BUF *b, DWORD off, DWORD len) {
	if (!b->real || !len) return;
	void *p1, *p2; DWORD n1, n2;
	HRESULT hr = IDirectSoundBuffer_Lock(b->real, off, len, &p1, &n1, &p2, &n2, 0);
	if (hr == DSERR_BUFFERLOST && SUCCEEDED(IDirectSoundBuffer_Restore(b->real))) hr = IDirectSoundBuffer_Lock(b->real, off, len, &p1, &n1, &p2, &n2, 0);
	if (FAILED(hr)) { b->ds->bad = 1; b->ds->why = "the device refused the sound data"; return; }
	DWORD o = off % b->size;
	DWORD a = b->size - o < n1 ? b->size - o : n1;
	memcpy(p1, b->shadow + o, a); if (a < n1) memcpy((BYTE *)p1 + a, b->shadow, n1 - a);
	if (p2 && n2) memcpy(p2, b->shadow, n2 > b->size ? b->size : n2);
	IDirectSoundBuffer_Unlock(b->real, p1, n1, p2, n2);
}
static DWORD est_pos(BUF *b, DWORD now) {   /* play position at real-time pace from the last one the device gave */
	if (!b->playing || !b->size) return b->lastPlay;
	ULONGLONG adv = (ULONGLONG)(now - b->lastTick) * bps(b) / 1000;
	adv -= adv % (b->fmt.wf.nBlockAlign ? b->fmt.wf.nBlockAlign : 1);
	if (!(b->playFlags & DSBPLAY_LOOPING) && b->lastPlay + adv >= b->size) return b->size - (b->fmt.wf.nBlockAlign ? b->fmt.wf.nBlockAlign : 1);
	return (DWORD)((b->lastPlay + adv) % b->size);
}
static int build_buffer(DSO *d, BUF *b, DWORD pos) {
	DSBUFFERDESC desc = b->desc; desc.lpwfxFormat = b->primary ? 0 : &b->fmt.wf;
	IDirectSoundBuffer *r = 0;
	if (FAILED(IDirectSound8_CreateSoundBuffer(d->real, &desc, &r, 0))) return 0;
	b->real = r;
	if (b->primary && b->haveFmt) IDirectSoundBuffer_SetFormat(r, &b->fmt.wf);
	if (b->haveVol) IDirectSoundBuffer_SetVolume(r, b->vol);
	if (b->havePan) IDirectSoundBuffer_SetPan(r, b->pan);
	if (b->haveFreq) IDirectSoundBuffer_SetFrequency(r, b->freq);
	if (b->nn && SUCCEEDED(IDirectSoundBuffer_QueryInterface(r, &c_IID_IDirectSoundNotify, (void **)&b->realN)))
		IDirectSoundNotify_SetNotificationPositions(b->realN, b->nn, b->np);
	if (!b->primary) { copy_to_real(b, 0, b->size); IDirectSoundBuffer_SetCurrentPosition(r, pos); }
	if (b->playing) IDirectSoundBuffer_Play(r, 0, 0, b->playFlags);
	b->lastPlay = pos; b->lastTick = b->lastMove = GetTickCount();
	return 1;
}
static int build(DSO *d) {
#ifdef WO_TEST
	if (t_state == 2 && (LONG)(GetTickCount() - t_until) < 0) return 0;
#endif
	GUID g; int isDef; target(d, &g, &isDef);
	IDirectSound8 *r = 0;
	PCREATE c = d->is8 && p_create8 ? p_create8 : p_create;
	if (!c || FAILED(c(isDef ? 0 : &g, (void **)&r, 0))) return 0;
	d->real = r; d->cur = g;
	if (d->haveCoop) IDirectSound8_SetCooperativeLevel(r, d->coopWnd, d->coop);
	if (d->haveSpk) IDirectSound8_SetSpeakerConfig(r, d->spk);
	DWORD now = GetTickCount();
	for (int pass = 0; pass < 2; pass++)   /* the primary buffer first (its format) */
		for (BUF *b = d->bufs; b; b = b->next) if (b->primary == !pass) build_buffer(d, b, est_pos(b, now));
	FINDG f = { &g, L"" }; if (p_enumw) p_enumw(name_cb, &f);
	char n[400]; WideCharToMultiByte(CP_UTF8, 0, f.name[0] ? f.name : L"?", -1, n, sizeof n, 0, 0);
	env_log("[dsound] playing on \"%s\" (%s)\n", n, isDef ? "Windows' default playback device" : "the device chosen in VSC's settings");
	d->bad = 0;
	return 1;
}
static void teardown(DSO *d) {
	IUnknown *o[64]; int n = 0;
	DWORD now = GetTickCount();
	for (BUF *b = d->bufs; b; b = b->next) {
		b->lastPlay = b->notePos = est_pos(b, now); b->lastTick = now;   /* where playback continues */
		if (b->realN && n < 63) o[n++] = (IUnknown *)b->realN;
		if (b->real && n < 63) o[n++] = (IUnknown *)b->real;
		b->real = 0; b->realN = 0;
	}
	if (d->real && n < 64) o[n++] = (IUnknown *)d->real;
	d->real = 0;
	release_later(o, n);
}
static void rebuild(DSO *d, const char *why) {
	env_log("[dsound] %s: creating the sound again on the playback device\n", why);
	teardown(d);
	if (!build(d)) { env_log("[dsound] no playback device; continuing silently\n"); d->nextTry = GetTickCount() + RETRY_MS; }
}
/* the old objects are released on a thread of their own: a device that no longer exists may never answer */
typedef struct { IUnknown *o[64]; int n; } RELS;
static DWORD WINAPI release_thread(LPVOID p) { RELS *r = p; for (int i = 0; i < r->n; i++) r->o[i]->lpVtbl->Release(r->o[i]); HeapFree(GetProcessHeap(), 0, r); return 0; }
static void release_later(IUnknown **objs, int n) {
	if (!n) return;
	RELS *r = HeapAlloc(GetProcessHeap(), 0, sizeof *r); memcpy(r->o, objs, n * sizeof *objs); r->n = n;
	HANDLE t = CreateThread(0, 0, release_thread, r, 0, 0); if (t) CloseHandle(t);
}

/* ---- watcher: device changes, stopped devices, no device ---- */
static DWORD WINAPI watch_thread(LPVOID p) {
	(void)p;
	for (;;) {
		Sleep(20);
		EnterCriticalSection(&g_cs);
		DWORD now = GetTickCount();
		for (DSO *d = g_dsos; d; d = d->next) {
			if (d->seen != g_defChanged) { d->seen = g_defChanged; d->switchAt = now + SWITCH_MS; if (!d->switchAt) d->switchAt = 1; }
			const char *why = 0;
			if (d->switchAt && (LONG)(now - d->switchAt) >= 0) {
				d->switchAt = 0;
				GUID g; int isDef; target(d, &g, &isDef);
				if (!d->real || !IsEqualGUID(&g, &d->cur)) why = "the playback devices changed";
			}
			if (d->real) {
				if (!why && d->bad) why = d->why ? d->why : "the device failed";
#ifdef WO_TEST
				if (!why && t_state == 1 && (LONG)(now - t_at) >= 0) { t_state = 2; t_until = now + t_nodev; env_log("[dsound] TEST the device stops now\n"); why = "the playback device stopped (test)"; }
#endif
				for (BUF *b = d->bufs; b && !why; b = b->next) {
					if (b->primary || !b->playing || !b->real) continue;
					DWORD pl, wr;
					HRESULT hr = IDirectSoundBuffer_GetCurrentPosition(b->real, &pl, &wr);
					if (FAILED(hr)) { why = "the device does not answer"; break; }
					if (pl != b->lastPlay) { b->lastPlay = pl; b->lastWrite = wr; b->lastTick = b->lastMove = now; }
					else if (now - b->lastMove > STALL_MS) why = "the playback device stopped";
				}
				if (why) rebuild(d, why);
			} else if (why || (LONG)(now - d->nextTry) >= 0) {
				if (!build(d)) d->nextTry = now + RETRY_MS;
			}
			if (!d->real) {   /* no device: notification positions passed at real-time pace */
				for (BUF *b = d->bufs; b; b = b->next) {
					if (!b->playing || !b->nn) continue;
					DWORD from = b->notePos, to = est_pos(b, now);
					for (DWORD i = 0; i < b->nn; i++) {
						DWORD o = b->np[i].dwOffset;
						if (o == DSBPN_OFFSETSTOP) continue;
						int crossed = from <= to ? (o >= from && o < to) : (o >= from || o < to);
						if (crossed && b->np[i].hEventNotify) SetEvent(b->np[i].hEventNotify);
					}
					b->notePos = to;
				}
			}
		}
		LeaveCriticalSection(&g_cs);
	}
	return 0;
}
static void watch_start(void) {
	static LONG once; if (InterlockedExchange(&once, 1)) return;
#ifdef WO_TEST
	test_init();
#endif
	env_audio_watch();
	HANDLE t = CreateThread(0, 0, watch_thread, 0, 0, 0); if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
}

/* ---- IDirectSoundNotify ---- */
static HRESULT WINAPI n_qi(NOTI *n, REFIID r, void **o);
static ULONG WINAPI n_addref(NOTI *n) { return InterlockedIncrement(&n->ref); }
static ULONG WINAPI n_release(NOTI *n);
static HRESULT WINAPI n_setpos(NOTI *n, DWORD cnt, LPCDSBPOSITIONNOTIFY pn) {
	BUF *b = n->b;
	FIRST(0, "[dsound] VSC uses notification positions (%lu)\n", cnt);
	EnterCriticalSection(&g_cs);
	HeapFree(GetProcessHeap(), 0, b->np); b->np = 0; b->nn = 0;
	if (cnt && pn) { b->np = HeapAlloc(GetProcessHeap(), 0, cnt * sizeof *pn); memcpy(b->np, pn, cnt * sizeof *pn); b->nn = cnt; }
	HRESULT hr = DS_OK;
	if (b->real) {
		if (!b->realN) IDirectSoundBuffer_QueryInterface(b->real, &c_IID_IDirectSoundNotify, (void **)&b->realN);
		hr = b->realN ? IDirectSoundNotify_SetNotificationPositions(b->realN, cnt, pn) : E_NOINTERFACE;
	}
	LeaveCriticalSection(&g_cs);
	return hr;
}
static const void *c_nvt[] = { n_qi, n_addref, n_release, n_setpos };

/* ---- IDirectSoundBuffer(8) ---- */
#define B(x) BUF *b = (BUF *)(x)
static HRESULT WINAPI b_qi(BUF *b, REFIID r, void **o) {
	if (IsEqualGUID(r, &c_IID_IUnknown) || IsEqualGUID(r, &c_IID_IDirectSoundBuffer) || IsEqualGUID(r, &c_IID_IDirectSoundBuffer8)) { InterlockedIncrement(&b->ref); *o = b; return S_OK; }
	if (IsEqualGUID(r, &c_IID_IDirectSoundNotify)) {
		EnterCriticalSection(&g_cs);
		if (!b->noti) { b->noti = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(NOTI)); b->noti->vt = c_nvt; b->noti->b = b; }
		b->noti->ref++; InterlockedIncrement(&b->ref);
		*o = b->noti;
		LeaveCriticalSection(&g_cs);
		return S_OK;
	}
	char g[40]; guid_str(r, g); env_log("[dsound] buffer interface %s asked for: not available through the layer\n", g);
	*o = 0; return E_NOINTERFACE;
}
static ULONG WINAPI b_addref(BUF *b) { return InterlockedIncrement(&b->ref); }
static ULONG WINAPI ds_release(DSO *d);
static ULONG WINAPI b_release(BUF *b) {
	LONG r = InterlockedDecrement(&b->ref);
	if (r) return r;
	EnterCriticalSection(&g_cs);
	DSO *d = b->ds;
	for (BUF **pp = &d->bufs; *pp; pp = &(*pp)->next) if (*pp == b) { *pp = b->next; break; }
	IUnknown *o[2]; int n = 0;
	if (b->realN) o[n++] = (IUnknown *)b->realN;
	if (b->real) o[n++] = (IUnknown *)b->real;
	release_later(o, n);
	HeapFree(GetProcessHeap(), 0, b->shadow); HeapFree(GetProcessHeap(), 0, b->np); HeapFree(GetProcessHeap(), 0, b->noti); HeapFree(GetProcessHeap(), 0, b);
	LeaveCriticalSection(&g_cs);
	ds_release(d);
	return 0;
}
static HRESULT WINAPI n_qi(NOTI *n, REFIID r, void **o) { return b_qi(n->b, r, o); }
static ULONG WINAPI n_release(NOTI *n) { BUF *b = n->b; EnterCriticalSection(&g_cs); n->ref--; LeaveCriticalSection(&g_cs); b_release(b); return n->ref; }
static HRESULT WINAPI b_getcaps(BUF *b, LPDSBCAPS c) {
	FIRST(1, "[dsound] VSC uses GetCaps (buffer)\n");
	EnterCriticalSection(&g_cs);
	HRESULT hr;
	if (b->real) hr = IDirectSoundBuffer_GetCaps(b->real, c);
	else if (!c || c->dwSize < sizeof(DSBCAPS)) hr = DSERR_INVALIDPARAM;
	else { c->dwFlags = b->desc.dwFlags; c->dwBufferBytes = b->size; c->dwUnlockTransferRate = 0; c->dwPlayCpuOverhead = 0; hr = DS_OK; }
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_getpos(BUF *b, LPDWORD play, LPDWORD write) {
	EnterCriticalSection(&g_cs);
	DWORD now = GetTickCount(), pl, wr; HRESULT hr = DS_OK;
	if (b->primary) { hr = b->real ? IDirectSoundBuffer_GetCurrentPosition(b->real, play, write) : DSERR_NODRIVER; LeaveCriticalSection(&g_cs); return hr; }
	if (b->real && SUCCEEDED(IDirectSoundBuffer_GetCurrentPosition(b->real, &pl, &wr)) && (pl != b->lastPlay || now - b->lastMove <= 100 || !b->playing)) {
		if (pl != b->lastPlay) b->lastMove = now;
		b->lastPlay = pl; b->lastWrite = wr; b->lastTick = now;
	} else {   /* the device has stopped or is being replaced: the position moves on as it would */
		pl = est_pos(b, now);
		DWORD lead = bps(b) / 100; lead -= lead % (b->fmt.wf.nBlockAlign ? b->fmt.wf.nBlockAlign : 1);
		wr = b->playing && b->size ? (pl + lead) % b->size : pl;
	}
	if (play) *play = pl;
	if (write) *write = wr;
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_getformat(BUF *b, LPWAVEFORMATEX f, DWORD sz, LPDWORD got) {
	EnterCriticalSection(&g_cs);
	HRESULT hr;
	if (b->real) hr = IDirectSoundBuffer_GetFormat(b->real, f, sz, got);
	else {
		DWORD need = sizeof(WAVEFORMATEX) + b->fmt.wf.cbSize;
		if (got) *got = need;
		if (f) { if (sz < need) hr = DSERR_INVALIDPARAM; else { memcpy(f, &b->fmt, need); hr = DS_OK; } } else hr = DS_OK;
	}
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_getvol(BUF *b, LPLONG v) { EnterCriticalSection(&g_cs); HRESULT hr = b->real ? IDirectSoundBuffer_GetVolume(b->real, v) : (*v = b->haveVol ? b->vol : 0, DS_OK); LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_getpan(BUF *b, LPLONG v) { EnterCriticalSection(&g_cs); HRESULT hr = b->real ? IDirectSoundBuffer_GetPan(b->real, v) : (*v = b->havePan ? b->pan : 0, DS_OK); LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_getfreq(BUF *b, LPDWORD v) { EnterCriticalSection(&g_cs); HRESULT hr = b->real ? IDirectSoundBuffer_GetFrequency(b->real, v) : (*v = b->haveFreq ? b->freq : b->fmt.wf.nSamplesPerSec, DS_OK); LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_getstatus(BUF *b, LPDWORD s) {
	if (!s) return DSERR_INVALIDPARAM;
	EnterCriticalSection(&g_cs);
	*s = b->playing ? DSBSTATUS_PLAYING | ((b->playFlags & DSBPLAY_LOOPING) ? DSBSTATUS_LOOPING : 0) : 0;   /* as VSC set it, whatever the device does */
	LeaveCriticalSection(&g_cs); return DS_OK;
}
static HRESULT WINAPI b_init(BUF *b, LPDIRECTSOUND d, LPCDSBUFFERDESC desc) { (void)b; (void)d; (void)desc; return DSERR_ALREADYINITIALIZED; }
static HRESULT WINAPI b_lock(BUF *b, DWORD off, DWORD len, LPVOID *p1, LPDWORD n1, LPVOID *p2, LPDWORD n2, DWORD fl) {
	FIRST(2, "[dsound] VSC uses Lock (flags %lx)\n", fl);
	EnterCriticalSection(&g_cs);
	HRESULT hr;
	if (b->primary) { hr = b->real ? IDirectSoundBuffer_Lock(b->real, off, len, p1, n1, p2, n2, fl) : DSERR_NODRIVER; LeaveCriticalSection(&g_cs); return hr; }
	if (fl & DSBLOCK_FROMWRITECURSOR) { DWORD pl, wr; LeaveCriticalSection(&g_cs); b_getpos(b, &pl, &wr); EnterCriticalSection(&g_cs); off = wr; }
	if (fl & DSBLOCK_ENTIREBUFFER) len = b->size;
	if (!p1 || !n1 || off >= b->size || !len || len > b->size) { LeaveCriticalSection(&g_cs); return DSERR_INVALIDPARAM; }
	/* VSC writes into the layer's copy of the buffer; Unlock passes it to the device */
	*p1 = b->shadow + off;
	if (off + len <= b->size) { *n1 = len; if (p2) *p2 = 0; if (n2) *n2 = 0; }
	else { *n1 = b->size - off; if (p2) *p2 = b->shadow; if (n2) *n2 = len - *n1; if (!p2) len = *n1; }
	b->lockOff = off;
	LeaveCriticalSection(&g_cs); return DS_OK;
}
static HRESULT WINAPI b_play(BUF *b, DWORD r1, DWORD prio, DWORD fl) {
	FIRST(3, "[dsound] VSC uses Play (flags %lx)\n", fl);
	EnterCriticalSection(&g_cs);
	b->playing = 1; b->playFlags = fl; b->lastTick = b->lastMove = GetTickCount();
	HRESULT hr = b->real ? IDirectSoundBuffer_Play(b->real, r1, prio, fl) : DS_OK;
	if (hr == DSERR_BUFFERLOST || hr == DSERR_NODRIVER) { b->ds->bad = 1; b->ds->why = "the device refused to play"; hr = DS_OK; }
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_setpos(BUF *b, DWORD pos) {
	EnterCriticalSection(&g_cs);
	b->lastPlay = pos; b->lastTick = b->lastMove = GetTickCount();
	HRESULT hr = b->real ? IDirectSoundBuffer_SetCurrentPosition(b->real, pos) : DS_OK;
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_setformat(BUF *b, LPCWAVEFORMATEX f) {
	FIRST(4, "[dsound] VSC sets the primary format: %lu Hz %u ch %u bit\n", f ? (unsigned long)f->nSamplesPerSec : 0, f ? f->nChannels : 0, f ? f->wBitsPerSample : 0);
	EnterCriticalSection(&g_cs);
	if (f) { DWORD n = sizeof(WAVEFORMATEX) + (f->wFormatTag == WAVE_FORMAT_PCM ? 0 : f->cbSize); if (n > sizeof b->fmt) n = sizeof b->fmt; memcpy(&b->fmt, f, n); if (f->wFormatTag == WAVE_FORMAT_PCM) b->fmt.wf.cbSize = 0; b->haveFmt = 1; }
	HRESULT hr = b->real ? IDirectSoundBuffer_SetFormat(b->real, f) : DS_OK;
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_setvol(BUF *b, LONG v) { EnterCriticalSection(&g_cs); b->vol = v; b->haveVol = 1; HRESULT hr = b->real ? IDirectSoundBuffer_SetVolume(b->real, v) : DS_OK; LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_setpan(BUF *b, LONG v) { EnterCriticalSection(&g_cs); b->pan = v; b->havePan = 1; HRESULT hr = b->real ? IDirectSoundBuffer_SetPan(b->real, v) : DS_OK; LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_setfreq(BUF *b, DWORD v) { EnterCriticalSection(&g_cs); b->freq = v; b->haveFreq = 1; HRESULT hr = b->real ? IDirectSoundBuffer_SetFrequency(b->real, v) : DS_OK; LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_stop(BUF *b) {
	EnterCriticalSection(&g_cs);
	if (b->playing) { b->lastPlay = est_pos(b, GetTickCount()); b->lastTick = GetTickCount(); }
	b->playing = 0;
	HRESULT hr = b->real ? IDirectSoundBuffer_Stop(b->real) : DS_OK;
	if (b->real) { DWORD pl, wr; if (SUCCEEDED(IDirectSoundBuffer_GetCurrentPosition(b->real, &pl, &wr))) b->lastPlay = pl; }
	LeaveCriticalSection(&g_cs); return hr == DSERR_BUFFERLOST ? DS_OK : hr;
}
static HRESULT WINAPI b_unlock(BUF *b, LPVOID p1, DWORD n1, LPVOID p2, DWORD n2) {
	EnterCriticalSection(&g_cs);
	HRESULT hr = DS_OK;
	if (b->primary) hr = b->real ? IDirectSoundBuffer_Unlock(b->real, p1, n1, p2, n2) : DS_OK;
	else {
		if (p1 && n1 && (BYTE *)p1 >= b->shadow && (BYTE *)p1 < b->shadow + b->size) copy_to_real(b, (DWORD)((BYTE *)p1 - b->shadow), n1);
		if (p2 && n2) copy_to_real(b, 0, n2);
	}
	LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI b_restore(BUF *b) { EnterCriticalSection(&g_cs); if (b->real) IDirectSoundBuffer_Restore(b->real); LeaveCriticalSection(&g_cs); return DS_OK; }
static HRESULT WINAPI b_setfx(BUF *b, DWORD n, LPDSEFFECTDESC d, LPDWORD r) { (void)b; (void)n; (void)d; (void)r; env_log("[dsound] SetFX: not available through the layer\n"); return DSERR_CONTROLUNAVAIL; }
static HRESULT WINAPI b_acquire(BUF *b, DWORD f, DWORD n, LPDWORD r) { EnterCriticalSection(&g_cs); HRESULT hr = b->real ? IDirectSoundBuffer8_AcquireResources((IDirectSoundBuffer8 *)b->real, f, n, r) : DS_OK; LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI b_getobj(BUF *b, REFGUID a, DWORD i, REFGUID c, LPVOID *o) { (void)b; (void)a; (void)i; (void)c; if (o) *o = 0; return DSERR_OBJECTNOTFOUND; }
static const void *c_bvt[] = { b_qi, b_addref, b_release, b_getcaps, b_getpos, b_getformat, b_getvol, b_getpan, b_getfreq, b_getstatus, b_init,
	b_lock, b_play, b_setpos, b_setformat, b_setvol, b_setpan, b_setfreq, b_stop, b_unlock, b_restore, b_setfx, b_acquire, b_getobj };

/* ---- IDirectSound(8) ---- */
static HRESULT WINAPI ds_qi(DSO *d, REFIID r, void **o) {
	if (IsEqualGUID(r, &c_IID_IUnknown) || IsEqualGUID(r, &c_IID_IDirectSound) || (IsEqualGUID(r, &c_IID_IDirectSound8) && d->is8)) { InterlockedIncrement(&d->ref); *o = d; return S_OK; }
	char g[40]; guid_str(r, g); env_log("[dsound] interface %s asked for: not available through the layer\n", g);
	*o = 0; return E_NOINTERFACE;
}
static ULONG WINAPI ds_addref(DSO *d) { return InterlockedIncrement(&d->ref); }
static ULONG WINAPI ds_release(DSO *d) {
	LONG r = InterlockedDecrement(&d->ref);
	if (r) return r;
	EnterCriticalSection(&g_cs);
	for (DSO **pp = &g_dsos; *pp; pp = &(*pp)->next) if (*pp == d) { *pp = d->next; break; }
	if (d->real) { IUnknown *o = (IUnknown *)d->real; release_later(&o, 1); }
	HeapFree(GetProcessHeap(), 0, d);
	LeaveCriticalSection(&g_cs);
	return 0;
}
static HRESULT WINAPI ds_create(DSO *d, LPCDSBUFFERDESC desc, LPDIRECTSOUNDBUFFER *out, LPUNKNOWN outer) {
	if (!d->inited) return DSERR_UNINITIALIZED;
	if (!desc || !out || outer) return DSERR_INVALIDPARAM;
	int prim = (desc->dwFlags & DSBCAPS_PRIMARYBUFFER) != 0;
	if (!prim && desc->lpwfxFormat) env_log("[dsound] VSC creates a buffer: %lu bytes, %lu Hz %u ch %u bit, flags %lx\n", desc->dwBufferBytes, (unsigned long)desc->lpwfxFormat->nSamplesPerSec, desc->lpwfxFormat->nChannels, desc->lpwfxFormat->wBitsPerSample, desc->dwFlags);
	else env_log("[dsound] VSC creates the primary buffer, flags %lx\n", desc->dwFlags);
	if (!prim && (!desc->lpwfxFormat || desc->lpwfxFormat->wFormatTag != WAVE_FORMAT_PCM)) {   /* only what VSC uses is followed up */
		EnterCriticalSection(&g_cs); HRESULT hr = d->real ? IDirectSound8_CreateSoundBuffer(d->real, desc, out, 0) : DSERR_NODRIVER; LeaveCriticalSection(&g_cs); return hr;
	}
	BUF *b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *b);
	b->vt = c_bvt; b->ref = 1; b->ds = d; b->primary = prim;
	b->desc = *desc; if (b->desc.dwSize > sizeof(DSBUFFERDESC)) b->desc.dwSize = sizeof(DSBUFFERDESC);
	if (!prim) { memcpy(&b->fmt, desc->lpwfxFormat, sizeof(WAVEFORMATEX)); b->fmt.wf.cbSize = 0; }
	EnterCriticalSection(&g_cs);
	HRESULT hr = DS_OK;
	if (d->real) {
		IDirectSoundBuffer *r = 0;
		hr = IDirectSound8_CreateSoundBuffer(d->real, desc, &r, 0);
		if (SUCCEEDED(hr)) {
			b->real = r;
			if (!prim) { DSBCAPS c = { sizeof c }; b->size = SUCCEEDED(IDirectSoundBuffer_GetCaps(r, &c)) ? c.dwBufferBytes : desc->dwBufferBytes; }
		}
	} else b->size = desc->dwBufferBytes;
	if (FAILED(hr)) { LeaveCriticalSection(&g_cs); HeapFree(GetProcessHeap(), 0, b); return hr; }
	if (!prim) b->shadow = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, b->size ? b->size : 1);
	b->lastTick = b->lastMove = GetTickCount();
	b->next = d->bufs; d->bufs = b;
	InterlockedIncrement(&d->ref);   /* the buffers keep their device object */
	LeaveCriticalSection(&g_cs);
	*out = (LPDIRECTSOUNDBUFFER)b;
	return DS_OK;
}
static HRESULT WINAPI ds_getcaps(DSO *d, LPDSCAPS c) { EnterCriticalSection(&g_cs); HRESULT hr = d->real ? IDirectSound8_GetCaps(d->real, c) : DSERR_NODRIVER; LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI ds_dup(DSO *d, LPDIRECTSOUNDBUFFER a, LPDIRECTSOUNDBUFFER *o) { (void)d; (void)a; if (o) *o = 0; env_log("[dsound] DuplicateSoundBuffer: not available through the layer\n"); return DSERR_UNSUPPORTED; }
static HRESULT WINAPI ds_coop(DSO *d, HWND w, DWORD l) {
	FIRST(5, "[dsound] VSC sets the cooperative level %lu\n", l);
	EnterCriticalSection(&g_cs); d->coopWnd = w; d->coop = l; d->haveCoop = 1; HRESULT hr = d->real ? IDirectSound8_SetCooperativeLevel(d->real, w, l) : DS_OK; LeaveCriticalSection(&g_cs); return hr;
}
static HRESULT WINAPI ds_compact(DSO *d) { EnterCriticalSection(&g_cs); if (d->real) IDirectSound8_Compact(d->real); LeaveCriticalSection(&g_cs); return DS_OK; }
static HRESULT WINAPI ds_getspk(DSO *d, LPDWORD s) { EnterCriticalSection(&g_cs); HRESULT hr = d->real ? IDirectSound8_GetSpeakerConfig(d->real, s) : (*s = d->haveSpk ? d->spk : DSSPEAKER_STEREO, DS_OK); LeaveCriticalSection(&g_cs); return hr; }
static HRESULT WINAPI ds_setspk(DSO *d, DWORD s) { EnterCriticalSection(&g_cs); d->spk = s; d->haveSpk = 1; HRESULT hr = d->real ? IDirectSound8_SetSpeakerConfig(d->real, s) : DS_OK; LeaveCriticalSection(&g_cs); return hr; }
static HRESULT open_device(DSO *d, LPCGUID g);
static HRESULT WINAPI ds_init(DSO *d, LPCGUID g) {
	if (d->inited) return DSERR_ALREADYINITIALIZED;
	return open_device(d, g);
}
static HRESULT WINAPI ds_verify(DSO *d, LPDWORD c) { EnterCriticalSection(&g_cs); HRESULT hr = d->real ? IDirectSound8_VerifyCertification(d->real, c) : (*c = DS_UNCERTIFIED, DS_OK); LeaveCriticalSection(&g_cs); return hr; }
static const void *c_dvt[] = { ds_qi, ds_addref, ds_release, ds_create, ds_getcaps, ds_dup, ds_coop, ds_compact, ds_getspk, ds_setspk, ds_init, ds_verify };

/* ---- dsound.dll entry points as seen by VSC ---- */
static int load(void) {
	if (!InterlockedExchange(&g_init, 1)) {
		InitializeCriticalSection(&g_cs);
		HMODULE m = LoadLibraryA("dsound.dll");
		if (m) {
			p_create = (PCREATE)(void *)GetProcAddress(m, "DirectSoundCreate"); p_create8 = (PCREATE)(void *)GetProcAddress(m, "DirectSoundCreate8");
			p_getid = (PGETID)(void *)GetProcAddress(m, "GetDeviceID"); p_enumw = (PENUMW)(void *)GetProcAddress(m, "DirectSoundEnumerateW");
		}
	}
	return p_create != 0;
}
/* the device VSC asks for (none or a default: Windows' default device), then everything is created on it */
/* VSC's own setting of the DirectSound device (VSC settings, Device tab): empty = not chosen. VSC then still names
 * a device of the list it enumerated; the layer plays on Windows' default device instead, as "not chosen" means */
static int vsc_chose_device(const WCHAR *value) {
	WCHAR v[256] = L""; DWORD sz = sizeof v;
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\Roland\\VSC Driver", value, RRF_RT_REG_SZ, 0, v, &sz);
	return v[0] != 0;
}
static HRESULT open_device(DSO *d, LPCGUID g) {
	if (g && !vsc_chose_device(L"DeviceNameDS")) { env_log("[dsound] no device chosen in VSC's settings\n"); g = 0; }
	if (g && !IsEqualGUID(g, &c_DSDEVID_DefaultPlayback) && !IsEqualGUID(g, &c_DSDEVID_DefaultVoicePlayback) && !IsEqualGUID(g, &c_GUID_NULL)) {
		FINDG f = { g, L"" }; if (p_enumw) p_enumw(name_cb, &f);
		if (f.name[0]) { d->haveWant = 1; d->want = *g; lstrcpyW(d->wantName, f.name); }
		char n[400]; WideCharToMultiByte(CP_UTF8, 0, f.name, -1, n, sizeof n, 0, 0); env_log("[dsound] VSC asks for the device \"%s\"\n", n);
	} else env_log("[dsound] VSC asks for the default device\n");
	EnterCriticalSection(&g_cs);
	int ok = build(d);
	if (!ok && d->haveWant) { d->haveWant = 0; ok = build(d); d->haveWant = 1; }
	if (ok) { d->inited = 1; d->next = g_dsos; g_dsos = d; }
	LeaveCriticalSection(&g_cs);
	if (!ok) return DSERR_NODRIVER;   /* nothing to play on now: as dsound reports it */
	watch_start();
	return DS_OK;
}
static DSO *new_dso(int is8) {
	DSO *d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *d);
	d->vt = c_dvt; d->ref = 1; d->is8 = is8; d->seen = g_defChanged;
	return d;
}
static HRESULT create(LPCGUID g, void **out, LPUNKNOWN outer, int is8) {
	if (!load()) return DSERR_NODRIVER;
	if (!out || outer) return DSERR_INVALIDPARAM;
	DSO *d = new_dso(is8);
	HRESULT hr = open_device(d, g);
	if (FAILED(hr)) { HeapFree(GetProcessHeap(), 0, d); *out = 0; return hr; }
	*out = d;
	return DS_OK;
}
/* CoCreateInstance(CLSID_DirectSound[8]) gives an object that Initialize() opens (DirectSound documentation) */
static HRESULT WINAPI hk_CoCreateInstance(REFCLSID c, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID *out) {
	int ds = IsEqualGUID(c, &c_CLSID_DirectSound), ds8 = IsEqualGUID(c, &c_CLSID_DirectSound8);
	if ((!ds && !ds8) || outer || !out || !load()) return CoCreateInstance(c, outer, ctx, iid, out);
	env_log("[dsound] VSC creates DirectSound%s through COM\n", ds8 ? "8" : "");
	DSO *d = new_dso(ds8);
	HRESULT hr = ds_qi(d, iid, out);
	ds_release(d);   /* the reference ds_qi took is VSC's */
	return hr;
}
static HRESULT WINAPI hk_DirectSoundCreate(LPCGUID g, LPDIRECTSOUND *o, LPUNKNOWN u) { return create(g, (void **)o, u, 0); }
static HRESULT WINAPI hk_DirectSoundCreate8(LPCGUID g, LPDIRECTSOUND8 *o, LPUNKNOWN u) { return create(g, (void **)o, u, 1); }
void env_dsound_hooks(void) {
	env_override("dsound", "DirectSoundCreate", hk_DirectSoundCreate);
	env_override("dsound", "DirectSoundCreate8", hk_DirectSoundCreate8);
	env_override("ole32", "CoCreateInstance", hk_CoCreateInstance);
}
