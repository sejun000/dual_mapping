// SPDX-License-Identifier: GPL-2.0-only
/*
 * comap: CoMap (Zhou, Wang, Feng, DATE 2026, "How to Manage the Mapping Table of Large-Capacity SSDs").
 * Port of ftlsim `mode=comap` (struct CoMapSim). See NOTES_comap.md for the interpretation and every constant.
 *
 *  - per host write request (post write buffer) a Q-learning agent's probability P picks page mapping (R < P) or
 *    block mapping for the whole request
 *  - block-mapped data = FAST (as ~/nvmevirt_fast ftl_fast.c): offset-fixed data block per logical block LB of P pages,
 *    one SW + rwcap RW log blocks (FIFO), page-level log map; switch / partial / full merges. Page-mapped offsets are
 *    holes in a merge (programmed in order as an uncounted pad page, as ftl_proposed.c does for slots ftlsim leaves empty)
 *  - page-mapped data = DFTL (as ~/nvmevirt_dftl ftl_dftl.c): translation pages of 1024 entries (DM_NOPPN map I/O), LRU
 *    CMT, one translation page in SRAM (comap_tpbuf), on a log-structured page area of at most page_cap blocks
 *  - membership bitmap (1 bit per logical page): bit set = page-mapped
 *  - page-area GC (area full): greedy min-valid page block, its live pages move to block mapping through the random log
 *  - logical space = whole LBs (Lc = L - L % P, as FAST; logical_pages hook), physical space = g->NB unchanged
 *  - DRAM = cache_bytes: block map + bitmap + GTD fixed, comap_logfrac_ppm of the rest buys whole log blocks, the CMT
 *    gets the remainder. Everything is integer (no FPU); the agent uses 16-bit fixed point.
 *
 * Source mapping: host -> DM_P_HOST; merge copies + page-area GC moves -> DM_P_GC / DM_R_GC (ftlsim fullmerge,
 * partialmerge, pgc / read_gc_copy); translation pages -> DM_P_MAP / DM_R_MAP (ftlsim prog map / read_map).
 */
#include "ftlcore.h"

#define COMAP_TP 1024ull         /* entries per translation page */
#define COMAP_K 8                /* random test: the last K requests */
#define COMAP_W 64               /* sliding window for the randomness ratio / re-access rate */
#define COMAP_DIST 32ull         /* random iff the minimum distance exceeds 32 pages (128 KiB) */
#define COMAP_NS 600             /* states: 3 access types x 10 R/W bins x 10 random bins x 2 sizes */
#define COMAP_NA 5               /* actions: P <- P x (1 + a), a in {0, +3%, -3%, +9%, -9%} */
#define COMAP_RESCHED 4096u

enum { COMAP_FREE = 0, COMAP_DATA = 1, COMAP_LOG = 2, COMAP_PAGE = 3 };
enum { COMAP_K_NONE = 0, COMAP_K_SW = 1, COMAP_K_RW = 2 };

static const int comap_pct[COMAP_NA] = { 0, 3, -3, 9, -9 };

struct comap_node { u32 lpn; u32 prev, next; u32 hnext; u8 dirty; };
struct comap_req { u64 s, e; u8 rnd, rea; };

struct comap {
	struct dm_geom g; struct dm_flash_ops fo; struct dm_stats *st;
	u64 L; u32 P, NB, NLB, T;
	/* block side (FAST) */
	u32 *dmap, *lmap, *p2l, *llb, *lnext;
	u8 *btag, *lkind;
	s32 *bvalid, *freelist; u32 nfree;
	s32 sw; s32 *rw; u32 rw_head, rw_n;  /* RW FIFO ring (capacity nl) */
	u32 nl, rwcap; u64 logpages;
	/* page side (DFTL) */
	u32 *pmap; u64 *pbit;
	s32 pf_blk; u32 pf_next; u32 page_cap, page_blocks; u64 pm_valid;
	u64 cache_bytes, fixed_bytes, log_bytes, cmt_bytes, ntp, cmt_cap, cmt_size, tp_buf; int tpbuf;
	struct comap_node *nodes; u32 nnodes, free_node, *buckets, hmask, lru_head, lru_tail;
	/* feature collector + agent */
	struct comap_req win[COMAP_W]; u32 wn, wh, win_rnd, win_rea; int rd_run;
	u64 period, per_req, per_rd, per_rnd, per_pages, Tb, Rb, Tp, Rp;
	s64 *Q; u64 P_ppm; int prev_s, prev_a, learn; s64 frac_prev; u64 rx, ax;
	/* report */
	u64 n_switch, n_partial, n_full, n_dead, n_merge_reclaim, assoc_sum, n_pgc, pgc_valid_sum, n_demote, n_pad;
	u64 n_periods, n_act[COMAP_NA], n_type[3], req_page, req_block, pages_page, pages_block;
	u64 tb_all, rb_all, tp_all, rp_all, map_rd_host_read, host_read_lookups;
};

static inline u64 comap_xs(u64 *x) { u64 v = *x; v ^= v << 13; v ^= v >> 7; v ^= v << 17; *x = v; return v; }
static inline int comap_pg(struct comap *f, u64 x) { return (f->pbit[x >> 6] >> (x & 63)) & 1; }
static inline void comap_pg_set(struct comap *f, u64 x) { f->pbit[x >> 6] |= 1ull << (x & 63); }
static inline void comap_pg_clr(struct comap *f, u64 x) { f->pbit[x >> 6] &= ~(1ull << (x & 63)); }

