// SPDX-License-Identifier: MPL-2.0

#include "../common/test.h"

#include <unistd.h>
#include <pty.h>
#include <sys/wait.h>

static pid_t sid, child;
static int master, slave;

typedef void (*role_fn)(void);

enum session_ctty {
	SESSION_WITHOUT_CTTY,
	SESSION_WITH_CTTY,
};

// Keep both process groups alive and serialized:
//   child:  `setpgrp()` -> `child_ready` -> wait `leader_done` -> `nonleader()`
//   leader: wait `child_ready` -> `leader()` -> `leader_done` -> `waitpid()`
static void run_roles(role_fn leader, role_fn nonleader)
{
	int child_ready[2], leader_done[2], status;
	char byte = 0;

	if (!nonleader) {
		if (leader)
			leader();
		return;
	}

	CHECK(pipe(child_ready));
	CHECK(pipe(leader_done));

	if ((child = CHECK(fork())) == 0) {
		CHECK(close(child_ready[0]));
		CHECK(close(leader_done[1]));
		child = getpid();

		// TODO: Linux allows to specify PIDs (instead of PGIDs) as
		// parameters to `TIOCSPGRP`. We may want to support this as
		// well. For more details, see:
		// <https://elixir.bootlin.com/linux/v6.14.5/source/drivers/tty/tty_jobctrl.c#L434-L453>.
		CHECK(setpgrp());

		CHECK_WITH(write(child_ready[1], &byte, 1), _ret == 1);
		CHECK(close(child_ready[1]));
		CHECK_WITH(read(leader_done[0], &byte, 1), _ret == 1);
		CHECK(close(leader_done[0]));

		nonleader();
		_exit(EXIT_SUCCESS);
	}

	CHECK(close(child_ready[1]));
	CHECK(close(leader_done[0]));
	CHECK_WITH(read(child_ready[0], &byte, 1), _ret == 1);
	CHECK(close(child_ready[0]));

	if (leader)
		leader();

	CHECK_WITH(write(leader_done[1], &byte, 1), _ret == 1);
	CHECK(close(leader_done[1]));
	CHECK_WITH(waitpid(child, &status, 0),
		   _ret == child && WIFEXITED(status) &&
			   WEXITSTATUS(status) == 0);
}

// Fork before `setsid()` so `setsid()` does not fail with `EPERM` when the
// test starts as a process-group leader, and so the isolated session child
// exits without returning to the `FN_TEST` runner.
static int run_session(enum session_ctty ctty, role_fn leader,
		       role_fn nonleader)
{
	int status;
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid != 0) {
		if (waitpid(pid, &status, 0) != pid)
			return -1;
		return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
	}

	CHECK(openpty(&master, &slave, NULL, NULL, NULL));
	sid = CHECK(setsid());

	signal(SIGHUP, SIG_IGN);
	signal(SIGTTIN, SIG_IGN);

	// TODO: We should forbid some TTY operations (e.g., `TIOCSPGRP`) if
	// the `SIGTTOU` signal is not blocked or ignored and the current
	// process is not in the foreground process group. However, this is
	// not currently implemented in Asterinas yet.
	signal(SIGTTOU, SIG_IGN);

	// TODO: Acquire the controlling terminal before forking the child
	// because the Linux kernel keeps track of the controlling terminal of
	// each process in `current->signal->tty`. So without forking after
	// `TIOCSCTTY`, the controlling terminal won't be visible to it. This
	// problem does not exist in Asterinas, but we may want to fix this
	// behavioral difference later.
	if (ctty == SESSION_WITH_CTTY)
		CHECK(ioctl(slave, TIOCSCTTY, 0));

	run_roles(leader, nonleader);
	_exit(EXIT_SUCCESS);
}

static void check_ioctl_id(int fd, unsigned long request, pid_t expected)
{
	pid_t arg = (pid_t)0xdeadbeef;

	CHECK_WITH(ioctl(fd, request, &arg), _ret == 0 && arg == expected);
}

static void check_not_our_tty(void)
{
	pid_t arg;

	// Operate on the controlling session

	CHECK_WITH(ioctl(master, TIOCNOTTY), _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(slave, TIOCNOTTY), _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(STDIN_FILENO, TIOCNOTTY),
		   _ret == -1 && errno == ENOTTY);

	CHECK_WITH(ioctl(master, TIOCGSID, &arg),
		   _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(slave, TIOCGSID, &arg), _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(STDIN_FILENO, TIOCGSID, &arg),
		   _ret == -1 && errno == ENOTTY);

	// Operate on the foreground process group

	check_ioctl_id(master, TIOCGPGRP, 0);
	CHECK_WITH(ioctl(slave, TIOCGPGRP, &arg),
		   _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(STDIN_FILENO, TIOCGPGRP, &arg),
		   _ret == -1 && errno == ENOTTY);

	arg = 0;
	CHECK_WITH(ioctl(master, TIOCSPGRP, &arg),
		   _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(slave, TIOCSPGRP, &arg),
		   _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(STDIN_FILENO, TIOCSPGRP, &arg),
		   _ret == -1 && errno == ENOTTY);
}

