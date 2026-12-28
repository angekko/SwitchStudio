#!/bin/bash
# Host tests for sys-studio: builds the real sources against the real libnx headers and a simulated console.
set -u
cd "$(dirname "$0")/../.."
ROOT=$PWD; NX=${DEVKITPRO:-/opt/devkitpro}/libnx/include
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
cp -r "$NX" "$B/nx"
sed -i 's|^static inline void\* armGetTls(void) {|void* sim_tls(void); static inline void* armGetTls(void) { return sim_tls(); }\nstatic inline void* sim_unused_tls(void) {|' "$B/nx/switch/arm/tls.h"
sed -i 's|^static inline u64 armGetSystemTick(void) {|u64 sim_tick(void); static inline u64 armGetSystemTick(void) { return sim_tick(); }\nstatic inline u64 sim_unused_tick(void) {|' "$B/nx/switch/arm/counter.h"
sed -i '/crypto\//d' "$B/nx/switch.h"   # ARM-only crypto helpers, unused here
CF="-std=gnu11 -g -O1 -D__SWITCH__ -isystem $ROOT/tests/sim/shim -isystem $B/nx -Icommon -Isysmodule/source -Wall -Wno-unused-function -Wno-unused-parameter -Wno-format-truncation -Wno-stringop-truncation"
SC=${*:-normal no_video late_frame open_fail write_error slow_sd stuck_sd sd_full live_closing boot_config no_usb_mitm diag mic_first}
gcc $CF tests/sim/sim_rec.c common/mkv_muxer.c common/studio_config.c common/mic_capture.c common/usb_mic.c \
    -Wl,--wrap=fclose -Wl,--wrap=fopen -Wl,--unresolved-symbols=report-all -o "$B/sim_rec" -lpthread -lm || exit 2
gcc $CF tests/sim/sim_mic.c -o "$B/sim_mic" -lpthread -lm || exit 2
gcc $CF tests/sim/sim_mitm.c -o "$B/sim_mitm" -lpthread || exit 2
pids=()
for s in $SC; do mkdir -p "$B/$s"; ( cd "$B/$s" && timeout 60 ../sim_rec "$s" > ../"$s".txt 2>&1 ) & pids+=($!); done
bad=0; for p in "${pids[@]}"; do wait "$p" || bad=1; done
for s in $SC; do cat "$B/$s.txt"; done
"$B/sim_mic" || bad=1
"$B/sim_mitm" || bad=1
[ $bad = 0 ] && echo "ALL SIMULATED CONSOLE TESTS PASSED" || echo "SOME SIMULATED CONSOLE TESTS FAILED"
exit $bad
