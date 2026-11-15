/* xzile-orb-tunnel: a byte pipe to a TCP port of an Amp Orb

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

/* Usage: xzile-orb-tunnel [--amp PROGRAM] [--openssl PROGRAM]
                           [--wake-timeout SECONDS] THREAD PORT
          xzile-orb-tunnel --host THREAD PORT

   Joins standard input and output to the TCP port PORT of the Orb
   (Amp sandbox) of the Amp thread THREAD, through the thread's Amp
   portal, as ssh's ProxyCommand: XZile reaches an Orb's SSH server so.
   --host only prints the portal's host name.

   An Orb's portal for a port is https://t-CODE-pPORT.onamp.dev/, CODE
   being the thread's UUID as a number written in base 36, 25 digits.
   Its WebSocket carries the port's bytes, in binary messages; the Orb
   image bridges a WebSocket on port 8081 to its sshd. A portal admits
   only the thread's owner: `amp portal login-url URL' (the Amp CLI,
   logged in as the user) gives a single-use URL on the portal that
   sets its session cookies. The cookies stay in memory, for the one
   connection.

   An Orb pauses when it has been idle a while, and its portal then
   refuses WebSockets (502), which do not wake it. Any other request of
   the owner to a portal wakes it, but not a page load within 5
   seconds of a WebSocket that failed so, so the tunnel waits that long
   and asks for the portal's page, then tries the WebSocket again until
   it is let in or --wake-timeout SECONDS (120 by default; 0 to fail
   at once) have passed. It asks for the page again every 30 seconds
   meanwhile.

   TLS is `openssl s_client', which checks the portal's certificate
   and host name. Errors go to standard error, on lines starting
   "xzile-orb-tunnel: "; the exit status is then 1. Progress goes
   there too, on lines starting "xzile-orb-tunnel: note: ". */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

#define PORTAL_DOMAIN "onamp.dev"
#define MAX_HEADERS (64 * 1024)
#define MAX_AMP_OUTPUT (64 * 1024)
/* Of the stdin data sent in one WebSocket message. */
#define CHUNK 65536
/* How long the HTTP exchanges may take, in ms. */
#define HTTP_TIMEOUT 30000
/* How long to wait for the portal to close after standard input has
   ended, in ms. */
#define CLOSE_WAIT 5000
/* How long to wait for a paused Orb to wake, by default, in s. */
#define WAKE_TIMEOUT 120
/* The portal takes a page load this soon after a WebSocket it refused
   for live reload, and does not wake the Orb for it, in ms. */
#define WAKE_QUIET 5500
/* How often to ask for the page again while the Orb is waking, in ms. */
#define WAKE_REPEAT 30000
/* The longest wait between WebSockets while the Orb wakes, in ms. */
#define RETRY_MAX 4000

static const char *prog = "xzile-orb-tunnel";
static pid_t tls_pid = -1;

static void
note (const char *fmt, ...)
{
	va_list ap;
	va_start (ap, fmt);
	fprintf (stderr, "%s: note: ", prog);
	vfprintf (stderr, fmt, ap);
	fputc ('\n', stderr);
	fflush (stderr);
	va_end (ap);
}

static void
die (const char *fmt, ...)
{
	va_list ap;
	va_start (ap, fmt);
	fprintf (stderr, "%s: ", prog);
	vfprintf (stderr, fmt, ap);
	fputc ('\n', stderr);
	va_end (ap);
	if (tls_pid > 0)
		kill (tls_pid, SIGTERM);
	exit (1);
}

static void
on_signal (int sig)
{
	(void) sig;
	if (tls_pid > 0)
		kill (tls_pid, SIGTERM);
	_exit (0);
}

