dnl # SPDX-License-Identifier: CDDL-1.0
AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_PAGE_FLAG_ERROR], [
	ZFS_LINUX_TEST_SRC([mm_page_flag_error], [
		#include <linux/page-flags.h>

		static enum pageflags
		    test_flag __attribute__((unused)) = PG_error;
	])
])
AC_DEFUN([ZFS_AC_KERNEL_MM_PAGE_FLAG_ERROR], [
	AC_MSG_CHECKING([whether PG_error flag is available])
	ZFS_LINUX_TEST_RESULT([mm_page_flag_error], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_MM_PAGE_FLAG_ERROR, 1, [PG_error flag is available])
	],[
		AC_MSG_RESULT(no)
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_PAGE_FLAG_PRIVATE], [
	ZFS_LINUX_TEST_SRC([mm_page_flag_private], [
		#include <linux/page-flags.h>

		static enum pageflags
		    test_flag __attribute__((unused)) = PG_private;
	])
])
AC_DEFUN([ZFS_AC_KERNEL_MM_PAGE_FLAG_PRIVATE], [
	AC_MSG_CHECKING([whether PG_private flag is available])
	ZFS_LINUX_TEST_RESULT([mm_page_flag_private], [
		AC_MSG_RESULT(yes)
		AC_DEFINE(HAVE_MM_PAGE_FLAG_PRIVATE, 1, [PG_private flag is available])
	],[
		AC_MSG_RESULT(no)
	])
])

dnl #
dnl # Linux 6.18+ uses a struct typedef (memdesc_flags_t) instead of an
dnl # 'unsigned long' for the 'flags' field in 'struct page'.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_PAGE_FLAGS_STRUCT], [
	ZFS_LINUX_TEST_SRC([mm_page_flags_struct], [
		#include <linux/mm.h>

		static const struct page p __attribute__ ((unused)) = {
			.flags = { .f = 0 }
		};
	],[])
])

AC_DEFUN([ZFS_AC_KERNEL_MM_PAGE_FLAGS_STRUCT], [
	AC_MSG_CHECKING([whether 'flags' in 'struct page' is a struct])
	ZFS_LINUX_TEST_RESULT([mm_page_flags_struct], [
		AC_MSG_RESULT([yes])
		AC_DEFINE(HAVE_MM_PAGE_FLAGS_STRUCT, 1,
			['flags' in 'struct page' is a struct])
	],[
		AC_MSG_RESULT([no])
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_PAGE_FLAGS], [
	ZFS_AC_KERNEL_SRC_MM_PAGE_FLAG_ERROR
	ZFS_AC_KERNEL_SRC_MM_PAGE_FLAG_PRIVATE
	ZFS_AC_KERNEL_SRC_MM_PAGE_FLAGS_STRUCT
	ZFS_AC_KERNEL_SRC_MM_PAGE_WRITEBACK
	ZFS_AC_KERNEL_SRC_MM_FIND_LOCK_PAGE
	ZFS_AC_KERNEL_SRC_MM_END_PAGE_WRITEBACK
	ZFS_AC_KERNEL_SRC_MM_CLEAR_PAGE_DIRTY_FOR_IO
])
AC_DEFUN([ZFS_AC_KERNEL_MM_PAGE_FLAGS], [
	ZFS_AC_KERNEL_MM_PAGE_FLAG_ERROR
	ZFS_AC_KERNEL_MM_PAGE_FLAG_PRIVATE
	ZFS_AC_KERNEL_MM_PAGE_FLAGS_STRUCT
	ZFS_AC_KERNEL_MM_PAGE_WRITEBACK
	ZFS_AC_KERNEL_MM_FIND_LOCK_PAGE
	ZFS_AC_KERNEL_MM_END_PAGE_WRITEBACK
	ZFS_AC_KERNEL_MM_CLEAR_PAGE_DIRTY_FOR_IO
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_PAGE_WRITEBACK], [
	ZFS_LINUX_TEST_SRC([mm_page_writeback], [
		#include <linux/page-flags.h>
	],[
		struct page *p = NULL;
		PageWriteback(p);
	])
])
AC_DEFUN([ZFS_AC_KERNEL_MM_PAGE_WRITEBACK], [
	AC_MSG_CHECKING([whether PageWriteback() exists])
	ZFS_LINUX_TEST_RESULT([mm_page_writeback], [
		AC_MSG_RESULT([yes])
		AC_DEFINE(HAVE_MM_PAGE_WRITEBACK, 1, [PageWriteback() exists])
	],[
		AC_MSG_RESULT([no])
	])
])

dnl #
dnl # 7.5 API change
dnl # The struct page wrappers find_lock_page(), end_page_writeback()
dnl # and clear_page_dirty_for_io() are gone.
dnl #
AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_FIND_LOCK_PAGE], [
	ZFS_LINUX_TEST_SRC([mm_find_lock_page], [
		#include <linux/mm.h>
		#include <linux/pagemap.h>
	],[
		struct page *p __attribute__ ((unused)) =
		    find_lock_page(NULL, 0);
	])
])
AC_DEFUN([ZFS_AC_KERNEL_MM_FIND_LOCK_PAGE], [
	AC_MSG_CHECKING([whether find_lock_page() exists])
	ZFS_LINUX_TEST_RESULT([mm_find_lock_page], [
		AC_MSG_RESULT([yes])
		AC_DEFINE(HAVE_MM_FIND_LOCK_PAGE, 1,
		    [find_lock_page() exists])
	],[
		AC_MSG_RESULT([no])
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_END_PAGE_WRITEBACK], [
	ZFS_LINUX_TEST_SRC([mm_end_page_writeback], [
		#include <linux/mm.h>
		#include <linux/pagemap.h>
	],[
		struct page *p = NULL;
		end_page_writeback(p);
	])
])
AC_DEFUN([ZFS_AC_KERNEL_MM_END_PAGE_WRITEBACK], [
	AC_MSG_CHECKING([whether end_page_writeback() exists])
	ZFS_LINUX_TEST_RESULT([mm_end_page_writeback], [
		AC_MSG_RESULT([yes])
		AC_DEFINE(HAVE_MM_END_PAGE_WRITEBACK, 1,
		    [end_page_writeback() exists])
	],[
		AC_MSG_RESULT([no])
	])
])

AC_DEFUN([ZFS_AC_KERNEL_SRC_MM_CLEAR_PAGE_DIRTY_FOR_IO], [
	ZFS_LINUX_TEST_SRC([mm_clear_page_dirty_for_io], [
		#include <linux/mm.h>
		#include <linux/pagemap.h>
	],[
		struct page *p = NULL;
		(void) clear_page_dirty_for_io(p);
	])
])
AC_DEFUN([ZFS_AC_KERNEL_MM_CLEAR_PAGE_DIRTY_FOR_IO], [
	AC_MSG_CHECKING([whether clear_page_dirty_for_io() exists])
	ZFS_LINUX_TEST_RESULT([mm_clear_page_dirty_for_io], [
		AC_MSG_RESULT([yes])
		AC_DEFINE(HAVE_MM_CLEAR_PAGE_DIRTY_FOR_IO, 1,
		    [clear_page_dirty_for_io() exists])
	],[
		AC_MSG_RESULT([no])
	])
])
