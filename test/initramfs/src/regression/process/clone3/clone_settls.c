// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <asm/prctl.h>
#include <linux/sched.h>
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../common/test.h"

static char child_stack[16384];

// Runs with a synthetic `%fs` base (`&tls[0]`), not a glibc TCB: disable stack
// protector (`%fs:0x28`) and issue raw `syscall` to avoid PLT/TLS/`errno` use.
static __attribute__((no_stack_protector)) int check_fs_base(void *tls)
{
	unsigned long base = 0;
	long ret = SYS_arch_prctl;

	asm volatile("syscall"
		     : "+a"(ret)
		     : "D"((long)ARCH_GET_FS), "S"(&base)
		     : "rcx", "r11", "memory");
	if (ret < 0)
		return EXIT_FAILURE;
	return base == (unsigned long)tls ? EXIT_SUCCESS : EXIT_FAILURE;
}

static pid_t clone_settls(int flags, void *tls, pid_t *parent_tid)
{
	return clone(check_fs_base, child_stack + sizeof(child_stack),
		     flags | CLONE_SETTLS | CLONE_PARENT_SETTID, tls,
		     parent_tid, tls, NULL);
}

static pid_t sys_clone3(struct clone_args *args)
{
	return syscall(SYS_clone3, args, sizeof(*args));
}

FN_TEST(clone_sets_child_fs_base)
{
	static char tls[4096];
	pid_t tid = -1;
	pid_t pid = TEST_SUCC(clone_settls(SIGCHLD, tls, &tid));
	int status;

	TEST_RES(tid, tid == pid);
	TEST_RES(waitpid(pid, &status, 0),
		 _ret == pid && WIFEXITED(status) &&
			 WEXITSTATUS(status) == EXIT_SUCCESS);
}
END_TEST()

FN_TEST(clone_rejects_invalid_fs_base)
{
	const int thread_flags = CLONE_THREAD | CLONE_VM | CLONE_SIGHAND;
	void *kernel_base = (void *)0xffff800000000000UL;
	void *noncanonical = (void *)(1UL << 56);
	struct clone_args args = {
		.flags = CLONE_SETTLS,
		.exit_signal = SIGCHLD,
		.tls = (unsigned long)kernel_base,
	};
	pid_t tid = -1;
	int status;

#ifdef __asterinas__
	// Asterinas reserves the last page below 2^47. Linux with five-level
	// paging can accept both addresses as user FS bases.
	TEST_ERRNO(clone_settls(SIGCHLD, (void *)0x7ffffffff000UL, &tid),
		   EPERM);
	TEST_ERRNO(clone_settls(SIGCHLD, (void *)0x800000000000UL, &tid),
		   EPERM);
#endif
	TEST_ERRNO(clone_settls(SIGCHLD, kernel_base, &tid), EPERM);
	TEST_ERRNO(clone_settls(thread_flags, noncanonical, &tid), EPERM);
	TEST_ERRNO(sys_clone3(&args), EPERM);
	// Invalid flag combinations take precedence over `CLONE_SETTLS`.
	TEST_ERRNO(clone_settls(thread_flags | CLONE_NEWPID, noncanonical,
				&tid),
		   EINVAL);
	TEST_RES(tid, tid == -1);
	TEST_ERRNO(waitpid(-1, NULL, WNOHANG), ECHILD);

	// Without `CLONE_SETTLS`, an invalid `tls` value is ignored.
	pid_t pid = TEST_SUCC(syscall(SYS_clone, (unsigned long)SIGCHLD, 0UL,
				      0UL, 0UL, (unsigned long)noncanonical));
	if (pid == 0)
		_exit(EXIT_SUCCESS);
	TEST_RES(waitpid(pid, &status, 0),
		 _ret == pid && WIFEXITED(status) &&
			 WEXITSTATUS(status) == EXIT_SUCCESS);
}
END_TEST()
