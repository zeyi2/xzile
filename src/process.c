/* Asynchronous subprocesses

   Copyright (c) 2026 Zeyi2 <zeyi2@nekoarch.cc>

   This file is part of XZile.

   XZile is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 3, or (at your option)
   any later version.

   XZile is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, see <https://www.gnu.org/licenses/>.  */

/* Processes run on a pseudo-terminal or on pipes. Their output is read
   from the editor's input loop (see term.c), which calls
   process_handle_events when a process descriptor is ready, and
   process_reap when SIGCHLD arrives. */

#include "xzile.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach-o/dyld.h>
#endif

/* Read at most this much output in one go before redisplaying. */
#define MAX_READ_PER_EVENT (256 * 1024)

struct Process {
	Process *next;
	pid_t pid;
	int fd;			/* pty master or pipe; -1 at EOF. */
	bool exited;
	ProcessOutputFn on_output;
	StrBuf *capture;
	size_t capture_limit;
	ProcessExitFn on_exit;
	void *data;
	bool detached;		/* No owner: reap silently. */
	bool background;	/* Not counted by process_any_alive. */
};

static Process *processes;

extern char **environ;

static NORETURN void
exec_child (const char *const *argv, const char *exec_path, const char *dir, const char *const *env)
{
	sigset_t all;
	sigemptyset (&all);
	sigprocmask (SIG_SETMASK, &all, NULL);
	int sigs[] = { SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGWINCH, SIGPIPE,
		       SIGCHLD, SIGHUP, SIGTERM, SIGSEGV, SIGBUS };
	for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		signal (sigs[i], SIG_DFL);

	if (dir != NULL && chdir (dir) != 0) { /* Stay where we are. */ }
	unsetenv ("LINES");
	unsetenv ("COLUMNS");
	for (; env != NULL && *env != NULL; env++) {
		const char *eq = strchr (*env, '=');
		if (eq != NULL) {
			char *name = xstrndup (*env, (size_t) (eq - *env));
			setenv (name, eq + 1, 1);
			free (name);
		}
	}

	/* argv[0] may differ from the program, e.g. "-zsh" for a login shell. */
	const char *file = exec_path != NULL ? exec_path : argv[0];
	execvp (file, (char *const *) argv);
	fprintf (stderr, "%s: %s\n", file, strerror (errno));
	_exit (127);
}

/* The size of a pseudo-terminal, also in pixels for programs that
   show pictures. */
static struct winsize
pty_size (int rows, int cols)
{
	int w, h;
	term_cell_pixels (&w, &h);
	struct winsize ws = { (unsigned short) rows, (unsigned short) cols,
			      (unsigned short) MIN (cols * w, USHRT_MAX), (unsigned short) MIN (rows * h, USHRT_MAX) };
	return ws;
}

