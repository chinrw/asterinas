// SPDX-License-Identifier: MPL-2.0

#define _GNU_SOURCE

#include <signal.h>
#include <stdint.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/wait.h>

#include "../../common/test.h"

#define TEST_CHILD_RECEIVE_FAULT_SIGNAL(func, sig)                        \
	pid = TEST_SUCC(fork());                                          \
	if (pid == 0) {                                                   \
		func();                                                   \
		exit(EXIT_FAILURE);                                       \
	}                                                                 \
                                                                          \
	TEST_RES(waitpid(pid, &status, 0), _ret == pid &&                 \
						   WIFSIGNALED(status) && \
						   WTERMSIG(status) == (sig));

// This generates #OF. The kernel should respond with a SIGSEGV.
static void generate_of(void)
{
	asm volatile("int $4");
}

FN_TEST(of_exception_to_sigsegv)
{
	pid_t pid;
	int status;

	TEST_CHILD_RECEIVE_FAULT_SIGNAL(generate_of, SIGSEGV);
}
END_TEST()

// This generates #SS. The kernel should respond with a SIGBUS.
static void generate_ss(void)
{
	asm volatile("movabs $0x8000000000000000, %%rax\n\t"
		     "mov %%rax, %%rsp\n\t"
		     "push %%rax\n\t"
		     :
		     :
		     : "rax", "memory");
}

FN_TEST(ss_exception_to_sigsegv)
{
	pid_t pid;
	int status;

	TEST_CHILD_RECEIVE_FAULT_SIGNAL(generate_ss, SIGBUS);
}
END_TEST()

static void try_generate_br_via_bound(void)
{
	// bound %eax, (%eax)
	asm volatile(".byte 0x62, 0x00");
}

static void try_generate_br_via_int5(void)
{
	asm volatile("int $5");
}

static void try_generate_br_via_mpx(void)
{
	// bndcl (%rax), %bnd0
	asm volatile(".byte 0xf3, 0x0f, 0x1a, 0x00");
}

FN_TEST(br_exception_cannot_be_generated)
{
	pid_t pid;
	int status;

	// The `bound` instruction is not a valid instruction in 64-bit mode.
	// So it generates SIGILL.
	TEST_CHILD_RECEIVE_FAULT_SIGNAL(try_generate_br_via_bound, SIGILL);

	// The `int` instruction cannot trigger #BR: the vector-5 gate has DPL 0,
	// so it is callable only from Ring 0.
	TEST_CHILD_RECEIVE_FAULT_SIGNAL(try_generate_br_via_int5, SIGSEGV);

	pid = TEST_SUCC(fork());
	if (pid == 0) {
		try_generate_br_via_mpx();
		exit(EXIT_SUCCESS);
	}

	// "When Intel MPX is not enabled or not present, all Intel MPX
	// instructions behave as NOP."
	TEST_RES(waitpid(pid, &status, 0),
		 _ret == pid && WIFEXITED(status) &&
			 WEXITSTATUS(status) == EXIT_SUCCESS);
}
END_TEST()

#define NONCANONICAL_RIP ((uintptr_t)0xdead000000000000ULL)

static void verify_noncanonical_rip_sigsegv(int sig, siginfo_t *info,
					    void *uctx)
{
	ucontext_t *uc = (ucontext_t *)uctx;
	int ok = sig == SIGSEGV && info != NULL && uc != NULL &&
		 info->si_code == SI_KERNEL && info->si_addr == NULL &&
		 (uintptr_t)uc->uc_mcontext.gregs[REG_RIP] == NONCANONICAL_RIP;

	_exit(ok ? EXIT_SUCCESS : EXIT_FAILURE);
}

static void set_noncanonical_rip_on_sigreturn(int sig, siginfo_t *info,
					      void *uctx)
{
	(void)sig;
	(void)info;

	ucontext_t *uc = (ucontext_t *)uctx;
	uc->uc_mcontext.gregs[REG_RIP] = (greg_t)NONCANONICAL_RIP;
}

static void trigger_noncanonical_rip_via_sigreturn(void)
{
	struct sigaction sa_segv = { 0 };
	sa_segv.sa_sigaction = verify_noncanonical_rip_sigsegv;
	sa_segv.sa_flags = SA_SIGINFO;
	CHECK(sigaction(SIGSEGV, &sa_segv, NULL));

	struct sigaction sa_usr1 = { 0 };
	sa_usr1.sa_sigaction = set_noncanonical_rip_on_sigreturn;
	sa_usr1.sa_flags = SA_SIGINFO;
	CHECK(sigaction(SIGUSR1, &sa_usr1, NULL));

	CHECK(raise(SIGUSR1));
	_exit(EXIT_FAILURE);
}

static void trigger_noncanonical_rip_via_sigaction(void)
{
	struct sigaction sa_segv = { 0 };
	sa_segv.sa_sigaction = verify_noncanonical_rip_sigsegv;
	sa_segv.sa_flags = SA_SIGINFO;
	CHECK(sigaction(SIGSEGV, &sa_segv, NULL));

	struct sigaction sa_usr1 = { 0 };
	sa_usr1.sa_handler = (void (*)(int))NONCANONICAL_RIP;
	CHECK(sigaction(SIGUSR1, &sa_usr1, NULL));

	CHECK(raise(SIGUSR1));
	_exit(EXIT_FAILURE);
}

FN_TEST(noncanonical_rip_to_sigsegv)
{
	pid_t pid;
	int status;

	pid = TEST_SUCC(fork());
	if (pid == 0) {
		trigger_noncanonical_rip_via_sigreturn();
	}
	TEST_RES(waitpid(pid, &status, 0),
		 _ret == pid && WIFEXITED(status) &&
			 WEXITSTATUS(status) == EXIT_SUCCESS);

	pid = TEST_SUCC(fork());
	if (pid == 0) {
		trigger_noncanonical_rip_via_sigaction();
	}
	TEST_RES(waitpid(pid, &status, 0),
		 _ret == pid && WIFEXITED(status) &&
			 WEXITSTATUS(status) == EXIT_SUCCESS);
}
END_TEST()
