// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../../common/test.h"

#define BASE_DIR "/tmp/rename_recreated_dir"
#define SUB_DIR BASE_DIR "/sub"

static void cleanup_dirs(void)
{
	CHECK_WITH(unlink(SUB_DIR "/a"), _ret == 0 || errno == ENOENT);
	CHECK_WITH(unlink(SUB_DIR "/b"), _ret == 0 || errno == ENOENT);
	CHECK_WITH(rmdir(SUB_DIR), _ret == 0 || errno == ENOENT);
	CHECK_WITH(rmdir(BASE_DIR), _ret == 0 || errno == ENOENT);
}

FN_TEST(rename_between_unlinked_and_recreated_dir)
{
	cleanup_dirs();

	TEST_SUCC(mkdir(BASE_DIR, 0755));
	TEST_SUCC(mkdir(SUB_DIR, 0755));

	int old_dir_fd = TEST_SUCC(open(SUB_DIR, O_RDONLY | O_DIRECTORY));

	// Remove the directory and recreate a new directory at the same path
	// while keeping the old directory file descriptor open.
	TEST_SUCC(rmdir(SUB_DIR));
	TEST_SUCC(mkdir(SUB_DIR, 0755));

	int new_dir_fd = TEST_SUCC(open(SUB_DIR, O_RDONLY | O_DIRECTORY));

	int file_fd = TEST_SUCC(
		openat(new_dir_fd, "a", O_CREAT | O_EXCL | O_WRONLY, 0644));
	TEST_SUCC(close(file_fd));

	// Exchanging an existing file in the recreated directory with a missing
	// target in the unlinked directory should fail with ENOENT and leave
	// the source file intact.
	TEST_ERRNO(syscall(SYS_renameat2, new_dir_fd, "a", old_dir_fd,
			   "missing", RENAME_EXCHANGE),
		   ENOENT);
	TEST_SUCC(faccessat(new_dir_fd, "a", F_OK, 0));

	// Verify the recreated directory remains usable afterwards.
	TEST_SUCC(syscall(SYS_renameat2, new_dir_fd, "a", new_dir_fd, "b", 0));
	TEST_SUCC(faccessat(new_dir_fd, "b", F_OK, 0));

	TEST_SUCC(close(old_dir_fd));
	TEST_SUCC(close(new_dir_fd));
	cleanup_dirs();
}
END_TEST()
