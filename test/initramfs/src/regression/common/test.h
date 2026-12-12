/* SPDX-License-Identifier: MPL-2.0 */

#ifndef ASTER_REGRESSION_TEST_H
#define ASTER_REGRESSION_TEST_H

#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "assertions.h"

/*
 * Cases share a worker until one terminates it. A new worker repeats setup
 * and starts at the following case with a fresh copy of the original globals.
 * Join case-local threads and reap children before returning. Children
 * shared by the whole fixture can be reaped in teardown.
 */
struct aster_test_callback {
	const char *name;
	void (*run)(void);
};

struct aster_test_case {
	struct aster_test_callback callback;
	struct aster_test_case *next;
	int index;
};

static struct aster_test_case *aster_test_head;
static int aster_test_count;
static const struct aster_test_callback aster_test_setup, aster_test_teardown;

/* Run at the first user priority, before case registration (200 and up)
 * and before ordinary constructors can write to either stream. */
static void __attribute__((constructor(101))) aster_test_init_stdio(void)
{
	setbuf(stdout, NULL);
	setbuf(stderr, NULL);
}

static inline __attribute__((unused)) void
aster_test_register(struct aster_test_case *entry)
{
	static struct aster_test_case **tail = &aster_test_head;
	entry->index = aster_test_count++;
	*tail = entry;
	tail = &entry->next;
}

