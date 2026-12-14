/* System clipboard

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

#include "xzile.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* Bound both terminal escapes and forwarded text. */
#define MAX_CLIP_BYTES (1024 * 1024)

/* The text last put on or taken from the clipboard, to tell whether
   another program has changed it since. */
static char *last_text;
static size_t last_len;
static bool pending;

static bool
enabled (void)
{
	return get_variable_bool ("select-enable-clipboard") && term_initialized () &&
		(term_get_capabilities ()->gui || (isatty (STDIN_FILENO) && isatty (STDOUT_FILENO)));
}

static bool
remote (void)
{
	return getenv ("SSH_CONNECTION") != NULL || getenv ("SSH_TTY") != NULL;
}

#ifndef __APPLE__
static bool
in_path (const char *prog)
{
	const char *path = getenv ("PATH");
	if (path == NULL)
		return false;
	for (const char *p = path;;) {
		size_t n = strcspn (p, ":");
		char *file = xasprintf ("%.*s/%s", (int) n, n > 0 ? p : ".", prog);
		bool ok = access (file, X_OK) == 0;
		free (file);
		if (ok)
			return true;
		if (p[n] == '\0')
			return false;
		p += n + 1;
	}
}
#endif

/* The local clipboard program for copying (`paste' false) or pasting,
   or NULL to use the terminal. */
static const char *const *
local_command (bool paste)
{
	if (remote ())
		return NULL;
#ifdef __APPLE__
	static const char *const pbcopy[] = { "pbcopy", NULL }, *const pbpaste[] = { "pbpaste", NULL };
	return paste ? pbpaste : pbcopy;
#else
	static const char *const wl_copy[] = { "wl-copy", NULL };
	static const char *const wl_paste[] = { "wl-paste", "--no-newline", NULL };
	static const char *const xclip_in[] = { "xclip", "-selection", "clipboard", "-in", NULL };
	static const char *const xclip_out[] = { "xclip", "-selection", "clipboard", "-out", NULL };
	static const char *const xsel_in[] = { "xsel", "--clipboard", "--input", NULL };
	static const char *const xsel_out[] = { "xsel", "--clipboard", "--output", NULL };
	if (getenv ("WAYLAND_DISPLAY") != NULL && in_path ("wl-copy"))
		return paste ? wl_paste : wl_copy;
	if (getenv ("DISPLAY") != NULL) {
		if (in_path ("xclip"))
			return paste ? xclip_out : xclip_in;
		if (in_path ("xsel"))
			return paste ? xsel_out : xsel_in;
	}
	return NULL;
#endif
}

/* One request per forwarded Unix connection. A network-order uint32
   gives the byte length, or UINT32_MAX to fetch. A successful copy
   gets a zero-length reply. EOF is never a complete message. */
static bool
transfer (int fd, int event, void *data, size_t len, int64_t deadline)
{
	struct pollfd p = { fd, event, 0 };
	char *s = data;
	while (len > 0) {
		int64_t left = deadline - monotonic_ms ();
		if (left <= 0)
			return false;
		int rc = poll (&p, 1, (int) left);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc <= 0)
			return false;
		ssize_t n = event == POLLIN ? read (fd, s, len) : write (fd, s, len);
		if (n < 0 && (errno == EAGAIN || errno == EINTR))
			continue;
		if (n <= 0)
			return false;
		s += n;
		len -= (size_t) n;
	}
	return true;
}

static char *
read_text (int fd, size_t len, int64_t deadline)
{
	if (len > MAX_CLIP_BYTES)
		return NULL;
	char *s = xmalloc (len + 1);
	if (!transfer (fd, POLLIN, s, len, deadline) || memchr (s, 0, len) != NULL) {
		free (s);
		return NULL;
	}
	s[len] = '\0';
	return s;
}

static void
serve_request (int fd)
{
	int64_t deadline = monotonic_ms () + 2000;
	uint32_t header;
	if (!transfer (fd, POLLIN, &header, sizeof header, deadline))
		return;
	size_t len = ntohl (header);
	bool paste = len == UINT32_MAX;
	const char *const *argv = local_command (paste);
	if (argv == NULL)
		return;
	char *text = paste ? NULL : read_text (fd, len, deadline);
	if (!paste && text == NULL)
		return;
	StrBuf out;
	sb_init (&out);
	int rc = process_run (argv, NULL, text, paste ? 0 : len, paste ? &out : NULL, NULL);
	free (text);
	if (rc == 0 && out.len <= MAX_CLIP_BYTES) {
		header = htonl ((uint32_t) out.len);
		if (transfer (fd, POLLOUT, &header, sizeof header, deadline))
			transfer (fd, POLLOUT, out.s, out.len, deadline);
	}
	sb_free (&out);
}

/* Run in the foreground for the lifetime of the trusted SSH session.
   The caller owns the directory and removes the socket on exit. */