static int64_t
now_ms (void)
{
	struct timespec ts;
	clock_gettime (CLOCK_MONOTONIC, &ts);
	return (int64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*--------------------------------------------------------------------------
 * The portal's host name.
 *--------------------------------------------------------------------------*/

static int
hexval (char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* The portal host of port `port' of `thread' ("T-" and a UUID), in
   `out'; false if either is not valid. */
static bool
portal_host (const char *thread, const char *port, char *out, size_t size)
{
	if (strncmp (thread, "T-", 2) != 0 || strlen (thread) != 38)
		return false;
	unsigned char n[16];
	size_t k = 0;
	for (const char *s = thread + 2; *s != '\0'; s++) {
		size_t at = (size_t) (s - (thread + 2));
		if (at == 8 || at == 13 || at == 18 || at == 23) {
			if (*s != '-')
				return false;
			continue;
		}
		int v = hexval (*s), w = s[1] != '\0' ? hexval (s[1]) : -1;
		if (v < 0 || w < 0 || k >= 16)
			return false;
		n[k++] = (unsigned char) (v * 16 + w);
		s++;
	}
	if (k != 16)
		return false;
	long p;
	char *end;
	errno = 0;
	p = strtol (port, &end, 10);
	if (errno != 0 || *port == '\0' || *end != '\0' || p < 1 || p > 65535)
		return false;

	char code[26];
	for (int i = 24; i >= 0; i--) {
		unsigned rem = 0;
		for (int b = 0; b < 16; b++) {
			unsigned cur = rem * 256 + n[b];
			n[b] = (unsigned char) (cur / 36);
			rem = cur % 36;
		}
		code[i] = "0123456789abcdefghijklmnopqrstuvwxyz"[rem];
	}
	code[25] = '\0';
	return (size_t) snprintf (out, size, "t-%s-p%ld." PORTAL_DOMAIN, code, p) < size;
}

/*--------------------------------------------------------------------------
 * Programs.
 *--------------------------------------------------------------------------*/

/* Start `argv' with pipes for its standard input (unless `in' is NULL),
   output and error. */
static pid_t
spawn (const char *const *argv, int *in, int *out, int *err)
{
	int pi[2] = { -1, -1 }, po[2], pe[2];
	if ((in != NULL && pipe (pi) != 0) || pipe (po) != 0 || pipe (pe) != 0)
		die ("cannot make a pipe: %s", strerror (errno));
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init (&fa);
	if (in != NULL) {
		posix_spawn_file_actions_adddup2 (&fa, pi[0], 0);
		posix_spawn_file_actions_addclose (&fa, pi[1]);
	} else
		posix_spawn_file_actions_addopen (&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2 (&fa, po[1], 1);
	posix_spawn_file_actions_adddup2 (&fa, pe[1], 2);
	posix_spawn_file_actions_addclose (&fa, po[0]);
	posix_spawn_file_actions_addclose (&fa, pe[0]);
	pid_t pid;
	int rc = posix_spawnp (&pid, argv[0], &fa, NULL, (char *const *) argv, environ);
	posix_spawn_file_actions_destroy (&fa);
	if (in != NULL)
		close (pi[0]);
	close (po[1]);
	close (pe[1]);
	if (rc != 0)
		die ("cannot run %s: %s", argv[0], strerror (rc));
	if (in != NULL) {
		*in = pi[1];
		fcntl (*in, F_SETFD, FD_CLOEXEC);
	}
	*out = po[0];
	*err = pe[0];
	fcntl (*out, F_SETFD, FD_CLOEXEC);
	fcntl (*err, F_SETFD, FD_CLOEXEC);
	return pid;
}

/* The line at `*p', its newline replaced by a NUL; `*p' moves past
   it (to NULL after the last). NULL at the end. */
static char *
next_line (char **p)
{
	char *line = *p;
	if (line == NULL)
		return NULL;
	char *nl = strchr (line, '\n');
	if (nl != NULL) {
		*nl = '\0';
		*p = nl + 1;
	} else
		*p = NULL;
	return line;
}

/* The last non-empty line of `s', in `line'. */
static void
last_line (const char *s, size_t len, char *line, size_t size)
{
	while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' '))
		len--;
	size_t start = len;
	while (start > 0 && s[start - 1] != '\n')
		start--;
	size_t n = len - start < size - 1 ? len - start : size - 1;
	memcpy (line, s + start, n);
	line[n] = '\0';
}

/* Read `fd' to its end, keeping at most `max' bytes. */
static size_t
read_all (int fd, char *buf, size_t max)
{
	size_t n = 0;
	for (;;) {
		char tmp[4096];
		ssize_t r = read (fd, tmp, sizeof tmp);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		size_t take = (size_t) r < max - n ? (size_t) r : max - n;
		memcpy (buf + n, tmp, take);
		n += take;
	}
	return n;
}

/* A single-use login URL for the portal `host', from the Amp CLI. */
static char *
login_url (const char *amp, const char *host)
{
	char portal[512];
	snprintf (portal, sizeof portal, "https://%s/", host);
	const char *argv[] = { amp, "portal", "login-url", portal, NULL };
	int out, err;
	pid_t pid = spawn (argv, NULL, &out, &err);
	static char obuf[MAX_AMP_OUTPUT], ebuf[MAX_AMP_OUTPUT];
	/* Its error output is small; read it after the output. */
	size_t on = read_all (out, obuf, sizeof obuf - 1);
	size_t en = read_all (err, ebuf, sizeof ebuf - 1);
	close (out);
	close (err);
	int status;
	while (waitpid (pid, &status, 0) < 0 && errno == EINTR)
		;
	obuf[on] = '\0';
	ebuf[en] = '\0';
	for (char *p = obuf, *line; (line = next_line (&p)) != NULL;) {
		line[strcspn (line, "\r")] = '\0';
		if (strncmp (line, portal, strlen (portal)) != 0)
			continue;
		for (const char *c = line; *c != '\0'; c++)
			if ((unsigned char) *c <= ' ' || *c == 0x7f)
				die ("amp gave a login URL that cannot be used");
		return strdup (line);
	}
	char why[256];
	last_line (ebuf, en, why, sizeof why);
	if (why[0] == '\0')
		last_line (obuf, on, why, sizeof why);
	if (WIFEXITED (status) && WEXITSTATUS (status) == 127)
		die ("cannot run %s, the Amp CLI", amp);
	die ("amp portal login-url gave no login URL%s%s", why[0] != '\0' ? ": " : "", why);
	return NULL;
}

/*--------------------------------------------------------------------------
 * TLS and HTTP.
 *--------------------------------------------------------------------------*/

typedef struct {
	pid_t pid;
	int in, out, err;
	char errbuf[4096];
	size_t errlen;
} Tls;

static void
tls_open (Tls *t, const char *openssl, const char *host)
{
	char connect[512];
	snprintf (connect, sizeof connect, "%s:443", host);
	const char *argv[] = { openssl, "s_client", "-quiet", "-verify_return_error",
			       "-verify_hostname", host, "-servername", host, "-connect", connect, NULL };
	t->pid = spawn (argv, &t->in, &t->out, &t->err);
	t->errlen = 0;
	tls_pid = t->pid;
}

static void
tls_close (Tls *t)
{
	close (t->in);
	close (t->out);
	close (t->err);
	kill (t->pid, SIGTERM);
	while (waitpid (t->pid, NULL, 0) < 0 && errno == EINTR)
		;
	tls_pid = -1;
}

/* Keep what openssl says, to explain a failure. */
static void
tls_read_err (Tls *t)
{
	char tmp[1024];
	ssize_t r = read (t->err, tmp, sizeof tmp);
	if (r <= 0)
		return;
	size_t n = (size_t) r;
	if (t->errlen + n > sizeof t->errbuf) {
		size_t drop = t->errlen + n - sizeof t->errbuf;
		if (drop > t->errlen)
			drop = t->errlen;
		memmove (t->errbuf, t->errbuf + drop, t->errlen - drop);
		t->errlen -= drop;
	}
	if (n > sizeof t->errbuf - t->errlen)
		n = sizeof t->errbuf - t->errlen;
	memcpy (t->errbuf + t->errlen, tmp, n);
	t->errlen += n;
}

static bool
write_full (int fd, const void *data, size_t len)
{
	const char *p = data;
	while (len > 0) {
		ssize_t w = write (fd, p, len);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return false;
		p += w;
		len -= (size_t) w;
	}
	return true;
}

/* Send `request' and read the response's head, up to the empty line,
   into `head'; what came after it goes to `rest'. False, with why in
   `why', if there is no answer. */
static bool
http_exchange (Tls *t, const char *host, const char *request, char *head, size_t size,
	       char *rest, size_t *rest_len, char *why, size_t why_size)
{
	if (!write_full (t->in, request, strlen (request))) {
		snprintf (why, why_size, "cannot connect to %s: openssl stopped", host);
		return false;
	}
	size_t n = 0;
	int64_t deadline = now_ms () + HTTP_TIMEOUT;
	bool err_open = true;
	for (;;) {
		int left = (int) (deadline - now_ms ());
		if (left <= 0) {
			snprintf (why, why_size, "no answer from %s", host);
			return false;
		}
		struct pollfd pfd[2] = { { t->out, POLLIN, 0 }, { err_open ? t->err : -1, POLLIN, 0 } };
		if (poll (pfd, 2, left) < 0) {
			if (errno == EINTR)
				continue;
			die ("poll: %s", strerror (errno));
		}
		if (pfd[1].revents & (POLLIN | POLLHUP)) {
			size_t before = t->errlen;
			tls_read_err (t);
			if (t->errlen == before && (pfd[1].revents & POLLHUP))
				err_open = false;
		}
		if (!(pfd[0].revents & (POLLIN | POLLHUP)))
			continue;
		ssize_t r = read (t->out, head + n, size - 1 - n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			char said[256];
			while (err_open && t->errlen < sizeof t->errbuf) {
				size_t before = t->errlen;
				tls_read_err (t);
				if (t->errlen == before)
					break;
			}
			last_line (t->errbuf, t->errlen, said, sizeof said);
			snprintf (why, why_size, "cannot connect to %s%s%s", host, said[0] != '\0' ? ": " : "", said);
			return false;
		}
		n += (size_t) r;
		head[n] = '\0';
		char *end = strstr (head, "\r\n\r\n");
		if (end != NULL) {
			size_t hl = (size_t) (end + 4 - head);
			*rest_len = n - hl;
			memcpy (rest, head + hl, *rest_len);
			head[hl] = '\0';
			return true;
		}
		if (n >= size - 1)
			die ("%s answered with headers too long", host);
	}
}

static int
http_status (const char *head)
{
	if (strncmp (head, "HTTP/1.", 7) != 0 || strlen (head) < 12)
		return -1;
	return atoi (head + 9);
}

/* The first line of `head', to say what the portal answered. */
static void
status_line (const char *head, char *out, size_t size)
{
	size_t n = strcspn (head, "\r\n");
	if (n >= size)
		n = size - 1;
	memcpy (out, head, n);
	out[n] = '\0';
}

/* Fetch the login URL `url', adding the cookies it sets to `cookies'
   ("a=1; b=2"). */
static void
log_in (const char *openssl, const char *host, const char *url, char *cookies, size_t size)
{
	const char *path = url + strlen ("https://") + strlen (host);
	static char request[8192];
	if ((size_t) snprintf (request, sizeof request,
			       "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nAccept: */*\r\n"
			       "Connection: close\r\n\r\n", path, host, prog) >= sizeof request)
		die ("the login URL is too long");
	Tls t;
	tls_open (&t, openssl, host);
	static char head[MAX_HEADERS], rest[MAX_HEADERS];
	size_t rest_len;
	char why[512];
	if (!http_exchange (&t, host, request, head, sizeof head, rest, &rest_len, why, sizeof why))
		die ("%s", why);
	tls_close (&t);
	int st = http_status (head);
	cookies[0] = '\0';
	size_t used = 0;
	for (char *p = head, *line; (line = next_line (&p)) != NULL;) {
		line[strcspn (line, "\r")] = '\0';
		if (strncasecmp (line, "Set-Cookie:", 11) != 0)
			continue;
		char *v = line + 11;
		while (*v == ' ' || *v == '\t')
			v++;
		size_t len = strcspn (v, ";");
		if (len == 0 || memchr (v, '=', len) == NULL)
			continue;
		if (used + len + 3 >= size)
			die ("the portal set too many cookies");
		if (used > 0) {
			memcpy (cookies + used, "; ", 2);
			used += 2;
		}
		memcpy (cookies + used, v, len);
		used += len;
		cookies[used] = '\0';
	}
	if (used == 0) {
		char sl[128];
		status_line (head, sl, sizeof sl);
		die ("logging in to the portal of the Orb failed (%s)", st > 0 ? sl : "no HTTP answer");
	}
}

/*--------------------------------------------------------------------------
 * The WebSocket.
 *--------------------------------------------------------------------------*/

static uint64_t rng;

static uint32_t
random32 (void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t) (rng >> 16);
}

