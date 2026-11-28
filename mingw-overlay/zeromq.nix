# zeromq cross-mingw:
# - _WIN32_WINNT comes from CMAKE_SYSTEM_VERSION, which a cross build leaves
#   unset, so it is defined empty and winnt.h can't parse it. Windows 10, the
#   project's floor (docs/platforms/mingw.md).
# - The ipc:// transport (AF_UNIX, afunix.h) is gated on _MSC_VER rather than
#   _WIN32, so mingw reaches for <sys/socket.h>; and on Windows it needs the
#   bundled wepoll poller, not select. The test suite (which can't run here)
#   has the same _MSC_VER gates.
# - zmq.h declares the API dllimport unless ZMQ_STATIC; libzmq.pc lacks it.
# - libzmq.pc requires libsodium; pkgsStatic propagates buildInputs, this set
#   does not.
# - libzmq.pc omits Winsock and IP Helper (ws2_32, iphlpapi) from Libs.private.
{ lib }:
self: super:
super.zeromq.overrideAttrs (oa: {
  propagatedBuildInputs = (oa.propagatedBuildInputs or [ ]) ++ (oa.buildInputs or [ ]);
  cmakeFlags = (oa.cmakeFlags or [ ]) ++ [ "-DZMQ_WIN32_WINNT=0x0A00" "-DPOLLER=epoll" "-DBUILD_TESTS=OFF" ];
  patches = (oa.patches or [ ]) ++ [ ./zeromq-ipc-win32.patch ];
  postFixup = (oa.postFixup or "")
    + lib.withPcCflags "-DZMQ_STATIC" "$out/lib/pkgconfig/libzmq.pc"
    + ''
      grep -q '^Libs.private:' $out/lib/pkgconfig/libzmq.pc
      sed -i 's|^Libs.private:.*|& -lws2_32 -liphlpapi|' $out/lib/pkgconfig/libzmq.pc
    '';
})