Process *
process_start (const char *const *argv, const char *exec_path, const char *dir, bool use_pty,
	       int rows, int cols, const char *const *env,
	       ProcessOutputFn on_output, ProcessExitFn on_exit, void *data)
{
	int master = -1, out_pipe[2] = { -1, -1 };
	char *slave_name = NULL;

	if (use_pty) {
		master = posix_openpt (O_RDWR | O_NOCTTY);
		if (master < 0 || grantpt (master) != 0 || unlockpt (master) != 0 ||
		    ptsname (master) == NULL) {
			if (master >= 0)
				close (master);
			return NULL;
		}
		slave_name = xstrdup (ptsname (master));
		set_nonblock_cloexec (master);
	} else if (pipe (out_pipe) != 0)
		return NULL;

	pid_t pid = fork ();
	if (pid < 0) {
		free (slave_name);
		if (master >= 0)
			close (master);
		if (out_pipe[0] >= 0) {
			close (out_pipe[0]);
			close (out_pipe[1]);
		}
		return NULL;
	}

	if (pid == 0) {
		setsid ();
		if (use_pty) {
			int slave = open (slave_name, O_RDWR);
			if (slave < 0)
				_exit (127);
#ifdef TIOCSCTTY
			ioctl (slave, TIOCSCTTY, 0);
#endif
			struct termios t;
			if (tcgetattr (slave, &t) == 0) {
				t.c_cc[VERASE] = 0177;
#ifdef IUTF8
				t.c_iflag |= IUTF8;
#endif
				tcsetattr (slave, TCSANOW, &t);
			}
			struct winsize ws = pty_size (rows, cols);
			ioctl (slave, TIOCSWINSZ, &ws);
			dup2 (slave, 0);
			dup2 (slave, 1);
			dup2 (slave, 2);
			if (slave > 2)
				close (slave);
		} else {
			int null = open ("/dev/null", O_RDONLY);
			if (null >= 0) {
				dup2 (null, 0);
				close (null);
			}
			dup2 (out_pipe[1], 1);
			dup2 (out_pipe[1], 2);
			close (out_pipe[0]);
			close (out_pipe[1]);
		}
		exec_child (argv, exec_path, dir, env);
	}

	free (slave_name);
	int fd = master;
	if (!use_pty) {
		close (out_pipe[1]);
		fd = out_pipe[0];
		set_nonblock_cloexec (fd);
	}

	Process *p = xzalloc (sizeof (Process));
	p->pid = pid;
	p->fd = fd;
	p->on_output = on_output;
	p->on_exit = on_exit;
	p->data = data;
	p->next = processes;
	processes = p;
	return p;
}

Process *
process_capture (const char *const *argv, const char *dir, const char *const *env,
		 StrBuf *out, size_t limit, bool background, ProcessExitFn on_exit, void *owner)
{
	Process *p = process_start (argv, NULL, dir, false, 0, 0, env, NULL, on_exit, owner);
	if (p != NULL) {
		p->capture = out;
		p->capture_limit = limit;
		p->background = background;
	}
	return p;
}

void
process_launch (const char *const *argv, const char *dir)
{
	Process *p = process_start (argv, NULL, dir, false, 0, 0, NULL, NULL, NULL, NULL);
	if (p != NULL)
		p->detached = true;
}

bool
process_alive (const Process *p)
{
	return p != NULL && !p->exited;
}

pid_t
process_pid (const Process *p)
{
	return p->pid;
}

char *
process_foreground (const Process *p)
{
	if (p == NULL || p->exited || p->fd < 0)
		return NULL;
	pid_t pgrp = tcgetpgrp (p->fd);
	if (pgrp <= 0)
		return NULL;
	char name[256];
#if defined __linux__
	char path[64];
	snprintf (path, sizeof path, "/proc/%ld/comm", (long) pgrp);
	FILE *f = fopen (path, "r");
	if (f == NULL)
		return NULL;
	bool ok = fgets (name, sizeof name, f) != NULL;
	fclose (f);
	if (!ok)
		return NULL;
	name[strcspn (name, "\n")] = '\0';
#elif defined __APPLE__
	if (proc_name (pgrp, name, sizeof name) <= 0)
		return NULL;
#else
	return NULL;
#endif
	return xstrdup (name);
}

void
process_send (Process *p, const char *s, size_t len)
{
	if (debug_enabled ("process")) {
		StrBuf sb;
		sb_init (&sb);
		for (size_t i = 0; i < len; i++)
			if ((unsigned char) s[i] < 0x20 || s[i] == 0x7f)
				sb_addf (&sb, "^%c", s[i] == 0x7f ? '?' : s[i] + '@');
			else
				sb_addc (&sb, s[i]);
		debug_log ("process", "send pid=%ld %s", p != NULL ? (long) p->pid : -1L, sb.s);
		sb_free (&sb);
	}
	while (p != NULL && p->fd >= 0 && len > 0) {
		ssize_t n = write (p->fd, s, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				struct pollfd pfd = { p->fd, POLLOUT, 0 };
				poll (&pfd, 1, 100);
				continue;
			}
			return;
		}
		s += n;
		len -= (size_t) n;
	}
}