/* Run cases in declaration order. A normal return passes the case. */
#define ASTER_TEST_CONSTRUCTOR __attribute__((constructor(__COUNTER__ + 200)))
#define FN_TEST(name)                                                       \
	static void aster_test_body_##name(void);                           \
	static void ASTER_TEST_CONSTRUCTOR aster_test_register_##name(void) \
	{                                                                   \
		static struct aster_test_case entry = {                     \
			.callback = { #name, aster_test_body_##name }       \
		};                                                          \
		aster_test_register(&entry);                                \
	}                                                                   \
	static void aster_test_body_##name(void)

/* A second definition of either initialized slot is a compile-time error. */
#define ASTER_TEST_HOOK(slot, name)                                       \
	static void slot##_##name(void);                                  \
	static const struct aster_test_callback slot = { #name,           \
							 slot##_##name }; \
	static void slot##_##name(void)

/* Prepare the fixture once per worker, including after a restart. */
#define FN_BEFORE_ALL(name) ASTER_TEST_HOOK(aster_test_setup, name)

/* Release the fixture only if this worker reaches the end of the list. */
#define FN_AFTER_ALL(name) ASTER_TEST_HOOK(aster_test_teardown, name)

enum aster_test_stage {
	ASTER_TEST_SETUP = -1,
	ASTER_TEST_TEARDOWN = -2,
	ASTER_TEST_DONE = -3,
	ASTER_TEST_SKIP_REMAINING = -4,
};

enum aster_test_result {
	ASTER_TEST_NOT_RUN,
	ASTER_TEST_PASSED,
	ASTER_TEST_FAILED,
	ASTER_TEST_SKIPPED,
};

/*
 * Only these fields survive a worker's death. A nonnegative cursor names the
 * active case. Its result is committed separately after it returns or skips.
 */
struct aster_test_progress {
	atomic_int cursor;
	atomic_int owner_pid; /* Zero invalidates this attempt. */
	atomic_int results[];
};

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "progress must survive worker death");

static struct aster_test_progress *aster_test_progress;
static pid_t aster_test_worker_pid;
static jmp_buf aster_test_skip_point;

/* A waiting helper must not outlive the parent that can release it. */
static inline void die_with_parent(pid_t parent)
{
	ASSERT_SUCC(prctl(PR_SET_PDEATHSIG, SIGKILL));
	/* The parent may have exited before prctl armed the signal. */
	if (getppid() != parent)
		_exit(EXIT_FAILURE);
}

static inline void die_with_worker(void)
{
	die_with_parent(aster_test_worker_pid);
}

static void aster_test_check_owner(const char *file, int line)
{
	if (syscall(SYS_gettid) == aster_test_worker_pid) {
		/* A child returned into the runner or tried to skip. */
		if (aster_test_progress->owner_pid != aster_test_worker_pid)
			_exit(EXIT_FAILURE);
		return;
	}

	/* Invalidate only the worker that forked this child. The supervisor
	 * may already have started a replacement. */
	if (aster_test_progress) {
		int expected_pid = aster_test_worker_pid;
		atomic_compare_exchange_strong(&aster_test_progress->owner_pid,
					       &expected_pid, 0);
	}
	fprintf(stderr,
		"%s:%d: %s: only the worker's main thread may return or skip\n",
		file, line, aster_test_current_name);
	abort();
}

static inline __attribute__((unused)) void
aster_test_check_skip(bool all, const char *file, int line)
{
	aster_test_check_owner(file, line);
	int cursor = aster_test_progress->cursor;
	if (all ? cursor != ASTER_TEST_SETUP : cursor < 0)
		aster_test_fail(file, line, "skip in the wrong phase", cursor,
				errno);
}

static _Noreturn inline __attribute__((unused)) void
aster_test_skip(bool all, const char *file, int line)
{
	/* The condition or a format argument may have forked since the
	 * call-site check. A child must not publish its parent's result. */
	aster_test_check_owner(file, line);
	if (all) {
		aster_test_progress->cursor = ASTER_TEST_SKIP_REMAINING;
		_exit(EXIT_SUCCESS);
	}
	longjmp(aster_test_skip_point, 1);
}

#define ASTER_TEST_SKIP_IF(all, cond, ...)                        \
	do {                                                      \
		aster_test_check_skip(all, __FILE__, __LINE__);   \
		if (cond) {                                       \
			__VA_OPT__(fprintf(stderr, __VA_ARGS__);  \
				   fputc('\n', stderr);)          \
			aster_test_skip(all, __FILE__, __LINE__); \
		}                                                 \
	} while (0)

/* Skip just this case from its main thread, including inside a helper. */
#define SKIP_TEST_IF(cond)                                    \
	ASTER_TEST_SKIP_IF(false, (cond), "%s: skipping: %s", \
			   aster_test_current_name, #cond)

/* From setup, skip the remaining cases and teardown with an optional reason. */
#define SKIP_ALL(...) ASTER_TEST_SKIP_IF(true, true, __VA_ARGS__)

/* Skip the group if the setup condition holds. */
#define SKIP_ALL_IF(cond)                                    \
	ASTER_TEST_SKIP_IF(true, (cond), "%s: skipping: %s", \
			   aster_test_current_name, #cond)

static void aster_test_invoke(const struct aster_test_callback *callback)
{
	if (callback->run) {
		aster_test_current_name = callback->name;
		callback->run();
		aster_test_check_owner(__FILE__, __LINE__);
	}
}

static enum aster_test_result
aster_test_run_case(const struct aster_test_callback *callback)
{
	if (setjmp(aster_test_skip_point))
		return ASTER_TEST_SKIPPED;
	aster_test_invoke(callback);
	return ASTER_TEST_PASSED;
}

static _Noreturn void aster_test_run_worker(struct aster_test_case *first)
{
	aster_test_worker_pid = getpid();
	aster_test_progress->owner_pid = aster_test_worker_pid;
	aster_test_invoke(&aster_test_setup);
	for (struct aster_test_case *test = first; test; test = test->next) {
		aster_test_progress->cursor = test->index;
		enum aster_test_result result =
			aster_test_run_case(&test->callback);
		aster_test_progress->results[test->index] = result;
	}
	aster_test_progress->cursor = ASTER_TEST_TEARDOWN;
	aster_test_invoke(&aster_test_teardown);
	aster_test_progress->cursor = ASTER_TEST_DONE;
	_exit(EXIT_SUCCESS);
}

static int aster_test_wait(pid_t pid, int *status)
{
	for (;;) {
		if (waitpid(pid, status, 0) < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (WIFEXITED(*status) || WIFSIGNALED(*status))
			return 0;
	}
}

/* Save the outcome of fork and wait before restoring external state.
 * In particular, a failed fork must not turn into waitpid(-1, ...). */
static inline bool wait_for_child_success(pid_t pid)
{
	int status;
	return pid > 0 && aster_test_wait(pid, &status) == 0 &&
	       WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS;
}

static struct aster_test_case *aster_test_recover(struct aster_test_case *first,
						  int cursor, int status)
{
	const char *name;
	struct aster_test_case *next = NULL;

	if (cursor >= first->index && cursor < aster_test_count) {
		while (first->index < cursor)
			first = first->next;
		name = first->callback.name;
		next = first->next;
		if (aster_test_progress->results[cursor] == ASTER_TEST_NOT_RUN)
			aster_test_progress->results[cursor] =
				ASTER_TEST_FAILED;
		else
			fprintf(stderr,
				"%s: worker died after committing result\n",
				name);
	} else if (cursor == ASTER_TEST_SETUP ||
		   cursor == ASTER_TEST_SKIP_REMAINING) {
		name = aster_test_setup.name ? aster_test_setup.name : "setup";
	} else if (cursor == ASTER_TEST_TEARDOWN || cursor == ASTER_TEST_DONE) {
		name = aster_test_teardown.name ? aster_test_teardown.name :
						  "teardown";
	} else {
		fprintf(stderr, "invalid test cursor: %d\n", cursor);
		return NULL;
	}

	if (WIFSIGNALED(status))
		fprintf(stderr, "%s: worker terminated by signal %d\n", name,
			WTERMSIG(status));
	else
		fprintf(stderr,
			"%s: worker exited unexpectedly with status %d\n", name,
			WEXITSTATUS(status));
	return next;
}

static void aster_test_summary(void)
{
	static const char *const names[] = {
		[ASTER_TEST_NOT_RUN] = "not run",
		[ASTER_TEST_PASSED] = "passed",
		[ASTER_TEST_FAILED] = "failed",
		[ASTER_TEST_SKIPPED] = "skipped",
	};
	int counts[sizeof(names) / sizeof(names[0])] = { 0 };

	for (struct aster_test_case *test = aster_test_head; test;
	     test = test->next) {
		int result = aster_test_progress->results[test->index];
		counts[result]++;
		fprintf(stderr, "%s: %s\n", test->callback.name, names[result]);
	}
	fprintf(stderr,
		"summary: %d passed, %d failed, %d skipped, %d not run\n",
		counts[ASTER_TEST_PASSED], counts[ASTER_TEST_FAILED],
		counts[ASTER_TEST_SKIPPED], counts[ASTER_TEST_NOT_RUN]);
}

static int aster_test_init_progress(void)
{
	size_t size = sizeof(*aster_test_progress) +
		      aster_test_count * sizeof(atomic_int);
	aster_test_progress = mmap(NULL, size, PROT_READ | PROT_WRITE,
				   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (aster_test_progress == MAP_FAILED) {
		perror("mmap test progress");
		return -1;
	}
	atomic_init(&aster_test_progress->cursor, ASTER_TEST_SETUP);
	atomic_init(&aster_test_progress->owner_pid, 0);
	for (int i = 0; i < aster_test_count; i++)
		atomic_init(&aster_test_progress->results[i],
			    ASTER_TEST_NOT_RUN);
	return 0;
}

int main(void)
{
	if (!aster_test_head) {
		fputs("no test cases registered\n", stderr);
		aster_test_summary();
		return EXIT_SUCCESS;
	}

	/* Inheriting SIG_IGN would let the kernel reap workers before waitpid. */
	if (signal(SIGCHLD, SIG_DFL) == SIG_ERR) {
		perror("reset SIGCHLD");
		return EXIT_FAILURE;
	}
	if (aster_test_init_progress() < 0)
		return EXIT_FAILURE;

	bool failed = false;
	struct aster_test_case *first = aster_test_head;
	while (first) {
		pid_t worker = fork();
		if (worker < 0) {
			perror("fork test worker");
			failed = true;
			break;
		}
		if (worker == 0)
			aster_test_run_worker(first);

		int status;
		if (aster_test_wait(worker, &status) < 0) {
			perror("waitpid test worker");
			return EXIT_FAILURE; /* The worker may still be writing. */
		}

		int cursor = aster_test_progress->cursor;
		bool skip_remaining = cursor == ASTER_TEST_SKIP_REMAINING;
		if (skip_remaining) {
			for (struct aster_test_case *test = first; test;
			     test = test->next)
				aster_test_progress->results[test->index] =
					ASTER_TEST_SKIPPED;
		}
		if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_SUCCESS &&
		    aster_test_progress->owner_pid == worker &&
		    (cursor == ASTER_TEST_DONE || skip_remaining))
			break;

		failed = true;
		first = aster_test_recover(first, cursor, status);
		aster_test_progress->cursor = ASTER_TEST_SETUP;
	}

	aster_test_summary();
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}

#endif /* ASTER_REGRESSION_TEST_H */
