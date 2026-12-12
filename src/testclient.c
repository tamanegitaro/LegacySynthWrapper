// testclient.c - exercises vscmidi.dll exactly like winmm would (DriverProc + modMessage), for testing under Wine
// (Wine's winmm does not load third-party Drivers32 MIDI drivers).
// usage: testclient <path-to-vscmidi.dll> <device 0|1> [file.mid]
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef DWORD (WINAPI *MSGPROC)(UINT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);
typedef LRESULT (WINAPI *DPROC)(DWORD_PTR, HDRVR, UINT, LPARAM, LPARAM);
static MSGPROC mm; static DWORD_PTR user; static UINT dev;
static void sm(DWORD m) { mm(dev, MODM_DATA, user, m, 0); }
static void lm(BYTE *d, DWORD n) { MIDIHDR h = {0}; h.lpData = (LPSTR)d; h.dwBufferLength = n; h.dwBytesRecorded = n; h.dwFlags = MHDR_PREPARED; DWORD r = mm(dev, MODM_LONGDATA, user, (DWORD_PTR)&h, sizeof h); if (r || !(h.dwFlags & MHDR_DONE)) printf("LONGDATA r=%lu flags=%lx\n", r, h.dwFlags); }
typedef struct { BYTE *p, *end; DWORD next; BYTE run; int done; } TRK;
static DWORD vlq(BYTE **p) { DWORD v = 0; BYTE c; do { c = *(*p)++; v = (v << 7) | (c & 0x7f); } while (c & 0x80); return v; }
static void play(const char *fn) {
	FILE *f = fopen(fn, "rb"); if (!f) { printf("cannot open %s\n", fn); return; }
	fseek(f, 0, SEEK_END); long L = ftell(f); fseek(f, 0, SEEK_SET); BYTE *b = malloc(L); fread(b, 1, L, f); fclose(f);
	int ntrk = (b[10] << 8) | b[11], div = (b[12] << 8) | b[13]; TRK t[64]; BYTE *p = b + 14; int nt = 0;
	for (int i = 0; i < ntrk && nt < 64; i++) { DWORD len = (p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7]; if (memcmp(p, "MTrk", 4)) { p += 8 + len; continue; } t[nt].p = p + 8; t[nt].end = p + 8 + len; t[nt].run = 0; t[nt].done = 0; t[nt].next = vlq(&t[nt].p); nt++; p += 8 + len; }
	double us = 500000.0 / div, now = 0; DWORD tick = 0; LARGE_INTEGER fq, t0, tc; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&t0);
	for (;;) {
		int best = -1; for (int i = 0; i < nt; i++) if (!t[i].done && (best < 0 || t[i].next < t[best].next)) best = i; if (best < 0) break;
		TRK *k = &t[best]; now += (k->next - tick) * us; tick = k->next;
		for (;;) { QueryPerformanceCounter(&tc); double el = (tc.QuadPart - t0.QuadPart) * 1e6 / fq.QuadPart; if (el >= now) break; double w = (now - el) / 1000; Sleep(w > 2 ? (DWORD)(w - 1) : 0); }
		BYTE st = *k->p; if (st & 0x80) k->p++; else st = k->run;
		if (st == 0xFF) { BYTE ty = *k->p++; DWORD len = vlq(&k->p); if (ty == 0x51) us = ((k->p[0] << 16) | (k->p[1] << 8) | k->p[2]) / (double)div; if (ty == 0x2F) k->done = 1; k->p += len; }
		else if (st == 0xF0 || st == 0xF7) { DWORD len = vlq(&k->p); BYTE sx[4096]; DWORD n = 0; if (st == 0xF0) sx[n++] = 0xF0; memcpy(sx + n, k->p, len); n += len; lm(sx, n); k->p += len; }
		else { k->run = st; int nd = ((st & 0xE0) == 0xC0 || (st & 0xF0) == 0xD0) ? 1 : 2; DWORD m = st | (k->p[0] << 8) | (nd == 2 ? k->p[1] << 16 : 0); k->p += nd; sm(m); }
		if (k->p >= k->end) k->done = 1; if (!k->done) k->next += vlq(&k->p);
	}
}
int main(int argc, char **argv) {
	setvbuf(stdout, 0, _IONBF, 0);
	if (argc < 3) { printf("usage: testclient dll dev [mid]\n"); return 1; }
	HMODULE h = LoadLibraryA(argv[1]); if (!h) { printf("LoadLibrary failed %lu\n", GetLastError()); return 1; }
	DPROC dp = (DPROC)GetProcAddress(h, "DriverProc"); mm = (MSGPROC)GetProcAddress(h, "modMessage");
	printf("arch=%d-bit DriverProc=%p modMessage=%p\n", (int)sizeof(void *) * 8, dp, mm);
	dp(1, (HDRVR)1, DRV_LOAD, 0, 0); dp(1, (HDRVR)1, DRV_ENABLE, 0, 0);
	DWORD n = mm(0, MODM_GETNUMDEVS, 0, 0, 0); printf("devices=%lu\n", n);
	for (UINT i = 0; i < n; i++) { MIDIOUTCAPSW c; mm(i, MODM_GETDEVCAPS, 0, (DWORD_PTR)&c, sizeof c); printf(" %u: %ls\n", i, c.szPname); }
	dev = atoi(argv[2]);
	MIDIOPENDESC od = {0}; od.hMidi = (HMIDI)1;
	DWORD t0 = GetTickCount();
	DWORD r = mm(dev, MODM_OPEN, (DWORD_PTR)&user, (DWORD_PTR)&od, CALLBACK_NULL);
	printf("MODM_OPEN dev %u = %lu (%lu ms)\n", dev, r, GetTickCount() - t0);
	if (r) return 2;
	if (argc > 3) play(argv[3]);
	else { int notes[] = {60, 64, 67, 72}; sm(0xC0); for (int i = 0; i < 4; i++) { sm(0x90 | (notes[i] << 8) | (100 << 16)); Sleep(400); } Sleep(800); for (int i = 0; i < 4; i++) sm(0x80 | (notes[i] << 8)); sm(0x99 | (36 << 8) | (100 << 16)); Sleep(300); sm(0x99 | (38 << 8) | (100 << 16)); Sleep(600); }
	Sleep(2500);
	mm(dev, MODM_RESET, user, 0, 0);
	printf("MODM_CLOSE = %lu\n", mm(dev, MODM_CLOSE, user, 0, 0));
	return 0;
}