void
process_signal (Process *p, int sig)
{
	if (process_alive (p) && kill (-p->pid, sig) != 0)
		kill (p->pid, sig);
}

void
process_resize (Process *p, int rows, int cols)
{
	if (p != NULL && p->fd >= 0) {
		struct winsize ws = pty_size (rows, cols);
		ioctl (p->fd, TIOCSWINSZ, &ws);
	}
}

static void
close_fd (Process *p)
{
	if (p->fd >= 0) {
		close (p->fd);
		p->fd = -1;
	}
}

static void
unlink_process (Process *p)
{
	for (Process **pp = &processes; *pp != NULL; pp = &(*pp)->next)
		if (*pp == p) {
			*pp = p->next;
			return;
		}
}

void
process_set_background (Process *p)
{
	p->background = true;
}

/* Detach a process from its owner, killing it if still running. */
void
process_free (Process *p)
{
	if (p == NULL)
		return;
	close_fd (p);
	if (!p->exited) {
		process_signal (p, SIGHUP);
		p->detached = true;
		p->on_output = NULL;
		p->on_exit = NULL;
		return;
	}
	unlink_process (p);
	free (p);
}

bool
process_any_alive (void)
{
	for (Process *p = processes; p != NULL; p = p->next)
		if (!p->exited && !p->detached && !p->background)
			return true;
	return false;
}

void
process_kill_all (void)
{
	for (Process *p = processes; p != NULL; p = p->next)
		process_signal (p, SIGHUP);
}

typedef struct {
	int fd;
	bool (*fn) (void);
} Watch;

static Watch watches[4];
static size_t nwatches;

void
process_watch_fd (int fd, bool (*fn) (void))
{
	if (nwatches < sizeof watches / sizeof watches[0])
		watches[nwatches++] = (Watch) { fd, fn };
}

size_t
process_poll_fds (struct pollfd *fds, size_t max)
{
	size_t n = 0;
	for (size_t i = 0; i < nwatches && n < max; i++) {
		fds[n].fd = watches[i].fd;
		fds[n].events = POLLIN;
		fds[n].revents = 0;
		n++;
	}
	for (Process *p = processes; p != NULL && n < max; p = p->next)
		if (p->fd >= 0) {
			fds[n].fd = p->fd;
			fds[n].events = POLLIN;
			fds[n].revents = 0;
			n++;
		}
	return n;
}

/* Read available output, up to `limit' bytes; close the descriptor at EOF. */
static void
drain (Process *p, size_t limit)
{
	char buf[16384];
	size_t total = 0;
	while (p->fd >= 0 && total < limit) {
		ssize_t r = read (p->fd, buf, sizeof buf);
		if (r > 0) {
			total += (size_t) r;
			if (p->on_output != NULL)
				p->on_output (p, buf, (size_t) r, p->data);
			else if (p->capture != NULL && p->capture->len < p->capture_limit)
				sb_addn (p->capture, buf, MIN ((size_t) r, p->capture_limit - p->capture->len));
			continue;
		}
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno == EAGAIN)
			break;
		/* EOF, or EIO on a pty whose other side is closed. */
		close_fd (p);
	}
}

/* EOF and child exit can arrive in either order. Only the successful
   wait owns completion; the exit callback may free p. */
static bool
reap_child (Process *p)
{
	int status;
	if (p->exited || waitpid (p->pid, &status, WNOHANG) != p->pid)
		return false;
	p->exited = true;
	/* A grandchild may hold the pipe open. Read what's available, then stop. */
	drain (p, SIZE_MAX);
	close_fd (p);
	if (p->detached)
		process_free (p);
	else if (p->on_exit != NULL)
		p->on_exit (p, status, p->data);
	return true;
}

