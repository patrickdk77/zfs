#!/bin/ksh -p
# SPDX-License-Identifier: CDDL-1.0
#
# This file and its contents are supplied under the terms of the
# Common Development and Distribution License ("CDDL"), version 1.0.
# You may only use this file in accordance with the terms of version
# 1.0 of the CDDL.
#
# A full copy of the text of the CDDL should have accompanied this
# source.  A copy of the CDDL is also available via the Internet at
# https://opensource.org/license/CDDL-1.0.
#
#
# Copyright (c) 2026, Patrick Domack. All rights reserved.
#

. $STF_SUITE/tests/functional/clonedup/clonedup.kshlib

#
# DESCRIPTION:
#	A dry run leaves the clonedup table as it found it, though a
#	run that keeps the table has work to do on it.  The dry run
#	writes nothing to the MOS, and neither the table zdb prints
#	nor the table counters change.
#
# STRATEGY:
#	1. Write a file and a byte copy in one dataset and run, which
#	   seeds the table.
#	2. Remove the first file, and write a file and a byte copy in
#	   a new dataset.  A run that keeps the table now changes
#	   entries and adds a lineage.
#	3. With free_bpobj_enabled off, wait until the MOS root stops
#	   moving.  Record it, the table and the table counters, and
#	   run -n.  The dry run would clone the new pair, and all
#	   three records are as they were.
#	4. Run.  The table and its counters change, so the records
#	   show a change when there is one.
#

verify_runnable "global"

# The birth of the MOS root block pointer, which moves with every
# write to the MOS.
function cd_mos_birth
{
	zdb -u $TESTPOOL | awk '$1 == "bp" &&
	    match($0, /birth=[0-9]+L/) {
		print substr($0, RSTART + 6, RLENGTH - 7)
	}'
}

# The lines zdb -ddddd prints for the table under the pool
# directory, the entry's own line and every line indented below it.
function cd_table
{
	typeset out
	typeset -i i

	for ((i = 0; i < 5; i++)); do
		out=$(zdb -ddddd $TESTPOOL 1 2>/dev/null) && break
		sleep 1
	done
	print -r -- "$out" | awk '
	    /org.openzfs:clonedup_table = / { rec = 1; print; next }
	    rec && /^\t\t\t/ { print; next }
	    rec { exit }'
}

# Each table counter of the clonedup kstat, as "name value".
function cd_counters
{
	typeset n

	for n in walks loaded added dropped rehome_set rehome_moved \
	    spilled no_entry bytes sync_max_us damaged abandoned \
	    freed stuck lookups copies send_bytes recv_bytes appends \
	    append_lost append_run_lost merges folds rewrites \
	    bg_merges behind; do
		print "table_$n $(clonedup_kstat table_$n)"
	done
}

function cleanup
{
	log_must restore_tunable FREE_BPOBJ_ENABLED
	clonedup_cleanup
}

log_assert "a dry run leaves the clonedup table as it found it"
log_onexit cleanup
log_must save_tunable FREE_BPOBJ_ENABLED

clonedup_pool_create -o clonedup_table=on
log_must zfs create $TESTPOOL/a
clonedup_write /$TESTPOOL/a/f
clonedup_dup /$TESTPOOL/a/f /$TESTPOOL/a/g
clonedup_sync
clonedup_run
clonedup_table_is seeded 1
clonedup_table_is shared_entries $CD_BLOCKS

log_must rm /$TESTPOOL/a/f
log_must zfs create $TESTPOOL/b
clonedup_write /$TESTPOOL/b/f
clonedup_dup /$TESTPOOL/b/f /$TESTPOOL/b/g
clonedup_sync

# In every txg a scan runs in, dsl_process_async_destroys() dirties
# the free bpobj, empty or not, and that writes the MOS for any scan.
# With it off, only a write of the dry run's own moves the MOS root.
typeset fbe=$(get_tunable FREE_BPOBJ_ENABLED)
log_must set_tunable32 FREE_BPOBJ_ENABLED 0

typeset mos=$(cd_mos_birth) now
typeset -i i
for ((i = 0; i < 10; i++)); do
	log_must zpool sync $TESTPOOL
	now=$(cd_mos_birth)
	[[ $now == "$mos" ]] && break
	mos=$now
done
clonedup_assert_counts "$mos"
log_must [ "$now" = "$mos" ]
typeset t0=$(cd_table)
typeset c0=$(cd_counters)
[[ -n $t0 ]] || log_fail "zdb shows no clonedup table"

clonedup_run -n
log_must [ "$(clonedup_jstat clonedup_candidates)" -eq $CD_BLOCKS ]
log_must [ "$(clonedup_jstat clonedup_applied)" -eq $CD_BLOCKS ]

log_must zpool sync $TESTPOOL
log_must [ "$(cd_mos_birth)" = "$mos" ]
log_must set_tunable32 FREE_BPOBJ_ENABLED $fbe
typeset t1=$(cd_table)
typeset c1=$(cd_counters)
if [[ "$t1" != "$t0" ]]; then
	log_note "the table before the dry run:"
	log_note "$t0"
	log_note "and after it:"
	log_note "$t1"
	log_fail "the dry run changed the clonedup table"
fi
if [[ "$c1" != "$c0" ]]; then
	log_note "the table counters before the dry run:"
	log_note "$c0"
	log_note "and after it:"
	log_note "$c1"
	log_fail "the dry run changed the table counters"
fi

clonedup_run
typeset t2=$(cd_table)
typeset c2=$(cd_counters)
log_note "the table after the run:"
log_note "$t2"
log_must [ "$t2" != "$t0" ]
log_must [ "$c2" != "$c0" ]

log_must cmp /$TESTPOOL/b/f /$TESTPOOL/b/g
clonedup_leakcheck

log_pass "a dry run leaves the clonedup table as it found it"