FN_TEST(not_our_tty)
{
	TEST_RES(run_session(SESSION_WITHOUT_CTTY, check_not_our_tty,
			     check_not_our_tty),
		 _ret == 0);
}
END_TEST()

static void check_nonleader_set_tty(void)
{
	// Only session leaders can use `TIOCSCTTY`, but we're not the leader
	CHECK_WITH(ioctl(master, TIOCSCTTY, 0), _ret == -1 && errno == EPERM);
	CHECK_WITH(ioctl(slave, TIOCSCTTY, 0), _ret == -1 && errno == EPERM);
	CHECK_WITH(ioctl(STDIN_FILENO, TIOCSCTTY, 0),
		   _ret == -1 && errno == EPERM);
}

FN_TEST(nonleader_set_tty)
{
	TEST_RES(run_session(SESSION_WITHOUT_CTTY, NULL,
			     check_nonleader_set_tty),
		 _ret == 0);
}
END_TEST()

static void check_leader_set_unset_tty(void)
{
	pid_t arg;

	// We can use `TIOCSCTTY` on the master PTY
	CHECK(ioctl(master, TIOCSCTTY, 0));
	check_ioctl_id(master, TIOCGSID, sid);
	check_ioctl_id(slave, TIOCGSID, sid);

	// `TIOCSCTTY` on the same TTY will succeed
	CHECK(ioctl(master, TIOCSCTTY, 0));
	CHECK(ioctl(slave, TIOCSCTTY, 0));

	// `TIOCSCTTY` on a different TTY will fail
	CHECK_WITH(ioctl(STDIN_FILENO, TIOCSCTTY, 0),
		   _ret == -1 && errno == EPERM);

	// `TIOCNOTTY` to clear the associated TTY
	CHECK_WITH(ioctl(master, TIOCNOTTY), _ret == -1 && errno == ENOTTY);
	CHECK(ioctl(slave, TIOCNOTTY));
	CHECK_WITH(ioctl(master, TIOCGSID, &arg),
		   _ret == -1 && errno == ENOTTY);
	CHECK_WITH(ioctl(slave, TIOCGSID, &arg), _ret == -1 && errno == ENOTTY);

	// We can also use `TIOCSCTTY` on the slave PTY
	CHECK(ioctl(slave, TIOCSCTTY, 0));
	check_ioctl_id(master, TIOCGSID, sid);
	check_ioctl_id(slave, TIOCGSID, sid);
}

FN_TEST(leader_set_unset_tty)
{
	TEST_RES(run_session(SESSION_WITHOUT_CTTY, check_leader_set_unset_tty,
			     NULL),
		 _ret == 0);
}
END_TEST()

static void check_query_foreground(void)
{
	// All processes can use `TIOCGPGRP` on the master PTY
	check_ioctl_id(master, TIOCGPGRP, sid);

	// The slave PTY is our controlling terminal, so `TIOCGPGRP` works
	check_ioctl_id(slave, TIOCGPGRP, sid);
}

FN_TEST(query_foreground)
{
	TEST_RES(run_session(SESSION_WITH_CTTY, check_query_foreground,
			     check_query_foreground),
		 _ret == 0);
}
END_TEST()

static void set_and_check_foreground(int set_fd, int get_fd, pid_t pgid)
{
	pid_t arg = pgid;

	CHECK(ioctl(set_fd, TIOCSPGRP, &arg));
	check_ioctl_id(get_fd, TIOCGPGRP, pgid);
}

static void check_set_foreground(void)
{
	// All processes can use `TIOCSPGRP` on the master PTY
	// The slave PTY is our controlling terminal, so `TIOCSPGRP` works

	set_and_check_foreground(master, slave, child);
	set_and_check_foreground(master, slave, sid);
	set_and_check_foreground(slave, master, child);
	set_and_check_foreground(slave, master, sid);
}

FN_TEST(set_foreground)
{
	TEST_RES(run_session(SESSION_WITH_CTTY, check_set_foreground,
			     check_set_foreground),
		 _ret == 0);
}
END_TEST()
