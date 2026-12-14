/*
 * loader.c - program/DLL loader of the Legacy Synth Wrapper emulation layer
 *
 * Design follows Wine's loader (dlls/ntdll/loader.c):
 *   - the program itself is started by Windows (see attach.c); its imports, and those of the DLLs of its
 *     installation, are bound by this layer, so that the functions an old Windows provided differently can be
 *     supplied (Wine does this with its own DLL implementations);
 *   - DLLs of the installation are mapped by the system loader without resolving references and are then
 *     bound by this layer, and their DllMain is called;
 *   - an optional relay trace logs every imported call, like WINEDEBUG=+relay.
 * Only documented PE/COFF structures (Microsoft PE Format specification) are used.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "env.h"

FILE *env_logf;
int env_verbose = 1;
volatile int env_relay;
static CRITICAL_SECTION g_logCs; static int g_logInit;
static int g_logMidLine;
void env_log(const char *fmt, ...) {   /* each line starts with the local time */
	if (!env_verbose || !env_logf) return;
	if (!g_logInit) { InitializeCriticalSection(&g_logCs); g_logInit = 1; }
	char b[1024]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
	EnterCriticalSection(&g_logCs);
	for (const char *p = b; *p; ) {
		if (!g_logMidLine) { SYSTEMTIME t; GetLocalTime(&t); fprintf(env_logf, "%02u/%02u %02u:%02u:%02u.%03u ", t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds); }
		const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p + 1) : strlen(p);
		fwrite(p, 1, n, env_logf); g_logMidLine = !e; p += n;
	}
	fflush(env_logf); LeaveCriticalSection(&g_logCs);
}
void env_trace(const char *fmt, ...) {
	if (env_verbose < 2 || !env_logf) return;
	va_list a; va_start(a, fmt); vfprintf(env_logf, fmt, a); fflush(env_logf); va_end(a);
}

