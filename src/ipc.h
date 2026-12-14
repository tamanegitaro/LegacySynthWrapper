// ipc.h - shared definitions between vscmidi.dll (MIDI driver, x86/x64) and vscsynth.exe (x86 host)
#pragma once
#include <windows.h>

#define VSCW_PRODUCT        L"Legacy Synth Wrapper"
#define VSCW_REGKEY         L"Software\\LegacySynthWrapper"           // HKLM (both views) / HKCU (user settings)
#define VSCW_MAP_NAME       L"Local\\VSC3W_MidiRing_v1"
#define VSCW_MUTEX_NAME     L"Local\\VSC3W_MidiWriter_v1"
#define VSCW_EVENT_NAME     L"Local\\VSC3W_MidiEvent_v1"
#define VSCW_HOST_MUTEX     L"Local\\VSC3W_HostInstance_v1"
#define VSCW_QUIT_EVENT     L"Local\\VSC3W_Quit_v1"
#define VSCW_SWITCH_MUTEX   L"Local\\VSC3W_Switch_v1"  // exists while the host moves to the VSC panel
#define VSCW_SETUP_EVENT    L"Local\\VSC3W_Setup_v1"   // ask the host to open VSC's settings applet
#define VSCW_CONFIG_EVENT   L"Local\\VSC3W_Config_v1"  // Legacy Synth Wrapper settings changed
#define VSCW_HOST_EXE       L"vscsynth.exe"

#define VSCW_RING_SIZE      (512 * 1024)
#define VSCW_MAGIC          0x56534333u   // 'VSC3'

// record types
#define VSCW_REC_SHORT  1   // payload: DWORD midi message
#define VSCW_REC_LONG   2   // payload: SysEx bytes
#define VSCW_REC_OPEN   3   // payload: DWORD pid   (a client opened this port)
#define VSCW_REC_CLOSE  4   // payload: DWORD pid
#define VSCW_REC_RESET  5   // payload: none        (MODM_RESET: all notes off)

// ports (MIDI devices exposed by the driver)
#define VSCW_PORT_GS    0   // "VSC3"            : pass-through
#define VSCW_PORT_MT32  1   // "VSC3 (MT-32 map)": MT-32 -> GS CM-64 map translation
#define VSCW_NUM_PORTS  2

#pragma pack(push, 1)
typedef struct {
	DWORD magic;
	DWORD size;            // ring data size
	volatile LONG wpos;    // write offset (monotonic, mod size)
	volatile LONG rpos;    // read offset  (monotonic, mod size)
	DWORD hostPid;
	volatile LONG ready;   // 1 when synth is initialised and accepting data
	DWORD dropped;         // records dropped because ring was full
	BYTE reserved[36];
	BYTE data[VSCW_RING_SIZE];
} VSCW_RING;
typedef struct {
	WORD len;      // payload length
	BYTE type;
	BYTE port;
} VSCW_REC;
#pragma pack(pop)

// Write one record. Caller must hold the writer mutex. Returns FALSE if ring is full.
static inline BOOL vscw_ring_put(VSCW_RING *r, BYTE type, BYTE port, const void *payload, WORD len) {
	LONG used = r->wpos - r->rpos;
	DWORD need = sizeof(VSCW_REC) + len;
	if ((DWORD)used + need > r->size) { r->dropped++; return FALSE; }
	VSCW_REC h = { len, type, port };
	const BYTE *src[2] = { (const BYTE *)&h, (const BYTE *)payload };
	DWORD lens[2] = { sizeof h, len };
	DWORD w = (DWORD)r->wpos;
	for (int k = 0; k < 2; k++)
		for (DWORD i = 0; i < lens[k]; i++) r->data[(w++) % r->size] = src[k][i];
	MemoryBarrier();
	r->wpos = (LONG)w;
	return TRUE;
}