static void
seed_random (void)
{
	int fd = open ("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		if (read (fd, &rng, sizeof rng) != (ssize_t) sizeof rng)
			rng = 0;
		close (fd);
	}
	rng ^= (uint64_t) now_ms () * 0x9e3779b97f4a7c15ull ^ (uint64_t) getpid ();
	if (rng == 0)
		rng = 1;
}

static void
base64 (const unsigned char *in, size_t n, char *out)
{
	static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t o = 0;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t) in[i] << 16 | (i + 1 < n ? (uint32_t) in[i + 1] << 8 : 0) |
			(i + 2 < n ? in[i + 2] : 0);
		out[o++] = tbl[(v >> 18) & 63];
		out[o++] = tbl[(v >> 12) & 63];
		out[o++] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
		out[o++] = i + 2 < n ? tbl[v & 63] : '=';
	}
	out[o] = '\0';
}

/* Send a masked frame of `opcode' with `len' bytes of `data'. */
static bool
send_frame (int fd, int opcode, const unsigned char *data, size_t len)
{
	static unsigned char frame[CHUNK + 14];
	size_t h = 0;
	frame[h++] = (unsigned char) (0x80 | opcode);
	if (len < 126)
		frame[h++] = (unsigned char) (0x80 | len);
	else if (len < 65536) {
		frame[h++] = 0x80 | 126;
		frame[h++] = (unsigned char) (len >> 8);
		frame[h++] = (unsigned char) len;
	} else {
		frame[h++] = 0x80 | 127;
		for (int i = 7; i >= 0; i--)
			frame[h++] = (unsigned char) ((uint64_t) len >> (8 * i));
	}
	uint32_t m = random32 ();
	unsigned char mask[4] = { (unsigned char) (m >> 24), (unsigned char) (m >> 16),
				  (unsigned char) (m >> 8), (unsigned char) m };
	memcpy (frame + h, mask, 4);
	h += 4;
	for (size_t i = 0; i < len; i++)
		frame[h + i] = data[i] ^ mask[i & 3];
	return write_full (fd, frame, h + len);
}

