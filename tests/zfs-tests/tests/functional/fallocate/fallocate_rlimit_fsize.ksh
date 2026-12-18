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

. $STF_SUITE/include/libtest.shlib

#
# DESCRIPTION:
#	Growing a file past RLIMIT_FSIZE must fail with EFBIG and
#	leave the file's size alone, for fallocate and for FICLONE,
#	as it does for write(2).
#
# STRATEGY:
#	1. Write a 4 MiB source file with no file size limit.
#	2. Under ulimit -f, with SIGXFSZ ignored, extend an empty
#	   file to 4 MiB with a mode 0 fallocate, with a
#	   FALLOC_FL_ZERO_RANGE fallocate, and with FICLONE from
#	   the source. Each must fail with EFBIG and leave the
#	   file empty.
#	3. A 256 KiB fallocate within the limit must succeed.
#

verify_runnable "global"

typeset src=$TESTDIR/src
typeset dst=$TESTDIR/dst
typeset errfile=$TEST_BASE_DIR/fallocate_rlimit_fsize.err

function cleanup
{
	rm -f $src $dst $errfile
}

function limited
{
	(trap '' XFSZ; ulimit -f 1024; "$@") 2>$errfile
}

function check_efbig
{
	typeset what=$1
	shift

	log_must rm -f $dst
	log_must touch $dst
	if limited "$@"; then
		log_fail "$what grew the file past RLIMIT_FSIZE"
	fi
	log_note "$what: $(<$errfile)"
	grep -q 'File too large' $errfile || \
	    log_fail "$what failed without EFBIG"
	typeset size=$(stat_size $dst)
	(( size == 0 )) || log_fail "$what left the file at $size bytes"
}

log_assert "Growing a file past RLIMIT_FSIZE fails with EFBIG"
log_onexit cleanup

log_must dd if=/dev/urandom of=$src bs=1M count=4
log_must sync_pool $TESTPOOL

check_efbig "fallocate" fallocate -l 4M $dst
check_efbig "fallocate -z" fallocate -z -l 4M $dst
check_efbig "FICLONE" clonefile -c $src $dst

log_must rm -f $dst
log_must limited fallocate -l 256K $dst
typeset size=$(stat_size $dst)
(( size == 262144 )) || log_fail "fallocate within the limit: $size"

log_pass "Growing a file past RLIMIT_FSIZE fails with EFBIG"
