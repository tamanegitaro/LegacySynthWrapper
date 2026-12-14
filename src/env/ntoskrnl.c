/*
 * ntoskrnl.c - user-mode kernel for hosting a WDM driver (Legacy Synth Wrapper emulation layer)
 *
 * Same idea as Wine's dlls/ntoskrnl.exe: the kernel-mode driver image is loaded into a user process
 * and the kernel functions it imports are implemented here on top of Win32. IRPs are built and
 * dispatched as described in the Windows Driver Kit documentation (IRP, IO_STACK_LOCATION,
 * METHOD_BUFFERED / METHOD_xx_DIRECT, DO_BUFFERED_IO / DO_DIRECT_IO). Only the functions the hosted
 * driver actually imports are provided; any other import is reported by the loader.
 * Privileged instructions executed by the driver are emulated by instr.c (from Wine).
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 * SPDX-License-Identifier: LGPL-2.1-or-later   (see env.h and LICENSES/LGPL-2.1.txt)
 */
#include <ddk/wdm.h>

// ---- services provided by host.c (Win32 side) ----
extern void *w32_alloc(SIZE_T n);
extern void w32_free(void *p);
extern void w32_lock(void);
extern void w32_unlock(void);
extern void w32_irp_done(void *ctx, LONG status, ULONG_PTR info);
extern void *w32_dup_event(HANDLE h);   // returns owned handle
extern void w32_set_event(void *h);
extern void w32_reset_event(void *h);
extern void w32_close(void *h);
extern LONGLONG w32_qpc(LONGLONG *freq);
extern void w32_log(const char *fmt, ...);

static DRIVER_OBJECT drvObj;
static DRIVER_EXTENSION drvExt;
static PDEVICE_OBJECT theDev;
static UNICODE_STRING regPath;