static void comap_prog(struct comap *f, u32 ppn, int src) { f->st->prog[src]++; f->fo.prog(f->fo.ctx, ppn, src); }
static void comap_rd(struct comap *f, u32 ppn, int src) { f->st->read[src]++; f->fo.read(f->fo.ctx, ppn, src); }

/* ---------------------------------------------------------------- blocks */
static s32 comap_pop_free(struct comap *f, u8 tag)
{
	s32 b;
	if (!f->nfree) dm_die("comap: free list exhausted\n");
	b = f->freelist[--f->nfree];
	f->btag[b] = tag; f->bvalid[b] = 0; f->lkind[b] = COMAP_K_NONE; f->lnext[b] = 0; f->llb[b] = DM_NONE32;
	return b;
}

static void comap_erase(struct comap *f, u32 b)
{
	if (f->bvalid[b] != 0) dm_die("comap: erase block %u valid=%d tag=%u\n", b, f->bvalid[b], f->btag[b]);
	f->btag[b] = COMAP_FREE; f->lkind[b] = COMAP_K_NONE; f->lnext[b] = 0; f->llb[b] = DM_NONE32;
	f->freelist[f->nfree++] = (s32)b;
	f->st->erases++;
	f->fo.erase(f->fo.ctx, b);
}

static u32 comap_latest(struct comap *f, u64 x)
{
	u32 db;
	if (comap_pg(f, x)) return f->pmap[x];
	if (f->lmap[x] != DM_NONE32) return f->lmap[x];
	db = f->dmap[x / f->P];
	return db == DM_NONE32 ? DM_NONE32 : db * f->P + (u32)(x % f->P);
}

/* ---------------------------------------------------------------- CMT (= ftl_dftl.c) */
static inline u32 comap_hash(struct comap *f, u32 lpn) { return (u32)(((u64)lpn * 0x9E3779B97F4A7C15ull) >> 32) & f->hmask; }

static u32 comap_find(struct comap *f, u32 lpn)
{
	u32 i = f->buckets[comap_hash(f, lpn)];
	while (i != DM_NONE32 && f->nodes[i].lpn != lpn) i = f->nodes[i].hnext;
	return i;
}

static void comap_lru_unlink(struct comap *f, u32 i)
{
	struct comap_node *n = &f->nodes[i];
	if (n->prev != DM_NONE32) f->nodes[n->prev].next = n->next; else f->lru_head = n->next;
	if (n->next != DM_NONE32) f->nodes[n->next].prev = n->prev; else f->lru_tail = n->prev;
}

static void comap_lru_push_front(struct comap *f, u32 i)
{
	struct comap_node *n = &f->nodes[i];
	n->prev = DM_NONE32; n->next = f->lru_head;
	if (f->lru_head != DM_NONE32) f->nodes[f->lru_head].prev = i; else f->lru_tail = i;
	f->lru_head = i;
}

static void comap_insert(struct comap *f, u32 lpn, int dirty)
{
	u32 i = f->free_node, h;
	if (i == DM_NONE32) dm_die("comap: CMT node pool exhausted\n");
	f->free_node = f->nodes[i].hnext;
	f->nodes[i].lpn = lpn; f->nodes[i].dirty = (u8)dirty;
	h = comap_hash(f, lpn);
	f->nodes[i].hnext = f->buckets[h]; f->buckets[h] = i;
	comap_lru_push_front(f, i);
	f->cmt_size++;
}

static void comap_remove(struct comap *f, u32 i)
{
	u32 h = comap_hash(f, f->nodes[i].lpn), *pp = &f->buckets[h];
	while (*pp != i) pp = &f->nodes[*pp].hnext;
	*pp = f->nodes[i].hnext;
	comap_lru_unlink(f, i);
	f->nodes[i].hnext = f->free_node; f->free_node = i;
	f->cmt_size--;
}

static void comap_map_read(struct comap *f) { f->st->read[DM_R_MAP]++; f->fo.read(f->fo.ctx, DM_NOPPN, DM_R_MAP); }
static void comap_map_prog(struct comap *f) { f->st->prog[DM_P_MAP]++; f->fo.prog(f->fo.ctx, DM_NOPPN, DM_P_MAP); }

/* ftlsim cmt_evict_one: a dirty victim writes its translation page back and cleans its cached entries */
static void comap_evict_one(struct comap *f)
{
	u32 v = f->lru_tail, vl; u64 tp, l, end; int dirty;
	if (v == DM_NONE32) dm_die("comap: evict from empty CMT\n");
	vl = f->nodes[v].lpn; dirty = f->nodes[v].dirty;
	comap_remove(f, v);
	if (!dirty) return;
	tp = vl / COMAP_TP;
	if (!f->tpbuf || tp != f->tp_buf) comap_map_read(f);
	if (f->tpbuf) f->tp_buf = tp;
	comap_map_prog(f);
	end = (tp + 1) * COMAP_TP; if (end > f->L) end = f->L;
	for (l = tp * COMAP_TP; l < end; l++) { u32 j = comap_find(f, (u32)l); if (j != DM_NONE32) f->nodes[j].dirty = 0; }
}

/* ftlsim cmt_miss */
static void comap_miss(struct comap *f, u32 lpn, int dirty)
{
	u64 tp = lpn / COMAP_TP;
	f->st->map_miss++;
	if (!f->tpbuf || tp != f->tp_buf) comap_map_read(f);
	while (f->cmt_size >= f->cmt_cap) comap_evict_one(f);
	if (f->tpbuf) f->tp_buf = tp;
	comap_insert(f, lpn, dirty);
}

