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
# DESCRIPTION:
#	FICLONE of a file larger than the pool's remaining free space
#	succeeds, since a clone allocates no data blocks.
#
# STRATEGY:
#	1. Create a 1 GiB pool with compression off and recordsize=16K.
#	2. Write a file of 70% of the available space.
#	3. Without syncing, clone it with FICLONE. The clone must
#	   succeed and share every block with the file.
#

. $STF_SUITE/include/libtest.shlib
. $STF_SUITE/tests/functional/block_cloning/block_cloning.kshlib

verify_runnable "global"

claim="FICLONE of a file larger than the free space succeeds"

log_assert $claim

typeset vdev=$TEST_BASE_DIR/block_cloning_larger_than_free.vdev

function cleanup
{
	datasetexists $TESTPOOL && destroy_pool $TESTPOOL
	rm -f $vdev
}

log_onexit cleanup

log_must truncate -s 1G $vdev
log_must zpool create -o feature@block_cloning=enabled \
    -O compression=off -O recordsize=16K $TESTPOOL $vdev

typeset -i avail=$(get_prop available $TESTPOOL)
typeset -i mb=$((avail * 7 / 10 / 1048576))
log_note "writing $mb MiB of $((avail / 1048576)) MiB available"
log_must dd if=/dev/urandom of=/$TESTPOOL/file1 bs=1M count=$mb

log_must clonefile -c /$TESTPOOL/file1 /$TESTPOOL/file2
log_must sync_pool $TESTPOOL

log_must have_same_content /$TESTPOOL/file1 /$TESTPOOL/file2
typeset blocks=$(get_same_blocks $TESTPOOL file1 $TESTPOOL file2)
log_must [ $(echo $blocks | wc -w) -eq $((mb * 64)) ]

log_pass $claim
