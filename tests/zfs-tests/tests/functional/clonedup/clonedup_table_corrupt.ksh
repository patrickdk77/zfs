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
#	A run reads a clonedup table entry block that fails its
#	checksum only once, and logs no permanent error.  zio retries
#	a failed read once, so the device counts two CKSUM errors.
#	The run rebuilds the part of the table the block held.  An I/O
#	error on a pool with no redundancy does log a permanent error,
#	which zpool status -v lists until the run has rebuilt the
#	table and two scrubs have completed.
#
# STRATEGY:
#	1. On a one-disk pool, write a file and a byte copy and run.
#	   The table's shared base is one segment with one block.
#	2. Export and import to drop the caches, inject checksum
#	   errors on that block, and run.  The run reads the block
#	   once, zio retries it once, and the disk counts two CKSUM
#	   errors.  zpool status -v lists no error, table_damaged
#	   counts the block, and the table has every entry again, in a
#	   new segment.
#	3. Do the same with I/O errors.  zpool status -v lists a
#	   metadata error after the run, and none after two scrubs.
#

verify_runnable "global"

function cleanup
{
	zinject -c all >/dev/null 2>&1
	clonedup_cleanup
}

# The CKSUM count of the pool's one disk.
function disk_cksum
{
	zpool status -p $TESTPOOL | awk -v p=$TESTPOOL '
	    f { print $5; exit }
	    $1 == p { f = 1 }'
}

# Fail every read of the shared base's block 0 with error $1.
function inject_segment # error
{
	typeset seg=$(clonedup_table_segment shared)

	clonedup_assert_counts "$seg"
	log_must zpool export $TESTPOOL
	log_must zpool import $TESTPOOL
	log_must zpool clear $TESTPOOL
	log_must zinject -b $(printf "0:%x:0:0" $seg) -e $1 -T read \
	    $TESTPOOL
}

log_assert "a damaged table block is read once and gets rebuilt"
log_onexit cleanup

CD_VDEV=""
CD_NDISKS=1
clonedup_pool_create -o clonedup_table=on
clonedup_write /$TESTPOOL/a
clonedup_dup /$TESTPOOL/a /$TESTPOOL/b
clonedup_sync
clonedup_run
clonedup_table_is shared_entries $CD_BLOCKS
typeset seg0=$(clonedup_table_segment shared)
clonedup_assert_counts "$seg0"

inject_segment checksum
clonedup_run
log_must zinject -c all
typeset ck=$(disk_cksum)
clonedup_assert_counts "$ck"
log_note "CKSUM $ck after one bad table block"
# zio_vdev_io_assess() retries a failed read once.
log_must [ $ck -eq 2 ]
log_must eval "zpool status -v $TESTPOOL | grep -q \
    'No known data errors'"
clonedup_kstat_gt table_damaged 0
clonedup_table_is shared_entries $CD_BLOCKS
typeset seg1=$(clonedup_table_segment shared)
clonedup_assert_counts "$seg1"
log_must [ $seg1 -ne $seg0 ]
clonedup_table_wait freeing 0

inject_segment io
clonedup_run
log_must zinject -c all
log_must eval "zpool status -v $TESTPOOL | grep -q '<metadata>'"
clonedup_table_is shared_entries $CD_BLOCKS
log_must [ $(clonedup_table_segment shared) -ne $seg1 ]
clonedup_table_wait freeing 0
log_must zpool scrub -w $TESTPOOL
log_must zpool scrub -w $TESTPOOL
log_must eval "zpool status -v $TESTPOOL | grep -q \
    'No known data errors'"

log_must cmp /$TESTPOOL/a /$TESTPOOL/b
clonedup_leakcheck

log_pass "a damaged table block is read once and gets rebuilt"
