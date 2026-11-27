#!/usr/bin/env python3
"""Raw 4 KiB microbenchmarks for tools/trace_replay (QD32 closed loop, via tools/nvmev_trace.sh). Not used in the paper.
  read     OUT CAPACITY_BYTES NREADS [SEED]
           4 KiB uniform random reads over the whole device. Run with PRECOND=1 WARMUP=0 (full sequential fill by
           the replayer, every read measured). No writes, so no GC.
  fillrand OUT CAPACITY_BYTES REGION_BYTES WRITE_BYTES [WARM_RAND_BYTES=0] [SEED]
           128 KiB sequential writes over [0, REGION), then 4 KiB uniform random writes inside that region until
           WARM_RAND_BYTES + WRITE_BYTES are written. Run with PRECOND=0 and WARMUP=<warmup in the .json> so the
           sequential fill and the first WARM_RAND_BYTES of random writes are the warm-up and only the last WRITE_BYTES
           are measured. With REGION well below the capacity, the free space
           left outside the region keeps the FTLs from running GC, so DUET's fine-area reclaim is merges (folds).
  rand     OUT CAPACITY_BYTES REGION_BYTES WRITE_BYTES [SEED]
           4 KiB uniform random writes inside [0, REGION) of an empty device (PRECOND=0 WARMUP=0, all measured).
           Merges find no old data in the rest of the IU, so they read nothing back.
Writes <out>.csv (dev,op,byte_off,len) and <out>.json (metadata nvmev_trace.sh expects)."""
import json, sys
import numpy as np
PG = 4096
mode, out, cap = sys.argv[1], sys.argv[2], int(sys.argv[3])
L = cap // PG; L -= L % 32
CH = 1 << 20
nw = nr = wp = rp = seqp = 0
with open(out + '.csv', 'w') as f:
    if mode == 'read':
        n = int(sys.argv[4]); seed = int(sys.argv[5]) if len(sys.argv) > 5 else 1
        rng = np.random.default_rng(seed)
        for s in range(0, n, CH):
            pg = rng.integers(0, L, min(CH, n - s))
            f.write(''.join(f'0,R,{p * PG},{PG}\n' for p in pg.tolist()))
        nr = rp = n
        extra = dict(precond=1, warmup=0)
    elif mode == 'fillrand':
        reg, wb = int(sys.argv[4]) // PG, int(sys.argv[5]) // PG
        wr = int(sys.argv[6]) // PG if len(sys.argv) > 6 else 0
        seed = int(sys.argv[7]) if len(sys.argv) > 7 else 1
        reg -= reg % 32
        assert 0 < reg <= L
        rng = np.random.default_rng(seed)
        f.write(''.join(f'0,W,{p * PG},{32 * PG}\n' for p in range(0, reg, 32)))
        seqp = reg; nw = reg // 32
        for s in range(0, wr + wb, CH):
            pg = rng.integers(0, reg, min(CH, wr + wb - s))
            f.write(''.join(f'0,W,{p * PG},{PG}\n' for p in pg.tolist()))
        nw += wr + wb; wp = seqp + wr + wb
        extra = dict(precond=0, warmup=(seqp + wr) / wp, warm_rand_pages=wr, region_bytes=reg * PG, seq_fill_pages=seqp, rand_write_pages=wb,
                     rand_write_gib=round(wb * PG / 2**30, 3))
    elif mode == 'rand':
        reg, wb = int(sys.argv[4]) // PG, int(sys.argv[5]) // PG
        seed = int(sys.argv[6]) if len(sys.argv) > 6 else 1
        reg -= reg % 32
        assert 0 < reg <= L
        rng = np.random.default_rng(seed)
        for s in range(0, wb, CH):
            pg = rng.integers(0, reg, min(CH, wb - s))
            f.write(''.join(f'0,W,{p * PG},{PG}\n' for p in pg.tolist()))
        nw = wp = wb
        extra = dict(precond=0, warmup=0, region_bytes=reg * PG, rand_write_pages=wb, rand_write_gib=round(wb * PG / 2**30, 3))
    else:
        sys.exit(__doc__)
meta = dict(generator='gen_raw_trace.py', mode=mode, sample='synthetic', kept_regions=0, capacity_bytes=L * PG,
            capacity_gib=round(L * PG / 2**30, 2), writes=nw, reads=nr, write_pages=wp, read_pages=rp,
            write_gib=round(wp * PG / 2**30, 2), read_gib=round(rp * PG / 2**30, 2), turnovers=round(wp / L, 3), **extra)
json.dump(meta, open(out + '.json', 'w'), indent=1)
print(meta)
