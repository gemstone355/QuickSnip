#!/bin/sh
set -e
P=x86_64-w64-mingw32-
${P}windres app.rc -O coff -o app.res
${P}g++ -std=c++17 -O3 -Wall -Wextra -Wno-missing-field-initializers -municode -mwindows -static -s QuickSnip.cpp app.res -o QuickSnip.exe \
  -ldwmapi -lgdiplus -lgdi32 -lshell32 -lole32 -luuid -ladvapi32 -loleaut32 -ltaskschd
