dnl # SPDX-License-Identifier: CDDL-1.0
dnl #
dnl # 5.6 API Change
dnl # The proc_ops structure was introduced to replace the use of
dnl # of the file_operations structure when registering proc handlers.
dnl #
dnl # 7.5 API Change
dnl # procfs opens, reads, seeks and releases the seq_file of an
dnl # entry itself, and copies what is written into a kernel buffer.
dnl # An entry sets proc_seq_ops and proc_write_buf.  proc_read and
dnl # proc_write are gone, so the check for the structure must not
dnl # name them.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_PROC_OPERATIONS], [
	ZFS_LINUX_TEST_SRC([proc_ops_struct], [
		#include <linux/proc_fs.h>

		static int test_open(struct inode *ip, struct file *fp) { return 0; }
		static loff_t test_lseek(struct file *fp, loff_t off, int flag)
		    { return 0; }
		static int test_release(struct inode *ip, struct file *fp)
		    { return 0; }

		const struct proc_ops test_ops __attribute__ ((unused)) = {
			.proc_open      = test_open,
			.proc_lseek     = test_lseek,
			.proc_release   = test_release,
		};
	], [
		struct proc_dir_entry *entry __attribute__ ((unused)) =
		    proc_create_data("test", 0444, NULL, &test_ops, NULL);
	])

	ZFS_LINUX_TEST_SRC([proc_ops_seq_ops], [
		#include <linux/proc_fs.h>
		#include <linux/seq_file.h>

		static ssize_t test_write(struct file *fp, char *ptr,
		    size_t size, loff_t *offp) { return 0; }

		static const struct seq_operations test_seq_ops;
		static const struct proc_ops
		    test_ops __attribute__ ((unused)) = {
			.proc_seq_ops	= &test_seq_ops,
			.proc_state_size = sizeof (int),
			.proc_write_buf	= test_write,
		};
	], [])
])

AC_DEFUN([ZFS_AC_KERNEL_PROC_OPERATIONS], [
	AC_MSG_CHECKING([whether proc_ops structure exists])
	ZFS_LINUX_TEST_RESULT([proc_ops_struct], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_PROC_OPS_STRUCT, 1, [proc_ops structure exists])
	], [
		AC_MSG_RESULT(no)
	])

	AC_MSG_CHECKING([whether proc_ops has proc_seq_ops])
	ZFS_LINUX_TEST_RESULT([proc_ops_seq_ops], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_PROC_OPS_SEQ_OPS, 1,
		    [proc_ops has proc_seq_ops and proc_write_buf])
	], [
		AC_MSG_RESULT(no)
	])
])