typedef struct {
	unsigned char *buf;
	size_t len, cap;
} Bytes;

static void
bytes_add (Bytes *b, const void *data, size_t n)
{
	if (b->len + n > b->cap) {
		size_t cap = b->cap != 0 ? b->cap : 65536;
		while (cap < b->len + n)
			cap *= 2;
		b->buf = realloc (b->buf, cap);
		if (b->buf == NULL)
			die ("out of memory");
		b->cap = cap;
	}
	memcpy (b->buf + b->len, data, n);
	b->len += n;
}

/* Act on the complete frames at the start of `in', removing them.
   Returns false once the server has closed the WebSocket. */
static bool
take_frames (Bytes *in, int tls_in)
{
	size_t at = 0;
	bool open = true;
	while (open) {
		const unsigned char *f = in->buf + at;
		size_t avail = in->len - at;
		if (avail < 2)
			break;
		int opcode = f[0] & 0x0f;
		bool masked = f[1] & 0x80;
		uint64_t len = f[1] & 0x7f;
		size_t h = 2;
		if (len == 126) {
			if (avail < 4)
				break;
			len = (uint64_t) f[2] << 8 | f[3];
			h = 4;
		} else if (len == 127) {
			if (avail < 10)
				break;
			len = 0;
			for (int i = 0; i < 8; i++)
				len = len << 8 | f[2 + i];
			h = 10;
		}
		if (len > (uint64_t) 1 << 30)
			die ("the portal sent a message too large");
		size_t mh = masked ? 4 : 0;
		if (avail < h + mh + len)
			break;
		unsigned char *payload = (unsigned char *) f + h + mh;
		if (masked)
			for (size_t i = 0; i < len; i++)
				payload[i] ^= f[h + (i & 3)];
		switch (opcode) {
		case 0x0:
		case 0x1:
		case 0x2:
			if (len > 0 && !write_full (1, payload, (size_t) len))
				open = false;
			break;
		case 0x8:
			send_frame (tls_in, 0x8, payload, len >= 2 ? 2 : 0);
			open = false;
			break;
		case 0x9:
			if (len <= 125)
				send_frame (tls_in, 0xA, payload, (size_t) len);
			break;
		default:
			break;
		}
		at += h + mh + (size_t) len;
	}
	memmove (in->buf, in->buf + at, in->len - at);
	in->len -= at;
	return open;
}