// ---------- kernel API stubs ----------
static VOID NTAPI k_RtlInitUnicodeString(PUNICODE_STRING d, PCWSTR s) {
	USHORT n = 0; if (s) while (s[n]) n++;
	d->Buffer = (PWSTR)s; d->Length = n * 2; d->MaximumLength = s ? n * 2 + 2 : 0;
}
static PVOID NTAPI k_ExAllocatePoolWithTag(POOL_TYPE t, SIZE_T n, ULONG tag) { (void)t; (void)tag; return w32_alloc(n ? n : 1); }
static VOID NTAPI k_ExFreePool(PVOID p) { w32_free(p); }
static NTSTATUS NTAPI k_IoCreateDevice(PDRIVER_OBJECT drv, ULONG ext, PUNICODE_STRING name, DEVICE_TYPE type, ULONG ch, BOOLEAN excl, PDEVICE_OBJECT *out) {
	(void)name; (void)ch; (void)excl;
	PDEVICE_OBJECT d = w32_alloc(sizeof(DEVICE_OBJECT) + ext);
	d->Type = 3; d->Size = sizeof(DEVICE_OBJECT) + ext; d->ReferenceCount = 1;
	d->DriverObject = drv; d->DeviceExtension = ext ? (PVOID)(d + 1) : NULL;
	d->DeviceType = type; d->StackSize = 1; d->Flags = DO_DEVICE_INITIALIZING;
	d->NextDevice = drv->DeviceObject; drv->DeviceObject = d;
	if (!theDev) theDev = d;
	*out = d;
	w32_log("[kern] IoCreateDevice ext=%lu type=%lx\n", ext, type);
	return STATUS_SUCCESS;
}
static VOID NTAPI k_IoDeleteDevice(PDEVICE_OBJECT d) { if (d == theDev) theDev = NULL; }
/* symbolic links: \\DosDevices\\X or \\??\\X makes the device reachable as \\.\\X (Win32 device namespace) */
static WCHAR links[8][64]; static int nlinks;
static int wcmpi(const WCHAR *a, const WCHAR *b) {
	for (;; a++, b++) { WCHAR x = *a >= L'a' && *a <= L'z' ? *a - 32 : *a, y = *b >= L'a' && *b <= L'z' ? *b - 32 : *b; if (x != y) return 1; if (!x) return 0; }
}
static void link_name(PUNICODE_STRING a, WCHAR *out) {
	int n = a->Length / 2, s = n; out[0] = 0;
	while (s > 0 && a->Buffer[s - 1] != L'\\') s--;
	int k = 0; for (int i = s; i < n && k < 63; i++) out[k++] = a->Buffer[i]; out[k] = 0;
}
static NTSTATUS NTAPI k_IoCreateSymbolicLink(PUNICODE_STRING a, PUNICODE_STRING b) {
	(void)b;
	if (nlinks < 8) { link_name(a, links[nlinks]); w32_log("[kern] IoCreateSymbolicLink -> \\\\.\\%ls\n", links[nlinks]); nlinks++; }
	return STATUS_SUCCESS;
}
static NTSTATUS NTAPI k_IoDeleteSymbolicLink(PUNICODE_STRING a) {
	WCHAR n[64]; link_name(a, n);
	for (int i = 0; i < nlinks; i++) if (!wcmpi(links[i], n)) { links[i][0] = 0; }
	return STATUS_SUCCESS;
}
int env_driver_has_link(const WCHAR *dosName) { for (int i = 0; i < nlinks; i++) if (links[i][0] && !wcmpi(links[i], dosName)) return 1; return 0; }
static NTSTATUS NTAPI k_ZwClose(HANDLE h) { (void)h; return STATUS_SUCCESS; }
static PVOID NTAPI k_MmMapLockedPages(PMDL m, KPROCESSOR_MODE mode) { (void)mode; return (PUCHAR)m->StartVa + m->ByteOffset; }
static VOID NTAPI k_IoAcquireCancelSpinLock(PKIRQL irql) { w32_lock(); *irql = 0; }
static VOID NTAPI k_IoReleaseCancelSpinLock(KIRQL irql) { (void)irql; w32_unlock(); }
static LONG __attribute__((fastcall)) k_InterlockedExchange(volatile LONG *t, LONG v) { return __sync_lock_test_and_set(t, v); }

// event objects referenced from user handles
typedef struct { ULONG magic; LONG ref; void *h; } KEV;
static POBJECT_TYPE evType = (POBJECT_TYPE)0x45564E54; // any non-null token
static POBJECT_TYPE *k_ExEventObjectType = &evType;
static NTSTATUS NTAPI k_ObReferenceObjectByHandle(HANDLE h, ACCESS_MASK acc, POBJECT_TYPE type, KPROCESSOR_MODE mode, PVOID *obj, PVOID info) {
	(void)acc; (void)type; (void)mode; (void)info;
	void *dup = w32_dup_event(h);
	if (!dup) return STATUS_INVALID_HANDLE;
	KEV *e = w32_alloc(sizeof(KEV)); e->magic = 0x4B455631; e->ref = 1; e->h = dup;
	*obj = e;
	return STATUS_SUCCESS;
}
static LONG_PTR __attribute__((fastcall)) k_ObfDereferenceObject(PVOID o) {
	KEV *e = o; if (e && e->magic == 0x4B455631 && __sync_sub_and_fetch(&e->ref, 1) == 0) { w32_close(e->h); e->magic = 0; w32_free(e); }
	return 0;
}
static LONG NTAPI k_KeSetEvent(PRKEVENT ev, KPRIORITY inc, BOOLEAN wait) { (void)inc; (void)wait; KEV *e = (KEV *)ev; if (e->magic == 0x4B455631) w32_set_event(e->h); return 0; }
static VOID NTAPI k_KeClearEvent(PRKEVENT ev) { KEV *e = (KEV *)ev; if (e->magic == 0x4B455631) w32_reset_event(e->h); }
static LARGE_INTEGER NTAPI k_KeQueryPerformanceCounter(PLARGE_INTEGER f) { LARGE_INTEGER r; LONGLONG fr; r.QuadPart = w32_qpc(&fr); if (f) f->QuadPart = fr; return r; }

