# NVMeVirt FTL trees used in the DUET evaluation

Each folder is a snapshot of one `~/nvmevirt_<policy>` tree, a fork of
[snu-csl/nvmevirt](https://github.com/snu-csl/nvmevirt) whose local branch `dm-<policy>` holds the changes.
All share the same NVMeVirt core and glue (`dm_ftl.c`); they differ only in the FTL under `dm/`.

(2026-11-27) page4k, proposed, dftl, leaftl, fast, comap and iurmw are the sources of the modules behind the DAC 2027
submission (results/final_32g, 32 GB device, 274 superblocks of 128 MiB, `BLKS_PER_PLN 274` in `ssd_config.h`). Each
rebuilds to a module whose .text and .rodata are identical to the one used for those runs. mu is an older snapshot
(373 blocks) and is not in the paper.

| folder | FTL | module params (aliases `*_g32` in `tools/apps/common.sh`) |
|---|---|---|
| page4k | page-level, full map in DRAM | (none) |
| proposed | DUET (dual-granularity + spill + clean read-promotion, DRAM timing model) | `proposed_g32` |
| dftl | DFTL | `dftl_g32` |
| leaftl | LeaFTL (512 KiB sort batch, staged pages hold buffer) | `leaftl_g32` |
| fast | FAST (log blocks capped by worst-case map memory) | `fast_g32` |
| comap | CoMap (block-mapped data + page-mapped log area, tuned log fraction) | `comap_g32` |
| mu | mu-FTL | `cache_bytes=B12` |
| iurmw | 32 KiB IU + RMW | `iurmw_g32` (`U=8`) |

Shared changes vs upstream: host-read priority with program/erase suspend (`ssd.c`), credit-paced background NAND ops
and staged-write buffer accounting (`dm_ftl.c`), admin Identify PRP overrun fix (`admin.c`), OP 7% geometry (`ssd_config.h`).
Build: `make` in a folder (kernel module `nvmev.ko`); load via `tools/nvmev_cycle.sh`.
