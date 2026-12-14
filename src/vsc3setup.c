// vsc3setup.c - installer helper for Legacy Synth Wrapper (32-bit). Called by the NSIS installer.
//   vsc3setup extract "<VSC3 CD folder>" "<VSC323U.exe or empty>" "<dest engine dir>"
//   vsc3setup register "<install dir>"
//   vsc3setup unregister
//   vsc3setup stop
// Exit code 0 = success. Messages go to stdout (shown in the installer log) in the system ANSI code page.
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <wincrypt.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include "libunshield.h"
#include "ipc.h"

#define DRIVER_DLL L"lsynwrap.dll"
static WCHAR g_tmp[MAX_PATH];

static void say(const WCHAR *fmt, ...) {
	WCHAR w[2048]; va_list a; va_start(a, fmt); _vsnwprintf(w, 2047, fmt, a); va_end(a); w[2047] = 0;
	char m[4096]; int n = WideCharToMultiByte(CP_ACP, 0, w, -1, m, sizeof m - 2, 0, 0);
	if (n > 0) { m[n - 1] = '\r'; m[n] = '\n'; DWORD wr; WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), m, n + 1, &wr, 0); }
}
static int fail_box(const WCHAR *msg) { say(L"エラー: %ls", msg); MessageBoxW(0, msg, L"Legacy Synth Wrapper セットアップ", MB_ICONERROR | MB_SETFOREGROUND); return 1; }

// ---------- MD5 ----------
static int md5_file(const WCHAR *path, char out[33]) {
	HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
	if (f == INVALID_HANDLE_VALUE) return 0;
	HCRYPTPROV prov; HCRYPTHASH h; BYTE buf[65536], dig[16]; DWORD rd, dl = 16;
	CryptAcquireContextW(&prov, 0, 0, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT);
	CryptCreateHash(prov, CALG_MD5, 0, 0, &h);
	while (ReadFile(f, buf, sizeof buf, &rd, 0) && rd) CryptHashData(h, buf, rd, 0);
	CryptGetHashParam(h, HP_HASHVAL, dig, &dl, 0);
	CryptDestroyHash(h); CryptReleaseContext(prov, 0); CloseHandle(f);
	for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", dig[i]);
	return 1;
}
typedef struct { const char *name, *md5, *desc; } KNOWN;
static const KNOWN known[] = {
	{"vsc.sys", "f7035815c23df5dad8a686c1cda20f3e", "VSC 3.23 (NT)"},
	{"vscapi.dll", "eb2f1cd6c50b6f9f7048f556fd367e9d", "VSC 3.23 (NT)"},
	{"vsc.sys", "824c3cb77f9a8e9818dca7c2a6aef39d", "VSC 3.2 (NT)"},
	{"vscapi.dll", "b7271796589da615c91d22929fdfe6ad", "VSC 3.2 (NT)"},
	{"vsc88pro.dat", "e49e69015be1a68e595323ec667c46f3", "SC-88Pro wave set"},
	{"vsc88.dat", "10a892a8f481f25b7da47798882273f2", "SC-88 wave set"},
	{"vsc55.dat", "df7a9489e36cbb72a30be3b2b2eabcf4", "SC-55 wave set"},
	{0, 0, 0}};
static const char *identify(const char *name, const char *md5) {
	for (int i = 0; known[i].name; i++) if (!_stricmp(known[i].name, name) && !strcmp(known[i].md5, md5)) return known[i].desc;
	return 0;
}

// ---------- unshield helpers ----------
static int unshield_get(const char *cabPath, const char *want, const char *wantDir, const char *dest) {
	Unshield *u = unshield_open(cabPath);
	if (!u) return 0;
	int got = 0, n = unshield_file_count(u);
	for (int i = 0; i < n && !got; i++) {
		if (!unshield_file_is_valid(u, i)) continue;
		const char *fn = unshield_file_name(u, i);
		if (!fn || _stricmp(fn, want)) continue;
		if (wantDir) { const char *d = unshield_directory_name(u, unshield_file_directory(u, i)); if (!d || !StrStrIA(d, wantDir)) continue; }
		if (unshield_file_save(u, i, dest)) got = 1;
	}
	unshield_close(u);
	return got;
}

// extract every file of a file group (e.g. "Panel") into dest
static int unshield_group(const char *cabPath, const char *group, const WCHAR *destDir) {
	Unshield *u = unshield_open(cabPath);
	if (!u) return 0;
	int n = 0;
	UnshieldFileGroup *g = unshield_file_group_find(u, group);
	if (g) {
		SHCreateDirectoryExW(0, destDir, 0);
		for (int i = g->first_file; i <= g->last_file; i++) {
			if (!unshield_file_is_valid(u, i)) continue;
			const char *fn = unshield_file_name(u, i); if (!fn) continue;
			WCHAR wfn[MAX_PATH], wp[MAX_PATH]; char ap[MAX_PATH];
			MultiByteToWideChar(CP_ACP, 0, fn, -1, wfn, MAX_PATH);
			_snwprintf(wp, MAX_PATH, L"%ls\\%ls", destDir, wfn);
			WideCharToMultiByte(CP_ACP, 0, wp, -1, ap, MAX_PATH, 0, 0);
			if (unshield_file_save(u, i, ap)) n++;
		}
	}
	unshield_close(u);
	return n;
}

