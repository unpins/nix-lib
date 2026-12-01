_unpinsNoNls() {
  # gettext without NLS builds no libintl, yet its setup hook still adds -lintl.
  case "${pname-}" in gettext*) return 0 ;; esac
  # An explicit disable is left alone; an explicit enable (nixpkgs' nano,
  # glib) is overridden — the last flag wins in autoconf, meson and cmake.
  local w
  for w in ${configureFlags[*]-} ${mesonFlags[*]-} ${cmakeFlags[*]-}; do
    case "$w" in
      --disable-nls|--enable-nls=no|-Dnls=disabled|-Dnls=false|-DENABLE_NLS=OFF|-DENABLE_NLS=0|-DENABLE_NLS:BOOL=OFF) return 0 ;;
    esac
  done
  local f=${configureScript:-./configure}
  if [ -f "$f" ] && grep -q -e '--disable-nls' -e 'enable_nls' "$f"; then
    appendToVar configureFlags --disable-nls
  fi
  local m t
  for m in meson.options meson_options.txt; do
    [ -f "$m" ] || continue
    t=$(tr '\n' ' ' < "$m" | grep -o "option( *'nls'[^)]*" | grep -o "type *: *'[a-z]*'" || true)
    case "$t" in
      *feature*) appendToVar mesonFlags -Dnls=disabled ;;
      *boolean*) appendToVar mesonFlags -Dnls=false ;;
    esac
    break
  done
  if [ -f CMakeLists.txt ] && grep -q ENABLE_NLS CMakeLists.txt; then
    appendToVar cmakeFlags -DENABLE_NLS=OFF
  fi
}
preConfigureHooks+=(_unpinsNoNls)
