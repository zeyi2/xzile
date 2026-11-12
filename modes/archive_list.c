/* Archive listings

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

/* Nothing here runs a program or touches a file, so that
   archive-test.c can check it all. Names are compared as the tools
   list them: their escapes leave slashes and dots alone. */

#include "archive.h"

#include <ctype.h>
#include <strings.h>

static const ArchiveType types[] = {
	{ ".tar", ARCHIVE_TAR, NULL },
	{ ".tar.gz", ARCHIVE_TAR, "-z" },
	{ ".tgz", ARCHIVE_TAR, "-z" },
	{ ".tar.bz2", ARCHIVE_TAR, "-j" },
	{ ".tbz2", ARCHIVE_TAR, "-j" },
	{ ".tbz", ARCHIVE_TAR, "-j" },
	{ ".tar.xz", ARCHIVE_TAR, "-J" },
	{ ".txz", ARCHIVE_TAR, "-J" },
	{ ".tar.zst", ARCHIVE_TAR, "--zstd" },
	{ ".tzst", ARCHIVE_TAR, "--zstd" },
	{ ".zip", ARCHIVE_ZIP, NULL },
	{ ".7z", ARCHIVE_7Z, NULL },
	{ ".rar", ARCHIVE_7Z, NULL },
};

const ArchiveType *
archive_type (const char *name)
{
	size_t n = strlen (name);
	for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
		size_t m = strlen (types[i].suffix);
		if (m < n && strcasecmp (name + n - m, types[i].suffix) == 0)
			return &types[i];
	}
	return NULL;
}


/* Reading listings. */

typedef struct {
	const char *s;
	size_t n;
} Field;

/* Split the first `n' blank-separated fields off `line'. Returns what
   follows the one space after them, or NULL if there is nothing. */
static const char *
split_fields (const char *line, Field *f, size_t n)
{
	const char *p = line;
	for (size_t i = 0; i < n; i++) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '\0')
			return NULL;
		f[i].s = p;
		while (*p != '\0' && *p != ' ' && *p != '\t')
			p++;
		f[i].n = (size_t) (p - f[i].s);
	}
	return *p == ' ' && p[1] != '\0' ? p + 1 : NULL;
}

static bool
parse_count (const char *s, size_t n, unsigned long long *out)
{
	unsigned long long v = 0;
	if (n == 0)
		return false;
	for (size_t i = 0; i < n; i++) {
		if (!isdigit ((unsigned char) s[i]) || v > (ULLONG_MAX - 9) / 10)
			return false;
		v = v * 10 + (unsigned long long) (s[i] - '0');
	}
	*out = v;
	return true;
}

/* The type of an entry whose mode, as ls shows it, starts with `c'. */
static char
mode_type (char c)
{
	return c == '-' || c == 'd' || c == 'l' || c == 'h' ? c : '?';
}

static ArchiveEntry *
add_entry (ArchiveList *l, char type, const char *mode, size_t mode_len, const char *date, size_t date_len,
	   unsigned long long size)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 64;
		l->v = xrealloc (l->v, l->cap * sizeof (ArchiveEntry));
	}
	ArchiveEntry *e = &l->v[l->n++];
	*e = (ArchiveEntry) { type, xstrndup (mode, mode_len), xstrndup (date, date_len), NULL, NULL, size, false };
	return e;
}

/* Set the name of `e', and for a link what it points to, from `rest':
   `name SEP target'. A link whose name or target holds SEP too cannot
   be told apart, and is unsafe. */
static void
set_name (ArchiveEntry *e, const char *rest, const char *sep)
{
	const char *at = sep != NULL ? strstr (rest, sep) : NULL;
	if (at != NULL && strstr (at + 1, sep) == NULL) {
		e->name = xstrndup (rest, (size_t) (at - rest));
		e->link = xstrdup (at + strlen (sep));
	} else {
		e->name = xstrdup (rest);
		e->unsafe = sep != NULL;
	}
}

/* Call `fn' on each line of `text', until it returns false. */
static bool
each_line (const char *text, ArchiveList *l, bool (*fn) (const char *line, ArchiveList *l, void *data),
	   void *data)
{
	bool ok = true;
	for (const char *p = text; ok && *p != '\0';) {
		size_t n = strcspn (p, "\n");
		char *line = xstrndup (p, n);
		ok = fn (line, l, data);
		free (line);
		p += n + (p[n] == '\n');
	}
	return ok;
}

/* Whether `f' is a mode as ls shows it, such as `-rw-r--r--'. */
static bool
is_mode (Field f)
{
	if (f.n != 10)
		return false;
	for (size_t i = 1; i < 10; i++)
		if (strchr ("rwxsStT-", f.s[i]) == NULL)
			return false;
	return true;
}

