#!/bin/bash
# Quick compile check of the PS3 units with the Cell SDK compiler (run under msys64 bash).
R=/C/Users/Usuario/Downloads/LuigisMansion-X360
S=$R/Reference/sms-xenon-languages/sms-xenon-source
CXX=/C/usr/local/cell/host-win32/ppu/bin/ppu-lv2-g++.exe
FLAGS="-c -DLM_PS3 -DTARGET_PC -DGEKKO -I$R/Source/ps3/shim -I$R/Source/thirdparty/sms_gx/platform/gx/include -I$R/Source/thirdparty/sms_gx/platform/gx/port_include -I$S/src/port_include -I$S/decomp/libs/dolphin/include -I$S/src -I$R/Source/thirdparty/sms_gx/platform/gx/src -I$R/Source/runtime -I$R/Source/gxrsx"
mkdir -p /tmp/lmps3
for f in "$@"; do
  n=$(basename "$f" .cpp)
  $CXX $FLAGS "$R/$f" -o "/tmp/lmps3/$n.o" 2>"/tmp/lmps3/$n.err"
  rc=$?
  echo "$n exit=$rc"
  grep -m 8 "error" "/tmp/lmps3/$n.err" || true
done
