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
#	A truncate or write by an unprivileged member of the file's
#	group always clears set-user-ID, but clears set-group-ID only
#	when the group execute bit is set, as Linux does for other
#	filesystems.
#
# STRATEGY:
#	1. Give a file owned by a test user and its group mode 6744
#	   and truncate and write it as that user with "echo > file".
#	   The mode must become 2744.
#	2. Give a file owned by root and the test group mode 6666 and
#	   write to it as the test user, once buffered and once with
#	   O_DIRECT. The mode must become 2666 after each write.
#

verify_runnable "global"

typeset user=suidtest1
typeset group=suidtest
typeset file=$TESTDIR/suid_no_gx

function cleanup
{
	rm -f $file
	del_user $user
	del_group $group
}

function check_mode
{
	typeset want=$1 what=$2
	typeset mode=$(stat -c %a $file)

	[[ $mode == $want ]] || log_fail "$what left mode $mode, not $want"
}

log_assert "Set-group-ID survives a truncate or write without g+x"
log_onexit cleanup

log_must add_group $group
log_must add_user $group $user

log_must touch $file
log_must chown $user:$group $file
log_must chmod 6744 $file
log_must user_run $user sh -c "echo > $file"
check_mode 2744 "truncate"

log_must chown root:$group $file
for flag in "" "oflag=direct"; do
	log_must chmod 6666 $file
	log_must user_run $user dd if=/dev/zero of=$file bs=4k \
	    count=1 conv=notrunc $flag
	check_mode 2666 "write ${flag:-buffered}"
done

log_pass "Set-group-ID survives a truncate or write without g+x"
