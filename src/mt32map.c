// mt32map.c - the "Legacy Synth Wrapper MT-32" port.
//
// Default (all options off): like the SC-55's MT-32 mode - the GS CM-64/32L tone map (bank 127), the CM-64/32L
// drum set on ch10 (program 128), pitch bend range 12, MT-32 native SysEx not understood (dropped).
//
// Options (Legacy Synth Wrapper settings, HKCU\Software\LegacySynthWrapper, all off by default) bring it closer to an MT-32:
//   Mt32IgnoreAllSoundOff  All Sound Off (CC#120) is not recognised by the MT-32
//   Mt32Channels           MT-32 channel assignment: parts 1-8 on ch2-9, rhythm on ch10, other channels ignored
//                          (changed by the MT-32 System area SysEx when Mt32SysEx is on)
//   Mt32SysEx              MT-32 SysEx (model ID 16h, DT1) translated to GS messages where GS has an equivalent:
//                          System area (reverb mode/time/level, channel assignment, master volume),
//                          Patch Temporary area (timbre, key shift, fine tune, bender range, reverb switch,
//                          output level, panpot), Rhythm Setup (output level, panpot, reverb switch per key),
//                          Patch Memory (program change -> timbre), All Parameters Reset.
//                          Timbre data (LA synthesis parameters) has no GS equivalent and is ignored.
//   Mt32Pan                MT-32 panpot direction: CC#10 is inverted compared to GM; CC#10 on the rhythm part
//                          has no effect
//
// Sources (doc/SOURCES.txt): MT-32 Owner's Manual (MIDI Implementation: address map, parameter ranges,
// power-on channel assignment), Roland GS documents / SC-55 (SCB-55) Owner's Manual (GS SysEx, RPN, NRPN for drum
// instruments), Munt (LGPL-2.1+) for the pan direction ("Panning is inverted compared to GM") and that CC#120 is
// not recognised. No code is taken from Munt; no MT-32 ROM is used.
//
// Copyright (C) 2026 Legacy Synth Wrapper contributors. GNU LGPL 2.1 or later.
#include <windows.h>
#include <string.h>
#include "ipc.h"
#include "env/env.h"

// output: the host's instance (ports used by applications) or the VSC panel's own instance (VSC panel in
// MT-32 mode)
static DWORD_PTR g_sink;   // 0 = the host's instance
static void vsc_short(DWORD m) { if (g_sink) env_mme_send(g_sink, m); else env_mme_short(m); }
static void vsc_long(BYTE *d, DWORD n) { if (g_sink) env_mme_sysex(g_sink, d, n); else env_mme_long(d, n); }

// ---------------- options ----------------
typedef struct { DWORD ignoreASO, channels, sysex, pan, panel; } MT_OPT;
static MT_OPT g_opt;
static DWORD reg_dw(const WCHAR *n) { DWORD v = 0, sz = sizeof v; RegGetValueW(HKEY_CURRENT_USER, VSCW_REGKEY, n, RRF_RT_REG_DWORD, 0, &v, &sz); return v ? 1 : 0; }
void mt32map_load_options(void) {
	g_opt.ignoreASO = reg_dw(L"Mt32IgnoreAllSoundOff");
	g_opt.channels = reg_dw(L"Mt32Channels");
	g_opt.sysex = reg_dw(L"Mt32SysEx");
	g_opt.pan = reg_dw(L"Mt32Pan");
	g_opt.panel = reg_dw(L"PanelMt32");
	env_log("[mt32] options: ignore CC#120 %lu, MT-32 channels %lu, MT-32 SysEx %lu, MT-32 pan %lu, VSC panel in MT-32 mode %lu\n", g_opt.ignoreASO, g_opt.channels, g_opt.sysex, g_opt.pan, g_opt.panel);
}
int mt32map_panel(void) { return g_opt.panel != 0; }

// the MT-32 map state is used by the MIDI thread of the host and, in the panel's process, by the panel
static SRWLOCK g_lock = SRWLOCK_INIT;
#define LOCK() AcquireSRWLockExclusive(&g_lock)
#define UNLOCK() ReleaseSRWLockExclusive(&g_lock)

