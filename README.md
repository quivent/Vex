```text
  ██╗   ██╗███████╗██╗  ██╗
  ██║   ██║██╔════╝╚██╗██╔╝
  ██║   ██║█████╗   ╚███╔╝
  ╚██╗ ██╔╝██╔══╝   ██╔██╗
   ╚████╔╝ ███████╗██╔╝ ██╗
    ╚═══╝  ╚══════╝╚═╝  ╚═╝
   Standalone C11 JavaScript Engine
```

# Vex

Vex is a standalone JavaScript engine written in C11 with zero third-party dependencies. It implements the JavaScriptCore C API (`include/JavaScriptCore/`) for macOS, Linux, and Windows.

## Building

```sh
# macOS
cc -std=c11 -O2 -o vex tools/run.c *.c -lm -framework CoreFoundation

# Linux
cc -std=c11 -O2 -o vex tools/run.c *.c -lm

# Windows (x64 cross-build from macOS)
sh tools/build-windows.sh ./build/win
```

## Usage

```sh
./vex script.js
```

`VEX_JIT=0` disables JIT compilation; `VEX_JIT=1` is the default.

## Attribution

`dtoa.c` includes code ported from Victor Zverovich's `zmij` under the MIT license (notice preserved in file).