// IRP context lives just before the IRP
typedef struct { void *hostCtx; int method; PVOID outUser; ULONG outLen; PVOID sysBuf; PMDL mdl; int done; LONG status; ULONG_PTR info; } IRPCTX;
#define CTX(irp) (((IRPCTX *)(irp)) - 1)

static VOID __attribute__((fastcall)) k_IofCompleteRequest(PIRP irp, CCHAR boost) {
	(void)boost;
	IRPCTX *c = CTX(irp);
	PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
	ULONG_PTR info = irp->IoStatus.Information;
	if (sl->MajorFunction == IRP_MJ_DEVICE_CONTROL && c->method == METHOD_BUFFERED && c->outUser && NT_SUCCESS(irp->IoStatus.Status)) {
		ULONG n = info < c->outLen ? (ULONG)info : c->outLen;
		__builtin_memcpy(c->outUser, c->sysBuf, n);
	}
	LONG status = irp->IoStatus.Status;
	void *hc = c->hostCtx;
	if (c->sysBuf) w32_free(c->sysBuf);
	if (c->mdl) w32_free(c->mdl);
	w32_free(c);
	w32_irp_done(hc, status, info);
}

static NTSTATUS NTAPI k_InvalidRequest(PDEVICE_OBJECT d, PIRP irp) {
	(void)d; irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST; irp->IoStatus.Information = 0;
	k_IofCompleteRequest(irp, 0); return STATUS_INVALID_DEVICE_REQUEST;
}

// name -> stub table
struct imp { const char *name; void *fn; };
static struct imp imps[] = {
	{"RtlInitUnicodeString", k_RtlInitUnicodeString}, {"ExAllocatePoolWithTag", k_ExAllocatePoolWithTag},
	{"ExFreePool", k_ExFreePool}, {"IoCreateDevice", k_IoCreateDevice}, {"IoDeleteDevice", k_IoDeleteDevice},
	{"IoCreateSymbolicLink", k_IoCreateSymbolicLink}, {"IoDeleteSymbolicLink", k_IoDeleteSymbolicLink},
	{"ZwClose", k_ZwClose}, {"MmMapLockedPages", k_MmMapLockedPages},
	{"IoAcquireCancelSpinLock", k_IoAcquireCancelSpinLock}, {"IoReleaseCancelSpinLock", k_IoReleaseCancelSpinLock},
	{"InterlockedExchange", k_InterlockedExchange}, {"ExEventObjectType", &k_ExEventObjectType},
	{"ObReferenceObjectByHandle", k_ObReferenceObjectByHandle}, {"ObfDereferenceObject", k_ObfDereferenceObject},
	{"KeSetEvent", k_KeSetEvent}, {"KeClearEvent", k_KeClearEvent}, {"IofCompleteRequest", k_IofCompleteRequest},
	{"KeQueryPerformanceCounter", k_KeQueryPerformanceCounter},
	{0, 0}};

void *kern_resolve(const char *name) {
	for (int i = 0; imps[i].name; i++) {
		const char *a = imps[i].name, *b = name;
		while (*a && *a == *b) a++, b++;
		if (!*a && !*b) return imps[i].fn;
	}
	return 0;
}