// ---------------- GS helpers ----------------
static void gs_dt1(BYTE a1, BYTE a2, BYTE a3, const BYTE *v, int n) {
	BYTE b[32]; int k = 0, sum = a1 + a2 + a3;
	b[k++] = 0xF0; b[k++] = 0x41; b[k++] = 0x10; b[k++] = 0x42; b[k++] = 0x12; b[k++] = a1; b[k++] = a2; b[k++] = a3;
	for (int i = 0; i < n; i++) { b[k++] = v[i]; sum += v[i]; }
	b[k++] = (BYTE)((128 - (sum & 127)) & 127); b[k++] = 0xF7;
	vsc_long(b, k);
}
static void gs_dt1_1(BYTE a1, BYTE a2, BYTE a3, BYTE v) { gs_dt1(a1, a2, a3, &v, 1); }
static BYTE gs_block(int ch) { return ch == 9 ? 0 : ch < 9 ? (BYTE)(ch + 1) : (BYTE)ch; }   // GS part of MIDI ch (default Rx channels)
static void cc(int ch, int c, int v) { vsc_short(0xB0 | ch | (c << 8) | ((v & 127) << 16)); }
static void rpn(int ch, int msb, int lsb, int vm, int vl) { cc(ch, 101, msb); cc(ch, 100, lsb); cc(ch, 6, vm); cc(ch, 38, vl); cc(ch, 101, 127); cc(ch, 100, 127); }
static void nrpn(int ch, int msb, int lsb, int v) { cc(ch, 99, msb); cc(ch, 98, lsb); cc(ch, 6, v); cc(ch, 99, 127); cc(ch, 98, 127); }
static void tone(int ch, int prog) { cc(ch, 0, 127); cc(ch, 32, 0); vsc_short(0xC0 | ch | ((prog & 127) << 8)); }
static int scale(int v, int from, int to) { if (v < 0) v = 0; if (v > from) v = from; return (v * to + from / 2) / from; }
static int mt_pan_to_gs(int p) { int v = 127 - scale(p, 14, 127); return v < 1 ? 1 : v; }   // MT-32 panpot 0-14: 0 = right

// ---------------- MT-32 state ----------------
static signed char g_partCh[9];     // MIDI channel of parts 1-8 and rhythm (index 8), -1 = off
static BYTE g_ptemp[8][16];         // Patch Temporary area
static BYTE g_rtemp[64][4];         // Rhythm Setup (keys 24-87)
static BYTE g_patch[128][8];        // Patch Memory
static BYTE g_patchSet[128];        // written by SysEx
static BYTE g_sys[0x17];            // System area
static BYTE g_active;               // the MT-32 setup has been sent since the last reset

static void state_reset(void) {
	for (int p = 0; p < 8; p++) g_partCh[p] = (signed char)(p + 1);
	g_partCh[8] = 9;
	for (int i = 0; i < 128; i++) { BYTE d[8] = { (BYTE)(i / 64), (BYTE)(i % 64), 24, 50, 12, 0, 1, 0 }; memcpy(g_patch[i], d, 8); g_patchSet[i] = 0; }
	memset(g_ptemp, 0, sizeof g_ptemp); memset(g_rtemp, 0, sizeof g_rtemp); memset(g_sys, 0, sizeof g_sys);
}
static int part_of_ch(int ch) { for (int p = 0; p < 9; p++) if (g_partCh[p] == ch) return p; return -1; }
static int is_rhythm_ch(int ch) { return g_opt.channels ? g_partCh[8] == ch : ch == 9; }

static void setup(void) {
	// CM-64/32L drum set on the rhythm channel, MT-32 style pitch bend range (12) and bank 127 (MT-32 map) on the others
	for (int ch = 0; ch < 16; ch++) {
		if (is_rhythm_ch(ch)) {
			if (ch != 9) gs_dt1_1(0x40, 0x10 | gs_block(ch), 0x15, 1);   // use this part for rhythm (GS)
			vsc_short(0xC0 | ch | (127 << 8));
			continue;
		}
		if (ch == 9) gs_dt1_1(0x40, 0x10, 0x15, 0);                    // rhythm moved away from ch10
		rpn(ch, 0, 0, 12, 0);
		cc(ch, 0, 127); cc(ch, 32, 0);
	}
	g_active = 1;
}
void mt32map_gs_reset_seen(void) { LOCK(); g_active = 0; UNLOCK(); }
static void open_locked(void);
void mt32map_open_on(DWORD_PTR port) { LOCK(); g_sink = port; open_locked(); UNLOCK(); }
void mt32map_open(void) { mt32map_open_on(0); }
static void open_locked(void) {
	BYTE gs[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};
	vsc_long(gs, sizeof gs);
	Sleep(60);
	state_reset();
	setup();
}

