#!/bin/bash
# Host tests for sys-studio: builds the real sources against the real libnx headers and a simulated console.
set -u
pids=()
cd "$(dirname "$0")/../.."
ROOT=$PWD; NX=${DEVKITPRO:-/opt/devkitpro}/libnx/include
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
cp -r "$NX" "$B/nx"
sed -i 's|^static inline void\* armGetTls(void) {|void* sim_tls(void); static inline void* armGetTls(void) { return sim_tls(); }\nstatic inline void* sim_unused_tls(void) {|' "$B/nx/switch/arm/tls.h"
sed -i 's|^static inline u64 armGetSystemTick(void) {|u64 sim_tick(void); static inline u64 armGetSystemTick(void) { return sim_tick(); }\nstatic inline u64 sim_unused_tick(void) {|' "$B/nx/switch/arm/counter.h"
sed -i '/crypto\//d' "$B/nx/switch.h"   # ARM-only crypto helpers, unused here
CF="-std=gnu11 -g -O1 -D__SWITCH__ -isystem $ROOT/tests/sim/shim -isystem $B/nx -Icommon -Isysmodule/source -Wall -Wno-unused-function -Wno-unused-parameter -Wno-format-truncation -Wno-stringop-truncation"
SC=${*:-normal no_video late_frame open_fail write_error slow_sd stuck_sd sd_full live_closing boot_config no_usb_mitm diag mic_first
        fps60 fps60_slow fps60_slow5 fps60_lowmem fps60_lowmem_slow fps60_ignored fps60_split fps60_glued fps60_huge fps60_lowmem_huge fps60_slow5_rejoin fps60_pauses fps60_lowmem_pauses fps60_pauses_noprio fps60_quiet fps60_starved fps60_split_error
        fps60_switch fps60_switch_audio_first fps60_switch_audio_late fps60_switch_audio_apart fps60_switch_nokey fps60_switch_headers fps60_switch_audio_late_near fps60_split_race all_on all_late all_off all_unsupported all_unknown all_safe_mode}
gcc $CF -Wno-missing-field-initializers tests/sim/sim_rec.c common/mkv_muxer.c common/studio_config.c common/record_all.c common/mic_capture.c common/usb_mic.c \
    -Wl,--wrap=fclose -Wl,--wrap=fopen -Wl,--wrap=mkv_write_video_nal -Wl,--wrap=mkv_write_audio_mix -Wl,--wrap=studio_mixer_process -Wl,--unresolved-symbols=report-all -o "$B/sim_rec" -lpthread -lm || exit 2
gcc $CF tests/sim/sim_mic.c -o "$B/sim_mic" -lpthread -lm || exit 2
gcc $CF tests/sim/sim_mitm.c -o "$B/sim_mitm" -lpthread || exit 2
VO=vendor/vo-aacenc
CODEC=common/codec; [ -d $CODEC ] || CODEC=lab/youtube/codec
gcc -std=gnu11 -g -O2 -w -D__unused= -fwrapv -fno-strict-aliasing -I$VO/common/include -I$VO/aacenc/inc -I$VO/aacenc/basic_op \
    -r -nostdlib -o "$B/vo.o" $VO/aacenc/src/*.c $VO/aacenc/basic_op/*.c || exit 2
gcc -std=gnu11 -g -Wall -Isysmodule/source -c tests/sim/sim_net.c -o "$B/net.o" || exit 2
gcc $CF -Wno-missing-field-initializers -DSIM_REAL_LIVE -I$CODEC -I$VO/common/include tests/sim/sim_rec.c tests/sim/sim_live.c "$B/net.o" sysmodule/source/rtmp.c \
    $CODEC/media.c common/mkv_muxer.c common/studio_config.c common/record_all.c common/mic_capture.c common/usb_mic.c "$B/vo.o" \
    -Wl,--wrap=fclose -Wl,--wrap=fopen -Wl,--wrap=mkv_write_video_nal -Wl,--wrap=mkv_write_audio_mix -Wl,--wrap=studio_mixer_process -Wl,--unresolved-symbols=report-all -o "$B/sim_live" -lpthread -lm || exit 2
# scenario:pause at:pause length (seconds of this PC, half a console second)
for l in ${LIVE-live30:0:0 live60:0:0 live60_pause:3:0.6 live60_huge:0:0 live60_switch:0:0 live60_switch_audio_late:0:0 live60_test:0:0}; do
    IFS=: read -r s at len <<< "$l"; mkdir -p "$B/$s"
    ( cd "$B/$s" && { python3 "$ROOT/tests/sim/rtmp_sink.py" port rx.flv "$at" "$len" > rx.json & }
      for i in $(seq 50); do [ -s port ] && break; sleep 0.1; done
      timeout 60 ../sim_live "$s" ${CLIP:+"$CLIP"} > ../"$s".txt 2>&1; rc=$?; sleep 0.5; [ -s rx.json ] && sed 's/^/    server /' rx.json >> ../"$s".txt
      python3 "$ROOT/tests/sim/check_live.py" "$s" rx.json >> ../"$s".txt || rc=1
      [ -n "${OUT:-}" ] && cp rx.flv "$OUT/$s.flv"; exit $rc ) & pids+=($!); SC_LIVE="${SC_LIVE:-} $s"
done
for s in $SC; do mkdir -p "$B/$s"; ( cd "$B/$s" && timeout 60 ../sim_rec "$s" ${CLIP:+"$CLIP"} > ../"$s".txt 2>&1; rc=$?; [ -n "${OUT:-}" ] && { cp sdmc:/videos/SwitchStudio/*.mkv "$OUT/" ; cp sdmc:/config/switchstudio/capture_report.log "$OUT/$s.report.log"; } 2>/dev/null; exit $rc ) & pids+=($!); done
bad=0; for p in "${pids[@]}"; do wait "$p" || bad=1; done
for s in $SC ${SC_LIVE:-}; do cat "$B/$s.txt"; done
"$B/sim_mic" || bad=1
"$B/sim_mitm" || bad=1
[ $bad = 0 ] && echo "ALL SIMULATED CONSOLE TESTS PASSED" || echo "SOME SIMULATED CONSOLE TESTS FAILED"
exit $bad
