dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # 5.3 API change
dnl # file_modified() was added to fold the "clear the privileges, then
dnl # update the times" pair that every path modifying a file has to do.
dnl # Older kernels open-code the pair, so provide it in vfs_compat.h.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_FILE_MODIFIED], [
	ZFS_LINUX_TEST_SRC([file_modified], [
		#include <linux/fs.h>
	], [
		struct file *file = NULL;
		int error __attribute__ ((unused));

		error = file_modified(file);
	])
])

AC_DEFUN([ZFS_AC_KERNEL_FILE_MODIFIED], [
	AC_MSG_CHECKING([whether file_modified() is available])
	ZFS_LINUX_TEST_RESULT([file_modified], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_FILE_MODIFIED, 1,
		    [file_modified() is available])
	], [
		AC_MSG_RESULT(no)
	])
])