/* ------------------------------------------------------------------ images ------------------------------------------------------------------ */
static IMAGE_NT_HEADERS32 *nt_of(BYTE *b) { return (IMAGE_NT_HEADERS32 *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew); }
void *env_export(BYTE *base, const char *name) {
	if (!base || !name) return 0;
	IMAGE_DATA_DIRECTORY *d = &nt_of(base)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!d->Size) return 0;
	IMAGE_EXPORT_DIRECTORY *ed = (void *)(base + d->VirtualAddress);
	DWORD *names = (DWORD *)(base + ed->AddressOfNames), *funcs = (DWORD *)(base + ed->AddressOfFunctions);
	WORD *ords = (WORD *)(base + ed->AddressOfNameOrdinals);
	for (DWORD i = 0; i < ed->NumberOfNames; i++)
		if (!strcmp((char *)base + names[i], name)) return base + funcs[ords[i]];
	return 0;
}
void *env_export_ord(BYTE *base, WORD ord) {
	IMAGE_DATA_DIRECTORY *d = &nt_of(base)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!d->Size) return 0;
	IMAGE_EXPORT_DIRECTORY *ed = (void *)(base + d->VirtualAddress);
	DWORD i = ord - ed->Base; if (i >= ed->NumberOfFunctions) return 0;
	return base + ((DWORD *)(base + ed->AddressOfFunctions))[i];
}
static void bind_imports(BYTE *base, ENV_RESOLVER res) {
	IMAGE_DATA_DIRECTORY *id = &nt_of(base)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!id->Size) return;
	for (IMAGE_IMPORT_DESCRIPTOR *d = (void *)(base + id->VirtualAddress); d->Name; d++) {
		const char *dll = (char *)base + d->Name;
		DWORD *ilt = (DWORD *)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
		DWORD *iat = (DWORD *)(base + d->FirstThunk);
		DWORD n = 0; while (ilt[n]) n++;
		DWORD old; VirtualProtect(iat, n * 4 + 4, PAGE_READWRITE, &old);
		for (DWORD i = 0; i < n; i++) {
			const char *nm = (ilt[i] & 0x80000000) ? 0 : ((IMAGE_IMPORT_BY_NAME *)(base + ilt[i]))->Name;
			void *fn = res(dll, nm, nm ? 0 : (WORD)(ilt[i] & 0xffff));
			if (!fn) { env_log("[loader] unresolved import %s!%s%s\n", dll, nm ? nm : "#", nm ? "" : "ord"); fn = (void *)0xBAD00000; }
			iat[i] = (DWORD)fn;
		}
		VirtualProtect(iat, n * 4 + 4, old, &old);
	}
}
/* private mapping (used only if the system loader refuses an image) */
static BYTE *map_private(const char *path, DWORD *sizeOut) {
	HANDLE fh = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
	if (fh == INVALID_HANDLE_VALUE) return 0;
	DWORD fsz = GetFileSize(fh, 0), rd; BYTE *raw = malloc(fsz); ReadFile(fh, raw, fsz, &rd, 0); CloseHandle(fh);
	IMAGE_NT_HEADERS32 *nt = nt_of(raw);
	DWORD isz = nt->OptionalHeader.SizeOfImage;
	BYTE *base = VirtualAlloc((void *)nt->OptionalHeader.ImageBase, isz, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
	if (!base) base = VirtualAlloc((void *)nt->OptionalHeader.ImageBase, isz, MEM_COMMIT, PAGE_EXECUTE_READWRITE);
	if (!base) base = VirtualAlloc(0, isz, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
	memcpy(base, raw, nt->OptionalHeader.SizeOfHeaders);
	IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
		if (sec[i].SizeOfRawData) memcpy(base + sec[i].VirtualAddress, raw + sec[i].PointerToRawData,
			sec[i].SizeOfRawData < sec[i].Misc.VirtualSize || !sec[i].Misc.VirtualSize ? sec[i].SizeOfRawData : sec[i].Misc.VirtualSize);
	nt = nt_of(base);
	DWORD delta = (DWORD)base - nt->OptionalHeader.ImageBase;
	IMAGE_DATA_DIRECTORY *rd_ = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
	if (delta && rd_->Size) {
		BYTE *p = base + rd_->VirtualAddress, *e = p + rd_->Size;
		while (p < e) {
			IMAGE_BASE_RELOCATION *b = (IMAGE_BASE_RELOCATION *)p; if (!b->SizeOfBlock) break;
			WORD *w = (WORD *)(b + 1); int n = (b->SizeOfBlock - sizeof *b) / 2;
			for (int i = 0; i < n; i++) if ((w[i] >> 12) == IMAGE_REL_BASED_HIGHLOW) *(DWORD *)(base + b->VirtualAddress + (w[i] & 0xfff)) += delta;
			p += b->SizeOfBlock;
		}
	} else if (delta) env_log("[loader] WARNING: %s placed at %p without relocations\n", path, base);
	nt->OptionalHeader.ImageBase = (DWORD)base;
	free(raw);
	if (sizeOut) *sizeOut = isz;
	return base;
}
/* kernel-mode images are never given to the user-mode system loader */
BYTE *env_map_driver_image(const char *path, ENV_RESOLVER res, DWORD *sizeOut) {
	BYTE *b = map_private(path, sizeOut);
	if (b) bind_imports(b, res);
	return b;
}
BYTE *env_map_image(const char *path, ENV_RESOLVER res, DWORD *sizeOut) {
	BYTE *b = (BYTE *)LoadLibraryExA(path, 0, DONT_RESOLVE_DLL_REFERENCES);
	if (!b) { env_log("[loader] system loader refused %s (%lu), private mapping\n", path, GetLastError()); b = map_private(path, 0); }
	if (!b) return 0;
	if (sizeOut) *sizeOut = nt_of(b)->OptionalHeader.SizeOfImage;
	bind_imports(b, res ? res : env_bind);
	return b;
}

/* ------------------------------------------------------------------ modules ------------------------------------------------------------------ */
typedef struct { char name[64]; char path[MAX_PATH]; BYTE *base; DWORD size; } EMOD;
static EMOD g_mods[48]; static int g_nmods;
static char g_dirs[6][MAX_PATH]; static int g_ndirs;
static BYTE *g_exeBase; static char g_exePath[MAX_PATH];
static CRITICAL_SECTION g_ldrCs; static int g_ldrInit;
static void ldr_lock(void) { if (!g_ldrInit) { InitializeCriticalSection(&g_ldrCs); g_ldrInit = 1; } EnterCriticalSection(&g_ldrCs); }
static void ldr_unlock(void) { LeaveCriticalSection(&g_ldrCs); }
static const char *base_name(const char *p) { const char *b = strrchr(p, '\\'); const char *c = strrchr(p, '/'); if (c > b) b = c; return b ? b + 1 : p; }
static EMOD *mod_by_name(const char *n) {
	n = base_name(n); char t[MAX_PATH];
	if (!strchr(n, '.')) { snprintf(t, sizeof t, "%s.dll", n); n = t; }
	for (int i = 0; i < g_nmods; i++) if (!_stricmp(g_mods[i].name, n)) return &g_mods[i];
	return 0;
}
static EMOD *mod_by_base(const void *b) { for (int i = 0; i < g_nmods; i++) if (g_mods[i].base == b) return &g_mods[i]; return 0; }
static const char *path_of(HMODULE h) { if (!h || (BYTE *)h == g_exeBase) return g_exePath; EMOD *m = mod_by_base(h); return m ? m->path : 0; }
void env_add_search_dir(const char *dir) { if (g_ndirs < 6) snprintf(g_dirs[g_ndirs++], MAX_PATH, "%s", dir); }
/* a "local module" is one that lives in the program's folders (as it did in the old installation) */
static int local_path(const char *dll, char *out) {
	const char *b = base_name(dll); char t[MAX_PATH];
	if (!strchr(b, '.')) { snprintf(t, sizeof t, "%s.dll", b); b = t; }
	for (int i = 0; i < g_ndirs; i++) { snprintf(out, MAX_PATH, "%s\\%s", g_dirs[i], b); if (GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES) return 1; }
	return 0;
}
BYTE *env_load_library(const char *dll) {
	ldr_lock();
	EMOD *m = mod_by_name(dll);
	if (m) { ldr_unlock(); return m->base; }
	char path[MAX_PATH];
	if (!local_path(dll, path) || g_nmods >= 48) { ldr_unlock(); return 0; }
	m = &g_mods[g_nmods++]; snprintf(m->name, sizeof m->name, "%s", base_name(path)); snprintf(m->path, MAX_PATH, "%s", path);
	m->base = (BYTE *)LoadLibraryExA(path, 0, DONT_RESOLVE_DLL_REFERENCES);   /* registered first: recursive imports find it */
	if (!m->base) m->base = map_private(path, 0);
	if (!m->base) { g_nmods--; ldr_unlock(); env_log("[loader] cannot load %s\n", path); return 0; }
	m->size = nt_of(m->base)->OptionalHeader.SizeOfImage;
	BYTE *b = m->base;
	bind_imports(b, env_bind);
	ldr_unlock();
	IMAGE_NT_HEADERS32 *nt = nt_of(b);
	env_log("[loader] %s at %p\n", path, b);
	if (nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].Size) env_log("[loader] WARNING: %s uses static TLS (not supported)\n", path);
	if ((nt->FileHeader.Characteristics & IMAGE_FILE_DLL) && nt->OptionalHeader.AddressOfEntryPoint) {
		BOOL (WINAPI *dm)(HINSTANCE, DWORD, LPVOID) = (void *)(b + nt->OptionalHeader.AddressOfEntryPoint);
		BOOL r = dm((HINSTANCE)b, DLL_PROCESS_ATTACH, 0);
		env_log("[loader] %s DllMain(PROCESS_ATTACH) -> %d\n", m->name, r);
	}
	return b;
}
BYTE *env_program_base(void) { return g_exeBase; }
const char *env_program_path(void) { return g_exePath; }

/* ------------------------------------------------------------------ relay ------------------------------------------------------------------ */
static DWORD g_relayTls = TLS_OUT_OF_INDEXES;
typedef struct { int n; DWORD ret[256]; const char *name[256]; DWORD *loc[256]; } RELAYSTK;
extern void relay_enter(void), relay_exit(void);
static void relay_args(DWORD *a, char *str, int cap) {
	int n = 0; str[0] = 0;
	for (int i = 0; i < 4 && n < cap - 80; i++) {            /* string arguments are shown, as Wine's +relay does */
		DWORD v = a[i]; if (v < 0x10000 || IsBadReadPtr((void *)v, 2)) continue;
		const char *c = (const char *)v; int k = 0;
		if (c[1] == 0 && c[0] >= 0x20 && c[0] < 0x7f) {
			const WCHAR *w = (const WCHAR *)v; char t[64]; for (k = 0; k < 60 && !IsBadReadPtr(w + k, 2) && w[k] >= 0x20 && w[k] < 0x7f; k++) t[k] = (char)w[k];
			if (k >= 2 && !IsBadReadPtr(w + k, 2) && w[k] == 0) { t[k] = 0; n += snprintf(str + n, cap - n, " a%d=L\"%s\"", i + 1, t); }
		} else {
			for (k = 0; k < 60 && !IsBadReadPtr(c + k, 1) && (BYTE)c[k] >= 0x20; k++);
			if (k >= 2 && !IsBadReadPtr(c + k, 1) && c[k] == 0) n += snprintf(str + n, cap - n, " a%d=\"%.60s\"", i + 1, c);
		}
	}
}
void __cdecl relay_pre(DWORD *f) {          /* f[0]=target f[1]=name f[2]=return address f[3..]=args */
	RELAYSTK *s = TlsGetValue(g_relayTls);
	if (!s) { s = calloc(1, sizeof *s); TlsSetValue(g_relayTls, s); }
	if (env_relay) { char str[300]; relay_args(f + 3, str, sizeof str);
		env_log("[relay] %04lx Call %s(%08lx,%08lx,%08lx,%08lx,%08lx,%08lx) ret=%08lx%s\n", GetCurrentThreadId(), (char *)f[1], f[3], f[4], f[5], f[6], f[7], f[8], f[2], str); }
	if (s->n < 256) { s->ret[s->n] = f[2]; s->name[s->n] = (char *)f[1]; s->loc[s->n] = f + 2; s->n++; f[2] = (DWORD)relay_exit; }
}
void __cdecl relay_post(DWORD *slot) {
	RELAYSTK *s = TlsGetValue(g_relayTls); s->n--;
	*slot = s->ret[s->n];
	/* bytes of arguments removed by the callee (stdcall) = where the return address was vs. the stack now */
	if (env_relay) env_log("[relay] %04lx Ret  %s() retval=%08lx ret=%08lx argbytes=%ld\n", GetCurrentThreadId(), s->name[s->n], slot[-1], *slot, (long)((BYTE *)slot - (BYTE *)s->loc[s->n]));
}
static void *relay_wrap(const char *dll, const char *name, void *target) {
	static BYTE *pool; static int used;
	if (!target) return target;
	if (g_relayTls == TLS_OUT_OF_INDEXES) g_relayTls = TlsAlloc();
	if (!pool || used > 65536 - 32) { pool = VirtualAlloc(0, 65536, MEM_COMMIT, PAGE_EXECUTE_READWRITE); used = 0; }
	char *nm = malloc(strlen(dll) + strlen(name) + 2); sprintf(nm, "%s.%s", dll, name);
	BYTE *p = pool + used;
	p[0] = 0x68; *(DWORD *)(p + 1) = (DWORD)nm;                          /* push name   */
	p[5] = 0x68; *(DWORD *)(p + 6) = (DWORD)target;                      /* push target */
	p[10] = 0xE9; *(DWORD *)(p + 11) = (DWORD)((BYTE *)relay_enter - (p + 15));   /* jmp relay_enter */
	used += 16;
	return p;
}
static int relay_enabled(void) { static int v = -1; if (v < 0) { char e[8] = {0}; v = GetEnvironmentVariableA("VSC3W_RELAY", e, sizeof e) && e[0] == '1'; if (v) env_relay = 1; } return v; }

/* ------------------------------------------------------------------ Windows version ------------------------------------------------------------------ */
/* documented OSVERSIONINFO values of each release (MSDN "Operating System Version") */
typedef struct { const char *id; DWORD maj, min, build, plat; const char *csd; } WINVER_T;
static const WINVER_T g_vers[] = {
	{"xp", 5, 1, 2600, VER_PLATFORM_WIN32_NT, "Service Pack 3"},
	{"2k", 5, 0, 2195, VER_PLATFORM_WIN32_NT, "Service Pack 4"},
	{"nt4", 4, 0, 1381, VER_PLATFORM_WIN32_NT, "Service Pack 6"},
	{"98", 4, 10, 0x040A08AE, VER_PLATFORM_WIN32_WINDOWS, " A "},
	{"95", 4, 0, 0x040003B6, VER_PLATFORM_WIN32_WINDOWS, ""},
};
static const WINVER_T *g_ver = &g_vers[0];
void env_set_winver(const char *id) {
	if (!id || !_stricmp(id, "host")) { g_ver = 0; return; }
	for (unsigned i = 0; i < sizeof g_vers / sizeof g_vers[0]; i++) if (!_stricmp(id, g_vers[i].id)) g_ver = &g_vers[i];
}
static BOOL WINAPI ov_GetVersionExA(OSVERSIONINFOA *v) {
	if (!v || (v->dwOSVersionInfoSize != sizeof(OSVERSIONINFOA) && v->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXA))) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
	DWORD sz = v->dwOSVersionInfoSize; memset(v, 0, sz); v->dwOSVersionInfoSize = sz;
	v->dwMajorVersion = g_ver->maj; v->dwMinorVersion = g_ver->min; v->dwBuildNumber = g_ver->build; v->dwPlatformId = g_ver->plat; strcpy(v->szCSDVersion, g_ver->csd);
	if (sz == sizeof(OSVERSIONINFOEXA)) ((OSVERSIONINFOEXA *)v)->wProductType = VER_NT_WORKSTATION;
	return TRUE;
}
static BOOL WINAPI ov_GetVersionExW(OSVERSIONINFOW *v) {
	if (!v || (v->dwOSVersionInfoSize != sizeof(OSVERSIONINFOW) && v->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXW))) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
	DWORD sz = v->dwOSVersionInfoSize; memset(v, 0, sz); v->dwOSVersionInfoSize = sz;
	v->dwMajorVersion = g_ver->maj; v->dwMinorVersion = g_ver->min; v->dwBuildNumber = g_ver->build; v->dwPlatformId = g_ver->plat;
	MultiByteToWideChar(CP_ACP, 0, g_ver->csd, -1, v->szCSDVersion, 128);
	if (sz == sizeof(OSVERSIONINFOEXW)) ((OSVERSIONINFOEXW *)v)->wProductType = VER_NT_WORKSTATION;
	return TRUE;
}
static DWORD WINAPI ov_GetVersion(void) {
	DWORD b = g_ver->plat == VER_PLATFORM_WIN32_NT ? (g_ver->build & 0x7fff) : (0x8000 | ((g_ver->build >> 16) & 0x7fff));
	return g_ver->maj | (g_ver->min << 8) | (b << 16);
}