/* Whether the answer `head' to a WebSocket says the Orb is not
   running: the portal's error for a paused Orb, or a gateway's while
   the Orb or the portal is not up. */
static bool
orb_asleep (const char *head)
{
	int st = http_status (head);
	if (st == 502 || st == 503 || st == 504)
		return true;
	for (const char *l = head; l != NULL && *l != '\0'; l = strchr (l, '\n') != NULL ? strchr (l, '\n') + 1 : NULL)
		if (strncasecmp (l, "x-amp-portal-error:", 19) == 0) {
			const char *v = l + 19;
			v += strspn (v, " \t");
			return strncasecmp (v, "sandbox-not-found", 17) == 0;
		}
	return false;
}

static void
sleep_ms (int64_t ms)
{
	int64_t until = now_ms () + ms;
	for (int64_t left = ms; left > 0; left = until - now_ms ())
		poll (NULL, 0, (int) left);
}

/* Ask the portal for its page, which wakes a paused Orb. */
static void
wake (const char *openssl, const char *host, const char *cookies)
{
	static char request[16384];
	if ((size_t) snprintf (request, sizeof request,
			       "GET / HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nAccept: text/html\r\n"
			       "Cookie: %s\r\nConnection: close\r\n\r\n", host, prog, cookies) >= sizeof request)
		die ("the portal's cookies are too long");
	Tls t;
	tls_open (&t, openssl, host);
	static char head[MAX_HEADERS], rest[MAX_HEADERS];
	size_t rest_len;
	char why[512];
	/* The Orb may be up before the answer comes, if one comes. */
	if (http_exchange (&t, host, request, head, sizeof head, rest, &rest_len, why, sizeof why)) {
		int st = http_status (head);
		if (st == 401 || st == 403) {
			char sl[128];
			status_line (head, sl, sizeof sl);
			die ("the portal of the Orb refused the login (%s)", sl);
		}
	}
	tls_close (&t);
}

