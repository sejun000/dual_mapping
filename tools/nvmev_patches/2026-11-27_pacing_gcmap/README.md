# 2026-11-27: smoother background pacing and GC-time map I/O in the background (not in the paper)

Apply with `patch -p1 < <tree>.diff` on top of the paper snapshot in `nvmevirt/<tree>/`. Every option defaults to off,
so the patched modules reproduce the paper results unless a parameter is set (pass via `NVMEV_EXTRA` to
`tools/nvmev_cycle.sh`).

- `dm_bg_horizon=H` (all trees, `dm_ftl.c`): the backlog catch-up of the credit pacing issues `n * bg_n / H` queued
  background ops per host write of n pages, instead of `bg_n / 1024` per write. Spreads a burst of GC work (e.g. a whole
  fine-block reclaim) over H host pages. 0 = paper behavior.
- `dm_gcmap_bg=1` (all trees, `dm_ftl.c` + `dm/ftlcore.h` `DM_SRC_BG`): map / translation-page I/O that a core issues
  inside its GC or reclaim is background work (queued and paced) instead of serialized host-path I/O of the host write
  that triggered the GC. Cores that flag it: proposed (fine reclaim, coarse GC, shrink, fine-GC batch), dftl (GC incl.
  its batched TP update), leaftl (GC incl. the relearn), comap (page GC and merges). Counters (WA, map I/O) unchanged.
- `dm_slow_us=T` (proposed only): diagnostics. Prints host writes whose host-path flash work ends more than T us after
  the transfer (with counter deltas), and a histogram per dump (`[dm slowhist]`). Timing unchanged.

Results: results/final_32g/raw_bgh (H sweep), raw_diag2 (slow-write log), raw_gcmap (H=16384 + dm_gcmap_bg=1),
queue scripts results/nvmevirt/q_32g_raw*.sh.
