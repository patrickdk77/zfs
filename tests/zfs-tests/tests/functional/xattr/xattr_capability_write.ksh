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
#	Writing to a file removes its security.capability xattr, as
#	the kernel's generic write path does.
#
# STRATEGY:
#	1. Write a file, give it cap_chown=ep through the
#	   security.capability xattr and check the xattr is there.
#	2. Write to the file. The xattr must be gone.
#	3. Set the xattr again and write again. The xattr must be
#	   gone again, so a file already seen without capabilities
#	   is still checked after a later setxattr.
#

verify_runnable "global"

typeset file=$TESTDIR/capfile
typeset cap="0sAQAAAgEAAAAAAAAAAAAAAAAAAAA="

function cleanup
{
	rm -f $file
}

function check_stripped
{
	typeset round=$1

	log_must setfattr -n security.capability -v $cap $file
	log_must getfattr -n security.capability $file
	log_must dd if=/dev/urandom of=$file bs=4k count=1 \
	    conv=notrunc
	if getfattr -n security.capability $file >/dev/null 2>&1; then
		log_fail "write $round left security.capability in place"
	fi
}

log_assert "Writing to a file removes its security.capability xattr"
log_onexit cleanup

log_must dd if=/dev/urandom of=$file bs=128k count=1
log_must sync_pool $TESTPOOL

check_stripped 1
check_stripped 2

log_pass "Writing to a file removes its security.capability xattr"
