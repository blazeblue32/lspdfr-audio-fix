#!/bin/sh
# Builds LSPDFRAudioFix.asi next to this script with a 64-bit MinGW-w64 GCC.
# Set CC to use a compiler with a different name.
cd "$(dirname "$0")" || exit 1
exec "${CC:-x86_64-w64-mingw32-gcc}" -O2 -Wall -Wextra -shared -static -s \
    -o LSPDFRAudioFix.asi LSPDFRAudioFix.c -ldxguid -luuid
