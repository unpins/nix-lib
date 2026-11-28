# lcevcdec cross-mingw: the win32 threads header uses EINVAL/ETIMEDOUT/EAGAIN
# without including <errno.h> (glibc/musl reach it through pthread.h).
{ lib }:
self: super:
super.lcevcdec.overrideAttrs (oa: {
  postPatch = (oa.postPatch or "") + ''
    sed -i '1i #include <errno.h>' src/common/include/LCEVC/common/detail/threads_win32.h
  '';
})