/* GNU:  -rw-r--r-- 1000/1000     5 2026-11-12 06:04 name
   BSD:  -rw-r--r--  0 1000   1000     5 Nov 12 06:04 name */
static bool
tar_line (const char *line, ArchiveList *l, void *data)
{
	(void) data;
	if (*line == '\0')
		return true;
	Field f[8];
	if (split_fields (line, f, 2) == NULL)
		return false;
	bool gnu = memchr (f[1].s, '/', f[1].n) != NULL;
	size_t nf = gnu ? 5 : 8, size_f = gnu ? 2 : 4, date_f = gnu ? 3 : 5;
	const char *rest = split_fields (line, f, nf);
	if (rest == NULL)
		return false;
	if (!is_mode (f[0]))
		return false;
	char type = mode_type (f[0].s[0]);
	unsigned long long size = 0;
	bool device = (f[0].s[0] == 'c' || f[0].s[0] == 'b') && memchr (f[size_f].s, ',', f[size_f].n) != NULL;
	if (!parse_count (f[size_f].s, f[size_f].n, &size) && !device)
		return false;
	const char *date_end = f[nf - 1].s + f[nf - 1].n;
	ArchiveEntry *e = add_entry (l, type, f[0].s, f[0].n, f[date_f].s, (size_t) (date_end - f[date_f].s), size);
	set_name (e, rest, type == 'l' ? " -> " : type == 'h' ? " link to " : NULL);
	return true;
}

bool
archive_parse_tar (const char *text, ArchiveList *l)
{
	return each_line (text, l, tar_line, NULL);
}

/* -rw-r--r--  3.0 unx     5 tx stor 20261112.060439 name, after the
   header lines and before the totals. */
static bool
zipinfo_line (const char *line, ArchiveList *l, void *data)
{
	(void) data;
	size_t digits = strspn (line, "0123456789");
	if (*line == '\0' || str_has_prefix (line, "Archive:") || str_has_prefix (line, "Zip file size:") ||
	    (digits > 0 && (str_has_prefix (line + digits, " file, ") || str_has_prefix (line + digits, " files, "))))
		return true;
	Field f[7];
	const char *rest = split_fields (line, f, 7);
	unsigned long long size;
	if (rest == NULL || !parse_count (f[3].s, f[3].n, &size))
		return false;

	/* Modes are as ls shows them for archives made on Unix, and in
	   another form for those made elsewhere, which hold no links. */
	char c = f[0].s[0];
	char type = str_has_suffix (rest, "/") || c == 'd' ? 'd' : c == 'l' ? 'l' :
		strchr ("pcbs", c) != NULL ? '?' : '-';
	char date[17];
	const char *d = f[6].s;
	size_t date_len = f[6].n;
	if (date_len == 15 && d[8] == '.') {
		snprintf (date, sizeof date, "%.4s-%.2s-%.2s %.2s:%.2s", d, d + 4, d + 6, d + 9, d + 11);
		d = date;
		date_len = strlen (date);
	}
	ArchiveEntry *e = add_entry (l, type, f[0].s, f[0].n, d, date_len, size);
	e->name = xstrdup (rest);
	return true;
}

bool
archive_parse_zipinfo (const char *text, ArchiveList *l)
{
	return each_line (text, l, zipinfo_line, NULL);
}

/* 7z l -slt lists the archive, then after a line of dashes one block
   of `Key = value' lines for each entry, a blank line after each. */
typedef struct {
	bool started;
	StrVec keys, values;
} SevenZip;

static const char *
block_value (const SevenZip *z, const char *key)
{
	for (size_t i = 0; i < z->keys.n; i++)
		if (strcmp (z->keys.v[i], key) == 0)
			return z->values.v[i];
	return NULL;
}

static bool
end_block (SevenZip *z, ArchiveList *l)
{
	const char *path = block_value (z, "Path");
	bool ok = z->keys.n == 0 || path != NULL;
	if (path != NULL) {
		const char *attr = block_value (z, "Attributes"), *folder = block_value (z, "Folder");
		const char *size_s = block_value (z, "Size"), *date = block_value (z, "Modified");
		const char *symlink = block_value (z, "Symbolic Link"), *hardlink = block_value (z, "Hard Link");
		attr = attr != NULL ? attr : "";
		/* Such as `A -rw-r--r--': DOS attributes, then a Unix mode. */
		const char *mode = strchr (attr, ' ');
		mode = mode != NULL && strlen (mode + 1) == 10 ? mode + 1 : NULL;
		char type = mode != NULL ? mode_type (mode[0]) : '-';
		if ((folder != NULL && strcmp (folder, "+") == 0) || attr[0] == 'D')
			type = 'd';
		if (symlink != NULL && *symlink != '\0')
			type = 'l';
		else if (hardlink != NULL && *hardlink != '\0')
			type = 'h';
		unsigned long long size = 0;
		if (size_s != NULL && *size_s != '\0' && !parse_count (size_s, strlen (size_s), &size))
			ok = false;
		mode = mode != NULL ? mode : attr;
		date = date != NULL ? date : "";
		ArchiveEntry *e = add_entry (l, type, mode, strlen (mode), date, MIN (strlen (date), 16), size);
		e->name = xstrdup (path);
		const char *target = type == 'l' ? symlink : type == 'h' ? hardlink : NULL;
		e->link = target != NULL && *target != '\0' ? xstrdup (target) : NULL;
	}
	sv_clear (&z->keys);
	sv_clear (&z->values);
	return ok;
}