/* ftlsim cmt_update (host page-path write) */
static void comap_cmt_update(struct comap *f, u32 lpn)
{
	u32 i = comap_find(f, lpn);
	if (i != DM_NONE32) { comap_lru_unlink(f, i); comap_lru_push_front(f, i); f->nodes[i].dirty = 1; return; }
	comap_miss(f, lpn, 1);
}

/* ftlsim cmt_read (host read of a page-mapped page) */
static void comap_cmt_read(struct comap *f, u32 lpn)
{
	u32 i = comap_find(f, lpn);
	if (i != DM_NONE32) { comap_lru_unlink(f, i); comap_lru_push_front(f, i); return; }
	comap_miss(f, lpn, 0);
}

/* ftlsim cmt_drop: the page left the page area, entry deleted without I/O (the bitmap is authoritative) */
static void comap_cmt_drop(struct comap *f, u32 lpn)
{
	u32 i = comap_find(f, lpn);
	if (i != DM_NONE32) comap_remove(f, i);
}

/* ftlsim cmt_lookup_del: PPN of a page-mapped page superseded by a block-path write (CMT, else translation-page read) */
static void comap_cmt_lookup_del(struct comap *f, u32 lpn)
{
	u32 i = comap_find(f, lpn); u64 tp;
	if (i != DM_NONE32) { comap_remove(f, i); return; }
	f->st->map_miss++;
	tp = lpn / COMAP_TP;
	if (!f->tpbuf || tp != f->tp_buf) comap_map_read(f);
	if (f->tpbuf) f->tp_buf = tp;
}

/* ---------------------------------------------------------------- FAST side */
static void comap_drop_log_copy(struct comap *f, u64 x)
{
	u32 old = f->lmap[x];
	f->bvalid[old / f->P]--; f->lmap[x] = DM_NONE32; f->logpages--;
}

static void comap_invalidate_block(struct comap *f, u64 x)
{
	if (f->lmap[x] != DM_NONE32) comap_drop_log_copy(f, x);
	else { u32 db = f->dmap[x / f->P]; if (db != DM_NONE32) f->bvalid[db]--; }
}

/* before a block-path write of x */
static void comap_invalidate(struct comap *f, u64 x)
{
	if (comap_pg(f, x)) {
		comap_cmt_lookup_del(f, (u32)x);
		f->bvalid[f->pmap[x] / f->P]--; f->pmap[x] = DM_NONE32; comap_pg_clr(f, x); f->pm_valid--;
		return;
	}
	comap_invalidate_block(f, x);
}

/* ftlsim copy_lb: offsets [from, P) of lb -> block dst (same offsets), newest block-side copy (log, else data slot;
 * never-written offsets are programmed too, as FAST); page-mapped offsets are holes (uncounted in-order pad program).
 * Returns the counted programs. */
static u32 comap_copy_lb(struct comap *f, u32 lb, u32 from, u32 dst)
{
	u32 P = f->P, off, n = 0, db = f->dmap[lb], dbase = db * P, nbase = dst * P;
	u64 lbase = (u64)lb * P;
	for (off = from; off < P; off++) {
		u64 x = lbase + off; u32 l;
		if (!((off + 1) % COMAP_RESCHED)) dm_cond_resched();
		if (comap_pg(f, x)) { f->n_pad++; f->fo.prog(f->fo.ctx, nbase + off, DM_P_OTHER); continue; }
		l = f->lmap[x];
		if (l != DM_NONE32) { comap_rd(f, l, DM_R_GC); f->bvalid[l / P]--; f->lmap[x] = DM_NONE32; f->logpages--; }
		else if (db != DM_NONE32) { comap_rd(f, dbase + off, DM_R_GC); f->bvalid[db]--; }
		comap_prog(f, nbase + off, DM_P_GC); n++;
		f->p2l[nbase + off] = (u32)x;
	}
	return n;
}

static void comap_full_merge(struct comap *f, u32 lb)
{
	u32 nb, old;
	f->n_full++;
	nb = (u32)comap_pop_free(f, COMAP_DATA);
	f->bvalid[nb] = (s32)comap_copy_lb(f, lb, 0, nb);
	old = f->dmap[lb];
	if (old != DM_NONE32) comap_erase(f, old);
	f->dmap[lb] = nb;
}

static void comap_switch_merge(struct comap *f, u32 b)
{
	u32 lb = f->llb[b], off, old, P = f->P;
	f->n_switch++;
	for (off = 0; off < P; off++) {
		u64 x = (u64)lb * P + off;
		if (!((off + 1) % COMAP_RESCHED)) dm_cond_resched();
		if (comap_pg(f, x)) continue;
		if (f->lmap[x] != b * P + off) dm_die("comap: switch merge: page %u not in log block\n", off);
		f->lmap[x] = DM_NONE32; f->logpages--;
	}
	old = f->dmap[lb];
	if (old != DM_NONE32) comap_erase(f, old);
	f->dmap[lb] = b; f->btag[b] = COMAP_DATA; f->lkind[b] = COMAP_K_NONE; f->lnext[b] = 0; f->llb[b] = DM_NONE32;
}

static void comap_partial_merge(struct comap *f, u32 b)
{
	u32 lb = f->llb[b], off, P = f->P, from = f->lnext[b], n;
	f->n_partial++;
	n = comap_copy_lb(f, lb, from, b);
	for (off = from; off < P; off++) { u64 x = (u64)lb * P + off; if (!comap_pg(f, x)) f->lmap[x] = b * P + off; }
	f->bvalid[b] += (s32)n; f->logpages += n; f->lnext[b] = P;
	comap_switch_merge(f, b);
}