int
clipboard_serve (const char *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	char *dir = path_dirname (path);
	struct stat st;
	bool private = stat (dir, &st) == 0 && st.st_uid == getuid () && !(st.st_mode & 0077);
	free (dir);
	if (!private || strlen (path) >= sizeof addr.sun_path || local_command (true) == NULL) {
		fprintf (stderr, "Clipboard forwarding needs a local clipboard and a short socket path in a private directory\n");
		return 1;
	}
	strcpy (addr.sun_path, path);
	signal (SIGPIPE, SIG_IGN);
	umask (0077);
	int server = socket (AF_UNIX, SOCK_STREAM, 0);
	if (server < 0 || bind (server, (struct sockaddr *) &addr, sizeof addr) != 0 || listen (server, 8) != 0) {
		perror (path);
		return 1;
	}
	fcntl (server, F_SETFD, FD_CLOEXEC);
	for (;;) {
		int fd = accept (server, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			perror ("accept");
			return 1;
		}
		set_nonblock_cloexec (fd);
		serve_request (fd);
		close (fd);
	}
}

static const char *
forwarded_socket (void)
{
	const char *path = getenv ("XZILE_CLIPBOARD_SOCKET");
	return remote () && path != NULL && *path != '\0' ? path : NULL;
}

static bool
forward (const char *path, const char *text, size_t len, char **result, size_t *size)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	if (strlen (path) >= sizeof addr.sun_path || len > MAX_CLIP_BYTES)
		return false;
	strcpy (addr.sun_path, path);
	int fd = socket (AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return false;
	set_nonblock_cloexec (fd);
	int64_t deadline = monotonic_ms () + 2000;
	uint32_t header = htonl (result != NULL ? UINT32_MAX : (uint32_t) len);
	bool ok = connect (fd, (struct sockaddr *) &addr, sizeof addr) == 0 &&
		transfer (fd, POLLOUT, &header, sizeof header, deadline) &&
		transfer (fd, POLLOUT, (void *) text, len, deadline) &&
		transfer (fd, POLLIN, &header, sizeof header, deadline);
	if (ok && result != NULL) {
		*size = ntohl (header);
		*result = read_text (fd, *size, deadline);
		ok = *result != NULL;
	} else if (ok)
		ok = header == 0;
	close (fd);
	return ok;
}

static void
remember (const char *text, size_t len)
{
	free (last_text);
	last_text = xmalloc (len + 1);
	memcpy (last_text, text, len);
	last_text[len] = '\0';
	last_len = len;
}

static void
send_osc52 (const char *text, size_t len)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	if (len > MAX_CLIP_BYTES)
		return;
	StrBuf sb;
	sb_init (&sb);
	sb_add (&sb, "\033]52;c;");
	for (size_t i = 0; i < len; i += 3) {
		unsigned v = (unsigned char) text[i] << 16;
		if (i + 1 < len)
			v |= (unsigned char) text[i + 1] << 8;
		if (i + 2 < len)
			v |= (unsigned char) text[i + 2];
		sb_addc (&sb, digits[v >> 18 & 63]);
		sb_addc (&sb, digits[v >> 12 & 63]);
		sb_addc (&sb, i + 1 < len ? digits[v >> 6 & 63] : '=');
		sb_addc (&sb, i + 2 < len ? digits[v & 63] : '=');
	}
	sb_add (&sb, "\a");
	term_write_raw (sb.s, sb.len);
	free (sb.s);
}

/* The kill ring text has changed; it goes to the clipboard once the
   command finishes, so that consecutive kills make one copy. */
void
clipboard_changed (void)
{
	pending = true;
}

void
clipboard_flush (void)
{
	if (!pending)
		return;
	pending = false;
	if (kill_ring_text == NULL || !enabled ())
		return;
	EstrView es = estr_view (kill_ring_text);
	const char *path = forwarded_socket ();
	if (path != NULL) {
		/* The Mac may have copied something else even if we repeat a copy. */
		if (!forward (path, es.text, es.len, NULL, NULL))
			minibuf_write ("Clipboard copy failed; text kept in kill ring");
		return;
	}
	if (last_text != NULL && last_len == es.len && memcmp (last_text, es.text, es.len) == 0)
		return;
	remember (es.text, es.len);
	if (term_clipboard_set (es.text, es.len))
		return;
	const char *const *argv = local_command (false);
	if (argv == NULL || process_run (argv, NULL, es.text, es.len, NULL, NULL) != 0)
		send_osc52 (es.text, es.len);
}

/* Text another program has put on the clipboard since we last looked,
   or NULL. */
char *
clipboard_fetch (size_t *len)
{
	clipboard_flush ();
	if (!enabled ())
		return NULL;
	const char *path = forwarded_socket ();
	if (path != NULL) {
		char *copy;
		if (!forward (path, NULL, 0, &copy, len)) {
			minibuf_write ("Clipboard unavailable; using kill ring");
			return NULL;
		}
		if (*len != 0)
			return copy;
		free (copy);
		return NULL;
	}
	size_t n;
	char *text = term_clipboard_get (&n);
	if (text == NULL) {
		const char *const *argv = local_command (true);
		if (argv == NULL)
			return NULL;
		StrBuf out;
		sb_init (&out);
		if (process_run (argv, NULL, NULL, 0, &out, NULL) != 0) {
			free (out.s);
			return NULL;
		}
		text = out.s;
		n = out.len;
	}
	if (n == 0 || (last_text != NULL && last_len == n && memcmp (last_text, text, n) == 0)) {
		free (text);
		return NULL;
	}
	remember (text, n);
	*len = n;
	return text;
}