/* ------------------------------------------------------------------ kernel32 / shell32 overrides ------------------------------------------------------------------ */
static HMODULE WINAPI ov_LoadLibraryA(LPCSTR n) { BYTE *b = n ? env_load_library(n) : 0; return b ? (HMODULE)b : LoadLibraryA(n); }
static HMODULE WINAPI ov_LoadLibraryW(LPCWSTR n) { char a[MAX_PATH] = ""; if (n) WideCharToMultiByte(CP_ACP, 0, n, -1, a, MAX_PATH, 0, 0); BYTE *b = n ? env_load_library(a) : 0; return b ? (HMODULE)b : LoadLibraryW(n); }
static HMODULE WINAPI ov_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl) { BYTE *b = (n && !(fl & (LOAD_LIBRARY_AS_DATAFILE | 0x40 | 0x20))) ? env_load_library(n) : 0; return b ? (HMODULE)b : LoadLibraryExA(n, f, fl); }
static HMODULE WINAPI ov_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl) { char a[MAX_PATH] = ""; if (n) WideCharToMultiByte(CP_ACP, 0, n, -1, a, MAX_PATH, 0, 0); BYTE *b = (n && !(fl & (LOAD_LIBRARY_AS_DATAFILE | 0x40 | 0x20))) ? env_load_library(a) : 0; return b ? (HMODULE)b : LoadLibraryExW(n, f, fl); }
static void *ovr_find(HMODULE h, const char *name);
static FARPROC WINAPI ov_GetProcAddress(HMODULE h, LPCSTR n) {
	if (mod_by_base(h) || ((BYTE *)h == g_exeBase && h)) {
		FARPROC r = (ULONG_PTR)n < 0x10000 ? (FARPROC)env_export_ord((BYTE *)h, (WORD)(ULONG_PTR)n) : (FARPROC)env_export((BYTE *)h, n);
		if (r && relay_enabled() && (ULONG_PTR)n >= 0x10000) { EMOD *m = mod_by_base(h); r = (FARPROC)relay_wrap(m ? m->name : "exe", n, (void *)r); }
		if (!r) SetLastError(ERROR_PROC_NOT_FOUND);
		return r;
	}
	void *o = (ULONG_PTR)n >= 0x10000 ? ovr_find(h, n) : 0;   /* a system function the layer stands in for (as for imports) */
	return o ? (FARPROC)o : GetProcAddress(h, n);
}
static BOOL WINAPI ov_FreeLibrary(HMODULE h) { return mod_by_base(h) ? TRUE : FreeLibrary(h); }
static ENV_EXIT_HANDLER g_exitHandler;
void env_set_exit_handler(ENV_EXIT_HANDLER h) { g_exitHandler = h; }
static VOID WINAPI ov_ExitProcess(UINT code) {
	env_log("[loader] program called ExitProcess(%u)\n", code);
	if (g_exitHandler) g_exitHandler(code);
	ExitProcess(code);
}
static ENV_SPAWN_HANDLER g_spawn;
void env_set_spawn_handler(ENV_SPAWN_HANDLER h) { g_spawn = h; }
static UINT WINAPI ov_WinExec(LPCSTR cmd, UINT show) {
	env_log("[loader] WinExec(\"%s\")\n", cmd ? cmd : "");
	if (cmd && g_spawn && g_spawn(cmd, show)) return 33;
	return WinExec(cmd, show);
}
static BOOL WINAPI ov_CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inh, DWORD fl, LPVOID env, LPCSTR dir, LPSTARTUPINFOA si, LPPROCESS_INFORMATION pi) {
	char line[2048]; snprintf(line, sizeof line, "%s", cmd ? cmd : app ? app : "");
	env_log("[loader] CreateProcessA(\"%s\")\n", line);
	if (g_spawn && g_spawn(line, SW_SHOWNORMAL)) { if (pi) memset(pi, 0, sizeof *pi); return TRUE; }
	return CreateProcessA(app, cmd, pa, ta, inh, fl, env, dir, si, pi);
}
static HINSTANCE WINAPI ov_ShellExecuteA(HWND w, LPCSTR op, LPCSTR file, LPCSTR par, LPCSTR dir, INT show) {
	char line[2048]; snprintf(line, sizeof line, "\"%s\" %s", file ? file : "", par ? par : "");
	env_log("[loader] ShellExecuteA(%s, %s)\n", op ? op : "open", line);
	if ((!op || !_stricmp(op, "open")) && g_spawn && g_spawn(line, show)) return (HINSTANCE)33;
	return ShellExecuteA(w, op, file, par, dir, show);
}

