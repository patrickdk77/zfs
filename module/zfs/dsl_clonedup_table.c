// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */
/*
 * Copyright (c) 2026, Patrick Domack. All rights reserved.
 */

/*
 * The clonedup table.
 *
 * A run learns which blocks have duplicates and forgets it when it
 * ends.  The table keeps that on disk, one 32-byte entry per known
 * duplicate, naming one place that holds the block.  Known duplicates
 * are the groups a run finds, cloned or skipped, and every block the
 * BRT shares.  The clonedup_table pool property's scope all also
 * keeps every other block, in a second, unshared sub-table.
 *
 * Only runs, the hints of sends, and the writes and lookups of
 * receives touch the table.  No write, free, read, clone or destroy
 * looks it up, and import reads none of it.  A wrong
 * or missing entry costs a hint and nothing else, so damage is
 * counted and skipped, and -f rebuilds the whole table.
 *
 * The key space is split into ranges, each with a base and an overlay
 * segment per sub-table.  A run works one partition of the key space
 * at a time, and every walk it makes over a partition runs at txg 0.
 * Before the walk the zthr reads the partition's entries into a
 * sorted array of 16 bytes an entry.  The walk's hook counts each
 * entry's places and checks that its own place is still there.  After
 * the apply, the zthr merges the array's verdicts, the groups the
 * apply settled and the places the walk spilled into new segments.
 * Sync tasks write them, zfs_clonedup_table_txg_bytes a txg at most,
 * and a last one installs them and retires what they replace.
 * Retired objects are freed a span a txg, once no reader holds the
 * generation they belong to.
 *
 * An entry whose place died, or that names a head-only place while a
 * snapshot holds another, gets the re-home bit.  The next run's walk
 * keeps the best place for it in a 48-byte slot, and the entry moves
 * there.  The range record counts those entries, so a run knows the
 * slot bytes before it plans its partitions.
 */

#include <sys/dsl_clonedup_table.h>
#include <sys/dsl_clonedup_hint.h>
#include <sys/dsl_pool.h>
#include <sys/dsl_scan.h>
#include <sys/dsl_dataset.h>
#include <sys/dsl_dir.h>
#include <sys/dsl_synctask.h>
#include <sys/dmu_tx.h>
#include <sys/dmu_objset.h>
#include <sys/dnode.h>
#include <sys/dbuf.h>
#include <sys/zap.h>
#include <sys/zfeature.h>
#include <sys/spa.h>
#include <sys/spa_impl.h>
#include <sys/arc.h>
#include <sys/zio.h>
#include <sys/brt.h>
#include <sys/txg.h>
#include <sys/zthr.h>
#include <cityhash.h>

/*
 * Test only: ms to sleep before each write a run or a receive hands
 * to sync, before the zthr frees an ended run's state, and per 1024
 * entries a send's copy reads.
 */
static uint_t zfs_clonedup_table_delay_ms = 0;

/*
 * Allocated bytes one txg takes of a run's or a receive's write,
 * copies included.  A write past it goes on in the txgs after, as
 * they turn over on their own.
 */
static uint64_t zfs_clonedup_table_txg_bytes = 32ULL << 20;
/* Smallest write a txg takes, whatever the memory cap leaves. */
#define	DCT_CHUNK_MIN		(64ULL << 10)
/* Blocks a reader holds at once. */
#define	DCT_RD_BLKS		4
/* Datasets held under one config lock hold. */
#define	DCT_HOLD_BATCH		64
/* Indirect spans of a retired object freed a txg. */
#define	DCT_FREE_SPANS		16
/* Retired objects freed a txg, and looked at to find them. */
#define	DCT_FREE_BATCH		16
#define	DCT_FREE_LOOK		(16 * DCT_FREE_BATCH)
/*
 * What the readers, the queue and the builders of a partition take
 * besides the arrays.  The array plan leaves it out of half the cap.
 */
#define	DCT_IO_RESERVE		(4 * DCT_RD_BLKS * DCT_BLKSZ + \
	2 * DCT_CHUNK_MIN + 4 * DCT_BLKSZ)
#define	DCT_PLAN_MIN		(64ULL << 10)

static dsl_clonedup_tw_t *
dct_tw(dsl_clonedup_t *dcl)
{
	return (&dcl->dcl_tbl->dtb_tw);
}

static uint64_t
dct_prop16(uint64_t prop)
{
	return (cityhash1(prop) & 0xffff);
}

static uint64_t
dct_digest(uint64_t object, uint64_t blkid, uint64_t lbirth)
{
	return (cityhash3(object, blkid, lbirth) & DTL_DIGEST_MASK);
}

static uint64_t
dct_digest_ent(const dsl_clonedup_tent_t *e)
{
	return (dct_digest(DCT_OBJECT(e), DCT_BLKID(e),
	    DCT_LBIRTH(e)));
}

static uint64_t
dct_hi(uint64_t lo, uint64_t bits)
{
	if (bits == 0)
		return (UINT64_MAX);
	if (bits >= 64)
		return (lo);
	return (lo | (UINT64_MAX >> bits));
}

static boolean_t
dct_in(uint64_t key, uint64_t lo, uint64_t bits)
{
	return (key >= lo && key <= dct_hi(lo, bits));
}

static int
dct_cmp(const dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b)
{
	int c = TREE_CMP(DCT_KEY(a), DCT_KEY(b));

	if (c != 0)
		return (c);
	return (TREE_CMP(DCT_PROP16(a), DCT_PROP16(b)));
}

static int
dct_ent_compare(const void *a, const void *b)
{
	return (dct_cmp(a, b));
}

static int
dct_cand_compare(const void *a, const void *b)
{
	return (dct_cmp(&((const dsl_clonedup_tcand_t *)a)->dtc_ent,
	    &((const dsl_clonedup_tcand_t *)b)->dtc_ent));
}

static int
dct_range_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dsl_clonedup_range_t *)a)->dcr_lo,
	    ((const dsl_clonedup_range_t *)b)->dcr_lo));
}

static boolean_t
dct_eq(const dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b)
{
	return (a->dte_w[0] == b->dte_w[0] && a->dte_w[1] ==
	    b->dte_w[1] && (a->dte_w[2] & DCT_W2_DISK) ==
	    (b->dte_w[2] & DCT_W2_DISK) && a->dte_w[3] ==
	    b->dte_w[3]);
}

/* What a property value asks the segments' level 0 blocks to be. */
static uint64_t
dct_policy(uint64_t prop)
{
	uint64_t b = prop - ZPOOL_CLONEDUP_TABLE_ON;
	uint64_t pol = DCT_POLICY_VALID;

	if (b & ZPOOL_CLONEDUP_TABLE_SPECIAL)
		pol |= DCT_POLICY_SPECIAL;
	if (b & ZPOOL_CLONEDUP_TABLE_FULL)
		pol |= DCT_POLICY_FULL;
	return (pol);
}

static boolean_t
dct_scope_all(uint64_t prop)
{
	return (prop != ZPOOL_CLONEDUP_TABLE_OFF &&
	    ((prop - ZPOOL_CLONEDUP_TABLE_ON) &
	    ZPOOL_CLONEDUP_TABLE_ALL) != 0);
}

/*
 * The root ZAP.
 */
static int
dct_root(objset_t *mos, uint64_t *rootp)
{
	return (zap_lookup(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_CLONEDUP_TABLE, sizeof (uint64_t), 1, rootp));
}

static uint64_t
dct_get(objset_t *mos, uint64_t root, const char *name)
{
	uint64_t v = 0;

	if (zap_lookup(mos, root, name, sizeof (uint64_t), 1, &v) !=
	    0)
		v = 0;
	return (v);
}

/*
 * The root of a table this code reads and writes.  ENOENT means the
 * pool has none.  ENOTSUP means a later version, or a version key
 * that does not read as one integer, which nothing here reads,
 * writes or frees, and a run indexes as if there were no table.
 * EINVAL means an earlier version, read as such, which syncing
 * context discards, see dct_root_old().
 */
static int
dct_root_v(dsl_clonedup_t *dcl, objset_t *mos, uint64_t *rootp)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t v = 0;
	boolean_t note;
	int err;
	int verr;

	if ((err = dct_root(mos, rootp)) != 0)
		return (err);
	verr = zap_lookup(mos, *rootp, DCT_ROOT_VERSION,
	    sizeof (uint64_t), 1, &v);
	if (verr == 0 && v == DCT_VERSION)
		return (0);
	if (verr == 0 && v < DCT_VERSION)
		return (SET_ERROR(EINVAL));
	mutex_enter(&tb->dtb_lock);
	note = !tb->dtb_newer_seen;
	tb->dtb_newer_seen = B_TRUE;
	mutex_exit(&tb->dtb_lock);
	if (note && verr != 0) {
		zfs_dbgmsg("clonedup: %s: the table's version does "
		    "not read, error %d, and the table is left alone",
		    spa_name(dcl->dcl_dp->dp_spa), verr);
	} else if (note) {
		zfs_dbgmsg("clonedup: %s: the table has version "
		    "%llu, newer than %d, and is left alone",
		    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)v,
		    DCT_VERSION);
	}
	return (SET_ERROR(ENOTSUP));
}

static void dct_root_old(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx);

static void
dct_set(objset_t *mos, uint64_t root, const char *name, uint64_t v,
    dmu_tx_t *tx)
{
	VERIFY0(zap_update(mos, root, name, sizeof (uint64_t), 1, &v,
	    tx));
}

static void
dct_entries_get(objset_t *mos, uint64_t root, uint64_t *e)
{
	e[0] = e[1] = 0;
	if (zap_lookup(mos, root, DCT_ROOT_ENTRIES, sizeof (uint64_t),
	    DCT_NSUB, e) != 0)
		e[0] = e[1] = 0;
}

static void
dct_entries_set(objset_t *mos, uint64_t root, const uint64_t *e,
    dmu_tx_t *tx)
{
	VERIFY0(zap_update(mos, root, DCT_ROOT_ENTRIES,
	    sizeof (uint64_t), DCT_NSUB, e, tx));
}

static void
dct_gen_set(dsl_clonedup_tbl_t *tb, uint64_t gen)
{
	mutex_enter(&tb->dtb_lock);
	tb->dtb_gen = gen;
	tb->dtb_gen_ok = B_TRUE;
	mutex_exit(&tb->dtb_lock);
}

/* The range records changed, in syncing context. */
static void
dct_rgen_bump(dsl_clonedup_tbl_t *tb)
{
	mutex_enter(&tb->dtb_lock);
	tb->dtb_rgen++;
	mutex_exit(&tb->dtb_lock);
}

/* Bump the generation in syncing context, and return the new one. */
static uint64_t
dct_gen_bump(dsl_clonedup_tbl_t *tb, objset_t *mos, uint64_t root,
    dmu_tx_t *tx)
{
	uint64_t gen = dct_get(mos, root, DCT_ROOT_GEN) + 1;

	dct_set(mos, root, DCT_ROOT_GEN, gen, tx);
	dct_gen_set(tb, gen);
	return (gen);
}

static uint64_t
dct_root_create(dsl_pool_t *dp, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t zero[DCT_NSUB] = { 0, 0 };
	uint64_t root;
	uint64_t obj;

	ASSERT(dmu_tx_is_syncing(tx));
	root = zap_create_link(mos, DMU_OTN_ZAP_METADATA,
	    DMU_POOL_DIRECTORY_OBJECT, DMU_POOL_CLONEDUP_TABLE, tx);
	dct_set(mos, root, DCT_ROOT_VERSION, DCT_VERSION, tx);
	dct_set(mos, root, DCT_ROOT_SCOPE, 0, tx);
	dct_set(mos, root, DCT_ROOT_GEN, 1, tx);
	dct_set(mos, root, DCT_ROOT_TXG, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDED, 0, tx);
	dct_set(mos, root, DCT_ROOT_DISCARD, 0, tx);
	dct_set(mos, root, DCT_ROOT_LINEAGES, 0, tx);
	dct_entries_set(mos, root, zero, tx);
	obj = dmu_object_alloc(mos, DMU_OTN_UINT64_METADATA,
	    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
	dct_set(mos, root, DCT_ROOT_DICT, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_RANGES, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_PENDING, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_FREEING, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_STUCK, obj, tx);
	dct_gen_set(dp->dp_clonedup->dcl_tbl, 1);
	zfs_dbgmsg("clonedup: %s: created the table, root %llu",
	    spa_name(dp->dp_spa), (u_longlong_t)root);
	return (root);
}

/*
 * Generations.  A reader pins the one it reads, and an object
 * retired by the install that made generation g is freed only once
 * no reader holds a generation below g.
 */
static uint64_t
dct_pin(dsl_clonedup_tbl_t *tb)
{
	dsl_clonedup_tpin_t *p;
	dsl_clonedup_tpin_t *np;
	uint64_t gen;

	np = kmem_zalloc(sizeof (*np), KM_SLEEP);
	mutex_enter(&tb->dtb_lock);
	gen = tb->dtb_gen;
	for (p = list_head(&tb->dtb_pins); p != NULL;
	    p = list_next(&tb->dtb_pins, p)) {
		if (p->dtp_gen == gen)
			break;
	}
	if (p == NULL) {
		p = np;
		np = NULL;
		p->dtp_gen = gen;
		list_insert_tail(&tb->dtb_pins, p);
	}
	p->dtp_count++;
	mutex_exit(&tb->dtb_lock);
	if (np != NULL)
		kmem_free(np, sizeof (*np));
	return (gen);
}

static void
dct_unpin(dsl_clonedup_tbl_t *tb, uint64_t gen)
{
	dsl_clonedup_tpin_t *p;

	mutex_enter(&tb->dtb_lock);
	for (p = list_head(&tb->dtb_pins); p != NULL;
	    p = list_next(&tb->dtb_pins, p)) {
		if (p->dtp_gen == gen)
			break;
	}
	if (p != NULL && --p->dtp_count == 0)
		list_remove(&tb->dtb_pins, p);
	else
		p = NULL;
	mutex_exit(&tb->dtb_lock);
	if (p != NULL)
		kmem_free(p, sizeof (*p));
}

static uint64_t
dct_pin_min(dsl_clonedup_tbl_t *tb)
{
	dsl_clonedup_tpin_t *p;
	uint64_t min = UINT64_MAX;

	mutex_enter(&tb->dtb_lock);
	for (p = list_head(&tb->dtb_pins); p != NULL;
	    p = list_next(&tb->dtb_pins, p))
		min = MIN(min, p->dtp_gen);
	mutex_exit(&tb->dtb_lock);
	return (min);
}

/*
 * The range ZAP.
 */
static void
dct_range_name(uint64_t lo, char *buf, size_t len)
{
	(void) snprintf(buf, len, "%016llx", (u_longlong_t)lo);
}

static boolean_t
dct_range_valid(const dsl_clonedup_range_t *r)
{
	if (r->dcr_bits > 64)
		return (B_FALSE);
	if (r->dcr_bits < 64 && r->dcr_bits != 0 &&
	    (r->dcr_lo & (UINT64_MAX >> r->dcr_bits)) != 0)
		return (B_FALSE);
	if (r->dcr_bits == 0 && r->dcr_lo != 0)
		return (B_FALSE);
	return (B_TRUE);
}

/*
 * Read every record, sorted by first key.  A record that does not
 * parse, or that overlaps the one before it, is left out and counted
 * as damage.
 */
static int
dct_ranges_read(dsl_clonedup_t *dcl, uint64_t robj,
    dsl_clonedup_range_t **rp, uint64_t *np, uint64_t *capp)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dsl_clonedup_range_t *r = NULL;
	uint64_t n = 0;
	uint64_t cap = 0;
	uint64_t keep = 0;
	zap_cursor_t zc;
	zap_attribute_t *za;
	int err;

	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, robj);
	    (err = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (za->za_integer_length != sizeof (uint64_t) ||
		    za->za_num_integers != DCT_RANGE_WORDS) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		if (n == cap) {
			uint64_t ncap = MAX(16, cap * 2);
			dsl_clonedup_range_t *nr = vmem_zalloc(ncap *
			    sizeof (*nr), KM_SLEEP);

			if (r != NULL) {
				memcpy(nr, r, n * sizeof (*nr));
				vmem_free(r, cap * sizeof (*r));
			}
			r = nr;
			cap = ncap;
		}
		if (zap_lookup(mos, robj, za->za_name,
		    sizeof (uint64_t), DCT_RANGE_WORDS, &r[n]) != 0 ||
		    !dct_range_valid(&r[n])) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		n++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (err != ENOENT) {
		if (r != NULL)
			vmem_free(r, cap * sizeof (*r));
		return (err);
	}
	if (n > 1)
		qsort(r, n, sizeof (*r), dct_range_compare);
	for (uint64_t i = 0; i < n; i++) {
		if (keep > 0 && r[i].dcr_lo <=
		    dct_hi(r[keep - 1].dcr_lo,
		    r[keep - 1].dcr_bits)) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		r[keep++] = r[i];
	}
	*rp = r;
	*np = keep;
	*capp = cap;
	return (0);
}

static void
dct_ranges_free(dsl_clonedup_range_t *r, uint64_t cap)
{
	if (r != NULL)
		vmem_free(r, cap * sizeof (*r));
}

/*
 * Retiring.  An object goes on the freeing ZAP with the generation
 * whose install retired it.  Objects no reader ever saw go with 0.
 */
static void
dct_retire(objset_t *mos, uint64_t root, uint64_t obj, uint64_t gen,
    dmu_tx_t *tx)
{
	uint64_t freeing = dct_get(mos, root, DCT_ROOT_FREEING);
	int err;

	if (obj == 0 || freeing == 0)
		return;
	err = zap_add_int_key(mos, freeing, obj, gen, tx);
	VERIFY(err == 0 || err == EEXIST);
}

/* Move every object of a ZAP of object numbers to freeing. */
static void
dct_retire_all(dsl_pool_t *dp, uint64_t root, uint64_t zobj,
    uint64_t gen, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t batch[DCT_FREE_BATCH];
	uint_t n;

	if (zobj == 0)
		return;
	za = zap_attribute_alloc();
	do {
		n = 0;
		for (zap_cursor_init(&zc, mos, zobj); n <
		    DCT_FREE_BATCH && zap_cursor_retrieve(&zc, za) ==
		    0; zap_cursor_advance(&zc))
			batch[n++] = zfs_strtonum(za->za_name, NULL);
		zap_cursor_fini(&zc);
		for (uint_t i = 0; i < n; i++) {
			VERIFY0(zap_remove_int(mos, zobj, batch[i],
			    tx));
			dct_retire(mos, root, batch[i], gen, tx);
		}
	} while (n == DCT_FREE_BATCH);
	zap_attribute_free(za);
	mutex_enter(&dp->dp_clonedup->dcl_tbl->dtb_lock);
	dp->dp_clonedup->dcl_tbl->dtb_freeing = B_TRUE;
	mutex_exit(&dp->dp_clonedup->dcl_tbl->dtb_lock);
}

static void
dct_range_retire(objset_t *mos, uint64_t root,
    const dsl_clonedup_range_t *r, int sub, uint64_t gen,
    dmu_tx_t *tx)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		if (sub >= 0 && s != sub)
			continue;
		for (int l = 0; l < DCT_NLEVEL; l++) {
			dct_retire(mos, root, r->dcr_lv[s][l].dtv_seg,
			    gen, tx);
			dct_retire(mos, root,
			    r->dcr_lv[s][l].dtv_fence, gen, tx);
		}
	}
}

/*
 * Lineages.  A run reads the dictionary once, keeps it by head
 * object, and writes back the records it changed.
 */
static int
dct_lin_compare(const void *a, const void *b)
{
	return (TREE_CMP(
	    ((const dsl_clonedup_tlin_t *)a)->dln_phys.dlp_head,
	    ((const dsl_clonedup_tlin_t *)b)->dln_phys.dlp_head));
}

static void dct_mem_add(uint64_t *v, int64_t delta);

static void
dct_mem_run(dsl_clonedup_t *dcl, int64_t delta)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&tw->tw_mem_run, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

static dsl_clonedup_tlin_t *
dct_lin_find(dsl_clonedup_tw_t *tw, uint64_t head)
{
	dsl_clonedup_tlin_t probe;

	probe.dln_phys.dlp_head = head;
	return (avl_find(&tw->tw_heads, &probe, NULL));
}

static dsl_clonedup_tlin_t *
dct_lin_add(dsl_clonedup_t *dcl, const dsl_clonedup_tlin_phys_t *ph,
    boolean_t dirty)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tlin_t *l;
	dsl_clonedup_tlin_t *old;
	int64_t grow = sizeof (*l);

	if (tw->tw_nlin > DCT_LINEAGE_MAX)
		return (NULL);
	if (tw->tw_nlin == tw->tw_lincap) {
		uint64_t ncap = MAX(64, tw->tw_lincap * 2);
		dsl_clonedup_tlin_t **nl = vmem_zalloc(ncap *
		    sizeof (*nl), KM_SLEEP);

		if (tw->tw_lin != NULL) {
			memcpy(nl, tw->tw_lin, tw->tw_nlin *
			    sizeof (*nl));
			vmem_free(tw->tw_lin,
			    tw->tw_lincap * sizeof (*nl));
		}
		grow += (ncap - tw->tw_lincap) * sizeof (*nl);
		tw->tw_lin = nl;
		tw->tw_lincap = ncap;
	}
	l = kmem_zalloc(sizeof (*l), KM_SLEEP);
	l->dln_idx = tw->tw_nlin;
	l->dln_phys = *ph;
	if (dirty)
		l->dln_run |= DLN_DIRTY;
	tw->tw_lin[tw->tw_nlin++] = l;
	/*
	 * A head whose object number a new dataset took has a dead
	 * record and a live one.  Lookups by head find the live one.
	 */
	old = avl_find(&tw->tw_heads, l, NULL);
	if (old != NULL && (old->dln_phys.dlp_flags & DLP_F_DEAD) &&
	    !(ph->dlp_flags & DLP_F_DEAD))
		avl_remove(&tw->tw_heads, old);
	if (avl_find(&tw->tw_heads, l, NULL) == NULL)
		avl_add(&tw->tw_heads, l);
	dct_mem_run(dcl, grow);
	return (l);
}

static void
dct_lin_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	void *cookie = NULL;
	int64_t freed;

	while (avl_destroy_nodes(&tw->tw_heads, &cookie) != NULL)
		;
	avl_destroy(&tw->tw_heads);
	avl_create(&tw->tw_heads, dct_lin_compare,
	    sizeof (dsl_clonedup_tlin_t),
	    offsetof(dsl_clonedup_tlin_t, dln_node));
	for (uint64_t i = 0; i < tw->tw_nlin; i++)
		kmem_free(tw->tw_lin[i],
		    sizeof (dsl_clonedup_tlin_t));
	if (tw->tw_lin != NULL)
		vmem_free(tw->tw_lin, tw->tw_lincap *
		    sizeof (*tw->tw_lin));
	freed = tw->tw_nlin * sizeof (dsl_clonedup_tlin_t) +
	    tw->tw_lincap * sizeof (*tw->tw_lin);
	tw->tw_lin = NULL;
	tw->tw_nlin = 0;
	tw->tw_lincap = 0;
	dct_mem_run(dcl, -freed);
}

static boolean_t
dct_lin_alive(const dsl_clonedup_tw_t *tw, uint64_t idx)
{
	return (idx < tw->tw_nlin &&
	    (tw->tw_lin[idx]->dln_run & DLN_ALIVE) != 0);
}

/* The lineage of a head the caller holds, added if new. */
static uint64_t
dct_lin_of(dsl_clonedup_t *dcl, uint64_t head, uint64_t guid)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_tlin_t *l = dct_lin_find(tw, head);
	dsl_clonedup_tlin_phys_t ph = { 0 };

	if (l != NULL && l->dln_phys.dlp_guid == guid &&
	    !(l->dln_phys.dlp_flags & DLP_F_DEAD))
		return (l->dln_idx);
	if (l != NULL) {
		/* a new dataset took a dead head's object number */
		avl_remove(&tw->tw_heads, l);
		l->dln_run &= ~DLN_ALIVE;
		if (!(l->dln_phys.dlp_flags & DLP_F_DEAD)) {
			l->dln_phys.dlp_flags |= DLP_F_DEAD;
			l->dln_run |= DLN_DIRTY;
		}
	}
	ph.dlp_head = head;
	ph.dlp_guid = guid;
	l = dct_lin_add(dcl, &ph, B_TRUE);
	if (l == NULL)
		return (UINT64_MAX);
	l->dln_run |= DLN_ALIVE;
	return (l->dln_idx);
}

/* The head of dataset object dsobj and its lineage, or UINT64_MAX. */
static uint64_t
dct_lin_of_ds(dsl_clonedup_t *dcl, dsl_dataset_t *ds)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	uint64_t head = dsl_dir_phys(ds->ds_dir)->dd_head_dataset_obj;
	dsl_dataset_t *hds;
	uint64_t lin;

	if (head == ds->ds_object && !ds->ds_is_snapshot)
		return (dct_lin_of(dcl, head,
		    dsl_dataset_phys(ds)->ds_guid));
	if (head == 0 || dsl_dataset_hold_obj(dp, head, FTAG, &hds) !=
	    0)
		return (UINT64_MAX);
	lin = hds->ds_is_snapshot ? UINT64_MAX :
	    dct_lin_of(dcl, head, dsl_dataset_phys(hds)->ds_guid);
	dsl_dataset_rele(hds, FTAG);
	return (lin);
}

/*
 * Read the dictionary, then check each head, DCT_HOLD_BATCH at a time
 * under the config lock.  A head that is gone, a snapshot now, or
 * another dataset with its object number is dead.
 */
static int
dct_lin_read(dsl_clonedup_t *dcl, uint64_t root)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t dict = dct_get(mos, root, DCT_ROOT_DICT);
	uint64_t n = dct_get(mos, root, DCT_ROOT_LINEAGES);
	uint64_t per = DCT_BLKSZ / sizeof (dsl_clonedup_tlin_phys_t);
	dsl_clonedup_tlin_phys_t *buf;
	int err = 0;

	if (dict == 0 || n > DCT_LINEAGE_MAX + 1)
		return (SET_ERROR(EINVAL));
	buf = kmem_alloc(DCT_BLKSZ, KM_SLEEP);
	for (uint64_t i = 0; i < n && err == 0; i += per) {
		uint64_t k = MIN(per, n - i);

		err = dmu_read(mos, dict, i * sizeof (*buf),
		    k * sizeof (*buf), buf, DMU_READ_PREFETCH);
		for (uint64_t j = 0; j < k && err == 0; j++) {
			if (dct_lin_add(dcl, &buf[j], B_FALSE) ==
			    NULL)
				err = SET_ERROR(EINVAL);
		}
	}
	kmem_free(buf, DCT_BLKSZ);
	if (err != 0)
		return (err);

	for (uint64_t i = 0; i < tw->tw_nlin; i += DCT_HOLD_BATCH) {
		uint64_t end = MIN(tw->tw_nlin, i + DCT_HOLD_BATCH);

		dsl_pool_config_enter(dp, FTAG);
		for (uint64_t j = i; j < end; j++) {
			dsl_clonedup_tlin_t *l = tw->tw_lin[j];
			dsl_dataset_t *ds;
			boolean_t alive = B_FALSE;

			if (!(l->dln_phys.dlp_flags & DLP_F_DEAD) &&
			    l->dln_phys.dlp_head != 0 &&
			    dsl_dataset_hold_obj(dp,
			    l->dln_phys.dlp_head, FTAG, &ds) == 0) {
				alive = !ds->ds_is_snapshot &&
				    dsl_dataset_phys(ds)->ds_guid ==
				    l->dln_phys.dlp_guid;
				dsl_dataset_rele(ds, FTAG);
			}
			if (alive) {
				l->dln_run |= DLN_ALIVE;
			} else if (!(l->dln_phys.dlp_flags &
			    DLP_F_DEAD)) {
				l->dln_phys.dlp_flags |= DLP_F_DEAD;
				l->dln_run |= DLN_DIRTY;
			}
		}
		dsl_pool_config_exit(dp, FTAG);
	}
	return (0);
}

/* Write the changed dictionary records, in syncing context. */
static void
dct_lin_write(dsl_clonedup_t *dcl, objset_t *mos, uint64_t root,
    dmu_tx_t *tx)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t dict = dct_get(mos, root, DCT_ROOT_DICT);
	uint64_t ondisk = dct_get(mos, root, DCT_ROOT_LINEAGES);

	if (dict == 0)
		return;
	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		dsl_clonedup_tlin_t *l = tw->tw_lin[i];

		if (!(l->dln_run & DLN_DIRTY) && i < ondisk)
			continue;
		dmu_write(mos, dict, i * sizeof (l->dln_phys),
		    sizeof (l->dln_phys), &l->dln_phys, tx, 0);
		l->dln_run &= ~DLN_DIRTY;
	}
	if (tw->tw_nlin > ondisk)
		dct_set(mos, root, DCT_ROOT_LINEAGES, tw->tw_nlin,
		    tx);
}

/*
 * Memory a partition holds, kept in dcl_mem_used.
 */
static uint64_t
dct_part_bytes(const dsl_clonedup_tw_t *tw)
{
	uint64_t b = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		b += tw->tw_elemcap[s] *
		    sizeof (dsl_clonedup_telem_t);
		b += tw->tw_slotcap[s] *
		    sizeof (dsl_clonedup_tslot_t);
	}
	b += (tw->tw_spill.bt_num_nodes + tw->tw_cand.bt_num_nodes) *
	    BTREE_LEAF_SIZE;
	return (b);
}

static void
dct_mem_sync(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t now = dct_part_bytes(tw);

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_mem_used + now > tw->tw_mem_part)
		dcl->dcl_mem_used = dcl->dcl_mem_used + now -
		    tw->tw_mem_part;
	else
		dcl->dcl_mem_used = 0;
	tw->tw_mem_part = now;
	dsl_clonedup_mem_note(dcl);
}

/* Add delta to a byte count, which never goes below zero. */
static void
dct_mem_add(uint64_t *v, int64_t delta)
{
	if (delta < 0 && (uint64_t)-delta > *v)
		*v = 0;
	else
		*v += delta;
}

static void
dct_mem_io(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_mem_used, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Bytes a run's write holds until its txg syncs.  A new index counts
 * them again, see dsl_clonedup_index_create(), so a write that syncs
 * after the next partition began takes back only its own.
 */
static void
dct_mem_fly(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_mem_used, delta);
	dct_mem_add(&dcl->dcl_tbl->dtb_tw.tw_mem_fly, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/* Bytes a send or a receive holds for the table. */
void
dsl_clonedup_table_mem(dsl_clonedup_t *dcl, int64_t delta)
{
	mutex_enter(&dcl->dcl_lock);
	dct_mem_add(&dcl->dcl_tbl->dtb_mem_ext, delta);
	dsl_clonedup_mem_note(dcl);
	mutex_exit(&dcl->dcl_lock);
}

/*
 * What sends and receives hold, as far as a run or a pass counts
 * it: never more than their share.  dcl_lock is held.
 */
uint64_t
dsl_clonedup_table_ext(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return (0);
	return (MIN(dcl->dcl_tbl->dtb_mem_ext,
	    DCT_EXT_SHARE(dsl_clonedup_mem_max(dcl))));
}

/* What a run's unsynced writes hold.  dcl_lock is held. */
uint64_t
dsl_clonedup_table_fly(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL)
		return (0);
	return (dcl->dcl_tbl->dtb_tw.tw_mem_fly);
}

/* What the cap leaves now, and the part of it sends may take. */
static void
dct_mem_free(dsl_clonedup_t *dcl, uint64_t *allp, uint64_t *extp)
{
	uint64_t max = dsl_clonedup_mem_max(dcl);
	uint64_t share = DCT_EXT_SHARE(max);
	uint64_t used;
	uint64_t ext;

	mutex_enter(&dcl->dcl_lock);
	ext = dcl->dcl_tbl->dtb_mem_ext;
	used = dcl->dcl_mem_used + ext +
	    dcl->dcl_tbl->dtb_tw.tw_mem_run;
	if (dcl->dcl_filter != NULL)
		used += dcl->dcl_filter->dcf_bytes;
	mutex_exit(&dcl->dcl_lock);
	*allp = max > used ? max - used : 0;
	*extp = MIN(*allp, share > ext ? share - ext : 0);
}

/*
 * What a send or a receive may still take: what is left of their
 * share, and never more than the cap leaves.  The rest of the cap is
 * the run's or the pass's, whether they use it or not.
 */
uint64_t
dsl_clonedup_table_mem_left(dsl_clonedup_t *dcl)
{
	uint64_t all;
	uint64_t ext;

	dct_mem_free(dcl, &all, &ext);
	return (ext);
}

static void
dct_rs_mem(dsl_clonedup_t *dcl, const dsl_clonedup_trs_t *rs,
    int64_t delta)
{
	if (rs->trs_ext)
		dsl_clonedup_table_mem(dcl, delta);
	else
		dct_mem_io(dcl, delta);
}

/* Free a partition's arrays, spill and groups. */
static void
dct_part_free(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	mutex_enter(&dcl->dcl_lock);
	for (int s = 0; s < DCT_NSUB; s++) {
		if (tw->tw_elem[s] != NULL) {
			vmem_free(tw->tw_elem[s], tw->tw_elemcap[s] *
			    sizeof (dsl_clonedup_telem_t));
		}
		if (tw->tw_slot[s] != NULL) {
			vmem_free(tw->tw_slot[s], tw->tw_slotcap[s] *
			    sizeof (dsl_clonedup_tslot_t));
		}
		tw->tw_elem[s] = NULL;
		tw->tw_nelem[s] = tw->tw_elemcap[s] = 0;
		tw->tw_slot[s] = NULL;
		tw->tw_nslot[s] = tw->tw_slotcap[s] = 0;
	}
	zfs_btree_clear(&tw->tw_spill);
	zfs_btree_clear(&tw->tw_cand);
	dct_mem_sync(dcl);
	tw->tw_loaded = B_FALSE;
	tw->tw_walked = B_FALSE;
	tw->tw_walking = B_FALSE;
	tw->tw_seed = B_FALSE;
	tw->tw_rs.trs_damaged = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Damage.  A reader remembers DCT_MAX_BAD blocks it failed to read
 * and never reads them again.  Past that it stops using the
 * sub-table, and the run seeds what it covered.
 */
static boolean_t
dct_bad_has(const dsl_clonedup_trs_t *rs, uint64_t obj,
    uint64_t blkid)
{
	for (uint_t i = 0; i < rs->trs_nbad; i++) {
		if (rs->trs_bad[i][0] == obj && rs->trs_bad[i][1] ==
		    blkid)
			return (B_TRUE);
	}
	return (B_FALSE);
}

static void
dct_bad_add(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs, int sub,
    uint64_t obj, uint64_t blkid)
{
	if (dct_bad_has(rs, obj, blkid))
		return;
	rs->trs_damaged = B_TRUE;
	if (rs->trs_nbad < DCT_MAX_BAD) {
		rs->trs_bad[rs->trs_nbad][0] = obj;
		rs->trs_bad[rs->trs_nbad][1] = blkid;
		rs->trs_nbad++;
		DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
		zfs_dbgmsg("clonedup: %s: table object %llu block "
		    "%llu unreadable", spa_name(dcl->dcl_dp->dp_spa),
		    (u_longlong_t)obj, (u_longlong_t)blkid);
	} else if (sub >= 0 && !rs->trs_abandon[sub]) {
		rs->trs_abandon[sub] = B_TRUE;
		DCL_BUMP(dcl, DCK_TABLE_ABANDONED, 1);
	}
}

/*
 * A reader of one segment.  Level 0 blocks are read through the ARC
 * with ZIO_FLAG_DONT_PROPAGATE, so a bad checksum counts on the vdev
 * and logs no permanent error.
 */
typedef struct dct_rd {
	dsl_clonedup_t	*rd_dcl;
	dsl_clonedup_trs_t *rd_rs;
	int		rd_sub;
	uint64_t	rd_obj;
	uint64_t	rd_count;
	uint64_t	rd_next;
	uint64_t	rd_first;	/* entry index of rd_buf[0] */
	uint64_t	rd_nbuf;	/* entries rd_buf covers */
	uint64_t	rd_blks;	/* blocks a fill reads */
	uint8_t		rd_ok[DCT_RD_BLKS];
	dsl_clonedup_tent_t *rd_buf;
	blkptr_t	rd_bps[DCT_RD_BLKS];
	arc_buf_t	*rd_abufs[DCT_RD_BLKS];
	/* the fence block last read, for seeks */
	uint64_t	rd_fobj;
	uint64_t	rd_fblk;
	uint64_t	rd_fn;		/* keys in rd_fbuf */
	uint64_t	*rd_fbuf;
} dct_rd_t;

static dct_rd_t *
dct_rd_open_n(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs, int sub,
    uint64_t obj, uint64_t count, uint64_t blks)
{
	dct_rd_t *rd = kmem_zalloc(sizeof (*rd), KM_SLEEP);

	rd->rd_dcl = dcl;
	rd->rd_rs = rs;
	rd->rd_sub = sub;
	rd->rd_obj = obj;
	rd->rd_count = obj == 0 ? 0 : count;
	rd->rd_blks = blks;
	rd->rd_fblk = UINT64_MAX;
	rd->rd_buf = vmem_alloc(blks * DCT_BLKSZ, KM_SLEEP);
	dct_rs_mem(dcl, rs, blks * DCT_BLKSZ);
	return (rd);
}

static dct_rd_t *
dct_rd_open(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs, int sub,
    uint64_t obj, uint64_t count)
{
	return (dct_rd_open_n(dcl, rs, sub, obj, count, DCT_RD_BLKS));
}

static void
dct_rd_close(dct_rd_t *rd)
{
	if (rd == NULL)
		return;
	if (rd->rd_fbuf != NULL) {
		vmem_free(rd->rd_fbuf, DCT_BLKSZ);
		dct_rs_mem(rd->rd_dcl, rd->rd_rs,
		    -(int64_t)DCT_BLKSZ);
	}
	vmem_free(rd->rd_buf, rd->rd_blks * DCT_BLKSZ);
	dct_rs_mem(rd->rd_dcl, rd->rd_rs,
	    -(int64_t)(rd->rd_blks * DCT_BLKSZ));
	kmem_free(rd, sizeof (*rd));
}

/* Point the reader at another segment, keeping its buffers. */
static void
dct_rd_retarget(dct_rd_t *rd, int sub, uint64_t obj, uint64_t count)
{
	if (rd->rd_obj != obj) {
		rd->rd_nbuf = 0;
		rd->rd_first = 0;
	}
	rd->rd_sub = sub;
	rd->rd_obj = obj;
	rd->rd_count = obj == 0 ? 0 : count;
	rd->rd_next = 0;
}

static void
dct_rd_fill(dct_rd_t *rd)
{
	dsl_clonedup_t *dcl = rd->rd_dcl;
	dsl_clonedup_trs_t *rs = rd->rd_rs;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t blk = rd->rd_next / DCT_PER_BLK;
	uint64_t last = (rd->rd_count - 1) / DCT_PER_BLK;
	uint64_t nblk = MIN(rd->rd_blks, last - blk + 1);
	size_t nbps = nblk;
	zio_t *zio;

	rd->rd_first = blk * DCT_PER_BLK;
	rd->rd_nbuf = nblk * DCT_PER_BLK;
	memset(rd->rd_ok, 0, sizeof (rd->rd_ok));
	if (dmu_read_l0_bps(mos, rd->rd_obj, blk << DCT_BLKSHIFT,
	    nblk << DCT_BLKSHIFT, rd->rd_bps, &nbps) != 0) {
		/* one at a time, so only the bad ones are lost */
		for (uint64_t i = 0; i < nblk; i++) {
			uint64_t off = (blk + i) << DCT_BLKSHIFT;
			dsl_clonedup_tent_t *dst =
			    &rd->rd_buf[i * DCT_PER_BLK];
			size_t one = 1;
			int err;

			BP_ZERO(&rd->rd_bps[i]);
			if (dct_bad_has(rs, rd->rd_obj, blk + i)) {
				err = SET_ERROR(EIO);
			} else {
				err = dmu_read_l0_bps(mos, rd->rd_obj,
				    off, DCT_BLKSZ, &rd->rd_bps[i],
				    &one);
			}
			/* dirty: written in a txg still syncing */
			if (err == EAGAIN && dmu_read(mos, rd->rd_obj,
			    off, DCT_BLKSZ, dst,
			    DMU_READ_NO_PREFETCH) == 0) {
				BP_ZERO(&rd->rd_bps[i]);
				rd->rd_ok[i] = 1;
				rs->trs_bytes += DCT_BLKSZ;
				continue;
			}
			if (err != 0) {
				BP_ZERO(&rd->rd_bps[i]);
				dct_bad_add(dcl, rs, rd->rd_sub,
				    rd->rd_obj, blk + i);
			}
		}
	}

	zio = zio_root(spa, NULL, NULL, ZIO_FLAG_CANFAIL);
	for (uint64_t i = 0; i < nblk; i++) {
		blkptr_t *bp = &rd->rd_bps[i];
		arc_flags_t af = ARC_FLAG_NOWAIT;
		zbookmark_phys_t zb;

		rd->rd_abufs[i] = NULL;
		if (BP_IS_HOLE(bp) || BP_IS_EMBEDDED(bp) ||
		    dct_bad_has(rs, rd->rd_obj, blk + i))
			continue;
		rs->trs_bytes += DCT_BLKSZ;
		SET_BOOKMARK(&zb, DMU_META_OBJSET, rd->rd_obj, 0,
		    blk + i);
		(void) arc_read(zio, spa, bp, arc_getbuf_func,
		    &rd->rd_abufs[i], ZIO_PRIORITY_ASYNC_READ,
		    ZIO_FLAG_CANFAIL | ZIO_FLAG_DONT_PROPAGATE, &af,
		    &zb);
	}
	(void) zio_wait(zio);

	for (uint64_t i = 0; i < nblk; i++) {
		arc_buf_t *ab = rd->rd_abufs[i];
		dsl_clonedup_tent_t *dst =
		    &rd->rd_buf[i * DCT_PER_BLK];
		uint64_t size;

		if (ab == NULL) {
			if (!rd->rd_ok[i]) {
				dct_bad_add(dcl, rs, rd->rd_sub,
				    rd->rd_obj, blk + i);
			}
			continue;
		}
		size = MIN(arc_buf_size(ab), DCT_BLKSZ);
		memcpy(dst, ab->b_data, size);
		if (size < DCT_BLKSZ)
			memset((char *)dst + size, 0, DCT_BLKSZ -
			    size);
		/* arc_buf_fill() swapped it, by the block's type */
		arc_buf_destroy(ab, &rd->rd_abufs[i]);
		rd->rd_abufs[i] = NULL;
		rd->rd_ok[i] = 1;
	}
}

static boolean_t
dct_rd_next(dct_rd_t *rd, dsl_clonedup_tent_t *e)
{
	dsl_clonedup_trs_t *rs = rd->rd_rs;

	for (;;) {
		uint64_t i;

		if (rd->rd_next >= rd->rd_count ||
		    (rd->rd_sub >= 0 && rs->trs_abandon[rd->rd_sub]))
			return (B_FALSE);
		if (rd->rd_next < rd->rd_first ||
		    rd->rd_next >= rd->rd_first + rd->rd_nbuf)
			dct_rd_fill(rd);
		i = rd->rd_next - rd->rd_first;
		if (!rd->rd_ok[i / DCT_PER_BLK]) {
			rd->rd_next = rd->rd_first +
			    (i / DCT_PER_BLK + 1) * DCT_PER_BLK;
			continue;
		}
		rd->rd_next++;
		*e = rd->rd_buf[i];
		return (B_TRUE);
	}
}

/*
 * One sub-table over a sorted list of records, base and overlay
 * merged.  For each key it gives what the base holds, what the
 * overlay holds, and what a reader finds.  An entry that is out of
 * order, outside its record or has stray bits is skipped as damage.
 */
typedef struct dct_kv {
	boolean_t	kv_base_ok;
	boolean_t	kv_ovl_ok;
	boolean_t	kv_log_ok;
	boolean_t	kv_fin_ok;
	dsl_clonedup_tent_t kv_base;
	dsl_clonedup_tent_t kv_ovl;
	dsl_clonedup_tent_t kv_log;	/* the newest batch's */
	dsl_clonedup_tent_t kv_fin;
} dct_kv_t;

/* One log batch a cursor reads. */
typedef struct dct_lb {
	dsl_clonedup_tbatch_t lb_b;
	dct_rd_t	*lb_rd;
	boolean_t	lb_have;
	boolean_t	lb_any;
	dsl_clonedup_tent_t lb_head;
	dsl_clonedup_tent_t lb_last;
} dct_lb_t;

typedef struct dct_cur {
	dsl_clonedup_t	*cu_dcl;
	dsl_clonedup_trs_t *cu_rs;
	int		cu_sub;
	const dsl_clonedup_range_t *cu_r;
	uint64_t	cu_nr;
	uint64_t	cu_ri;
	boolean_t	cu_base;	/* read the base level */
	boolean_t	cu_open;
	dct_rd_t	*cu_rd[DCT_NLEVEL];
	boolean_t	cu_have[DCT_NLEVEL];
	boolean_t	cu_any[DCT_NLEVEL];
	dsl_clonedup_tent_t cu_head[DCT_NLEVEL];
	dsl_clonedup_tent_t cu_last[DCT_NLEVEL];
	/* the records' next key, read ahead of the log's */
	boolean_t	cu_rhave;
	boolean_t	cu_rdone;
	dct_kv_t	cu_rkv;
	/* the log over [cu_lo, cu_hi], the newest batch first */
	uint_t		cu_nlb;
	dct_lb_t	*cu_lb;
	boolean_t	cu_span;	/* cu_lo and cu_hi are set */
	uint64_t	cu_lo;
	uint64_t	cu_hi;
	uint64_t	cu_fkey;
	uint64_t	cu_fepoch;
} dct_cur_t;

static void
dct_cur_init(dct_cur_t *c, dsl_clonedup_t *dcl,
    dsl_clonedup_trs_t *rs,
    int sub, const dsl_clonedup_range_t *r, uint64_t nr,
    boolean_t base)
{
	memset(c, 0, sizeof (*c));
	c->cu_dcl = dcl;
	c->cu_rs = rs;
	c->cu_sub = sub;
	c->cu_r = r;
	c->cu_nr = nr;
	c->cu_base = base;
}

static void
dct_cur_close(dct_cur_t *c)
{
	for (int l = 0; l < DCT_NLEVEL; l++) {
		dct_rd_close(c->cu_rd[l]);
		c->cu_rd[l] = NULL;
		c->cu_have[l] = B_FALSE;
	}
	c->cu_open = B_FALSE;
}

static void
dct_cur_fini(dct_cur_t *c)
{
	dct_cur_close(c);
	for (uint_t i = 0; i < c->cu_nlb; i++)
		dct_rd_close(c->cu_lb[i].lb_rd);
	if (c->cu_lb != NULL)
		kmem_free(c->cu_lb,
		    DCT_LOG_SLOTS * sizeof (dct_lb_t));
	c->cu_lb = NULL;
	c->cu_nlb = 0;
}

static void
dct_cur_adv(dct_cur_t *c, int l)
{
	const dsl_clonedup_range_t *r = &c->cu_r[c->cu_ri];
	dsl_clonedup_tent_t e;

	c->cu_have[l] = B_FALSE;
	while (c->cu_rd[l] != NULL && dct_rd_next(c->cu_rd[l], &e)) {
		if ((e.dte_w[2] & ~DCT_W2_DISK) != 0 ||
		    !dct_in(DCT_KEY(&e), r->dcr_lo, r->dcr_bits) ||
		    (l == DCT_BASE && (e.dte_w[2] & DCT_W2_TOMB)) ||
		    (c->cu_any[l] && dct_cmp(&c->cu_last[l], &e) >=
		    0)) {
			DCL_BUMP(c->cu_dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		c->cu_last[l] = e;
		c->cu_any[l] = B_TRUE;
		c->cu_head[l] = e;
		c->cu_have[l] = B_TRUE;
		return;
	}
}

static int dct_rd_seek(dct_rd_t *rd, uint64_t fence, uint64_t key);

/*
 * Read only the blocks of a record's segment that can hold keys of
 * the cursor's span.  The block found for the key after the span is
 * the last one read.  A fence that cannot be read narrows nothing,
 * so the whole segment is read.
 */
static void
dct_cur_narrow(dct_cur_t *c, dct_rd_t *rd, uint64_t fence)
{
	if (!c->cu_span || fence == 0)
		return;
	if (c->cu_hi != UINT64_MAX &&
	    dct_rd_seek(rd, fence, c->cu_hi + 1) == 0) {
		rd->rd_count = MIN(rd->rd_count, rd->rd_next +
		    DCT_PER_BLK);
	}
	(void) dct_rd_seek(rd, fence, c->cu_lo);
}

static void
dct_cur_open(dct_cur_t *c)
{
	const dsl_clonedup_range_t *r = &c->cu_r[c->cu_ri];

	for (int l = 0; l < DCT_NLEVEL; l++) {
		const dsl_clonedup_tlevel_t *v =
		    &r->dcr_lv[c->cu_sub][l];

		c->cu_any[l] = B_FALSE;
		if ((l == DCT_BASE && !c->cu_base) || v->dtv_seg ==
		    0 || v->dtv_count == 0)
			continue;
		c->cu_rd[l] = dct_rd_open(c->cu_dcl, c->cu_rs,
		    c->cu_sub, v->dtv_seg, v->dtv_count);
		dct_cur_narrow(c, c->cu_rd[l], v->dtv_fence);
		dct_cur_adv(c, l);
	}
	c->cu_open = B_TRUE;
}

static boolean_t
dct_cur_rnext(dct_cur_t *c, dct_kv_t *kv)
{
	int c01;

	for (;;) {
		if (!c->cu_open) {
			if (c->cu_ri >= c->cu_nr)
				return (B_FALSE);
			dct_cur_open(c);
		}
		if (c->cu_have[DCT_BASE] || c->cu_have[DCT_OVERLAY])
			break;
		dct_cur_close(c);
		c->cu_ri++;
	}
	memset(kv, 0, sizeof (*kv));
	if (c->cu_have[DCT_BASE] && c->cu_have[DCT_OVERLAY])
		c01 = dct_cmp(&c->cu_head[DCT_BASE],
		    &c->cu_head[DCT_OVERLAY]);
	else
		c01 = c->cu_have[DCT_BASE] ? -1 : 1;
	if (c01 <= 0) {
		kv->kv_base = c->cu_head[DCT_BASE];
		kv->kv_base_ok = B_TRUE;
		dct_cur_adv(c, DCT_BASE);
	}
	if (c01 >= 0) {
		kv->kv_ovl = c->cu_head[DCT_OVERLAY];
		kv->kv_ovl_ok = B_TRUE;
		dct_cur_adv(c, DCT_OVERLAY);
	}
	if (kv->kv_ovl_ok) {
		kv->kv_fin_ok = !(kv->kv_ovl.dte_w[2] & DCT_W2_TOMB);
		kv->kv_fin = kv->kv_ovl;
	} else {
		kv->kv_fin_ok = B_TRUE;
		kv->kv_fin = kv->kv_base;
	}
	return (B_TRUE);
}

static const dsl_clonedup_tent_t *
dct_kv_key(const dct_kv_t *kv)
{
	if (kv->kv_log_ok)
		return (&kv->kv_log);
	return (kv->kv_ovl_ok ? &kv->kv_ovl : &kv->kv_base);
}

/*
 * The log.  Whether batch b's entry for key counts, with the fold
 * cursor at (fkey, fepoch).  The cursor has folded the keys from the
 * batch's recorded key up to fkey in the same epoch, and every key
 * from the recorded one on, plus those below fkey, one epoch later.
 */
static boolean_t
dct_vis(const dsl_clonedup_tbatch_t *b, uint64_t fkey,
    uint64_t fepoch,
    uint64_t key)
{
	if (fepoch == b->dtg_epoch)
		return (key < b->dtg_key || key >= fkey);
	if (fepoch == b->dtg_epoch + 1)
		return (key >= fkey && key < b->dtg_key);
	return (B_FALSE);
}

/* Whether the cursor has passed all of batch b. */
static boolean_t
dct_batch_gone(const dsl_clonedup_tbatch_t *b, uint64_t fkey,
    uint64_t fepoch)
{
	return (fepoch > b->dtg_epoch + 1 || (fepoch == b->dtg_epoch +
	    1 && fkey >= b->dtg_key));
}

/*
 * Read fence key i of the segment rd reads, whose fence object is
 * fence.  The reader keeps one fence block.
 */
static int
dct_fence_key(dct_rd_t *rd, uint64_t fence, uint64_t i, uint64_t *kp)
{
	objset_t *mos = rd->rd_dcl->dcl_dp->dp_meta_objset;
	uint64_t per = DCT_BLKSZ / sizeof (uint64_t);
	uint64_t nblk = howmany(rd->rd_count, DCT_PER_BLK);
	uint64_t fb = i / per;

	if (rd->rd_fobj != fence || rd->rd_fblk != fb) {
		uint64_t n = MIN(per, nblk - fb * per);

		if (dct_bad_has(rd->rd_rs, fence, fb))
			return (SET_ERROR(EIO));
		if (rd->rd_fbuf == NULL) {
			rd->rd_fbuf = vmem_alloc(DCT_BLKSZ, KM_SLEEP);
			dct_rs_mem(rd->rd_dcl, rd->rd_rs, DCT_BLKSZ);
		}
		rd->rd_fblk = UINT64_MAX;
		if (dmu_read(mos, fence, fb * DCT_BLKSZ, n *
		    sizeof (uint64_t), rd->rd_fbuf,
		    DMU_READ_NO_PREFETCH) != 0) {
			/* damage, so the run seeds what it covers */
			dct_bad_add(rd->rd_dcl, rd->rd_rs, rd->rd_sub,
			    fence, fb);
			return (SET_ERROR(EIO));
		}
		rd->rd_rs->trs_bytes += DCT_BLKSZ;
		rd->rd_fobj = fence;
		rd->rd_fblk = fb;
		rd->rd_fn = n;
	}
	if (i - fb * per >= rd->rd_fn)
		return (SET_ERROR(EINVAL));
	*kp = rd->rd_fbuf[i - fb * per];
	return (0);
}

/*
 * Move rd to the first block of its segment that can hold key: the
 * one before the first block whose first key is not below key.  A
 * fence that cannot be read leaves rd at the segment's start, and
 * says so.
 */
static int
dct_rd_seek(dct_rd_t *rd, uint64_t fence, uint64_t key)
{
	uint64_t nblk = howmany(rd->rd_count, DCT_PER_BLK);
	uint64_t lo = 0;
	uint64_t hi = nblk;
	uint64_t k;
	int err;

	rd->rd_next = 0;
	if (fence == 0 || nblk <= 1 || key == 0)
		return (0);
	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if ((err = dct_fence_key(rd, fence, mid, &k)) != 0)
			return (err);
		if (k < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	rd->rd_next = (lo == 0 ? 0 : lo - 1) * DCT_PER_BLK;
	return (0);
}

static void
dct_lb_adv(dct_cur_t *c, dct_lb_t *lb)
{
	dsl_clonedup_tent_t e;

	lb->lb_have = B_FALSE;
	while (lb->lb_rd != NULL && dct_rd_next(lb->lb_rd, &e)) {
		if ((e.dte_w[2] & ~DCT_W2_DISK) != 0 ||
		    (lb->lb_any && dct_cmp(&lb->lb_last, &e) >= 0)) {
			DCL_BUMP(c->cu_dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		lb->lb_last = e;
		lb->lb_any = B_TRUE;
		if (DCT_KEY(&e) < c->cu_lo)
			continue;
		if (DCT_KEY(&e) > c->cu_hi)
			return;
		if (!dct_vis(&lb->lb_b, c->cu_fkey, c->cu_fepoch,
		    DCT_KEY(&e)))
			continue;
		lb->lb_head = e;
		lb->lb_have = B_TRUE;
		return;
	}
}

/*
 * A batch's reader seeks once, so its fence block goes after the
 * seek, and a cursor holds one block for each batch.
 */
static void
dct_rd_fence_drop(dct_rd_t *rd)
{
	if (rd->rd_fbuf == NULL)
		return;
	vmem_free(rd->rd_fbuf, DCT_BLKSZ);
	dct_rs_mem(rd->rd_dcl, rd->rd_rs, -(int64_t)DCT_BLKSZ);
	rd->rd_fbuf = NULL;
	rd->rd_fobj = 0;
	rd->rd_fblk = UINT64_MAX;
	rd->rd_fn = 0;
}

/*
 * Add the log to a cursor: the batches of b[], oldest first, over
 * the keys from lo to hi, with the fold cursor at (fkey, fepoch).
 */
static void
dct_cur_log(dct_cur_t *c, const dsl_clonedup_tbatch_t *b, uint_t nb,
    uint64_t fkey, uint64_t fepoch, uint64_t lo, uint64_t hi)
{
	c->cu_span = B_TRUE;
	c->cu_lo = lo;
	c->cu_hi = hi;
	c->cu_fkey = fkey;
	c->cu_fepoch = fepoch;
	if (nb == 0)
		return;
	c->cu_lb = kmem_zalloc(DCT_LOG_SLOTS * sizeof (dct_lb_t),
	    KM_SLEEP);
	for (uint_t i = nb; i-- > 0 && c->cu_nlb < DCT_LOG_SLOTS; ) {
		dct_lb_t *lb = &c->cu_lb[c->cu_nlb];

		if (b[i].dtg_seg == 0 || b[i].dtg_count == 0 ||
		    dct_batch_gone(&b[i], fkey, fepoch))
			continue;
		lb->lb_b = b[i];
		lb->lb_rd = dct_rd_open_n(c->cu_dcl, c->cu_rs,
		    c->cu_sub,
		    b[i].dtg_seg, b[i].dtg_count, 1);
		(void) dct_rd_seek(lb->lb_rd, b[i].dtg_fence, lo);
		dct_rd_fence_drop(lb->lb_rd);
		c->cu_nlb++;
		dct_lb_adv(c, lb);
	}
}

/*
 * The next key of the cursor's sub-table.  The newest batch that
 * holds the key wins over the older ones and over the records.
 */
static boolean_t
dct_cur_next(dct_cur_t *c, dct_kv_t *kv)
{
	const dsl_clonedup_tent_t *lk = NULL;
	dsl_clonedup_tent_t key;
	int cmp;

	if (!c->cu_rhave && !c->cu_rdone) {
		c->cu_rhave = dct_cur_rnext(c, &c->cu_rkv);
		c->cu_rdone = !c->cu_rhave;
	}
	for (uint_t i = 0; i < c->cu_nlb; i++) {
		dct_lb_t *lb = &c->cu_lb[i];

		if (lb->lb_have && (lk == NULL ||
		    dct_cmp(&lb->lb_head, lk) < 0))
			lk = &lb->lb_head;
	}
	if (!c->cu_rhave && lk == NULL)
		return (B_FALSE);
	if (!c->cu_rhave)
		cmp = 1;
	else if (lk == NULL)
		cmp = -1;
	else
		cmp = dct_cmp(dct_kv_key(&c->cu_rkv), lk);
	memset(kv, 0, sizeof (*kv));
	if (cmp <= 0) {
		*kv = c->cu_rkv;
		c->cu_rhave = B_FALSE;
	}
	if (cmp < 0)
		return (B_TRUE);
	key = *lk;
	for (uint_t i = 0; i < c->cu_nlb; i++) {
		dct_lb_t *lb = &c->cu_lb[i];

		if (!lb->lb_have || dct_cmp(&lb->lb_head, &key) != 0)
			continue;
		if (!kv->kv_log_ok) {
			kv->kv_log = lb->lb_head;
			kv->kv_log_ok = B_TRUE;
		}
		dct_lb_adv(c, lb);
	}
	kv->kv_fin = kv->kv_log;
	kv->kv_fin_ok = !(kv->kv_log.dte_w[2] & DCT_W2_TOMB);
	return (B_TRUE);
}

/*
 * A reader's snapshot of the table: the root's counts, the range
 * records and the log, read under the config lock, so no install
 * comes in between.  A pinned view keeps every object it names.
 */
struct dsl_clonedup_tview {
	dsl_clonedup_t	*v_dcl;
	uint64_t	v_epoch;
	uint64_t	v_gen;
	boolean_t	v_pinned;
	hrtime_t	v_time;
	uint64_t	v_root;
	dsl_clonedup_range_t *v_r;
	uint64_t	v_nr;
	uint64_t	v_rcap;
	/* each sub-table's batches, oldest first */
	dsl_clonedup_tbatch_t v_log[DCT_NSUB][DCT_LOG_SLOTS];
	uint_t		v_nlog[DCT_NSUB];
	uint64_t	v_nbatch;	/* records, gone ones too */
	/* batches the cursor has passed, for a write to drop */
	dsl_clonedup_tbatch_t v_gone[DCT_LOG_SLOTS];
	uint_t		v_ngone;
	uint64_t	v_fkey;
	uint64_t	v_fepoch;
	uint64_t	v_logseq;
	uint64_t	v_ent[DCT_NSUB];
	uint64_t	v_logent[DCT_NSUB];
	uint64_t	v_base;		/* base entries of both */
	uint64_t	v_dict;
	uint64_t	v_nlin;
	uint64_t	v_scope;
	uint64_t	v_rgen;		/* dtb_rgen it read */
	uint64_t	v_lgen;		/* and dtb_lgen */
};

static void dct_inputs(const dsl_clonedup_range_t *r, uint64_t n,
    uint64_t lo, uint64_t bits, uint64_t *firstp, uint64_t *countp);
static uint64_t dct_shr(uint64_t v, uint64_t sh);
static boolean_t dct_epoch_ok(dsl_clonedup_tbl_t *tb, uint64_t epoch);

static int
dct_batch_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dsl_clonedup_tbatch_t *)a)->dtg_seq,
	    ((const dsl_clonedup_tbatch_t *)b)->dtg_seq));
}

static void
dct_batch_name(uint64_t seq, char *buf, size_t len)
{
	(void) snprintf(buf, len, "%016llx", (u_longlong_t)seq);
}

static boolean_t
dct_batch_valid(const dsl_clonedup_tbatch_t *b)
{
	return (b->dtg_sub < DCT_NSUB && b->dtg_seg != 0 &&
	    b->dtg_fence != 0);
}

/*
 * Read the log ZAP into v.  A sub-table keeps its DCT_LOG_SLOTS
 * newest batches, and a record that does not parse is damage.
 */
static int
dct_log_read(dsl_clonedup_t *dcl, uint64_t lobj,
    dsl_clonedup_tview_t *v)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dsl_clonedup_tbatch_t *all = NULL;
	uint64_t n = 0;
	uint64_t cap = 0;
	zap_cursor_t zc;
	zap_attribute_t *za;
	int err;

	if (lobj == 0)
		return (0);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, lobj);
	    (err = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (n == cap) {
			uint64_t ncap = MAX(16, cap * 2);
			dsl_clonedup_tbatch_t *na = kmem_alloc(ncap *
			    sizeof (*na), KM_SLEEP);

			if (all != NULL) {
				memcpy(na, all, n * sizeof (*na));
				kmem_free(all, cap * sizeof (*all));
			}
			all = na;
			cap = ncap;
		}
		if (za->za_integer_length != sizeof (uint64_t) ||
		    za->za_num_integers != DCT_BATCH_WORDS ||
		    zap_lookup(mos, lobj, za->za_name,
		    sizeof (uint64_t), DCT_BATCH_WORDS,
		    &all[n]) != 0 ||
		    !dct_batch_valid(&all[n])) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		n++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (err == ENOENT)
		err = 0;
	if (n > 1)
		qsort(all, n, sizeof (*all), dct_batch_compare);
	v->v_nbatch = n;
	for (uint64_t i = n; err == 0 && i-- > 0; ) {
		int s = all[i].dtg_sub;

		if (dct_batch_gone(&all[i], v->v_fkey, v->v_fepoch)) {
			if (v->v_ngone < DCT_LOG_SLOTS)
				v->v_gone[v->v_ngone++] = all[i];
			continue;
		}
		if (v->v_nlog[s] == DCT_LOG_SLOTS) {
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		v->v_log[s][v->v_nlog[s]++] = all[i];
		v->v_logent[s] += all[i].dtg_count;
	}
	/* newest first so far, so turn each around */
	for (int s = 0; s < DCT_NSUB; s++) {
		dsl_clonedup_tbatch_t *l = v->v_log[s];
		uint_t nl = v->v_nlog[s];

		for (uint_t i = 0; i < nl / 2; i++) {
			dsl_clonedup_tbatch_t t = l[i];

			l[i] = l[nl - 1 - i];
			l[nl - 1 - i] = t;
		}
	}
	if (all != NULL)
		kmem_free(all, cap * sizeof (*all));
	return (err);
}

static void
dct_view_free(dsl_clonedup_tview_t *v)
{
	if (v->v_pinned)
		dct_unpin(v->v_dcl->dcl_tbl, v->v_gen);
	v->v_pinned = B_FALSE;
	dct_ranges_free(v->v_r, v->v_rcap);
	v->v_r = NULL;
	v->v_nr = v->v_rcap = 0;
}

/*
 * Read the view.  ENOENT means the pool has no table, or one being
 * discarded.
 */
static int
dct_view_read(dsl_clonedup_t *dcl, dsl_clonedup_tview_t *v,
    boolean_t pin)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t f[2] = { 0, 0 };
	uint64_t robj;
	int err;

	memset(v, 0, sizeof (*v));
	v->v_dcl = dcl;
	v->v_time = gethrtime();
	mutex_enter(&tb->dtb_lock);
	v->v_epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	dsl_pool_config_enter(dp, FTAG);
	err = dct_root_v(dcl, mos, &v->v_root);
	if (err == 0 && dct_get(mos, v->v_root,
	    DCT_ROOT_DISCARD) != 0)
		err = SET_ERROR(ENOENT);
	if (err != 0) {
		dsl_pool_config_exit(dp, FTAG);
		return (SET_ERROR(ENOENT));
	}
	if (!tb->dtb_gen_ok)
		dct_gen_set(tb, dct_get(mos, v->v_root,
		    DCT_ROOT_GEN));
	if (pin) {
		v->v_gen = dct_pin(tb);
		v->v_pinned = B_TRUE;
	} else {
		mutex_enter(&tb->dtb_lock);
		v->v_gen = tb->dtb_gen;
		mutex_exit(&tb->dtb_lock);
	}
	/* the config lock keeps the records and the count together */
	mutex_enter(&tb->dtb_lock);
	v->v_rgen = tb->dtb_rgen;
	v->v_lgen = tb->dtb_lgen;
	mutex_exit(&tb->dtb_lock);
	if (zap_lookup(mos, v->v_root, DCT_ROOT_FOLD,
	    sizeof (uint64_t),
	    2, f) == 0) {
		v->v_fkey = f[0];
		v->v_fepoch = f[1];
	}
	v->v_logseq = dct_get(mos, v->v_root, DCT_ROOT_LOGSEQ);
	v->v_dict = dct_get(mos, v->v_root, DCT_ROOT_DICT);
	v->v_nlin = dct_get(mos, v->v_root, DCT_ROOT_LINEAGES);
	v->v_scope = dct_get(mos, v->v_root, DCT_ROOT_SCOPE);
	dct_entries_get(mos, v->v_root, v->v_ent);
	robj = dct_get(mos, v->v_root, DCT_ROOT_RANGES);
	if (robj != 0)
		err = dct_ranges_read(dcl, robj, &v->v_r, &v->v_nr,
		    &v->v_rcap);
	if (err == 0)
		err = dct_log_read(dcl, dct_get(mos, v->v_root,
		    DCT_ROOT_LOG), v);
	dsl_pool_config_exit(dp, FTAG);
	for (uint64_t i = 0; i < v->v_nr; i++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			const dsl_clonedup_tlevel_t *lv =
			    &v->v_r[i].dcr_lv[s][DCT_BASE];

			v->v_base += lv->dtv_count;
		}
	}
	if (err != 0) {
		DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
		dct_view_free(v);
	}
	return (err);
}

/* The record that holds key, or NULL. */
static const dsl_clonedup_range_t *
dct_view_range(const dsl_clonedup_tview_t *v, uint64_t key)
{
	uint64_t lo = 0;
	uint64_t hi = v->v_nr;

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if (v->v_r[mid].dcr_lo <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == 0 || !dct_in(key, v->v_r[lo - 1].dcr_lo,
	    v->v_r[lo - 1].dcr_bits))
		return (NULL);
	return (&v->v_r[lo - 1]);
}

uint64_t
dsl_clonedup_tprop16(uint64_t prop)
{
	return (dct_prop16(prop));
}

int
dsl_clonedup_tview_open(dsl_clonedup_t *dcl,
    dsl_clonedup_tview_t **vp)
{
	dsl_clonedup_tview_t *v;
	int err;

	*vp = NULL;
	if (dcl == NULL || dcl->dcl_tbl == NULL)
		return (SET_ERROR(ENOENT));
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	err = dct_view_read(dcl, v, B_TRUE);
	if (err != 0) {
		kmem_free(v, sizeof (*v));
		return (err);
	}
	*vp = v;
	return (0);
}

void
dsl_clonedup_tview_close(dsl_clonedup_tview_t *v)
{
	if (v == NULL)
		return;
	dct_view_free(v);
	kmem_free(v, sizeof (*v));
}

/*
 * Whether a view should be read again: a discard came, or it has
 * been held a second.  A newer generation alone does not make it
 * wrong, but the objects it pins wait for it.
 */
boolean_t
dsl_clonedup_tview_stale(dsl_clonedup_tview_t *v)
{
	dsl_clonedup_tbl_t *tb = v->v_dcl->dcl_tbl;
	boolean_t stale;

	mutex_enter(&tb->dtb_lock);
	stale = tb->dtb_epoch != v->v_epoch || (tb->dtb_gen !=
	    v->v_gen && gethrtime() - v->v_time > SEC2NSEC(1));
	mutex_exit(&tb->dtb_lock);
	return (stale);
}

/*
 * A reader that may sit idle between lookups, such as a send stalled
 * on its pipe, lets its pin go and keeps what it read.  It takes the
 * pin back only while no install has come since the view was read:
 * every install bumps the generation before it retires, so nothing
 * the view names can have been retired.  B_FALSE means read a new
 * view.
 */
void
dsl_clonedup_tview_unpin(dsl_clonedup_tview_t *v)
{
	if (v == NULL || !v->v_pinned)
		return;
	dct_unpin(v->v_dcl->dcl_tbl, v->v_gen);
	v->v_pinned = B_FALSE;
}

boolean_t
dsl_clonedup_tview_repin(dsl_clonedup_tview_t *v)
{
	dsl_clonedup_tbl_t *tb = v->v_dcl->dcl_tbl;
	dsl_clonedup_tpin_t *np;
	dsl_clonedup_tpin_t *p;
	boolean_t ok;

	if (v->v_pinned)
		return (B_TRUE);
	np = kmem_zalloc(sizeof (*np), KM_SLEEP);
	mutex_enter(&tb->dtb_lock);
	ok = tb->dtb_epoch == v->v_epoch && tb->dtb_gen == v->v_gen;
	if (ok) {
		for (p = list_head(&tb->dtb_pins); p != NULL;
		    p = list_next(&tb->dtb_pins, p)) {
			if (p->dtp_gen == v->v_gen)
				break;
		}
		if (p == NULL) {
			p = np;
			np = NULL;
			p->dtp_gen = v->v_gen;
			list_insert_tail(&tb->dtb_pins, p);
		}
		p->dtp_count++;
		v->v_pinned = B_TRUE;
	}
	mutex_exit(&tb->dtb_lock);
	if (np != NULL)
		kmem_free(np, sizeof (*np));
	return (ok);
}

uint64_t
dsl_clonedup_tview_gen(const dsl_clonedup_tview_t *v)
{
	return (v->v_gen);
}

/* What a reader finds in sub, the log counted as all new. */
uint64_t
dsl_clonedup_tview_entries(const dsl_clonedup_tview_t *v, int sub)
{
	return (v->v_ent[sub] + v->v_logent[sub]);
}

/* Blocks a point lookup in sub reads at most: two and the log. */
uint64_t
dsl_clonedup_tview_levels(const dsl_clonedup_tview_t *v, int sub)
{
	return (2 + v->v_nlog[sub]);
}

boolean_t
dsl_clonedup_tview_all(const dsl_clonedup_tview_t *v)
{
	return (v->v_scope != 0 || v->v_ent[DCT_UNSHARED] != 0 ||
	    v->v_nlog[DCT_UNSHARED] != 0);
}

/* Bytes of sub over the keys of (lo, bits), from the counts. */
uint64_t
dsl_clonedup_tview_span_bytes(const dsl_clonedup_tview_t *v, int sub,
    uint64_t lo, uint64_t bits)
{
	uint64_t first;
	uint64_t count;
	uint64_t n = 0;

	dct_inputs(v->v_r, v->v_nr, lo, bits, &first, &count);
	for (uint64_t i = first; i < first + count; i++) {
		const dsl_clonedup_range_t *r = &v->v_r[i];
		uint64_t sh = r->dcr_bits < bits ?
		    bits - r->dcr_bits : 0;

		for (int l = 0; l < DCT_NLEVEL; l++)
			n += dct_shr(r->dcr_lv[sub][l].dtv_count, sh);
	}
	for (uint_t i = 0; i < v->v_nlog[sub]; i++)
		n += dct_shr(v->v_log[sub][i].dtg_count, bits);
	return (n * sizeof (dsl_clonedup_tent_t));
}

int
dsl_clonedup_tview_lineage(dsl_clonedup_tview_t *v, uint64_t lin,
    dsl_clonedup_tlin_phys_t *ph)
{
	objset_t *mos = v->v_dcl->dcl_dp->dp_meta_objset;

	if (v->v_dict == 0 || lin >= v->v_nlin)
		return (SET_ERROR(ENOENT));
	return (dmu_read(mos, v->v_dict, lin * sizeof (*ph),
	    sizeof (*ph), ph, DMU_READ_PREFETCH));
}

/* The live lineage of a head, by a walk of the dictionary. */
int
dsl_clonedup_tview_find_lineage(dsl_clonedup_tview_t *v,
    uint64_t head,
    uint64_t guid, uint64_t *linp)
{
	objset_t *mos = v->v_dcl->dcl_dp->dp_meta_objset;
	uint64_t per = DCT_BLKSZ / sizeof (dsl_clonedup_tlin_phys_t);
	dsl_clonedup_tlin_phys_t *buf;
	int err = SET_ERROR(ENOENT);

	if (v->v_dict == 0)
		return (err);
	buf = vmem_alloc(DCT_BLKSZ, KM_SLEEP);
	for (uint64_t i = 0; i < v->v_nlin &&
	    err == ENOENT; i += per) {
		uint64_t k = MIN(per, v->v_nlin - i);

		if (dmu_read(mos, v->v_dict, i * sizeof (*buf),
		    k * sizeof (*buf), buf, DMU_READ_PREFETCH) != 0) {
			err = SET_ERROR(EIO);
			break;
		}
		for (uint64_t j = 0; j < k; j++) {
			if (buf[j].dlp_head == head &&
			    buf[j].dlp_guid ==
			    guid &&
			    !(buf[j].dlp_flags & DLP_F_DEAD)) {
				*linp = i + j;
				err = 0;
				break;
			}
		}
	}
	vmem_free(buf, DCT_BLKSZ);
	return (err);
}

/* The dictionary's object and count, for a reader without a view. */
uint64_t
dsl_clonedup_tview_dict(const dsl_clonedup_tview_t *v,
    uint64_t *nlinp)
{
	*nlinp = v->v_nlin;
	return (v->v_dict);
}

/*
 * Point lookups.  A lookup reads one block of each level that can
 * hold the key, found through its fence, the newest batch first.
 */
struct dsl_clonedup_tlk {
	dsl_clonedup_t	*lk_dcl;
	dsl_clonedup_trs_t *lk_rs;
	dct_rd_t	*lk_rd;
};

dsl_clonedup_tlk_t *
dsl_clonedup_tlk_create(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs)
{
	dsl_clonedup_tlk_t *lk = kmem_zalloc(sizeof (*lk), KM_SLEEP);

	lk->lk_dcl = dcl;
	lk->lk_rs = rs;
	lk->lk_rd = dct_rd_open_n(dcl, rs, -1, 0, 0, 1);
	return (lk);
}

void
dsl_clonedup_tlk_destroy(dsl_clonedup_tlk_t *lk)
{
	if (lk == NULL)
		return;
	dct_rd_close(lk->lk_rd);
	kmem_free(lk, sizeof (*lk));
}

/* Find (key, prop16) in one segment.  A tombstone counts as found. */
static int
dct_seg_find(dsl_clonedup_tlk_t *lk, int sub, uint64_t seg,
    uint64_t fence, uint64_t count, uint64_t key, uint64_t p16,
    dsl_clonedup_tent_t *e)
{
	dct_rd_t *rd = lk->lk_rd;
	dsl_clonedup_tent_t x;
	dsl_clonedup_tent_t last;
	boolean_t any = B_FALSE;

	if (seg == 0 || count == 0)
		return (SET_ERROR(ENOENT));
	dct_rd_retarget(rd, sub, seg, count);
	(void) dct_rd_seek(rd, fence, key);
	while (dct_rd_next(rd, &x)) {
		if ((x.dte_w[2] & ~DCT_W2_DISK) != 0 || (any &&
		    dct_cmp(&last, &x) >= 0)) {
			DCL_BUMP(lk->lk_dcl, DCK_TABLE_DAMAGED, 1);
			continue;
		}
		last = x;
		any = B_TRUE;
		if (DCT_KEY(&x) < key || (DCT_KEY(&x) == key &&
		    DCT_PROP16(&x) < p16))
			continue;
		if (DCT_KEY(&x) > key || DCT_PROP16(&x) > p16)
			break;
		*e = x;
		return (0);
	}
	return (SET_ERROR(ENOENT));
}

/*
 * Look (key, prop16) up in sub.  0 and the entry, or ENOENT for none
 * or a tombstone.
 */
int
dsl_clonedup_tlk_find(dsl_clonedup_tlk_t *lk, dsl_clonedup_tview_t *v,
    int sub, uint64_t key, uint64_t prop16, dsl_clonedup_tent_t *e)
{
	const dsl_clonedup_range_t *r;
	const dsl_clonedup_tlevel_t *lv;

	DCL_BUMP(lk->lk_dcl, DCK_TABLE_LOOKUPS, 1);
	if (lk->lk_rs->trs_abandon[sub])
		return (SET_ERROR(ENOENT));
	for (uint_t i = v->v_nlog[sub]; i-- > 0; ) {
		const dsl_clonedup_tbatch_t *b = &v->v_log[sub][i];

		if (!dct_vis(b, v->v_fkey, v->v_fepoch, key))
			continue;
		if (dct_seg_find(lk, sub, b->dtg_seg, b->dtg_fence,
		    b->dtg_count, key, prop16, e) == 0) {
			return ((e->dte_w[2] & DCT_W2_TOMB) ?
			    SET_ERROR(ENOENT) : 0);
		}
	}
	if ((r = dct_view_range(v, key)) == NULL)
		return (SET_ERROR(ENOENT));
	lv = &r->dcr_lv[sub][DCT_OVERLAY];
	if (dct_seg_find(lk, sub, lv->dtv_seg, lv->dtv_fence,
	    lv->dtv_count, key, prop16, e) == 0)
		return ((e->dte_w[2] & DCT_W2_TOMB) ?
		    SET_ERROR(ENOENT) : 0);
	lv = &r->dcr_lv[sub][DCT_BASE];
	if (dct_seg_find(lk, sub, lv->dtv_seg, lv->dtv_fence,
	    lv->dtv_count, key, prop16, e) == 0 &&
	    !(e->dte_w[2] & DCT_W2_TOMB))
		return (0);
	return (SET_ERROR(ENOENT));
}

/*
 * A walk of one sub-table over the keys of (lo, bits), in key order,
 * with the log on top.
 */
struct dsl_clonedup_titer {
	dct_cur_t	it_cu;
	uint64_t	it_lo;
	uint64_t	it_hi;
};

dsl_clonedup_titer_t *
dsl_clonedup_titer_open(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs,
    dsl_clonedup_tview_t *v, int sub, uint64_t lo, uint64_t bits)
{
	dsl_clonedup_titer_t *it = kmem_zalloc(sizeof (*it),
	    KM_SLEEP);
	uint64_t first;
	uint64_t count;
	uint64_t clo = lo;
	uint64_t chi = dct_hi(lo, bits);

	dct_inputs(v->v_r, v->v_nr, lo, bits, &first, &count);
	if (count == 1 && v->v_r[first].dcr_bits < bits) {
		clo = v->v_r[first].dcr_lo;
		chi = dct_hi(clo, v->v_r[first].dcr_bits);
	}
	it->it_lo = lo;
	it->it_hi = dct_hi(lo, bits);
	dct_cur_init(&it->it_cu, dcl, rs, sub, &v->v_r[first], count,
	    B_TRUE);
	dct_cur_log(&it->it_cu, v->v_log[sub], v->v_nlog[sub],
	    v->v_fkey, v->v_fepoch, clo, chi);
	return (it);
}

boolean_t
dsl_clonedup_titer_next(dsl_clonedup_titer_t *it,
    dsl_clonedup_tent_t *e)
{
	dct_kv_t kv;

	while (dct_cur_next(&it->it_cu, &kv)) {
		if (!kv.kv_fin_ok || DCT_KEY(&kv.kv_fin) < it->it_lo)
			continue;
		if (DCT_KEY(&kv.kv_fin) > it->it_hi)
			return (B_FALSE);
		*e = kv.kv_fin;
		return (B_TRUE);
	}
	return (B_FALSE);
}

void
dsl_clonedup_titer_close(dsl_clonedup_titer_t *it)
{
	if (it == NULL)
		return;
	dct_cur_fini(&it->it_cu);
	kmem_free(it, sizeof (*it));
}

/*
 * In-core copies of the shared sub-table, for sends.  A send shares a
 * ready copy of the current generation, and at most two exist.  A
 * copy pins its generation only while it loads, and its bytes count
 * in dtb_mem_ext, inside the share of sends and receives.
 */
struct dsl_clonedup_tcopy {
	list_node_t	dc_node;
	uint64_t	dc_gen;
	uint64_t	dc_epoch;
	uint64_t	dc_refs;
	boolean_t	dc_ready;
	uint64_t	dc_n;
	uint64_t	dc_cap;
	dsl_clonedup_tent_t *dc_ents;
};

dsl_clonedup_tcopy_t *
dsl_clonedup_tcopy_hold(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb;
	dsl_clonedup_tcopy_t *c;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return (NULL);
	mutex_enter(&tb->dtb_lock);
	for (c = list_head(&tb->dtb_copies); c != NULL;
	    c = list_next(&tb->dtb_copies, c)) {
		if (c->dc_ready && tb->dtb_gen_ok &&
		    c->dc_gen == tb->dtb_gen &&
		    c->dc_epoch == tb->dtb_epoch) {
			c->dc_refs++;
			break;
		}
	}
	mutex_exit(&tb->dtb_lock);
	return (c);
}

uint_t
dsl_clonedup_tcopy_count(dsl_clonedup_t *dcl)
{
	uint_t n;

	if (dcl == NULL || dcl->dcl_tbl == NULL)
		return (0);
	mutex_enter(&dcl->dcl_tbl->dtb_lock);
	n = dcl->dcl_tbl->dtb_ncopies;
	mutex_exit(&dcl->dcl_tbl->dtb_lock);
	return (n);
}

static void
dct_copy_free(dsl_clonedup_t *dcl, dsl_clonedup_tcopy_t *c)
{
	if (c->dc_ents != NULL) {
		vmem_free(c->dc_ents,
		    c->dc_cap * sizeof (*c->dc_ents));
		dsl_clonedup_table_mem(dcl,
		    -(int64_t)(c->dc_cap * sizeof (*c->dc_ents)));
	}
	kmem_free(c, sizeof (*c));
}

void
dsl_clonedup_tcopy_rele(dsl_clonedup_t *dcl, dsl_clonedup_tcopy_t *c)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	boolean_t last;

	if (c == NULL)
		return;
	mutex_enter(&tb->dtb_lock);
	last = --c->dc_refs == 0;
	if (last) {
		list_remove(&tb->dtb_copies, c);
		tb->dtb_ncopies--;
	}
	mutex_exit(&tb->dtb_lock);
	if (last)
		dct_copy_free(dcl, c);
}

/*
 * Read the whole shared sub-table into a new copy, in key order.
 * NULL if two copies exist already, the copy would pass max bytes, or
 * the table went away.
 */
dsl_clonedup_tcopy_t *
dsl_clonedup_tcopy_load(dsl_clonedup_t *dcl, dsl_clonedup_trs_t *rs,
    uint64_t max)
{
	dsl_clonedup_tbl_t *tb;
	dsl_clonedup_tcopy_t *c;
	dsl_clonedup_tview_t *v;
	dsl_clonedup_titer_t *it;
	dsl_clonedup_tent_t e;
	boolean_t ok = B_TRUE;
	uint64_t want = 1024;
	uint64_t n = 0;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return (NULL);
	c = kmem_zalloc(sizeof (*c), KM_SLEEP);
	c->dc_refs = 1;
	mutex_enter(&tb->dtb_lock);
	if (tb->dtb_ncopies >= 2) {
		mutex_exit(&tb->dtb_lock);
		kmem_free(c, sizeof (*c));
		return (NULL);
	}
	c->dc_epoch = tb->dtb_epoch;
	list_insert_tail(&tb->dtb_copies, c);
	tb->dtb_ncopies++;
	mutex_exit(&tb->dtb_lock);

	if (dsl_clonedup_tview_open(dcl, &v) != 0) {
		ok = B_FALSE;
		v = NULL;
	} else {
		uint64_t s = dsl_clonedup_tview_entries(v,
		    DCT_SHARED);

		want = MAX(want, s + s / 8);
	}
	it = ok ? dsl_clonedup_titer_open(dcl, rs, v, DCT_SHARED, 0,
	    0) :
	    NULL;
	while (ok && dsl_clonedup_titer_next(it, &e)) {
		if ((++n & 1023) == 0 &&
		    zfs_clonedup_table_delay_ms != 0) {
			zfs_dbgmsg("clonedup: a send's copy waits "
			    "after %llu entries", (u_longlong_t)n);
			for (uint_t ms = 0; ms <
			    zfs_clonedup_table_delay_ms && !issig() &&
			    dct_epoch_ok(tb, c->dc_epoch); ms += 10)
				delay(MAX(1, MSEC_TO_TICK(10)));
		}
		if ((n & 1023) == 0 && (issig() ||
		    !dct_epoch_ok(tb, c->dc_epoch))) {
			ok = B_FALSE;
			break;
		}
		if (c->dc_n == c->dc_cap) {
			/* sized from the counts, which can be off */
			uint64_t ncap = c->dc_cap == 0 ? want :
			    c->dc_cap * 2;
			dsl_clonedup_tent_t *na;

			ncap = MIN(ncap, max / sizeof (*na));
			/*
			 * Both arrays are held during the copy, and
			 * the share may fill after the send chose.
			 */
			if (ncap <= c->dc_cap || ncap * sizeof (*na) >
			    dsl_clonedup_table_mem_left(dcl)) {
				ok = B_FALSE;
				break;
			}
			dsl_clonedup_table_mem(dcl,
			    ncap * sizeof (*na));
			na = vmem_alloc(ncap * sizeof (*na),
			    KM_SLEEP);
			if (c->dc_ents != NULL) {
				memcpy(na, c->dc_ents,
				    c->dc_n * sizeof (*na));
				vmem_free(c->dc_ents,
				    c->dc_cap * sizeof (*na));
				dsl_clonedup_table_mem(dcl, -(int64_t)
				    (c->dc_cap * sizeof (*na)));
			}
			c->dc_ents = na;
			c->dc_cap = ncap;
		}
		c->dc_ents[c->dc_n++] = e;
	}
	dsl_clonedup_titer_close(it);
	if (v != NULL) {
		c->dc_gen = v->v_gen;
		dsl_clonedup_tview_close(v);
	}
	mutex_enter(&tb->dtb_lock);
	if (ok && c->dc_epoch == tb->dtb_epoch) {
		c->dc_ready = B_TRUE;
		mutex_exit(&tb->dtb_lock);
		return (c);
	}
	list_remove(&tb->dtb_copies, c);
	tb->dtb_ncopies--;
	mutex_exit(&tb->dtb_lock);
	dct_copy_free(dcl, c);
	return (NULL);
}

boolean_t
dsl_clonedup_tcopy_find(const dsl_clonedup_tcopy_t *c, uint64_t key,
    uint64_t prop16, dsl_clonedup_tent_t *e)
{
	uint64_t lo = 0;
	uint64_t hi = c->dc_n;

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;
		const dsl_clonedup_tent_t *m = &c->dc_ents[mid];

		if (DCT_KEY(m) < key || (DCT_KEY(m) == key &&
		    DCT_PROP16(m) < prop16))
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < c->dc_n && DCT_KEY(&c->dc_ents[lo]) == key &&
	    DCT_PROP16(&c->dc_ents[lo]) == prop16) {
		*e = c->dc_ents[lo];
		return (B_TRUE);
	}
	return (B_FALSE);
}

/*
 * The partition a run works, as a key range.
 */
static void
dct_span(dsl_clonedup_t *dcl, uint64_t *lop, uint64_t *bitsp)
{
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;

	*bitsp = p->dclp_partition_shift;
	*lop = p->dclp_partition_shift == 0 ? 0 :
	    p->dclp_partition << (64 - p->dclp_partition_shift);
}

/*
 * The records of r[] that hold keys of the span.  That is the ones
 * inside it, or the one that holds the whole span.
 */
static void
dct_inputs(const dsl_clonedup_range_t *r, uint64_t n, uint64_t lo,
    uint64_t bits, uint64_t *firstp, uint64_t *countp)
{
	uint64_t hi = dct_hi(lo, bits);
	uint64_t i = 0;

	while (i < n && dct_hi(r[i].dcr_lo, r[i].dcr_bits) < lo)
		i++;
	*firstp = i;
	while (i < n && r[i].dcr_lo <= hi)
		i++;
	*countp = i - *firstp;
}

static uint64_t
dct_shr(uint64_t v, uint64_t sh)
{
	return (sh >= 64 ? 0 : v >> sh);
}

/*
 * Array bytes partition (lo, bits) needs, from the counts.  A log
 * entry counts as one more entry.
 */
static uint64_t
dct_plan_bytes(dsl_clonedup_t *dcl, const dsl_clonedup_range_t *r,
    uint64_t n, uint64_t logents, uint64_t lo, uint64_t bits)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t first;
	uint64_t count;
	uint64_t ents = dct_shr(logents, bits);
	uint64_t rh = 0;
	uint64_t bytes = 0;

	dct_inputs(r, n, lo, bits, &first, &count);
	for (uint64_t i = first; i < first + count; i++) {
		uint64_t e = r[i].dcr_entries[DCT_SHARED] +
		    r[i].dcr_entries[DCT_UNSHARED];
		uint64_t sh = 0;

		if (r[i].dcr_bits < bits)
			sh = bits - r[i].dcr_bits;
		ents += dct_shr(e, sh);
		rh += dct_shr(r[i].dcr_rehome, sh);
	}
	if (tw->tw_walks && !tw->tw_fresh) {
		bytes += ents * sizeof (dsl_clonedup_telem_t) +
		    rh * sizeof (dsl_clonedup_tslot_t);
	}
	if (tw->tw_all && tw->tw_walks) {
		uint64_t est = dct_shr(
		    dsl_clonedup_blocks_estimate(dcl, 0), bits);

		if (est > ents)
			bytes += (est - ents) * 2 *
			    sizeof (dsl_clonedup_tent_t);
	}
	return (bytes);
}

static void
dct_elem_push(dsl_clonedup_t *dcl, int s,
    const dsl_clonedup_tent_t *e)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_telem_t *el;

	if (tw->tw_nelem[s] == tw->tw_elemcap[s]) {
		uint64_t ncap = MAX(1024, tw->tw_elemcap[s] * 2);
		dsl_clonedup_telem_t *n = vmem_alloc(ncap *
		    sizeof (*n), KM_SLEEP);

		mutex_enter(&dcl->dcl_lock);
		if (tw->tw_elem[s] != NULL) {
			memcpy(n, tw->tw_elem[s],
			    tw->tw_nelem[s] * sizeof (*n));
			vmem_free(tw->tw_elem[s],
			    tw->tw_elemcap[s] * sizeof (*n));
		}
		tw->tw_elem[s] = n;
		tw->tw_elemcap[s] = ncap;
		dct_mem_sync(dcl);
		mutex_exit(&dcl->dcl_lock);
	}
	el = &tw->tw_elem[s][tw->tw_nelem[s]];
	el->dtl_key = DCT_KEY(e);
	el->dtl_word = dct_digest_ent(e);
	if (e->dte_w[2] & DCT_W2_REHOME) {
		dsl_clonedup_tslot_t *sl;

		if (tw->tw_nslot[s] == tw->tw_slotcap[s]) {
			uint64_t ncap = MAX(64, tw->tw_slotcap[s] *
			    2);
			dsl_clonedup_tslot_t *n = vmem_alloc(ncap *
			    sizeof (*n), KM_SLEEP);

			mutex_enter(&dcl->dcl_lock);
			if (tw->tw_slot[s] != NULL) {
				memcpy(n, tw->tw_slot[s],
				    tw->tw_nslot[s] * sizeof (*n));
				vmem_free(tw->tw_slot[s],
				    tw->tw_slotcap[s] * sizeof (*n));
			}
			tw->tw_slot[s] = n;
			tw->tw_slotcap[s] = ncap;
			dct_mem_sync(dcl);
			mutex_exit(&dcl->dcl_lock);
		}
		sl = &tw->tw_slot[s][tw->tw_nslot[s]++];
		memset(sl, 0, sizeof (*sl));
		sl->dts_best.dte_w[0] = DCT_KEY(e);
		sl->dts_best.dte_w[1] = DCT_PROP16(e) << DCT_OBJ_BITS;
		sl->dts_elem = tw->tw_nelem[s];
		sl->dts_sub = s;
		el->dtl_word |= DTL_SLOT;
	}
	tw->tw_nelem[s]++;
	DCL_BUMP(dcl, DCK_TABLE_LOADED, 1);
}

static boolean_t dct_stop(dsl_clonedup_t *dcl, zthr_t *zthr);
static void dct_run_clear(dsl_clonedup_t *dcl);

/*
 * Read partition (lo, bits) of both sub-tables into the arrays.
 */
static void
dct_load_part(dsl_clonedup_t *dcl, const dsl_clonedup_tview_t *v,
    zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t lo;
	uint64_t bits;
	uint64_t first;
	uint64_t count;

	dct_span(dcl, &lo, &bits);
	dct_inputs(v->v_r, v->v_nr, lo, bits, &first, &count);
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_cur_t cu;
		dct_kv_t kv;

		if (s == DCT_UNSHARED && !tw->tw_all)
			continue;
		dct_cur_init(&cu, dcl, &tw->tw_rs, s, &v->v_r[first],
		    count, B_TRUE);
		dct_cur_log(&cu, v->v_log[s], v->v_nlog[s], v->v_fkey,
		    v->v_fepoch, lo, dct_hi(lo, bits));
		while (!dct_stop(dcl, zthr) && dct_cur_next(&cu,
		    &kv)) {
			if (!kv.kv_fin_ok ||
			    !dct_in(DCT_KEY(&kv.kv_fin), lo, bits))
				continue;
			if (DCT_LINEAGE(&kv.kv_fin) >= tw->tw_nlin) {
				DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
				continue;
			}
			dct_elem_push(dcl, s, &kv.kv_fin);
		}
		dct_cur_fini(&cu);
	}
}

/*
 * The LOAD phase, in the zthr.  The first one of a run reads the
 * root and the dictionary.  Each one then plans the partition so its
 * arrays fit half the cap, and reads them.
 */
static void
dct_load(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_tview_t *v = NULL;
	uint64_t root;
	uint64_t budget;
	uint64_t ext;
	uint64_t lo;
	uint64_t bits;
	int err;

	if (!dsl_clonedup_table_active(dcl) ||
	    dct_root_v(dcl, mos, &root) != 0)
		goto out;
	if (!tw->tw_started) {
		tw->tw_gen = dct_pin(tb);
		err = dct_lin_read(dcl, root);
		if (err != 0) {
			zfs_dbgmsg("clonedup: %s: cannot read the "
			    "table's dictionary, error %d",
			    spa_name(dp->dp_spa), err);
			DCL_BUMP(dcl, DCK_TABLE_DAMAGED, 1);
			tw->tw_active = B_FALSE;
			goto out;
		}
		tw->tw_started = B_TRUE;
	}
	if (tw->tw_count_next || !tw->tw_walks)
		goto out;

	/* the run's own pin keeps what the view names */
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	if (dct_view_read(dcl, v, B_FALSE) != 0) {
		kmem_free(v, sizeof (*v));
		v = NULL;
		tw->tw_seed = B_TRUE;
		goto out;
	}

	/* what sends and receives hold, to their share, comes out */
	mutex_enter(&dcl->dcl_lock);
	ext = dsl_clonedup_table_ext(dcl);
	mutex_exit(&dcl->dcl_lock);
	budget = dsl_clonedup_mem_max(dcl) / 2;
	budget -= MIN(budget, ext);
	budget = budget > DCT_IO_RESERVE + DCT_PLAN_MIN ?
	    budget - DCT_IO_RESERVE : DCT_PLAN_MIN;
	mutex_enter(&dcl->dcl_lock);
	for (;;) {
		dct_span(dcl, &lo, &bits);
		if (!dsl_clonedup_table_active(dcl) ||
		    bits >= DCL_MAX_PARTITION_SHIFT ||
		    dct_plan_bytes(dcl, v->v_r, v->v_nr,
		    v->v_logent[DCT_SHARED] + (tw->tw_all ?
		    v->v_logent[DCT_UNSHARED] : 0), lo,
		    bits) <= budget)
			break;
		dsl_clonedup_split(dcl);
	}
	mutex_exit(&dcl->dcl_lock);

	if (!tw->tw_fresh)
		dct_load_part(dcl, v, zthr);
	/* a cancelled zthr reads the partition again later */
	if (zthr != NULL && zthr_iscurthread(zthr) &&
	    zthr_iscancelled(zthr)) {
		dct_view_free(v);
		kmem_free(v, sizeof (*v));
		dct_part_free(dcl);
		return;
	}

	/* the counts can be off, so check what was read */
	mutex_enter(&dcl->dcl_lock);
	while (dsl_clonedup_table_active(dcl) &&
	    dcl->dcl_mem_used + dsl_clonedup_table_ext(dcl) >
	    dsl_clonedup_mem_max(dcl) &&
	    dcl->dcl_phys.dclp_partition_shift <
	    DCL_MAX_PARTITION_SHIFT)
		dsl_clonedup_split(dcl);
	mutex_exit(&dcl->dcl_lock);
	if (tw->tw_rs.trs_damaged ||
	    tw->tw_rs.trs_abandon[DCT_SHARED] ||
	    tw->tw_rs.trs_abandon[DCT_UNSHARED])
		tw->tw_seed = B_TRUE;
	tw->tw_loaded = B_TRUE;
out:
	if (v != NULL) {
		dct_view_free(v);
		kmem_free(v, sizeof (*v));
	}
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * The walk.
 */
static int
dct_rank(const dsl_clonedup_tent_t *e)
{
	uint64_t w = e->dte_w[2];

	return (((w & DCT_W2_SNAPHELD) ? 4 : 0) +
	    ((w & DCT_W2_NOGANG) ? 2 : 0) +
	    ((w & DCT_W2_SPECIAL) ? 1 : 0));
}

/*
 * The member rule: a snapshot-held place first, then the one
 * dsl_clonedup_src_serves() would pick, a block that is not a gang
 * block and then one on the special class, then the oldest logical
 * birth.  The rest only makes the choice the same in every walk.
 */
static boolean_t
dct_better(const dsl_clonedup_tent_t *a, const dsl_clonedup_tent_t *b)
{
	int ra = dct_rank(a);
	int rb = dct_rank(b);

	if (ra != rb)
		return (ra > rb);
	if (DCT_LBIRTH(a) != DCT_LBIRTH(b))
		return (DCT_LBIRTH(a) < DCT_LBIRTH(b));
	if (DCT_LINEAGE(a) != DCT_LINEAGE(b))
		return (DCT_LINEAGE(a) < DCT_LINEAGE(b));
	if (DCT_OBJECT(a) != DCT_OBJECT(b))
		return (DCT_OBJECT(a) < DCT_OBJECT(b));
	return (DCT_BLKID(a) < DCT_BLKID(b));
}

static dsl_clonedup_tslot_t *
dct_slot_find(dsl_clonedup_tw_t *tw, int s, uint64_t elem)
{
	uint64_t lo = 0;
	uint64_t hi = tw->tw_nslot[s];

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if (tw->tw_slot[s][mid].dts_elem < elem)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < tw->tw_nslot[s] && tw->tw_slot[s][lo].dts_elem ==
	    elem)
		return (&tw->tw_slot[s][lo]);
	return (NULL);
}

static void
dct_slot_offer(dsl_clonedup_tw_t *tw, int s, uint64_t elem,
    const dsl_clonedup_tent_t *place)
{
	dsl_clonedup_tslot_t *sl = dct_slot_find(tw, s, elem);

	if (sl == NULL || DCT_PROP16(&sl->dts_best) !=
	    DCT_PROP16(place))
		return;
	if ((sl->dts_best.dte_w[2] & DCT_W2_FOUND) &&
	    !dct_better(place, &sl->dts_best))
		return;
	sl->dts_best = *place;
	sl->dts_best.dte_w[2] |= DCT_W2_FOUND;
}

/*
 * Count a place for every element of key, and mark the element whose
 * place this is.  Returns whether any element has the key.
 */
static boolean_t
dct_elem_visit(dsl_clonedup_tw_t *tw, int s, uint64_t key,
    uint64_t digest, boolean_t snap, const dsl_clonedup_tent_t *place)
{
	dsl_clonedup_telem_t *el = tw->tw_elem[s];
	uint64_t n = tw->tw_nelem[s];
	uint64_t lo = 0;
	uint64_t hi = n;
	boolean_t found = B_FALSE;

	while (lo < hi) {
		uint64_t mid = lo + (hi - lo) / 2;

		if (el[mid].dtl_key < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	for (uint64_t i = lo; i < n && el[i].dtl_key == key; i++) {
		uint64_t w = el[i].dtl_word;
		uint64_t cnt = (w & DTL_COUNT_MASK) >>
		    DTL_COUNT_SHIFT;

		found = B_TRUE;
		if (cnt < 2) {
			w = (w & ~DTL_COUNT_MASK) |
			    ((cnt + 1) << DTL_COUNT_SHIFT);
		}
		if (place != NULL && (w & DTL_DIGEST_MASK) ==
		    digest) {
			w |= DTL_LIVE;
			if (snap)
				w |= DTL_PSNAP;
		} else if (snap) {
			w |= DTL_ELSEWHERE;
		}
		if ((w & DTL_SLOT) && place != NULL)
			dct_slot_offer(tw, s, i, place);
		el[i].dtl_word = w;
	}
	return (found);
}

static void
dct_spill_add(dsl_clonedup_t *dcl, const dsl_clonedup_tent_t *e)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	zfs_btree_index_t where;
	dsl_clonedup_tent_t *old;

	mutex_enter(&dcl->dcl_lock);
	old = zfs_btree_find(&tw->tw_spill, e, &where);
	if (old != NULL) {
		uint64_t sh = (old->dte_w[2] | e->dte_w[2]) &
		    DCT_W2_SHARED;

		if (dct_better(e, old))
			*old = *e;
		old->dte_w[2] |= sh;
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	/* split first, as dsl_clonedup_insert() does */
	while (dsl_clonedup_mem_over(dcl, 2 * sizeof (*e)) &&
	    p->dclp_partition_shift < DCL_MAX_PARTITION_SHIFT) {
		dsl_clonedup_split(dcl);
		if (dsl_clonedup_partition_of(DCT_KEY(e),
		    p->dclp_partition_shift) != p->dclp_partition) {
			mutex_exit(&dcl->dcl_lock);
			return;
		}
	}
	if (zfs_btree_find(&tw->tw_spill, e, &where) == NULL) {
		zfs_btree_add_idx(&tw->tw_spill, e, &where);
		DCL_BUMP(dcl, DCK_TABLE_SPILLED, 1);
		dct_mem_sync(dcl);
	}
	mutex_exit(&dcl->dcl_lock);
}

/*
 * A place as an entry.  Values that do not fit the entry, and a
 * logical birth the index could not hold above INT32_MIN, give none.
 */
static boolean_t
dct_place(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, uint8_t flags, uint64_t key,
    uint64_t lin, boolean_t snap, boolean_t shared,
    dsl_clonedup_tent_t *e)
{
	uint64_t lbirth = BP_GET_BIRTH(bp);

	if (flags & DCE_F_REMOVED)
		return (B_FALSE);
	if (zb->zb_object > DCT_OBJ_MAX || zb->zb_blkid >
	    DCT_BLKID_MAX || lbirth > DCT_LBIRTH_MAX || lin >
	    DCT_LINEAGE_MAX || dsl_clonedup_bp_lboff(bp) ==
	    DCE_LBOFF_NONE) {
		DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
		return (B_FALSE);
	}
	e->dte_w[0] = key;
	e->dte_w[1] = zb->zb_object |
	    (dct_prop16(dsl_clonedup_bp_prop(bp)) << DCT_OBJ_BITS);
	e->dte_w[2] = zb->zb_blkid;
	if (snap)
		e->dte_w[2] |= DCT_W2_SNAPHELD;
	if (shared)
		e->dte_w[2] |= DCT_W2_SHARED;
	if (!DVA_GET_GANG(&bp->blk_dva[0]))
		e->dte_w[2] |= DCT_W2_NOGANG;
	if (flags & DCE_F_SPECIAL)
		e->dte_w[2] |= DCT_W2_SPECIAL;
	e->dte_w[3] = lbirth | (lin << DCT_LBIRTH_BITS);
	return (B_TRUE);
}

/*
 * The walk's hook, from dsl_scan_clonedup_cb() before it drops off
 * and inconsistent datasets and before dsl_clonedup_wanted().  It
 * runs in the one walk of the partition that starts at txg 0.
 */
void
dsl_clonedup_table_visit(dsl_clonedup_t *dcl, const blkptr_t *bp,
    const zbookmark_phys_t *zb, const dnode_phys_t *dnp,
    dsl_dataset_t *ds)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_tent_t place;
	boolean_t have;
	boolean_t snap;
	boolean_t shared;
	boolean_t fs;
	boolean_t fu;
	uint8_t flags = 0;
	uint64_t key;
	uint64_t lbirth;

	if (!dsl_clonedup_table_walking(dcl))
		return;
	tw = dct_tw(dcl);
	if (!dsl_clonedup_bp_eligible(spa, bp, dnp, zb, &flags))
		return;
	key = dsl_clonedup_bp_key(bp);
	if (dsl_clonedup_partition_of(key, p->dclp_partition_shift) !=
	    p->dclp_partition)
		return;
	lbirth = BP_GET_BIRTH(bp);
	snap = ds->ds_is_snapshot ||
	    lbirth <= dsl_dataset_phys(ds)->ds_prev_snap_txg;
	/* zfs rewrite -P makes the births differ too */
	shared = lbirth != BP_GET_PHYSICAL_BIRTH(bp) &&
	    brt_maybe_exists(spa, bp);
	/*
	 * A clonedup=off dataset's block counts as a place, since the
	 * BRT may share it, but no entry names it and it holds no
	 * snapshot place a head-only entry should move to.
	 */
	if (tw->tw_ds_off) {
		for (int s = 0; s < DCT_NSUB; s++) {
			(void) dct_elem_visit(tw, s, key, 0, B_FALSE,
			    NULL);
		}
		return;
	}
	have = dct_place(dcl, bp, zb, flags, key, tw->tw_ds_lin, snap,
	    shared, &place);

	fs = dct_elem_visit(tw, DCT_SHARED, key,
	    dct_digest(zb->zb_object, zb->zb_blkid, lbirth), snap,
	    have ? &place : NULL);
	fu = dct_elem_visit(tw, DCT_UNSHARED, key,
	    dct_digest(zb->zb_object, zb->zb_blkid, lbirth), snap,
	    have ? &place : NULL);
	if (!have || fs)
		return;
	if ((!fu && (shared || tw->tw_all)) || (fu && shared))
		dct_spill_add(dcl, &place);
}

/* Give back what a trimmed array no longer needs. */
static void
dct_shrink(dsl_clonedup_tw_t *tw, int s)
{
	uint64_t n = tw->tw_nelem[s];

	if (tw->tw_elem[s] != NULL && tw->tw_elemcap[s] > 2 * n +
	    1024) {
		uint64_t ncap = MAX(n, 1);
		dsl_clonedup_telem_t *el = vmem_alloc(ncap *
		    sizeof (*el), KM_SLEEP);

		memcpy(el, tw->tw_elem[s], n * sizeof (*el));
		vmem_free(tw->tw_elem[s],
		    tw->tw_elemcap[s] * sizeof (*el));
		tw->tw_elem[s] = el;
		tw->tw_elemcap[s] = ncap;
	}
	n = tw->tw_nslot[s];
	if (tw->tw_slot[s] != NULL && tw->tw_slotcap[s] > 2 * n +
	    64) {
		uint64_t ncap = MAX(n, 1);
		dsl_clonedup_tslot_t *sl = vmem_alloc(ncap *
		    sizeof (*sl), KM_SLEEP);

		memcpy(sl, tw->tw_slot[s], n * sizeof (*sl));
		vmem_free(tw->tw_slot[s],
		    tw->tw_slotcap[s] * sizeof (*sl));
		tw->tw_slot[s] = sl;
		tw->tw_slotcap[s] = ncap;
	}
}

/*
 * Drop what falls outside the partition after dsl_clonedup_split()
 * halved it.  dcl_lock is held.
 */
void
dsl_clonedup_table_trim(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;
	zfs_btree_index_t idx;
	uint64_t lo;
	uint64_t bits;
	uint64_t hi;
	void *x;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return;
	tw = dct_tw(dcl);
	dct_span(dcl, &lo, &bits);
	hi = dct_hi(lo, bits);
	for (int s = 0; s < DCT_NSUB; s++) {
		dsl_clonedup_telem_t *el = tw->tw_elem[s];
		uint64_t n = tw->tw_nelem[s];
		uint64_t a = 0;
		uint64_t b;
		uint64_t k = 0;

		while (a < n && el[a].dtl_key < lo)
			a++;
		b = a;
		while (b < n && el[b].dtl_key <= hi)
			b++;
		if (a > 0 && b > a)
			memmove(el, el + a, (b - a) * sizeof (*el));
		tw->tw_nelem[s] = b - a;
		for (uint64_t i = 0; i < tw->tw_nslot[s]; i++) {
			dsl_clonedup_tslot_t *sl = &tw->tw_slot[s][i];

			if (sl->dts_elem < a || sl->dts_elem >= b)
				continue;
			tw->tw_slot[s][k] = *sl;
			tw->tw_slot[s][k].dts_elem -= a;
			k++;
		}
		tw->tw_nslot[s] = k;
		dct_shrink(tw, s);
	}
	for (int t = 0; t < 2; t++) {
		zfs_btree_t *bt = t == 0 ? &tw->tw_spill :
		    &tw->tw_cand;

		while ((x = zfs_btree_first(bt, &idx)) != NULL &&
		    *(uint64_t *)x < lo)
			zfs_btree_remove_idx(bt, &idx);
		while ((x = zfs_btree_last(bt, &idx)) != NULL &&
		    *(uint64_t *)x > hi)
			zfs_btree_remove_idx(bt, &idx);
	}
	dct_mem_sync(dcl);
}

/*
 * A group the apply decided, named by the survivor it settled on.
 * dcl_lock is not held.
 */
void
dsl_clonedup_table_group(dsl_clonedup_t *dcl, uint64_t gen,
    uint64_t key, uint64_t prop, const dsl_clonedup_src_t *src)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tcand_t c;
	dsl_clonedup_tcand_t *old;
	zfs_btree_index_t where;
	int64_t lbirth;

	if (dcl->dcl_tbl == NULL)
		return;
	/* a receive's pass keeps its groups for after its snapshot */
	if (dcl->dcl_recv_os != NULL) {
		dsl_clonedup_recv_group(dcl, key, prop, src);
		return;
	}
	tw = dct_tw(dcl);
	if (!tw->tw_active || tw->tw_epoch !=
	    dcl->dcl_tbl->dtb_epoch || (src->dcs_flags &
	    DCE_F_REMOVED))
		return;
	lbirth = (int64_t)src->dcs_birth + src->dcs_lboff;
	if (src->dcs_lboff == DCE_LBOFF_NONE || lbirth <= 0 ||
	    (uint64_t)lbirth > DCT_LBIRTH_MAX ||
	    src->dcs_object > DCT_OBJ_MAX ||
	    src->dcs_blkid > DCT_BLKID_MAX) {
		DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
		return;
	}
	memset(&c, 0, sizeof (c));
	c.dtc_ent.dte_w[0] = key;
	c.dtc_ent.dte_w[1] = src->dcs_object |
	    (dct_prop16(prop) << DCT_OBJ_BITS);
	c.dtc_ent.dte_w[2] = src->dcs_blkid;
	if (src->dcs_flags & DCE_F_SNAPHELD)
		c.dtc_ent.dte_w[2] |= DCT_W2_SNAPHELD;
	if (!DVA_GET_GANG(&src->dcs_dva))
		c.dtc_ent.dte_w[2] |= DCT_W2_NOGANG;
	if (src->dcs_flags & DCE_F_SPECIAL)
		c.dtc_ent.dte_w[2] |= DCT_W2_SPECIAL;
	c.dtc_ent.dte_w[3] = (uint64_t)lbirth;
	c.dtc_objset = src->dcs_objset;
	c.dtc_prop = prop;
	c.dtc_dva = src->dcs_dva;
	c.dtc_birth = src->dcs_birth;

	mutex_enter(&dcl->dcl_lock);
	if (gen != dcl->dcl_gen || !dsl_clonedup_table_active(dcl)) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	old = zfs_btree_find(&tw->tw_cand, &c, &where);
	if (old == NULL) {
		zfs_btree_add_idx(&tw->tw_cand, &c, &where);
		dct_mem_sync(dcl);
	} else if (dct_better(&c.dtc_ent, &old->dtc_ent)) {
		*old = c;
	}
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Writing.  The zthr fills 16 KiB blocks per segment and queues them
 * in chunks.  A chunk's sync task allocates the segment and its
 * fence on first use, puts both on the pending ZAP and writes the
 * blocks.  The last sync task installs the segments.
 */
/*
 * A segment being written.  Queued blocks hold a reference, so a sync
 * task the zthr stopped waiting for still finds it.
 */
typedef struct dct_bld {
	list_node_t	b_node;
	uint64_t	b_refs;
	uint64_t	b_policy;
	uint64_t	b_count;
	uint64_t	b_nblk;
	uint64_t	b_seg;		/* set by the sync task */
	uint64_t	b_fence;
	dsl_clonedup_tent_t *b_blk;
	uint_t		b_inblk;
	uint64_t	*b_fencev;
	uint64_t	b_fencecap;
	boolean_t	b_done;		/* finished */
} dct_bld_t;

typedef struct dct_item {
	list_node_t	it_node;
	dct_bld_t	*it_bld;
	boolean_t	it_fence;
	uint64_t	it_off;
	uint64_t	it_len;
	void		*it_data;
	uint64_t	it_alloc;
} dct_item_t;

typedef struct dct_chunk {
	dsl_clonedup_t	*c_dcl;
	uint64_t	c_epoch;
	uint64_t	c_bytes;	/* in dcl_mem_used */
	const char	*c_pending;	/* ZAP of the new objects */
	boolean_t	c_ext;		/* a receive's */
	list_t		c_items;
} dct_chunk_t;

/*
 * A run's writer works for the zthr.  A receive's writer has its own
 * epoch and its own pending ZAP, so a run's cleanup never retires the
 * objects a receive is writing.  So does the zthr's base rewrite,
 * which writes as a receive does but stops as the zthr does.
 */
typedef struct dct_wtxg {
	uint64_t	f_txg;
	uint64_t	f_bytes;
} dct_wtxg_t;

typedef struct dct_writer {
	dsl_clonedup_t	*w_dcl;
	zthr_t		*w_zthr;
	boolean_t	w_recv;
	boolean_t	w_bg;		/* and the zthr's rewrite */
	uint64_t	w_epoch;
	dct_chunk_t	*w_cur;
	uint64_t	w_prev_txg;
	uint64_t	w_limit;	/* bytes a txg takes */
	uint64_t	w_chunk;	/* bytes a chunk holds */
	uint64_t	w_mem;		/* bytes in unsynced txgs */
	uint64_t	w_copies;
	dct_wtxg_t	w_fl[TXG_SIZE];	/* what each txg took */
	uint64_t	w_waits;	/* turnovers it waited for */
	uint64_t	w_most;		/* most one txg took */
	uint64_t	w_bytes;	/* all it sent */
	int		w_err;
	list_t		w_blds;
} dct_writer_t;

static boolean_t
dct_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	if (zthr != NULL && zthr_iscurthread(zthr) &&
	    zthr_iscancelled(zthr))
		return (B_TRUE);
	if (spa_shutting_down(spa) || spa_suspended(spa))
		return (B_TRUE);
	if (!tw->tw_active || tw->tw_epoch !=
	    dcl->dcl_tbl->dtb_epoch || spa->spa_clonedup_table ==
	    ZPOOL_CLONEDUP_TABLE_OFF)
		return (B_TRUE);
	return (B_FALSE);
}

static dct_chunk_t *
dct_chunk_new(dct_writer_t *w)
{
	dct_chunk_t *c = kmem_zalloc(sizeof (*c), KM_SLEEP);

	c->c_dcl = w->w_dcl;
	c->c_epoch = w->w_recv ? w->w_epoch :
	    dct_tw(w->w_dcl)->tw_epoch;
	c->c_pending = w->w_bg ? DCT_ROOT_WPENDING : w->w_recv ?
	    DCT_ROOT_RPENDING : DCT_ROOT_PENDING;
	c->c_ext = w->w_recv;
	list_create(&c->c_items, sizeof (dct_item_t),
	    offsetof(dct_item_t, it_node));
	return (c);
}

static boolean_t dct_rw_stop(dsl_clonedup_t *dcl, zthr_t *zthr);

/* Whether a writer should stop. */
static boolean_t
dct_wstop(dct_writer_t *w)
{
	dsl_clonedup_t *dcl = w->w_dcl;
	spa_t *spa = dcl->dcl_dp->dp_spa;

	if (!w->w_recv)
		return (dct_stop(dcl, w->w_zthr));
	if (w->w_bg && dct_rw_stop(dcl, w->w_zthr))
		return (B_TRUE);
	return (spa_shutting_down(spa) || spa_suspended(spa) ||
	    !dct_epoch_ok(dcl->dcl_tbl, w->w_epoch) ||
	    spa->spa_clonedup_table == ZPOOL_CLONEDUP_TABLE_OFF ||
	    issig());
}

static void
dct_chunk_mem(dct_chunk_t *c, int64_t delta)
{
	if (c->c_ext)
		dsl_clonedup_table_mem(c->c_dcl, delta);
	else
		dct_mem_fly(c->c_dcl, delta);
}

static void
dct_bld_rele(dct_bld_t *b)
{
	if (atomic_dec_64_nv(&b->b_refs) != 0)
		return;
	if (b->b_blk != NULL)
		vmem_free(b->b_blk, DCT_BLKSZ);
	if (b->b_fencev != NULL)
		vmem_free(b->b_fencev, b->b_fencecap *
		    sizeof (uint64_t));
	kmem_free(b, sizeof (*b));
}

static void
dct_item_free(dct_item_t *it)
{
	if (it->it_data != NULL)
		vmem_free(it->it_data, it->it_alloc);
	dct_bld_rele(it->it_bld);
	kmem_free(it, sizeof (*it));
}

static void
dct_chunk_free(dct_chunk_t *c)
{
	dct_item_t *it;

	while ((it = list_remove_head(&c->c_items)) != NULL)
		dct_item_free(it);
	list_destroy(&c->c_items);
	dct_chunk_mem(c, -(int64_t)c->c_bytes);
	kmem_free(c, sizeof (*c));
}

static boolean_t
dct_epoch_ok(dsl_clonedup_tbl_t *tb, uint64_t epoch)
{
	boolean_t ok;

	mutex_enter(&tb->dtb_lock);
	ok = tb->dtb_epoch == epoch;
	mutex_exit(&tb->dtb_lock);
	return (ok);
}

static void
dct_item_write(dsl_pool_t *dp, uint64_t pending, dct_item_t *it,
    dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	dct_bld_t *b = it->it_bld;
	dnode_t *dn;

	if (b->b_seg == 0) {
		b->b_seg = dmu_object_alloc(mos, DMU_OTN_UINT64_DATA,
		    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
		b->b_fence = dmu_object_alloc(mos,
		    DMU_OTN_UINT64_METADATA, DCT_BLKSZ, DMU_OT_NONE,
		    0, tx);
		VERIFY0(zap_add_int(mos, pending, b->b_seg, tx));
		VERIFY0(zap_add_int(mos, pending, b->b_fence, tx));
	}
	if (it->it_fence) {
		dmu_write(mos, b->b_fence, it->it_off, it->it_len,
		    it->it_data, tx, 0);
		return;
	}
	VERIFY0(dnode_hold(mos, b->b_seg, FTAG, &dn));
	dnode_set_storage_type(dn,
	    (b->b_policy & DCT_POLICY_SPECIAL) ?
	    DMU_OTN_UINT64_METADATA : DMU_OT_NONE);
	dnode_set_storage_copies(dn,
	    (b->b_policy & DCT_POLICY_FULL) ? 0 : 1);
	VERIFY0(dmu_write_by_dnode(dn, it->it_off, it->it_len,
	    it->it_data, tx, 0));
	dnode_rele(dn, FTAG);
}

static void
dct_sync_time(dsl_clonedup_t *dcl, hrtime_t start)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t us = NSEC2USEC(gethrtime() - start);

	mutex_enter(&tb->dtb_lock);
	if (us > tb->dtb_sync_max) {
		DCL_BUMP(dcl, DCK_TABLE_SYNC_MAX_US, us -
		    tb->dtb_sync_max);
		tb->dtb_sync_max = us;
	}
	mutex_exit(&tb->dtb_lock);
}

static void
dct_chunk_sync(void *arg, dmu_tx_t *tx)
{
	dct_chunk_t *c = arg;
	dsl_clonedup_t *dcl = c->c_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	hrtime_t start = gethrtime();
	uint64_t root;
	uint64_t pending = 0;
	uint64_t bytes = 0;
	dct_item_t *it;

	if (dct_epoch_ok(dcl->dcl_tbl, c->c_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0)
		pending = dct_get(mos, root, c->c_pending);
	while ((it = list_remove_head(&c->c_items)) != NULL) {
		if (pending != 0) {
			dct_item_write(dp, pending, it, tx);
			bytes += it->it_len;
		}
		dct_item_free(it);
	}
	DCL_BUMP(dcl, DCK_TABLE_BYTES, bytes);
	dct_sync_time(dcl, start);
	list_destroy(&c->c_items);
	dct_chunk_mem(c, -(int64_t)c->c_bytes);
	kmem_free(c, sizeof (*c));
}

/* Objects a stopped write left on the pending ZAP go to freeing. */
static void
dct_cleanup_sync(void *arg, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = arg;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;

	if (dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DISCARD) != 0)
		return;
	dct_retire_all(dp, root, dct_get(mos, root, DCT_ROOT_PENDING),
	    0, tx);
}

/*
 * Hand a sync task to the open txg, and say which txg that is.  A
 * suspended pool takes none.
 */
static int
dct_dispatch(dsl_pool_t *dp, dsl_syncfunc_t *func, void *arg,
    uint64_t *txgp)
{
	dmu_tx_t *tx;
	int err;

	if (spa_suspended(dp->dp_spa))
		return (SET_ERROR(ESHUTDOWN));
	tx = dmu_tx_create_dd(dp->dp_mos_dir);
	err = dmu_tx_assign(tx, DMU_TX_WAIT);
	if (err != 0) {
		dmu_tx_abort(tx);
		return (err);
	}
	*txgp = dmu_tx_get_txg(tx);
	dsl_sync_task_nowait(dp, func, arg, tx);
	dmu_tx_commit(tx);
	return (0);
}

static boolean_t dct_cancelled(zthr_t *zthr);

/*
 * Wait for txg to sync without closing it early: nap until it is no
 * longer open, which it does on its own by time or by dirty data,
 * then wait for its sync.  A suspended pool ends the wait, and so do
 * a cancel of zthr and a stop of w's writer, when given.
 */
static int
dct_wait_w(dsl_clonedup_t *dcl, dct_writer_t *w, zthr_t *zthr,
    uint64_t txg)
{
	dsl_pool_t *dp = dcl->dcl_dp;

	if (txg == 0)
		return (0);
	while (atomic_load_64(&dp->dp_tx.tx_open_txg) <= txg) {
		if (w != NULL && dct_wstop(w))
			return (SET_ERROR(EINTR));
		if (dct_cancelled(zthr))
			return (SET_ERROR(EINTR));
		if (spa_suspended(dp->dp_spa))
			return (SET_ERROR(ESHUTDOWN));
		delay(MAX(1, MSEC_TO_TICK(10)));
	}
	return (txg_wait_synced_flags(dp, txg, TXG_WAIT_SUSPEND));
}

static int
dct_wait(dsl_clonedup_t *dcl, zthr_t *zthr, uint64_t txg)
{
	return (dct_wait_w(dcl, NULL, zthr, txg));
}

/*
 * Room for a chunk of bytes.  A writer waits until the open txg
 * holds less than w_limit of its bytes, and a run's writer also
 * until its unsynced txgs hold less than w_mem, and the txgs turn
 * over on their own.  So a receive's write waits only where it
 * passes w_limit, see dct_append().  Neither writes into the pool's
 * slop space: the used bytes, and every copy of what this writer
 * has not synced yet, fences included, stay under what
 * dsl_pool_unreserved_space() allows.
 */
static int
dct_room(dct_writer_t *w, uint64_t bytes)
{
	dsl_pool_t *dp = w->w_dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	boolean_t waited = B_FALSE;
	uint64_t fly;
	uint64_t quota;
	uint64_t used;

	for (;;) {
		uint64_t synced = spa_last_synced_txg(spa);
		uint64_t open =
		    atomic_load_64(&dp->dp_tx.tx_open_txg);
		uint64_t here = 0;

		fly = 0;
		for (int i = 0; i < TXG_SIZE; i++) {
			if (w->w_fl[i].f_txg > synced)
				fly += w->w_fl[i].f_bytes;
			if (w->w_fl[i].f_txg == open)
				here = w->w_fl[i].f_bytes;
		}
		if ((here == 0 || here + bytes <= w->w_limit) &&
		    (w->w_recv || fly == 0 ||
		    fly + bytes <= w->w_mem))
			break;
		if (dct_wstop(w))
			return (SET_ERROR(EINTR));
		if (!waited) {
			waited = B_TRUE;
			w->w_waits++;
		}
		delay(MAX(1, MSEC_TO_TICK(10)));
	}
	/* a stop that came while the loop waited */
	if (dct_wstop(w))
		return (SET_ERROR(EINTR));
	quota = dsl_pool_unreserved_space(dp, ZFS_SPACE_CHECK_NORMAL);
	used = dsl_dir_phys(dp->dp_root_dir)->dd_used_bytes;
	if (used + (fly + bytes) * (w->w_copies + 1) > quota) {
		zfs_dbgmsg("clonedup: %s: no room for the table's "
		    "next %llu bytes", spa_name(spa),
		    (u_longlong_t)bytes);
		return (SET_ERROR(ENOSPC));
	}
	return (0);
}

/*
 * The writer's limits, from what the cap leaves, or for a receive
 * what is left of the share of sends and receives: one chunk fills
 * while unsynced txgs hold up to two more.
 */
static void
dct_wlimits(dct_writer_t *w, uint64_t policy)
{
	dsl_clonedup_t *dcl = w->w_dcl;
	uint64_t all;
	uint64_t left;

	dct_mem_free(dcl, &all, &left);
	if (!w->w_recv)
		left = all;

	w->w_copies = (policy & DCT_POLICY_FULL) ?
	    spa_max_replication(dcl->dcl_dp->dp_spa) : 1;
	w->w_limit = MAX(DCT_BLKSZ, zfs_clonedup_table_txg_bytes) /
	    w->w_copies;
	w->w_chunk = MIN(w->w_limit, MAX(DCT_CHUNK_MIN, left / 4));
	w->w_mem = MAX(2 * w->w_chunk, left / 2);
}

/* Send the chunk being filled, once there is room for it. */
static void
dct_push(dct_writer_t *w)
{
	dsl_clonedup_t *dcl = w->w_dcl;
	dct_chunk_t *c = w->w_cur;
	dct_wtxg_t *f;
	uint64_t txg = 0;
	uint64_t bytes;

	w->w_cur = NULL;
	if (c == NULL)
		return;
	if (w->w_err == 0) {
		if (zfs_clonedup_table_delay_ms != 0) {
			zfs_dbgmsg("clonedup: a %s's table write "
			    "waits before its chunk", w->w_bg ?
			    "rewrite" : w->w_recv ? "receive" :
			    "run");
		}
		for (uint_t ms = 0; ms <
		    zfs_clonedup_table_delay_ms && !dct_wstop(w);
		    ms += 10)
			delay(MAX(1, MSEC_TO_TICK(10)));
		if (dct_wstop(w))
			w->w_err = SET_ERROR(EINTR);
	}
	if (w->w_err == 0 && list_is_empty(&c->c_items)) {
		dct_chunk_free(c);
		return;
	}
	/* the sync task may free c as soon as it is handed over */
	bytes = c->c_bytes;
	if (w->w_err == 0)
		w->w_err = dct_room(w, bytes);
	if (w->w_err == 0)
		w->w_err = dct_dispatch(dcl->dcl_dp, dct_chunk_sync,
		    c, &txg);
	if (w->w_err != 0) {
		dct_chunk_free(c);
		return;
	}
	f = &w->w_fl[txg & TXG_MASK];
	if (f->f_txg != txg) {
		f->f_txg = txg;
		f->f_bytes = 0;
	}
	f->f_bytes += bytes;
	w->w_most = MAX(w->w_most, f->f_bytes);
	w->w_bytes += bytes;
	w->w_prev_txg = txg;
}

/* Wait until every chunk sent has synced. */
static int
dct_drain(dct_writer_t *w)
{
	if (w->w_err == 0)
		w->w_err = dct_wait_w(w->w_dcl, w, NULL,
		    w->w_prev_txg);
	return (w->w_err);
}

static void
dct_queue(dct_writer_t *w, dct_bld_t *b, boolean_t fence,
    uint64_t off, uint64_t len, void *data, uint64_t alloc)
{
	dct_item_t *it = kmem_zalloc(sizeof (*it), KM_SLEEP);

	atomic_inc_64(&b->b_refs);
	it->it_bld = b;
	it->it_fence = fence;
	it->it_off = off;
	it->it_len = len;
	it->it_data = data;
	it->it_alloc = alloc;
	if (w->w_err != 0) {
		dct_item_free(it);
		return;
	}
	if (w->w_cur == NULL)
		w->w_cur = dct_chunk_new(w);
	list_insert_tail(&w->w_cur->c_items, it);
	w->w_cur->c_bytes += alloc;
	dct_chunk_mem(w->w_cur, alloc);
	if (w->w_cur->c_bytes >= w->w_chunk)
		dct_push(w);
}

static dct_bld_t *
dct_bld_new(dct_writer_t *w, uint64_t policy)
{
	dct_bld_t *b = kmem_zalloc(sizeof (*b), KM_SLEEP);

	b->b_refs = 1;
	b->b_policy = policy;
	list_insert_tail(&w->w_blds, b);
	return (b);
}

/* Fence slots a builder starts with.  It doubles them when full. */
#define	DCT_FENCE_MIN		64

static void
dct_bld_put(dct_writer_t *w, dct_bld_t *b,
    const dsl_clonedup_tent_t *e)
{
	if (b->b_blk == NULL)
		b->b_blk = vmem_zalloc(DCT_BLKSZ, KM_SLEEP);
	if (b->b_inblk == 0) {
		if (b->b_nblk == b->b_fencecap) {
			uint64_t ncap = MAX(DCT_FENCE_MIN,
			    b->b_fencecap * 2);
			uint64_t *nf = vmem_alloc(ncap * sizeof (*nf),
			    KM_SLEEP);

			if (b->b_fencev != NULL) {
				memcpy(nf, b->b_fencev,
				    b->b_nblk * sizeof (*nf));
				vmem_free(b->b_fencev,
				    b->b_fencecap * sizeof (*nf));
			}
			b->b_fencev = nf;
			b->b_fencecap = ncap;
		}
		b->b_fencev[b->b_nblk] = DCT_KEY(e);
	}
	b->b_blk[b->b_inblk] = *e;
	b->b_blk[b->b_inblk].dte_w[2] &= DCT_W2_DISK;
	b->b_inblk++;
	b->b_count++;
	if (b->b_inblk == DCT_PER_BLK) {
		dct_queue(w, b, B_FALSE, b->b_nblk << DCT_BLKSHIFT,
		    DCT_BLKSZ, b->b_blk, DCT_BLKSZ);
		b->b_blk = NULL;
		b->b_inblk = 0;
		b->b_nblk++;
	}
}

static void
dct_bld_finish(dct_writer_t *w, dct_bld_t *b)
{
	if (b == NULL || b->b_done)
		return;
	b->b_done = B_TRUE;
	if (b->b_inblk > 0) {
		dct_queue(w, b, B_FALSE, b->b_nblk << DCT_BLKSHIFT,
		    b->b_inblk * sizeof (dsl_clonedup_tent_t),
		    b->b_blk, DCT_BLKSZ);
		b->b_blk = NULL;
		b->b_inblk = 0;
		b->b_nblk++;
	}
	if (b->b_count > 0) {
		dct_queue(w, b, B_TRUE, 0, b->b_nblk *
		    sizeof (uint64_t), b->b_fencev, b->b_fencecap *
		    sizeof (uint64_t));
		b->b_fencev = NULL;
		b->b_fencecap = 0;
	}
}

/*
 * Bytes a builder of n entries queues, as dct_bld_put() and
 * dct_bld_finish() allocate them: a whole block for each DCT_PER_BLK
 * entries and one for the rest, and the fence at the capacity it grew
 * to.  dct_room() counts the same bytes.
 */
static uint64_t
dct_bld_bytes(uint64_t n)
{
	uint64_t nblk = howmany(n, DCT_PER_BLK);
	uint64_t cap = DCT_FENCE_MIN;

	if (n == 0)
		return (0);
	while (cap < nblk)
		cap *= 2;
	return (nblk * DCT_BLKSZ + cap * sizeof (uint64_t));
}

static void
dct_bld_free_all(dct_writer_t *w)
{
	dct_bld_t *b;

	while ((b = list_remove_head(&w->w_blds)) != NULL)
		dct_bld_rele(b);
	list_destroy(&w->w_blds);
}

/*
 * The install.  It replaces the input records with the new ones,
 * takes the new objects off pending, retires what nothing names any
 * more, and writes the dictionary.  Readers see the old generation
 * or the new one.
 */
typedef struct dct_install {
	dsl_clonedup_t	*di_dcl;
	uint64_t	di_epoch;
	dsl_clonedup_range_t *di_old;
	uint64_t	di_nold;
	dsl_clonedup_range_t *di_new;
	uint64_t	di_nnew;
	uint64_t	*di_retire;
	uint64_t	di_nretire;
	uint64_t	*di_objs;	/* to take off pending */
	uint64_t	di_nobjs;
	int64_t		di_delta[DCT_NSUB];
	uint_t		di_nout;
	uint64_t	di_count;
	dsl_clonedup_tlin_phys_t *di_lins;	/* records to write */
	uint64_t	*di_linidx;	/* and their lineages */
	uint64_t	di_nlins;
	uint64_t	di_nlin;	/* the dictionary's count */
	uint64_t	di_rgen;	/* the view's dtb_rgen */
	uint64_t	di_seq;		/* tw_install_seq to go in */
} dct_install_t;

static void dct_install_free(dct_install_t *di);

static void
dct_install_sync(void *arg, dmu_tx_t *tx)
{
	dct_install_t *di = arg;
	dsl_clonedup_t *dcl = di->di_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	hrtime_t start = gethrtime();
	char name[24];
	uint64_t ent[DCT_NSUB];
	uint64_t root;
	uint64_t ranges;
	uint64_t pending;
	uint64_t dict;
	uint64_t gen;
	boolean_t ok;

	if (!dct_epoch_ok(tb, di->di_epoch) ||
	    dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_DISCARD) != 0) {
		dct_install_free(di);
		return;
	}
	/*
	 * A run that ended meanwhile no longer owns the dictionary's
	 * end, and records changed since the view would be lost.  A
	 * zthr that stopped waiting for this install has given up on
	 * it.  One that goes in says so under dcl_lock, so the zthr
	 * knows which happened.
	 */
	mutex_enter(&tb->dtb_lock);
	ok = tb->dtb_rgen == di->di_rgen;
	mutex_exit(&tb->dtb_lock);
	mutex_enter(&dcl->dcl_lock);
	if (ok && dct_tw(dcl)->tw_active &&
	    di->di_seq == dct_tw(dcl)->tw_install_seq)
		dct_tw(dcl)->tw_install_ok = B_TRUE;
	else
		ok = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	if (!ok) {
		zfs_dbgmsg("clonedup: %s: a run's table install "
		    "found the table changed, and was dropped",
		    spa_name(dp->dp_spa));
		dct_install_free(di);
		return;
	}
	ranges = dct_get(mos, root, DCT_ROOT_RANGES);
	pending = dct_get(mos, root, DCT_ROOT_PENDING);
	dict = dct_get(mos, root, DCT_ROOT_DICT);
	for (uint64_t i = 0; dict != 0 && i < di->di_nlins; i++) {
		dmu_write(mos, dict, di->di_linidx[i] *
		    sizeof (dsl_clonedup_tlin_phys_t),
		    sizeof (dsl_clonedup_tlin_phys_t),
		    &di->di_lins[i], tx, 0);
	}
	if (di->di_nlin > dct_get(mos, root, DCT_ROOT_LINEAGES))
		dct_set(mos, root, DCT_ROOT_LINEAGES, di->di_nlin,
		    tx);
	for (uint64_t i = 0; i < di->di_nobjs; i++)
		(void) zap_remove_int(mos, pending, di->di_objs[i],
		    tx);
	for (uint64_t i = 0; i < di->di_nold; i++) {
		dct_range_name(di->di_old[i].dcr_lo, name,
		    sizeof (name));
		(void) zap_remove(mos, ranges, name, tx);
	}
	for (uint64_t i = 0; i < di->di_nnew; i++) {
		dct_range_name(di->di_new[i].dcr_lo, name,
		    sizeof (name));
		VERIFY0(zap_update(mos, ranges, name,
		    sizeof (uint64_t), DCT_RANGE_WORDS,
		    &di->di_new[i], tx));
	}
	dct_rgen_bump(tb);
	gen = dct_gen_bump(tb, mos, root, tx);
	for (uint64_t i = 0; i < di->di_nretire; i++)
		dct_retire(mos, root, di->di_retire[i], gen, tx);
	if (di->di_nretire > 0) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_freeing = B_TRUE;
		mutex_exit(&tb->dtb_lock);
	}
	dct_entries_get(mos, root, ent);
	for (int s = 0; s < DCT_NSUB; s++) {
		if (di->di_delta[s] < 0 &&
		    (uint64_t)-di->di_delta[s] > ent[s])
			ent[s] = 0;
		else
			ent[s] += di->di_delta[s];
	}
	dct_entries_set(mos, root, ent, tx);
	dct_set(mos, root, DCT_ROOT_TXG, tx->tx_txg, tx);
	dct_sync_time(dcl, start);
	dct_install_free(di);
}

/*
 * The TABLE phase.
 */
typedef struct dct_out {
	uint64_t	o_lo;
	uint64_t	o_bits;
	int64_t		o_in;		/* its input record, or -1 */
	boolean_t	o_overlay;	/* an overlay over its base */
	dct_bld_t	*o_bld[DCT_NSUB];	/* made when used */
	uint64_t	o_entries[DCT_NSUB];
	uint64_t	o_rehome;
	uint64_t	o_added;	/* keys it adds */
} dct_out_t;

typedef struct dct_merge {
	dsl_clonedup_t	*m_dcl;
	dsl_clonedup_tw_t *m_tw;
	dct_writer_t	m_w;
	uint64_t	m_lo;		/* the partition */
	uint64_t	m_bits;
	boolean_t	m_overlay;	/* write an overlay */
	boolean_t	m_base;		/* read the base */
	boolean_t	m_verdicts;	/* the walk judged entries */
	const dsl_clonedup_range_t *m_in;
	uint64_t	m_nin;
	uint64_t	m_cbits;	/* container's bits */
	const dsl_clonedup_tview_t *m_v;	/* for its log */
	uint64_t	m_clo;		/* the keys the inputs hold */
	uint64_t	m_chi;
	dct_out_t	*m_out;
	uint_t		m_nout;
	uint_t		m_ocap;		/* m_out's room */
	int		m_olast;	/* the last key's output */
	/* a record per input record, see dct_route_per() */
	boolean_t	m_per;
	boolean_t	*m_rovl;	/* each input's o_overlay */
	uint64_t	m_ri;		/* the input routed last */
	uint64_t	m_vi[DCT_NSUB];
	uint64_t	m_added;
	uint64_t	m_dropped;
	uint64_t	m_set;
	uint64_t	m_moved;
} dct_merge_t;

#define	DJ_DROP		0
#define	DJ_KEEP		1

/* The element the walk filled for entry e, if any. */
static dsl_clonedup_telem_t *
dct_verdict(dct_merge_t *m, int s, const dsl_clonedup_tent_t *e,
    uint64_t *idxp)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	dsl_clonedup_telem_t *el = tw->tw_elem[s];
	uint64_t n = tw->tw_nelem[s];
	uint64_t *vi = &m->m_vi[s];

	if (!m->m_verdicts)
		return (NULL);
	while (*vi < n && el[*vi].dtl_key < DCT_KEY(e))
		(*vi)++;
	if (*vi < n && el[*vi].dtl_key == DCT_KEY(e) &&
	    (el[*vi].dtl_word & DTL_DIGEST_MASK) ==
	    dct_digest_ent(e)) {
		*idxp = *vi;
		return (&el[(*vi)++]);
	}
	return (NULL);
}

/*
 * What becomes of entry e of sub-table s.  *subp is where it goes.
 */
static int
dct_judge(dct_merge_t *m, int s, const dsl_clonedup_tent_t *e,
    dsl_clonedup_tent_t *out, int *subp)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	dsl_clonedup_telem_t *v;
	dsl_clonedup_tslot_t *sl;
	uint64_t vidx = 0;
	uint64_t w;
	uint64_t cnt;
	boolean_t alive = dct_lin_alive(tw, DCT_LINEAGE(e));

	*out = *e;
	*subp = s;
	if (DCT_LINEAGE(e) >= tw->tw_nlin)
		return (DJ_DROP);
	v = dct_verdict(m, s, e, &vidx);
	if (v == NULL)
		return (DJ_KEEP);
	w = v->dtl_word;
	cnt = (w & DTL_COUNT_MASK) >> DTL_COUNT_SHIFT;
	/* the BRT shares no copy of it now either */
	if (s == DCT_SHARED && cnt < 2) {
		if (!tw->tw_all)
			return (DJ_DROP);
		*subp = DCT_UNSHARED;
	}
	if (e->dte_w[2] & DCT_W2_REHOME) {
		sl = (w & DTL_SLOT) ? dct_slot_find(tw, s, vidx) :
		    NULL;
		if (sl == NULL || !(sl->dts_best.dte_w[2] &
		    DCT_W2_FOUND))
			return (DJ_DROP);
		*out = sl->dts_best;
		m->m_moved++;
		return (DJ_KEEP);
	}
	if (cnt == 0)
		return (DJ_DROP);
	if (!(w & DTL_LIVE) || !alive ||
	    (!(w & DTL_PSNAP) && (w & DTL_ELSEWHERE))) {
		out->dte_w[2] |= DCT_W2_REHOME;
		m->m_set++;
		return (DJ_KEEP);
	}
	if (w & DTL_PSNAP)
		out->dte_w[2] |= DCT_W2_SNAPHELD;
	else
		out->dte_w[2] &= ~DCT_W2_SNAPHELD;
	return (DJ_KEEP);
}

/*
 * The output of key when each input record keeps its bounds: the
 * record that holds key, or else the largest aligned range in the
 * partition that holds key and no record.  An output is made when
 * its first key comes, and keys come in order, so a key the last
 * output does not hold goes to a new one.  UINT_MAX for a key
 * outside the partition, which no caller passes.
 */
static uint_t
dct_route_per(dct_merge_t *m, uint64_t key)
{
	const dsl_clonedup_range_t *r = m->m_in;
	uint64_t ga = m->m_lo;
	uint64_t gb = dct_hi(m->m_lo, m->m_bits);
	uint64_t lo = key;
	uint64_t bits = 64;
	boolean_t rec;
	dct_out_t *o;

	if (m->m_nout > 0) {
		o = &m->m_out[m->m_nout - 1];
		if (dct_in(key, o->o_lo, o->o_bits))
			return (m->m_nout - 1);
	}
	if (!dct_in(key, m->m_lo, m->m_bits))
		return (UINT_MAX);
	while (m->m_ri < m->m_nin && dct_hi(r[m->m_ri].dcr_lo,
	    r[m->m_ri].dcr_bits) < key)
		m->m_ri++;
	rec = m->m_ri < m->m_nin && r[m->m_ri].dcr_lo <= key;
	if (rec) {
		lo = r[m->m_ri].dcr_lo;
		bits = r[m->m_ri].dcr_bits;
	} else {
		if (m->m_ri > 0) {
			ga = dct_hi(r[m->m_ri - 1].dcr_lo,
			    r[m->m_ri - 1].dcr_bits) + 1;
		}
		if (m->m_ri < m->m_nin)
			gb = r[m->m_ri].dcr_lo - 1;
		while (bits > m->m_bits) {
			uint64_t plo = key &
			    ~(UINT64_MAX >> (bits - 1));

			if (plo < ga || dct_hi(plo, bits - 1) > gb)
				break;
			lo = plo;
			bits--;
		}
	}
	if (m->m_nout == m->m_ocap) {
		uint_t ncap = MAX(16, m->m_ocap * 2);
		dct_out_t *no = kmem_zalloc(ncap * sizeof (*no),
		    KM_SLEEP);

		if (m->m_out != NULL) {
			memcpy(no, m->m_out,
			    m->m_nout * sizeof (*no));
			kmem_free(m->m_out,
			    m->m_ocap * sizeof (*no));
		}
		m->m_out = no;
		m->m_ocap = ncap;
	}
	o = &m->m_out[m->m_nout];
	memset(o, 0, sizeof (*o));
	o->o_lo = lo;
	o->o_bits = bits;
	o->o_in = rec ? (int64_t)m->m_ri : -1;
	o->o_overlay = rec && m->m_rovl[m->m_ri];
	return (m->m_nout++);
}

/*
 * Which output record a key goes to.  Each output takes a run of
 * keys, so once a key goes to another one, the builders of the one
 * before are finished, and hold no block while the rest is merged.
 */
static dct_out_t *
dct_route(dct_merge_t *m, uint64_t key)
{
	uint_t i;

	if (m->m_per) {
		i = dct_route_per(m, key);
		if (i == UINT_MAX)
			return (NULL);
	} else if (m->m_nout == 1 ||
	    dct_in(key, m->m_lo, m->m_bits)) {
		i = 0;
	} else {
		/* the first bit that differs names the sibling */
		uint64_t t = 65 - highbit64(key ^ m->m_lo);

		ASSERT3U(t, >, m->m_cbits);
		ASSERT3U(t, <=, m->m_bits);
		i = t - m->m_cbits;
	}
	if (m->m_olast >= 0 && (uint_t)m->m_olast != i) {
		for (int s = 0; s < DCT_NSUB; s++) {
			dct_bld_finish(&m->m_w,
			    m->m_out[m->m_olast].o_bld[s]);
		}
	}
	m->m_olast = i;
	return (&m->m_out[i]);
}

static dct_bld_t *
dct_out_bld(dct_merge_t *m, dct_out_t *o, int s)
{
	if (o->o_bld[s] == NULL) {
		o->o_bld[s] = dct_bld_new(&m->m_w,
		    m->m_tw->tw_policy);
	}
	return (o->o_bld[s]);
}

static void
dct_emit(dct_merge_t *m, dct_out_t *o, int s,
    const dsl_clonedup_tent_t *fin, const dct_kv_t *kv)
{
	dsl_clonedup_tent_t tomb;

	if (o == NULL)
		return;
	if (!o->o_overlay) {
		if (fin == NULL)
			return;
		dct_bld_put(&m->m_w, dct_out_bld(m, o, s), fin);
		o->o_entries[s]++;
		if (fin->dte_w[2] & DCT_W2_REHOME)
			o->o_rehome++;
		return;
	}
	if (fin != NULL) {
		o->o_entries[s]++;
		if (fin->dte_w[2] & DCT_W2_REHOME)
			o->o_rehome++;
	}
	if (m->m_base) {
		if (fin != NULL && kv != NULL && kv->kv_base_ok &&
		    dct_eq(fin, &kv->kv_base))
			return;
		if (fin == NULL && (kv == NULL || !kv->kv_base_ok))
			return;
	} else if (fin == NULL && (kv == NULL || (!kv->kv_ovl_ok &&
	    !kv->kv_log_ok))) {
		return;
	}
	if (fin != NULL) {
		dct_bld_put(&m->m_w, dct_out_bld(m, o, s), fin);
		return;
	}
	tomb = kv->kv_base_ok ? kv->kv_base : kv->kv_ovl_ok ?
	    kv->kv_ovl : kv->kv_log;
	tomb.dte_w[2] = DCT_W2_TOMB;
	tomb.dte_w[3] = 0;
	tomb.dte_w[1] &= ~DCT_OBJ_MAX;
	dct_bld_put(&m->m_w, dct_out_bld(m, o, s), &tomb);
}

/*
 * One key in the partition.  A group's pick replaces the old entry
 * unless that one is live, snapshot-held and in a live lineage.  A
 * spilled place adds an entry for a key the table lacks, and moves
 * an unshared entry the BRT now shares into the shared sub-table.
 */
static void
dct_merge_key(dct_merge_t *m, dct_out_t *o, dct_kv_t *kv,
    dsl_clonedup_tcand_t *cand, dsl_clonedup_tent_t *spill)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	dsl_clonedup_tent_t out[DCT_NSUB];
	dsl_clonedup_tent_t fin[DCT_NSUB];
	boolean_t have[DCT_NSUB] = { B_FALSE, B_FALSE };
	boolean_t had = B_FALSE;
	int sub;

	memset(out, 0, sizeof (out));
	memset(fin, 0, sizeof (fin));

	for (int s = 0; s < DCT_NSUB; s++) {
		int r;

		if (kv[s].kv_fin_ok)
			had = B_TRUE;
		if (!kv[s].kv_fin_ok || tw->tw_fresh)
			continue;
		r = dct_judge(m, s, &kv[s].kv_fin, &out[s], &sub);
		if (r != DJ_KEEP)
			continue;
		if (have[sub])
			continue;
		fin[sub] = out[s];
		have[sub] = B_TRUE;
	}

	if (cand != NULL) {
		boolean_t keep = have[DCT_SHARED] &&
		    (fin[DCT_SHARED].dte_w[2] & DCT_W2_SNAPHELD) &&
		    !(fin[DCT_SHARED].dte_w[2] & DCT_W2_REHOME) &&
		    dct_lin_alive(tw, DCT_LINEAGE(&fin[DCT_SHARED]));

		if (!keep)
			fin[DCT_SHARED] = cand->dtc_ent;
		have[DCT_SHARED] = B_TRUE;
		have[DCT_UNSHARED] = B_FALSE;
	} else if (spill != NULL) {
		if ((spill->dte_w[2] & DCT_W2_SHARED) &&
		    !have[DCT_SHARED]) {
			if (!have[DCT_UNSHARED] ||
			    (fin[DCT_UNSHARED].dte_w[2] &
			    DCT_W2_REHOME))
				fin[DCT_SHARED] = *spill;
			else
				fin[DCT_SHARED] = fin[DCT_UNSHARED];
			have[DCT_SHARED] = B_TRUE;
			have[DCT_UNSHARED] = B_FALSE;
		} else if (tw->tw_all && !have[DCT_SHARED] &&
		    !have[DCT_UNSHARED]) {
			fin[DCT_UNSHARED] = *spill;
			have[DCT_UNSHARED] = B_TRUE;
		}
	}
	if (have[DCT_SHARED])
		have[DCT_UNSHARED] = B_FALSE;

	if ((have[DCT_SHARED] || have[DCT_UNSHARED]) && !had) {
		m->m_added++;
		o->o_added++;
	}
	if (had && !have[DCT_SHARED] && !have[DCT_UNSHARED])
		m->m_dropped++;
	for (int s = 0; s < DCT_NSUB; s++)
		dct_emit(m, o, s, have[s] ? &fin[s] : NULL, &kv[s]);
}

typedef struct dct_mrun {
	dct_cur_t	mr_cu[DCT_NSUB];
	dct_kv_t	mr_head[DCT_NSUB];
	dct_kv_t	mr_kv[DCT_NSUB];
} dct_mrun_t;

static void
dct_merge_run(dct_merge_t *m, zthr_t *zthr)
{
	dsl_clonedup_t *dcl = m->m_dcl;
	dsl_clonedup_tw_t *tw = m->m_tw;
	dct_mrun_t *mr = kmem_alloc(sizeof (*mr), KM_SLEEP);
	dct_cur_t *cu = mr->mr_cu;
	dct_kv_t *head = mr->mr_head;
	boolean_t hv[DCT_NSUB];
	zfs_btree_index_t ci;
	zfs_btree_index_t si;
	dsl_clonedup_tcand_t *cand;
	dsl_clonedup_tent_t *spill;
	uint64_t n = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		const dsl_clonedup_tview_t *v = m->m_v;

		dct_cur_init(&cu[s], dcl, &tw->tw_rs, s, m->m_in,
		    m->m_nin, m->m_base);
		dct_cur_log(&cu[s], v->v_log[s], v->v_nlog[s],
		    v->v_fkey,
		    v->v_fepoch, m->m_clo, m->m_chi);
		hv[s] = dct_cur_next(&cu[s], &head[s]);
	}
	cand = zfs_btree_first(&tw->tw_cand, &ci);
	spill = zfs_btree_first(&tw->tw_spill, &si);

	for (;;) {
		const dsl_clonedup_tent_t *k = NULL;
		dsl_clonedup_tent_t key;
		dct_kv_t *kv = mr->mr_kv;
		dsl_clonedup_tcand_t *c = NULL;
		dsl_clonedup_tent_t *p = NULL;
		dct_out_t *o;

		if ((++n & 1023) == 0 && dct_stop(dcl, zthr)) {
			m->m_w.w_err = SET_ERROR(EINTR);
			break;
		}
		for (int s = 0; s < DCT_NSUB; s++) {
			if (hv[s] && (k == NULL ||
			    dct_cmp(dct_kv_key(&head[s]), k) < 0))
				k = dct_kv_key(&head[s]);
		}
		if (cand != NULL && (k == NULL ||
		    dct_cmp(&cand->dtc_ent, k) < 0))
			k = &cand->dtc_ent;
		if (spill != NULL && (k == NULL || dct_cmp(spill, k) <
		    0))
			k = spill;
		if (k == NULL)
			break;
		/* k points at a head the cursors are about to move */
		key = *k;

		memset(kv, 0, sizeof (mr->mr_kv));
		for (int s = 0; s < DCT_NSUB; s++) {
			if (hv[s] && dct_cmp(dct_kv_key(&head[s]),
			    &key) == 0) {
				kv[s] = head[s];
				hv[s] = dct_cur_next(&cu[s],
				    &head[s]);
			}
		}
		if (cand != NULL && dct_cmp(&cand->dtc_ent, &key) ==
		    0) {
			c = cand;
			cand = zfs_btree_next(&tw->tw_cand, &ci, &ci);
		}
		if (spill != NULL && dct_cmp(spill, &key) == 0) {
			p = spill;
			spill = zfs_btree_next(&tw->tw_spill, &si,
			    &si);
		}

		o = dct_route(m, DCT_KEY(&key));
		if (o == NULL)
			continue;
		if (!dct_in(DCT_KEY(&key), m->m_lo, m->m_bits)) {
			/* outside the partition: copied as it is */
			for (int s = 0; s < DCT_NSUB; s++) {
				dct_emit(m, o, s, kv[s].kv_fin_ok ?
				    &kv[s].kv_fin : NULL, &kv[s]);
			}
			continue;
		}
		dct_merge_key(m, o, kv, c, p);
	}
	for (int s = 0; s < DCT_NSUB; s++)
		dct_cur_fini(&cu[s]);
	kmem_free(mr, sizeof (*mr));
}

/*
 * Map each group's dataset to its lineage, DCT_HOLD_BATCH datasets a
 * config lock hold, and take the copy the apply used instead of a
 * pick it found stale.  A dataset destroyed since the walk gives no
 * entry.
 */
typedef struct dct_osmap {
	avl_node_t	om_node;
	uint64_t	om_objset;
	uint64_t	om_lin;
} dct_osmap_t;

static int
dct_osmap_compare(const void *a, const void *b)
{
	return (TREE_CMP(((const dct_osmap_t *)a)->om_objset,
	    ((const dct_osmap_t *)b)->om_objset));
}

/* Point group pick c at src, the copy the apply used instead. */
static void
dct_cand_take(dsl_clonedup_tcand_t *c, const dsl_clonedup_src_t *src)
{
	int64_t lb = (int64_t)src->dcs_birth + src->dcs_lboff;
	dsl_clonedup_tent_t *e = &c->dtc_ent;

	if (src->dcs_lboff == DCE_LBOFF_NONE || lb <= 0 ||
	    (uint64_t)lb > DCT_LBIRTH_MAX ||
	    src->dcs_object > DCT_OBJ_MAX ||
	    src->dcs_blkid > DCT_BLKID_MAX ||
	    (src->dcs_flags & DCE_F_REMOVED))
		return;
	e->dte_w[1] = src->dcs_object |
	    (DCT_PROP16(e) << DCT_OBJ_BITS);
	e->dte_w[2] = src->dcs_blkid;
	if (src->dcs_flags & DCE_F_SNAPHELD)
		e->dte_w[2] |= DCT_W2_SNAPHELD;
	if (!DVA_GET_GANG(&src->dcs_dva))
		e->dte_w[2] |= DCT_W2_NOGANG;
	if (src->dcs_flags & DCE_F_SPECIAL)
		e->dte_w[2] |= DCT_W2_SPECIAL;
	e->dte_w[3] = (uint64_t)lb;
	c->dtc_objset = src->dcs_objset;
	c->dtc_dva = src->dcs_dva;
	c->dtc_birth = src->dcs_birth;
}

static void
dct_cand_resolve(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	avl_tree_t map;
	zfs_btree_index_t idx;
	dsl_clonedup_tcand_t *c;
	dct_osmap_t *om;
	dct_osmap_t probe;
	void *cookie = NULL;
	uint64_t nmap = 0;
	uint64_t ndrop = 0;

	avl_create(&map, dct_osmap_compare, sizeof (dct_osmap_t),
	    offsetof(dct_osmap_t, om_node));
	for (c = zfs_btree_first(&tw->tw_cand, &idx); c != NULL;
	    c = zfs_btree_next(&tw->tw_cand, &idx, &idx)) {
		dsl_clonedup_src_t src;

		if (dsl_clonedup_table_lost(dcl, DCT_KEY(&c->dtc_ent),
		    c->dtc_prop, &c->dtc_dva, c->dtc_birth, &src))
			dct_cand_take(c, &src);
		probe.om_objset = c->dtc_objset;
		if (avl_find(&map, &probe, NULL) == NULL) {
			om = kmem_zalloc(sizeof (*om), KM_SLEEP);
			om->om_objset = c->dtc_objset;
			om->om_lin = UINT64_MAX;
			avl_add(&map, om);
			nmap++;
		}
	}

	om = avl_first(&map);
	while (om != NULL) {
		dsl_pool_config_enter(dp, FTAG);
		for (int i = 0; i < DCT_HOLD_BATCH && om !=
		    NULL; i++) {
			dsl_dataset_t *ds;

			if (dsl_dataset_hold_obj(dp, om->om_objset,
			    FTAG, &ds) == 0) {
				om->om_lin = dct_lin_of_ds(dcl, ds);
				dsl_dataset_rele(ds, FTAG);
			}
			om = AVL_NEXT(&map, om);
		}
		dsl_pool_config_exit(dp, FTAG);
	}

	for (c = zfs_btree_first(&tw->tw_cand, &idx); c != NULL;
	    c = zfs_btree_next(&tw->tw_cand, &idx, &idx)) {
		probe.om_objset = c->dtc_objset;
		om = avl_find(&map, &probe, NULL);
		if (om == NULL || om->om_lin > DCT_LINEAGE_MAX) {
			c->dtc_objset = 0;
			ndrop++;
			continue;
		}
		c->dtc_ent.dte_w[3] = DCT_LBIRTH(&c->dtc_ent) |
		    (om->om_lin << DCT_LBIRTH_BITS);
	}
	/* no dataset is object 0, so 0 marks the ones to drop */
	if (ndrop != 0) {
		dsl_clonedup_tent_t *gone = vmem_alloc(ndrop *
		    sizeof (*gone), KM_SLEEP);
		uint64_t k = 0;

		for (c = zfs_btree_first(&tw->tw_cand, &idx); c !=
		    NULL; c = zfs_btree_next(&tw->tw_cand, &idx,
		    &idx)) {
			if (c->dtc_objset == 0 && k < ndrop)
				gone[k++] = c->dtc_ent;
		}
		mutex_enter(&dcl->dcl_lock);
		for (uint64_t i = 0; i < k; i++) {
			dsl_clonedup_tcand_t pr;

			memset(&pr, 0, sizeof (pr));
			pr.dtc_ent = gone[i];
			zfs_btree_remove(&tw->tw_cand, &pr);
		}
		dct_mem_sync(dcl);
		mutex_exit(&dcl->dcl_lock);
		vmem_free(gone, ndrop * sizeof (*gone));
	}
	while ((om = avl_destroy_nodes(&map, &cookie)) != NULL)
		kmem_free(om, sizeof (*om));
	avl_destroy(&map);
	if (ndrop != 0) {
		zfs_dbgmsg("clonedup: %s: %llu of %llu datasets of "
		    "the partition's groups are gone",
		    spa_name(dp->dp_spa), (u_longlong_t)ndrop,
		    (u_longlong_t)nmap);
	}
}

/* Whether the walk says an element of sub s changes. */
static boolean_t
dct_elem_changed(int s, uint64_t w)
{
	uint64_t cnt = (w & DTL_COUNT_MASK) >> DTL_COUNT_SHIFT;

	return ((w & DTL_SLOT) || !(w & DTL_LIVE) ||
	    (s == DCT_SHARED && cnt < 2) ||
	    (!(w & DTL_PSNAP) && (w & DTL_ELSEWHERE)));
}

/* Entries the walk says change, for the 1/8 rule. */
static uint64_t
dct_changed(const dsl_clonedup_tw_t *tw)
{
	uint64_t n = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		for (uint64_t i = 0; i < tw->tw_nelem[s]; i++) {
			if (dct_elem_changed(s,
			    tw->tw_elem[s][i].dtl_word))
				n++;
		}
	}
	return (n);
}

/* Count key against the record of r[] that holds it, if any. */
static void
dct_rec_note(const dsl_clonedup_range_t *r, uint64_t n, uint64_t *ip,
    uint64_t key, uint64_t *chg)
{
	while (*ip < n &&
	    dct_hi(r[*ip].dcr_lo, r[*ip].dcr_bits) < key)
		(*ip)++;
	if (*ip < n && r[*ip].dcr_lo <= key)
		chg[*ip]++;
}

/*
 * Each input record's share of the changes, for its own 1/8 rule:
 * the groups, the places to add and the entries the walk says
 * change that fall in it, and its share of each batch, one at
 * least.
 */
static void
dct_rec_changes(dct_merge_t *m, uint64_t *chg)
{
	dsl_clonedup_tw_t *tw = m->m_tw;
	const dsl_clonedup_tview_t *v = m->m_v;
	const dsl_clonedup_range_t *r = m->m_in;
	uint64_t n = m->m_nin;
	zfs_btree_index_t idx;
	dsl_clonedup_tcand_t *c;
	dsl_clonedup_tent_t *e;
	uint64_t i = 0;

	for (c = zfs_btree_first(&tw->tw_cand, &idx); c != NULL;
	    c = zfs_btree_next(&tw->tw_cand, &idx, &idx))
		dct_rec_note(r, n, &i, DCT_KEY(&c->dtc_ent), chg);
	i = 0;
	for (e = zfs_btree_first(&tw->tw_spill, &idx); e != NULL;
	    e = zfs_btree_next(&tw->tw_spill, &idx, &idx))
		dct_rec_note(r, n, &i, DCT_KEY(e), chg);
	for (int s = 0; m->m_verdicts && s < DCT_NSUB; s++) {
		const dsl_clonedup_telem_t *el = tw->tw_elem[s];

		i = 0;
		for (uint64_t j = 0; j < tw->tw_nelem[s]; j++) {
			if (dct_elem_changed(s, el[j].dtl_word)) {
				dct_rec_note(r, n, &i, el[j].dtl_key,
				    chg);
			}
		}
	}
	for (i = 0; i < n; i++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			for (uint_t b = 0; b < v->v_nlog[s]; b++) {
				chg[i] += MAX(1, dct_shr(
				    v->v_log[s][b].dtg_count,
				    r[i].dcr_bits));
			}
		}
	}
}

/* Entries one txg of w takes.  The zthr splits a larger record. */
static uint64_t
dct_rec_target(const dct_writer_t *w)
{
	return (MAX(DCT_PER_BLK, w->w_limit /
	    sizeof (dsl_clonedup_tent_t)));
}

/*
 * Whether output o changes the records: a new base always does, if
 * it replaces a record, and otherwise where it holds entries.  An
 * overlay does once either the old or the new one holds any.
 */
static boolean_t
dct_out_changed(const dct_out_t *o, const dsl_clonedup_range_t *old)
{
	if (!o->o_overlay && old != NULL)
		return (B_TRUE);
	for (int s = 0; s < DCT_NSUB; s++) {
		if (o->o_bld[s] != NULL && o->o_bld[s]->b_count > 0)
			return (B_TRUE);
		if (o->o_overlay &&
		    old->dcr_lv[s][DCT_OVERLAY].dtv_seg != 0)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* The record output o becomes, and the objects it names. */
static void
dct_install_out(dct_merge_t *m, dct_install_t *di, dct_out_t *o,
    const dsl_clonedup_range_t *old)
{
	dsl_clonedup_range_t *nr = &di->di_new[di->di_nnew];
	int lv = o->o_overlay ? DCT_OVERLAY : DCT_BASE;

	if (o->o_overlay)
		*nr = *old;
	else
		memset(nr, 0, sizeof (*nr));
	/* without the base, count what the overlay added */
	if (o->o_overlay && !m->m_base) {
		o->o_entries[DCT_SHARED] =
		    old->dcr_entries[DCT_SHARED] + o->o_added;
		o->o_entries[DCT_UNSHARED] =
		    old->dcr_entries[DCT_UNSHARED];
		o->o_rehome = old->dcr_rehome;
	}
	nr->dcr_lo = o->o_lo;
	nr->dcr_bits = o->o_bits;
	nr->dcr_rehome = o->o_rehome;
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_bld_t *b = o->o_bld[s];
		dsl_clonedup_tlevel_t *v = &nr->dcr_lv[s][lv];

		nr->dcr_entries[s] = o->o_entries[s];
		di->di_delta[s] += o->o_entries[s];
		memset(v, 0, sizeof (*v));
		if (b == NULL || b->b_count == 0 || b->b_seg == 0)
			continue;
		v->dtv_seg = b->b_seg;
		v->dtv_fence = b->b_fence;
		v->dtv_count = b->b_count;
		v->dtv_policy = b->b_policy;
		di->di_objs[di->di_nobjs++] = b->b_seg;
		di->di_objs[di->di_nobjs++] = b->b_fence;
	}
	if (o->o_overlay || nr->dcr_entries[DCT_SHARED] +
	    nr->dcr_entries[DCT_UNSHARED] > 0)
		di->di_nnew++;
}

/* What the old record r gives up to an overlay or a new base. */
static void
dct_install_old(dct_install_t *di, const dsl_clonedup_range_t *r,
    boolean_t overlay)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		di->di_delta[s] -= r->dcr_entries[s];
		for (int l = 0; l < DCT_NLEVEL; l++) {
			const dsl_clonedup_tlevel_t *v =
			    &r->dcr_lv[s][l];

			if ((overlay && l == DCT_BASE) ||
			    v->dtv_seg == 0)
				continue;
			di->di_retire[di->di_nretire++] = v->dtv_seg;
			di->di_retire[di->di_nretire++] =
			    v->dtv_fence;
		}
	}
}

/*
 * Copies of the dictionary records the run changed, so the install
 * writes them without reading the run's state from syncing context.
 * The run writes them again at its end.
 */
static void
dct_install_lins(dsl_clonedup_t *dcl, dct_install_t *di)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t n = 0;

	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		if (tw->tw_lin[i]->dln_run & DLN_DIRTY)
			n++;
	}
	di->di_nlin = tw->tw_nlin;
	di->di_nlins = n;
	if (n == 0)
		return;
	di->di_lins = vmem_alloc(n * sizeof (*di->di_lins), KM_SLEEP);
	di->di_linidx = vmem_alloc(n * sizeof (uint64_t), KM_SLEEP);
	n = 0;
	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		if (!(tw->tw_lin[i]->dln_run & DLN_DIRTY))
			continue;
		di->di_lins[n] = tw->tw_lin[i]->dln_phys;
		di->di_linidx[n] = i;
		n++;
	}
}

static dct_install_t *
dct_install_new(dct_merge_t *m, const dsl_clonedup_range_t *in,
    uint64_t count)
{
	dct_install_t *di = kmem_zalloc(sizeof (*di), KM_SLEEP);
	uint64_t nold = MAX(1, count);
	uint_t nout = MAX(1, m->m_nout);

	di->di_dcl = m->m_dcl;
	di->di_epoch = m->m_tw->tw_epoch;
	di->di_rgen = m->m_v->v_rgen;
	di->di_nout = nout;
	di->di_count = count;
	di->di_old = kmem_zalloc(nold * sizeof (*in), KM_SLEEP);
	di->di_new = kmem_zalloc(nout * sizeof (*in), KM_SLEEP);
	di->di_retire = kmem_zalloc(nold * DCT_NSUB * DCT_NLEVEL * 2 *
	    sizeof (uint64_t), KM_SLEEP);
	di->di_objs = kmem_zalloc(nout * DCT_NSUB * 2 *
	    sizeof (uint64_t), KM_SLEEP);
	if (!m->m_per) {
		if (count > 0)
			memcpy(di->di_old, in, count * sizeof (*in));
		/* an overlay replaces its record in place */
		di->di_nold = m->m_overlay ? 0 : count;
		for (uint_t i = 0; i < m->m_nout; i++)
			dct_install_out(m, di, &m->m_out[i], in);
		for (uint64_t i = 0; i < count; i++)
			dct_install_old(di, &in[i], m->m_overlay);
	}
	/* each record an output changes, and the new ones */
	for (uint_t i = 0; m->m_per && i < m->m_nout; i++) {
		dct_out_t *o = &m->m_out[i];
		const dsl_clonedup_range_t *old = o->o_in < 0 ? NULL :
		    &in[o->o_in];

		if (!dct_out_changed(o, old))
			continue;
		if (old != NULL) {
			di->di_old[di->di_nold++] = *old;
			dct_install_old(di, old, o->o_overlay);
		}
		dct_install_out(m, di, o, old);
	}
	dct_install_lins(m->m_dcl, di);
	return (di);
}

static void
dct_install_free(dct_install_t *di)
{
	uint64_t nold = MAX(1, di->di_count);
	uint_t nout = di->di_nout;

	kmem_free(di->di_old, nold * sizeof (dsl_clonedup_range_t));
	kmem_free(di->di_new, nout * sizeof (dsl_clonedup_range_t));
	kmem_free(di->di_retire, nold * DCT_NSUB * DCT_NLEVEL * 2 *
	    sizeof (uint64_t));
	kmem_free(di->di_objs, nout * DCT_NSUB * 2 *
	    sizeof (uint64_t));
	if (di->di_nlins > 0) {
		vmem_free(di->di_lins,
		    di->di_nlins * sizeof (*di->di_lins));
		vmem_free(di->di_linidx, di->di_nlins *
		    sizeof (uint64_t));
	}
	kmem_free(di, sizeof (*di));
}

/*
 * The right to rewrite range records, which a run's TABLE phase and
 * a receive's fold take in turn.  A run waits for a fold, a fold does
 * not wait.
 */
static boolean_t
dct_ranges_enter(dsl_clonedup_t *dcl, zthr_t *zthr, boolean_t wait)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	for (;;) {
		mutex_enter(&tb->dtb_lock);
		if (!tb->dtb_ranges_busy) {
			tb->dtb_ranges_busy = B_TRUE;
			mutex_exit(&tb->dtb_lock);
			return (B_TRUE);
		}
		if (!wait) {
			mutex_exit(&tb->dtb_lock);
			return (B_FALSE);
		}
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		mutex_exit(&tb->dtb_lock);
		if (dct_stop(dcl, zthr))
			return (B_FALSE);
	}
}

static void
dct_ranges_exit(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	mutex_enter(&tb->dtb_lock);
	tb->dtb_ranges_busy = B_FALSE;
	cv_broadcast(&tb->dtb_cv);
	mutex_exit(&tb->dtb_lock);
}

static boolean_t
dct_cancelled(zthr_t *zthr)
{
	return (zthr != NULL && zthr_iscurthread(zthr) &&
	    zthr_iscancelled(zthr));
}

/* Whether a cancelled zthr leaves the partition to come back to. */
static boolean_t
dct_comeback(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);

	return (zthr != NULL && zthr_iscurthread(zthr) &&
	    zthr_iscancelled(zthr) && tw->tw_active &&
	    tw->tw_epoch == dcl->dcl_tbl->dtb_epoch);
}

static void
dct_table(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_tview_t *v = NULL;
	dsl_clonedup_range_t *r;
	dct_install_t *di = NULL;
	dct_merge_t *m;
	uint64_t first = 0;
	uint64_t count = 0;
	uint64_t root;
	uint64_t txg = 0;
	uint64_t changes;
	uint64_t logest = 0;
	uint64_t basecount = 0;
	uint64_t ovlcount = 0;
	boolean_t stale = B_FALSE;
	boolean_t unchanged;
	boolean_t container;
	int err;

	if (dct_comeback(dcl, zthr))
		return;
	/* a partition left out leaves the log's part out too */
	if (!tw->tw_active || dct_stop(dcl, zthr) ||
	    dct_root_v(dcl, mos, &root) != 0)
		goto failed;
	if (!dct_ranges_enter(dcl, zthr, B_TRUE)) {
		if (dct_comeback(dcl, zthr))
			return;
		goto failed;
	}

	m = kmem_zalloc(sizeof (*m), KM_SLEEP);
	m->m_dcl = dcl;
	m->m_tw = tw;
	m->m_verdicts = tw->tw_walked && tw->tw_loaded &&
	    !tw->tw_fresh;
	dct_span(dcl, &m->m_lo, &m->m_bits);
	dct_cand_resolve(dcl);

	/* the run's own pin keeps what the view names */
	v = kmem_alloc(sizeof (*v), KM_SLEEP);
	if (dct_view_read(dcl, v, B_FALSE) != 0) {
		kmem_free(v, sizeof (*v));
		kmem_free(m, sizeof (*m));
		dct_ranges_exit(dcl);
		goto failed;
	}
	r = v->v_r;
	dct_inputs(r, v->v_nr, m->m_lo, m->m_bits, &first, &count);
	m->m_in = &r[first];
	m->m_nin = count;
	m->m_v = v;
	container = count == 1 && r[first].dcr_bits < m->m_bits;
	m->m_cbits = container ? r[first].dcr_bits : m->m_bits;
	m->m_clo = container ? r[first].dcr_lo : m->m_lo;
	m->m_chi = dct_hi(m->m_clo, m->m_cbits);
	for (uint64_t i = first; i < first + count; i++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			for (int l = 0; l < DCT_NLEVEL; l++) {
				const dsl_clonedup_tlevel_t *lv =
				    &r[i].dcr_lv[s][l];

				if (lv->dtv_seg != 0 &&
				    lv->dtv_policy != tw->tw_policy)
					stale = B_TRUE;
			}
			basecount +=
			    r[i].dcr_lv[s][DCT_BASE].dtv_count;
			ovlcount +=
			    r[i].dcr_lv[s][DCT_OVERLAY].dtv_count;
		}
	}
	/* the log's entries in the partition, at least one each */
	for (int s = 0; s < DCT_NSUB; s++) {
		for (uint_t i = 0; i < v->v_nlog[s]; i++)
			logest += MAX(1,
			    dct_shr(v->v_log[s][i].dtg_count,
			    m->m_cbits));
	}

	changes = zfs_btree_numnodes(&tw->tw_cand) +
	    zfs_btree_numnodes(&tw->tw_spill) +
	    (m->m_verdicts ? dct_changed(tw) : 0) + logest;
	m->m_w.w_dcl = dcl;
	m->m_w.w_zthr = zthr;
	dct_wlimits(&m->m_w, tw->tw_policy);
	/*
	 * Records inside the partition, such as the parts of a record
	 * the zthr split, keep their bounds.  Each takes an overlay
	 * of its own while its own 1/8 rule allows, and a new base
	 * otherwise, and one that no key changes stays as it is.  A
	 * key that no record holds goes to a new record, the largest
	 * aligned range in the partition that holds it and no record.
	 * Records join into one only when together they hold no more
	 * than a txg takes.  The zthr splits a record only until each
	 * part holds about half of that or more, so the parts of a
	 * split never join again.  No record crosses the partition's
	 * edge, as aligned ranges nest: a record holds the partition,
	 * the container case, or lies inside it.
	 */
	m->m_per = !container && count > 0 && (count > 1 ||
	    r[first].dcr_bits > m->m_bits) && basecount + ovlcount +
	    changes > dct_rec_target(&m->m_w);
	if (changes == 0 && !stale && !tw->tw_rs.trs_damaged &&
	    !tw->tw_fresh && !container && (count <= 1 ||
	    !tw->tw_walks || m->m_per)) {
		dct_view_free(v);
		kmem_free(v, sizeof (*v));
		kmem_free(m, sizeof (*m));
		dct_ranges_exit(dcl);
		goto done;
	}
	if (count == 1 && !container && !stale &&
	    !tw->tw_rs.trs_damaged && !tw->tw_fresh &&
	    r[first].dcr_bits == m->m_bits)
		m->m_overlay = (ovlcount + changes) * 8 <= basecount;
	/* -q has no verdicts, and its overlay needs no base */
	m->m_base = !m->m_overlay || m->m_verdicts;
	if (m->m_per) {
		uint64_t *chg = kmem_zalloc(count * sizeof (uint64_t),
		    KM_SLEEP);

		m->m_rovl = kmem_zalloc(count * sizeof (boolean_t),
		    KM_SLEEP);
		dct_rec_changes(m, chg);
		m->m_base = m->m_verdicts;
		for (uint64_t i = 0; i < count; i++) {
			const dsl_clonedup_range_t *ri = &m->m_in[i];
			boolean_t st = tw->tw_rs.trs_damaged ||
			    tw->tw_fresh;
			uint64_t b = 0;
			uint64_t o = 0;

			for (int s = 0; s < DCT_NSUB; s++) {
				const dsl_clonedup_tlevel_t *lv =
				    ri->dcr_lv[s];

				for (int l = 0; l < DCT_NLEVEL; l++) {
					if (lv[l].dtv_seg != 0 &&
					    lv[l].dtv_policy !=
					    tw->tw_policy)
						st = B_TRUE;
				}
				b += lv[DCT_BASE].dtv_count;
				o += lv[DCT_OVERLAY].dtv_count;
			}
			/* a new base where it is stale or damaged */
			m->m_rovl[i] = !st && (o + chg[i]) * 8 <= b;
			if (!m->m_rovl[i])
				m->m_base = B_TRUE;
		}
		kmem_free(chg, count * sizeof (uint64_t));
	}

	list_create(&m->m_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	m->m_olast = -1;
	/* each record's outputs are made as their keys come */
	m->m_nout = m->m_per ? 0 : container ? 1 + m->m_bits -
	    m->m_cbits : 1;
	m->m_ocap = m->m_nout;
	m->m_out = m->m_nout == 0 ? NULL :
	    kmem_zalloc(m->m_nout * sizeof (dct_out_t), KM_SLEEP);
	for (uint_t i = 0; i < m->m_nout; i++) {
		dct_out_t *o = &m->m_out[i];

		o->o_in = -1;
		o->o_overlay = m->m_overlay;
		if (i == 0) {
			o->o_lo = m->m_lo;
			o->o_bits = m->m_bits;
		} else {
			uint64_t t = m->m_cbits + i;
			uint64_t mask = t >= 64 ? UINT64_MAX :
			    ~(UINT64_MAX >> t);

			o->o_lo = (m->m_lo & mask) ^ (1ULL << (64 -
			    t));
			o->o_bits = t;
		}
	}

	/* objects a stopped write left behind go first */
	err = dct_dispatch(dp, dct_cleanup_sync, dcl, &txg);
	if (err == 0) {
		dct_merge_run(m, zthr);
		for (uint_t i = 0; i < m->m_nout; i++) {
			for (int s = 0; s < DCT_NSUB; s++)
				dct_bld_finish(&m->m_w,
				    m->m_out[i].o_bld[s]);
		}
		dct_push(&m->m_w);
		err = dct_drain(&m->m_w);
	}
	/* a partition whose records all stay needs no install */
	unchanged = m->m_per;
	for (uint_t i = 0; unchanged && i < m->m_nout; i++) {
		dct_out_t *o = &m->m_out[i];

		if (dct_out_changed(o, o->o_in < 0 ? NULL :
		    &r[first + o->o_in]))
			unchanged = B_FALSE;
	}

	if (err == 0 && !unchanged) {
		/* the install's sync task frees di */
		di = dct_install_new(m, &r[first], count);
		mutex_enter(&dcl->dcl_lock);
		tw->tw_install_ok = B_FALSE;
		di->di_seq = ++tw->tw_install_seq;
		mutex_exit(&dcl->dcl_lock);
		err = dct_dispatch(dp, dct_install_sync, di, &txg);
		if (err != 0) {
			dct_install_free(di);
		} else {
			err = dct_wait(dcl, zthr, txg);
			/*
			 * An install that has not gone in by now, the
			 * wait done or not, never will.
			 */
			mutex_enter(&dcl->dcl_lock);
			if (tw->tw_install_ok) {
				err = 0;
			} else {
				tw->tw_install_seq++;
				if (err == 0)
					err = SET_ERROR(EAGAIN);
			}
			mutex_exit(&dcl->dcl_lock);
		}
		if (err == 0) {
			/* the install wrote every changed record */
			for (uint64_t i = 0; i < tw->tw_nlin; i++)
				tw->tw_lin[i]->dln_run &= ~DLN_DIRTY;
			DCL_BUMP(dcl, DCK_TABLE_ADDED, m->m_added);
			DCL_BUMP(dcl, DCK_TABLE_DROPPED,
			    m->m_dropped);
			DCL_BUMP(dcl, DCK_TABLE_REHOME_SET, m->m_set);
			DCL_BUMP(dcl, DCK_TABLE_REHOME_MOVED,
			    m->m_moved);
		}
	}
	/*
	 * A write that stopped early may have chunks in txgs that
	 * have not synced.  They sync before the phase ends, so none
	 * gives its bytes back after the next partition's index has
	 * started over.  An export does not wait, and a suspended
	 * pool ends the wait, which tw_mem_fly covers.
	 */
	if (err != 0 && !dct_cancelled(zthr))
		(void) dct_wait(dcl, zthr, m->m_w.w_prev_txg);
	dct_bld_free_all(&m->m_w);
	if (m->m_out != NULL)
		kmem_free(m->m_out, m->m_ocap * sizeof (dct_out_t));
	if (m->m_rovl != NULL)
		kmem_free(m->m_rovl, count * sizeof (boolean_t));
	kmem_free(m, sizeof (*m));
	dct_view_free(v);
	kmem_free(v, sizeof (*v));
	dct_ranges_exit(dcl);
	if (err != 0 && dct_comeback(dcl, zthr))
		return;
	if (err == 0)
		goto done;
failed:
	tw->tw_log_ok = B_FALSE;
	tw->tw_seed_ok = B_FALSE;
done:
	dct_part_free(dcl);
	mutex_enter(&dcl->dcl_lock);
	tw->tw_done = B_TRUE;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * A receive's additions.  The pass collects them, and they go in
 * once dmu_recv_end() has taken the snapshot that holds them.
 */
void
dsl_clonedup_tapp_init(dsl_clonedup_tapp_t *ap, uint64_t max)
{
	memset(ap, 0, sizeof (*ap));
	for (int s = 0; s < DCT_NSUB; s++) {
		zfs_btree_create(&ap->tap_ents[s], dct_ent_compare,
		    NULL,
		    sizeof (dsl_clonedup_tent_t));
	}
	ap->tap_max = max;
	ap->tap_nheads = 1;
}

void
dsl_clonedup_tapp_fini(dsl_clonedup_t *dcl, dsl_clonedup_tapp_t *ap)
{
	for (int s = 0; s < DCT_NSUB; s++) {
		zfs_btree_clear(&ap->tap_ents[s]);
		zfs_btree_destroy(&ap->tap_ents[s]);
	}
	if (ap->tap_bytes != 0 && dcl != NULL)
		dsl_clonedup_table_mem(dcl, -(int64_t)ap->tap_bytes);
	ap->tap_bytes = 0;
}

/* The index of a head other than the one received into, or -1. */
int
dsl_clonedup_tapp_head(dsl_clonedup_tapp_t *ap, uint64_t head,
    uint64_t guid)
{
	for (uint_t i = 1; i < ap->tap_nheads; i++) {
		if (ap->tap_heads[i][0] == head &&
		    ap->tap_heads[i][1] == guid)
			return (i);
	}
	if (ap->tap_nheads == DCT_APP_HEADS)
		return (-1);
	ap->tap_heads[ap->tap_nheads][0] = head;
	ap->tap_heads[ap->tap_nheads][1] = guid;
	return (ap->tap_nheads++);
}

/* Note the head e names.  A tombstone names none. */
static void
dct_app_used(dsl_clonedup_tapp_t *ap, const dsl_clonedup_tent_t *e)
{
	if (!(e->dte_w[2] & DCT_W2_TOMB) &&
	    DCT_LINEAGE(e) < DCT_APP_HEADS)
		ap->tap_used |= 1ULL << DCT_LINEAGE(e);
}

/*
 * Add e to sub.  An entry already there for its key stays, but a
 * tombstone gives way to an entry.  An entry over the receive's
 * share, or over what the cap leaves, is lost and counted.
 */
void
dsl_clonedup_tapp_add(dsl_clonedup_t *dcl, dsl_clonedup_tapp_t *ap,
    int sub, const dsl_clonedup_tent_t *e)
{
	zfs_btree_index_t where;
	dsl_clonedup_tent_t *old;

	old = zfs_btree_find(&ap->tap_ents[sub], e, &where);
	if (old != NULL) {
		if ((old->dte_w[2] & DCT_W2_TOMB) &&
		    !(e->dte_w[2] & DCT_W2_TOMB)) {
			*old = *e;
			dct_app_used(ap, e);
		}
		return;
	}
	if (ap->tap_bytes + sizeof (*e) > ap->tap_max ||
	    dsl_clonedup_table_mem_left(dcl) < sizeof (*e)) {
		ap->tap_lost++;
		return;
	}
	dct_app_used(ap, e);
	zfs_btree_add_idx(&ap->tap_ents[sub], e, &where);
	ap->tap_bytes += sizeof (*e);
	dsl_clonedup_table_mem(dcl, sizeof (*e));
}

/*
 * The install of a receive's write.  The write hands it to sync
 * without waiting, after the chunks it names, so it runs after them
 * and finds their objects in the builders.  It writes the dictionary
 * records of new lineages, takes out the batches a merge joined or
 * the fold cursor passed, adds the new batches, puts the folded
 * ranges in, and moves the cursor.  A new batch takes its number and
 * records the cursor when the install runs, so an install that only
 * adds batches goes in over whatever went in since its view.  What a
 * merge or the fold read must still be there, and new lineages must
 * start at the dictionary's end, or the install changes nothing.
 */
typedef struct dct_fout {
	uint64_t	fo_lo;
	uint64_t	fo_bits;
	boolean_t	fo_had;		/* a record held the range */
	dsl_clonedup_range_t fo_old;
	boolean_t	fo_overlay[DCT_NSUB];
	dct_bld_t	*fo_bld[DCT_NSUB];
	uint64_t	fo_ents[DCT_NSUB];
	uint64_t	fo_rehome;
} dct_fout_t;

/* records one receive's fold takes at most */
#define	DCT_FOLD_MAX		4

typedef struct dct_ladd {
	dsl_clonedup_tbatch_t la_b;
	dct_bld_t	*la_bld;
	boolean_t	la_new;		/* numbered when it goes in */
} dct_ladd_t;

#define	DCT_LDROP		((DCT_NSUB + 1) * DCT_LOG_SLOTS)

typedef struct dct_lins {
	dsl_clonedup_t	*li_dcl;
	uint64_t	li_epoch;
	uint64_t	li_nlin;	/* where new lineages go */
	uint64_t	li_need;	/* dictionary end it names */
	dsl_clonedup_tlin_phys_t li_lins[DCT_APP_HEADS];
	uint_t		li_nlins;
	dct_ladd_t	li_add[DCT_NSUB * (DCT_LOG_SLOTS + 1)];
	uint_t		li_nadd;
	uint64_t	li_adds[DCT_NSUB];	/* new batches */
	uint64_t	li_drop[DCT_LDROP];
	uint_t		li_ndrop;
	dsl_clonedup_range_t *li_old;	/* records replaced */
	uint64_t	li_nold;
	dsl_clonedup_range_t *li_new;
	uint64_t	li_nnew;
	uint64_t	li_rcap;
	dct_fout_t	*li_fo;		/* the fold's steps */
	uint_t		li_nfo;
	dct_bld_t	*li_base[DCT_NSUB];	/* an empty table's */
	boolean_t	li_asbase;
	boolean_t	li_fold;
	uint64_t	li_vfkey;	/* the cursor it read */
	uint64_t	li_vfepoch;
	uint64_t	li_fkey;	/* and where it moves it */
	uint64_t	li_fepoch;
	boolean_t	li_struct;	/* it drops or rewrites */
	boolean_t	li_ranges;	/* it holds dtb_ranges_busy */
	boolean_t	li_counted;	/* it is in dtb_app_pend */
	int64_t		li_delta[DCT_NSUB];
	uint64_t	*li_ret;	/* to retire */
	uint64_t	li_nret;
	uint64_t	li_retcap;
	list_t		li_blds;	/* every builder, held */
	uint64_t	li_merges;
	uint64_t	li_folds;
	uint64_t	li_rgen;	/* the view's dtb_rgen */
	uint64_t	li_seq;		/* dtb_app_seq at the hand */
	boolean_t	li_bg;		/* the zthr's merges */
	uint64_t	li_lgen;	/* the view's dtb_lgen */
} dct_lins_t;

/* A lineage an install in flight adds, for the writes after it. */
typedef struct dct_plin {
	list_node_t	pl_node;
	uint64_t	pl_head;
	uint64_t	pl_guid;
	uint64_t	pl_lin;
	uint64_t	pl_seq;		/* li_seq of that install */
} dct_plin_t;

static void
dct_u64_push(uint64_t **ap, uint64_t *np, uint64_t *capp, uint64_t v)
{
	if (v == 0)
		return;
	if (*np == *capp) {
		uint64_t ncap = MAX(64, *capp * 2);
		uint64_t *na = kmem_alloc(ncap * sizeof (*na),
		    KM_SLEEP);

		if (*ap != NULL) {
			memcpy(na, *ap, *np * sizeof (*na));
			kmem_free(*ap, *capp * sizeof (*na));
		}
		*ap = na;
		*capp = ncap;
	}
	(*ap)[(*np)++] = v;
}

static dct_lins_t *
dct_lins_new(dsl_clonedup_t *dcl)
{
	dct_lins_t *li = kmem_zalloc(sizeof (*li), KM_SLEEP);

	li->li_dcl = dcl;
	list_create(&li->li_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	return (li);
}

static void
dct_lins_free(dct_lins_t *li)
{
	dct_bld_t *b;

	if (li->li_old != NULL) {
		kmem_free(li->li_old,
		    li->li_rcap * sizeof (*li->li_old));
		kmem_free(li->li_new,
		    li->li_rcap * sizeof (*li->li_new));
	}
	if (li->li_fo != NULL)
		kmem_free(li->li_fo,
		    DCT_FOLD_MAX * sizeof (dct_fout_t));
	if (li->li_ret != NULL)
		kmem_free(li->li_ret,
		    li->li_retcap * sizeof (uint64_t));
	while ((b = list_remove_head(&li->li_blds)) != NULL)
		dct_bld_rele(b);
	list_destroy(&li->li_blds);
	kmem_free(li, sizeof (*li));
}

/*
 * An install that never goes in gives back the lineages it took, and
 * the dictionary's end the writes after it number from is the one the
 * installs still in flight leave.
 */
static void
dct_lins_unreserve(dct_lins_t *li)
{
	dsl_clonedup_tbl_t *tb = li->li_dcl->dcl_tbl;
	dct_plin_t *pl;
	dct_plin_t *next;
	uint64_t end = 0;

	mutex_enter(&tb->dtb_lock);
	for (pl = list_head(&tb->dtb_app_lins); pl != NULL;
	    pl = next) {
		next = list_next(&tb->dtb_app_lins, pl);
		if (pl->pl_seq == li->li_seq) {
			list_remove(&tb->dtb_app_lins, pl);
			kmem_free(pl, sizeof (*pl));
		} else {
			end = MAX(end, pl->pl_lin + 1);
		}
	}
	tb->dtb_app_nlin = end;
	mutex_exit(&tb->dtb_lock);
}

/* The install has run, or never will: its counts and right go. */
static void
dct_lins_release(dct_lins_t *li)
{
	dsl_clonedup_tbl_t *tb = li->li_dcl->dcl_tbl;

	if (li->li_counted) {
		mutex_enter(&tb->dtb_lock);
		ASSERT3U(tb->dtb_app_pend, >, 0);
		tb->dtb_app_pend--;
		if (li->li_struct)
			tb->dtb_app_spend--;
		for (int s = 0; s < DCT_NSUB; s++)
			tb->dtb_app_nadd[s] -= li->li_adds[s];
		/* a write may wait for room on the log */
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
		li->li_counted = B_FALSE;
	}
	if (li->li_ranges) {
		dct_ranges_exit(li->li_dcl);
		li->li_ranges = B_FALSE;
	}
	/* receives merge and fold again */
	if (li->li_bg) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_merging = B_FALSE;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
		li->li_bg = B_FALSE;
	}
}

/* The level builder b wrote, or B_FALSE if its chunks did not. */
static boolean_t
dct_lins_level(const dct_bld_t *b, dsl_clonedup_tlevel_t *lv)
{
	memset(lv, 0, sizeof (*lv));
	if (b == NULL || b->b_count == 0)
		return (B_TRUE);
	if (b->b_seg == 0)
		return (B_FALSE);
	lv->dtv_seg = b->b_seg;
	lv->dtv_fence = b->b_fence;
	lv->dtv_count = b->b_count;
	lv->dtv_policy = b->b_policy;
	return (B_TRUE);
}

/*
 * Whether record r waits for the zthr to rewrite its base: the
 * overlay of a sub-table has passed 1/8 of its base.  A receive's
 * fold leaves such a record alone, so its overlay grows no more.
 */
static boolean_t
dct_rw_due(const dsl_clonedup_range_t *r)
{
	for (int s = 0; r != NULL && s < DCT_NSUB; s++) {
		uint64_t o = r->dcr_lv[s][DCT_OVERLAY].dtv_count;

		if (o > 0 && o * 8 > r->dcr_lv[s][DCT_BASE].dtv_count)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* Ask the zthr to look for a base to rewrite. */
static void
dct_rw_want(dsl_clonedup_t *dcl)
{
	atomic_store_32(&dcl->dcl_tbl->dtb_rewrite, 1);
	dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
}

/* Ask the zthr to merge a log past DCT_LOG_SOFT batches. */
static void
dct_merge_want(dsl_clonedup_t *dcl)
{
	atomic_store_32(&dcl->dcl_tbl->dtb_merge, 1);
	dsl_clonedup_apply_wakeup(dcl->dcl_dp->dp_spa);
}

/* The record fold step fo makes, from what its chunks wrote. */
static boolean_t
dct_fold_record(dct_lins_t *li, const dct_fout_t *fo)
{
	dsl_clonedup_range_t *nr = &li->li_new[li->li_nnew];
	boolean_t any = B_FALSE;
	boolean_t based = B_FALSE;

	if (fo->fo_had) {
		*nr = fo->fo_old;
	} else {
		memset(nr, 0, sizeof (*nr));
		nr->dcr_lo = fo->fo_lo;
		nr->dcr_bits = fo->fo_bits;
	}
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_bld_t *b = fo->fo_bld[s];
		uint64_t was = nr->dcr_entries[s];
		dsl_clonedup_tlevel_t nv;
		int l = fo->fo_overlay[s] ? DCT_OVERLAY : DCT_BASE;

		if (b != NULL) {
			if (!dct_lins_level(b, &nv))
				return (B_FALSE);
			for (int k = l; k < DCT_NLEVEL; k++) {
				dsl_clonedup_tlevel_t *lv =
				    &nr->dcr_lv[s][k];

				dct_u64_push(&li->li_ret,
				    &li->li_nret,
				    &li->li_retcap, lv->dtv_seg);
				dct_u64_push(&li->li_ret,
				    &li->li_nret,
				    &li->li_retcap, lv->dtv_fence);
				memset(lv, 0, sizeof (*lv));
			}
			nr->dcr_lv[s][l] = nv;
			if (fo->fo_overlay[s]) {
				nr->dcr_entries[s] = was +
				    fo->fo_ents[s];
			} else {
				nr->dcr_entries[s] = fo->fo_ents[s];
				based = B_TRUE;
			}
			li->li_delta[s] +=
			    (int64_t)nr->dcr_entries[s];
			li->li_delta[s] -= (int64_t)was;
		}
		if (nr->dcr_lv[s][DCT_BASE].dtv_seg != 0 ||
		    nr->dcr_lv[s][DCT_OVERLAY].dtv_seg != 0)
			any = B_TRUE;
	}
	if (based && !fo->fo_overlay[DCT_SHARED] &&
	    !fo->fo_overlay[DCT_UNSHARED])
		nr->dcr_rehome = fo->fo_rehome;
	if (any)
		li->li_nnew++;
	li->li_folds++;
	return (B_TRUE);
}

/* Fill in what the chunks wrote, in syncing context. */
static boolean_t
dct_lins_resolve(dct_lins_t *li)
{
	for (uint_t i = 0; i < li->li_nadd; i++) {
		dct_ladd_t *la = &li->li_add[i];
		dsl_clonedup_tlevel_t lv;

		if (!dct_lins_level(la->la_bld, &lv) ||
		    lv.dtv_seg == 0)
			return (B_FALSE);
		la->la_b.dtg_seg = lv.dtv_seg;
		la->la_b.dtg_fence = lv.dtv_fence;
		la->la_b.dtg_count = lv.dtv_count;
	}
	if (li->li_asbase) {
		dsl_clonedup_range_t *nr = &li->li_new[0];
		uint64_t n = 0;

		memset(nr, 0, sizeof (*nr));
		for (int s = 0; s < DCT_NSUB; s++) {
			dsl_clonedup_tlevel_t *lv =
			    &nr->dcr_lv[s][DCT_BASE];

			if (!dct_lins_level(li->li_base[s], lv))
				return (B_FALSE);
			nr->dcr_entries[s] = lv->dtv_count;
			li->li_delta[s] += lv->dtv_count;
			n += lv->dtv_count;
		}
		li->li_nnew = n > 0 ? 1 : 0;
	}
	for (uint_t i = 0; i < li->li_nfo; i++) {
		if (!dct_fold_record(li, &li->li_fo[i]))
			return (B_FALSE);
	}
	return (B_TRUE);
}

/*
 * Whether the log, once the install has dropped and added its
 * batches and moved the cursor to (fkey, fepoch), still holds no more
 * than a reader takes of each sub-table.  Batches the cursor has
 * passed all of are not a reader's.
 */
static boolean_t
dct_lins_room(const dct_lins_t *li, objset_t *mos, uint64_t lobj,
    uint64_t fkey, uint64_t fepoch)
{
	dsl_clonedup_tbatch_t b;
	uint64_t cnt[DCT_NSUB] = { 0, 0 };
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint_t i;
	int err;

	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, lobj);
	    (err = zap_cursor_retrieve(&zc, za)) == 0;
	    zap_cursor_advance(&zc)) {
		if (za->za_num_integers != DCT_BATCH_WORDS ||
		    zap_lookup(mos, lobj, za->za_name,
		    sizeof (uint64_t), DCT_BATCH_WORDS, &b) != 0 ||
		    !dct_batch_valid(&b) ||
		    dct_batch_gone(&b, fkey, fepoch))
			continue;
		for (i = 0; i < li->li_ndrop; i++) {
			if (li->li_drop[i] == b.dtg_seq)
				break;
		}
		if (i == li->li_ndrop)
			cnt[b.dtg_sub]++;
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (err != ENOENT)
		return (B_FALSE);
	for (i = 0; i < li->li_nadd; i++)
		cnt[li->li_add[i].la_b.dtg_sub]++;
	return (cnt[DCT_SHARED] <= DCT_LOG_SLOTS &&
	    cnt[DCT_UNSHARED] <= DCT_LOG_SLOTS);
}

static boolean_t
dct_lins_check(dct_lins_t *li, objset_t *mos, uint64_t root)
{
	dsl_clonedup_t *dcl = li->li_dcl;
	uint64_t lobj = dct_get(mos, root, DCT_ROOT_LOG);
	uint64_t robj = dct_get(mos, root, DCT_ROOT_RANGES);
	uint64_t nlin = dct_get(mos, root, DCT_ROOT_LINEAGES);
	uint64_t rec[DCT_RANGE_WORDS];
	uint64_t f[2] = { 0, 0 };
	char name[24];

	if (!dct_epoch_ok(dcl->dcl_tbl, li->li_epoch) ||
	    dct_get(mos, root, DCT_ROOT_DISCARD) != 0 || lobj == 0)
		return (B_FALSE);
	/* a run owns the dictionary's end while it is active */
	if (li->li_nlins > 0 && (dct_tw(dcl)->tw_active ||
	    nlin != li->li_nlin))
		return (B_FALSE);
	/* lineages an install before this one added */
	if (nlin < li->li_need)
		return (B_FALSE);
	/*
	 * New records go in only over the records the view read.  A
	 * record with no old one to compare, such as a fold over keys
	 * no record held, rests on this alone.
	 */
	if (li->li_nold > 0 || li->li_nnew > 0) {
		boolean_t same;

		mutex_enter(&dcl->dcl_tbl->dtb_lock);
		same = dcl->dcl_tbl->dtb_rgen == li->li_rgen;
		mutex_exit(&dcl->dcl_tbl->dtb_lock);
		if (!same)
			return (B_FALSE);
	}
	/* merges and the fold read the log as the cursor stood */
	(void) zap_lookup(mos, root, DCT_ROOT_FOLD, sizeof (uint64_t),
	    2, f);
	if (li->li_struct && !li->li_bg && (f[0] != li->li_vfkey ||
	    f[1] != li->li_vfepoch))
		return (B_FALSE);
	/* the zthr's, as the log was with no batch gone since */
	if (li->li_bg) {
		boolean_t same;

		mutex_enter(&dcl->dcl_tbl->dtb_lock);
		same = dcl->dcl_tbl->dtb_lgen == li->li_lgen;
		mutex_exit(&dcl->dcl_tbl->dtb_lock);
		if (!same)
			return (B_FALSE);
	}
	for (uint_t i = 0; i < li->li_ndrop; i++) {
		dct_batch_name(li->li_drop[i], name, sizeof (name));
		if (zap_contains(mos, lobj, name) != 0)
			return (B_FALSE);
	}
	for (uint64_t i = 0; i < li->li_nold; i++) {
		dct_range_name(li->li_old[i].dcr_lo, name,
		    sizeof (name));
		if (robj == 0 || zap_lookup(mos, robj, name,
		    sizeof (uint64_t), DCT_RANGE_WORDS, rec) != 0 ||
		    memcmp(rec, &li->li_old[i], sizeof (rec)) != 0)
			return (B_FALSE);
	}
	if (li->li_fold) {
		f[0] = li->li_fkey;
		f[1] = li->li_fepoch;
	}
	return (dct_lins_room(li, mos, lobj, f[0], f[1]));
}

static void
dct_lins_sync(void *arg, dmu_tx_t *tx)
{
	dct_lins_t *li = arg;
	dsl_clonedup_t *dcl = li->li_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	hrtime_t start = gethrtime();
	uint64_t ent[DCT_NSUB];
	uint64_t f[2] = { 0, 0 };
	uint64_t root;
	uint64_t lobj;
	uint64_t robj;
	uint64_t rpend;
	uint64_t dict;
	uint64_t gen;
	uint64_t seq;
	dct_bld_t *b;
	char name[24];

	if (dct_root_v(dcl, mos, &root) != 0 ||
	    !dct_lins_resolve(li) || !dct_lins_check(li, mos, root)) {
		if (li->li_bg) {
			/* as a failed merge, see the zthr's merge */
			mutex_enter(&tb->dtb_lock);
			tb->dtb_merge_fail++;
			mutex_exit(&tb->dtb_lock);
			zfs_dbgmsg("clonedup: %s: a merge of the log "
			    "found the log changed, and was dropped",
			    spa_name(dp->dp_spa));
		} else {
			DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write lost a race and was dropped",
			    spa_name(dp->dp_spa));
			dct_lins_unreserve(li);
		}
		dct_lins_release(li);
		dct_lins_free(li);
		return;
	}
	lobj = dct_get(mos, root, DCT_ROOT_LOG);
	robj = dct_get(mos, root, DCT_ROOT_RANGES);
	rpend = dct_get(mos, root, li->li_bg ? DCT_ROOT_WPENDING :
	    DCT_ROOT_RPENDING);
	dict = dct_get(mos, root, DCT_ROOT_DICT);
	for (uint_t i = 0; dict != 0 && i < li->li_nlins; i++) {
		dmu_write(mos, dict, (li->li_nlin + i) *
		    sizeof (dsl_clonedup_tlin_phys_t),
		    sizeof (dsl_clonedup_tlin_phys_t),
		    &li->li_lins[i], tx,
		    0);
	}
	if (li->li_nlins > 0)
		dct_set(mos, root, DCT_ROOT_LINEAGES, li->li_nlin +
		    li->li_nlins, tx);
	for (uint_t i = 0; i < li->li_ndrop; i++) {
		dct_batch_name(li->li_drop[i], name, sizeof (name));
		VERIFY0(zap_remove(mos, lobj, name, tx));
	}
	if (li->li_ndrop > 0) {
		/* a write that waits for a place looks again */
		mutex_enter(&tb->dtb_lock);
		tb->dtb_lgen++;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
	}
	/*
	 * A new batch records the cursor as this install leaves it.
	 * A merged one records the cursor its merge read, which this
	 * install leaves as it was unless it is the zthr's.
	 */
	if (li->li_fold) {
		f[0] = li->li_fkey;
		f[1] = li->li_fepoch;
	} else {
		(void) zap_lookup(mos, root, DCT_ROOT_FOLD,
		    sizeof (uint64_t), 2, f);
	}
	seq = dct_get(mos, root, DCT_ROOT_LOGSEQ);
	for (uint_t i = 0; i < li->li_nadd; i++) {
		dsl_clonedup_tbatch_t *nb = &li->li_add[i].la_b;

		if (li->li_add[i].la_new) {
			nb->dtg_seq = seq++;
			nb->dtg_key = f[0];
			nb->dtg_epoch = f[1];
		}
		dct_batch_name(nb->dtg_seq, name, sizeof (name));
		VERIFY0(zap_update(mos, lobj, name, sizeof (uint64_t),
		    DCT_BATCH_WORDS, nb, tx));
	}
	if (robj == 0 && li->li_nnew > 0) {
		robj = zap_create(mos, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE,
		    0, tx);
		dct_set(mos, root, DCT_ROOT_RANGES, robj, tx);
	}
	for (uint64_t i = 0; i < li->li_nold; i++) {
		dct_range_name(li->li_old[i].dcr_lo, name,
		    sizeof (name));
		(void) zap_remove(mos, robj, name, tx);
	}
	for (uint64_t i = 0; i < li->li_nnew; i++) {
		dct_range_name(li->li_new[i].dcr_lo, name,
		    sizeof (name));
		VERIFY0(zap_update(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, &li->li_new[i], tx));
	}
	if (li->li_nold > 0 || li->li_nnew > 0)
		dct_rgen_bump(tb);
	/* an overlay past 1/8 of its base is the zthr's to rewrite */
	for (uint64_t i = 0; i < li->li_nnew; i++) {
		if (dct_rw_due(&li->li_new[i])) {
			dct_rw_want(dcl);
			break;
		}
	}
	if (li->li_fold) {
		VERIFY0(zap_update(mos, root, DCT_ROOT_FOLD,
		    sizeof (uint64_t), 2, f, tx));
	}
	dct_set(mos, root, DCT_ROOT_LOGSEQ, seq, tx);
	for (b = list_head(&li->li_blds); rpend != 0 && b != NULL;
	    b = list_next(&li->li_blds, b)) {
		if (b->b_seg == 0)
			continue;
		(void) zap_remove_int(mos, rpend, b->b_seg, tx);
		(void) zap_remove_int(mos, rpend, b->b_fence, tx);
	}
	gen = dct_gen_bump(tb, mos, root, tx);
	for (uint64_t i = 0; i < li->li_nret; i++)
		dct_retire(mos, root, li->li_ret[i], gen, tx);
	if (li->li_nret > 0) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_freeing = B_TRUE;
		mutex_exit(&tb->dtb_lock);
	}
	dct_entries_get(mos, root, ent);
	for (int s = 0; s < DCT_NSUB; s++) {
		if (li->li_delta[s] < 0 &&
		    (uint64_t)-li->li_delta[s] > ent[s])
			ent[s] = 0;
		else
			ent[s] += li->li_delta[s];
	}
	dct_entries_set(mos, root, ent, tx);
	if (li->li_bg) {
		DCL_BUMP(dcl, DCK_TABLE_BG_MERGES, li->li_merges);
		zfs_dbgmsg("clonedup: %s: the zthr merged %llu pairs "
		    "of log batches", spa_name(dp->dp_spa),
		    (u_longlong_t)li->li_merges);
	} else {
		DCL_BUMP(dcl, DCK_TABLE_APPENDS, 1);
		DCL_BUMP(dcl, DCK_TABLE_MERGES, li->li_merges);
		DCL_BUMP(dcl, DCK_TABLE_FOLDS, li->li_folds);
	}
	dct_sync_time(dcl, start);
	dct_lins_release(li);
	dct_lins_free(li);
}

/*
 * Before a receive writes: the table is made if the pool has none,
 * and what an earlier receive's write left on recv_pending goes.
 * Every write handed its install to sync before this prep, so each
 * of those installs ran before it and took its objects off.  A table
 * of an earlier version is discarded, and one of a later version is
 * left alone.
 */
typedef struct dct_prep {
	dsl_clonedup_t	*pr_dcl;
	uint64_t	pr_epoch;
} dct_prep_t;

static void
dct_prep_sync(void *arg, dmu_tx_t *tx)
{
	dct_prep_t *pr = arg;
	dsl_clonedup_t *dcl = pr->pr_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root = 0;
	uint64_t obj;
	int err;

	if (!dct_epoch_ok(dcl->dcl_tbl, pr->pr_epoch) ||
	    spa->spa_clonedup_table == ZPOOL_CLONEDUP_TABLE_OFF ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP))
		goto out;
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL)
		dct_root_old(dp, root, tx);
	else if (err == ENOENT)
		root = dct_root_create(dp, tx);
	if ((err != 0 && err != ENOENT) ||
	    dct_get(mos, root, DCT_ROOT_DISCARD) != 0)
		goto out;
	if (dct_get(mos, root, DCT_ROOT_LOG) == 0) {
		obj = zap_create(mos, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE,
		    0, tx);
		dct_set(mos, root, DCT_ROOT_LOG, obj, tx);
	}
	obj = dct_get(mos, root, DCT_ROOT_RPENDING);
	if (obj == 0) {
		obj = zap_create(mos, DMU_OTN_ZAP_METADATA,
		    DMU_OT_NONE,
		    0, tx);
		dct_set(mos, root, DCT_ROOT_RPENDING, obj, tx);
	} else {
		dct_retire_all(dp, root, obj, 0, tx);
	}
out:
	kmem_free(pr, sizeof (*pr));
}

typedef struct dct_app {
	dsl_clonedup_t	*a_dcl;
	dsl_clonedup_tview_t *a_v;
	dsl_clonedup_trs_t a_rs;
	dct_writer_t	a_w;
	uint64_t	a_policy;
	dct_lins_t	*a_li;
	boolean_t	a_all;		/* scope all, as it is now */
	boolean_t	a_ranges;	/* holds dtb_ranges_busy */
	/*
	 * What the installs in flight leave the write: it folds only
	 * when there are none, and merges only when none drops a
	 * batch.  Their new batches count against the log's room.
	 */
	boolean_t	a_fold;
	boolean_t	a_merge;
	uint64_t	a_pend;
	uint64_t	a_mfail;	/* and dtb_merge_fail */
	uint64_t	a_padd[DCT_NSUB];
	uint64_t	a_pnlin;	/* their dictionary end */
	uint64_t	a_budget;	/* for merges and the fold */
	uint64_t	a_fkey;		/* the cursor as it stands */
	uint64_t	a_fepoch;
	/*
	 * Each sub-table's log as it will be, oldest first.  A batch
	 * this write made has its builder beside it.
	 */
	dsl_clonedup_tbatch_t a_log[DCT_NSUB][DCT_LOG_SLOTS + 1];
	dct_bld_t	*a_lbld[DCT_NSUB][DCT_LOG_SLOTS + 1];
	uint_t		a_nlog[DCT_NSUB];
	uint64_t	a_lin[DCT_APP_HEADS];
	uint8_t		*a_dead;	/* by lineage */
	uint64_t	a_ndead;
	boolean_t	a_want;		/* past DCT_LOG_SOFT */
} dct_app_t;

/*
 * The lineages of the heads ap names, new ones numbered after the
 * dictionary's end and the lineages installs in flight add.  Head 0
 * is the dataset received into.
 */
static int
dct_app_lineages(dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	dsl_clonedup_tbl_t *tb = a->a_dcl->dcl_tbl;
	dsl_clonedup_tview_t *v = a->a_v;
	dct_lins_t *li = a->a_li;

	li->li_nlin = MAX(v->v_nlin, a->a_pnlin);
	for (uint_t i = 0; i < ap->tap_nheads; i++) {
		uint64_t head = ap->tap_heads[i][0];
		uint64_t guid = ap->tap_heads[i][1];
		uint64_t lin = UINT64_MAX;
		dct_plin_t *pl;
		uint_t j;
		int err;

		a->a_lin[i] = UINT64_MAX;
		/* a head no entry names needs no lineage */
		if (head == 0 || !(ap->tap_used & (1ULL << i)))
			continue;
		err = dsl_clonedup_tview_find_lineage(v, head, guid,
		    &lin);
		if (err == 0) {
			a->a_lin[i] = lin;
			continue;
		}
		if (err != ENOENT)
			return (err);
		mutex_enter(&tb->dtb_lock);
		for (pl = list_head(&tb->dtb_app_lins); pl != NULL;
		    pl = list_next(&tb->dtb_app_lins, pl)) {
			if (pl->pl_head == head &&
			    pl->pl_guid == guid) {
				lin = pl->pl_lin;
				break;
			}
		}
		mutex_exit(&tb->dtb_lock);
		if (pl != NULL) {
			a->a_lin[i] = lin;
			li->li_need = MAX(li->li_need, lin + 1);
			continue;
		}
		for (j = 0; j < li->li_nlins; j++) {
			if (li->li_lins[j].dlp_head == head &&
			    li->li_lins[j].dlp_guid == guid)
				break;
		}
		if (j == li->li_nlins) {
			if (li->li_nlin + j > DCT_LINEAGE_MAX)
				continue;
			li->li_lins[j].dlp_head = head;
			li->li_lins[j].dlp_guid = guid;
			li->li_nlins++;
		}
		a->a_lin[i] = li->li_nlin + j;
	}
	return (0);
}

/* e with its head index turned into a lineage, or B_FALSE. */
static boolean_t
dct_app_entry(const dct_app_t *a, const dsl_clonedup_tent_t *in,
    dsl_clonedup_tent_t *out)
{
	uint64_t h = DCT_LINEAGE(in);

	*out = *in;
	if (in->dte_w[2] & DCT_W2_TOMB) {
		out->dte_w[1] &= ~DCT_OBJ_MAX;
		out->dte_w[2] = DCT_W2_TOMB;
		out->dte_w[3] = 0;
		return (B_TRUE);
	}
	if (h >= DCT_APP_HEADS || a->a_lin[h] > DCT_LINEAGE_MAX)
		return (B_FALSE);
	out->dte_w[3] = DCT_LBIRTH(in) |
	    (a->a_lin[h] << DCT_LBIRTH_BITS);
	return (B_TRUE);
}

/*
 * Which lineages of v a fold or a rewrite drops: those the
 * dictionary marks dead, and those whose head is gone, checked
 * DCT_HOLD_BATCH under one config lock hold.  NULL for none.
 */
static uint8_t *
dct_dead_map(dsl_pool_t *dp, dsl_clonedup_tview_t *v, uint64_t *np)
{
	dsl_clonedup_tlin_phys_t ph;
	uint64_t n = v->v_nlin;
	uint8_t *dead;

	*np = n;
	if (n == 0)
		return (NULL);
	dead = vmem_zalloc(n, KM_SLEEP);
	for (uint64_t i = 0; i < n; i += DCT_HOLD_BATCH) {
		uint64_t end = MIN(n, i + DCT_HOLD_BATCH);

		dsl_pool_config_enter(dp, FTAG);
		for (uint64_t j = i; j < end; j++) {
			dsl_dataset_t *ds;
			boolean_t alive = B_FALSE;

			if (dsl_clonedup_tview_lineage(v, j,
			    &ph) == 0 &&
			    !(ph.dlp_flags & DLP_F_DEAD) &&
			    ph.dlp_head != 0 &&
			    dsl_dataset_hold_obj(dp,
			    ph.dlp_head, FTAG, &ds) == 0) {
				alive = !ds->ds_is_snapshot &&
				    dsl_dataset_phys(ds)->ds_guid ==
				    ph.dlp_guid;
				dsl_dataset_rele(ds, FTAG);
			}
			dead[j] = !alive;
		}
		dsl_pool_config_exit(dp, FTAG);
	}
	return (dead);
}

static void
dct_app_dead(dct_app_t *a)
{
	if (a->a_dead == NULL)
		a->a_dead = dct_dead_map(a->a_dcl->dcl_dp, a->a_v,
		    &a->a_ndead);
}

static boolean_t
dct_app_isdead(const dct_app_t *a, const dsl_clonedup_tent_t *e)
{
	uint64_t lin = DCT_LINEAGE(e);

	if (e->dte_w[2] & DCT_W2_TOMB)
		return (B_FALSE);
	/* a lineage this write adds is alive */
	return (lin < a->a_ndead && a->a_dead[lin]);
}

/*
 * Batch i of sub, one on disk, leaves the log: its record comes off
 * the log ZAP and its objects retire.  B_FALSE when the install has
 * no room for one more.
 */
static boolean_t
dct_app_unlog(dct_app_t *a, int s, uint_t i)
{
	dct_lins_t *li = a->a_li;
	const dsl_clonedup_tbatch_t *b = &a->a_log[s][i];

	ASSERT3P(a->a_lbld[s][i], ==, NULL);
	if (li->li_ndrop == DCT_LDROP)
		return (B_FALSE);
	li->li_drop[li->li_ndrop++] = b->dtg_seq;
	dct_u64_push(&li->li_ret, &li->li_nret, &li->li_retcap,
	    b->dtg_seg);
	dct_u64_push(&li->li_ret, &li->li_nret, &li->li_retcap,
	    b->dtg_fence);
	li->li_struct = B_TRUE;
	for (uint_t j = i; j + 1 < a->a_nlog[s]; j++) {
		a->a_log[s][j] = a->a_log[s][j + 1];
		a->a_lbld[s][j] = a->a_lbld[s][j + 1];
	}
	a->a_nlog[s]--;
	return (B_TRUE);
}

/*
 * Join batches i and i + 1 of sub, on disk and next to each other in
 * age.  The newer one's entry for a key wins, and entries the cursor
 * has folded go.  The result records the cursor it was read with, so
 * it reads as the pair did however the cursor moves after.  It takes
 * the newer one's number, so its place in the age order stays.
 */
static int
dct_app_merge(dct_app_t *a, int s, uint_t i)
{
	dct_lins_t *li = a->a_li;
	dsl_clonedup_tbatch_t pair[2];
	dct_ladd_t *la;
	dct_bld_t *b;
	dct_cur_t cu;
	dct_kv_t kv;
	uint64_t n = 0;

	pair[0] = a->a_log[s][i];
	pair[1] = a->a_log[s][i + 1];
	b = dct_bld_new(&a->a_w, a->a_policy);
	dct_cur_init(&cu, a->a_dcl, &a->a_rs, s, NULL, 0, B_FALSE);
	dct_cur_log(&cu, pair, 2, a->a_fkey, a->a_fepoch, 0,
	    UINT64_MAX);
	while (a->a_w.w_err == 0 && dct_cur_next(&cu, &kv)) {
		if ((++n & 1023) == 0 && dct_wstop(&a->a_w)) {
			a->a_w.w_err = SET_ERROR(EINTR);
			break;
		}
		if (kv.kv_log_ok)
			dct_bld_put(&a->a_w, b, &kv.kv_log);
	}
	dct_cur_fini(&cu);
	dct_bld_finish(&a->a_w, b);
	if (a->a_w.w_err != 0)
		return (a->a_w.w_err);
	VERIFY(dct_app_unlog(a, s, i + 1));
	VERIFY(dct_app_unlog(a, s, i));
	a->a_budget -= MIN(a->a_budget,
	    dct_bld_bytes(pair[0].dtg_count + pair[1].dtg_count));
	li->li_merges++;
	if (b->b_count == 0)
		return (0);
	for (uint_t j = a->a_nlog[s]; j > i; j--) {
		a->a_log[s][j] = a->a_log[s][j - 1];
		a->a_lbld[s][j] = a->a_lbld[s][j - 1];
	}
	a->a_log[s][i] = pair[1];
	a->a_log[s][i].dtg_count = b->b_count;
	a->a_log[s][i].dtg_key = a->a_fkey;
	a->a_log[s][i].dtg_epoch = a->a_fepoch;
	a->a_lbld[s][i] = b;
	a->a_nlog[s]++;
	la = &li->li_add[li->li_nadd++];
	memset(la, 0, sizeof (*la));
	la->la_b = a->a_log[s][i];
	la->la_b.dtg_policy = a->a_policy;
	la->la_bld = b;
	return (0);
}

/*
 * The adjacent pair of sub's batches on disk with the fewest entries
 * that the budget takes, or whatever its size with force, as the
 * zthr merges, or -1.
 */
static int
dct_app_pair(const dct_app_t *a, int s, boolean_t force)
{
	const dsl_clonedup_tbatch_t *l = a->a_log[s];
	uint64_t least = UINT64_MAX;
	int best = -1;

	for (uint_t i = 0; i + 1 < a->a_nlog[s]; i++) {
		uint64_t t = l[i].dtg_count + l[i + 1].dtg_count;

		if (a->a_lbld[s][i] != NULL ||
		    a->a_lbld[s][i + 1] != NULL || (!force &&
		    dct_bld_bytes(t) > a->a_budget))
			continue;
		if (t < least) {
			least = t;
			best = i;
		}
	}
	return (best);
}

/*
 * Merge the smallest adjacent pairs that the budget takes while the
 * log, with the batches of installs in flight and the new one, would
 * hold more than DCT_LOG_MAX.  A receive merges nothing past its
 * budget.  The zthr merges a log that holds more than DCT_LOG_SOFT,
 * see dsl_clonedup_table_log_merge(), and a write waits for it only
 * when the log has no place left, see dct_app_full().
 */
static int
dct_app_merges(dct_app_t *a, const boolean_t *add)
{
	dct_lins_t *li = a->a_li;

	for (int s = 0; s < DCT_NSUB; s++) {
		uint64_t more = a->a_padd[s] + (add[s] ? 1 : 0);

		while (a->a_nlog[s] + more > DCT_LOG_MAX &&
		    li->li_ndrop + 2 <= DCT_LDROP &&
		    li->li_nadd < ARRAY_SIZE(li->li_add) - DCT_NSUB) {
			int i = dct_app_pair(a, s, B_FALSE);
			int err;

			if (i < 0)
				break;
			if ((err = dct_app_merge(a, s, i)) != 0)
				return (err);
		}
	}
	return (0);
}

/*
 * The range a fold step at key takes: the record that holds key, or
 * the largest aligned range from key that no record overlaps and
 * that ends at limit or below.
 */
static void
dct_fold_span(const dsl_clonedup_tview_t *v, uint64_t key,
    uint64_t limit, uint64_t *lop, uint64_t *bitsp,
    const dsl_clonedup_range_t **rp)
{
	const dsl_clonedup_range_t *r = dct_view_range(v, key);
	uint64_t last = limit;
	uint64_t bits;

	*rp = r;
	if (r != NULL) {
		*lop = r->dcr_lo;
		*bitsp = r->dcr_bits;
		return;
	}
	for (uint64_t i = 0; i < v->v_nr; i++) {
		if (v->v_r[i].dcr_lo > key) {
			last = MIN(last, v->v_r[i].dcr_lo - 1);
			break;
		}
	}
	/* the lowest set bit of key bounds how far it aligns */
	bits = key == 0 ? 0 : 65 - highbit64(key & (~key + 1));
	while (bits < 64 && dct_hi(key, bits) > last)
		bits++;
	*lop = key;
	*bitsp = bits;
}

/*
 * The log's entries in a range of bits, from the counts.  Each
 * batch counts one at least, as a step that takes one entry
 * writes a whole block.
 */
static uint64_t
dct_fold_logent(const dct_app_t *a, int s, uint64_t bits)
{
	uint64_t est = 0;

	for (uint_t i = 0; i < a->a_nlog[s]; i++)
		est += MAX(1,
		    dct_shr(a->a_log[s][i].dtg_count, bits));
	return (est);
}

/*
 * Whether a fold step over r writes an overlay of sub: whenever sub
 * has a base there, as only the zthr and a run rewrite a base.
 */
static boolean_t
dct_fold_ovl(const dsl_clonedup_range_t *r, int s)
{
	return (r != NULL && r->dcr_lv[s][DCT_BASE].dtv_seg != 0);
}

/*
 * Bytes a fold step over r writes, from the counts.  Each sub-table
 * with a log writes one builder of the log's share and the overlay,
 * into a new overlay, or into a new base where it has none.
 */
static uint64_t
dct_fold_est(const dct_app_t *a, const dsl_clonedup_range_t *r,
    uint64_t bits)
{
	uint64_t bytes = 0;

	for (int s = 0; s < DCT_NSUB; s++) {
		uint64_t n;

		if (a->a_nlog[s] == 0)
			continue;
		n = dct_fold_logent(a, s, bits);
		if (r != NULL)
			n += r->dcr_lv[s][DCT_OVERLAY].dtv_count;
		bytes += dct_bld_bytes(n);
	}
	return (bytes);
}

/*
 * Fold the log over one range of sub into a new overlay, or into a
 * new base where sub has none.  Dead lineages go: a base leaves them
 * out and an overlay puts a tombstone in their place.  A sub-table
 * with no log keeps its levels.
 */
static void
dct_fold_sub(dct_app_t *a, dct_fout_t *fo, int s, uint64_t fkey,
    uint64_t fepoch)
{
	const dsl_clonedup_range_t *r = fo->fo_had ? &fo->fo_old :
	    NULL;
	boolean_t ovl;
	dct_bld_t *b;
	dct_cur_t cu;
	dct_kv_t kv;

	if (a->a_nlog[s] == 0)
		return;
	ovl = dct_fold_ovl(r, s);
	b = dct_bld_new(&a->a_w, a->a_policy);
	fo->fo_overlay[s] = ovl;
	fo->fo_bld[s] = b;
	dct_cur_init(&cu, a->a_dcl, &a->a_rs, s, r, r != NULL ? 1 : 0,
	    !ovl);
	dct_cur_log(&cu, a->a_log[s], a->a_nlog[s], fkey, fepoch,
	    fo->fo_lo, dct_hi(fo->fo_lo, fo->fo_bits));
	while (dct_cur_next(&cu, &kv)) {
		dsl_clonedup_tent_t e;

		if (!dct_in(DCT_KEY(dct_kv_key(&kv)), fo->fo_lo,
		    fo->fo_bits))
			continue;
		if (!ovl) {
			if (!kv.kv_fin_ok || dct_app_isdead(a,
			    &kv.kv_fin))
				continue;
			dct_bld_put(&a->a_w, b, &kv.kv_fin);
			fo->fo_ents[s]++;
			if (kv.kv_fin.dte_w[2] & DCT_W2_REHOME)
				fo->fo_rehome++;
			continue;
		}
		if (kv.kv_log_ok)
			e = kv.kv_log;
		else if (kv.kv_ovl_ok)
			e = kv.kv_ovl;
		else
			continue;
		if (dct_app_isdead(a, &e)) {
			e.dte_w[1] &= ~DCT_OBJ_MAX;
			e.dte_w[2] = DCT_W2_TOMB;
			e.dte_w[3] = 0;
		}
		dct_bld_put(&a->a_w, b, &e);
		if (!(e.dte_w[2] & DCT_W2_TOMB) && !kv.kv_ovl_ok)
			fo->fo_ents[s]++;
	}
	dct_cur_fini(&cu);
	dct_bld_finish(&a->a_w, b);
}

/*
 * Fold from the cursor, DCT_FOLD_MAX records at most, until the fold
 * has written 8 times the entries the receive brought, the next step
 * would start at or past the first step's first key one epoch on,
 * the next step would pass the budget, or it would take a record
 * that waits for the zthr to rewrite its base, see dct_rw_due().
 * Every step writes an overlay over a base, and none rewrites a
 * base.  The first step goes whatever it writes, so the cursor moves
 * on however large a record is.  What it writes past the budget is
 * the overlay and log share of one record whose overlay is within
 * 1/8 of its base.  A record that waits stops the fold, at the first
 * step too, until the zthr has rewritten it.  The first step starts
 * at the first key of the record that holds the cursor, which may
 * be below the cursor, and every later step starts where the one
 * before it ended, so no step takes a range twice.  Each step reads
 * the log as the cursor stands at its start.  The install builds
 * the records, see dct_fold_record().
 */
static int
dct_app_fold(dct_app_t *a, uint64_t nent)
{
	dsl_clonedup_tview_t *v = a->a_v;
	dct_lins_t *li = a->a_li;
	uint64_t fkey = a->a_fkey;
	uint64_t fepoch = a->a_fepoch;
	uint64_t written = 0;
	uint64_t wents = 0;
	uint64_t flo = 0;

	li->li_rcap = DCT_FOLD_MAX;
	li->li_old = kmem_zalloc(li->li_rcap * sizeof (*li->li_old),
	    KM_SLEEP);
	li->li_new = kmem_zalloc(li->li_rcap * sizeof (*li->li_new),
	    KM_SLEEP);
	li->li_fo = kmem_zalloc(DCT_FOLD_MAX * sizeof (dct_fout_t),
	    KM_SLEEP);
	dct_app_dead(a);
	while (wents < 8 * nent && li->li_nfo < DCT_FOLD_MAX) {
		dct_fout_t *fo = &li->li_fo[li->li_nfo];
		const dsl_clonedup_range_t *r;
		uint64_t lo;
		uint64_t bits;
		uint64_t hi;

		/* past the wrap, a step ends short of the first */
		dct_fold_span(v, fkey, fepoch > a->a_fepoch ?
		    flo - 1 : UINT64_MAX, &lo, &bits, &r);
		if (li->li_nfo == 0)
			flo = lo;
		if (dct_rw_due(r)) {
			/* the zthr may have given up on it */
			dct_rw_want(a->a_dcl);
			break;
		}
		if (li->li_nfo > 0 && written + dct_fold_est(a, r,
		    bits) > a->a_budget)
			break;
		memset(fo, 0, sizeof (*fo));
		fo->fo_lo = lo;
		fo->fo_bits = bits;
		if (r != NULL) {
			fo->fo_old = *r;
			fo->fo_had = B_TRUE;
			li->li_old[li->li_nold++] = *r;
		}
		li->li_nfo++;
		for (int s = 0; s < DCT_NSUB; s++) {
			dct_bld_t *b;

			dct_fold_sub(a, fo, s, fkey, fepoch);
			if ((b = fo->fo_bld[s]) == NULL)
				continue;
			wents += b->b_count;
			written += dct_bld_bytes(b->b_count);
		}
		hi = dct_hi(lo, bits);
		if (hi == UINT64_MAX) {
			fkey = 0;
			fepoch++;
		} else {
			fkey = hi + 1;
		}
		if (fepoch > a->a_fepoch && fkey >= flo)
			break;
		if (dct_wstop(&a->a_w)) {
			/* a push with an error frees the chunk */
			a->a_w.w_err = SET_ERROR(EINTR);
			dct_push(&a->a_w);
			return (a->a_w.w_err);
		}
	}
	if (a->a_w.w_err != 0)
		return (a->a_w.w_err);
	if (li->li_nfo == 0)
		return (0);
	li->li_fold = B_TRUE;
	li->li_struct = B_TRUE;
	li->li_fkey = fkey;
	li->li_fepoch = fepoch;
	a->a_fkey = fkey;
	a->a_fepoch = fepoch;
	a->a_budget -= MIN(a->a_budget, written);
	/* batches the cursor has passed all of go */
	for (int s = 0; s < DCT_NSUB; s++) {
		for (uint_t i = 0; i < a->a_nlog[s]; ) {
			if (!dct_batch_gone(&a->a_log[s][i], fkey,
			    fepoch) || !dct_app_unlog(a, s, i))
				i++;
		}
	}
	return (0);
}

static boolean_t
dct_run_active(dsl_clonedup_t *dcl)
{
	boolean_t active;

	mutex_enter(&dcl->dcl_lock);
	active = dct_tw(dcl)->tw_active;
	mutex_exit(&dcl->dcl_lock);
	return (active);
}

/*
 * Whether ap's write will likely rewrite range records: it becomes
 * the base of an empty table, or the log passes 1/8 of the base.
 */
static boolean_t
dct_app_rewrites(const dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	const dsl_clonedup_tview_t *v = a->a_v;
	uint64_t n = zfs_btree_numnodes(&ap->tap_ents[DCT_SHARED]);

	if (a->a_all)
		n += zfs_btree_numnodes(&ap->tap_ents[DCT_UNSHARED]);
	if (v->v_nr == 0 && v->v_nbatch == 0)
		return (B_TRUE);
	return ((v->v_logent[DCT_SHARED] + v->v_logent[DCT_UNSHARED] +
	    n) * 8 > v->v_base);
}

/*
 * Whether a receive's write needs its prep: the table, its log or
 * recv_pending is missing, an earlier write left objects on
 * recv_pending, or the table is of an earlier version.  Most writes
 * need none.  *errp is what dct_root_v() said.
 */
static boolean_t
dct_prep_needed(dsl_clonedup_t *dcl, int *errp)
{
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	boolean_t need = B_TRUE;
	uint64_t root;
	uint64_t obj;
	uint64_t n = 1;
	int err;

	dsl_pool_config_enter(dp, FTAG);
	err = dct_root_v(dcl, mos, &root);
	if (err == ENOTSUP || (err == 0 &&
	    (dct_get(mos, root, DCT_ROOT_DISCARD) != 0 ||
	    (dct_get(mos, root, DCT_ROOT_LOG) != 0 &&
	    (obj = dct_get(mos, root, DCT_ROOT_RPENDING)) != 0 &&
	    zap_count(mos, obj, &n) == 0 && n == 0))))
		need = B_FALSE;
	dsl_pool_config_exit(dp, FTAG);
	*errp = err;
	return (need);
}

/* The view of a table that the prep is about to make. */
static void
dct_view_empty(dsl_clonedup_t *dcl, dsl_clonedup_tview_t **vp)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tview_t *v = kmem_zalloc(sizeof (*v), KM_SLEEP);

	v->v_dcl = dcl;
	v->v_time = gethrtime();
	mutex_enter(&tb->dtb_lock);
	v->v_epoch = tb->dtb_epoch;
	v->v_gen = tb->dtb_gen;
	v->v_rgen = tb->dtb_rgen;
	v->v_lgen = tb->dtb_lgen;
	mutex_exit(&tb->dtb_lock);
	*vp = v;
}

/*
 * Write ap's entries.  The batch becomes the base of a table that has
 * neither a base nor a log, and goes on the log otherwise.  Before
 * it, a log past 1/8 of the base folds, and a log that would pass
 * DCT_LOG_MAX batches merges, each only as the installs in flight
 * and the zthr's merges allow.  The budget is what w_limit leaves
 * after the batch, in the bytes dct_room() counts, see
 * dct_bld_bytes().  It bounds what the merges and the fold write past
 * the first fold step.  A write whose batch and first fold step fit
 * in w_limit, and whose later fold steps write no more than
 * dct_fold_est() says, puts at most w_limit into one txg, so
 * dct_room() never makes it wait.  A log that the batch leaves past
 * DCT_LOG_SOFT wakes the zthr to merge it, once the install counts
 * in dtb_app_nadd, which the zthr reads.  The fold and the merges
 * read only what is on disk.  The view the write starts from is
 * pinned, and the install checks that what it read is still there.
 */
static int
dct_append(dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tview_t *v = a->a_v;
	dct_lins_t *li = a->a_li;
	uint64_t nent = 0;
	uint64_t cost = 0;
	uint64_t logents = 0;
	boolean_t asbase = a->a_ranges && v->v_nr == 0 &&
	    v->v_nbatch == 0;
	boolean_t add[DCT_NSUB] = { B_FALSE, B_FALSE };
	dct_bld_t *b[DCT_NSUB] = { NULL, NULL };
	int err;

	if ((err = dct_app_lineages(a, ap)) != 0)
		return (err);
	/* a run owns the dictionary's end, so write nothing now */
	if (li->li_nlins > 0 && dct_run_active(dcl))
		return (SET_ERROR(EBUSY));
	for (int s = 0; s < DCT_NSUB; s++) {
		uint64_t n = zfs_btree_numnodes(&ap->tap_ents[s]);

		a->a_nlog[s] = v->v_nlog[s];
		memcpy(a->a_log[s], v->v_log[s],
		    v->v_nlog[s] * sizeof (dsl_clonedup_tbatch_t));
		for (uint_t i = 0; i < a->a_nlog[s]; i++)
			logents += a->a_log[s][i].dtg_count;
		/* scope dups now, whatever it was in the pass */
		if (n == 0 || (s == DCT_UNSHARED && !a->a_all))
			continue;
		add[s] = B_TRUE;
		nent += n;
		cost += dct_bld_bytes(n);
	}
	/* the merges and the fold take what the txg has left */
	a->a_budget = a->a_w.w_limit;
	a->a_budget -= MIN(a->a_budget, cost);

	if (!asbase && a->a_ranges && nent > 0 && logents > 0 &&
	    (logents + nent) * 8 > v->v_base &&
	    (err = dct_app_fold(a, nent)) != 0)
		return (err);
	/* a fold that took no range leaves the records to the zthr */
	if (!asbase && a->a_ranges && !li->li_fold) {
		dct_ranges_exit(dcl);
		a->a_ranges = B_FALSE;
	}
	if (!asbase && a->a_merge) {
		if ((err = dct_app_merges(a, add)) != 0)
			return (err);
		/* batches an earlier fold passed all of go now */
		for (uint_t i = 0; i < v->v_ngone &&
		    li->li_ndrop < DCT_LDROP; i++) {
			const dsl_clonedup_tbatch_t *g =
			    &v->v_gone[i];

			li->li_drop[li->li_ndrop++] = g->dtg_seq;
			dct_u64_push(&li->li_ret, &li->li_nret,
			    &li->li_retcap, g->dtg_seg);
			dct_u64_push(&li->li_ret, &li->li_nret,
			    &li->li_retcap, g->dtg_fence);
			li->li_struct = B_TRUE;
		}
	}

	for (int s = 0; s < DCT_NSUB; s++) {
		zfs_btree_index_t idx;
		dsl_clonedup_tent_t *e;

		if (!add[s])
			continue;
		/* dct_app_full() waited for a place, so never here */
		if (!asbase && a->a_nlog[s] + a->a_padd[s] + 1 >
		    DCT_LOG_SLOTS) {
			DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full, and drops a "
			    "batch", spa_name(dcl->dcl_dp->dp_spa));
			continue;
		}
		b[s] = dct_bld_new(&a->a_w, a->a_policy);
		for (e = zfs_btree_first(&ap->tap_ents[s],
		    &idx); e != NULL;
		    e = zfs_btree_next(&ap->tap_ents[s], &idx,
		    &idx)) {
			dsl_clonedup_tent_t x;

			if (!dct_app_entry(a, e, &x)) {
				DCL_BUMP(dcl, DCK_TABLE_NO_ENTRY, 1);
				continue;
			}
			/* a base holds no tombstones */
			if (asbase && (x.dte_w[2] & DCT_W2_TOMB))
				continue;
			dct_bld_put(&a->a_w, b[s], &x);
		}
		dct_bld_finish(&a->a_w, b[s]);
		if (a->a_nlog[s] + a->a_padd[s] + 1 > DCT_LOG_SOFT)
			a->a_want = B_TRUE;
	}
	dct_push(&a->a_w);
	if (a->a_w.w_err != 0)
		return (a->a_w.w_err);
	if (asbase) {
		li->li_rcap = 1;
		li->li_old = kmem_zalloc(sizeof (*li->li_old),
		    KM_SLEEP);
		li->li_new = kmem_zalloc(sizeof (*li->li_new),
		    KM_SLEEP);
		for (int s = 0; s < DCT_NSUB; s++)
			li->li_base[s] = b[s];
		li->li_asbase = B_TRUE;
		li->li_struct = B_TRUE;
		return (0);
	}
	for (int s = 0; s < DCT_NSUB; s++) {
		dct_ladd_t *la;

		if (b[s] == NULL || b[s]->b_count == 0 ||
		    li->li_nadd == ARRAY_SIZE(li->li_add))
			continue;
		la = &li->li_add[li->li_nadd++];
		memset(la, 0, sizeof (*la));
		la->la_b.dtg_sub = s;
		la->la_b.dtg_policy = a->a_policy;
		la->la_bld = b[s];
		la->la_new = B_TRUE;
		li->li_adds[s]++;
	}
	return (0);
}

/*
 * Hand the install to sync, after every chunk it names.  It counts
 * in dtb_app_pend until it has run, and takes the builders, its new
 * lineages and the right to the range records with it.
 */
static int
dct_lins_hand(dct_app_t *a)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dct_lins_t *li = a->a_li;
	list_t lins;
	uint64_t txg;
	int err;

	list_create(&lins, sizeof (dct_plin_t),
	    offsetof(dct_plin_t, pl_node));
	list_move_tail(&li->li_blds, &a->a_w.w_blds);
	li->li_ranges = a->a_ranges;
	a->a_ranges = B_FALSE;
	a->a_li = NULL;
	li->li_counted = B_TRUE;
	mutex_enter(&tb->dtb_lock);
	li->li_seq = ++tb->dtb_app_seq;
	mutex_exit(&tb->dtb_lock);
	for (uint_t j = 0; j < li->li_nlins; j++) {
		dct_plin_t *pl = kmem_alloc(sizeof (*pl), KM_SLEEP);

		pl->pl_head = li->li_lins[j].dlp_head;
		pl->pl_guid = li->li_lins[j].dlp_guid;
		pl->pl_lin = li->li_nlin + j;
		pl->pl_seq = li->li_seq;
		list_insert_tail(&lins, pl);
	}
	mutex_enter(&tb->dtb_lock);
	tb->dtb_app_pend++;
	if (li->li_struct)
		tb->dtb_app_spend++;
	for (int s = 0; s < DCT_NSUB; s++)
		tb->dtb_app_nadd[s] += li->li_adds[s];
	list_move_tail(&tb->dtb_app_lins, &lins);
	if (li->li_nlins > 0)
		tb->dtb_app_nlin = li->li_nlin + li->li_nlins;
	mutex_exit(&tb->dtb_lock);
	list_destroy(&lins);
	err = dct_dispatch(dcl->dcl_dp, dct_lins_sync, li, &txg);
	if (err != 0) {
		dct_lins_unreserve(li);
		dct_lins_release(li);
		dct_lins_free(li);
	}
	return (err);
}

/*
 * Sample the installs in flight, then read the view the write starts
 * from.  The prep goes to sync ahead of the write's chunks and its
 * install when the table needs one.  *verrp is what dct_root_v()
 * said.
 */
static int
dct_app_open(dct_app_t *a, dsl_clonedup_tapp_t *ap, int *verrp)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dct_prep_t *pr;
	dct_plin_t *pl;
	uint64_t txg;
	int err = 0;

	mutex_enter(&tb->dtb_lock);
	/* lineages of installs that have all run are on disk */
	if (tb->dtb_app_pend == 0) {
		while ((pl = list_remove_head(&tb->dtb_app_lins)) !=
		    NULL)
			kmem_free(pl, sizeof (*pl));
		tb->dtb_app_nlin = 0;
	}
	a->a_pend = tb->dtb_app_pend;
	a->a_mfail = tb->dtb_merge_fail;
	/* neither while the zthr merges, see its merge */
	a->a_fold = tb->dtb_app_pend == 0 && !tb->dtb_merging;
	a->a_merge = tb->dtb_app_spend == 0 && !tb->dtb_merging;
	tb->dtb_app_srights = a->a_fold || a->a_merge;
	for (int s = 0; s < DCT_NSUB; s++)
		a->a_padd[s] = tb->dtb_app_nadd[s];
	a->a_pnlin = tb->dtb_app_nlin;
	mutex_exit(&tb->dtb_lock);

	*verrp = 0;
	if (dct_prep_needed(dcl, verrp)) {
		pr = kmem_zalloc(sizeof (*pr), KM_SLEEP);
		pr->pr_dcl = dcl;
		pr->pr_epoch = a->a_w.w_epoch;
		err = dct_dispatch(dcl->dcl_dp, dct_prep_sync, pr,
		    &txg);
		if (err != 0)
			kmem_free(pr, sizeof (*pr));
	}
	/* a table of another version takes no write */
	if (err == 0 && *verrp != 0 && *verrp != ENOENT)
		err = SET_ERROR(ENOTSUP);
	if (err == 0) {
		err = dsl_clonedup_tview_open(dcl, &a->a_v);
		if (err == ENOENT && *verrp == ENOENT) {
			dct_view_empty(dcl, &a->a_v);
			err = 0;
		}
	}
	/*
	 * A write that rewrites range records holds the right to do
	 * so from its view until its install has run, as a run's
	 * TABLE phase does, so neither installs over records the
	 * other read.  It does not wait for the right.  Without it,
	 * the batch goes on the log and nothing folds.
	 */
	if (err == 0 && a->a_fold && dct_app_rewrites(a, ap) &&
	    dct_ranges_enter(dcl, NULL, B_FALSE)) {
		a->a_ranges = B_TRUE;
		dsl_clonedup_tview_close(a->a_v);
		a->a_v = NULL;
		err = dsl_clonedup_tview_open(dcl, &a->a_v);
		if (err == ENOENT && *verrp == ENOENT) {
			dct_view_empty(dcl, &a->a_v);
			err = 0;
		}
	}
	return (err);
}

/*
 * Whether the log, with the batches of the installs in flight, has
 * no place for the write's batch.  The write then waits for those
 * installs, and with none in flight for the zthr to merge.
 */
static boolean_t
dct_app_full(const dct_app_t *a, dsl_clonedup_tapp_t *ap)
{
	const dsl_clonedup_tview_t *v = a->a_v;

	for (int s = 0; s < DCT_NSUB; s++) {
		if (zfs_btree_numnodes(&ap->tap_ents[s]) == 0 ||
		    (s == DCT_UNSHARED && !a->a_all))
			continue;
		if (v->v_nlog[s] + a->a_padd[s] + 1 > DCT_LOG_SLOTS)
			return (B_TRUE);
	}
	return (B_FALSE);
}

/* Why a write drops its batch rather than wait for a place. */
#define	DCT_DROP_FAIL	1	/* a merge of the zthr's failed */
#define	DCT_DROP_RUN	2	/* a run's phase holds the zthr */

/*
 * Wait until the log may have a place: the installs in flight have
 * run, if the view had any, and otherwise batches have left the log
 * since the view read dtb_lgen as lgen, as a merge of the zthr's
 * takes them out.  Neither wait makes a txg close.  An install runs
 * with the txg it is in, which closes on its own by time or with
 * another sync task, and the zthr writes as txgs turn over on their
 * own.  The wait ends as a stop of the write does: on a signal, an
 * export, a suspend or a discard.  Unless the log may have a place
 * by then, it ends with *dropp set once a run's phase takes the zthr,
 * and, for a wait on the zthr, once a merge of the zthr's has failed
 * since the view.
 */
static int
dct_app_queue(dct_app_t *a, uint64_t lgen, int *dropp)
{
	dsl_clonedup_t *dcl = a->a_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;

	for (;;) {
		boolean_t run;

		if (dct_wstop(&a->a_w))
			return (SET_ERROR(EINTR));
		/* the zthr yields to the run, see dct_rw_stop() */
		run = dct_rw_stop(dcl, NULL);
		mutex_enter(&tb->dtb_lock);
		if (tb->dtb_app_pend == 0 && (a->a_pend > 0 ||
		    tb->dtb_lgen != lgen)) {
			mutex_exit(&tb->dtb_lock);
			return (0);
		}
		/* a run's phase drops only what nothing can place */
		if (run && (tb->dtb_app_pend > 0 || tb->dtb_merging))
			run = B_FALSE;
		if (run || (a->a_pend == 0 &&
		    tb->dtb_merge_fail != a->a_mfail)) {
			mutex_exit(&tb->dtb_lock);
			*dropp = run ? DCT_DROP_RUN : DCT_DROP_FAIL;
			return (0);
		}
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		mutex_exit(&tb->dtb_lock);
	}
}

/*
 * Write what a receive's pass added, after dmu_recv_end() has taken
 * the snapshot that holds it.  One receive at a time builds its write
 * and hands the chunks and the install to the open txg.  Its install
 * syncs with the txg after it, which the receive's next sync task, or
 * the timer, makes.  The write waits for a txg only in two cases.  A
 * write past zfs_clonedup_table_txg_bytes goes on as txgs turn over,
 * see dct_room().  A batch the log has no place for waits for the
 * installs in flight to run, and with none in flight for the zthr to
 * merge.  The write drops its batch instead once a merge of the
 * zthr's fails during that wait.  It also drops it while a run's
 * LOAD, APPLY or TABLE phase holds the zthr and no install or merge
 * in flight can make a place, as no merge comes until the phase
 * ends.  table_append_lost counts both, and
 * table_append_run_lost the second.  The receive's data is in
 * either way, so the write returns 0 then.  A signal ends the wait
 * for another receive's turn and both of those.  A write holds the
 * turn until it has handed its install, and one that rewrites range
 * records also holds the right to them until its install has run.
 * While it waits for txgs to turn over, other receives wait for the
 * turn, a run's TABLE phase waits for the records, and the free pass
 * keeps what its view's pin names.  dct_app_fold() bounds how much
 * of that wait the fold adds.
 */
int
dsl_clonedup_table_append(dsl_clonedup_t *dcl,
    dsl_clonedup_tapp_t *ap)
{
	dsl_clonedup_tbl_t *tb;
	dsl_pool_t *dp;
	spa_t *spa;
	dct_app_t *a;
	uint64_t pol;
	uint64_t queued = 0;
	int drop = 0;
	int verr = 0;
	int err;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return (SET_ERROR(ENOTSUP));
	dp = dcl->dcl_dp;
	spa = dp->dp_spa;
	pol = spa->spa_clonedup_table;
	if (zfs_btree_numnodes(&ap->tap_ents[DCT_SHARED]) +
	    zfs_btree_numnodes(&ap->tap_ents[DCT_UNSHARED]) == 0)
		return (0);
	if (pol == ZPOOL_CLONEDUP_TABLE_OFF || !spa_writeable(spa) ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP))
		return (SET_ERROR(ENOTSUP));

	mutex_enter(&tb->dtb_lock);
	while (tb->dtb_appending) {
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		if (issig()) {
			mutex_exit(&tb->dtb_lock);
			return (SET_ERROR(EINTR));
		}
	}
	tb->dtb_appending = B_TRUE;
	mutex_exit(&tb->dtb_lock);

	a = kmem_zalloc(sizeof (*a), KM_SLEEP);
	a->a_dcl = dcl;
	a->a_rs.trs_ext = B_TRUE;
	a->a_policy = dct_policy(pol);
	a->a_all = dct_scope_all(pol);
	a->a_li = dct_lins_new(dcl);
	a->a_w.w_dcl = dcl;
	a->a_w.w_recv = B_TRUE;
	list_create(&a->a_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	mutex_enter(&tb->dtb_lock);
	a->a_w.w_epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	a->a_li->li_epoch = a->a_w.w_epoch;

	while ((err = dct_app_open(a, ap, &verr)) == 0 &&
	    dct_app_full(a, ap)) {
		uint64_t lgen = a->a_v->v_lgen;

		dsl_clonedup_tview_close(a->a_v);
		a->a_v = NULL;
		if (a->a_ranges) {
			dct_ranges_exit(dcl);
			a->a_ranges = B_FALSE;
		}
		/* a write that waits may neither merge nor fold */
		mutex_enter(&tb->dtb_lock);
		tb->dtb_app_srights = B_FALSE;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
		/*
		 * No zthr merge comes until the run's phase ends.
		 * Drop the batch unless an install or a merge in
		 * flight may still make room for it.
		 */
		if (dct_rw_stop(dcl, NULL) && a->a_pend == 0) {
			boolean_t idle;

			mutex_enter(&tb->dtb_lock);
			idle = tb->dtb_app_pend == 0 &&
			    !tb->dtb_merging;
			mutex_exit(&tb->dtb_lock);
			if (idle) {
				drop = DCT_DROP_RUN;
				break;
			}
		}
		if (a->a_pend > 0 && !(queued & 1)) {
			queued |= 1;
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write waits for the installs in flight, "
			    "as the log has no place for its batch",
			    spa_name(spa));
		} else if (a->a_pend == 0) {
			/* full on disk: the zthr merges it */
			dct_merge_want(dcl);
			if (!(queued & 2)) {
				queued |= 2;
				zfs_dbgmsg("clonedup: %s: a "
				    "receive's table write waits for "
				    "the zthr to merge the log, as "
				    "the log has no place for its "
				    "batch", spa_name(spa));
			}
		}
		if ((err = dct_app_queue(a, lgen, &drop)) != 0 ||
		    drop != 0)
			break;
	}
	if (err == 0 && drop != 0) {
		/* the receive's data is in, only its entries go */
		DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
		if (drop == DCT_DROP_RUN) {
			DCL_BUMP(dcl, DCK_TABLE_APPEND_RUN_LOST, 1);
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full while a run's "
			    "phase holds the zthr, and drops its "
			    "batch", spa_name(spa));
		} else {
			zfs_dbgmsg("clonedup: %s: a receive's table "
			    "write finds the log full after a merge "
			    "of the log failed, and drops its batch",
			    spa_name(spa));
		}
	} else if (err == 0) {
		a->a_li->li_rgen = a->a_v->v_rgen;
		a->a_li->li_vfkey = a->a_fkey = a->a_v->v_fkey;
		a->a_li->li_vfepoch = a->a_fepoch = a->a_v->v_fepoch;
		dct_wlimits(&a->a_w, a->a_policy);
		err = dct_append(a, ap);
	}
	if (err == 0 && drop == 0)
		err = dct_lins_hand(a);
	if (err == 0 && a->a_want)
		dct_merge_want(dcl);
	/* a write that stopped frees the chunk it was filling */
	if (a->a_w.w_cur != NULL) {
		if (a->a_w.w_err == 0)
			a->a_w.w_err = SET_ERROR(EINTR);
		dct_push(&a->a_w);
	}
	if (a->a_w.w_waits > 0) {
		zfs_dbgmsg("clonedup: %s: a receive's table write of "
		    "%llu bytes waited for %llu txgs to turn over, "
		    "at most %llu bytes in one", spa_name(spa),
		    (u_longlong_t)a->a_w.w_bytes,
		    (u_longlong_t)a->a_w.w_waits,
		    (u_longlong_t)a->a_w.w_most);
	}
	if (a->a_ranges)
		dct_ranges_exit(dcl);
	if (a->a_li != NULL)
		dct_lins_free(a->a_li);
	dct_bld_free_all(&a->a_w);
	dsl_clonedup_tview_close(a->a_v);
	if (a->a_dead != NULL)
		vmem_free(a->a_dead, a->a_ndead);
	kmem_free(a, sizeof (*a));

	mutex_enter(&tb->dtb_lock);
	tb->dtb_appending = B_FALSE;
	tb->dtb_app_srights = B_FALSE;
	cv_broadcast(&tb->dtb_cv);
	mutex_exit(&tb->dtb_lock);
	if (err == EBUSY) {
		/* the next run's walk finds what it would add */
		DCL_BUMP(dcl, DCK_TABLE_APPEND_LOST, 1);
		zfs_dbgmsg("clonedup: %s: a receive's table write "
		    "needs a new lineage while a run is active, and "
		    "was dropped", spa_name(spa));
	} else if (err != 0) {
		zfs_dbgmsg("clonedup: %s: a receive's table write "
		    "stopped, error %d", spa_name(spa), err);
	}
	return (err);
}

/*
 * The zthr's base rewrite.  A receive's fold writes an overlay over a
 * base and never the base, so a record that took fold after fold
 * would end with an overlay larger than its base, and every fold of
 * it would write all of that.  Once an overlay passes 1/8 of its
 * base, the record waits for the zthr, which merges base and overlay
 * into a new base and drops the overlay, over as many txgs as that
 * takes at zfs_clonedup_table_txg_bytes a txg.  A record with more
 * entries than one txg takes splits into up to DCT_RW_MAX records,
 * each an aligned part of its keys, so a fold step writes at most
 * the overlay and log share of a record that size.  Dead lineages
 * go, as from any base.  The log and the cursor stay where they are,
 * since the new records read as the old one did.
 *
 * A rewrite holds the right to the range records from its view until
 * its install has run, so no fold and no TABLE phase installs over
 * it.  It does not hold the receives' turn, so receives go on adding
 * batches, up to DCT_LOG_SLOTS, and the zthr merges the log before
 * its next rewrite.  It yields to a run's LOAD, APPLY and TABLE
 * phases, which need the thread, and stops on a cancel, an export or
 * a suspend.  Of a stopped rewrite only the objects on
 * rewrite_pending stay, and the next rewrite or merge of the log, the
 * end of a run or an import frees them, see
 * dsl_clonedup_table_bg_clean().  An import looks for records to
 * rewrite again.
 */
#define	DCT_RW_SHIFT		6
#define	DCT_RW_MAX		(1U << DCT_RW_SHIFT)

typedef struct dct_rw {
	dsl_clonedup_t	*rw_dcl;
	uint64_t	rw_epoch;
	uint64_t	rw_rgen;	/* the view's dtb_rgen */
	dsl_clonedup_range_t rw_old;
	uint_t		rw_n;		/* the records it makes */
	uint64_t	rw_bits;	/* and their bits */
	dct_bld_t	*rw_bld[DCT_RW_MAX][DCT_NSUB];
	uint64_t	rw_ents[DCT_RW_MAX][DCT_NSUB];
	uint64_t	rw_rehome[DCT_RW_MAX];
	list_t		rw_blds;	/* every builder, held */
} dct_rw_t;

/*
 * Whether a run has a phase of its own in the zthr: LOAD, APPLY or
 * TABLE, unless the run is paused.  A receive's pass, which never
 * runs beside a run, keeps its own phases in dcl_phys and drives its
 * apply itself.  dcl_lock is held.
 */
static boolean_t
dct_run_zthr(dsl_clonedup_t *dcl)
{
	uint64_t phase = dcl->dcl_phys.dclp_phase;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dcl->dcl_recv_os == NULL &&
	    dcl->dcl_phys.dclp_state == DSS_SCANNING &&
	    (phase == POOL_CLONEDUP_LOAD ||
	    phase == POOL_CLONEDUP_APPLY ||
	    phase == POOL_CLONEDUP_TABLE) &&
	    !dsl_scan_is_paused_scrub(dcl->dcl_dp->dp_scan));
}

/* Whether the zthr has a log to merge, see dct_merge_want(). */
static boolean_t
dct_merge_due(dsl_clonedup_tbl_t *tb, spa_t *spa)
{
	return (atomic_load_32(&tb->dtb_merge) != 0 &&
	    spa_last_synced_txg(spa) >= tb->dtb_merge_txg);
}

/*
 * Whether the zthr has a log to merge, a base to look for and
 * rewrite, or rewrite_pending to clean, with no phase of a run to
 * work first.  dcl_lock is held.
 */
boolean_t
dsl_clonedup_table_bg_work(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	spa_t *spa = dcl->dcl_dp->dp_spa;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (tb != NULL &&
	    (atomic_load_32(&tb->dtb_rewrite) != 0 ||
	    atomic_load_32(&tb->dtb_wpclean) != 0 ||
	    dct_merge_due(tb, spa)) && !spa_suspended(spa) &&
	    spa->spa_clonedup_table != ZPOOL_CLONEDUP_TABLE_OFF &&
	    spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP) &&
	    !dct_run_zthr(dcl));
}

/* Whether a rewrite stops for the zthr's cancel or for a run. */
static boolean_t
dct_rw_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	boolean_t run;

	if (dct_cancelled(zthr))
		return (B_TRUE);
	mutex_enter(&dcl->dcl_lock);
	run = dct_run_zthr(dcl);
	mutex_exit(&dcl->dcl_lock);
	return (run);
}

static void
dct_rw_free(dct_rw_t *rw)
{
	dct_bld_t *b;

	while ((b = list_remove_head(&rw->rw_blds)) != NULL)
		dct_bld_rele(b);
	list_destroy(&rw->rw_blds);
	kmem_free(rw, sizeof (*rw));
}

/* The first record from key on, round to the start, that waits. */
static const dsl_clonedup_range_t *
dct_rw_find(const dsl_clonedup_tview_t *v, uint64_t key)
{
	uint64_t first = 0;

	while (first < v->v_nr && v->v_r[first].dcr_lo < key)
		first++;
	for (uint64_t i = 0; i < v->v_nr; i++) {
		const dsl_clonedup_range_t *r =
		    &v->v_r[(first + i) % v->v_nr];

		if (dct_rw_due(r))
			return (r);
	}
	return (NULL);
}

/*
 * Before a rewrite writes: rewrite_pending is made if the table has
 * none, and what a stopped rewrite left on it goes.  Only the zthr
 * writes there, and a rewrite's install has run, or the rewrite has
 * stopped, before the next one hands this over.
 */
static void
dct_rw_prep_sync(void *arg, dmu_tx_t *tx)
{
	dct_prep_t *pr = arg;
	dsl_clonedup_t *dcl = pr->pr_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;
	uint64_t obj;

	if (dct_epoch_ok(dcl->dcl_tbl, pr->pr_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0) {
		obj = dct_get(mos, root, DCT_ROOT_WPENDING);
		if (obj == 0) {
			obj = zap_create(mos, DMU_OTN_ZAP_METADATA,
			    DMU_OT_NONE, 0, tx);
			dct_set(mos, root, DCT_ROOT_WPENDING, obj,
			    tx);
		} else {
			dct_retire_all(dp, root, obj, 0, tx);
		}
	}
	kmem_free(pr, sizeof (*pr));
}

/* Hand func a prep of the table as of epoch, to the open txg. */
static int
dct_prep_hand(dsl_clonedup_t *dcl, dsl_syncfunc_t *func,
    uint64_t epoch)
{
	dct_prep_t *pr = kmem_zalloc(sizeof (*pr), KM_SLEEP);
	uint64_t txg;
	int err;

	pr->pr_dcl = dcl;
	pr->pr_epoch = epoch;
	err = dct_dispatch(dcl->dcl_dp, func, pr, &txg);
	if (err != 0)
		kmem_free(pr, sizeof (*pr));
	return (err);
}

/* What a stopped merge or rewrite left on rewrite_pending goes. */
static void
dct_wp_clean_sync(void *arg, dmu_tx_t *tx)
{
	dct_prep_t *pr = arg;
	dsl_clonedup_t *dcl = pr->pr_dcl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root;
	uint64_t obj;
	uint64_t n = 0;

	if (dct_epoch_ok(dcl->dcl_tbl, pr->pr_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0 &&
	    (obj = dct_get(mos, root, DCT_ROOT_WPENDING)) != 0 &&
	    zap_count(mos, obj, &n) == 0 && n > 0)
		dct_retire_all(dp, root, obj, 0, tx);
	kmem_free(pr, sizeof (*pr));
}

/*
 * After a run's end or an import, the zthr frees what a stopped
 * merge or rewrite left on rewrite_pending, as the work may never be
 * needed again, such as when the run's TABLE phase wrote the record
 * a rewrite was making.  It does so before its next merge or
 * rewrite, from the same thread, so every chunk and install of its
 * own went to sync before this, as for dct_rw_prep_sync().  Syncing
 * context cannot do it at the run's end, as the zthr may be writing
 * then.
 */
void
dsl_clonedup_table_bg_clean(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t epoch;

	if (atomic_cas_32(&tb->dtb_wpclean, 1, 0) == 0)
		return;
	mutex_enter(&tb->dtb_lock);
	epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	/* a dispatch that fails leaves the cleaning for later */
	if (dct_prep_hand(dcl, dct_wp_clean_sync, epoch) != 0)
		atomic_store_32(&tb->dtb_wpclean, 1);
}

/*
 * The install of a rewrite.  The old record must be on disk as the
 * view read it, and no record may have changed since.  It replaces
 * the record with the new ones, takes their objects off
 * rewrite_pending, retires the old levels and gives back the right
 * to the records.
 */
static void
dct_rw_sync(void *arg, dmu_tx_t *tx)
{
	dct_rw_t *rw = arg;
	dsl_clonedup_t *dcl = rw->rw_dcl;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	const dsl_clonedup_range_t *o = &rw->rw_old;
	hrtime_t start = gethrtime();
	uint64_t rec[DCT_RANGE_WORDS];
	uint64_t ent[DCT_NSUB];
	uint64_t root = 0;
	uint64_t robj = 0;
	uint64_t wpend = 0;
	uint64_t gen;
	uint_t nnew = 0;
	boolean_t ok;
	char name[24];

	ok = dct_epoch_ok(tb, rw->rw_epoch) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0;
	if (ok) {
		mutex_enter(&tb->dtb_lock);
		ok = tb->dtb_rgen == rw->rw_rgen;
		mutex_exit(&tb->dtb_lock);
		robj = dct_get(mos, root, DCT_ROOT_RANGES);
		wpend = dct_get(mos, root, DCT_ROOT_WPENDING);
	}
	dct_range_name(o->dcr_lo, name, sizeof (name));
	ok = ok && robj != 0 && wpend != 0 && zap_lookup(mos, robj,
	    name, sizeof (uint64_t), DCT_RANGE_WORDS, rec) == 0 &&
	    memcmp(rec, o, sizeof (rec)) == 0;
	/* a segment whose chunks did not write fails it */
	for (uint_t c = 0; ok && c < rw->rw_n; c++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			dsl_clonedup_tlevel_t lv;

			if (!dct_lins_level(rw->rw_bld[c][s], &lv))
				ok = B_FALSE;
		}
	}
	if (!ok) {
		zfs_dbgmsg("clonedup: %s: a base rewrite found the "
		    "table changed, and was dropped",
		    spa_name(dp->dp_spa));
		goto out;
	}
	VERIFY0(zap_remove(mos, robj, name, tx));
	dct_entries_get(mos, root, ent);
	for (int s = 0; s < DCT_NSUB; s++) {
		ent[s] -= MIN(ent[s], o->dcr_entries[s]);
		for (uint_t c = 0; c < rw->rw_n; c++)
			ent[s] += rw->rw_ents[c][s];
	}
	for (uint_t c = 0; c < rw->rw_n; c++) {
		dsl_clonedup_range_t nr;

		memset(&nr, 0, sizeof (nr));
		nr.dcr_lo = o->dcr_lo;
		if (c > 0) {
			nr.dcr_lo |= (uint64_t)c <<
			    (64 - rw->rw_bits);
		}
		nr.dcr_bits = rw->rw_bits;
		nr.dcr_rehome = rw->rw_rehome[c];
		for (int s = 0; s < DCT_NSUB; s++) {
			dct_bld_t *b = rw->rw_bld[c][s];

			VERIFY(dct_lins_level(b,
			    &nr.dcr_lv[s][DCT_BASE]));
			nr.dcr_entries[s] = rw->rw_ents[c][s];
			if (b == NULL || b->b_seg == 0)
				continue;
			(void) zap_remove_int(mos, wpend, b->b_seg,
			    tx);
			(void) zap_remove_int(mos, wpend, b->b_fence,
			    tx);
		}
		if (nr.dcr_entries[DCT_SHARED] +
		    nr.dcr_entries[DCT_UNSHARED] == 0)
			continue;
		dct_range_name(nr.dcr_lo, name, sizeof (name));
		VERIFY0(zap_update(mos, robj, name, sizeof (uint64_t),
		    DCT_RANGE_WORDS, &nr, tx));
		nnew++;
	}
	dct_rgen_bump(tb);
	gen = dct_gen_bump(tb, mos, root, tx);
	dct_range_retire(mos, root, o, -1, gen, tx);
	mutex_enter(&tb->dtb_lock);
	tb->dtb_freeing = B_TRUE;
	mutex_exit(&tb->dtb_lock);
	dct_entries_set(mos, root, ent, tx);
	DCL_BUMP(dcl, DCK_TABLE_REWRITES, 1);
	zfs_dbgmsg("clonedup: %s: the zthr rewrote the base of range "
	    "%016llx/%llu into %u ranges", spa_name(dp->dp_spa),
	    (u_longlong_t)o->dcr_lo, (u_longlong_t)o->dcr_bits, nnew);
	dct_sync_time(dcl, start);
out:
	dct_ranges_exit(dcl);
	dct_rw_free(rw);
}

/*
 * The zthr's merges of the log.  A receive merges only within its
 * budget, and never to make a place for its batch.  It adds its batch
 * past DCT_LOG_SOFT, up to DCT_LOG_SLOTS, and wakes the zthr.  A
 * merge is due only once a sub-table's log on disk holds more than
 * DCT_LOG_SOFT batches, as the zthr can join only batches whose
 * installs have run.  When only installs in flight would take it
 * past, the zthr dispatches nothing and looks again once the open txg
 * has synced.  The zthr joins adjacent batches, the pair with the
 * fewest entries first, until each sub-table's log, with the batches
 * of installs in flight, holds DCT_LOG_SOFT or fewer.  It writes at
 * zfs_clonedup_table_txg_bytes a txg, over as many txgs as that
 * takes, and yields and stops as the base rewrite does.  A merged
 * batch takes the newer number of its pair and records the cursor
 * its merge read, so it reads as the pair did however the cursor
 * moves after.
 *
 * From the zthr's decision to merge until its install has run, a
 * receive neither merges nor folds.  The zthr reads the log once the
 * receive that may do either has handed its install and no install
 * that drops a batch is in flight, so no install of a receive's needs
 * a batch the zthr took out.  The zthr's install goes in only while
 * no batch has left the log since its view, as the end of a run may
 * retire some.  Of a stopped merge only the objects on
 * rewrite_pending stay, and the next merge or rewrite, the end of a
 * run or an import frees them, see dsl_clonedup_table_bg_clean().
 * A merge that fails otherwise, its view, its writes or its install,
 * bumps dtb_merge_fail, so a receive that waits for a place drops
 * its batch, and is tried again once the open txg has synced.
 */
static boolean_t
dct_lm_stop(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	spa_t *spa = dcl->dcl_dp->dp_spa;

	return (dct_rw_stop(dcl, zthr) || spa_suspended(spa) ||
	    spa_shutting_down(spa));
}

void
dsl_clonedup_table_log_merge(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	uint64_t nadd[DCT_NSUB];
	boolean_t handed = B_FALSE;
	boolean_t prepped = B_FALSE;
	boolean_t over = B_FALSE;
	boolean_t later = B_FALSE;
	boolean_t failed;
	boolean_t stop;
	dct_lins_t *li;
	dct_app_t *a;
	uint64_t txg = 0;
	int err = 0;

	if (!dct_merge_due(tb, spa))
		return;

	/* the last merge's install has run */
	mutex_enter(&tb->dtb_lock);
	while (tb->dtb_merging) {
		mutex_exit(&tb->dtb_lock);
		if (dct_lm_stop(dcl, zthr))
			return;
		mutex_enter(&tb->dtb_lock);
		if (tb->dtb_merging) {
			(void) cv_timedwait(&tb->dtb_cv,
			    &tb->dtb_lock,
			    ddi_get_lbolt() + MSEC_TO_TICK(100));
		}
	}
	/* receives stop merging and folding, and those that do end */
	tb->dtb_merging = B_TRUE;
	while (tb->dtb_app_srights || tb->dtb_app_spend != 0) {
		mutex_exit(&tb->dtb_lock);
		stop = dct_lm_stop(dcl, zthr);
		mutex_enter(&tb->dtb_lock);
		if (stop) {
			tb->dtb_merging = B_FALSE;
			cv_broadcast(&tb->dtb_cv);
			mutex_exit(&tb->dtb_lock);
			return;
		}
		if (tb->dtb_app_srights || tb->dtb_app_spend != 0) {
			(void) cv_timedwait(&tb->dtb_cv,
			    &tb->dtb_lock,
			    ddi_get_lbolt() + MSEC_TO_TICK(100));
		}
	}
	/* a log past DCT_LOG_SOFT from here on sets it again */
	atomic_store_32(&tb->dtb_merge, 0);
	for (int s = 0; s < DCT_NSUB; s++)
		nadd[s] = tb->dtb_app_nadd[s];
	mutex_exit(&tb->dtb_lock);

	a = kmem_zalloc(sizeof (*a), KM_SLEEP);
	a->a_dcl = dcl;
	a->a_rs.trs_ext = B_TRUE;
	a->a_policy = dct_policy(spa->spa_clonedup_table);
	a->a_w.w_dcl = dcl;
	a->a_w.w_zthr = zthr;
	a->a_w.w_recv = B_TRUE;
	a->a_w.w_bg = B_TRUE;
	list_create(&a->a_w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	err = dsl_clonedup_tview_open(dcl, &a->a_v);
	/* due on what is on disk, and later on what is in flight */
	for (int s = 0; err == 0 && s < DCT_NSUB; s++) {
		if (a->a_v->v_nlog[s] > DCT_LOG_SOFT)
			over = B_TRUE;
		else if (a->a_v->v_nlog[s] + nadd[s] > DCT_LOG_SOFT)
			later = B_TRUE;
	}
	if (err != 0 || !over)
		goto out;
	/* look again once this merge is in, or starts over */
	atomic_store_32(&tb->dtb_merge, 1);
	later = B_FALSE;
	li = a->a_li = dct_lins_new(dcl);
	li->li_bg = B_TRUE;
	li->li_epoch = a->a_w.w_epoch = a->a_v->v_epoch;
	li->li_lgen = a->a_v->v_lgen;
	li->li_vfkey = a->a_fkey = a->a_v->v_fkey;
	li->li_vfepoch = a->a_fepoch = a->a_v->v_fepoch;
	a->a_budget = UINT64_MAX;
	dct_wlimits(&a->a_w, a->a_policy);
	for (int s = 0; s < DCT_NSUB; s++) {
		a->a_nlog[s] = a->a_v->v_nlog[s];
		memcpy(a->a_log[s], a->a_v->v_log[s],
		    a->a_nlog[s] * sizeof (dsl_clonedup_tbatch_t));
	}
	for (int s = 0; s < DCT_NSUB && a->a_w.w_err == 0; s++) {
		while (a->a_nlog[s] + nadd[s] > DCT_LOG_SOFT &&
		    li->li_ndrop + 2 <= DCT_LDROP &&
		    li->li_nadd < ARRAY_SIZE(li->li_add)) {
			int i = dct_app_pair(a, s, B_TRUE);

			if (i < 0)
				break;
			/* the prep goes to sync before any chunk */
			if (!prepped) {
				prepped = B_TRUE;
				a->a_w.w_err = dct_prep_hand(dcl,
				    dct_rw_prep_sync, a->a_w.w_epoch);
			}
			if (a->a_w.w_err != 0 ||
			    dct_app_merge(a, s, i) != 0)
				break;
		}
	}
	/* no pair: as a failure, so no receive waits on it */
	if (!prepped)
		a->a_w.w_err = SET_ERROR(EAGAIN);
	dct_push(&a->a_w);
	if (a->a_w.w_err == 0 && li->li_merges > 0) {
		/* the install's sync task frees li and gives back */
		list_move_tail(&li->li_blds, &a->a_w.w_blds);
		a->a_li = NULL;
		a->a_w.w_err = dct_dispatch(dp, dct_lins_sync, li,
		    &txg);
		handed = a->a_w.w_err == 0;
		if (!handed) {
			dct_lins_release(li);
			dct_lins_free(li);
		}
	}
	err = a->a_w.w_err;
out:
	if (a->a_li != NULL)
		dct_lins_free(a->a_li);
	dct_bld_free_all(&a->a_w);
	dsl_clonedup_tview_close(a->a_v);
	kmem_free(a, sizeof (*a));
	failed = err != 0 && err != EINTR && err != ESHUTDOWN;
	mutex_enter(&tb->dtb_lock);
	if (!handed)
		tb->dtb_merging = B_FALSE;
	/* a receive that waits for a place stops waiting */
	if (failed)
		tb->dtb_merge_fail++;
	cv_broadcast(&tb->dtb_cv);
	mutex_exit(&tb->dtb_lock);
	/* no table, or one being discarded, has no log to merge */
	if (failed && err != ENOENT) {
		later = B_TRUE;
		zfs_dbgmsg("clonedup: %s: a merge of the log failed, "
		    "error %d", spa_name(spa), err);
	}
	/* when the zthr looks again, see dct_merge_due() */
	if (handed) {
		tb->dtb_merge_txg = txg;
	} else if (later) {
		tb->dtb_merge_txg =
		    atomic_load_64(&dp->dp_tx.tx_open_txg);
		atomic_store_32(&tb->dtb_merge, 1);
	}
}

typedef struct dct_rwrd {
	dsl_clonedup_trs_t rr_rs;
	dct_cur_t	rr_cu;
	dct_kv_t	rr_kv;
} dct_rwrd_t;

/*
 * Rewrite the base of the next record that waits, if any.  A run that
 * needs the thread, a cancel or a stop of the pool ends the rewrite
 * and leaves the flag set, so it starts over once the thread is free
 * again.  A rewrite that fails moves on past its record and clears
 * the flag, and the next receive that finds the record waiting sets
 * it again.
 */
void
dsl_clonedup_table_rewrite(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	dsl_clonedup_tview_t *v = NULL;
	const dsl_clonedup_range_t *r;
	dct_rwrd_t *rr;
	dct_writer_t w;
	dct_prep_t *pr;
	dct_rw_t *rw;
	uint8_t *dead = NULL;
	uint64_t ndead = 0;
	uint64_t total = 0;
	uint64_t target;
	uint64_t policy;
	uint64_t txg;
	uint_t split = 0;
	boolean_t handed = B_FALSE;
	int err;

	/* an install in flight holds the right to the records */
	for (;;) {
		if (dct_rw_stop(dcl, zthr) || spa_suspended(spa) ||
		    spa_shutting_down(spa))
			return;
		if (dct_ranges_enter(dcl, NULL, B_FALSE))
			break;
		mutex_enter(&tb->dtb_lock);
		(void) cv_timedwait(&tb->dtb_cv, &tb->dtb_lock,
		    ddi_get_lbolt() + MSEC_TO_TICK(100));
		mutex_exit(&tb->dtb_lock);
	}
	/* a record that waits from here on sets the flag again */
	atomic_store_32(&tb->dtb_rewrite, 0);
	if (dsl_clonedup_tview_open(dcl, &v) != 0) {
		dct_ranges_exit(dcl);
		return;
	}
	r = dct_rw_find(v, tb->dtb_rewrite_key);
	if (r == NULL) {
		dsl_clonedup_tview_close(v);
		dct_ranges_exit(dcl);
		return;
	}
	atomic_store_32(&tb->dtb_rewrite, 1);

	policy = dct_policy(spa->spa_clonedup_table);
	rw = kmem_zalloc(sizeof (*rw), KM_SLEEP);
	rw->rw_dcl = dcl;
	rw->rw_epoch = v->v_epoch;
	rw->rw_rgen = v->v_rgen;
	rw->rw_old = *r;
	list_create(&rw->rw_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	memset(&w, 0, sizeof (w));
	w.w_dcl = dcl;
	w.w_zthr = zthr;
	w.w_recv = B_TRUE;
	w.w_bg = B_TRUE;
	w.w_epoch = v->v_epoch;
	list_create(&w.w_blds, sizeof (dct_bld_t),
	    offsetof(dct_bld_t, b_node));
	dct_wlimits(&w, policy);

	/* the split leaves each record what one txg takes */
	for (int s = 0; s < DCT_NSUB; s++) {
		for (int l = 0; l < DCT_NLEVEL; l++)
			total += r->dcr_lv[s][l].dtv_count;
	}
	target = dct_rec_target(&w);
	while (split < DCT_RW_SHIFT && r->dcr_bits + split < 64 &&
	    (total >> split) > target)
		split++;
	rw->rw_n = 1U << split;
	rw->rw_bits = r->dcr_bits + split;
	zfs_dbgmsg("clonedup: %s: the zthr rewrites the base of "
	    "range %016llx/%llu, %llu entries, into %u ranges",
	    spa_name(spa), (u_longlong_t)r->dcr_lo,
	    (u_longlong_t)r->dcr_bits, (u_longlong_t)total,
	    rw->rw_n);

	pr = kmem_zalloc(sizeof (*pr), KM_SLEEP);
	pr->pr_dcl = dcl;
	pr->pr_epoch = w.w_epoch;
	err = dct_dispatch(dp, dct_rw_prep_sync, pr, &txg);
	if (err != 0) {
		kmem_free(pr, sizeof (*pr));
		w.w_err = err;
	}
	if (w.w_err == 0)
		dead = dct_dead_map(dp, v, &ndead);
	rr = kmem_zalloc(sizeof (*rr), KM_SLEEP);
	rr->rr_rs.trs_ext = B_TRUE;
	for (int s = 0; s < DCT_NSUB && w.w_err == 0; s++) {
		uint64_t n = 0;
		dct_cur_t *cu = &rr->rr_cu;
		dct_kv_t *kv = &rr->rr_kv;

		dct_cur_init(cu, dcl, &rr->rr_rs, s, &rw->rw_old, 1,
		    B_TRUE);
		while (w.w_err == 0 && dct_cur_next(cu, kv)) {
			uint64_t key = DCT_KEY(&kv->kv_fin);
			uint64_t lin = DCT_LINEAGE(&kv->kv_fin);
			uint_t c = split == 0 ? 0 : (uint_t)((key >>
			    (64 - rw->rw_bits)) & (rw->rw_n - 1));

			if ((++n & 1023) == 0 && dct_wstop(&w)) {
				w.w_err = SET_ERROR(EINTR);
				break;
			}
			if (!kv->kv_fin_ok || (lin < ndead &&
			    dead[lin]))
				continue;
			if (rw->rw_bld[c][s] == NULL) {
				rw->rw_bld[c][s] = dct_bld_new(&w,
				    policy);
			}
			dct_bld_put(&w, rw->rw_bld[c][s],
			    &kv->kv_fin);
			rw->rw_ents[c][s]++;
			if (kv->kv_fin.dte_w[2] & DCT_W2_REHOME)
				rw->rw_rehome[c]++;
		}
		dct_cur_fini(cu);
	}
	kmem_free(rr, sizeof (*rr));
	for (uint_t c = 0; c < rw->rw_n && w.w_err == 0; c++) {
		for (int s = 0; s < DCT_NSUB; s++) {
			if (rw->rw_bld[c][s] != NULL)
				dct_bld_finish(&w, rw->rw_bld[c][s]);
		}
	}
	dct_push(&w);
	if (w.w_err == 0) {
		/* the install's sync task frees rw and gives back */
		list_move_tail(&rw->rw_blds, &w.w_blds);
		w.w_err = dct_dispatch(dp, dct_rw_sync, rw, &txg);
		handed = w.w_err == 0;
	}
	err = w.w_err;
	dct_bld_free_all(&w);
	if (!handed) {
		dct_rw_free(rw);
		dct_ranges_exit(dcl);
	}
	if (dead != NULL)
		vmem_free(dead, ndead);
	if (err == 0 || (err != EINTR && err != ESHUTDOWN)) {
		/* the next look starts past this record */
		tb->dtb_rewrite_key = dct_hi(r->dcr_lo,
		    r->dcr_bits) + 1;
	}
	if (err != 0 && err != EINTR && err != ESHUTDOWN) {
		atomic_store_32(&tb->dtb_rewrite, 0);
		zfs_dbgmsg("clonedup: %s: a base rewrite failed, "
		    "error %d", spa_name(spa), err);
	}
	dsl_clonedup_tview_close(v);
}

/*
 * Run control, from dsl_clonedup.c.
 */
/*
 * The zthr's LOAD or TABLE work.  A run that ends meanwhile leaves
 * its state to be freed here, see dsl_clonedup_table_run_end().
 */
void
dsl_clonedup_table_zthr(dsl_clonedup_t *dcl, zthr_t *zthr)
{
	dsl_clonedup_tw_t *tw = dct_tw(dcl);
	uint64_t phase;
	boolean_t orphan;

	mutex_enter(&dcl->dcl_lock);
	if (!tw->tw_active) {
		tw->tw_done = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	tw->tw_busy = B_TRUE;
	phase = dcl->dcl_phys.dclp_phase;
	mutex_exit(&dcl->dcl_lock);

	if (phase == POOL_CLONEDUP_LOAD)
		dct_load(dcl, zthr);
	else if (phase == POOL_CLONEDUP_TABLE)
		dct_table(dcl, zthr);

	/* the flags say the state is in use until it is freed */
	mutex_enter(&dcl->dcl_lock);
	orphan = tw->tw_orphan;
	if (!orphan)
		tw->tw_busy = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	if (!orphan)
		return;
	if (zfs_clonedup_table_delay_ms != 0) {
		zfs_dbgmsg("clonedup: %s: the zthr waits before it "
		    "frees an ended run's table state",
		    spa_name(dcl->dcl_dp->dp_spa));
	}
	for (uint_t ms = 0; ms < zfs_clonedup_table_delay_ms &&
	    !dct_cancelled(zthr); ms += 10)
		delay(MAX(1, MSEC_TO_TICK(10)));
	dct_run_clear(dcl);
	mutex_enter(&dcl->dcl_lock);
	tw->tw_busy = B_FALSE;
	tw->tw_orphan = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
}

/* Whether the zthr has LOAD or TABLE work.  dcl_lock is held. */
boolean_t
dsl_clonedup_table_work(dsl_clonedup_t *dcl)
{
	uint64_t phase = dcl->dcl_phys.dclp_phase;

	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dcl->dcl_tbl != NULL && !dct_tw(dcl)->tw_done &&
	    (phase == POOL_CLONEDUP_LOAD || phase ==
	    POOL_CLONEDUP_TABLE));
}

/* A start that waits for the zthr holds LOAD, see run_start. */
boolean_t
dsl_clonedup_table_done(dsl_clonedup_t *dcl)
{
	ASSERT(MUTEX_HELD(&dcl->dcl_lock));
	return (dcl->dcl_tbl == NULL || (dct_tw(dcl)->tw_done &&
	    !dct_tw(dcl)->tw_busy && !dct_tw(dcl)->tw_defer));
}

boolean_t
dsl_clonedup_table_active(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (dcl->dcl_tbl == NULL)
		return (B_FALSE);
	tw = dct_tw(dcl);
	return (tw->tw_active && tw->tw_epoch ==
	    dcl->dcl_tbl->dtb_epoch);
}

boolean_t
dsl_clonedup_table_walks(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_walks);
}

boolean_t
dsl_clonedup_table_seeding(dsl_clonedup_t *dcl)
{
	return (dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_seed);
}

boolean_t
dsl_clonedup_table_count_next(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (dcl->dcl_tbl == NULL)
		return (B_FALSE);
	tw = dct_tw(dcl);
	if (!tw->tw_count_next)
		return (B_FALSE);
	tw->tw_count_next = B_FALSE;
	return (B_TRUE);
}

/*
 * The txg the partition's index walk starts at: the run's window for
 * the table, lowered to the index_from of every live lineage that
 * has one, or 0 while the partition seeds.
 */
uint64_t
dsl_clonedup_table_floor(dsl_clonedup_t *dcl)
{
	uint64_t floor = dcl->dcl_phys.dclp_min_txg;
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_active(dcl))
		return (floor);
	tw = dct_tw(dcl);
	if (tw->tw_seed)
		return (0);
	floor = tw->tw_from;
	for (uint64_t i = 0; i < tw->tw_nlin; i++) {
		const dsl_clonedup_tlin_phys_t *ph =
		    &tw->tw_lin[i]->dln_phys;

		if ((ph->dlp_flags & (DLP_F_FROM | DLP_F_DEAD)) ==
		    DLP_F_FROM)
			floor = MIN(floor, ph->dlp_from);
	}
	return (floor);
}

void
dsl_clonedup_table_walk_start(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (!dsl_clonedup_table_walks(dcl))
		return;
	tw = dct_tw(dcl);
	tw->tw_walking = B_TRUE;
	DCL_BUMP(dcl, DCK_TABLE_WALKS, 1);
}

void
dsl_clonedup_table_walk_end(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tw_t *tw;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return;
	tw = dct_tw(dcl);
	if (tw->tw_walking) {
		tw->tw_walking = B_FALSE;
		tw->tw_walked = B_TRUE;
	}
}

/* Whether the walk in progress is the partition's table walk. */
boolean_t
dsl_clonedup_table_walking(dsl_clonedup_t *dcl)
{
	return (dcl != NULL && dsl_clonedup_table_active(dcl) &&
	    dct_tw(dcl)->tw_walking);
}

boolean_t
dsl_clonedup_table_walked(dsl_clonedup_t *dcl)
{
	return (dcl->dcl_tbl != NULL && dct_tw(dcl)->tw_walked);
}

/* A new phase for the zthr.  dcl_lock is held. */
void
dsl_clonedup_table_part_reset(dsl_clonedup_t *dcl)
{
	if (dcl->dcl_tbl == NULL)
		return;
	dct_tw(dcl)->tw_done = B_FALSE;
}

/*
 * Where partition part of 1 << shift starts, counted in partitions of
 * the finest split, so a split of the partition does not move it.
 */
static uint64_t
dct_part_pos(uint64_t part, uint64_t shift)
{
	return (part << (DCL_MAX_PARTITION_SHIFT - shift));
}

/*
 * A partition's TABLE phase has ended, in syncing context, in the
 * txg that moves the run on.  Once the run has written this
 * partition and each one before it, seed_pos moves past it.  A
 * partition the run leaves out in any way, or ends here with a root
 * it cannot read, leaves seed_pos behind for the rest of the run, so
 * a restart after an import sees the gap.
 */
void
dsl_clonedup_table_part_end(dsl_clonedup_t *dcl, uint64_t part,
    uint64_t shift, dmu_tx_t *tx)
{
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	uint64_t run = dcl->dcl_phys.dclp_max_txg;
	uint64_t root;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_seed_ok ||
	    run == 0 || dct_root_v(dcl, mos, &root) != 0 ||
	    dct_get(mos, root, DCT_ROOT_SEEDRUN) != run ||
	    dct_get(mos, root, DCT_ROOT_SEEDPOS) !=
	    dct_part_pos(part, shift))
		return;
	dct_set(mos, root, DCT_ROOT_SEEDPOS, dct_part_pos(part + 1,
	    shift), tx);
}

/*
 * The scan enters a dataset.  Record whether the run leaves its
 * lineage out, as clonedup=off or inconsistent, and work out the
 * window the run indexes it from.
 */
void
dsl_clonedup_table_ds(dsl_clonedup_t *dcl, dsl_dataset_t *ds,
    uint64_t mode)
{
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tlin_t *l = NULL;
	boolean_t skipped;
	uint64_t lin;
	uint64_t cut;

	if (dcl->dcl_tbl == NULL || !dct_tw(dcl)->tw_active)
		return;
	tw = dct_tw(dcl);
	tw->tw_cut_valid = B_FALSE;
	tw->tw_ds_lin = UINT64_MAX;
	/* sends and receives refuse it as a source, see dch_step1 */
	tw->tw_ds_off = mode == ZFS_CLONEDUP_OFF;
	if (!dsl_clonedup_table_active(dcl) || !tw->tw_started)
		return;
	skipped = mode == ZFS_CLONEDUP_OFF ||
	    (dsl_dataset_phys(ds)->ds_flags & DS_FLAG_INCONSISTENT) !=
	    0;
	lin = dct_lin_of_ds(dcl, ds);
	if (lin != UINT64_MAX) {
		l = tw->tw_lin[lin];
		l->dln_run |= DLN_VISITED;
		if (skipped)
			l->dln_run |= DLN_SKIPPED;
	}
	tw->tw_ds_lin = lin;
	cut = tw->tw_from;
	if (tw->tw_seed)
		cut = 0;
	else if (l != NULL && !skipped &&
	    (l->dln_phys.dlp_flags & DLP_F_FROM) &&
	    l->dln_phys.dlp_from < cut)
		cut = l->dln_phys.dlp_from;
	tw->tw_cut = cut;
	tw->tw_cut_valid = B_TRUE;
}

/* The txg a block must be born after to be new in this dataset. */
uint64_t
dsl_clonedup_table_cut(dsl_clonedup_t *dcl)
{
	if (dcl->dcl_tbl != NULL && dct_tw(dcl)->tw_active &&
	    dct_tw(dcl)->tw_cut_valid && dcl->dcl_recv_os == NULL)
		return (dct_tw(dcl)->tw_cut);
	return (dcl->dcl_phys.dclp_min_txg);
}

/*
 * The window a run opens at.  A table that has not had a complete
 * run yet needs every block indexed, as -f does.
 */
uint64_t
dsl_clonedup_table_min_txg(dsl_pool_t *dp, uint64_t flags,
    uint64_t min_txg)
{
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root = 0;
	int err;

	if (min_txg == 0 || dp->dp_clonedup == NULL ||
	    (flags & (DSF_CLONEDUP_DRYRUN | DSF_CLONEDUP_QUICK)) ||
	    spa->spa_clonedup_table == ZPOOL_CLONEDUP_TABLE_OFF ||
	    !spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP))
		return (min_txg);
	/* a table the run cannot keep leaves the window alone */
	err = dct_root_v(dp->dp_clonedup, mos, &root);
	if (err == ENOENT)
		return (0);
	if (err != 0)
		return (min_txg);
	if (dct_get(mos, root, DCT_ROOT_DISCARD) != 0)
		return (min_txg);
	return (dct_get(mos, root, DCT_ROOT_SEEDED) != 0 ? min_txg :
	    0);
}

static void dct_log_retire(dsl_clonedup_t *dcl, objset_t *mos,
    uint64_t root, uint64_t below, int sub, dmu_tx_t *tx);

/*
 * A discard whose last objects are stuck never ends by itself.  Once
 * only those are left, a run that keeps the table starts a new one
 * under the same root, and stuck keeps them for the next tries.  The
 * generation goes on from where it is.  Returns whether the root
 * holds a table now.
 */
static boolean_t
dct_root_reset(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	uint64_t zero[DCT_NSUB] = { 0, 0 };
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_FREEING, DCT_ROOT_RPENDING,
		DCT_ROOT_WPENDING
	};
	uint64_t obj;
	uint64_t n;

	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		obj = dct_get(mos, root, zaps[i]);
		if (obj != 0 && (zap_count(mos, obj, &n) != 0 ||
		    n != 0))
			return (B_FALSE);
	}
	dct_set(mos, root, DCT_ROOT_SCOPE, 0, tx);
	dct_set(mos, root, DCT_ROOT_TXG, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDED, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDRUN, 0, tx);
	dct_set(mos, root, DCT_ROOT_LINEAGES, 0, tx);
	dct_entries_set(mos, root, zero, tx);
	obj = dmu_object_alloc(mos, DMU_OTN_UINT64_METADATA,
	    DCT_BLKSZ, DMU_OT_NONE, 0, tx);
	dct_set(mos, root, DCT_ROOT_DICT, obj, tx);
	obj = zap_create(mos, DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0,
	    tx);
	dct_set(mos, root, DCT_ROOT_RANGES, obj, tx);
	dct_set(mos, root, DCT_ROOT_DISCARD, 0, tx);
	dct_rgen_bump(dp->dp_clonedup->dcl_tbl);
	zfs_dbgmsg("clonedup: %s: a new table, with stuck objects of "
	    "the old one left", spa_name(dp->dp_spa));
	return (B_TRUE);
}

static void
dct_run_clear(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;

	dct_part_free(dcl);
	dct_lin_free(dcl);
	if (tw->tw_gen != 0)
		dct_unpin(tb, tw->tw_gen);
	tw->tw_gen = 0;
	tw->tw_active = B_FALSE;
	tw->tw_walks = B_FALSE;
	tw->tw_fresh = B_FALSE;
	tw->tw_all = B_FALSE;
	tw->tw_count_next = B_FALSE;
	tw->tw_started = B_FALSE;
	tw->tw_done = B_TRUE;
	tw->tw_cut_valid = B_FALSE;
	memset(&tw->tw_rs, 0, sizeof (tw->tw_rs));
	tw->tw_log_ok = B_FALSE;
	tw->tw_seed_ok = B_FALSE;
	tw->tw_from = 0;
	tw->tw_counted = B_FALSE;
	mutex_enter(&dcl->dcl_lock);
	tw->tw_mem_run = 0;
	mutex_exit(&dcl->dcl_lock);
}

/*
 * Start a run's table work, in syncing context.  The table is made
 * here if it does not exist.  A change to scope dups retires the
 * unshared sub-table now, and objects a free could not read get
 * another try.  Returns whether the run keeps the table.
 *
 * A run that replaced one whose zthr is still in LOAD or TABLE work
 * cannot clear that state yet.  It returns B_TRUE, so the run starts
 * in LOAD, and dsl_clonedup_table_pickup() starts the table once the
 * zthr has let the old state go.  LOAD waits until then.
 */
boolean_t
dsl_clonedup_table_run_start(dsl_clonedup_t *dcl, uint64_t flags,
    boolean_t count, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;
	dsl_pool_t *dp = dcl->dcl_dp;
	spa_t *spa = dp->dp_spa;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t prop = spa->spa_clonedup_table;
	uint64_t root = 0;
	uint64_t cur;
	boolean_t keep;
	int err;

	ASSERT(dmu_tx_is_syncing(tx));
	keep = !(flags & DSF_CLONEDUP_DRYRUN) &&
	    prop != ZPOOL_CLONEDUP_TABLE_OFF && spa_writeable(spa) &&
	    spa_feature_is_enabled(spa, SPA_FEATURE_CLONEDUP);
	if (!keep) {
		/* the free pass discards a table the property left */
		if (prop == ZPOOL_CLONEDUP_TABLE_OFF &&
		    !(flags & DSF_CLONEDUP_DRYRUN)) {
			mutex_enter(&tb->dtb_lock);
			tb->dtb_freeing = B_TRUE;
			mutex_exit(&tb->dtb_lock);
		}
		return (B_FALSE);
	}
	mutex_enter(&dcl->dcl_lock);
	if (tw->tw_busy || tw->tw_orphan) {
		tw->tw_kept = B_TRUE;
		tw->tw_defer = keep;
		tw->tw_defer_flags = flags;
		tw->tw_defer_count = count;
		mutex_exit(&dcl->dcl_lock);
		return (keep);
	}
	tw->tw_defer = B_FALSE;
	mutex_exit(&dcl->dcl_lock);
	dct_run_clear(dcl);
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL)
		dct_root_old(dp, root, tx);
	else if (err == ENOENT)
		root = dct_root_create(dp, tx);
	else if (err != 0)
		return (B_FALSE);
	if (!tb->dtb_gen_ok)
		dct_gen_set(tb, dct_get(mos, root, DCT_ROOT_GEN));
	if (dct_get(mos, root, DCT_ROOT_DISCARD) != 0 &&
	    !dct_root_reset(dp, root, tx))
		return (B_FALSE);

	if (!dct_scope_all(prop)) {
		uint64_t ent[DCT_NSUB];
		dsl_clonedup_range_t *r = NULL;
		uint64_t n = 0;
		uint64_t cap = 0;
		uint64_t ranges = dct_get(mos, root, DCT_ROOT_RANGES);

		dct_entries_get(mos, root, ent);
		if ((ent[DCT_UNSHARED] != 0 ||
		    dct_get(mos, root, DCT_ROOT_SCOPE) != 0) &&
		    dct_ranges_read(dcl, ranges, &r, &n, &cap) == 0) {
			uint64_t gen = dct_gen_bump(tb, mos, root,
			    tx);
			char name[24];

			for (uint64_t i = 0; i < n; i++) {
				dct_range_retire(mos, root, &r[i],
				    DCT_UNSHARED, gen, tx);
				memset(r[i].dcr_lv[DCT_UNSHARED], 0,
				    sizeof (dsl_clonedup_tlevel_t) *
				    DCT_NLEVEL);
				r[i].dcr_entries[DCT_UNSHARED] = 0;
				dct_range_name(r[i].dcr_lo, name,
				    sizeof (name));
				VERIFY0(zap_update(mos, ranges, name,
				    sizeof (uint64_t),
				    DCT_RANGE_WORDS, &r[i], tx));
			}
			ent[DCT_UNSHARED] = 0;
			dct_entries_set(mos, root, ent, tx);
			dct_set(mos, root, DCT_ROOT_SCOPE, 0, tx);
			dct_rgen_bump(tb);
			mutex_enter(&tb->dtb_lock);
			tb->dtb_freeing = B_TRUE;
			mutex_exit(&tb->dtb_lock);
			zfs_dbgmsg("clonedup: %s: scope dups retired "
			    "the unshared sub-table", spa_name(spa));
		}
		dct_ranges_free(r, cap);
		/* and the unshared batches receives appended */
		dct_log_retire(dcl, mos, root, UINT64_MAX,
		    DCT_UNSHARED, tx);
	}
	dct_retire_all(dp, root, dct_get(mos, root, DCT_ROOT_STUCK),
	    0, tx);

	tw->tw_active = B_TRUE;
	tw->tw_kept = B_TRUE;
	tw->tw_logseq = dct_get(mos, root, DCT_ROOT_LOGSEQ);
	/*
	 * A run restarted past its first partition did the earlier
	 * ones before tw_logseq was read, so it retires no batch.  It
	 * wrote each of them only if the root names it in seed_run
	 * and seed_pos is where this partition starts, see
	 * dsl_clonedup_table_part_end().  The last partition's end
	 * moves seed_pos past it one txg before the run ends, so a
	 * restart in that txg finds it at the end of the partition it
	 * does again, which it wrote too.
	 */
	tw->tw_log_ok = dcl->dcl_phys.dclp_partition == 0;
	if (dcl->dcl_phys.dclp_partition == 0) {
		tw->tw_seed_ok = B_TRUE;
		dct_set(mos, root, DCT_ROOT_SEEDRUN,
		    dcl->dcl_phys.dclp_max_txg, tx);
		dct_set(mos, root, DCT_ROOT_SEEDPOS, 0, tx);
	} else {
		uint64_t part = dcl->dcl_phys.dclp_partition;
		uint64_t shift = dcl->dcl_phys.dclp_partition_shift;
		uint64_t pos = dct_get(mos, root, DCT_ROOT_SEEDPOS);

		tw->tw_seed_ok = dcl->dcl_phys.dclp_max_txg != 0 &&
		    dct_get(mos, root, DCT_ROOT_SEEDRUN) ==
		    dcl->dcl_phys.dclp_max_txg &&
		    (pos == dct_part_pos(part, shift) ||
		    (part + 1 == 1ULL << shift &&
		    pos == dct_part_pos(part + 1, shift)));
	}
	/*
	 * Complete runs that did not write the table, such as runs
	 * while clonedup_table was off and the discard could not read
	 * the root, leave it current as of an older txg.  This run
	 * indexes it from there.
	 */
	tw->tw_from = dcl->dcl_phys.dclp_min_txg;
	cur = dct_get(mos, root, DCT_ROOT_CURRENT);
	if (!(flags & DSF_CLONEDUP_QUICK) &&
	    dct_get(mos, root, DCT_ROOT_SEEDED) != 0 &&
	    cur < tw->tw_from) {
		zfs_dbgmsg("clonedup: %s: the table is current as of "
		    "txg %llu, and the run indexes it from there",
		    spa_name(spa), (u_longlong_t)cur);
		tw->tw_from = cur;
	}
	tw->tw_walks = !(flags & DSF_CLONEDUP_QUICK);
	tw->tw_fresh = (flags & DSF_CLONEDUP_FULL) != 0;
	tw->tw_all = dct_scope_all(prop);
	tw->tw_policy = dct_policy(prop);
	mutex_enter(&tb->dtb_lock);
	tw->tw_epoch = tb->dtb_epoch;
	mutex_exit(&tb->dtb_lock);
	tw->tw_count_next = count;
	tw->tw_counted = count;
	tw->tw_done = B_FALSE;
	return (B_TRUE);
}

/*
 * Start the table of a run whose start waited for the zthr, once the
 * zthr has let the old run's state go.  The scan calls this in
 * syncing context each txg it waits for LOAD.
 */
void
dsl_clonedup_table_pickup(dsl_clonedup_t *dcl, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb;
	dsl_clonedup_tw_t *tw;
	dsl_pool_t *dp;
	uint64_t flags;
	boolean_t count;
	boolean_t wlock;
	boolean_t ok;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return;
	tw = &tb->dtb_tw;
	dp = dcl->dcl_dp;
	mutex_enter(&dcl->dcl_lock);
	if (!tw->tw_defer || tw->tw_busy || tw->tw_orphan) {
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	flags = tw->tw_defer_flags;
	count = tw->tw_defer_count;
	mutex_exit(&dcl->dcl_lock);
	/* readers read a view under the config lock, see run_end */
	wlock = !dsl_pool_config_held_writer(dp);
	if (wlock)
		rrw_enter(&dp->dp_config_rwlock, RW_WRITER, FTAG);
	ok = dsl_clonedup_table_run_start(dcl, flags, count, tx);
	if (wlock)
		rrw_exit(&dp->dp_config_rwlock, FTAG);
	zfs_dbgmsg("clonedup: %s: a run that replaced another %s the "
	    "table once its work stopped", spa_name(dp->dp_spa),
	    ok ? "keeps" : "goes without");
	if (!ok) {
		/* LOAD ends, and a counting pass still comes first */
		mutex_enter(&dcl->dcl_lock);
		tw->tw_defer = B_FALSE;
		tw->tw_count_next = count;
		tw->tw_done = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
	}
}

/*
 * Retire the log batches numbered below below, of sub or of both
 * when sub is -1, in syncing context.  Every partition of a complete
 * run read them into its records.
 */
static void
dct_log_retire(dsl_clonedup_t *dcl, objset_t *mos, uint64_t root,
    uint64_t below, int sub, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	uint64_t lobj = dct_get(mos, root, DCT_ROOT_LOG);
	dsl_clonedup_tbatch_t *batch;
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t gen = 0;
	char name[24];
	uint_t n;

	if (lobj == 0 || below == 0)
		return;
	batch = kmem_alloc(DCT_FREE_BATCH * sizeof (*batch),
	    KM_SLEEP);
	za = zap_attribute_alloc();
	do {
		n = 0;
		for (zap_cursor_init(&zc, mos,
		    lobj); n < DCT_FREE_BATCH &&
		    zap_cursor_retrieve(&zc, za) == 0;
		    zap_cursor_advance(&zc)) {
			if (za->za_num_integers != DCT_BATCH_WORDS ||
			    zap_lookup(mos, lobj, za->za_name,
			    sizeof (uint64_t), DCT_BATCH_WORDS,
			    &batch[n]) != 0 ||
			    batch[n].dtg_seq >= below ||
			    (sub >= 0 && batch[n].dtg_sub != sub))
				continue;
			n++;
		}
		zap_cursor_fini(&zc);
		if (n > 0 && gen == 0)
			gen = dct_gen_bump(tb, mos, root, tx);
		for (uint_t i = 0; i < n; i++) {
			dct_batch_name(batch[i].dtg_seq, name,
			    sizeof (name));
			VERIFY0(zap_remove(mos, lobj, name, tx));
			dct_retire(mos, root, batch[i].dtg_seg, gen,
			    tx);
			dct_retire(mos, root, batch[i].dtg_fence, gen,
			    tx);
		}
	} while (n == DCT_FREE_BATCH);
	zap_attribute_free(za);
	kmem_free(batch, DCT_FREE_BATCH * sizeof (*batch));
	if (gen != 0) {
		mutex_enter(&tb->dtb_lock);
		tb->dtb_freeing = B_TRUE;
		/* a write that waits for a place looks again */
		tb->dtb_lgen++;
		cv_broadcast(&tb->dtb_cv);
		mutex_exit(&tb->dtb_lock);
	}
}

/*
 * End a run, in syncing context.  A lineage the run left out keeps
 * the lower of its index_from and the run's window for the table,
 * so two skipped runs in a row keep the first one's.  A lineage
 * loses it only to a complete run that indexed all of its window
 * and wrote each partition: not -q, which matches nothing older,
 * and with no counting pass that began above it.  A complete run
 * that leaves a seeded table older than its own window counts in
 * table_behind, as the next default run indexes the table from
 * there again, see run_start.
 */
void
dsl_clonedup_table_run_end(dsl_clonedup_t *dcl, boolean_t complete,
    dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw;
	dsl_pool_t *dp = dcl->dcl_dp;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_phys_t *p = &dcl->dcl_phys;
	boolean_t active;
	boolean_t wlock;
	uint64_t root;

	if (tb == NULL)
		return;
	tw = &tb->dtb_tw;
	if (!tw->tw_kept)
		return;
	tw->tw_kept = B_FALSE;
	/* the zthr cleans rewrite_pending, see bg_clean */
	if (dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_WPENDING) != 0)
		atomic_store_32(&tb->dtb_wpclean, 1);
	/*
	 * A zthr inside LOAD or TABLE work still uses the run's
	 * state.  It stops at its next check, and frees the state
	 * itself.  A start that waited for it is dropped.
	 */
	mutex_enter(&dcl->dcl_lock);
	active = dsl_clonedup_table_active(dcl);
	tw->tw_active = B_FALSE;
	tw->tw_defer = B_FALSE;
	if (tw->tw_busy) {
		tw->tw_orphan = B_TRUE;
		mutex_exit(&dcl->dcl_lock);
		return;
	}
	mutex_exit(&dcl->dcl_lock);
	/*
	 * dsl_scan_sync() ends a run outside any sync task.  Readers
	 * read a view under the config lock, so take it as writer for
	 * the changes below, as a sync task would hold it.
	 */
	wlock = !dsl_pool_config_held_writer(dp);
	if (wlock)
		rrw_enter(&dp->dp_config_rwlock, RW_WRITER, FTAG);
	if (active && tw->tw_started &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0) {
		uint64_t min = tw->tw_from;
		boolean_t whole = complete && tw->tw_seed_ok &&
		    !(p->dclp_flags & DSF_CLONEDUP_QUICK);

		for (uint64_t i = 0; i < tw->tw_nlin; i++) {
			dsl_clonedup_tlin_t *l = tw->tw_lin[i];
			dsl_clonedup_tlin_phys_t *ph = &l->dln_phys;

			if (l->dln_run & DLN_SKIPPED) {
				if (!(ph->dlp_flags & DLP_F_FROM) ||
				    min < ph->dlp_from) {
					ph->dlp_from = min;
					ph->dlp_flags |= DLP_F_FROM;
					l->dln_run |= DLN_DIRTY;
				}
			} else if (whole &&
			    (l->dln_run & DLN_VISITED) &&
			    (ph->dlp_flags & DLP_F_FROM) &&
			    (!tw->tw_counted ||
			    p->dclp_min_txg <= ph->dlp_from)) {
				ph->dlp_flags &= ~DLP_F_FROM;
				ph->dlp_from = 0;
				l->dln_run |= DLN_DIRTY;
			}
		}
		dct_lin_write(dcl, mos, root, tx);
		if (complete && tw->tw_log_ok)
			dct_log_retire(dcl, mos, root, tw->tw_logseq,
			    -1, tx);
		if (complete && !(p->dclp_flags &
		    DSF_CLONEDUP_QUICK)) {
			/*
			 * Seeded and current only after a run that
			 * had the table from its first partition and
			 * wrote each one, as tw_seed_ok says.
			 */
			if (p->dclp_min_txg == 0 && tw->tw_seed_ok)
				dct_set(mos, root, DCT_ROOT_SEEDED, 1,
				    tx);
			dct_set(mos, root, DCT_ROOT_SCOPE,
			    tw->tw_all ? 1 : 0, tx);
			if (tw->tw_seed_ok) {
				dct_set(mos, root, DCT_ROOT_CURRENT,
				    p->dclp_max_txg, tx);
				zfs_dbgmsg("clonedup: %s: the table "
				    "is current as of txg %llu",
				    spa_name(dp->dp_spa),
				    (u_longlong_t)p->dclp_max_txg);
			}
		}
		dct_retire_all(dp, root,
		    dct_get(mos, root, DCT_ROOT_PENDING), 0, tx);
	}
	if (complete && !(p->dclp_flags & (DSF_CLONEDUP_QUICK |
	    DSF_CLONEDUP_DRYRUN)) &&
	    dct_root_v(dcl, mos, &root) == 0 &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0 &&
	    dct_get(mos, root, DCT_ROOT_SEEDED) != 0 &&
	    dct_get(mos, root, DCT_ROOT_CURRENT) < p->dclp_max_txg) {
		DCL_BUMP(dcl, DCK_TABLE_BEHIND, 1);
		zfs_dbgmsg("clonedup: %s: the run left the table "
		    "behind, current as of txg %llu",
		    spa_name(dp->dp_spa), (u_longlong_t)dct_get(mos,
		    root, DCT_ROOT_CURRENT));
	}
	if (wlock)
		rrw_exit(&dp->dp_config_rwlock, FTAG);
	dct_run_clear(dcl);
}

/*
 * Retire everything the table under root holds and mark it
 * discarded, in syncing context.  The frees go on a span a txg, and
 * a run in progress sees the epoch move and stops its table work at
 * once.
 */
static void
dct_discard(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	objset_t *mos = dp->dp_meta_objset;
	dsl_clonedup_range_t *r = NULL;
	uint64_t n = 0;
	uint64_t cap = 0;
	uint64_t gen;
	uint64_t zero[DCT_NSUB] = { 0, 0 };
	uint64_t obj;

	mutex_enter(&tb->dtb_lock);
	tb->dtb_epoch++;
	mutex_exit(&tb->dtb_lock);
	dct_rgen_bump(tb);
	gen = dct_gen_bump(tb, mos, root, tx);
	obj = dct_get(mos, root, DCT_ROOT_RANGES);
	if (obj != 0 && dct_ranges_read(dcl, obj, &r, &n, &cap) ==
	    0) {
		for (uint64_t i = 0; i < n; i++)
			dct_range_retire(mos, root, &r[i], -1, gen,
			    tx);
	}
	dct_ranges_free(r, cap);
	dct_retire(mos, root, obj, gen, tx);
	dct_retire(mos, root, dct_get(mos, root, DCT_ROOT_DICT), gen,
	    tx);
	dct_retire_all(dp, root, dct_get(mos, root, DCT_ROOT_PENDING),
	    0, tx);
	dct_retire_all(dp, root, dct_get(mos, root,
	    DCT_ROOT_RPENDING),
	    0, tx);
	dct_retire_all(dp, root, dct_get(mos, root,
	    DCT_ROOT_WPENDING), 0, tx);
	/* stuck objects get one more try, see the free pass */
	dct_retire_all(dp, root, dct_get(mos, root, DCT_ROOT_STUCK),
	    0, tx);
	tb->dtb_stuck_retried = B_TRUE;
	dct_log_retire(dcl, mos, root, UINT64_MAX, -1, tx);
	dct_retire(mos, root, dct_get(mos, root, DCT_ROOT_LOG), gen,
	    tx);
	dct_set(mos, root, DCT_ROOT_LOG, 0, tx);
	dct_set(mos, root, DCT_ROOT_RANGES, 0, tx);
	dct_set(mos, root, DCT_ROOT_DICT, 0, tx);
	dct_set(mos, root, DCT_ROOT_LINEAGES, 0, tx);
	dct_set(mos, root, DCT_ROOT_SEEDRUN, 0, tx);
	dct_entries_set(mos, root, zero, tx);
	dct_set(mos, root, DCT_ROOT_DISCARD, 1, tx);
	mutex_enter(&tb->dtb_lock);
	tb->dtb_freeing = B_TRUE;
	mutex_exit(&tb->dtb_lock);
}

/*
 * A table of an earlier version is discarded, in syncing context.
 * This version finds its objects by the keys it knows, and once the
 * discard is marked the root counts as this version's, so the free
 * pass ends it as it ends any other.  A later version that changes
 * those keys discards the ones before it by their own.
 */
static void
dct_root_old(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	objset_t *mos = dp->dp_meta_objset;
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_FREEING, DCT_ROOT_STUCK
	};

	zfs_dbgmsg("clonedup: %s: the table has version %llu, older "
	    "than %d, discarding it", spa_name(dp->dp_spa),
	    (u_longlong_t)dct_get(mos, root, DCT_ROOT_VERSION),
	    DCT_VERSION);
	/* the free pass and a new table under the root need them */
	for (int i = 0; i < 3; i++) {
		if (dct_get(mos, root, zaps[i]) == 0) {
			dct_set(mos, root, zaps[i], zap_create(mos,
			    DMU_OTN_ZAP_METADATA, DMU_OT_NONE, 0, tx),
			    tx);
		}
	}
	if (dct_get(mos, root, DCT_ROOT_DISCARD) == 0)
		dct_discard(dp, root, tx);
	dct_set(mos, root, DCT_ROOT_VERSION, DCT_VERSION, tx);
}

/*
 * clonedup_table=off, in the syncing context of the property change.
 * Everything is retired in this one sync task.  A table of a later
 * version is left alone.  So is one whose root does not read, until
 * the free pass finds it readable, after an import or a run.
 */
void
dsl_clonedup_table_prop_sync(dsl_pool_t *dp, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	objset_t *mos = dp->dp_meta_objset;
	uint64_t root = 0;
	int err;

	if (dcl == NULL || dcl->dcl_tbl == NULL ||
	    dp->dp_spa->spa_clonedup_table !=
	    ZPOOL_CLONEDUP_TABLE_OFF)
		return;
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL)
		dct_root_old(dp, root, tx);
	if (err != 0 || dct_get(mos, root, DCT_ROOT_DISCARD) != 0)
		return;
	dct_discard(dp, root, tx);
	zfs_dbgmsg("clonedup: %s: clonedup_table=off, discarding the "
	    "table", spa_name(dp->dp_spa));
}

/*
 * Freeing, a bounded span a txg in syncing context.  Before it frees
 * a span it reads the span's indirect blocks with DB_RF_CANFAIL and
 * holds them until the txg has synced, since dnode_sync() reads them
 * with DB_RF_MUST_SUCCEED.  An object whose indirect block cannot be
 * read goes to the stuck ZAP, counted, and the next run retries it.
 */
typedef struct dct_hold {
	list_node_t	dh_node;
	dmu_buf_impl_t	*dh_db;
} dct_hold_t;

static int
dct_free_read(dsl_clonedup_tbl_t *tb, dnode_t *dn, uint64_t first,
    uint64_t last)
{
	int epbs = dn->dn_indblkshift - SPA_BLKPTRSHIFT;
	int err = 0;

	for (int level = 1; level < dn->dn_nlevels && err ==
	    0; level++) {
		uint64_t a = dct_shr(first, (uint64_t)epbs * level);
		uint64_t b = dct_shr(last, (uint64_t)epbs * level);

		for (uint64_t blk = a; blk <= b && err == 0; blk++) {
			dmu_buf_impl_t *db;
			dct_hold_t *h;

			rw_enter(&dn->dn_struct_rwlock, RW_READER);
			db = dbuf_hold_level(dn, level, blk, tb);
			rw_exit(&dn->dn_struct_rwlock);
			if (db == NULL) {
				err = SET_ERROR(EIO);
				break;
			}
			err = dbuf_read(db, NULL,
			    DB_RF_CANFAIL | DB_RF_NOPREFETCH);
			h = kmem_zalloc(sizeof (*h), KM_SLEEP);
			h->dh_db = db;
			mutex_enter(&tb->dtb_lock);
			list_insert_tail(&tb->dtb_holds, h);
			mutex_exit(&tb->dtb_lock);
		}
	}
	return (err);
}

/*
 * Free up to *spansp spans from the end of obj, as one truncation,
 * or the object once nothing in it is allocated.  The object goes a
 * txg after its last span, when no hold of dct_free_read() is left.
 * Returns 1 once the object is gone, 0 if it has more, and -1 if it
 * is stuck.
 */
static int
dct_free_obj(dsl_clonedup_t *dcl, uint64_t obj, uint_t *spansp,
    dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	objset_t *mos = dcl->dcl_dp->dp_meta_objset;
	dmu_object_info_t doi;
	dnode_t *dn;
	uint64_t blksz;
	uint64_t span;
	uint64_t end;
	uint64_t off;
	uint64_t n;

	if (dmu_object_info(mos, obj, &doi) != 0)
		return (1);
	/* a number retired twice may name another object by now */
	if (doi.doi_type != DMU_OTN_UINT64_DATA &&
	    doi.doi_type != DMU_OTN_UINT64_METADATA &&
	    doi.doi_type != DMU_OTN_ZAP_METADATA) {
		zfs_dbgmsg("clonedup: %s: retired object %llu has "
		    "type %u, left alone",
		    spa_name(dcl->dcl_dp->dp_spa), (u_longlong_t)obj,
		    (uint_t)doi.doi_type);
		return (1);
	}
	if (doi.doi_physical_blocks_512 == 0) {
		VERIFY0(dmu_object_free(mos, obj, tx));
		return (1);
	}
	if (dnode_hold(mos, obj, FTAG, &dn) != 0)
		return (1);
	blksz = doi.doi_data_block_size;
	span = blksz << (dn->dn_indblkshift - SPA_BLKPTRSHIFT);
	end = MAX(doi.doi_max_offset, blksz);
	n = MIN(*spansp, howmany(end, span));
	off = end > n * span ? (end - n * span) / span * span : 0;
	if (dn->dn_nlevels > 1 && dct_free_read(tb, dn, off / blksz,
	    (end - 1) / blksz) != 0) {
		dnode_rele(dn, FTAG);
		return (-1);
	}
	dnode_rele(dn, FTAG);
	VERIFY0(dmu_free_range(mos, obj, off, DMU_OBJECT_END, tx));
	*spansp -= n;
	return (0);
}

/* The last of a discarded table, once all its objects are freed. */
static void
dct_root_destroy(dsl_pool_t *dp, uint64_t root, dmu_tx_t *tx)
{
	dsl_clonedup_tbl_t *tb = dp->dp_clonedup->dcl_tbl;
	objset_t *mos = dp->dp_meta_objset;
	const char *zaps[] = {
		DCT_ROOT_PENDING, DCT_ROOT_FREEING, DCT_ROOT_STUCK,
		DCT_ROOT_RPENDING, DCT_ROOT_WPENDING
	};

	for (size_t i = 0; i < ARRAY_SIZE(zaps); i++) {
		uint64_t obj = dct_get(mos, root, zaps[i]);

		if (obj != 0)
			VERIFY0(dmu_object_free(mos, obj, tx));
	}
	VERIFY0(zap_remove(mos, DMU_POOL_DIRECTORY_OBJECT,
	    DMU_POOL_CLONEDUP_TABLE, tx));
	VERIFY0(dmu_object_free(mos, root, tx));
	tb->dtb_free_cookie = 0;
	tb->dtb_free_idle = B_FALSE;
	tb->dtb_free_hits = B_FALSE;
	tb->dtb_free_scnt = 0;
	tb->dtb_free_smin = 0;
	zfs_dbgmsg("clonedup: %s: discarded the table",
	    spa_name(dp->dp_spa));
}

void
dsl_clonedup_table_sync(dsl_pool_t *dp, dmu_tx_t *tx)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_tbl_t *tb;
	objset_t *mos = dp->dp_meta_objset;
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t batch[DCT_FREE_BATCH][3];
	uint64_t root = 0;
	uint64_t freeing;
	uint64_t stuck;
	uint64_t min;
	uint64_t resume = 0;
	boolean_t again = B_FALSE;
	uint64_t cnt = 0;
	uint64_t looked = 0;
	uint64_t gone = 0;
	boolean_t end = B_FALSE;
	uint_t spans = DCT_FREE_SPANS;
	uint_t nb = 0;
	int err;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return;
	/* after an import, nothing else wakes the zthr for them */
	if (atomic_load_32(&tb->dtb_rewrite) != 0 ||
	    atomic_load_32(&tb->dtb_merge) != 0 ||
	    atomic_load_32(&tb->dtb_wpclean) != 0)
		dsl_clonedup_apply_wakeup(dp->dp_spa);
	if (!tb->dtb_freeing || !spa_writeable(dp->dp_spa))
		return;
	/* frees dirty the MOS, and a later pass would free again */
	if (spa_sync_pass(dp->dp_spa) > 1)
		return;
	/* a table of a later version is left alone */
	err = dct_root_v(dcl, mos, &root);
	if (err == EINVAL) {
		/* readers read under the config lock, see run_end */
		boolean_t wlock = !dsl_pool_config_held_writer(dp);

		if (wlock) {
			rrw_enter(&dp->dp_config_rwlock, RW_WRITER,
			    FTAG);
		}
		dct_root_old(dp, root, tx);
		if (wlock)
			rrw_exit(&dp->dp_config_rwlock, FTAG);
		return;
	}
	if (err != 0) {
		tb->dtb_freeing = B_FALSE;
		return;
	}
	/* clonedup_table=off came while the root did not read */
	if (dp->dp_spa->spa_clonedup_table ==
	    ZPOOL_CLONEDUP_TABLE_OFF &&
	    dct_get(mos, root, DCT_ROOT_DISCARD) == 0) {
		boolean_t wlock = !dsl_pool_config_held_writer(dp);

		if (wlock) {
			rrw_enter(&dp->dp_config_rwlock, RW_WRITER,
			    FTAG);
		}
		dct_discard(dp, root, tx);
		if (wlock)
			rrw_exit(&dp->dp_config_rwlock, FTAG);
		zfs_dbgmsg("clonedup: %s: clonedup_table=off, "
		    "discarding the table", spa_name(dp->dp_spa));
		return;
	}
	if (!tb->dtb_gen_ok)
		dct_gen_set(tb, dct_get(mos, root, DCT_ROOT_GEN));
	freeing = dct_get(mos, root, DCT_ROOT_FREEING);
	stuck = dct_get(mos, root, DCT_ROOT_STUCK);
	min = dct_pin_min(tb);
	if (zap_count(mos, freeing, &cnt) != 0)
		return;
	/* the last pass found nothing, and nothing has changed */
	if (tb->dtb_free_idle && cnt == tb->dtb_free_cnt &&
	    min == tb->dtb_free_min)
		return;
	tb->dtb_free_idle = B_FALSE;
	/* a pass begins, and what it goes idle on must hold */
	if (tb->dtb_free_cookie == 0) {
		tb->dtb_free_scnt = cnt;
		tb->dtb_free_smin = min;
	}

	/* go on from where the last look stopped */
	za = zap_attribute_alloc();
	(void) zap_cursor_init_serialized(&zc, mos, freeing,
	    tb->dtb_free_cookie);
	while (nb < DCT_FREE_BATCH && looked < DCT_FREE_LOOK) {
		if (zap_cursor_retrieve(&zc, za) != 0) {
			end = B_TRUE;
			break;
		}
		looked++;
		if (za->za_first_integer == 0 ||
		    za->za_first_integer <= min) {
			batch[nb][0] = zfs_strtonum(za->za_name,
			    NULL);
			batch[nb][1] = za->za_first_integer;
			batch[nb][2] = zap_cursor_serialize(&zc);
			nb++;
		}
		zap_cursor_advance(&zc);
	}
	tb->dtb_free_cookie = end ? 0 : zap_cursor_serialize(&zc);
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	if (nb > 0)
		tb->dtb_free_hits = B_TRUE;

	for (uint_t i = 0; i < nb; i++) {
		int done = 0;

		if (spans > 0) {
			done = dct_free_obj(dcl, batch[i][0], &spans,
			    tx);
		}
		/* the next txg goes on from the first one left */
		if (done == 0 && !again) {
			again = B_TRUE;
			resume = batch[i][2];
		}
		if (done == 0)
			continue;
		VERIFY0(zap_remove_int(mos, freeing, batch[i][0],
		    tx));
		gone++;
		if (done > 0) {
			DCL_BUMP(dcl, DCK_TABLE_FREED, 1);
		} else {
			(void) zap_add_int(mos, stuck, batch[i][0],
			    tx);
			DCL_BUMP(dcl, DCK_TABLE_STUCK, 1);
			zfs_dbgmsg("clonedup: %s: table object %llu "
			    "is stuck", spa_name(dp->dp_spa),
			    (u_longlong_t)batch[i][0]);
		}
	}
	if (again) {
		tb->dtb_free_cookie = resume;
		end = B_FALSE;
	}
	if (end) {
		/*
		 * A whole pass that found nothing to free, with no
		 * entry added and the oldest pin where it was when
		 * the pass began.  An entry it passed over under an
		 * older pin may be free now, so a change sends it
		 * round again.
		 */
		if (!tb->dtb_free_hits && cnt > gone &&
		    cnt == tb->dtb_free_scnt &&
		    min == tb->dtb_free_smin) {
			tb->dtb_free_idle = B_TRUE;
			tb->dtb_free_cnt = cnt - gone;
			tb->dtb_free_min = min;
		}
		tb->dtb_free_hits = B_FALSE;
	}
	if (cnt > gone || nb > 0)
		return;
	if (dct_get(mos, root, DCT_ROOT_DISCARD) != 0) {
		uint64_t ns = 0;

		if (zap_count(mos, stuck, &ns) != 0)
			return;
		if (ns == 0) {
			dct_root_destroy(dp, root, tx);
		} else if (!tb->dtb_stuck_retried) {
			/* once an import, as a read may work now */
			tb->dtb_stuck_retried = B_TRUE;
			dct_retire_all(dp, root, stuck, 0, tx);
			return;
		}
	}
	tb->dtb_freeing = B_FALSE;
}

/* The txg has synced, so the indirect blocks a free read can go. */
void
dsl_clonedup_table_sync_done(dsl_pool_t *dp)
{
	dsl_clonedup_t *dcl = dp->dp_clonedup;
	dsl_clonedup_tbl_t *tb;
	dct_hold_t *h;

	if (dcl == NULL || (tb = dcl->dcl_tbl) == NULL)
		return;
	for (;;) {
		mutex_enter(&tb->dtb_lock);
		h = list_remove_head(&tb->dtb_holds);
		mutex_exit(&tb->dtb_lock);
		if (h == NULL)
			break;
		dbuf_rele(h->dh_db, tb);
		kmem_free(h, sizeof (*h));
	}
}

void
dsl_clonedup_table_init(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = kmem_zalloc(sizeof (*tb), KM_SLEEP);
	dsl_clonedup_tw_t *tw = &tb->dtb_tw;
	uint64_t root;

	mutex_init(&tb->dtb_lock, NULL, MUTEX_DEFAULT, NULL);
	list_create(&tb->dtb_pins, sizeof (dsl_clonedup_tpin_t),
	    offsetof(dsl_clonedup_tpin_t, dtp_node));
	list_create(&tb->dtb_holds, sizeof (dct_hold_t),
	    offsetof(dct_hold_t, dh_node));
	list_create(&tb->dtb_copies, sizeof (dsl_clonedup_tcopy_t),
	    offsetof(dsl_clonedup_tcopy_t, dc_node));
	list_create(&tb->dtb_app_lins, sizeof (dct_plin_t),
	    offsetof(dct_plin_t, pl_node));
	cv_init(&tb->dtb_cv, NULL, CV_DEFAULT, NULL);
	avl_create(&tw->tw_heads, dct_lin_compare,
	    sizeof (dsl_clonedup_tlin_t),
	    offsetof(dsl_clonedup_tlin_t, dln_node));
	zfs_btree_create(&tw->tw_spill, dct_ent_compare, NULL,
	    sizeof (dsl_clonedup_tent_t));
	zfs_btree_create(&tw->tw_cand, dct_cand_compare, NULL,
	    sizeof (dsl_clonedup_tcand_t));
	tw->tw_done = B_TRUE;
	/* import reads the directory, and this reads no more */
	if (dcl->dcl_dp->dp_meta_objset != NULL &&
	    dct_root(dcl->dcl_dp->dp_meta_objset, &root) == 0) {
		tb->dtb_freeing = B_TRUE;
		tb->dtb_rewrite = 1;
		tb->dtb_merge = 1;
		tb->dtb_wpclean = 1;
	}
	dcl->dcl_tbl = tb;
}

void
dsl_clonedup_table_fini(dsl_clonedup_t *dcl)
{
	dsl_clonedup_tbl_t *tb = dcl->dcl_tbl;
	dsl_clonedup_tw_t *tw;
	dsl_clonedup_tpin_t *p;
	dsl_clonedup_tcopy_t *c;
	dct_plin_t *pl;

	if (tb == NULL)
		return;
	tw = &tb->dtb_tw;
	dct_run_clear(dcl);
	while ((c = list_remove_head(&tb->dtb_copies)) != NULL)
		dct_copy_free(dcl, c);
	list_destroy(&tb->dtb_copies);
	while ((pl = list_remove_head(&tb->dtb_app_lins)) != NULL)
		kmem_free(pl, sizeof (*pl));
	list_destroy(&tb->dtb_app_lins);
	cv_destroy(&tb->dtb_cv);
	zfs_btree_destroy(&tw->tw_spill);
	zfs_btree_destroy(&tw->tw_cand);
	avl_destroy(&tw->tw_heads);
	while ((p = list_remove_head(&tb->dtb_pins)) != NULL)
		kmem_free(p, sizeof (*p));
	list_destroy(&tb->dtb_pins);
	ASSERT(list_is_empty(&tb->dtb_holds));
	list_destroy(&tb->dtb_holds);
	mutex_destroy(&tb->dtb_lock);
	kmem_free(tb, sizeof (*tb));
	dcl->dcl_tbl = NULL;
}

/*
 * Scrub and resilver read a table segment's level 0 blocks as
 * speculative, as they read intent log blocks, so damage there logs
 * no permanent error.  No DMU object in the MOS but a segment has
 * the type, so the test is the type and needs no lookup.
 */
boolean_t
dsl_clonedup_table_scrub_bp(const blkptr_t *bp,
    const zbookmark_phys_t *zb)
{
	return (zb->zb_objset == DMU_META_OBJSET && zb->zb_level ==
	    0 && BP_GET_TYPE(bp) == DMU_OTN_UINT64_DATA);
}

/*
 * Every object the table holds, for zdb.  Returns ENOENT when the
 * pool has no table, and ENOTSUP for a later version, whose objects
 * this code does not know.
 */
static void
dct_zap_objects(objset_t *mos, uint64_t zobj,
    dsl_clonedup_table_obj_cb_t *cb, void *arg)
{
	zap_cursor_t zc;
	zap_attribute_t *za;

	if (zobj == 0)
		return;
	cb(zobj, arg);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, zobj); zap_cursor_retrieve(&zc,
	    za) == 0; zap_cursor_advance(&zc))
		cb(zfs_strtonum(za->za_name, NULL), arg);
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
}

static void
dct_log_objects(objset_t *mos, uint64_t lobj,
    dsl_clonedup_table_obj_cb_t *cb, void *arg)
{
	dsl_clonedup_tbatch_t b;
	zap_cursor_t zc;
	zap_attribute_t *za;

	if (lobj == 0)
		return;
	cb(lobj, arg);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos, lobj); zap_cursor_retrieve(&zc,
	    za) == 0; zap_cursor_advance(&zc)) {
		if (za->za_num_integers != DCT_BATCH_WORDS ||
		    zap_lookup(mos, lobj, za->za_name,
		    sizeof (uint64_t),
		    DCT_BATCH_WORDS, &b) != 0)
			continue;
		if (b.dtg_seg != 0)
			cb(b.dtg_seg, arg);
		if (b.dtg_fence != 0)
			cb(b.dtg_fence, arg);
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
}

int
dsl_clonedup_table_objects(objset_t *mos,
    dsl_clonedup_table_obj_cb_t *cb, void *arg)
{
	zap_cursor_t zc;
	zap_attribute_t *za;
	uint64_t rec[DCT_RANGE_WORDS];
	uint64_t root;
	uint64_t ranges;
	int err;

	if ((err = dct_root(mos, &root)) != 0)
		return (err);
	/* a later version's objects are not known here */
	if (dct_get(mos, root, DCT_ROOT_VERSION) > DCT_VERSION)
		return (SET_ERROR(ENOTSUP));
	cb(root, arg);
	if (dct_get(mos, root, DCT_ROOT_DICT) != 0)
		cb(dct_get(mos, root, DCT_ROOT_DICT), arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_PENDING), cb,
	    arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_FREEING), cb,
	    arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_STUCK), cb,
	    arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_RPENDING),
	    cb,
	    arg);
	dct_zap_objects(mos, dct_get(mos, root, DCT_ROOT_WPENDING),
	    cb, arg);
	dct_log_objects(mos, dct_get(mos, root, DCT_ROOT_LOG), cb,
	    arg);
	ranges = dct_get(mos, root, DCT_ROOT_RANGES);
	if (ranges == 0)
		return (0);
	cb(ranges, arg);
	za = zap_attribute_alloc();
	for (zap_cursor_init(&zc, mos,
	    ranges); zap_cursor_retrieve(&zc, za) ==
	    0; zap_cursor_advance(&zc)) {
		const dsl_clonedup_range_t *r =
		    (const dsl_clonedup_range_t *)rec;

		if (za->za_num_integers != DCT_RANGE_WORDS ||
		    zap_lookup(mos, ranges, za->za_name,
		    sizeof (uint64_t), DCT_RANGE_WORDS, rec) != 0)
			continue;
		for (int s = 0; s < DCT_NSUB; s++) {
			for (int l = 0; l < DCT_NLEVEL; l++) {
				if (r->dcr_lv[s][l].dtv_seg != 0)
					cb(r->dcr_lv[s][l].dtv_seg,
					    arg);
				if (r->dcr_lv[s][l].dtv_fence != 0)
					cb(r->dcr_lv[s][l].dtv_fence,
					    arg);
			}
		}
	}
	zap_cursor_fini(&zc);
	zap_attribute_free(za);
	return (0);
}

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, table_delay_ms, UINT,
	ZMOD_RW, "Test only: ms to sleep before each table write, "
	"before an ended run's table state is freed, and per 1024 "
	"entries a send's copy reads");

ZFS_MODULE_PARAM(zfs_clonedup, zfs_clonedup_, table_txg_bytes, U64,
	ZMOD_RW, "Bytes of a clonedup table write one txg takes");