/* Open the portal's WebSocket on `t'; its status, its answer's head in
   `head' and what came after it in `rest'; -1, saying why in `head',
   if there was no answer. */
static int
ws_open (Tls *t, const char *openssl, const char *host, const char *cookies, char *head, size_t size,
	 char *rest, size_t *rest_len)
{
	unsigned char key_bytes[16];
	for (int i = 0; i < 16; i += 4) {
		uint32_t v = random32 ();
		memcpy (key_bytes + i, &v, 4);
	}
	char key[32];
	base64 (key_bytes, 16, key);
	static char request[16384];
	if ((size_t) snprintf (request, sizeof request,
			       "GET / HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nUpgrade: websocket\r\n"
			       "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n"
			       "Cookie: %s\r\n\r\n", host, prog, key, cookies) >= sizeof request)
		die ("the portal's cookies are too long");
	tls_open (t, openssl, host);
	char why[512];
	if (!http_exchange (t, host, request, head, size, rest, rest_len, why, sizeof why)) {
		snprintf (head, size, "%s", why);
		return -1;
	}
	return http_status (head);
}

static void relay (Tls *t, const char *rest, size_t rest_len);

/* Open the WebSocket and relay it, waking the Orb if it is paused, for
   at most `wake_s' seconds. */
static void
tunnel (const char *openssl, const char *host, const char *cookies, long wake_s)
{
	static char head[MAX_HEADERS], rest[MAX_HEADERS];
	int64_t deadline = 0, last_wake = 0, delay = 1000;
	char sl[128];
	for (;;) {
		Tls t;
		size_t rest_len;
		int st = ws_open (&t, openssl, host, cookies, head, sizeof head, rest, &rest_len);
		if (st == 101) {
			if (deadline != 0)
				note ("the Orb is awake");
			relay (&t, rest, rest_len);
			return;
		}
		tls_close (&t);
		status_line (head, sl, sizeof sl);
		/* While the Orb wakes, the portal may not answer at all. */
		if (st < 0 && deadline == 0)
			die ("%s", sl);
		if (st >= 0 && !orb_asleep (head))
			die ("the portal of the Orb refused the connection (%s)", sl);
		int64_t now = now_ms ();
		if (wake_s <= 0)
			die ("the Orb is not running (%s)", sl);
		if (deadline == 0) {
			deadline = now + (int64_t) wake_s * 1000;
			note ("the Orb is paused; waking it");
		}
		if (now >= deadline)
			die ("the Orb did not wake within %ld seconds (%s); is its thread archived?", wake_s, sl);
		if (last_wake == 0 || now - last_wake >= WAKE_REPEAT) {
			if (now + WAKE_QUIET >= deadline)
				die ("the Orb did not wake within %ld seconds (%s); is its thread archived?", wake_s, sl);
			sleep_ms (WAKE_QUIET);
			wake (openssl, host, cookies);
			last_wake = now_ms ();
			delay = 1000;
		} else {
			sleep_ms (delay < deadline - now ? delay : deadline - now);
			delay = delay * 2 < RETRY_MAX ? delay * 2 : RETRY_MAX;
		}
	}
}