/* full-merge every LB with live pages in b (offset scan order, = ftlsim), then erase b */
static void comap_merge_reclaim(struct comap *f, u32 b)
{
	u32 off, base = b * f->P, next = f->lnext[b];
	f->n_merge_reclaim++;
	for (off = 0; off < next && f->bvalid[b] > 0; off++) {
		u32 ppn = base + off, x = f->p2l[ppn];
		if (!((off + 1) % COMAP_RESCHED)) dm_cond_resched();
		if (x == DM_NONE32 || f->lmap[x] != ppn) continue;
		f->assoc_sum++;
		comap_full_merge(f, x / f->P);
	}
	if (f->bvalid[b] != 0) dm_die("comap: merge_reclaim left valid=%d\n", f->bvalid[b]);
	comap_erase(f, b);
}

static void comap_seq_reclaim(struct comap *f, u32 b)
{
	if (f->bvalid[b] == 0) { f->n_dead++; comap_erase(f, b); return; }
	if (f->lnext[b] == f->P && f->bvalid[b] == (s32)f->P) { comap_switch_merge(f, b); return; }
	if (f->bvalid[b] == (s32)f->lnext[b]) { comap_partial_merge(f, b); return; }
	comap_merge_reclaim(f, b);
}

/* active random log block (the oldest is reclaimed when rwcap are open and the active one is full) */
static u32 comap_rw_block(struct comap *f)
{
	if (!f->rw_n || f->lnext[f->rw[(f->rw_head + f->rw_n - 1) % f->nl]] == f->P) {
		s32 b;
		if (f->rw_n >= f->rwcap) {
			u32 v = (u32)f->rw[f->rw_head];
			f->rw_head = (f->rw_head + 1) % f->nl; f->rw_n--;
			if (f->bvalid[v] == 0) { f->n_dead++; comap_erase(f, v); } else comap_merge_reclaim(f, v);
		}
		b = comap_pop_free(f, COMAP_LOG); f->lkind[b] = COMAP_K_RW;
		f->rw[(f->rw_head + f->rw_n) % f->nl] = b; f->rw_n++;
	}
	return (u32)f->rw[(f->rw_head + f->rw_n - 1) % f->nl];
}

static void comap_log_append(struct comap *f, u32 b, u64 x)
{
	u32 ppn = b * f->P + f->lnext[b]++;
	comap_invalidate(f, x);
	f->p2l[ppn] = (u32)x; f->lmap[x] = ppn; f->bvalid[b]++; f->logpages++;
	comap_prog(f, ppn, DM_P_HOST);
}

/* = ftl_fast.c fast_write_page */
static void comap_blk_write_page(struct comap *f, u64 x)
{
	u32 lb = (u32)(x / f->P), off = (u32)(x % f->P);
	if (off == 0) {
		if (f->sw >= 0) { comap_seq_reclaim(f, (u32)f->sw); f->sw = -1; }
		f->sw = comap_pop_free(f, COMAP_LOG); f->lkind[f->sw] = COMAP_K_SW; f->llb[f->sw] = lb;
	}
	if (f->sw >= 0 && f->llb[f->sw] == lb) {
		if (f->lnext[f->sw] == off) {
			comap_log_append(f, (u32)f->sw, x);
			if (f->lnext[f->sw] == f->P) { comap_seq_reclaim(f, (u32)f->sw); f->sw = -1; }
			return;
		}
		comap_seq_reclaim(f, (u32)f->sw); f->sw = -1;
	}
	comap_log_append(f, comap_rw_block(f), x);
}

/* ---------------------------------------------------------------- page side */
/* page-area GC: live page -> block mapping through the random log (a reclaim run in rw_block sees x still page-mapped) */
static void comap_demote(struct comap *f, u64 x, u32 ppn)
{
	u32 b = comap_rw_block(f), np;
	comap_rd(f, ppn, DM_R_GC);
	f->bvalid[ppn / f->P]--; f->pmap[x] = DM_NONE32; comap_pg_clr(f, x); f->pm_valid--; comap_cmt_drop(f, (u32)x);
	np = b * f->P + f->lnext[b]++;
	f->p2l[np] = (u32)x; f->lmap[x] = np; f->bvalid[b]++; f->logpages++;
	comap_prog(f, np, DM_P_GC); f->n_demote++;
}

static void comap_page_gc(struct comap *f)
{
	s32 v = -1, bv = 0x7fffffff; u32 b, s, base;
	for (b = 0; b < f->NB; b++)
		if (f->btag[b] == COMAP_PAGE && (s32)b != f->pf_blk && f->bvalid[b] < bv) { bv = f->bvalid[b]; v = (s32)b; }
	if (v < 0) dm_die("comap: no page-area victim\n");
	f->n_pgc++; f->pgc_valid_sum += (u64)f->bvalid[v];
	base = (u32)v * f->P;
	for (s = 0; s < f->P && f->bvalid[v] > 0; s++) {
		u32 ppn = base + s, x = f->p2l[ppn];
		if (!((s + 1) % COMAP_RESCHED)) dm_cond_resched();
		if (x == DM_NONE32 || !comap_pg(f, x) || f->pmap[x] != ppn) continue;
		comap_demote(f, x, ppn);
	}
	if (f->bvalid[v] != 0) dm_die("comap: page gc left valid=%d\n", f->bvalid[v]);
	comap_erase(f, (u32)v); f->page_blocks--;
}

