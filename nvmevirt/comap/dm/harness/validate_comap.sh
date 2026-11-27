#!/bin/bash
# comap parity: ftlsim mode=comap vs replay_comap on the three validation traces (validate.sh pattern), with the mapping
# DRAM budget at 1/8 of each trace device's page map (cache_bytes = L x 4 / 8, L = capacity pages rounded down to U).
#   validate_comap.sh <P> [reads 0|1] ["<extra ftlsim args>"] ["<extra harness params, comma-separated>"]
# reads=1: ftlsim dram_stats=1 + harness reads=1 (host reads of the measured half go through the core; they drive the
# agent's features / reward and the CMT, so they change WAF). Prints WAF / total programs / erases per trace.
set -u
P=$1; RD=${2:-0}; XS=${3:-}; XH=${4:-}
H=$(cd "$(dirname "$0")" && pwd); SIM=${SIM:-/home/sejun000/dual_mapping/ftlsim/ftlsim}
TR=${TR:-/mnt/nvme_mounted/dm_validate}
(cd $H && make -s POLICY=comap 2>/dev/null) || exit 1
fail=0
for t in skew:8589934592 rand4k:8589934592 kvsmoke:65694334976; do
  name=${t%%:*}; cap=${t#*:}
  f=$TR/$name.csv; [ $name = kvsmoke ] && f=/mnt/nvme_mounted/kvtrace/smoke.packed.csv
  L=$((cap / 4096)); L=$((L - L % 16)); B=$((L * 4 / 8))
  a=$($SIM trace=$f capacity=$cap mode=comap op=0.09278 P=$P cache_bytes=$B dram_stats=$RD $XS 2>/dev/null | python3 -c "import json,sys;d=json.load(sys.stdin);print(d['WAF'],d['total_prog'],d['erases'])")
  b=$($H/replay_comap trace=$f capacity=$cap P=$P reads=$RD params=cache_bytes=$B${XH:+,$XH} 2>/dev/null | python3 -c "import json,sys;d=json.load(sys.stdin);print(d['WAF'],d['total_prog'],d['erases'],d['order_violations'])")
  echo "$name P=$P reads=$RD  ftlsim(WAF prog erases)=[$a]  harness(WAF prog erases order_viol)=[$b]"
  [ -n "$a" ] && [ "${a}" = "$(echo $b | awk '{print $1,$2,$3}')" ] && [ "$(echo $b | awk '{print $4}')" = 0 ] || fail=1
done
[ $fail = 0 ] && echo "PARITY: bit-identical" || echo "PARITY: MISMATCH"