// copy every *.cab / *.hdr of dir src to the temp dir (ASCII path), so unshield can open them regardless of the CD path
static int stage_cabs(const WCHAR *src, const WCHAR *sub) {
	WCHAR pat[MAX_PATH], d[MAX_PATH]; int n = 0;
	_snwprintf(d, MAX_PATH, L"%ls\\%ls", g_tmp, sub); CreateDirectoryW(d, 0);
	const WCHAR *exts[] = {L"*.cab", L"*.hdr"};
	for (int e = 0; e < 2; e++) {
		_snwprintf(pat, MAX_PATH, L"%ls\\%ls", src, exts[e]);
		WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
		if (h == INVALID_HANDLE_VALUE) continue;
		do {
			WCHAR from[MAX_PATH], to[MAX_PATH], low[MAX_PATH];
			wcscpy(low, fd.cFileName); CharLowerW(low);
			_snwprintf(from, MAX_PATH, L"%ls\\%ls", src, fd.cFileName); _snwprintf(to, MAX_PATH, L"%ls\\%ls", d, low);
			if (CopyFileW(from, to, FALSE)) { SetFileAttributesW(to, FILE_ATTRIBUTE_NORMAL); n++; }
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	return n;
}

// look for a folder containing data1.cab + data1.hdr + _user1.cab under root (depth <= 3)
static int find_vsc_folder(const WCHAR *root, int depth, WCHAR *out) {
	WCHAR p[MAX_PATH];
	_snwprintf(p, MAX_PATH, L"%ls\\data1.hdr", root);
	if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
		_snwprintf(p, MAX_PATH, L"%ls\\data1.cab", root);
		if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
			// confirm it is VSC: SETUP.INI mentions Virtual Sound Canvas, or try later during extraction
			wcscpy(out, root); return 1;
		}
	}
	if (depth >= 3) return 0;
	WCHAR pat[MAX_PATH]; _snwprintf(pat, MAX_PATH, L"%ls\\*", root);
	WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE) return 0;
	int found = 0;
	// prefer a folder named VSC*
	for (int pass = 0; pass < 2 && !found; pass++) {
		FindClose(h); h = FindFirstFileW(pat, &fd); if (h == INVALID_HANDLE_VALUE) return 0;
		do {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
			int isVsc = !_wcsnicmp(fd.cFileName, L"VSC", 3);
			if ((pass == 0) != isVsc) continue;
			WCHAR sub[MAX_PATH]; _snwprintf(sub, MAX_PATH, L"%ls\\%ls", root, fd.cFileName);
			if (find_vsc_folder(sub, depth + 1, out)) { found = 1; break; }
		} while (FindNextFileW(h, &fd));
	}
	FindClose(h);
	return found;
}