/* Relay standard input and output to the WebSocket on `t', which has
   sent `rest' already. */
static void
relay (Tls *tp, const char *rest, size_t rest_len)
{
	Tls t = *tp;
	Bytes in = { NULL, 0, 0 };
	bytes_add (&in, rest, rest_len);
	bool open = take_frames (&in, t.in);
	bool stdin_open = true, err_open = true;
	int64_t closing = 0;
	static unsigned char buf[CHUNK];
	while (open) {
		struct pollfd pfd[3] = {
			{ t.out, POLLIN, 0 },
			{ stdin_open ? 0 : -1, POLLIN, 0 },
			{ err_open ? t.err : -1, POLLIN, 0 },
		};
		/* Once standard input has ended, what the portal still sends
		   is passed on, until it closes too. */
		int wait = -1;
		if (!stdin_open) {
			int64_t left = closing - now_ms ();
			if (left <= 0)
				break;
			wait = (int) left;
		}
		int pr = poll (pfd, 3, wait);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfd[2].revents & (POLLIN | POLLHUP)) {
			char tmp[1024];
			if (read (t.err, tmp, sizeof tmp) <= 0)
				err_open = false;
		}
		if (pfd[1].revents & (POLLIN | POLLHUP)) {
			ssize_t r = read (0, buf, sizeof buf);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0) {
				stdin_open = false;
				closing = now_ms () + CLOSE_WAIT;
				unsigned char code[2] = { 1000 >> 8, 1000 & 0xff };
				send_frame (t.in, 0x8, code, 2);
				continue;
			}
			if (!send_frame (t.in, 0x2, buf, (size_t) r))
				break;
		}
		if (pfd[0].revents & (POLLIN | POLLHUP)) {
			ssize_t r = read (t.out, buf, sizeof buf);
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0)
				break;
			bytes_add (&in, buf, (size_t) r);
			open = take_frames (&in, t.in);
		}
	}
	free (in.buf);
	tls_close (&t);
}