static u32 comap_pm_alloc(struct comap *f)
{
	if (f->pf_blk >= 0 && f->pf_next == f->P) f->pf_blk = -1;   /* a full frontier is an ordinary page block */
	if (f->pf_blk < 0) {
		while (f->page_blocks >= f->page_cap) comap_page_gc(f);
		f->pf_blk = comap_pop_free(f, COMAP_PAGE); f->pf_next = 0; f->page_blocks++;
	}
	return (u32)f->pf_blk * f->P + f->pf_next++;
}

/* = ftlsim CoMapSim::pm_write_page (dftl page_write on the page area) */
static void comap_pm_write_page(struct comap *f, u64 x)
{
	u32 ppn = comap_pm_alloc(f);
	if (comap_pg(f, x)) f->bvalid[f->pmap[x] / f->P]--;
	else { comap_invalidate_block(f, x); comap_pg_set(f, x); f->pm_valid++; }
	f->p2l[ppn] = (u32)x; f->pmap[x] = ppn; f->bvalid[ppn / f->P]++;
	comap_prog(f, ppn, DM_P_HOST);
	comap_cmt_update(f, (u32)x);
}

/* ---------------------------------------------------------------- feature collector + agent */
static inline u64 comap_dist(u64 o, const struct comap_req *r) { return o < r->s ? r->s - o : (o > r->e ? o - r->e : 0); }

static void comap_period_end(struct comap *f)
{
	u32 type, rwb, rnb, big, s2, b; u64 tv = 0; s64 frac;
	f->n_periods++;
	type = 2 * f->win_rnd > f->wn ? 0 : (10 * f->win_rea > 3 * f->wn ? 1 : 2);
	rwb = (u32)(f->per_rd * 10 / f->per_req); if (rwb > 9) rwb = 9;
	rnb = (u32)(f->per_rnd * 10 / f->per_req); if (rnb > 9) rnb = 9;
	big = f->per_pages > 6 * f->per_req;
	s2 = ((type * 10 + rwb) * 10 + rnb) * 2 + big;
	for (b = 0; b < f->NB; b++) tv += (u64)f->bvalid[b];
	frac = tv ? (s64)((f->pm_valid << 16) / tv) : 0;
	f->n_type[type]++;
	if (f->learn) {
		int a = 0, k;
		if (f->prev_s >= 0) {
			s64 d = frac - f->frac_prev, r, mq, *q;
			r = -(f->Tb ? (s64)((f->Rb << 16) / f->Tb) : 0) + (f->Tp ? (s64)((f->Rp << 16) / f->Tp) : 0) - (d < 0 ? -d : d) / 10;
			mq = f->Q[s2 * COMAP_NA];
			for (k = 1; k < COMAP_NA; k++) if (f->Q[s2 * COMAP_NA + k] > mq) mq = f->Q[s2 * COMAP_NA + k];
			q = &f->Q[f->prev_s * COMAP_NA + f->prev_a];
			*q += (r + 9 * mq / 10 - *q) / 10;
		}
		if (comap_xs(&f->ax) % 10 == 0) a = (int)(comap_xs(&f->ax) % COMAP_NA);
		else for (k = 1; k < COMAP_NA; k++) if (f->Q[s2 * COMAP_NA + k] > f->Q[s2 * COMAP_NA + a]) a = k;
		f->P_ppm = f->P_ppm * (u64)(100 + comap_pct[a]) / 100;
		if (f->P_ppm < 10000) f->P_ppm = 10000;
		if (f->P_ppm > 990000) f->P_ppm = 990000;
		f->prev_s = (int)s2; f->prev_a = a; f->n_act[a]++;
	}
	f->frac_prev = frac;
	f->tb_all += f->Tb; f->rb_all += f->Rb; f->tp_all += f->Tp; f->rp_all += f->Rp;
	f->per_req = f->per_rd = f->per_rnd = f->per_pages = f->Tb = f->Rb = f->Tp = f->Rp = 0;
}

/* ftlsim CoMapSim::new_req */
static void comap_new_req(struct comap *f, u64 s, u64 e, int rd)
{
	u8 rnd = 1; u32 j;
	if (f->wn) {
		u32 i = (f->wh + COMAP_W - 1) % COMAP_W; u8 rea = 0;
		for (j = 1; j < f->wn && !rea; j++) {
			const struct comap_req *q = &f->win[(i + COMAP_W - j) % COMAP_W];
			if (f->win[i].s < q->e && q->s < f->win[i].e) rea = 1;
		}
		f->win[i].rea = rea; f->win_rea += rea;
	}
	if (f->per_req == f->period) comap_period_end(f);
	if (f->wn) {
		u64 m = ~0ull, d; u32 kk = f->wn < COMAP_K ? f->wn : COMAP_K;
		for (j = 1; j <= kk; j++) { d = comap_dist(s, &f->win[(f->wh + COMAP_W - j) % COMAP_W]); if (d < m) m = d; }
		rnd = m > COMAP_DIST;
	}
	if (f->wn == COMAP_W) { f->win_rnd -= f->win[f->wh].rnd; f->win_rea -= f->win[f->wh].rea; } else f->wn++;
	f->win[f->wh].s = s; f->win[f->wh].e = e; f->win[f->wh].rnd = rnd; f->win[f->wh].rea = 0;
	f->wh = (f->wh + 1) % COMAP_W; f->win_rnd += rnd;
	f->per_req++; f->per_rd += (u64)rd; f->per_rnd += rnd;
}