/* Handle ready descriptors; returns true if anything was read. */
bool
process_handle_events (const struct pollfd *fds, size_t n)
{
	bool any = false;
	for (size_t i = 0; i < n; i++) {
		if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
			continue;
		bool watched = false;
		for (size_t k = 0; k < nwatches && !watched; k++)
			if (watches[k].fd == fds[i].fd) {
				watched = true;
				if (watches[k].fn ())
					any = true;
			}
		if (watched)
			continue;
		Process *p;
		for (p = processes; p != NULL && p->fd != fds[i].fd; p = p->next)
			;
		if (p == NULL)
			continue;

		drain (p, MAX_READ_PER_EVENT);
		any = true;
		if (p->fd < 0)
			reap_child (p);
	}
	return any;
}

/* Reap exited children; returns true if any process changed state. */
bool
process_reap (void)
{
	bool any = false;
	for (Process *p = processes, *next; p != NULL; p = next) {
		next = p->next;
		if (reap_child (p))
			any = true;
	}
	return any;
}

/* The environment for a new process: ours, with `env' (NAME=VALUE
   strings) overriding or adding to it. */
static char **
make_environment (const char *const *env)
{
	size_t n = 0, extra = 0;
	while (environ[n] != NULL)
		n++;
	while (env != NULL && env[extra] != NULL)
		extra++;
	char **envp = xmalloc ((n + extra + 1) * sizeof (char *));
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		bool overridden = false;
		for (size_t j = 0; j < extra && !overridden; j++) {
			size_t len = strcspn (env[j], "=");
			overridden = strncmp (environ[i], env[j], len) == 0 && environ[i][len] == '=';
		}
		if (!overridden)
			envp[k++] = environ[i];
	}
	for (size_t j = 0; j < extra; j++)
		envp[k++] = (char *) env[j];
	envp[k] = NULL;
	return envp;
}

static void
close_pair (int fds[2])
{
	for (int i = 0; i < 2; i++)
		if (fds[i] >= 0) {
			close (fds[i]);
			fds[i] = -1;
		}
}

/* The signals that programs run by process_run start with by default. */
static const int run_default_sigs[] = { SIGPIPE, SIGINT, SIGQUIT, SIGTSTP, SIGCHLD, SIGWINCH, SIGHUP, SIGTERM };

/* Start `argv' in `dir', as posix_spawnp would, which cannot change
   directory portably. The editor has threads, so the child calls only
   async-signal-safe functions: the program is found beforehand. A
   directory that cannot be entered exits 127, as a program that cannot
   be run. Returns 0 or an errno value. */
static int
spawn_in (pid_t *pid, const char *dir, const char *const *argv, char **envp, int in, int out, int err)
{
	char *path = process_find_program (argv[0]);
	if (path == NULL)
		return ENOENT;
	sigset_t none;
	sigemptyset (&none);
	pid_t p = fork ();
	if (p == 0) {
		setsid ();
		for (size_t i = 0; i < sizeof run_default_sigs / sizeof run_default_sigs[0]; i++)
			signal (run_default_sigs[i], SIG_DFL);
		sigprocmask (SIG_SETMASK, &none, NULL);
		int null_in = -1, null_out = -1;
		if (in < 0)
			in = null_in = open ("/dev/null", O_RDONLY);
		if (out < 0 || err < 0) {
			null_out = open ("/dev/null", O_WRONLY);
			if (out < 0)
				out = null_out;
			if (err < 0)
				err = null_out;
		}
		if (in < 0 || out < 0 || err < 0 ||
		    dup2 (in, 0) < 0 || dup2 (out, 1) < 0 || dup2 (err, 2) < 0 || chdir (dir) != 0)
			_exit (127);
		if (null_in > 2)
			close (null_in);
		if (null_out > 2)
			close (null_out);
		execve (path, (char *const *) argv, envp);
		_exit (127);
	}
	int saved = errno;
	free (path);
	if (p < 0)
		return saved;
	*pid = p;
	return 0;
}

