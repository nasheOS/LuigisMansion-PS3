#!/bin/bash
# Full PS3 build (msys64 bash): CELL_SDK=/C/usr/local/cell make -j4, errors only.
cd "$(dirname "$0")" || exit 1
export CELL_SDK=${CELL_SDK:-/C/usr/local/cell}
make -j4 > /tmp/lmbuild.log 2>&1
rc=$?
echo "make rc=$rc"
grep -E "error:|undefined" /tmp/lmbuild.log | head -40
tail -3 /tmp/lmbuild.log
ls -la lm_ps3.elf lm_ps3.self 2>/dev/null || true
exit $rc