/* ---------------------------------------------------------------- ops */
static void *comap_create(const struct dm_geom *g, const struct dm_flash_ops *fo, struct dm_stats *st, const char *params)
{
	struct comap *f = dm_zalloc(sizeof(*f)); u64 i, np, v, rem, per, lf = 500000, n, nbk, seed = 1, p0 = 500000;
	char *pc; size_t pl;
	if (!f) return NULL;
	f->g = *g; f->fo = *fo; f->st = st;
	f->P = g->P; f->NB = g->NB; f->T = g->T;
	f->L = g->L - g->L % g->P; f->NLB = (u32)(f->L / g->P);
	np = (u64)g->NB * g->P;
	if (np >= DM_NONE32 || f->L >= DM_NONE32) dm_die("comap: geometry exceeds 32-bit ppn/lpn\n");
	/* options separated by ' ' or ',' (as ftl_dftl.c) */
	pl = params ? strlen(params) : 0; pc = dm_zalloc(pl + 1);
	if (!pc) dm_die("comap: alloc failed\n");
	if (pl) memcpy(pc, params, pl);
	{ char *q; for (q = pc; *q; q++) if (*q == ',') *q = ' '; }
	f->cache_bytes = 12ull << 20;                                     /* ftlsim default */
	if (dm_param_u64(pc, "cache_bytes", &v)) f->cache_bytes = v;
	dm_param_u64(pc, "comap_logfrac_ppm", &lf);                       /* ftlsim comap_logfrac x 1e6 */
	f->period = 4096; if (dm_param_u64(pc, "comap_period", &v)) f->period = v;
	dm_param_u64(pc, "comap_seed", &seed);
	dm_param_u64(pc, "comap_p0", &p0);
	f->learn = 1; if (dm_param_u64(pc, "comap_learn", &v)) f->learn = v != 0;
	f->tpbuf = 1; if (dm_param_u64(pc, "comap_tpbuf", &v)) f->tpbuf = v != 0;
	dm_free(pc);
	/* DRAM split (ftlsim CoMapSim constructor) */
	f->ntp = (f->L + COMAP_TP - 1) / COMAP_TP;
	f->fixed_bytes = (u64)f->NLB * 4 + (f->L + 7) / 8 + f->ntp * 4;
	if (f->cache_bytes <= f->fixed_bytes) dm_die("comap: cache_bytes %llu <= block map + bitmap + GTD (%llu)\n",
						     (unsigned long long)f->cache_bytes, (unsigned long long)f->fixed_bytes);
	rem = f->cache_bytes - f->fixed_bytes; per = ((u64)f->P * 80 + 6) / 7;
	n = rem * lf / 1000000 / per; if (n < 2) n = 2;
	f->nl = (u32)n; f->rwcap = f->nl - 1; f->log_bytes = n * per;
	if (f->log_bytes >= rem) dm_die("comap: budget too small for 2 log blocks + a CMT\n");
	f->cmt_bytes = rem - f->log_bytes; f->cmt_cap = f->cmt_bytes * 7 / 80;
	if ((s64)f->NB - (s64)f->NLB - (s64)f->T - (s64)f->nl < 2 || f->cmt_cap < 1 || f->cmt_cap >= DM_NONE32)
		dm_die("comap: cmt_cap=%llu, page area %lld blocks (NB=%u NLB=%u nl=%u)\n", (unsigned long long)f->cmt_cap,
		       (long long)f->NB - (long long)f->NLB - (long long)f->T - (long long)f->nl, f->NB, f->NLB, f->nl);
	f->page_cap = f->NB - f->NLB - f->T - f->nl;

	f->dmap = dm_zalloc(sizeof(u32) * f->NLB); f->lmap = dm_zalloc(sizeof(u32) * f->L); f->pmap = dm_zalloc(sizeof(u32) * f->L);
	f->pbit = dm_zalloc(sizeof(u64) * ((f->L + 63) / 64)); f->p2l = dm_zalloc(sizeof(u32) * np);
	f->btag = dm_zalloc(g->NB); f->lkind = dm_zalloc(g->NB); f->lnext = dm_zalloc(sizeof(u32) * g->NB); f->llb = dm_zalloc(sizeof(u32) * g->NB);
	f->bvalid = dm_zalloc(sizeof(s32) * g->NB); f->freelist = dm_zalloc(sizeof(s32) * g->NB); f->rw = dm_zalloc(sizeof(s32) * f->nl);
	f->Q = dm_zalloc(sizeof(s64) * COMAP_NS * COMAP_NA);
	f->nnodes = (u32)f->cmt_cap + 1;
	f->nodes = dm_zalloc(sizeof(struct comap_node) * f->nnodes);
	for (nbk = 1; nbk < f->nnodes; nbk <<= 1) ;
	f->hmask = (u32)(nbk - 1);
	f->buckets = dm_zalloc(sizeof(u32) * nbk);
	if (!f->dmap || !f->lmap || !f->pmap || !f->pbit || !f->p2l || !f->btag || !f->lkind || !f->lnext || !f->llb ||
	    !f->bvalid || !f->freelist || !f->rw || !f->Q || !f->nodes || !f->buckets) dm_die("comap: alloc failed\n");
	for (i = 0; i < f->NLB; i++) f->dmap[i] = DM_NONE32;
	for (i = 0; i < f->L; i++) { f->lmap[i] = DM_NONE32; f->pmap[i] = DM_NONE32; if (!(i & 0xFFFFFF)) dm_cond_resched(); }
	for (i = 0; i < np; i++) { f->p2l[i] = DM_NONE32; if (!(i & 0xFFFFFF)) dm_cond_resched(); }
	for (i = 0; i < g->NB; i++) f->llb[i] = DM_NONE32;
	for (i = 0; i < g->NB; i++) f->freelist[i] = (s32)(g->NB - 1 - i);   /* LIFO, block 0 first */
	f->nfree = g->NB; f->sw = -1; f->pf_blk = -1;
	for (i = 0; i < nbk; i++) f->buckets[i] = DM_NONE32;
	for (i = 0; i < f->nnodes; i++) f->nodes[i].hnext = (i + 1 < f->nnodes) ? (u32)(i + 1) : DM_NONE32;
	f->free_node = 0; f->lru_head = f->lru_tail = DM_NONE32; f->tp_buf = ~0ull;
	f->P_ppm = p0; f->prev_s = -1;
	f->rx = 0x9E3779B97F4A7C15ull ^ (seed * 0xBF58476D1CE4E5B9ull); if (!f->rx) f->rx = 1;
	f->ax = 0xD1B54A32D192ED03ull ^ (seed * 0x94D049BB133111EBull); if (!f->ax) f->ax = 1;
	dm_log("comap: Lc=%llu (of %llu) NB=%u NLB=%u P=%u T=%u | DRAM %llu B: block map %u + bitmap %llu + GTD %llu, log %u blocks "
	       "(SW + %u RW) %llu, CMT %llu entries %llu | page area <= %u blocks | period %llu learn %d tpbuf %d\n",
	       (unsigned long long)f->L, (unsigned long long)g->L, f->NB, f->NLB, f->P, f->T, (unsigned long long)f->cache_bytes,
	       f->NLB * 4, (unsigned long long)((f->L + 7) / 8), (unsigned long long)(f->ntp * 4), f->nl, f->rwcap,
	       (unsigned long long)f->log_bytes, (unsigned long long)f->cmt_cap, (unsigned long long)f->cmt_bytes, f->page_cap,
	       (unsigned long long)f->period, f->learn, f->tpbuf);
	return f;
}

