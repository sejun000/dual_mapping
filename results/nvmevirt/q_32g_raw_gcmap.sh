#!/bin/bash
# (2026-11-27) GC-time map I/O in the background (dm_gcmap_bg=1) with dm_bg_horizon=16384, steady-state 2 GiB trace. Raw 4 KiB microbenchmarks on the 32 GB device (professor's request, not in the paper). Traces from
# tools/gen_raw_trace.py in /mnt/nvme_mounted/dm_trace_32g_raw:
#   fr16g_w3g: 128 KiB sequential fill of the first 16 GiB (warm-up, not measured), then 3 GiB of 4 KiB uniform random
#              writes inside those 16 GiB (measured). About 16 GiB stays free, so no FTL should need GC. DUET's fine
#              area (11 blocks, ~1.4 GB) fills after ~1.4 GB of random writes and is then reclaimed by merges (folds).
#              3 GiB keeps DUET's merge output (~9-10 pages per 4 KiB) below the free space. Check gc=0 in stats_end.
#   rd4k:      full 128 KiB sequential fill (replayer precondition), then 8 Mi 4 KiB uniform random reads (all measured).
# Seven FTLs as in q_32g.sh. Device counters polled every 5 s into <out>/<ftl>/ts.log (merge/GC onset over time).
cd /home/sejun000/dual_mapping
export NVMEV_MEMMAP_SIZE=35073M NVMEV_BLKS=274
busy() { pgrep -f '^/bin/bash (/home/sejun000/dual_mapping/)?tools/(apps/run_all|nvmev_cycle)\.sh' >/dev/null || lsmod | grep -q '^nvmev '; }
idle() { while busy; do sleep 60; done; }
RB=/home/sejun000/dual_mapping/results/final_32g/raw_gcmap
D=/mnt/nvme_mounted/dm_trace_32g_raw
. tools/apps/common.sh >/dev/null 2>&1
sp() { for p in "$@"; do echo "${p%%_*}:$(policy_params $p)"; done; }
ALL="proposed_g32 comap_g32"
poll() { while true; do
    if [ -e /sys/module/nvmev/parameters/dm_dump ]; then
      echo 1 | sudo tee /sys/module/nvmev/parameters/dm_dump >/dev/null 2>&1
      l=$(sudo dmesg | grep '\[dm flush\]' | tail -1); [ -n "$l" ] && echo "$(date +%s) $l" >> "$1"
    fi; sleep 5; done; }
replay() {   # $1 trace name, rest = aliases; one cycle per FTL so each gets its own ts.log
  local t=$1; shift
  local pre=$(python3 -c "import json;print(json.load(open('$D/$t.json'))['precond'])")
  local wu=$(python3 -c "import json;print(repr(json.load(open('$D/$t.json'))['warmup']))")
  for a in "$@"; do
    idle; local f=${a%%_*}; mkdir -p $R/$t/$f; echo "$(date) $t -> $R/$t : $a (precond $pre, warmup $wu)"
    poll $R/$t/$f/ts.log & local pp=$!
    PRECOND=$pre WARMUP=$wu TRACE=$t TRACE_DIR=$D RESULTS=$R/$t tools/nvmev_cycle.sh tools/nvmev_trace.sh "" $(sp $a)
    kill $pp; wait $pp 2>/dev/null
  done
}
R=$RB/h16384_gcmap1; mkdir -p $R; export NVMEV_EXTRA="dm_bg_horizon=16384 dm_gcmap_bg=1 dm_slow_us=20000"; replay fr16g_w1p5_m2g $ALL
echo "$(date) all done"
