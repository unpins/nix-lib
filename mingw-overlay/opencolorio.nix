# opencolorio cross-mingw: with UNICODE the file path is a std::wstring, and
# only MSVC's STL has an ifstream constructor taking one; libc++ takes the
# wchar_t pointer. OpenColorABI.h declares the API dllimport unless
# OpenColorIO_SKIP_IMPORTS; OpenColorIO.pc lacks it.
{ lib }:
self: super:
super.opencolorio.overrideAttrs (oa: {
  postPatch = (oa.postPatch or "") + ''
    substituteInPlace src/OpenColorIO/transforms/FileTransform.cpp \
      --replace-fail 'Platform::filenameToUTF(filepath), mode));' 'Platform::filenameToUTF(filepath).c_str(), mode));'
  '';
  postFixup = (oa.postFixup or "")
    + lib.withPcCflags "-DOpenColorIO_SKIP_IMPORTS" "$out/lib/pkgconfig/OpenColorIO.pc";
})