/* WaitForInputIdle-like signal: set when the hosted program first waits for window messages */
static HANDLE g_idle;
static BOOL WINAPI ov_GetMessageA(LPMSG m, HWND h, UINT a, UINT b) { if (g_idle) SetEvent(g_idle); return GetMessageA(m, h, a, b); }
static BOOL WINAPI ov_GetMessageW(LPMSG m, HWND h, UINT a, UINT b) { if (g_idle) SetEvent(g_idle); return GetMessageW(m, h, a, b); }
int env_wait_program_idle(DWORD ms) { return g_idle && WaitForSingleObject(g_idle, ms) == WAIT_OBJECT_0; }

static void w2a(LPCWSTR w, char *a, int n) { a[0] = 0; if (w) WideCharToMultiByte(CP_ACP, 0, w, -1, a, n, 0, 0); }
static BOOL WINAPI ov_CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta, BOOL inh, DWORD fl, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
	char line[2048]; w2a(cmd ? cmd : app, line, sizeof line);
	env_log("[loader] CreateProcessW(\"%s\")\n", line);
	if (g_spawn && g_spawn(line, SW_SHOWNORMAL)) { if (pi) memset(pi, 0, sizeof *pi); return TRUE; }
	return CreateProcessW(app, cmd, pa, ta, inh, fl, env, dir, si, pi);
}
static HINSTANCE WINAPI ov_ShellExecuteW(HWND w, LPCWSTR op, LPCWSTR file, LPCWSTR par, LPCWSTR dir, INT show) {
	char f[MAX_PATH], p[1024], o[32], line[2048]; w2a(file, f, sizeof f); w2a(par, p, sizeof p); w2a(op, o, sizeof o);
	snprintf(line, sizeof line, "\"%s\" %s", f, p);
	env_log("[loader] ShellExecuteW(%s, %s)\n", o[0] ? o : "open", line);
	if ((!o[0] || !_stricmp(o, "open")) && g_spawn && g_spawn(line, show)) return (HINSTANCE)33;
	return ShellExecuteW(w, op, file, par, dir, show);
}
static BOOL WINAPI ov_ShellExecuteExA(SHELLEXECUTEINFOA *e) {
	if (e && e->lpFile) {
		char line[2048]; snprintf(line, sizeof line, "\"%s\" %s", e->lpFile, e->lpParameters ? e->lpParameters : "");
		env_log("[loader] ShellExecuteExA(%s, %s)\n", e->lpVerb ? e->lpVerb : "open", line);
		if ((!e->lpVerb || !_stricmp(e->lpVerb, "open")) && g_spawn && g_spawn(line, e->nShow)) { e->hInstApp = (HINSTANCE)33; if (e->fMask & SEE_MASK_NOCLOSEPROCESS) e->hProcess = 0; return TRUE; }
	}
	return ShellExecuteExA(e);
}
static BOOL WINAPI ov_ShellExecuteExW(SHELLEXECUTEINFOW *e) {
	if (e && e->lpFile) {
		char f[MAX_PATH], p[1024], v[32], line[2048]; w2a(e->lpFile, f, sizeof f); w2a(e->lpParameters, p, sizeof p); w2a(e->lpVerb, v, sizeof v);
		snprintf(line, sizeof line, "\"%s\" %s", f, p);
		env_log("[loader] ShellExecuteExW(%s, %s)\n", v[0] ? v : "open", line);
		if ((!v[0] || !_stricmp(v, "open")) && g_spawn && g_spawn(line, e->nShow)) { e->hInstApp = (HINSTANCE)33; if (e->fMask & SEE_MASK_NOCLOSEPROCESS) e->hProcess = 0; return TRUE; }
	}
	return ShellExecuteExW(e);
}