// ---------- VSC323U.exe: embedded Microsoft CAB (MSZIP), extracted with zlib ----------
#include <zlib.h>
static int cab_extract_mem(const BYTE *c, DWORD csz, const WCHAR *outDir) {
	if (csz < 36 || memcmp(c, "MSCF", 4)) return 0;
	DWORD coffFiles = *(DWORD *)(c + 16);
	WORD cFolders = *(WORD *)(c + 26), cFiles = *(WORD *)(c + 28), flags = *(WORD *)(c + 30);
	DWORD p = 36; BYTE cbCFFolder = 0, cbCFData = 0;
	if (flags & 4) { WORD cbHdr = *(WORD *)(c + 36); cbCFFolder = c[38]; cbCFData = c[39]; p = 40 + cbHdr; }
	if (flags & 3) return 0;   // multi-cabinet sets not supported (not needed here)
	CreateDirectoryW(outDir, 0);
	int ok = 1;
	for (int fo = 0; fo < cFolders && ok; fo++) {
		const BYTE *fh = c + p + fo * (8 + cbCFFolder);
		DWORD coffData = *(DWORD *)fh; WORD cData = *(WORD *)(fh + 4), comp = *(WORD *)(fh + 6);
		if ((comp & 0xF) > 1) return 0;     // only none / MSZIP
		// decompress the whole folder into memory
		DWORD cap = 1 << 20, len = 0; BYTE *out = HeapAlloc(GetProcessHeap(), 0, cap);
		DWORD q = coffData;
		for (int k = 0; k < cData; k++) {
			WORD cbData = *(WORD *)(c + q + 4), cbUnc = *(WORD *)(c + q + 6);
			const BYTE *d = c + q + 8 + cbCFData;
			if (len + cbUnc + 32768 > cap) { cap = (len + cbUnc + 32768) * 2; out = HeapReAlloc(GetProcessHeap(), 0, out, cap); }
			if ((comp & 0xF) == 0) memcpy(out + len, d, cbUnc);
			else {
				if (d[0] != 'C' || d[1] != 'K') { ok = 0; break; }
				z_stream z; memset(&z, 0, sizeof z);
				inflateInit2(&z, -15);
				if (len) { DWORD dl = len > 32768 ? 32768 : len; inflateSetDictionary(&z, out + len - dl, dl); }
				z.next_in = (Bytef *)d + 2; z.avail_in = cbData - 2; z.next_out = out + len; z.avail_out = cbUnc;
				int r = inflate(&z, Z_FINISH); inflateEnd(&z);
				if (r != Z_STREAM_END && z.avail_out) { say(L"cab: block %d inflate r=%d left=%u", k, r, z.avail_out); ok = 0; break; }
			}
			len += cbUnc; q += 8 + cbCFData + cbData;
		}
		// write the files belonging to this folder
		DWORD f = coffFiles;
		for (int i = 0; i < cFiles && ok; i++) {
			DWORD fsz = *(DWORD *)(c + f), foff = *(DWORD *)(c + f + 4); WORD ifo = *(WORD *)(c + f + 8);
			const char *nm = (const char *)(c + f + 16);
			if (ifo == fo && foff + fsz <= len) {
				WCHAR wn[MAX_PATH], path[MAX_PATH]; MultiByteToWideChar(CP_ACP, 0, nm, -1, wn, MAX_PATH); CharLowerW(wn);
				WCHAR *rel = wn; while (*rel == L'\\' || *rel == L'/') rel++;
				_snwprintf(path, MAX_PATH, L"%ls\\%ls", outDir, rel);
				WCHAR parent[MAX_PATH]; wcscpy(parent, path); WCHAR *sl = wcsrchr(parent, L'\\'); if (sl) { *sl = 0; SHCreateDirectoryExW(0, parent, 0); }
				HANDLE o = CreateFileW(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
				if (o == INVALID_HANDLE_VALUE) { say(L"cab: cannot write %ls", path); ok = 0; } else { DWORD wr; WriteFile(o, out + foff, fsz, &wr, 0); CloseHandle(o); }
			}
			f += 16 + (DWORD)strlen(nm) + 1;
		}
		HeapFree(GetProcessHeap(), 0, out);
	}
	return ok;
}
static int extract_update(const WCHAR *exe, const WCHAR *outDir) {
	HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
	if (f == INVALID_HANDLE_VALUE) return 0;
	DWORD sz = GetFileSize(f, 0), rd; BYTE *b = HeapAlloc(GetProcessHeap(), 0, sz);
	ReadFile(f, b, sz, &rd, 0); CloseHandle(f);
	int ok = 0;
	for (DWORD i = 0; i + 36 < sz && !ok; i++) {
		if (b[i] != 'M' || memcmp(b + i, "MSCF\0\0\0\0", 8)) continue;
		DWORD cb = *(DWORD *)(b + i + 8);
		if (cb < 64 || i + cb > sz || b[i + 24] != 3 || b[i + 25] != 1) continue;   // CAB version 1.3
		ok = cab_extract_mem(b + i, cb, outDir);
	}
	HeapFree(GetProcessHeap(), 0, b);
	return ok;
}

static void w2a(const WCHAR *w, char *a) { WideCharToMultiByte(CP_ACP, 0, w, -1, a, MAX_PATH, 0, 0); }

static int cmd_extract(const WCHAR *cd, const WCHAR *upd, const WCHAR *dest) {
	unshield_set_log_level(UNSHIELD_LOG_LEVEL_LOWEST);
	GetTempPathW(MAX_PATH, g_tmp);
	WCHAR t[MAX_PATH]; _snwprintf(t, MAX_PATH, L"%lsvsc3w_%lu", g_tmp, GetCurrentProcessId()); wcscpy(g_tmp, t);
	CreateDirectoryW(g_tmp, 0);
	SHCreateDirectoryExW(0, dest, 0);
	WCHAR src[MAX_PATH];
	if (!find_vsc_folder(cd, 0, src))
		return fail_box(L"指定したフォルダに Virtual Sound Canvas 3 のセットアップ（data1.cab / data1.hdr）が見つかりませんでした。\nVSC3 の CD-ROM（または、その中の VSC3 フォルダ）を指定してください。");
	say(L"VSC3 のセットアップを検出: %ls", src);
	stage_cabs(src, L"cd");
	char a_cd[MAX_PATH], a_dest[MAX_PATH], tmpa[MAX_PATH];
	WCHAR w[MAX_PATH]; _snwprintf(w, MAX_PATH, L"%ls\\cd\\data1.cab", g_tmp); w2a(w, a_cd);
	const char *dats[] = {"vsc88pro.dat", "vsc88.dat", "vsc55.dat"};
	for (int i = 0; i < 3; i++) {
		WCHAR wd[MAX_PATH]; _snwprintf(wd, MAX_PATH, L"%ls\\%hs", dest, dats[i]); w2a(wd, a_dest);
		if (!unshield_get(a_cd, dats[i], 0, a_dest)) {
			WCHAR m[512]; _snwprintf(m, 511, L"CD から波形データ %hs を取り出せませんでした。\nVSC3 の CD か確認してください。", dats[i]);
			return fail_box(m);
		}
		char md5[33]; md5_file(wd, md5); const char *id = identify(dats[i], md5);
		say(L"  %hs ... OK %hs", dats[i], id ? id : "(未知のハッシュ: 動作未確認)");
	}
	// engine: from the updater if given, otherwise from the CD (3.2)
	int fromUpd = 0;
	if (upd && *upd) {
		WCHAR ud[MAX_PATH]; _snwprintf(ud, MAX_PATH, L"%ls\\upd", g_tmp);
		if (!extract_update(upd, ud)) return fail_box(L"アップデータ（VSC323U.exe）を展開できませんでした。ファイルを確認してください。");
		_snwprintf(w, MAX_PATH, L"%ls\\upd\\_user1.cab", g_tmp); w2a(w, tmpa);
		fromUpd = 1;
		const char *eng[] = {"vsc.sys", "vscapi.dll"};
		for (int i = 0; i < 2; i++) {
			WCHAR wd[MAX_PATH]; _snwprintf(wd, MAX_PATH, L"%ls\\%hs", dest, eng[i]); w2a(wd, a_dest);
			if (!unshield_get(tmpa, eng[i], 0, a_dest)) return fail_box(L"アップデータから NT 版ドライバを取り出せませんでした。");
		}
		say(L"アップデータ（VSC323U.exe）から VSC 3.23 エンジンを取り出しました");
	}
	if (!fromUpd) {
		_snwprintf(w, MAX_PATH, L"%ls\\cd\\_user1.cab", g_tmp); w2a(w, tmpa);
		const char *eng[] = {"vsc.sys", "vscapi.dll"};
		for (int i = 0; i < 2; i++) {
			WCHAR wd[MAX_PATH]; _snwprintf(wd, MAX_PATH, L"%ls\\%hs", dest, eng[i]); w2a(wd, a_dest);
			if (!unshield_get(tmpa, eng[i], 0, a_dest)) return fail_box(L"CD から NT 版ドライバ（vsc.sys / vscapi.dll）を取り出せませんでした。");
		}
		say(L"CD から VSC 3.2 エンジンを取り出しました（アップデータ VSC323U.exe の指定を推奨）");
	}
	// VSC panel (SC-88Pro style GUI) + Japanese help: from the updater if given (newer), otherwise from the CD
	{
		WCHAR base[MAX_PATH], pd[MAX_PATH], hd[MAX_PATH]; wcscpy(base, dest); WCHAR *sl = wcsrchr(base, L'\\'); if (sl) *sl = 0;
		_snwprintf(pd, MAX_PATH, L"%ls\\panel", base); _snwprintf(hd, MAX_PATH, L"%ls\\panel\\help", base);
		char cab[MAX_PATH]; WCHAR wc[MAX_PATH];
		_snwprintf(wc, MAX_PATH, fromUpd ? L"%ls\\upd\\data1.cab" : L"%ls\\cd\\data1.cab", g_tmp); w2a(wc, cab);
		int np = unshield_group(cab, "Panel", pd);
		if (np == 0 && fromUpd) { _snwprintf(wc, MAX_PATH, L"%ls\\cd\\data1.cab", g_tmp); w2a(wc, cab); np = unshield_group(cab, "Panel", pd); }
		int nh = unshield_group(cab, "HTML Help Japanese", hd);
		np += unshield_group(cab, "Control Panel", pd);   // vsc32cnf.cpl: settings opened by the panel's SETUP button
		if (np) say(L"VSC パネルを取り出しました（%d ファイル、ヘルプ %d ファイル）", np, nh);
		else say(L"VSC パネルは見つかりませんでした（シンセとしての動作には影響ありません）");
		// VSC's start-up program (Roland's installer registers it to run at log-on); the host runs it in the layer
		WCHAR hw[MAX_PATH]; char ha[MAX_PATH]; _snwprintf(hw, MAX_PATH, L"%ls\\vsc32cnf.exe", dest); w2a(hw, ha);
		int okh = unshield_get(cab, "Vsc32Cnf.exe", 0, ha);
		if (!okh && fromUpd) { _snwprintf(wc, MAX_PATH, L"%ls\\cd\\data1.cab", g_tmp); w2a(wc, cab); okh = unshield_get(cab, "Vsc32Cnf.exe", 0, ha); }
		if (!okh) return fail_box(L"CD から VSC の常駐プログラム（Vsc32Cnf.exe）を取り出せませんでした。");
		say(L"VSC の常駐プログラム（Vsc32Cnf.exe）を取り出しました");
	}
	const WCHAR *engw[] = {L"vsc.sys", L"vscapi.dll"};
	for (int i = 0; i < 2; i++) {
		WCHAR wd[MAX_PATH]; char md5[33], na[32]; _snwprintf(wd, MAX_PATH, L"%ls\\%ls", dest, engw[i]); md5_file(wd, md5); w2a(engw[i], na);
		const char *id = identify(na, md5);
		say(L"  %ls ... %hs", engw[i], id ? id : "(未知のバージョン: 動作未確認)");
	}
	// cleanup temp
	SHFILEOPSTRUCTW op = {0}; WCHAR dz[MAX_PATH + 2] = {0}; wcscpy(dz, g_tmp);
	op.wFunc = FO_DELETE; op.pFrom = dz; op.fFlags = FOF_NO_UI; SHFileOperationW(&op);
	say(L"取り出し完了");
	return 0;
}

// ---------- registry ----------
static LONG set_sz(HKEY root, REGSAM view, const WCHAR *key, const WCHAR *name, const WCHAR *val) {
	HKEY k; LONG r = RegCreateKeyExW(root, key, 0, 0, 0, KEY_SET_VALUE | view, 0, &k, 0);
	if (r) return r;
	r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)val, (DWORD)(wcslen(val) + 1) * 2);
	RegCloseKey(k); return r;
}
static const WCHAR *D32 = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Drivers32";
// Windows loads MIDI drivers only from the Drivers32 values midi, midi1 ... midi9 (a value named midi10 or higher is
// never read), and midi / midi1 belong to Windows (wdmaud.drv / wdmaud2.drv). So midi2 ... midi9 are the slots.
// A slot whose driver file no longer exists (left behind by an uninstalled product) cannot be loaded by Windows;
// such a slot is reused.
static int is_wow64(void);
static int driver_file_exists(REGSAM view, const WCHAR *v) {
	WCHAR e[MAX_PATH], p[MAX_PATH], win[MAX_PATH];
	ExpandEnvironmentStringsW(v, e, MAX_PATH);
	if (wcschr(e, L'\\') || wcschr(e, L':')) return GetFileAttributesW(e) != INVALID_FILE_ATTRIBUTES;
	GetWindowsDirectoryW(win, MAX_PATH);
	// the system folder of the view: 64-bit drivers in System32 (Sysnative from this 32-bit program), 32-bit ones in SysWOW64
	const WCHAR *sys = (view & KEY_WOW64_64KEY) ? (is_wow64() ? L"Sysnative" : L"System32") : (is_wow64() ? L"SysWOW64" : L"System32");
	_snwprintf(p, MAX_PATH, L"%ls\\%ls\\%ls", win, sys, e); if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) return 1;
	_snwprintf(p, MAX_PATH, L"%ls\\%ls", win, e); if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) return 1;
	return 0;
}
static WCHAR g_slotReport[4096];   // what occupies midi ... midi9, for the error message
// ---------- slot choice (no empty slot): the user picks one whose driver file is gone, or none ----------
typedef struct { const WCHAR *tag, *table; WCHAR (*items)[MAX_PATH + 16]; int n, choice, done; HWND list, ok; } PICK;
static LRESULT CALLBACK pick_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
	PICK *pk = (PICK *)GetWindowLongPtrW(h, GWLP_USERDATA);
	switch (m) {
	case WM_COMMAND:
		if (LOWORD(w) == 10 && HIWORD(w) == LBN_SELCHANGE) EnableWindow(pk->ok, SendMessageW(pk->list, LB_GETCURSEL, 0, 0) >= 0);
		if (LOWORD(w) == IDOK) { pk->choice = (int)SendMessageW(pk->list, LB_GETCURSEL, 0, 0); if (pk->choice >= 0) pk->done = 1; }
		if (LOWORD(w) == IDCANCEL) { pk->choice = -1; pk->done = 1; }
		return 0;
	case WM_CLOSE: pk->choice = -1; pk->done = 1; return 0;
	}
	return DefWindowProcW(h, m, w, l);
}
static int pick_slot(PICK *pk) {
	HINSTANCE hi = GetModuleHandleW(0);
	WNDCLASSW wc = {0}; wc.lpfnWndProc = pick_proc; wc.hInstance = hi; wc.hCursor = LoadCursor(0, IDC_ARROW);
	wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.lpszClassName = L"LSWSlotPick"; RegisterClassW(&wc);
	NONCLIENTMETRICSW nm = { sizeof nm }; SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
	HFONT f = CreateFontIndirectW(&nm.lfMessageFont);
	HDC dc = GetDC(0); int dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(0, dc);
#define S(x) MulDiv(x, dpi, 96)
	int W = S(560), H = S(560);
	WCHAR title[128]; _snwprintf(title, 128, L"Legacy Synth Wrapper セットアップ - MIDI ドライバ枠の選択（%ls）", pk->tag);
	HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, wc.lpszClassName, title, WS_CAPTION | WS_SYSMENU,
		(GetSystemMetrics(SM_CXSCREEN) - W) / 2, (GetSystemMetrics(SM_CYSCREEN) - H) / 2, W, H, 0, 0, hi, 0);
	SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)pk);
	RECT rc; GetClientRect(h, &rc); int cw = rc.right, ch = rc.bottom, m = S(14);
	HWND t = CreateWindowW(L"STATIC", pk->table, WS_CHILD | WS_VISIBLE, m, m, cw - 2 * m, ch - S(200), h, 0, hi, 0);
	HWND lb = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", 0, WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | WS_TABSTOP, m, ch - S(180), cw - 2 * m, S(110), h, (HMENU)10, hi, 0);
	HWND ok = CreateWindowW(L"BUTTON", L"選んだ枠を使う", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_DISABLED | BS_DEFPUSHBUTTON, cw - m - S(300), ch - S(54), S(150), S(32), h, (HMENU)IDOK, hi, 0);
	HWND no = CreateWindowW(L"BUTTON", L"登録しない", WS_CHILD | WS_VISIBLE | WS_TABSTOP, cw - m - S(140), ch - S(54), S(140), S(32), h, (HMENU)IDCANCEL, hi, 0);
	HWND ctl[] = { t, lb, ok, no }; for (int i = 0; i < 4; i++) SendMessageW(ctl[i], WM_SETFONT, (WPARAM)f, TRUE);
	for (int i = 0; i < pk->n; i++) SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)pk->items[i]);
	pk->list = lb; pk->ok = ok; pk->done = 0; pk->choice = -1;
	ShowWindow(h, SW_SHOWNORMAL); ShowWindow(h, SW_SHOW); SetForegroundWindow(h);   // twice: the installer starts this program hidden
	MSG msg;
	while (!pk->done && GetMessageW(&msg, 0, 0, 0) > 0) { if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); } }
	DestroyWindow(h); DeleteObject(f);
