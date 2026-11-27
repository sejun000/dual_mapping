# CoMap core (`dm/ftl_comap.c`, `DM_POLICY := comap`)

Port of ftlsim `mode=comap` (`struct CoMapSim` in `/home/sejun000/dual_mapping/ftlsim/ftlsim.cpp`), a baseline for the
DUET paper: CoMap, Zhou / Wang / Feng, "How to Manage the Mapping Table of Large-Capacity Solid-State Drives", DATE 2026.
There is no public code. What the paper specifies is implemented as written; everything it leaves open follows the
"FAST-based interpretation" the user approved (2026-10-29). Tree = copy of `~/nvmevirt_fast` (glue, write buffer and
harness unchanged; `dm/ftl_fast.c` removed, `Kbuild` -> `DM_POLICY := comap`). Not committed (see the end).

## 1. What CoMap does (paper, Section III)
- **Feature collector**: classifies the recent I/O flow (Algorithm 1). A request is *random* if the minimum distance
  between its offset and the addresses of the previous requests exceeds 128 KiB; randomness ratio `rand` = % random
  requests; `rand > 50` -> random access, else re-access rate `rar > 0.3` -> temporal locality, else spatial locality.
- **Mapping selector** (tabular Q-learning): state = (access type: 3) x (read/write ratio: 10 bins) x (random ratio:
  10 bins) x (I/O size: small / large at 24 KiB) = 600 states. Actions a in {0, +3 %, -3 %, +9 %, -9 %}: P <- P x (1 + a).
  Per write request: draw R in [0, 1); R < P -> page mapping, else block mapping. Reward per update period t:
  `-alpha * Rb_rand / (Tb + eps) + beta * Rp_rand / (Tp + eps) - gamma * |dMap|`, alpha = beta (= 1 here), gamma = 0.1,
  eps = 1e-6.
- **Cache allocator** (splits DRAM between a read data cache and the mapping cache): **omitted**. NVMeVirt / ftlsim have
  no read data cache and every FTL gets the same mapping DRAM, so CoMap's whole budget goes to mapping structures.

