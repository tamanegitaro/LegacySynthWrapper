/*
 * gdi_dpi.c - drag-frame correction for DPI-unaware programs (Legacy Synth Wrapper emulation layer)
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "env.h"

/* A DPI-unaware program is enlarged by Windows (DPI virtualisation), but a frame it draws directly on the
 * screen DC while a window is dragged uses unscaled coordinates and appears smaller and shifted.
 * Observed at the API level (relay trace) while dragging the panel: GetWindowDC(NULL), SelectClipRgn with
 * (old XOR new) frame region, GetClipBox, PatBlt(PATINVERT) - the same sequence as MFC's public
 * CDC::DrawDragRect. Every region edge is mapped with one monotonic integer function f(); a PatBlt on a tracked
 * DC with a clip region inverts the whole (already mapped) clip box, so drawing and erasing cancel exactly. */
typedef HRESULT (WINAPI *DWMGETATTR)(HWND, DWORD, PVOID, DWORD);
typedef struct { HDC dc; double sx, sy, ox, oy; int clip; } SDC;
static SDC g_sdc[8];
static int dpi_scale(double *sx, double *sy, double *ox, double *oy) {
	*sx = *sy = 1; *ox = *oy = 0;
	char e[32];
	if (GetEnvironmentVariableA("VSC3W_DPI_TEST", e, sizeof e)) { double s = 1, a = 0, b = 0; sscanf(e, "%lf,%lf,%lf", &s, &a, &b); *sx = *sy = s; *ox = a; *oy = b; return s != 1.0 || a || b; }
	static DWMGETATTR dga; static int tried;
	if (!tried) { tried = 1; HMODULE d = LoadLibraryA("dwmapi.dll"); if (d) dga = (DWMGETATTR)GetProcAddress(d, "DwmGetWindowAttribute"); }
	if (!dga) return 0;
	HWND w = GetCapture(); if (!w) w = GetActiveWindow(); if (!w) w = GetForegroundWindow(); if (!w) return 0;
	w = GetAncestor(w, GA_ROOT);
	DWORD pid = 0; GetWindowThreadProcessId(w, &pid); if (pid != GetCurrentProcessId()) return 0;
	RECT l, ph;
	if (!GetWindowRect(w, &l) || dga(w, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS: physical pixels */, &ph, sizeof ph)) return 0;
	if (l.right <= l.left || l.bottom <= l.top) return 0;
	double a = (double)(ph.right - ph.left) / (l.right - l.left), b = (double)(ph.bottom - ph.top) / (l.bottom - l.top);
	if (a < 1.02 && a > 0.98 && b < 1.02 && b > 0.98 && abs(ph.left - l.left) < 2 && abs(ph.top - l.top) < 2) return 0;
	*sx = a; *sy = b; *ox = ph.left - l.left * a; *oy = ph.top - l.top * b;
	return 1;
}
static LONG fx(const SDC *s, LONG v) { return (LONG)floor(v * s->sx + s->ox + 0.5); }
static LONG fy(const SDC *s, LONG v) { return (LONG)floor(v * s->sy + s->oy + 0.5); }
static SDC *find_sdc(HDC dc) { for (int i = 0; i < 8; i++) if (g_sdc[i].dc && g_sdc[i].dc == dc) return &g_sdc[i]; return 0; }
static HDC track_screen_dc(HWND h, HDC dc) {
	if (!dc || (h && h != GetDesktopWindow())) return dc;
	SDC t = {0};
	if (!dpi_scale(&t.sx, &t.sy, &t.ox, &t.oy)) return dc;
	for (int i = 0; i < 8; i++) if (!g_sdc[i].dc) {
		t.dc = dc; g_sdc[i] = t;
		static int logged; if (!logged++) env_log("[dpi] high-DPI drag frame: scale %.3f x %.3f offset %.1f,%.1f\n", t.sx, t.sy, t.ox, t.oy);
		break;
	}
	return dc;
}
static HDC WINAPI hk_GetWindowDC(HWND h) { return track_screen_dc(h, GetWindowDC(h)); }
static int WINAPI hk_ReleaseDC(HWND h, HDC dc) {
	SDC *s = find_sdc(dc);
	if (s) s->dc = 0;
	return ReleaseDC(h, dc);
}
static int WINAPI hk_SelectClipRgn(HDC dc, HRGN rgn) {
	SDC *s = find_sdc(dc);
	if (!s) return SelectClipRgn(dc, rgn);
	if (!rgn) { s->clip = 0; return SelectClipRgn(dc, 0); }
	DWORD n = GetRegionData(rgn, 0, 0);
	RGNDATA *rd = n ? HeapAlloc(GetProcessHeap(), 0, n) : 0;
	int r = ERROR;
	if (rd && GetRegionData(rgn, n, rd)) {
		RECT *rc = (RECT *)rd->Buffer, bb = {0};
		DWORD k = 0;
		for (DWORD i = 0; i < rd->rdh.nCount; i++) {
			RECT m = { fx(s, rc[i].left), fy(s, rc[i].top), fx(s, rc[i].right), fy(s, rc[i].bottom) };
			if (m.left >= m.right || m.top >= m.bottom) continue;
			if (!k) bb = m; else UnionRect(&bb, &bb, &m);
			rc[k++] = m;
		}
		rd->rdh.nCount = k; rd->rdh.nRgnSize = k * sizeof(RECT); rd->rdh.rcBound = bb;
		HRGN t = ExtCreateRegion(0, sizeof(RGNDATAHEADER) + k * sizeof(RECT), rd);
		if (!t) t = CreateRectRgn(0, 0, 0, 0);
		r = SelectClipRgn(dc, t); DeleteObject(t);
		s->clip = 1;
	} else r = SelectClipRgn(dc, rgn);
	if (rd) HeapFree(GetProcessHeap(), 0, rd);
	return r;
}
static BOOL WINAPI hk_PatBlt(HDC dc, int x, int y, int w, int h, DWORD rop) {
	SDC *s = find_sdc(dc);
	if (!s) return PatBlt(dc, x, y, w, h, rop);
	if (s->clip) {   // MFC passes GetClipBox(); the region is already mapped, so cover all of it
		RECT c;
		if (GetClipBox(dc, &c) == NULLREGION) return TRUE;
		return PatBlt(dc, c.left, c.top, c.right - c.left, c.bottom - c.top, rop);
	}
	LONG l = fx(s, x), t = fy(s, y), r = fx(s, x + w), b = fy(s, y + h);
	return PatBlt(dc, l, t, r - l, b - t, rop);
}


void env_dpi_shim_install(void) {
	env_override("user32", "GetWindowDC", hk_GetWindowDC);
	env_override("user32", "ReleaseDC", hk_ReleaseDC);
	env_override("gdi32", "SelectClipRgn", hk_SelectClipRgn);
	env_override("gdi32", "PatBlt", hk_PatBlt);
}
