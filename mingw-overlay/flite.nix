# flite cross-mingw:
# - configure's mingw case hardcodes the `i386-mingw32-` toolchain (and
#   `-shared` in CFLAGS); keep the cross stdenv's tools.
# - tools/ (voice-building programs, never installed) `#define const` before
#   <windows.h>, which breaks the intrinsics headers it pulls.
# - The snprintf shim and the `__inline` ts_utf8_sequence_length are MSVC
#   workarounds gated on _WIN32; under C99 inline rules neither gets an
#   external definition, so libflite.a leaves both undefined.
# - The linker names the programs *.exe; install them under that name.
{ lib }:
self: super:
super.flite.overrideAttrs (oa: {
  postPatch = (oa.postPatch or "") + ''
    sed -i -e '/MINGWPREF="i386-mingw32-"/,/NM="''${MINGWPREF}nm"/{/MINGWPREF\|CC=\|RANLIB=\|AR=\|WINDRES=\|DLLTOOL=\|DLLWRAP=\|NM=/d}' \
      -e 's/-DCST_NO_SOCKETS -DUNDER_WINDOWS -DWIN32 -shared"/-DCST_NO_SOCKETS -DUNDER_WINDOWS -DWIN32"/' configure
    substituteInPlace Makefile --replace-fail 'HOST_ONLY_DIRS = tools main' 'HOST_ONLY_DIRS = main'
    substituteInPlace include/cst_file.h --replace-fail $'#ifdef _WIN32\n#define snprintf c99_snprintf' \
      $'#ifdef _MSC_VER\n#define snprintf c99_snprintf'
    substituteInPlace include/cst_tokenstream.h --replace-fail $'#ifdef _WIN32\n__inline int ts_utf8_sequence_length' \
      $'#ifdef _MSC_VER\n__inline int ts_utf8_sequence_length'
    substituteInPlace src/utils/cst_tokenstream.c --replace-fail $' #ifdef _WIN32\n __inline int ts_utf8_sequence_length' \
      $' #ifdef _MSC_VER\n __inline int ts_utf8_sequence_length'
    substituteInPlace main/Makefile \
      --replace-fail '$(BINDIR)/flite $(DESTDIR)' '$(BINDIR)/flite.exe $(DESTDIR)' \
      --replace-fail '$(BINDIR)/flite_$$i $(DESTDIR)' '$(BINDIR)/flite_$$i.exe $(DESTDIR)' \
      --replace-fail '$(BINDIR)/flite_time $(DESTDIR)' '$(BINDIR)/flite_time.exe $(DESTDIR)'
  '';
})