#undef S
	return pk->choice;
}

static int g_failNoChoice;   // a view could not be registered and there was nothing the user could choose
static int register_driver(REGSAM view, const WCHAR *tag) {
	HKEY k; if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, D32, 0, KEY_READ | KEY_SET_VALUE | view, &k)) { say(L"Drivers32 (%ls) を開けません", tag); return 0; }
	WCHAR chosen[16] = {0}, val[MAX_PATH], prev[MAX_PATH] = {0}; DWORD sz;
	for (int i = 1; i <= 9 && !chosen[0]; i++) {   // already registered?
		WCHAR n[8]; _snwprintf(n, 8, L"midi%d", i); sz = sizeof val;
		if (!RegQueryValueExW(k, n, 0, 0, (BYTE *)val, &sz) && !_wcsicmp(val, DRIVER_DLL)) wcscpy(chosen, n);
	}
	for (int i = 2; i <= 9 && !chosen[0]; i++) {   // an empty slot (midi / midi1 belong to Windows: wdmaud.drv / wdmaud2.drv)
		WCHAR n[8]; _snwprintf(n, 8, L"midi%d", i); sz = sizeof val;
		LONG r = RegQueryValueExW(k, n, 0, 0, (BYTE *)val, &sz);
		if (r == ERROR_FILE_NOT_FOUND || (!r && (sz <= 2 || !val[0]))) {
			if (!RegSetValueExW(k, n, 0, REG_SZ, (const BYTE *)DRIVER_DLL, (DWORD)(wcslen(DRIVER_DLL) + 1) * 2)) wcscpy(chosen, n);
		}
	}
	if (!chosen[0]) {   // no empty slot: the user may pick one whose driver file is gone (never chosen without asking)
		static WCHAR items[8][MAX_PATH + 16], table[3000]; int slot[8], n = 0;
		_snwprintf(table, 3000, L"Windows が読み込む MIDI ドライバの登録枠（midi〜midi9 の 10 個。midi と midi1 は Windows 用）に"
			L"空きがありません。いまの登録は次のとおりです（%ls）:\n\n", tag);
		for (int i = 0; i <= 9; i++) {
			WCHAR nm[8]; if (i) _snwprintf(nm, 8, L"midi%d", i); else wcscpy(nm, L"midi");
			sz = sizeof val; int ex = 1;
			if (RegQueryValueExW(k, nm, 0, 0, (BYTE *)val, &sz)) wcscpy(val, L"（空き）"); else ex = driver_file_exists(view, val);
			size_t L = wcslen(table); _snwprintf(table + L, 3000 - L, L"    %ls = %ls%ls\n", nm, val, ex ? L"" : L"（ファイルなし）");
			if (i >= 2 && !ex) { _snwprintf(items[n], MAX_PATH + 16, L"%ls（いまの登録: %ls ― ファイルなし）", nm, val); slot[n++] = i; }
		}
		size_t L;
		if (!n) {   // nothing to choose: reported after all views (cmd_register)
			WCHAR *p = wcsstr(table, L":\n\n");
			L = wcslen(g_slotReport); _snwprintf(g_slotReport + L, 4096 - L, L"\n［%ls］\n%ls", tag, p ? p + 3 : table);
			g_failNoChoice = 1;
		} else {
			L = wcslen(table);
			_snwprintf(table + L, 3000 - L, L"\n「ファイルなし」の枠は、ドライバのファイルが見つからないため、Windows が読み込めない登録です"
				L"（アンインストール済みのソフトの残りなど）。\n下の一覧から選ぶと、その枠を Legacy Synth Wrapper に使います。"
				L"元の登録は、Legacy Synth Wrapper をアンインストールしたときに元に戻します。\n"
				L"選ばない場合も、インストールは続けます（VSC パネル内蔵の MIDI プレイヤーとしては使えます）。");
			PICK pk = { tag, table, items, n };
			int c = pick_slot(&pk);
			if (c >= 0) {
				WCHAR nm[8]; _snwprintf(nm, 8, L"midi%d", slot[c]); sz = sizeof prev;
				if (RegQueryValueExW(k, nm, 0, 0, (BYTE *)prev, &sz)) prev[0] = 0;
				if (!RegSetValueExW(k, nm, 0, REG_SZ, (const BYTE *)DRIVER_DLL, (DWORD)(wcslen(DRIVER_DLL) + 1) * 2)) {
					wcscpy(chosen, nm); say(L"%ls（いままで %ls）を使います（ユーザーが選択）", nm, prev);
				}
			} else { say(L"%ls: MIDI ドライバ枠を選ばなかったため、登録しません", tag); }
		}
	}
	RegCloseKey(k);
	if (!chosen[0]) {
		HKEY o; if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, VSCW_REGKEY, 0, KEY_SET_VALUE | view, &o)) { RegDeleteValueW(o, L"Drivers32Name"); RegDeleteValueW(o, L"Drivers32Previous"); RegCloseKey(o); }
		say(L"Drivers32 (%ls) に MIDI ドライバを登録していません（midi2〜midi9 に空きなし）", tag); return 0;
	}
	set_sz(HKEY_LOCAL_MACHINE, view, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Drivers.desc", DRIVER_DLL, L"Legacy Synth Wrapper");
	set_sz(HKEY_LOCAL_MACHINE, view, VSCW_REGKEY, L"Drivers32Name", chosen);
	if (prev[0]) set_sz(HKEY_LOCAL_MACHINE, view, VSCW_REGKEY, L"Drivers32Previous", prev);   // put back at uninstall
	say(L"MIDI ドライバを登録しました（%ls: %ls）", tag, chosen);
	return 1;
}
static void unregister_driver(REGSAM view) {
	WCHAR name[16], prev[MAX_PATH] = {0}; DWORD sz = sizeof name;
	HKEY k;
	if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, VSCW_REGKEY, 0, KEY_READ | view, &k)) {
		if (RegQueryValueExW(k, L"Drivers32Name", 0, 0, (BYTE *)name, &sz)) name[0] = 0;
		sz = sizeof prev; if (RegQueryValueExW(k, L"Drivers32Previous", 0, 0, (BYTE *)prev, &sz)) prev[0] = 0;
		RegCloseKey(k);
	} else name[0] = 0;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, D32, 0, KEY_READ | KEY_SET_VALUE | view, &k)) return;
	for (int i = 1; i <= 9; i++) {   // remove every entry pointing to our dll (only ours)
		WCHAR n[8], val[MAX_PATH]; _snwprintf(n, 8, L"midi%d", i); sz = sizeof val;
		if (!RegQueryValueExW(k, n, 0, 0, (BYTE *)val, &sz) && !_wcsicmp(val, DRIVER_DLL)) {
			if (prev[0] && !_wcsicmp(n, name)) RegSetValueExW(k, n, 0, REG_SZ, (const BYTE *)prev, (DWORD)(wcslen(prev) + 1) * 2);   // the entry we replaced
			else RegDeleteValueW(k, n);
		}
	}
	RegCloseKey(k);
	if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Drivers.desc", 0, KEY_SET_VALUE | view, &k)) { RegDeleteValueW(k, DRIVER_DLL); RegCloseKey(k); }
	RegDeleteKeyExW(HKEY_LOCAL_MACHINE, VSCW_REGKEY, view, 0);
}
static int is_wow64(void) { BOOL w = FALSE; IsWow64Process(GetCurrentProcess(), &w); return w; }