// ---------------- applying MT-32 parameters ----------------
static void apply_patch_params(int ch, const BYTE *pp, int withTimbre) {   // 8 bytes of a patch
	if (withTimbre && pp[0] < 2) tone(ch, pp[0] * 64 + pp[1]);
	gs_dt1_1(0x40, 0x10 | gs_block(ch), 0x16, (BYTE)(0x40 + (int)pp[2] - 24));   // key shift
	int ft = 8192 + ((int)pp[3] - 50) * 8192 / 100;                              // fine tune (cents)
	rpn(ch, 0, 1, (ft >> 7) & 127, ft & 127);
	rpn(ch, 0, 0, pp[4] > 24 ? 24 : pp[4], 0);                                   // bender range
	cc(ch, 91, pp[6] ? 40 : 0);                                                   // reverb switch -> reverb send
}
static void apply_part(int p, int dTimbre, int dParams, int dLevel, int dPan) {
	int ch = g_partCh[p]; if (ch < 0) return;
	if (dTimbre || dParams) apply_patch_params(ch, g_ptemp[p], dTimbre);
	if (dLevel) cc(ch, 7, scale(g_ptemp[p][8], 100, 127));
	if (dPan) cc(ch, 10, mt_pan_to_gs(g_ptemp[p][9]));
}
static void apply_rhythm_key(int k, int dLevel, int dPan, int dRev) {
	int ch = g_partCh[8]; if (!g_opt.channels) ch = 9; if (ch < 0) return;
	int key = k + 24;
	if (dLevel) nrpn(ch, 0x1A, key, scale(g_rtemp[k][1], 100, 127));
	if (dPan) nrpn(ch, 0x1C, key, mt_pan_to_gs(g_rtemp[k][2]));
	if (dRev) nrpn(ch, 0x1D, key, g_rtemp[k][3] ? 127 : 0);
}
static void apply_reverb(void) {
	static const BYTE macro[4] = { 0, 3, 5, 6 };   // Room, Hall, Plate, Tap delay -> GS Room 1, Hall 1, Plate, Delay
	gs_dt1_1(0x40, 0x01, 0x30, macro[g_sys[1] & 3]);
	gs_dt1_1(0x40, 0x01, 0x34, (BYTE)scale(g_sys[2], 7, 127));
	gs_dt1_1(0x40, 0x01, 0x33, (BYTE)scale(g_sys[3], 7, 127));
}
static void sysex_dt1(DWORD addr, const BYTE *v, int n) {
	int dPart[8][4] = {{0}}, dKey[64][3] = {{0}}, dRev = 0, dVol = 0, dCh = 0;
	// addresses as linear 21-bit values
	DWORD base = ((addr >> 16) & 127) * 16384 + ((addr >> 8) & 127) * 128 + (addr & 127);
	for (int i = 0; i < n; i++) {
		DWORD L = base + i; BYTE x = v[i] & 127;
		if (L >= 0xC000 && L < 0xC080) {                       // 03 00 00: Patch Temporary area, parts 1-8
			int p = (L - 0xC000) / 16, o = (L - 0xC000) % 16;
			g_ptemp[p][o] = x;
			if (o <= 1) dPart[p][0] = 1; else if (o <= 6) dPart[p][1] = 1; else if (o == 8) dPart[p][2] = 1; else if (o == 9) dPart[p][3] = 1;
		} else if (L >= 0xC090 && L < 0xC190) {                // 03 01 10: Rhythm Setup, keys 24-87
			int k = (L - 0xC090) / 4, o = (L - 0xC090) % 4;
			g_rtemp[k][o] = x;
			if (o >= 1) dKey[k][o - 1] = 1;
		} else if (L >= 0x14000 && L < 0x14400) {              // 05 00 00: Patch Memory 1-128
			int p = (L - 0x14000) / 8, o = (L - 0x14000) % 8;
			g_patch[p][o] = x; g_patchSet[p] = 1;
		} else if (L >= 0x40000 && L < 0x40017) {              // 10 00 00: System area
			int o = L - 0x40000; g_sys[o] = x;
			if (o >= 1 && o <= 3) dRev = 1; else if (o >= 0x0D && o <= 0x15) dCh = 1; else if (o == 0x16) dVol = 1;
		} else if (L >= 0x1FC000) {                             // 7F 00 00: All Parameters Reset
			open_locked();
			return;
		}
		// 04 00 00 Timbre Temporary, 08 00 00 Timbre Memory (LA synthesis), 20 00 00 Display: no GS equivalent
	}
	if (dCh) {
		for (int p = 0; p < 9; p++) { int c = g_sys[0x0D + p]; g_partCh[p] = (signed char)(c <= 15 ? c : -1); }
		env_log("[mt32] channel assignment: parts %d %d %d %d %d %d %d %d, rhythm %d\n", g_partCh[0] + 1, g_partCh[1] + 1, g_partCh[2] + 1, g_partCh[3] + 1, g_partCh[4] + 1, g_partCh[5] + 1, g_partCh[6] + 1, g_partCh[7] + 1, g_partCh[8] + 1);
		if (g_opt.channels) setup();
	}
	if (dRev) apply_reverb();
	if (dVol) gs_dt1_1(0x40, 0x00, 0x04, (BYTE)scale(g_sys[0x16], 100, 127));
	for (int p = 0; p < 8; p++) if (dPart[p][0] || dPart[p][1] || dPart[p][2] || dPart[p][3]) apply_part(p, dPart[p][0], dPart[p][1], dPart[p][2], dPart[p][3]);
	for (int k = 0; k < 64; k++) if (dKey[k][0] || dKey[k][1] || dKey[k][2]) apply_rhythm_key(k, dKey[k][0], dKey[k][1], dKey[k][2]);
}
static void mt_sysex(const BYTE *d, DWORD n) {
	// F0 41 <dev> 16 12 a1 a2 a3 data... sum F7
	if (n < 10 || d[4] != 0x12 || d[n - 1] != 0xF7) return;
	int sum = 0; for (DWORD i = 5; i < n - 1; i++) sum += d[i];
	if (sum & 127) { env_log("[mt32] SysEx with a wrong checksum ignored\n"); return; }
	sysex_dt1(((DWORD)d[5] << 16) | ((DWORD)d[6] << 8) | d[7], d + 8, (int)(n - 10));
}

