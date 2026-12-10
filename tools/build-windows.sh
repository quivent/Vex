#!/bin/sh
# Builds the Vex runner and compile timer for Windows x64 on macOS: clang-cl and lld-link against the Windows SDK and CRT that
# cargo-xwin keeps in ~/Library/Caches/cargo-xwin/xwin. The CRT is linked
# statically, so vex.exe and compile-time.exe need nothing beside it.
#   sh tools/build-windows.sh OUTPUT_DIRECTORY
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
output=${1:?Provide an output directory}
xwin=${XWIN_CACHE:-$HOME/Library/Caches/cargo-xwin/xwin}
clang_cl=${CLANG_CL:-/opt/homebrew/opt/llvm/bin/clang-cl}
lld_link=${LLD_LINK:-$(command -v lld-link || echo /opt/homebrew/bin/lld-link)}
if [ ! -d "$xwin/sdk/include/um" ]; then
  PATH="$(dirname "$(rustup which rustc)"):$PATH" cargo xwin cache xwin >&2
fi
objects=$(mktemp -d)
trap 'rm -rf "$objects"' EXIT
flags="--target=x86_64-pc-windows-msvc /nologo /O2 /MT /W3 /Gy /GS /std:c11
  -imsvc $xwin/crt/include -imsvc $xwin/sdk/include/ucrt -imsvc $xwin/sdk/include/um -imsvc $xwin/sdk/include/shared
  -I$here/include /D_CRT_SECURE_NO_WARNINGS /D_CRT_NONSTDC_NO_DEPRECATE /D_WIN32_WINNT=0x0A00 -Wno-unused-parameter"
mkdir -p "$output"
pids=
for source in "$here"/*.c "$here/tools/run.c" "$here/tools/compile-time.c"; do
  "$clang_cl" $flags /c /Fo"$objects/$(basename "$source" .c).obj" -- "$source" & pids="$pids $!"
done
failed=0
for pid in $pids; do wait "$pid" || failed=1; done
[ "$failed" = 0 ] || { echo "A source failed to compile" >&2; exit 1; }
engine=$(ls "$objects"/*.obj | grep -v -e '/run.obj$' -e '/compile-time.obj$')
for tool in run compile-time; do
  outname=$tool
  [ "$tool" = run ] && outname=vex
  "$lld_link" /nologo /subsystem:console /stack:8388608 /out:"$output/$outname.exe" /opt:ref /opt:icf \
    /libpath:"$xwin/crt/lib/x86_64" /libpath:"$xwin/sdk/lib/um/x86_64" /libpath:"$xwin/sdk/lib/ucrt/x86_64" \
    "$objects/$tool.obj" $engine libcmt.lib libvcruntime.lib libucrt.lib oldnames.lib kernel32.lib advapi32.lib bcrypt.lib
done
ls -l "$output/vex.exe" "$output/compile-time.exe"