static void
usage (void)
{
	fprintf (stderr, "usage: %s [--amp PROGRAM] [--openssl PROGRAM] [--wake-timeout SECONDS] THREAD PORT\n"
		 "       %s --host THREAD PORT\n", prog, prog);
	exit (2);
}

/* The openssl to run when none is given. macOS's own is LibreSSL, which
   lacks options s_client is run with, and an app started from Finder
   has only /usr/bin on its PATH, so look first where Homebrew puts an
   OpenSSL (openssl@3 is not linked into its bin). */
static const char *
default_openssl (void)
{
	static const char *const brew[] = {
		"/opt/homebrew/opt/openssl@3/bin/openssl", "/usr/local/opt/openssl@3/bin/openssl",
		"/opt/homebrew/bin/openssl", "/usr/local/bin/openssl",
	};
	for (size_t k = 0; k < sizeof brew / sizeof *brew; k++)
		if (access (brew[k], X_OK) == 0)
			return brew[k];
	return "openssl";
}

int
main (int argc, char **argv)
{
	const char *amp = "amp", *openssl = default_openssl ();
	bool host_only = false;
	long wake_s = WAKE_TIMEOUT;
	int i = 1;
	for (; i < argc && argv[i][0] == '-' && argv[i][1] == '-'; i++) {
		if (strcmp (argv[i], "--host") == 0)
			host_only = true;
		else if (strcmp (argv[i], "--amp") == 0 && i + 1 < argc)
			amp = argv[++i];
		else if (strcmp (argv[i], "--openssl") == 0 && i + 1 < argc)
			openssl = argv[++i];
		else if (strcmp (argv[i], "--wake-timeout") == 0 && i + 1 < argc) {
			char *end;
			errno = 0;
			wake_s = strtol (argv[++i], &end, 10);
			if (errno != 0 || *argv[i] == '\0' || *end != '\0' || wake_s < 0 || wake_s > 24L * 60 * 60)
				usage ();
		}
		else if (strcmp (argv[i], "--") == 0) {
			i++;
			break;
		} else
			usage ();
	}
	if (argc - i != 2)
		usage ();
	char host[256];
	if (!portal_host (argv[i], argv[i + 1], host, sizeof host))
		die ("`%s' is not a thread ID, or `%s' not a port", argv[i], argv[i + 1]);
	if (host_only) {
		printf ("%s\n", host);
		return 0;
	}

	signal (SIGPIPE, SIG_IGN);
	signal (SIGTERM, on_signal);
	signal (SIGHUP, on_signal);
	signal (SIGINT, on_signal);
	seed_random ();
	char *url = login_url (amp, host);
	static char cookies[8192];
	log_in (openssl, host, url, cookies, sizeof cookies);
	free (url);
	tunnel (openssl, host, cookies, wake_s);
	return 0;
}
