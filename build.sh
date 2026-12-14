#!/bin/sh
# Build Legacy Synth Wrapper on Linux (Ubuntu 24.04): needs gcc-mingw-w64-i686, gcc-mingw-w64-x86-64,
# libz-mingw-w64-dev, nsis, and unshield source (https://github.com/twogood/unshield) at $UNSHIELD.
# No Roland file is needed to build; none is included in the output.
set -e
UNSHIELD=$(cd "${UNSHIELD:-../unshield}" && pwd)   # absolute, because the script changes into build/
mkdir -p build/unsh && cd build
printf '#define UNSHIELD_API\n' > unsh/libunshield_export.h
mkdir -p unsh/lib && cat > unsh/lib/unshield_config.h <<'H'
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define SIZE_FORMAT "zu"
#define USE_OUR_OWN_MD5 1
H
for f in $UNSHIELD/lib/*.c $UNSHIELD/lib/md5/md5c.c; do i686-w64-mingw32-gcc -O2 -DUNSHIELD_STATIC_DEFINE -Iunsh -I$UNSHIELD/lib -I$UNSHIELD/lib/md5 -c $f -o unsh/$(basename $f .c).o; done
i686-w64-mingw32-ar rcs unsh/libunshield.a unsh/*.o
i686-w64-mingw32-windres ../res/app.rc -O coff -o vsc3res32.o
# emulation layer (LGPL-2.1-or-later, see LICENSES.txt): vscenv.dll is loaded into the VSC programs it runs
ENV="../src/env/loader.c ../src/env/iomgr.c ../src/env/ntoskrnl.c ../src/env/instr.c ../src/env/mmdrv.c ../src/env/waveout.c ../src/env/dsound.c ../src/env/gdi_dpi.c ../src/env/relay.S ../src/env/attach.c ../src/env/attach_main.c ../src/host.c ../src/mt32map.c ../src/appmidi.c"
i686-w64-mingw32-gcc -O2 -shared -Wl,--kill-at -Wl,--image-base,0x63000000 -Wl,--disable-dynamicbase -o vscenv.dll $ENV vsc3res32.o -lwinmm -luser32 -lshell32 -ladvapi32 -lshlwapi -lgdi32 -lole32 -static-libgcc
i686-w64-mingw32-gcc -O2 -mwindows -o vscsynth.exe ../src/vscsynth.c ../src/env/attach.c vsc3res32.o -luser32 -lshell32 -ladvapi32 -lshlwapi -lcomctl32
i686-w64-mingw32-gcc -O2 -mwindows -o vscrun.exe ../src/env/vscrun.c ../src/env/attach.c vsc3res32.o -luser32 -lshell32 -lshlwapi
i686-w64-mingw32-gcc -O2 -shared -o vscmidi_i686.dll ../src/vscmidi.c -Wl,--kill-at -lwinmm -ladvapi32 -static-libgcc
x86_64-w64-mingw32-gcc -O2 -shared -o vscmidi_x86_64.dll ../src/vscmidi.c -Wl,--kill-at -lwinmm -ladvapi32 -static-libgcc
i686-w64-mingw32-gcc -O2 -municode -I$UNSHIELD/lib -Iunsh -DUNSHIELD_STATIC_DEFINE -o vsc3setup.exe ../src/vsc3setup.c unsh/libunshield.a -lz -ladvapi32 -lshlwapi -lshell32 -luser32 -lgdi32 -static
for a in i686 x86_64; do $a-w64-mingw32-gcc -O2 -o testclient_$a.exe ../src/testclient.c -lwinmm; done
python3 -c "import sys; open('notice_utf16.txt','wb').write(b'\\xff\\xfe'+open('../doc/NOTICE.txt',encoding='utf-8-sig').read().replace('\\n','\\r\\n').encode('utf-16-le'))"
cd ../installer && makensis -V2 lsynwrap.nsi