typedef struct { char dll[32]; char name[64]; void *fn; } OVR;
static OVR g_ovr[96]; static int g_novr;
void env_override(const char *dll, const char *name, void *fn) {
	if (g_novr < 96) { snprintf(g_ovr[g_novr].dll, 32, "%s", dll); snprintf(g_ovr[g_novr].name, 64, "%s", name); g_ovr[g_novr].fn = fn; g_novr++; }
}
static int dll_is(const char *a, const char *b) {   /* "kernel32" matches "KERNEL32.dll" */
	size_t n = strlen(b);
	return !_strnicmp(a, b, n) && (!a[n] || !_stricmp(a + n, ".dll"));
}
static void *ovr_find(HMODULE h, const char *name) {
	char p[MAX_PATH]; if (!h || !GetModuleFileNameA(h, p, MAX_PATH)) return 0;
	const char *b = strrchr(p, '\\'); b = b ? b + 1 : p;
	for (int i = 0; i < g_novr; i++) if (dll_is(b, g_ovr[i].dll) && !strcmp(name, g_ovr[i].name)) return g_ovr[i].fn;
	return 0;
}
static void *bind0(const char *dll, const char *name, WORD ord) {
	BYTE *b = env_load_library(dll);
	if (b) return name ? env_export(b, name) : env_export_ord(b, ord);
	if (name) {
		for (int i = 0; i < g_novr; i++) if (dll_is(dll, g_ovr[i].dll) && !strcmp(name, g_ovr[i].name)) return g_ovr[i].fn;
		if (dll_is(dll, "kernel32")) {
			static const struct { const char *n; void *f; } o[] = {
				{"LoadLibraryA", ov_LoadLibraryA}, {"LoadLibraryW", ov_LoadLibraryW}, {"LoadLibraryExA", ov_LoadLibraryExA}, {"LoadLibraryExW", ov_LoadLibraryExW},
				{"GetProcAddress", ov_GetProcAddress}, {"FreeLibrary", ov_FreeLibrary},
				{"ExitProcess", ov_ExitProcess}, {"WinExec", ov_WinExec}, {"CreateProcessA", ov_CreateProcessA}, {"CreateProcessW", ov_CreateProcessW}};
			for (unsigned i = 0; i < sizeof o / sizeof o[0]; i++) if (!strcmp(name, o[i].n)) return o[i].f;
			if (g_ver && !strcmp(name, "GetVersionExA")) return ov_GetVersionExA;
			if (g_ver && !strcmp(name, "GetVersionExW")) return ov_GetVersionExW;
			if (g_ver && !strcmp(name, "GetVersion")) return ov_GetVersion;
		}
		if (dll_is(dll, "shell32") && !strcmp(name, "ShellExecuteA")) return ov_ShellExecuteA;
		if (dll_is(dll, "shell32") && !strcmp(name, "ShellExecuteW")) return ov_ShellExecuteW;
		if (dll_is(dll, "shell32") && !strcmp(name, "ShellExecuteExA")) return ov_ShellExecuteExA;
		if (dll_is(dll, "shell32") && !strcmp(name, "ShellExecuteExW")) return ov_ShellExecuteExW;
		if (dll_is(dll, "user32") && !strcmp(name, "GetMessageA")) return ov_GetMessageA;
		if (dll_is(dll, "user32") && !strcmp(name, "GetMessageW")) return ov_GetMessageW;
	}
	HMODULE m = LoadLibraryA(dll);
	return m ? (void *)GetProcAddress(m, name ? name : (LPCSTR)(ULONG_PTR)ord) : 0;
}
void *env_bind(const char *dll, const char *name, WORD ord) {
	void *t = bind0(dll, name, ord);
	if (t && name && relay_enabled()) return relay_wrap(dll, name, t);
	return t;
}

