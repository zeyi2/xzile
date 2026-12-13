/* Shared storage for bookmarks and saved locations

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

#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define STATE_LOCK_WAIT 2000
#define MAX_STATE_FIELD 4096
#define STATE_PATH "~/" STATE_DIR "/%s"

void
state_add_field (StrBuf *sb, const char *s)
{
	for (; s != NULL && *s != '\0'; s++)
		switch (*s) {
		case '\\': sb_add (sb, "\\\\"); break;
		case '\t': sb_add (sb, "\\t"); break;
		case '\n': sb_add (sb, "\\n"); break;
		case '\r': sb_add (sb, "\\r"); break;
		default: sb_addc (sb, *s);
		}
}

char *
state_dir (void)
{
	char *home = get_home_dir ();
	char *dir = path_join (home, STATE_DIR);
	free (home);
	return dir;
}

/* The state directory, created if need be; NULL, with `*why' set,
   if it cannot be, or is not private: a symbolic link, someone
   else's, or writable by others. */
static char *
private_state_dir (char **why)
{
	char *dir = state_dir ();
	struct stat st;
	if (mkdir (dir, 0700) != 0 && errno != EEXIST)
		*why = xasprintf ("cannot create ~/" STATE_DIR ": %s", strerror (errno));
	else if (lstat (dir, &st) != 0 || !S_ISDIR (st.st_mode) || st.st_uid != geteuid () ||
		 (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)
		*why = xstrdup ("~/" STATE_DIR " is not a private directory");
	else
		return dir;
	free (dir);
	return NULL;
}

/* Lock a separate file because rename replaces the data inode. Close the
   descriptor after the read/modify/write cycle to release the lock. */
int
state_lock (const StateFile *state, char **why)
{
	char *dir = private_state_dir (why);
	if (dir == NULL)
		return -1;
	char *path = xasprintf ("%s/%s.lock", dir, state->name);
	free (dir);
	int fd = open (path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
	free (path);
	if (fd < 0) {
		*why = xasprintf ("cannot open " STATE_PATH ".lock: %s", state->name, strerror (errno));
		return -1;
	}
	struct flock fl;
	memset (&fl, 0, sizeof fl);
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	int64_t until = monotonic_ms () + STATE_LOCK_WAIT;
	while (fcntl (fd, F_SETLK, &fl) != 0) {
		int e = errno;
		bool busy = e == EACCES || e == EAGAIN || e == EINTR;
		if (!busy || monotonic_ms () >= until) {
			*why = busy ? xasprintf ("another session kept " STATE_PATH " locked", state->name)
				: xasprintf ("cannot lock " STATE_PATH ".lock: %s", state->name, strerror (e));
			close (fd);
			return -1;
		}
		struct timespec ts = { 0, 20L * 1000 * 1000 };
		nanosleep (&ts, NULL);
	}
	return fd;
}

/* Decode a copy so the original remains available for change detection. */
static bool
parse_record (const StateFile *state, void *list, char *line, size_t len)
{
	char *fields[5] = { line }, *out = line;
	size_t n = 1;
	for (size_t i = 0; i < len; i++) {
		char c = line[i];
		if (c == '\t') {
			if (n == sizeof fields / sizeof fields[0])
				return false;
			*out++ = '\0';
			fields[n++] = out;
			continue;
		}
		if (c == '\0' || c == '\r' || out - fields[n - 1] == MAX_STATE_FIELD)
			return false;
		if (c == '\\') {
			switch (line[++i]) {
			case '\\': break;
			case 't': c = '\t'; break;
			case 'n': c = '\n'; break;
			case 'r': c = '\r'; break;
			default: return false;
			}
		}
		*out++ = c;
	}
	*out = '\0';
	return state->record (list, fields, n);
}

static char *
state_path (const StateFile *state)
{
	char *dir = state_dir ();
	char *file = path_join (dir, state->name);
	free (dir);
	return file;
}

/* Missing files are empty. Skip bad records, but never overwrite an
   unreadable file or one with an unknown version. The caller frees *text. */
bool
state_read (const StateFile *state, void *list, char **text, char **why)
{
	char *file = state_path (state);
	const char *reason = NULL;
	struct stat st;
	char *s = NULL;
	size_t len = 0;
	if (lstat (file, &st) != 0) {
		if (errno != ENOENT)
			reason = "not accessible";
	} else if (!S_ISREG (st.st_mode))
		reason = "not a regular file";
	else if (st.st_size > (off_t) state->max_size)
		reason = "too large";
	else if (!read_file (file, &s, &len))
		reason = "unreadable";
	else if (len > 0) {
		const char *end = s + len, *nl = memchr (s, '\n', len);
		size_t hlen = nl != NULL ? (size_t) (nl - s) : len;
		if (hlen != strlen (state->header) || memcmp (s, state->header, hlen) != 0)
			reason = "of another version of the format";
		else {
			size_t lineno = 1;
			for (const char *p = nl != NULL ? nl + 1 : end; p < end; lineno++) {
				const char *e = memchr (p, '\n', (size_t) (end - p));
				if (e == NULL)
					e = end;
				char *line = xstrndup (p, e - p);
				if (e > p && !parse_record (state, list, line, e - p))
					debug_log (state->log_category, "ignored line %zu of %s", lineno + 1, file);
				free (line);
				if (e == end)
					break;
				p = e + 1;
			}
		}
	}
	if (reason != NULL) {
		debug_log (state->log_category, "not replacing %s: it is %s", file, reason);
		if (why != NULL)
			*why = xasprintf (STATE_PATH " is %s", state->name, reason);
	}
	*text = s;
	free (file);
	return reason == NULL;
}

bool
state_write (const StateFile *state, const char *text, char **why)
{
	char *file = state_path (state);
	char *tmp = xasprintf ("%s.XXXXXX", file);
	bool ok = false;
	int fd = mkstemp (tmp);
	if (fd >= 0) {
		bool wrote = fchmod (fd, S_IRUSR | S_IWUSR) == 0 &&
			write_all (fd, text, strlen (text)) == 0 && fsync (fd) == 0;
		if (close (fd) == 0 && wrote && rename (tmp, file) == 0)
			ok = true;
		else {
			int e = errno;
			unlink (tmp);
			errno = e;
		}
	}
	if (!ok)
		*why = xasprintf ("cannot write " STATE_PATH ": %s", state->name, strerror (errno));
	free (tmp);
	free (file);
	return ok;
}