static bool
sevenzip_line (const char *line, ArchiveList *l, void *data)
{
	SevenZip *z = data;
	if (!z->started) {
		z->started = strcmp (line, "----------") == 0;
		return true;
	}
	if (*line == '\0')
		return end_block (z, l);
	/* Any other line could be the rest of a name with a newline. */
	const char *eq = strstr (line, " = ");
	if (eq == NULL)
		return false;
	char *key = xstrndup (line, (size_t) (eq - line));
	sv_push (&z->keys, key);
	sv_push (&z->values, eq + 3);
	free (key);
	return true;
}

bool
archive_parse_7z (const char *text, ArchiveList *l)
{
	SevenZip z = { false, { NULL, 0, 0 }, { NULL, 0, 0 } };
	bool ok = each_line (text, l, sevenzip_line, &z) && end_block (&z, l) && z.started;
	sv_clear (&z.keys);
	sv_clear (&z.values);
	return ok;
}


/* Checking listings. */

bool
archive_name_safe (const char *name)
{
	if (*name == '/' || *name == '\0')
		return false;
	for (const char *p = name; *p != '\0';) {
		size_t n = strcspn (p, "/\\");
		if (n == 2 && p[0] == '.' && p[1] == '.')
			return false;
		p += n + (p[n] != '\0');
	}
	return true;
}

/* `name' without `.' and empty components, such as "a/b" for "./a//b/". */
static char *
normalize (const char *name)
{
	StrBuf sb;
	sb_init (&sb);
	for (const char *p = name; *p != '\0';) {
		size_t n = strcspn (p, "/");
		if (n > 0 && !(n == 1 && *p == '.')) {
			if (sb.len > 0)
				sb_addc (&sb, '/');
			sb_addn (&sb, p, n);
		}
		p += n + (p[n] != '\0');
	}
	return sb_take (&sb);
}

bool
archive_link_safe (const char *name, const char *target)
{
	if (target == NULL)
		return true;	/* Not listed: checked once extracted. */
	if (*target == '\0' || *target == '/')
		return false;
	/* How deep the link is: the directories on the way to it. */
	char *norm = normalize (name);
	long depth = *norm != '\0' ? 0 : -1;
	for (const char *p = norm; *p != '\0'; p++)
		depth += *p == '/';
	free (norm);
	if (depth < 0)
		return false;
	for (const char *p = target; *p != '\0';) {
		size_t n = strcspn (p, "/");
		if (n == 2 && p[0] == '.' && p[1] == '.') {
			if (--depth < 0)
				return false;
		} else if (n > 0 && !(n == 1 && *p == '.'))
			depth++;
		p += n + (p[n] != '\0');
	}
	return true;
}

/* Whether some part of `p' (a path, from its component `p') but the
   last names a file: that is, more than `.' and slashes follow. */
static bool
more_follows (const char *p)
{
	for (; *p != '\0';) {
		size_t n = strcspn (p, "/");
		if (n > 0 && !(n == 1 && *p == '.'))
			return true;
		p += n + (p[n] != '\0');
	}
	return false;
}

bool
archive_link_through (const char *name, const char *target, bool (*is_link) (const char *path, void *data),
		      void *data)
{
	char *norm = normalize (name);
	char *slash = strrchr (norm, '/');
	StrBuf path;
	sb_init (&path);
	if (slash != NULL)
		sb_addn (&path, norm, (size_t) (slash - norm));
	free (norm);
	bool through = false;
	for (const char *p = target; !through && *p != '\0';) {
		size_t n = strcspn (p, "/");
		const char *next = p + n + (p[n] != '\0');
		if (n == 2 && p[0] == '.' && p[1] == '.') {
			char *up = strrchr (path.s, '/');
			path.len = up != NULL ? (size_t) (up - path.s) : 0;
			path.s[path.len] = '\0';
		} else if (n > 0 && !(n == 1 && *p == '.')) {
			if (path.len > 0)
				sb_addc (&path, '/');
			sb_addn (&path, p, n);
			through = more_follows (next) && is_link (path.s, data);
		}
		p = next;
	}
	sb_free (&path);
	return through;
}

