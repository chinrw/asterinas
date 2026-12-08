// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FILENAME "/tmp/exec_test.stat"

static void check_proc_stat(const char *path, long expected_id)
{
	int id;
	char comm[32];
	FILE *file = fopen(path, "r");

	if (!file)
		err(EXIT_FAILURE, "open %s", path);
	if (fscanf(file, "%d %31s", &id, comm) != 2)
		errx(EXIT_FAILURE, "invalid format in %s", path);
	if (id != expected_id || strcmp(comm, "(execve_mt_child)") != 0)
		errx(EXIT_FAILURE,
		     "%s: got %d %s, expected %ld (execve_mt_child)", path, id,
		     comm, expected_id);
	if (fclose(file) != 0)
		err(EXIT_FAILURE, "close %s", path);
}

static void check_fd_absent(const char *path)
{
	errno = 0;
	int ret = access(path, F_OK);
	if (ret != -1 || errno != ENOENT)
		errx(EXIT_FAILURE,
		     "access %s: got ret=%d errno=%s, expected ENOENT", path,
		     ret, strerror(errno));
}

int main(void)
{
	int pid, exit_code, pipefd;
	FILE *file = fopen(FILENAME, "r");

	if (!file)
		err(EXIT_FAILURE, "open %s", FILENAME);
	if (fscanf(file, "%d %d %d", &pid, &exit_code, &pipefd) != 3)
		errx(EXIT_FAILURE, "invalid contents of %s", FILENAME);
	if (fclose(file) != 0)
		err(EXIT_FAILURE, "close %s", FILENAME);
	if (unlink(FILENAME) != 0)
		err(EXIT_FAILURE, "unlink %s", FILENAME);

	pid_t cur_pid = getpid();
	if (cur_pid != pid)
		errx(EXIT_FAILURE, "getpid: got %d, expected %d", cur_pid, pid);
	long cur_tid = syscall(SYS_gettid);
	if (cur_tid != pid)
		errx(EXIT_FAILURE, "gettid: got %ld, expected %d", cur_tid,
		     pid);

	if (pipefd != 0) {
		check_fd_absent("/proc/self/fd/100");
		check_fd_absent("/proc/thread-self/fd/100");
		errno = 0;
		int ret = close(pipefd);
		if (ret != -1 || errno != EBADF)
			errx(EXIT_FAILURE,
			     "close fd %d: got ret=%d errno=%s, expected EBADF",
			     pipefd, ret, strerror(errno));
	}

	check_proc_stat("/proc/self/stat", getpid());
	check_proc_stat("/proc/thread-self/stat", syscall(SYS_gettid));

	return exit_code;
}
