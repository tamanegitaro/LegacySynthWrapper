/*
 * env.h - Legacy Synth Wrapper emulation layer
 *
 * A small, Wine-style compatibility layer that lets 32-bit Windows 9x/2000/XP era software
 * (a WDM kernel-mode driver, its MME user-mode driver and the programs that use them) run
 * unmodified on Windows 10/11, by providing the pieces of the old system that are missing:
 *   - a user-mode "ntoskrnl" that hosts the kernel driver (as Wine's ntoskrnl.exe does),
 *   - an I/O manager that routes CreateFile/DeviceIoControl/WriteFileEx on the driver's
 *     device names to that driver, in the same process or from other processes,
 *   - a PE loader with a preloader (address range reservation) and import binding,
 *   - an MME driver host (the part of winmm that loads drivers and sends DRV_xxx messages),
 *   - per-program Windows version reporting, like winecfg's "Windows version".
 * No file of the hosted software is modified; nothing is patched in memory.
 *
 * Copyright (C) 2026 Legacy Synth Wrapper contributors
 *
 * This library is free software; you can redistribute it and/or modify it under the terms of
 * the GNU Lesser General Public License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 * This library is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU Lesser General Public License (LICENSES/LGPL-2.1.txt) for more details.
 */
#pragma once
#include <windows.h>
#include <stdio.h>
#include <mmsystem.h>

#define ENV_VERSION "1.1.7"

/* ---- logging ---- */
extern FILE *env_logf;
extern int env_verbose;          /* 0 quiet, 1 normal, 2 detailed */
extern volatile int env_relay;   /* 1: log every imported call (like Wine's WINEDEBUG=+relay) */
void env_log(const char *fmt, ...);
void env_trace(const char *fmt, ...);

/* ---- instr.c (from Wine) ---- */
DWORD env_emulate_instruction(EXCEPTION_RECORD *rec, CONTEXT *context);

/* ---- loader.c ---- */
typedef void *(*ENV_RESOLVER)(const char *dll, const char *name, WORD ord);
void env_add_search_dir(const char *dir);
BYTE *env_map_image(const char *path, ENV_RESOLVER res, DWORD *sizeOut);   /* map + relocate + bind */
BYTE *env_map_driver_image(const char *path, ENV_RESOLVER res, DWORD *sizeOut);
void *env_export(BYTE *base, const char *name);
void *env_export_ord(BYTE *base, WORD ord);
BYTE *env_load_library(const char *name);       /* LoadLibrary inside the layer (runs DllMain), 0 if not a local module */
BYTE *env_program_base(void);
const char *env_program_path(void);
void env_bind_process(void);                     /* bind the program's (and its local DLLs') imports */
int env_wait_program_idle(DWORD ms);            /* like WaitForInputIdle: program reached its message loop */
int env_launch_attached(const char *exe, const char *args, const char *dir, const char *layerDll, const char *const *vars, PROCESS_INFORMATION *out);
void env_override(const char *dll, const char *name, void *fn);   /* extra import binding */
void *env_bind(const char *dll, const char *name, WORD ord);       /* the layer's import resolver */
void env_set_winver(const char *id);             /* "xp" (default), "2k", "nt4", "98", "95", "host" */
typedef void (*ENV_EXIT_HANDLER)(UINT code);
void env_set_exit_handler(ENV_EXIT_HANDLER h);   /* ExitProcess of the hosted program */
typedef int (*ENV_SPAWN_HANDLER)(const char *cmdline, int show);   /* returns 1 if handled */
void env_set_spawn_handler(ENV_SPAWN_HANDLER h);  /* WinExec/CreateProcess/ShellExecute of the hosted program */

/* ---- ntoskrnl.c ---- */
LONG env_start_driver(const char *sysPath, const char *serviceName);
int env_driver_has_link(const WCHAR *dosName);   /* e.g. L"VSC" for \\.\VSC */
void *kern_open(void *hostCtx);
LONG kern_close(void *c1, void *c2, void *fo);
LONG kern_ioctl(void *hostCtx, void *fo, ULONG code, void *in, ULONG inLen, void *out, ULONG outLen);
LONG kern_write(void *hostCtx, void *fo, void *buf, ULONG len);
void *kern_resolve(const char *name);

/* ---- iomgr.c ---- */
void env_iomgr_init(int remote);                 /* remote: the driver lives in the host process */
int env_device_server_start(void);              /* host: serve device I/O for other processes */
const WCHAR *env_device_pipe_name(void);

/* ---- gdi_dpi.c ---- */
void env_dpi_shim_install(void);

/* ---- mmdrv.c ---- */
void env_mme_hooks(void);                        /* winmm functions an MME driver calls (before binding) */
void env_wave_hooks(void);
void env_dsound_hooks(void);                     /* dsound.c: the same for VSC's DirectSound output */
void env_audio_watch(void);                      /* waveout.c: Windows' playback device notifications */
extern volatile LONG g_defChanged;               /* bumped by them */                       /* waveout.c: VSC's wave output follows the default playback device */
int env_mme_load(const char *driverDll);         /* like winmm: DRV_LOAD, DRV_ENABLE, DRV_OPEN, DRVM_INIT */
int env_mme_open(void);                          /* MODM_OPEN with CALLBACK_NULL */
void env_mme_short(DWORD m);
void env_mme_long(BYTE *d, DWORD n);
void env_mme_reset(void);                       /* MODM_RESET of the host's instance */
int env_mme_is_open(void);
void env_mme_close_main(void);                  /* close the host's instance (the driver stays loaded) */
DWORD_PTR env_mme_open_port(void);               /* MODM_OPEN: a new instance, 0 on failure */
void env_mme_send(DWORD_PTR port, DWORD m);
void env_mme_sysex(DWORD_PTR port, BYTE *d, DWORD n);
void env_mme_close_port(DWORD_PTR port);          /* MODM_RESET + MODM_CLOSE */
void env_mme_close(void);
void env_mme_caps(MIDIOUTCAPSW *c);
void env_pump(DWORD ms);