/* ------------------------------------------------------------------ binding at attach time ------------------------------------------------------------------ */
/* bind (again) the imports of a module the system loader has already loaded */
static void rebind(BYTE *base) {
	IMAGE_DATA_DIRECTORY *id = &nt_of(base)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!id->Size) return;
	for (IMAGE_IMPORT_DESCRIPTOR *d = (void *)(base + id->VirtualAddress); d->Name; d++) {
		const char *dll = (char *)base + d->Name;
		if (!d->OriginalFirstThunk) { env_log("[loader] %s: imports from %s carry no names, left as bound by Windows\n", base_name(path_of((HMODULE)base) ? path_of((HMODULE)base) : "?"), dll); continue; }
		DWORD *ilt = (DWORD *)(base + d->OriginalFirstThunk), *iat = (DWORD *)(base + d->FirstThunk);
		DWORD n = 0; while (ilt[n]) n++;
		DWORD old; VirtualProtect(iat, n * 4 + 4, PAGE_READWRITE, &old);
		for (DWORD i = 0; i < n; i++) {
			const char *nm = (ilt[i] & 0x80000000) ? 0 : ((IMAGE_IMPORT_BY_NAME *)(base + ilt[i]))->Name;
			void *fn = env_bind(dll, nm, nm ? 0 : (WORD)(ilt[i] & 0xffff));
			if (fn) iat[i] = (DWORD)fn;
		}
		VirtualProtect(iat, n * 4 + 4, old, &old);
	}
}
/* the program and the DLLs of its installation that Windows already loaded with it */
void env_bind_process(void) {
	char p[MAX_PATH];
	g_exeBase = (BYTE *)GetModuleHandleA(0);
	GetModuleFileNameA(0, g_exePath, MAX_PATH);
	HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
	MODULEENTRY32 me = { sizeof me };
	if (sn != INVALID_HANDLE_VALUE && Module32First(sn, &me)) do {
		if ((BYTE *)me.hModule == g_exeBase) continue;
		if (!local_path(me.szModule, p) || _stricmp(p, me.szExePath)) continue;
		ldr_lock();
		if (!mod_by_base(me.hModule) && g_nmods < 48) {
			EMOD *m = &g_mods[g_nmods++]; snprintf(m->name, sizeof m->name, "%s", me.szModule); snprintf(m->path, MAX_PATH, "%s", me.szExePath);
			m->base = (BYTE *)me.hModule; m->size = me.modBaseSize;
		}
		ldr_unlock();
		env_log("[loader] %s (loaded by Windows with the program)\n", me.szExePath);
	} while (Module32Next(sn, &me));
	if (sn != INVALID_HANDLE_VALUE) CloseHandle(sn);
	for (int i = 0; i < g_nmods; i++) rebind(g_mods[i].base);
	rebind(g_exeBase);
	if (!g_idle) g_idle = CreateEventA(0, TRUE, FALSE, 0);
	env_log("[loader] program %s at %p: imports bound\n", g_exePath, g_exeBase);
}