enum { SEEN = 1, SEEN_AGAIN = 2, SYMLINK = 4 };

static bool
listed_link (const char *path, void *data)
{
	return ((intptr_t) map_get (data, path) & SYMLINK) != 0;
}

/* Whether a directory on the way to `name' is a symbolic link in the
   archive, which the entry would be written through. */
static bool
through_link (Map *names, const char *name)
{
	char *norm = normalize (name);
	bool found = false;
	for (const char *p = strchr (norm, '/'); !found && p != NULL; p = strchr (p + 1, '/')) {
		char *dir = xstrndup (norm, (size_t) (p - norm));
		found = ((intptr_t) map_get (names, dir) & SYMLINK) != 0;
		free (dir);
	}
	free (norm);
	return found;
}

void
archive_check (ArchiveList *l)
{
	Map *names = map_new ();
	char **norms = xmalloc ((l->n ? l->n : 1) * sizeof (char *));
	for (size_t i = 0; i < l->n; i++) {
		norms[i] = normalize (l->v[i].name);
		intptr_t flags = (intptr_t) map_get (names, norms[i]);
		flags |= (flags & SEEN ? SEEN_AGAIN : SEEN) | (l->v[i].type == 'l' ? SYMLINK : 0);
		map_set (names, norms[i], (void *) flags);
	}

	char *top = NULL;
	bool single = true, top_is_dir = false;
	l->files = l->unsafe = 0;
	l->total = 0;
	for (size_t i = 0; i < l->n; i++) {
		ArchiveEntry *e = &l->v[i];
		intptr_t flags = (intptr_t) map_get (names, norms[i]);
		e->unsafe = e->unsafe || !archive_name_safe (e->name) || e->type == '?' ||
			(e->type == 'l' && (!archive_link_safe (e->name, e->link) ||
					    (e->link != NULL && archive_link_through (e->name, e->link, listed_link, names)))) ||
			(e->type == 'h' && (e->link == NULL || !archive_name_safe (e->link) ||
					    through_link (names, e->link))) ||
			through_link (names, norms[i]) || (flags & (SEEN_AGAIN | SYMLINK)) == (SEEN_AGAIN | SYMLINK);
		l->unsafe += e->unsafe;
		if (e->type != 'd')
			l->files++;
		l->total = e->size > ULLONG_MAX - l->total ? ULLONG_MAX : l->total + e->size;

		const char *norm = norms[i];
		if (*norm == '\0')	/* The archive's own `./'. */
			continue;
		size_t k = strcspn (norm, "/");
		if (top == NULL)
			top = xstrndup (norm, k);
		else if (strlen (top) != k || strncmp (top, norm, k) != 0)
			single = false;
		if (norm[k] == '/' || e->type == 'd')
			top_is_dir = true;
		else
			single = false;	/* The top is not a directory. */
	}
	free (l->top);
	l->top = single && top_is_dir ? top : NULL;
	if (l->top == NULL)
		free (top);

	/* Extracted as its top directory, which is moved, an archive's links
	   must not point out of that. */
	for (size_t i = 0, k = l->top != NULL ? strlen (l->top) : 0; l->top != NULL && i < l->n; i++) {
		ArchiveEntry *e = &l->v[i];
		const char *inner = norms[i][k] == '/' ? norms[i] + k + 1 : "";
		if (e->type == 'l' && !e->unsafe && !archive_link_safe (inner, e->link)) {
			e->unsafe = true;
			l->unsafe++;
		}
	}

	for (size_t i = 0; i < l->n; i++)
		free (norms[i]);
	free (norms);
	map_free (names, NULL);
}

void
archive_list_free (ArchiveList *l)
{
	for (size_t i = 0; i < l->n; i++) {
		free (l->v[i].mode);
		free (l->v[i].date);
		free (l->v[i].name);
		free (l->v[i].link);
	}
	free (l->v);
	free (l->top);
	*l = (ArchiveList) { NULL, 0, 0, 0, 0, 0, NULL };
}

bool
archive_parse_size (const char *s, unsigned long long *n)
{
	size_t digits = strspn (s, "0123456789");
	const char *units = "KMGT", *u = s[digits] != '\0' ? strchr (units, toupper ((unsigned char) s[digits])) : NULL;
	if (!parse_count (s, digits, n) || (s[digits] != '\0' && (u == NULL || s[digits + 1] != '\0')))
		return false;
	for (const char *p = units; u != NULL && p <= u; p++) {
		if (*n > ULLONG_MAX / 1024)
			return false;
		*n *= 1024;
	}
	return true;
}