typedef NTSTATUS (NTAPI *DRVENTRY)(PDRIVER_OBJECT, PUNICODE_STRING);
static WCHAR regPathStr[160], drvName[80];
/* DriverEntry gets \Driver\<service> and the service's registry path, as the I/O manager passes them */
LONG kern_start(void *entry, void *imageBase, ULONG imageSize, const WCHAR *service) {
	const WCHAR *p1 = L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\", *p2 = L"\\Driver\\";
	int k = 0; for (const WCHAR *p = p1; *p; p++) regPathStr[k++] = *p; for (const WCHAR *p = service; *p && k < 158; p++) regPathStr[k++] = *p; regPathStr[k] = 0;
	k = 0; for (const WCHAR *p = p2; *p; p++) drvName[k++] = *p; for (const WCHAR *p = service; *p && k < 78; p++) drvName[k++] = *p; drvName[k] = 0;
	for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) drvObj.MajorFunction[i] = k_InvalidRequest;
	drvObj.Type = 4; drvObj.Size = sizeof drvObj;
	drvObj.DriverStart = imageBase; drvObj.DriverSize = imageSize;
	drvObj.DriverExtension = &drvExt; drvExt.DriverObject = &drvObj;
	k_RtlInitUnicodeString(&drvObj.DriverName, drvName);
	k_RtlInitUnicodeString(&regPath, regPathStr);
	NTSTATUS st = ((DRVENTRY)entry)(&drvObj, &regPath);
	if (theDev) theDev->Flags &= ~DO_DEVICE_INITIALIZING;
	w32_log("[kern] DriverEntry(%ls) -> %08lx, device flags %lx\n", drvName, st, theDev ? theDev->Flags : 0);
	return st;
}

static PIRP mkirp(void *hostCtx, PFILE_OBJECT fo, UCHAR major) {
	SIZE_T sz = sizeof(IRPCTX) + sizeof(IRP) + 2 * sizeof(IO_STACK_LOCATION);
	IRPCTX *c = w32_alloc(sz);
	PIRP irp = (PIRP)(c + 1);
	c->hostCtx = hostCtx;
	irp->Type = 6; irp->Size = sizeof(IRP) + 2 * sizeof(IO_STACK_LOCATION);
	irp->StackCount = 2; irp->CurrentLocation = 2;
	PIO_STACK_LOCATION stk = (PIO_STACK_LOCATION)(irp + 1);
	irp->Tail.Overlay.CurrentStackLocation = stk + 1;
	irp->RequestorMode = UserMode;
	irp->Tail.Overlay.OriginalFileObject = fo;
	irp->Tail.Overlay.Thread = (PETHREAD)(ULONG_PTR)1;
	PIO_STACK_LOCATION sl = stk + 1;
	sl->MajorFunction = major; sl->DeviceObject = theDev; sl->FileObject = fo;
	return irp;
}

static LONG dispatch(PIRP irp, int *done, ULONG_PTR *info) {
	PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
	IRPCTX *c = CTX(irp);
	NTSTATUS st = drvObj.MajorFunction[sl->MajorFunction](theDev, irp);
	// NB: c may be freed if completed; caller tracks completion via hostCtx
	(void)c; (void)done; (void)info;
	return st;
}

void *kern_open(void *hostCtx) {
	PFILE_OBJECT fo = w32_alloc(sizeof(FILE_OBJECT));
	fo->Type = 5; fo->Size = sizeof(FILE_OBJECT); fo->DeviceObject = theDev;
	PIRP irp = mkirp(hostCtx, fo, IRP_MJ_CREATE);
	LONG st = dispatch(irp, 0, 0);
	w32_log("[kern] IRP_MJ_CREATE -> %08lx\n", st);
	return fo;
}
LONG kern_close(void *hostCtx1, void *hostCtx2, void *fo) {
	PIRP irp = mkirp(hostCtx1, fo, IRP_MJ_CLEANUP);
	dispatch(irp, 0, 0);
	irp = mkirp(hostCtx2, fo, IRP_MJ_CLOSE);
	return dispatch(irp, 0, 0);
}