static void comap_destroy(void *c)
{
	struct comap *f = c;
	dm_free(f->dmap); dm_free(f->lmap); dm_free(f->pmap); dm_free(f->pbit); dm_free(f->p2l); dm_free(f->btag);
	dm_free(f->lkind); dm_free(f->lnext); dm_free(f->llb); dm_free(f->bvalid); dm_free(f->freelist); dm_free(f->rw);
	dm_free(f->Q); dm_free(f->nodes); dm_free(f->buckets); dm_free(f);
}

static void comap_write(void *c, u64 lpn, u64 n)
{
	struct comap *f = c; u64 p;
	f->st->host_pages += n;
	if (lpn >= f->L) return;                 /* tail pages beyond the last whole LB do not exist (as FAST) */
	if (lpn + n > f->L) n = f->L - lpn;
	f->rd_run = 0;
	comap_new_req(f, lpn, lpn + n, 0); f->per_pages += n;
	if ((comap_xs(&f->rx) >> 11) % 1000000 < f->P_ppm) {
		f->req_page++; f->pages_page += n;
		for (p = lpn; p < lpn + n; p++) comap_pm_write_page(f, p);
	} else {
		f->req_block++; f->pages_block += n;
		for (p = lpn; p < lpn + n; p++) comap_blk_write_page(f, p);
	}
}

/* ftlsim CoMapSim::read_lookup, per page */
static void comap_read(void *c, u64 lpn, u64 n)
{
	struct comap *f = c; u64 x;
	for (x = lpn; x < lpn + n && x < f->L; x++) {
		u32 i = (f->wh + COMAP_W - 1) % COMAP_W, ppn; u8 rnd;
		if (f->rd_run && x == f->win[i].e) f->win[i].e++;
		else { comap_new_req(f, x, x + 1, 1); f->rd_run = 1; i = (f->wh + COMAP_W - 1) % COMAP_W; }
		f->per_pages++;
		rnd = f->win[i].rnd;
		f->host_read_lookups++;
		if (comap_pg(f, x)) {
			u64 m0 = f->st->read[DM_R_MAP];
			comap_cmt_read(f, (u32)x);
			f->map_rd_host_read += f->st->read[DM_R_MAP] - m0;
			f->Tp++; f->Rp += rnd;
			comap_rd(f, f->pmap[x], DM_R_HOST);
		} else if ((ppn = comap_latest(f, x)) != DM_NONE32) {
			f->Tb++; f->Rb += rnd;
			comap_rd(f, ppn, DM_R_HOST);
		}
	}
}

static void comap_flush(void *c) { (void)c; }

/* ftlsim CoMapSim::mem_bytes: block map + bitmap + GTD + hash(log pages, 8) + hash(CMT entries, 8), 8 B / 0.7 each */
static u64 comap_mem(void *c)
{
	struct comap *f = c;
	return f->fixed_bytes + (f->logpages * 80 + 3) / 7 + (f->cmt_size * 80 + 3) / 7;
}