// ---------------- messages from applications ----------------
static void short_locked(DWORD m);
void mt32map_short_on(DWORD_PTR port, DWORD m) { LOCK(); g_sink = port; short_locked(m); UNLOCK(); }
void mt32map_short(DWORD m) { mt32map_short_on(0, m); }
static void short_locked(DWORD m) {
	BYTE st = (BYTE)m, ch = st & 15, hi = st & 0xF0;
	if (st >= 0xF0) { vsc_short(m); return; }
	if (!g_active) setup();
	if (g_opt.channels && part_of_ch(ch) < 0) return;              // not received by the MT-32
	int rhythm = is_rhythm_ch(ch);
	if (hi == 0xC0) {
		if (rhythm) return;                                         // keep the CM-64/32L drum set
		int pc = (m >> 8) & 127, p = part_of_ch(ch);
		if (g_opt.sysex && g_patchSet[pc]) {                       // the patch was rewritten: its timbre and settings
			if (g_patch[pc][0] < 2) tone(ch, g_patch[pc][0] * 64 + g_patch[pc][1]);
			apply_patch_params(ch, g_patch[pc], 0);
			if (p >= 0 && p < 8) memcpy(g_ptemp[p], g_patch[pc], 8);
			return;
		}
		tone(ch, pc);
		return;
	}
	if (hi == 0xB0) {
		BYTE c = (BYTE)(m >> 8), v = (BYTE)(m >> 16);
		if (c == 0 || c == 32) return;                              // bank select from MT-32 software: keep bank 127
		if (c == 120 && g_opt.ignoreASO) return;
		if (c == 10 && g_opt.pan) {
			if (rhythm) return;                                     // no effect on the MT-32 rhythm part
			m = (m & 0xFF00FFFF) | ((DWORD)(127 - v) << 16);        // inverted compared to GM
		}
	}
	vsc_short(m);
}
void mt32map_long_on(DWORD_PTR port, BYTE *d, DWORD n);
void mt32map_long(BYTE *d, DWORD n) { mt32map_long_on(0, d, n); }
void mt32map_long_on(DWORD_PTR port, BYTE *d, DWORD n) {
	LOCK();
	g_sink = port;
	if (n >= 4 && d[0] == 0xF0 && d[1] == 0x41 && d[3] == 0x16) {   // MT-32 native SysEx
		if (g_opt.sysex) { if (!g_active) setup(); mt_sysex(d, n); }
		UNLOCK();
		return;                                                    // not understood by GS (SC-55): dropped
	}
	if (!g_active) setup();
	vsc_long(d, n);
	// a GS reset or GM System On (for example at the start of a MIDI file) resets the map: set it up again
	if ((n >= 9 && d[0] == 0xF0 && d[1] == 0x41 && d[3] == 0x42 && d[5] == 0x40 && d[6] == 0x00 && d[7] == 0x7F) ||
	    (n >= 6 && d[0] == 0xF0 && d[1] == 0x7E && d[3] == 0x09)) { Sleep(60); setup(); }
	UNLOCK();
}
