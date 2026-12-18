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
#	When setfacl fails for lack of space, the file's mode must
#	not change.
#
# STRATEGY:
#	1. Create a dataset with acltype=posix and a 32 MiB quota,
#	   and a file in it with mode 0700.
#	2. Fill the dataset with data, then with xattrs on the
#	   file, until no more can be written.
#	3. Run "setfacl -m m:r" on the file. It must fail, and the
#	   mode must still be 0700, not 0740.
#

verify_runnable "global"

typeset ds=$TESTPOOL/$TESTFS/aclfull
typeset mnt=$TESTDIR/aclfull
typeset val=$(printf '%01024d' 0)

function cleanup
{
	datasetexists $ds && destroy_dataset $ds -f
}

log_assert "A setfacl that fails for lack of space leaves the mode"
log_onexit cleanup

log_must zfs create -o acltype=posix -o quota=32M \
    -o compression=off -o mountpoint=$mnt $ds
typeset file=$mnt/file
log_must touch $file
log_must chmod 0700 $file

dd if=/dev/urandom of=$mnt/fill bs=1M count=64 2>/dev/null
log_must sync_pool $TESTPOOL
typeset -i i=0
while (( i < 20000 )) && \
    setfattr -n user.x$i -v $val $file 2>/dev/null; do
	(( i += 1 ))
done
log_must sync_pool $TESTPOOL
log_note "$i xattrs fit after the data"

if setfacl -m m:r $file 2>/dev/null; then
	log_unsupported "setfacl succeeded with no space left"
fi
typeset mode=$(stat -c %a $file)
[[ $mode == 700 ]] || log_fail "failed setfacl changed mode to $mode"

log_pass "A setfacl that fails for lack of space leaves the mode"