/* ftlsim CoMapSim::verify */
static int comap_verify(void *c)
{
	struct comap *f = c; u64 x, lp = 0, pv = 0, cnt = 0; u32 b, i, prev = DM_NONE32, nd = 0, nlg = 0, npg = 0; int bad = 0;
	s32 *v = dm_zalloc(sizeof(s32) * f->NB);
	if (!v) return 1;
	for (x = 0; x < f->L && !bad; x++) {
		u32 p;
		if (!(x & 0xFFFFF)) dm_cond_resched();
		if (comap_pg(f, x)) {
			p = f->pmap[x];
			if (p == DM_NONE32 || f->lmap[x] != DM_NONE32 || f->btag[p / f->P] != COMAP_PAGE || f->p2l[p] != (u32)x) bad = 1;
			pv++;
		} else if (f->pmap[x] != DM_NONE32) bad = 1;
		if (f->lmap[x] != DM_NONE32) { lp++; if (f->btag[f->lmap[x] / f->P] != COMAP_LOG || f->p2l[f->lmap[x]] != (u32)x) bad = 1; }
		p = comap_latest(f, x);
		if (p != DM_NONE32) { v[p / f->P]++; if (f->p2l[p] != (u32)x) bad = 1; }
	}
	for (b = 0; b < f->NB && !bad; b++) {
		if (v[b] != f->bvalid[b]) bad = 1;
		nd += f->btag[b] == COMAP_DATA; nlg += f->btag[b] == COMAP_LOG; npg += f->btag[b] == COMAP_PAGE;
	}
	dm_free(v);
	if (lp != f->logpages || pv != f->pm_valid) bad = 1;
	if (npg != f->page_blocks || npg > f->page_cap || nlg > f->nl || nd > f->NLB || f->rw_n > f->rwcap || nd + nlg + npg + f->nfree != f->NB) bad = 1;
	/* CMT: LRU list consistent, every node findable, size <= cap, only page-mapped entries */
	for (i = f->lru_head; i != DM_NONE32 && !bad; i = f->nodes[i].next) {
		if (f->nodes[i].prev != prev || comap_find(f, f->nodes[i].lpn) != i || f->nodes[i].lpn >= f->L || !comap_pg(f, f->nodes[i].lpn)) bad = 1;
		prev = i; if (++cnt > f->cmt_size) bad = 1;
	}
	if (!bad && (cnt != f->cmt_size || f->lru_tail != prev || f->cmt_size > f->cmt_cap)) bad = 1;
	return bad;
}

static void comap_report(void *c, char *buf, int len)
{
	struct comap *f = c; u64 tv = 0; u32 b;
	for (b = 0; b < f->NB; b++) tv += (u64)f->bvalid[b];
	snprintf(buf, len, "\"comap\": {\"Lc\": %llu, \"NLB\": %u, \"log_blocks\": %u, \"rw_cap\": %u, \"cmt_cap\": %llu, \"page_cap_blocks\": %u, "
		 "\"P_end_ppm\": %llu, \"page_mapped_end\": %llu, \"page_mapped_of_valid_ppm\": %llu, \"periods\": %llu, "
		 "\"actions\": [%llu,%llu,%llu,%llu,%llu], \"access_type\": [%llu,%llu,%llu], \"write_req_page\": %llu, \"write_req_block\": %llu, "
		 "\"pages_page\": %llu, \"pages_block\": %llu, \"switch\": %llu, \"partial\": %llu, \"full\": %llu, \"dead_reclaim\": %llu, "
		 "\"merge_reclaim\": %llu, \"assoc_sum\": %llu, \"page_gc\": %llu, \"page_gc_valid_sum\": %llu, \"demoted\": %llu, \"pad_progs\": %llu, "
		 "\"host_read_lookups\": %llu, \"map_reads_host_read\": %llu, \"reads_block\": %llu, \"reads_page\": %llu, \"cmt_size\": %llu, \"log_pages_end\": %llu}",
		 (unsigned long long)f->L, f->NLB, f->nl, f->rwcap, (unsigned long long)f->cmt_cap, f->page_cap,
		 (unsigned long long)f->P_ppm, (unsigned long long)f->pm_valid, tv ? (unsigned long long)(f->pm_valid * 1000000 / tv) : 0ull,
		 (unsigned long long)f->n_periods, (unsigned long long)f->n_act[0], (unsigned long long)f->n_act[1], (unsigned long long)f->n_act[2],
		 (unsigned long long)f->n_act[3], (unsigned long long)f->n_act[4], (unsigned long long)f->n_type[0], (unsigned long long)f->n_type[1],
		 (unsigned long long)f->n_type[2], (unsigned long long)f->req_page, (unsigned long long)f->req_block, (unsigned long long)f->pages_page,
		 (unsigned long long)f->pages_block, (unsigned long long)f->n_switch, (unsigned long long)f->n_partial, (unsigned long long)f->n_full,
		 (unsigned long long)f->n_dead, (unsigned long long)f->n_merge_reclaim, (unsigned long long)f->assoc_sum, (unsigned long long)f->n_pgc,
		 (unsigned long long)f->pgc_valid_sum, (unsigned long long)f->n_demote, (unsigned long long)f->n_pad,
		 (unsigned long long)f->host_read_lookups, (unsigned long long)f->map_rd_host_read, (unsigned long long)(f->tb_all + f->Tb),
		 (unsigned long long)(f->tp_all + f->Tp), (unsigned long long)f->cmt_size, (unsigned long long)f->logpages);
}

static u64 comap_logical_pages(void *c) { return ((struct comap *)c)->L; }

const struct dm_ftl_ops dm_policy = {
	.logical_pages = comap_logical_pages,
	.name = "comap", .create = comap_create, .destroy = comap_destroy, .write = comap_write, .read = comap_read,
	.flush = comap_flush, .mem_bytes = comap_mem, .verify = comap_verify, .report = comap_report,
};
