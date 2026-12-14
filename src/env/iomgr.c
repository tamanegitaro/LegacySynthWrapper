/*
 * iomgr.c - I/O manager of the Legacy Synth Wrapper emulation layer
 *
 * Win32 side of the user-mode kernel (ntoskrnl.c):
 *   - starts the kernel driver image (DriverEntry) and installs the privileged-instruction handler;
 *   - CreateFile on \\.\<name> for a name the driver created with IoCreateSymbolicLink opens the device,
 *     DeviceIoControl / WriteFileEx / CloseHandle become IRP_MJ_DEVICE_CONTROL / IRP_MJ_WRITE /
 *     IRP_MJ_CLEANUP + IRP_MJ_CLOSE (documented Win32 -> IRP mapping);
 *   - other processes reach the same driver instance through a named pipe served by the host process,
 *     the way Wine's wineserver forwards device requests to the process that runs ntoskrnl.exe.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "env.h"

#ifndef STATUS_PENDING
#define STATUS_PENDING 0x103
#endif
LONG kern_start(void *entry, void *imageBase, ULONG imageSize, const WCHAR *service);
typedef ULONG (WINAPI *RTLNTSTATUSTODOSERROR)(LONG);
static RTLNTSTATUSTODOSERROR pNtErr;
static DWORD nt_err(LONG st) { if (!pNtErr) pNtErr = (RTLNTSTATUSTODOSERROR)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlNtStatusToDosError"); return pNtErr ? pNtErr(st) : ERROR_GEN_FAILURE; }

/* ---------------- services used by ntoskrnl.c ---------------- */
static CRITICAL_SECTION cancelLock;
void w32_log(const char *fmt, ...) { if (!env_verbose || !env_logf) return; va_list a; va_start(a, fmt); vfprintf(env_logf, fmt, a); va_end(a); fflush(env_logf); }
void *w32_alloc(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
int w32_readable(const void *p, unsigned long n) {   /* the whole range is committed and readable */
	const BYTE *a = p, *e = a + n;
	while (a < e) {
		MEMORY_BASIC_INFORMATION mi; if (!VirtualQuery(a, &mi, sizeof mi) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
		a = (const BYTE *)mi.BaseAddress + mi.RegionSize;
	}
	return 1;
}
void w32_free(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
void w32_lock(void) { EnterCriticalSection(&cancelLock); }
void w32_unlock(void) { LeaveCriticalSection(&cancelLock); }
/* ObReferenceObjectByHandle resolves a handle in the context of the process that issued the request:
   for a request that came from another process through the device pipe, that is the client process */
static DWORD g_callerTls = TLS_OUT_OF_INDEXES;
void *w32_dup_event(HANDLE h) {
	HANDLE src = g_callerTls != TLS_OUT_OF_INDEXES && TlsGetValue(g_callerTls) ? (HANDLE)TlsGetValue(g_callerTls) : GetCurrentProcess();
	HANDLE d = 0; if (!DuplicateHandle(src, h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS)) return 0; return d;
}
void w32_set_event(void *h) { SetEvent(h); }
void w32_reset_event(void *h) { ResetEvent(h); }
void w32_close(void *h) { CloseHandle(h); }
LONGLONG w32_qpc(LONGLONG *f) { LARGE_INTEGER c, q; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&q); if (f) *f = q.QuadPart; return c.QuadPart; }

typedef struct {
	HANDLE ev; volatile LONG done; LONG status; ULONG_PTR info;
	int async; LPOVERLAPPED ov; LPOVERLAPPED_COMPLETION_ROUTINE cr; HANDLE thread;
} HCTX;
static void CALLBACK apc_proc(ULONG_PTR p) {
	HCTX *c = (HCTX *)p;
	c->cr(c->status >= 0 ? 0 : nt_err(c->status), (DWORD)c->info, c->ov);
	CloseHandle(c->thread); free(c);
}
void w32_irp_done(void *ctx, LONG status, ULONG_PTR info) {   /* IoCompleteRequest */
	HCTX *c = ctx; if (!c) return;
	c->status = status; c->info = info; c->done = 1;
	if (c->async) {
		if (c->ov) { c->ov->Internal = status; c->ov->InternalHigh = info; if (c->ov->hEvent) SetEvent(c->ov->hEvent); }
		if (c->cr) QueueUserAPC(apc_proc, c->thread, (ULONG_PTR)c);
		else free(c);
	} else if (c->ev) SetEvent(c->ev);
}
static LONG sync_wait(HCTX *c, LONG st) {
	if (st == STATUS_PENDING && !c->done) WaitForSingleObject(c->ev, INFINITE);
	else if (!c->done) c->status = st;
	return c->status;
}

/* ---------------- driver start ---------------- */
static BYTE *gDrv; static DWORD gDrvSize;
static LONG CALLBACK veh(EXCEPTION_POINTERS *e) {
	DWORD c = e->ExceptionRecord->ExceptionCode; BYTE *a = e->ExceptionRecord->ExceptionAddress;
	if (a >= gDrv && a < gDrv + gDrvSize) {
		if ((c == EXCEPTION_PRIV_INSTRUCTION || c == EXCEPTION_ACCESS_VIOLATION) && env_emulate_instruction(e->ExceptionRecord, e->ContextRecord) == ExceptionContinueExecution)
			return EXCEPTION_CONTINUE_EXECUTION;
		ULONG_PTR rw = e->ExceptionRecord->NumberParameters >= 2 ? e->ExceptionRecord->ExceptionInformation[0] : 9, da = e->ExceptionRecord->NumberParameters >= 2 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
		MEMORY_BASIC_INFORMATION mi = {0}; VirtualQuery((void *)da, &mi, sizeof mi);
		env_log("[kern] exception %08lx in driver at +%lx (%s %08lx: state %lx protect %lx, region %p size %lx, thread %lu)\n", c, (unsigned long)(a - gDrv),
			rw == 0 ? "read" : rw == 1 ? "write" : rw == 8 ? "execute" : "?", (unsigned long)da, mi.State, mi.Protect, mi.AllocationBase, (unsigned long)mi.RegionSize, GetCurrentThreadId());
	}
	return EXCEPTION_CONTINUE_SEARCH;
}
static void *drv_bind(const char *dll, const char *name, WORD ord) { (void)ord; return name && (!_stricmp(dll, "ntoskrnl.exe") || !_stricmp(dll, "hal.dll")) ? kern_resolve(name) : 0; }
LONG env_start_driver(const char *sysPath, const char *serviceName) {
	InitializeCriticalSection(&cancelLock);
	AddVectoredExceptionHandler(1, veh);
	gDrv = env_map_driver_image(sysPath, drv_bind, &gDrvSize);
	if (!gDrv) { env_log("[kern] cannot load %s\n", sysPath); return 0xC0000034; }
	IMAGE_NT_HEADERS32 *nt = (IMAGE_NT_HEADERS32 *)(gDrv + ((IMAGE_DOS_HEADER *)gDrv)->e_lfanew);
	WCHAR svc[64]; MultiByteToWideChar(CP_ACP, 0, serviceName, -1, svc, 64);
	env_log("[kern] driver %s at %p\n", sysPath, gDrv);
	return kern_start(gDrv + nt->OptionalHeader.AddressOfEntryPoint, gDrv, gDrvSize, svc);
}

/* ---------------- device handles ---------------- */
typedef struct { HANDLE h; void *fo; int remote; CRITICAL_SECTION cs; int used; } DEVH;
static DEVH g_dev[32];
static CRITICAL_SECTION g_devCs; static int g_remote;
static DEVH *find_dev(HANDLE h) { if (!h || h == INVALID_HANDLE_VALUE) return 0; for (int i = 0; i < 32; i++) if (g_dev[i].used && g_dev[i].h == h) return &g_dev[i]; return 0; }
static DEVH *new_dev(void) { EnterCriticalSection(&g_devCs); for (int i = 0; i < 32; i++) if (!g_dev[i].used) { memset(&g_dev[i], 0, sizeof g_dev[i]); g_dev[i].used = 1; LeaveCriticalSection(&g_devCs); return &g_dev[i]; } LeaveCriticalSection(&g_devCs); return 0; }
/* "\\.\NAME" -> NAME */
static const WCHAR *dos_device(const WCHAR *p) {
	if (!p || !(p[0] == L'\\' || p[0] == L'/') || !(p[1] == L'\\' || p[1] == L'/') || p[2] != L'.' || !(p[3] == L'\\' || p[3] == L'/')) return 0;
	p += 4; if (!*p || wcschr(p, L'\\') || wcschr(p, L'/')) return 0;
	if (!_wcsicmp(p, L"pipe") || !_wcsnicmp(p, L"PhysicalDrive", 13)) return 0;
	return p;
}

#pragma pack(push, 1)
typedef struct { DWORD op, code, inLen, outLen; } DREQ;   /* op: 1 open, 2 ioctl, 3 write */
typedef struct { LONG status; DWORD info, outLen; } DREP;
#pragma pack(pop)
static BOOL pipe_call(HANDLE p, DWORD op, DWORD code, const void *in, DWORD inLen, void *out, DWORD outLen, LONG *st, DWORD *info) {
	DWORD n = sizeof(DREQ) + inLen, rd = 0;
	BYTE *m = malloc(n); DREQ *q = (DREQ *)m; q->op = op; q->code = code; q->inLen = inLen; q->outLen = outLen;
	if (inLen) memcpy(m + sizeof *q, in, inLen);
	BYTE *r = malloc(sizeof(DREP) + outLen);
	BOOL ok = TransactNamedPipe(p, m, n, r, sizeof(DREP) + outLen, &rd, 0);
	free(m);
	if (!ok || rd < sizeof(DREP)) { free(r); *st = 0xC000009D; *info = 0; return FALSE; }   /* STATUS_DEVICE_NOT_CONNECTED */
	DREP *a = (DREP *)r; *st = a->status; *info = a->info;
	if (out && a->outLen) memcpy(out, r + sizeof *a, a->outLen < outLen ? a->outLen : outLen);
	free(r);
	return TRUE;
}
static HANDLE open_device(const WCHAR *name) {
	if (!g_remote) {
		if (!env_driver_has_link(name)) return 0;
		DEVH *d = new_dev(); if (!d) { SetLastError(ERROR_TOO_MANY_OPEN_FILES); return INVALID_HANDLE_VALUE; }
		HCTX c = {0}; c.ev = CreateEventA(0, TRUE, FALSE, 0);
		d->fo = kern_open(&c); CloseHandle(c.ev);
		d->h = CreateEventA(0, TRUE, FALSE, 0);   /* a unique handle value owned by the caller */
		InitializeCriticalSection(&d->cs);
		env_log("[io] open \\\\.\\%ls -> %p\n", name, d->h);
		return d->h;
	}
	HANDLE p = CreateFileW(env_device_pipe_name(), GENERIC_READ | GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0);
	if (p == INVALID_HANDLE_VALUE) { WaitNamedPipeW(env_device_pipe_name(), 3000); p = CreateFileW(env_device_pipe_name(), GENERIC_READ | GENERIC_WRITE, 0, 0, OPEN_EXISTING, 0, 0); }
	if (p == INVALID_HANDLE_VALUE) { env_log("[io] device host not reachable for \\\\.\\%ls\n", name); return 0; }
	DWORD mode = PIPE_READMODE_MESSAGE; SetNamedPipeHandleState(p, &mode, 0, 0);
	LONG st; DWORD info;
	if (!pipe_call(p, 1, 0, name, (DWORD)(wcslen(name) + 1) * 2, 0, 0, &st, &info) || st < 0) { CloseHandle(p); return 0; }
	DEVH *d = new_dev(); if (!d) { CloseHandle(p); SetLastError(ERROR_TOO_MANY_OPEN_FILES); return INVALID_HANDLE_VALUE; }
	d->h = p; d->remote = 1; InitializeCriticalSection(&d->cs);
	env_log("[io] open \\\\.\\%ls (host) -> %p\n", name, p);
	return p;
}
static HANDLE WINAPI io_CreateFileW(LPCWSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
	const WCHAR *dn = dos_device(n);
	if (dn) { HANDLE h = open_device(dn); if (h) return h; }
	return CreateFileW(n, a, s, sa, d, f, t);
}
static HANDLE WINAPI io_CreateFileA(LPCSTR n, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD f, HANDLE t) {
	WCHAR w[MAX_PATH];
	if (n && MultiByteToWideChar(CP_ACP, 0, n, -1, w, MAX_PATH)) { const WCHAR *dn = dos_device(w); if (dn) { HANDLE h = open_device(dn); if (h) return h; } }
	return CreateFileA(n, a, s, sa, d, f, t);
}
static BOOL WINAPI io_CloseHandle(HANDLE h) {
	DEVH *d = find_dev(h);
	if (d) {
		if (!d->remote) {
			HCTX c1 = {0}, c2 = {0}; c1.ev = CreateEventA(0, TRUE, FALSE, 0); c2.ev = CreateEventA(0, TRUE, FALSE, 0);
			kern_close(&c1, &c2, d->fo); CloseHandle(c1.ev); CloseHandle(c2.ev);
		}
		DeleteCriticalSection(&d->cs); d->used = 0;
	}
	return CloseHandle(h);
}
static BOOL finish(LONG st, ULONG_PTR info, LPDWORD ret, LPOVERLAPPED ov) {
	if (ov) { ov->Internal = st; ov->InternalHigh = info; if (ov->hEvent) SetEvent(ov->hEvent); }
	if (ret) *ret = (DWORD)info;
	if (st < 0) { SetLastError(nt_err(st)); return FALSE; }
	return TRUE;
}
static BOOL WINAPI io_DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD inl, LPVOID out, DWORD outl, LPDWORD ret, LPOVERLAPPED ov) {
	DEVH *d = find_dev(h);
	if (!d) return DeviceIoControl(h, code, in, inl, out, outl, ret, ov);
	if (d->remote) {
		LONG st; DWORD info;
		if ((code & 3) == 3) env_log("[io] WARNING: METHOD_NEITHER ioctl %08lx sent to another process\n", code);
		EnterCriticalSection(&d->cs); pipe_call(h, 2, code, in, inl, out, outl, &st, &info); LeaveCriticalSection(&d->cs);
		return finish(st, info, ret, ov);
	}
	if (!ov) {
		HCTX c = {0}; c.ev = CreateEventA(0, TRUE, FALSE, 0);
		LONG st = sync_wait(&c, kern_ioctl(&c, d->fo, code, in, inl, out, outl));
		CloseHandle(c.ev);
		if (env_verbose > 1) env_log("[io] ioctl %08lx in=%lu out=%lu -> %08lx info=%lu\n", code, inl, outl, st, (unsigned long)c.info);
		return finish(st, c.info, ret, 0);
	}
	HCTX *c = calloc(1, sizeof *c); c->async = 1; c->ov = ov;
	ov->Internal = STATUS_PENDING;
	LONG st = kern_ioctl(c, d->fo, code, in, inl, out, outl);
	if (st == STATUS_PENDING) { SetLastError(ERROR_IO_PENDING); return FALSE; }
	if (ret) *ret = (DWORD)ov->InternalHigh;
	if (st < 0) { if (ov->Internal == STATUS_PENDING) ov->Internal = st; if (!c->done) free(c); SetLastError(nt_err(st)); return FALSE; }
	return TRUE;
}
typedef struct { LPOVERLAPPED_COMPLETION_ROUTINE cr; DWORD err, n; LPOVERLAPPED ov; } RAPC;
static void CALLBACK remote_apc(ULONG_PTR p) { RAPC *a = (RAPC *)p; a->cr(a->err, a->n, a->ov); free(a); }
static BOOL WINAPI io_WriteFileEx(HANDLE h, LPCVOID buf, DWORD len, LPOVERLAPPED ov, LPOVERLAPPED_COMPLETION_ROUTINE cr) {
	DEVH *d = find_dev(h);
	if (!d) return WriteFileEx(h, buf, len, ov, cr);
	if (d->remote) {
		LONG st; DWORD info;
		EnterCriticalSection(&d->cs); pipe_call(h, 3, 0, buf, len, 0, 0, &st, &info); LeaveCriticalSection(&d->cs);
		ov->Internal = st; ov->InternalHigh = info;
		RAPC *a = malloc(sizeof *a); a->cr = cr; a->err = st < 0 ? nt_err(st) : 0; a->n = info; a->ov = ov;
		QueueUserAPC(remote_apc, GetCurrentThread(), (ULONG_PTR)a);
		return TRUE;
	}
	HCTX *c = calloc(1, sizeof *c); c->async = 1; c->ov = ov; c->cr = cr;
	DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &c->thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
	ov->Internal = STATUS_PENDING;
	kern_write(c, d->fo, (void *)buf, len);
	return TRUE;
}
void env_iomgr_init(int remote) {
	static int done; if (done) return; done = 1;
	InitializeCriticalSection(&g_devCs);
	g_remote = remote;
	env_override("kernel32", "CreateFileA", io_CreateFileA);
	env_override("kernel32", "CreateFileW", io_CreateFileW);
	env_override("kernel32", "CloseHandle", io_CloseHandle);
	env_override("kernel32", "DeviceIoControl", io_DeviceIoControl);
	env_override("kernel32", "WriteFileEx", io_WriteFileEx);
}

/* ---------------- device server (host process) ---------------- */
static DWORD WINAPI conn_thread(LPVOID p) {
	HANDLE pipe = p; void *fo = 0; BYTE *buf = malloc(65536 + 64); DWORD cap = 65536 + 64;
	ULONG cpid = 0; HANDLE caller = 0;
	if (GetNamedPipeClientProcessId(pipe, &cpid)) caller = OpenProcess(PROCESS_DUP_HANDLE, FALSE, cpid);
	TlsSetValue(g_callerTls, caller);
	for (;;) {
		DWORD rd = 0, got = 0;
		BOOL ok = ReadFile(pipe, buf, cap, &rd, 0);
		while (!ok && GetLastError() == ERROR_MORE_DATA) {   /* large message */
			got += rd; cap *= 2; buf = realloc(buf, cap);
			ok = ReadFile(pipe, buf + got, cap - got, &rd, 0);
		}
		if (!ok) break;
		rd += got;
		if (rd < sizeof(DREQ)) break;
		DREQ *q = (DREQ *)buf; BYTE *in = buf + sizeof *q;
		DREP *a = calloc(1, sizeof(DREP) + q->outLen); BYTE *out = (BYTE *)(a + 1);
		if (q->op == 1) {
			WCHAR name[64] = {0}; memcpy(name, in, q->inLen < 126 ? q->inLen : 126);
			if (!fo && env_driver_has_link(name)) { HCTX c = {0}; c.ev = CreateEventA(0, TRUE, FALSE, 0); fo = kern_open(&c); CloseHandle(c.ev); a->status = 0; }
			else a->status = 0xC0000034;   /* STATUS_OBJECT_NAME_NOT_FOUND */
		} else if (q->op == 2 && fo) {
			HCTX c = {0}; c.ev = CreateEventA(0, TRUE, FALSE, 0);
			a->status = sync_wait(&c, kern_ioctl(&c, fo, q->code, q->inLen ? in : 0, q->inLen, q->outLen ? out : 0, q->outLen));
			CloseHandle(c.ev); a->info = (DWORD)c.info;
			a->outLen = a->status >= 0 ? (a->info < q->outLen ? a->info : q->outLen) : 0;
			if ((q->code & 3) != 0) a->outLen = q->outLen;   /* direct I/O: whole buffer */
		} else if (q->op == 3 && fo) {
			HCTX *c = calloc(1, sizeof *c); c->ev = CreateEventA(0, TRUE, FALSE, 0);
			LONG st = kern_write(c, fo, in, q->inLen);
			a->status = sync_wait(c, st); a->info = (DWORD)c->info; CloseHandle(c->ev); free(c);
		} else a->status = 0xC0000010;   /* STATUS_INVALID_DEVICE_REQUEST */
		DWORD wr; ok = WriteFile(pipe, a, sizeof(DREP) + a->outLen, &wr, 0);
		free(a);
		if (!ok) break;
	}
	if (fo) { HCTX c1 = {0}, c2 = {0}; c1.ev = CreateEventA(0, TRUE, FALSE, 0); c2.ev = CreateEventA(0, TRUE, FALSE, 0); kern_close(&c1, &c2, fo); CloseHandle(c1.ev); CloseHandle(c2.ev); }
	DisconnectNamedPipe(pipe); CloseHandle(pipe); free(buf);
	if (caller) CloseHandle(caller);
	return 0;
}
static DWORD WINAPI server_thread(LPVOID p) {
	(void)p;
	for (;;) {
		HANDLE pipe = CreateNamedPipeW(env_device_pipe_name(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
			PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, 0);
		if (pipe == INVALID_HANDLE_VALUE) { env_log("[io] CreateNamedPipe failed %lu\n", GetLastError()); Sleep(1000); continue; }
		if (ConnectNamedPipe(pipe, 0) || GetLastError() == ERROR_PIPE_CONNECTED) {
			HANDLE t = CreateThread(0, 1 << 20, conn_thread, pipe, STACK_SIZE_PARAM_IS_A_RESERVATION, 0);
			if (t) CloseHandle(t); else CloseHandle(pipe);
		} else CloseHandle(pipe);
	}
	return 0;
}
int env_device_server_start(void) {
	if (g_callerTls == TLS_OUT_OF_INDEXES) g_callerTls = TlsAlloc();
	HANDLE t = CreateThread(0, 1 << 18, server_thread, 0, STACK_SIZE_PARAM_IS_A_RESERVATION, 0);
	if (!t) return 0;
	CloseHandle(t);
	env_log("[io] device server on %ls\n", env_device_pipe_name());
	return 1;
}