/* Thread-safe: may be called from several threads at once. */
int
process_run (const char *const *argv, const char *const *env,
	     const char *input, size_t input_len, StrBuf *out, StrBuf *err)
{
	return process_run_in (NULL, argv, env, input, input_len, out, err);
}

int
process_run_in (const char *dir, const char *const *argv, const char *const *env,
		const char *input, size_t input_len, StrBuf *out, StrBuf *err)
{
	int in_pipe[2] = { -1, -1 }, out_pipe[2] = { -1, -1 }, err_pipe[2] = { -1, -1 };
	if ((out != NULL && !cloexec_pipe (out_pipe, false)) ||
	    (err != NULL && !cloexec_pipe (err_pipe, false)) ||
	    (input != NULL && !cloexec_pipe (in_pipe, false))) {
		close_pair (out_pipe);
		close_pair (err_pipe);
		close_pair (in_pipe);
		return -1;
	}

	/* Redirect uncollected streams to /dev/null rather than a pipe: a
	   program that forks a daemon (such as wl-copy or xclip) may keep
	   stdout or stderr open in the grandchild, which would otherwise
	   hold the pipe open and hang poll(). */
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init (&fa);
	if (input != NULL)
		posix_spawn_file_actions_adddup2 (&fa, in_pipe[0], 0);
	else
		posix_spawn_file_actions_addopen (&fa, 0, "/dev/null", O_RDONLY, 0);
	if (out != NULL)
		posix_spawn_file_actions_adddup2 (&fa, out_pipe[1], 1);
	else
		posix_spawn_file_actions_addopen (&fa, 1, "/dev/null", O_WRONLY, 0);
	if (err != NULL)
		posix_spawn_file_actions_adddup2 (&fa, err_pipe[1], 2);
	else
		posix_spawn_file_actions_addopen (&fa, 2, "/dev/null", O_WRONLY, 0);

	posix_spawnattr_t attr;
	posix_spawnattr_init (&attr);
	sigset_t mask, def;
	sigemptyset (&mask);
	sigemptyset (&def);
	for (size_t i = 0; i < sizeof run_default_sigs / sizeof run_default_sigs[0]; i++)
		sigaddset (&def, run_default_sigs[i]);
	posix_spawnattr_setsigmask (&attr, &mask);
	posix_spawnattr_setsigdefault (&attr, &def);
	short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_SETSID
	/* Keep the child off our terminal, so it cannot prompt on it. */
	flags |= POSIX_SPAWN_SETSID;
#endif
	posix_spawnattr_setflags (&attr, flags);

	char **envp = make_environment (env);
	pid_t pid;
	int rc = dir != NULL
		? spawn_in (&pid, dir, argv, envp, in_pipe[0], out_pipe[1], err_pipe[1])
		: posix_spawnp (&pid, argv[0], &fa, &attr, (char *const *) argv, envp);
	free (envp);
	posix_spawn_file_actions_destroy (&fa);
	posix_spawnattr_destroy (&attr);

	if (out_pipe[1] >= 0)
		close (out_pipe[1]);
	if (err_pipe[1] >= 0)
		close (err_pipe[1]);
	if (in_pipe[0] >= 0)
		close (in_pipe[0]);
	if (rc != 0) {
		if (out_pipe[0] >= 0)
			close (out_pipe[0]);
		if (err_pipe[0] >= 0)
			close (err_pipe[0]);
		if (in_pipe[1] >= 0)
			close (in_pipe[1]);
		return -1;
	}

	int in_fd = -1;
	if (input != NULL) {
		in_fd = in_pipe[1];
		fcntl (in_fd, F_SETFL, fcntl (in_fd, F_GETFL) | O_NONBLOCK);
		if (input_len == 0) {
			close (in_fd);
			in_fd = -1;
		}
	}

	int fds[2] = { out_pipe[0], err_pipe[0] };
	StrBuf *bufs[2] = { out, err };
	size_t written = 0;
	char buf[65536];
	while (fds[0] >= 0 || fds[1] >= 0 || in_fd >= 0) {
		struct pollfd pfd[3];
		nfds_t n = 0;
		int which[3];
		for (int i = 0; i < 2; i++)
			if (fds[i] >= 0) {
				pfd[n].fd = fds[i];
				pfd[n].events = POLLIN;
				which[n++] = i;
			}
		if (in_fd >= 0) {
			pfd[n].fd = in_fd;
			pfd[n].events = POLLOUT;
			which[n++] = 2;
		}
		if (poll (pfd, n, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (nfds_t k = 0; k < n; k++) {
			if (!(pfd[k].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR)))
				continue;
			int i = which[k];
			if (i == 2) {
				ssize_t w = write (in_fd, input + written, input_len - written);
				if (w > 0)
					written += (size_t) w;
				if ((w < 0 && errno != EAGAIN && errno != EINTR) || written == input_len) {
					close (in_fd);
					in_fd = -1;
				}
				continue;
			}
			ssize_t r = read (fds[i], buf, sizeof buf);
			if (r > 0) {
				if (bufs[i] != NULL)
					sb_addn (bufs[i], buf, (size_t) r);
			} else if (r == 0 || (errno != EINTR && errno != EAGAIN)) {
				close (fds[i]);
				fds[i] = -1;
			}
		}
	}
	if (in_fd >= 0)
		close (in_fd);
	if (fds[0] >= 0)
		close (fds[0]);
	if (fds[1] >= 0)
		close (fds[1]);

	int status;
	while (waitpid (pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED (status) ? WEXITSTATUS (status) : 128 + (WIFSIGNALED (status) ? WTERMSIG (status) : 0);
}

/* Helper programs. */

static bool
is_executable (const char *path)
{
	return file_is_regular (path) && access (path, X_OK) == 0;
}

/* The file of this program, with symbolic links resolved, or NULL. */
char *
process_self_path (void)
{
#ifdef __APPLE__
	char small[1024];
	uint32_t size = sizeof small;
	char *buf = small;
	if (_NSGetExecutablePath (buf, &size) != 0) {
		/* `size' is now the length needed. */
		buf = xmalloc (size);
		if (_NSGetExecutablePath (buf, &size) != 0) {
			free (buf);
			return NULL;
		}
	}
	char *real = realpath (buf, NULL);
	char *path = real != NULL ? xstrdup (real) : xstrdup (buf);
	free (real);
	if (buf != small)
		free (buf);
	return path;
#else
	char self[4096];
	ssize_t n = readlink ("/proc/self/exe", self, sizeof self - 1);
	if (n <= 0)
		return NULL;
	self[n] = '\0';
	return xstrdup (self);
#endif
}

char *
process_find_helper (const char *variable)
{
	const char *name = get_variable (variable);
	if (name == NULL || *name == '\0' || strcmp (name, "nil") == 0)
		return NULL;
	if (strchr (name, '/') != NULL) {
		char *path = expand_path (name);
		if (path != NULL && is_executable (path))
			return path;
		free (path);
		return NULL;
	}

	char *self = process_self_path ();
	if (self != NULL) {
		char *dir = path_dirname (self);
		char *path = path_join (dir, name);
		free (dir);
		free (self);
		if (is_executable (path))
			return path;
		free (path);
	}
	return process_find_program (name);
}

char *
process_find_program (const char *name)
{
	if (strchr (name, '/') != NULL)
		return is_executable (name) ? xstrdup (name) : NULL;
	const char *env = getenv ("PATH");
	char *dirs = xstrdup (env != NULL ? env : "/usr/local/bin:/usr/bin:/bin");
	char *found = NULL;
	for (char *dir = dirs, *end; found == NULL && dir != NULL; dir = end) {
		end = strchr (dir, ':');
		if (end != NULL)
			*end++ = '\0';
		char *path = path_join (*dir != '\0' ? dir : ".", name);
		if (is_executable (path))
			found = path;
		else
			free (path);
	}
	free (dirs);
	return found;
}