static int cmd_register(const WCHAR *dir) {
	WCHAR eng[MAX_PATH], p[MAX_PATH];
	_snwprintf(eng, MAX_PATH, L"%ls\\engine", dir);
	// VSC settings: WaveFileName0..2 are the values vscapi.dll reads (seen in the relay trace); ExecutePath,
	// ExecuteTitle, HelpIndex and Version are what Roland's installer writes (seen after running it). 32-bit view.
	const WCHAR *k = L"SOFTWARE\\Roland\\VSC Driver";
	const WCHAR *dats[] = {L"vsc88pro.dat", L"vsc88.dat", L"vsc55.dat"};
	for (int i = 0; i < 3; i++) { WCHAR n[20]; _snwprintf(n, 20, L"WaveFileName%d", i); _snwprintf(p, MAX_PATH, L"%ls\\%ls", eng, dats[i]); set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, k, n, p); }
	set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, k, L"Version", L"3.2.3.0");
	_snwprintf(p, MAX_PATH, L"%ls\\panel\\Vsc88.exe", dir); set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, k, L"ExecutePath", p);
	set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, k, L"ExecuteTitle", L"VSC パネル");
	_snwprintf(p, MAX_PATH, L"%ls\\panel\\help\\index_jw.htm", dir); set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, k, L"HelpIndex", p);
	int ok = 1;
	set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, VSCW_REGKEY, L"InstallDir", dir);
	ok &= register_driver(KEY_WOW64_32KEY, is_wow64() ? L"32bit アプリ用" : L"アプリ用");
	if (is_wow64()) {
		set_sz(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, VSCW_REGKEY, L"InstallDir", dir);
		ok &= register_driver(KEY_WOW64_64KEY, L"64bit アプリ用");
	}
	if (g_failNoChoice) {
		static WCHAR msg[6000];
		_snwprintf(msg, 6000, L"MIDI ポートを登録できませんでした（下の［ ］のアプリ向け）。\n\n"
			L"Windows が読み込む MIDI ドライバの登録枠は midi〜midi9 の 10 個だけで（midi と midi1 は Windows 用）、"
			L"midi2〜midi9 がすべてほかの MIDI ドライバで使われています。\n"
			L"インストールは続けます。VSC パネル内蔵の MIDI プレイヤーとしては使えますが、アプリの MIDI 出力の一覧にはポートが出ません。\n\n"
			L"使っていない MIDI ドライバ（仮想 MIDI ケーブル、ソフトウェア音源など）をアンインストールしてから、"
			L"このセットアップをもう一度実行すると登録できます。\n%ls", g_slotReport);
		fail_box(msg);
	}
	return ok ? 0 : 2;   // 2: installed without the MIDI ports
}
static int cmd_unregister(void) {
	unregister_driver(KEY_WOW64_32KEY);
	if (is_wow64()) unregister_driver(KEY_WOW64_64KEY);
	RegDeleteTreeW(HKEY_CURRENT_USER, VSCW_REGKEY);
	HKEY k; if (!RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &k)) { RegDeleteValueW(k, L"LegacySynthWrapper"); RegCloseKey(k); }
	// Roland VSC keys written by us
	RegDeleteKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Roland\\VSC Driver\\About", KEY_WOW64_32KEY, 0);
	RegDeleteKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Roland\\VSC Driver", KEY_WOW64_32KEY, 0);
	say(L"登録を解除しました");
	return 0;
}
static int cmd_stop(void) {
	HANDLE q = OpenEventW(EVENT_MODIFY_STATE, FALSE, VSCW_QUIT_EVENT);
	if (q) { SetEvent(q); CloseHandle(q); }
	for (int i = 0; i < 50; i++) {   // wait up to 5 s for the host to exit
		HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, VSCW_HOST_MUTEX);
		if (!m) return 0;
		CloseHandle(m); Sleep(100);
	}
	return 0;
}

int wmain(int argc, WCHAR **argv) {
	if (argc >= 5 && !_wcsicmp(argv[1], L"extract")) return cmd_extract(argv[2], argv[3], argv[4]);
	if (argc >= 3 && !_wcsicmp(argv[1], L"register")) return cmd_register(argv[2]);
	if (argc >= 2 && !_wcsicmp(argv[1], L"unregister")) return cmd_unregister();
	if (argc >= 2 && !_wcsicmp(argv[1], L"stop")) return cmd_stop();
	say(L"usage: vsc3setup extract <cd> <update.exe|\"\"> <dest> | register <dir> | unregister | stop");
	return 2;
}
