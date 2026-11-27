#!/bin/bash
# (2026-11-27) Traces for the raw 4 KiB microbenchmarks (q_32g_raw*.sh), tools/gen_raw_trace.py, seed 1.
cd /home/sejun000/dual_mapping; O=/mnt/nvme_mounted/dm_trace_32g_raw; mkdir -p $O; C=34359738368; G=1073741824
python3 tools/gen_raw_trace.py fillrand $O/fr16g_w3g $C $((16*G)) $((3*G))                    # 16 GiB fill, 3 GiB measured
python3 tools/gen_raw_trace.py fillrand $O/fr16g_w1p5_m3g $C $((16*G)) $((3*G)) $((3*G/2))    # + 1.5 GiB random warm-up
python3 tools/gen_raw_trace.py fillrand $O/fr16g_w1p5_m2g $C $((16*G)) $((2*G)) $((3*G/2))
python3 tools/gen_raw_trace.py rand $O/empty16g_w3g $C $((16*G)) $((3*G))                      # empty device
python3 tools/gen_raw_trace.py read $O/rd4k $C 8388608                                         # full fill, 8 Mi reads
python3 tools/gen_raw_trace.py read $O/rd4k_2m $C 2097152                                      # QD1 runs