extern int w32_readable(const void *p, unsigned long n);
#define readable w32_readable
LONG kern_ioctl(void *hostCtx, void *fo, ULONG code, void *in, ULONG inLen, void *out, ULONG outLen) {
	/* the I/O manager captures the caller's input buffer and fails the request with STATUS_ACCESS_VIOLATION when it
	   cannot be read (the driver never sees it); the caller's DeviceIoControl returns FALSE */
	if (in && inLen && (code & 3) != METHOD_NEITHER && !readable(in, inLen)) {
		static volatile long n; if (__sync_add_and_fetch(&n, 1) <= 20) w32_log("[kern] ioctl %08lx: input buffer %p (%lu bytes) cannot be read - request failed\n", code, in, inLen);
		return 0xC0000005L;
	}
	PIRP irp = mkirp(hostCtx, fo, IRP_MJ_DEVICE_CONTROL);
	IRPCTX *c = CTX(irp);
	PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
	sl->Parameters.DeviceIoControl.IoControlCode = code;
	sl->Parameters.DeviceIoControl.InputBufferLength = inLen;
	sl->Parameters.DeviceIoControl.OutputBufferLength = outLen;
	int method = code & 3; c->method = method;
	if (method == METHOD_BUFFERED) {
		ULONG n = inLen > outLen ? inLen : outLen;
		c->sysBuf = w32_alloc(n ? n : 1);
		if (in && inLen) __builtin_memcpy(c->sysBuf, in, inLen);
		irp->AssociatedIrp.SystemBuffer = c->sysBuf; c->outUser = out; c->outLen = outLen;
	} else if (method == METHOD_IN_DIRECT || method == METHOD_OUT_DIRECT) {
		if (inLen) { c->sysBuf = w32_alloc(inLen); __builtin_memcpy(c->sysBuf, in, inLen); }
		irp->AssociatedIrp.SystemBuffer = c->sysBuf;
		if (out && outLen) {
			PMDL m = w32_alloc(sizeof(MDL) + 64);
			m->Size = sizeof(MDL); m->MdlFlags = MDL_PAGES_LOCKED;
			m->StartVa = (PVOID)((ULONG_PTR)out & ~0xFFFUL); m->ByteOffset = (ULONG)((ULONG_PTR)out & 0xFFF);
			m->ByteCount = outLen; m->MappedSystemVa = out;
			irp->MdlAddress = m; c->mdl = m;
		}
	} else {
		sl->Parameters.DeviceIoControl.Type3InputBuffer = in;
		irp->UserBuffer = out;
	}
	return dispatch(irp, 0, 0);
}

LONG kern_write(void *hostCtx, void *fo, void *buf, ULONG len) {
	if (buf && len && (theDev->Flags & DO_BUFFERED_IO) && !readable(buf, len)) { w32_log("[kern] write: buffer %p (%lu bytes) cannot be read - request failed\n", buf, len); return 0xC0000005L; }
	PIRP irp = mkirp(hostCtx, fo, IRP_MJ_WRITE);
	IRPCTX *c = CTX(irp);
	PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(irp);
	sl->Parameters.Write.Length = len;
	if (theDev->Flags & DO_BUFFERED_IO) {
		c->sysBuf = w32_alloc(len ? len : 1); __builtin_memcpy(c->sysBuf, buf, len);
		irp->AssociatedIrp.SystemBuffer = c->sysBuf;
	} else if (theDev->Flags & DO_DIRECT_IO) {
		PMDL m = w32_alloc(sizeof(MDL) + 64);
		m->Size = sizeof(MDL); m->MdlFlags = MDL_PAGES_LOCKED;
		m->StartVa = (PVOID)((ULONG_PTR)buf & ~0xFFFUL); m->ByteOffset = (ULONG)((ULONG_PTR)buf & 0xFFF);
		m->ByteCount = len; m->MappedSystemVa = buf;
		irp->MdlAddress = m; c->mdl = m;
	} else irp->UserBuffer = buf;
	return dispatch(irp, 0, 0);
}
ULONG kern_devflags(void) { return theDev ? theDev->Flags : 0; }