## 2. Interpretation and every constant
| item | value | source |
|---|---|---|
| request (collector unit) | one post-write-buffer `write(lpn, n)` call; one run of consecutive single-page `read()` calls (a write or a non-contiguous read ends the run) | ours: the core only sees these (glue unchanged); identical in ftlsim (`host_write` / `read_lookup`) |
| random test | min over the last **K = 8** requests of the distance from the new start offset to each request's page range [s, e] (0 if inside or adjacent, so a sequential continuation is not random) **> 32 pages (128 KiB)**; no history -> random | paper (128 KiB); K and "range" ours |
| window | last **W = 64** requests: rand = random count / W, rar = share of requests overlapping one of the W-1 requests before them (exact interval test) | ours |
| access type | 2 x random > n -> random; else 10 x re-access > 3 x n -> temporal; else spatial (n = window entries) | paper thresholds 50 / 0.3 |
| state bins | R/W = min(9, reads x 10 / requests), random = min(9, random x 10 / requests) over the period; size = large iff pages > 6 x requests (mean > 24 KiB) | paper (bins, 24 KiB); "over the period" ours |
| update period t | **4096 requests** (count-based: deterministic, same in ftlsim and kernel); param `comap_period` | ours |
| Q-learning | learning rate **0.1**, discount **0.9**, epsilon-greedy **0.1**, Q init 0, greedy ties -> lowest action index (a = 0 first) | ours (paper gives none) |
| reward | alpha = beta = **1**, gamma = **0.1**; Rb/Tb, Rp/Tp = random / all host read pages of block- / page-mapped data in the period (random = the page's request passed the random test); Tb = 0 -> term 0 (= eps guard); dMap = change of the page-mapped share of all valid pages since the last period | paper (gamma, alpha ~ beta, terms) |
| P | init **0.5** (`comap_p0`, ppm), P <- P x (100 + a) / 100, clamped to **[0.01, 0.99]** | ours |
| R draw | xorshift64 (13, 7, 17), `(x >> 11) % 1e6 < P_ppm`; seeds `0x9E3779B97F4A7C15 ^ seed x 0xBF58476D1CE4E5B9` (routing), `0xD1B54A32D192ED03 ^ seed x 0x94D049BB133111EB` (agent: `% 10 == 0` explores, then `% 5` = action); `comap_seed` = 1 | ours |
| arithmetic | integers only: P in ppm, reward / Q in fixed point x 2^16 (`Rb << 16 / Tb`, `q += (r + 9 * maxQ / 10 - q) / 10`, C truncation) -> no FPU in the kernel, bit-identical to ftlsim | ours |
| block-mapped data | FAST (`ftl_fast.c` / HybridSim `fast_*`): offset-fixed data block per logical block LB = one line of P pages; one SW + rwcap RW log blocks (FIFO, oldest reclaimed by full merges), page-level log map; switch / partial / full merges; never-written offsets are programmed by a merge (as FAST) | approved interpretation |
| page-mapped data | DFTL (`ftl_dftl.c` / Sim `cmt_*`): translation pages of 1024 entries in flash (`DM_NOPPN`), LRU CMT, GTD, dirty eviction = translation-page read-modify-write cleaning its cached entries, one translation page in SRAM (`comap_tpbuf` = 1, = `dftl_tpbuf=1`) | approved interpretation |
| membership | bitmap, 1 bit per logical page (L/8 B, charged to the budget). Read: bit set -> CMT (miss = map read) -> data; bit clear -> log map, else data block offset, no map read | approved |
| page-path write of a block-mapped page | invalidate its FAST copy (log or data slot), set the bit, DFTL map update (CMT miss = translation-page read, insert dirty) | approved |
| block-path write of a page-mapped page | look its PPN up (CMT hit -> entry removed; miss -> translation-page read, no insert), invalidate the page copy, clear the bit. No translation-page write: the bitmap is authoritative, a stale entry is never consulted and is overwritten when the page is page-mapped again | approved (deletion without write-back is ours) |
| merges | page-mapped offsets are holes: not copied, not counted; NVMeVirt keeps in-order programming with an **uncounted pad program** (`DM_P_OTHER`, as `ftl_proposed.c` does for slots ftlsim leaves empty). Reclaim scans the victim's offsets (same LB order in ftlsim and here) | approved (pad = repo precedent) |
| **page-area space / GC** | page area = at most **page_cap = NB - NLB - T - (SW + RW blocks)** blocks (the blocks FAST does not need; 18 at OP 7 %). When its frontier is full and the area is at the cap: greedy victim = min valid page block (ties lowest id); its live pages **move to block mapping** through the random log (one read + one program each, bit cleared, CMT entry dropped, counted as GC programs) | **ours, required**: offset-fixed data blocks keep a slot for every logical page, so at 7 % OP the page area can hold only ~5 % of the data and an in-place (copy-forward) DFTL GC would run out of space. This is the paper's "transition between schemes"; no other remapping |
| geometry | logical space = whole LBs only, **Lc = L - L % P** (`logical_pages` hook, as FAST); physical = g->NB unchanged (= every other policy, 373 lines) | ours (FAST precedent) |
| DRAM split (`cache_bytes`) | fixed: block map 4 B x NLB + bitmap ceil(Lc/8) + GTD 4 B x ceil(Lc/1024); remainder x **comap_logfrac** (`comap_logfrac_ppm`, default **500000**) buys whole log blocks at ceil(P x 80 / 7) B each (live log pages x 8 B / 0.7, as FAST's model), at least 2 (SW + RW); the CMT gets everything left: cmt_cap = bytes x 7 / 80 (8 B / 0.7 per entry, as DFTL) | approved |
| WAF | host + merge copies (full / partial) + page-area GC moves + translation-page writes; pads not counted (as ftlsim) | as every policy |

### DRAM split at B12 (= L x 4 x 0.125, L of page4k)
| device (memmap) | L (page4k) | Lc | P | budget B | block map | bitmap | GTD | log blocks (SW+RW) / B | CMT entries / B | page area |
|---|---|---|---|---|---|---|---|---|---|---|
| 96G (paper raw replays, "92 GiB") | 23559648 | 23519232 | 67584 | 11779824 | 1392 | 2939904 | 91872 | 5 (1+4) / 3861945 | **427412** / 4884711 | 18 blocks |
| Ali-3 (60614M) | 14546288 | 14521344 | 41728 | 7273144 | 1392 | 1815168 | 56724 | 5 / 2384460 | 263847 / 3015400 | 18 |
| apps (44G) | 10798160 | 10779648 | 30976 | 5399080 | 1392 | 1347456 | 42108 | 5 / 1770060 | 195830 / 2238064 | 18 |
| SPFresh (21822M) | 5265216 | 5256192 | 15104 | 2632608 | 1392 | 657024 | 20532 | 5 / 863090 | 95424 / 1090570 | 18 |
For comparison at the same B12: DFTL's CMT holds 1030734 entries on the 96G device (plus its GTD outside the budget);
FAST's log map buys 15 log blocks (SW + 14 RW).

## 3. Parameters (`dm_params`, ',' or ' ' separated; defaults = ftlsim defaults)
`cache_bytes` (12 MiB; the queue passes B12), `comap_logfrac_ppm` (500000 = ftlsim `comap_logfrac=0.5`), `comap_period`
(4096), `comap_seed` (1), `comap_p0` (500000 ppm), `comap_learn` (1; 0 = fixed P), `comap_tpbuf` (1).

## 4. ftlsim function -> C
| ftlsim CoMapSim | ftl_comap.c |
|---|---|
| constructor (geometry, DRAM split) | `comap_create` |
| `pop_free` / `erase` / `latest` | `comap_pop_free` / `comap_erase` / `comap_latest` |
| `cmt_evict_one`, `cmt_miss`, `cmt_update`, `cmt_read`, `cmt_drop`, `cmt_lookup_del` | `comap_evict_one`, `comap_miss`, `comap_cmt_update`, `comap_cmt_read`, `comap_cmt_drop`, `comap_cmt_lookup_del` (node pool / hash / LRU of `ftl_dftl.c`) |
| `invalidate_block`, `invalidate`, `copy_lb`, `full_merge`, `switch_merge`, `partial_merge`, `merge_reclaim`, `seq_reclaim`, `rw_block`, `log_append`, `blk_write_page` | `comap_*` of the same names |
| `demote`, `page_gc`, `pm_alloc`, `pm_write_page` | `comap_demote`, `comap_page_gc`, `comap_pm_alloc`, `comap_pm_write_page` |
| `new_req`, `period_end`, `host_write`, `read_lookup` | `comap_new_req`, `comap_period_end`, `comap_write`, `comap_read` |
| `verify`, `mem_bytes` | `comap_verify`, `comap_mem` |
Differences that change no count: RW FIFO is a ring (ftlsim `std::deque`), bitmap is 1 bit / page (ftlsim 1 byte),
CMT is the node pool of `ftl_dftl.c` (ftlsim `std::list` + `unordered_map`; pure LRU, no iteration-order dependence).
Pages >= Lc (harness / glue tail) are ignored entirely (no request, no flash op; `host_pages` still counts them, as FAST).

Source mapping: host -> `DM_P_HOST`; merge copies, page-area GC moves -> `DM_P_GC` / reads `DM_R_GC` (ftlsim
fullmerge + partialmerge + pgc / read_gc_copy); translation pages -> `DM_P_MAP` / `DM_R_MAP`; host reads `DM_R_HOST`;
merge holes -> uncounted `DM_P_OTHER` pad programs (harness in-order check; NVMeVirt timing).

## 5. Validation
`dm/harness/validate_comap.sh <P> <reads> ["ftlsim args"] ["harness params"]` = validate.sh with the budget at 1/8 of each
trace device's page map (cache_bytes = L x 4 / 8). P must divide L (else ftlsim, like FAST, refuses the dense trace space).
```
$ ./validate_comap.sh 256 0
skew P=256 reads=0  ftlsim(WAF prog erases)=[5.0146 18985786 80154]  harness(WAF prog erases order_viol)=[5.0146 18985786 80154 0]
rand4k P=256 reads=0  ftlsim(WAF prog erases)=[46.522 131703971 550317]  harness(WAF prog erases order_viol)=[46.522 131703971 550317 0]
kvsmoke P=256 reads=0  ftlsim(WAF prog erases)=[2.6606 51755584 214654]  harness(WAF prog erases order_viol)=[2.6606 51755584 214654 0]
PARITY: bit-identical
$ ./validate_comap.sh 256 1          # host reads replayed (ftlsim dram_stats=1, harness reads=1): they drive the agent
skew P=256 reads=1  ftlsim(WAF prog erases)=[5.1958 19671618 84650]  harness(WAF prog erases order_viol)=[5.1958 19671618 84650 0]
rand4k P=256 reads=1  ftlsim(WAF prog erases)=[50.3917 142659167 581716]  harness(WAF prog erases order_viol)=[50.3917 142659167 581716 0]
kvsmoke P=256 reads=1  ftlsim(WAF prog erases)=[2.6606 51755584 214654]  harness(WAF prog erases order_viol)=[2.6606 51755584 214654 0]
PARITY: bit-identical
$ ./validate_comap.sh 256 1 "comap_logfrac=0.2 comap_period=1000 comap_seed=5 comap_tpbuf=0" \
      "comap_logfrac_ppm=200000,comap_period=1000,comap_seed=5,comap_tpbuf=0"
skew  [6.7771 25658551 109384] = [6.7771 25658551 109384 0]; rand4k [88.2255 249767045 1055974] = [... 0]; kvsmoke [2.7462 53420460 221716] = [... 0]
PARITY: bit-identical
$ ./validate_comap.sh 4096 1         # large blocks
skew  [34.9197 132208528 33401] = [34.9197 132208528 33401 0]; rand4k [70.9068 200737560 51068] = [70.9068 200737560 51068 0]
kvsmoke: ftlsim refuses (16038656 % 4096 != 0: dense trace space > Lc, as FAST at auto P); harness [4.8338 94028609 24378 0]
```
SPFresh-sampled trace at the NVMeVirt geometry (P=15104, op=0.070002161355 -> NB=373, B12), reads replayed:
```
$ ftlsim trace=/mnt/nvme_mounted/dm_trace_sampled/spfresh.csv capacity=21566324736 P=15104 op=0.070002161355 mode=comap cache_bytes=2632608 dram_stats=1
$ replay_comap trace=/mnt/nvme_mounted/dm_trace_sampled/spfresh.csv capacity=21566324736 P=15104 op=0.070002161355 reads=1 params=cache_bytes=2632608
ftlsim : WAF 74.5904  total_prog 550680027  erases 38194  map reads 3397495  map_miss 3357081  mem 2087142
harness: WAF 74.5904  total_prog 550680027  erases 38194  map reads 3397495  map_miss 3357081  mem 2087142  order_violations 0
```
(bit-identical; 146.7M host read pages through the core; ~3 min each. Outputs: dual_mapping/results/comap_sim/parity/.)

Kernel: `make -j16` builds `nvmev.ko`; no warnings from dm/ (only "compiler differs"); every undefined symbol of nvmev.ko
is in the kernel's Module.symvers.

## 6. Kernel concerns
- No FPU, no per-I/O allocation (all arrays in create(); verify() allocates NB x 4 B). 64-bit divisions only (x86-64).
- Memory at 96G memmap (Lc 23.5M pages, NB x P = 25.2M): lmap + pmap 2 x 94 MB, p2l 101 MB, bitmap 2.9 MB, CMT node pool
  427k x 20 B + hash 4 MB, Q table 24 KB. The dense lmap / pmap stand for the log hash and the translation pages; the
  reported RAM model (`mem_bytes`) is ftlsim's.
- Long loops call `dm_cond_resched()` every 4096 offsets (merge copy, switch scan, reclaim scan, page-area GC scan),
  every 1M pages in verify and every 16M entries of the create() init. As FAST, one host write can trigger a reclaim that
  full-merges every LB with pages in the victim log block (up to 348 x P programs in one call): the command is long but
  the dispatcher yields. A page-area GC adds up to P moves (one read + program each) plus the reclaims they cause.
- Not committed to git (the user asked for no commits in this session); `git status` shows the new files.
