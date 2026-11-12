/* Archive mode: listing, extracting and creating archives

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

/* The work is done by tar, unzip and zip, or 7z, run without a shell.
   An archive is extracted only if its listing shows nothing unsafe, and
   with the user's say-so if it is big; into a new directory beside it,
   checked again once extracted, then moved into place under a name not
   taken: the archive's one top directory, or one named after it. */

#include "archive.h"

#include <dirent.h>
#include <errno.h>
#include <locale.h>
#include <unistd.h>
#include <sys/stat.h>

#define HEADER_LINES 2

struct Archive {
	char *path;		/* Absolute. */
	const ArchiveType *type;
	ArchiveList list;
	size_t name_col;	/* The column where names start. */
};

static Binding *archive_map;

void
archive_free (Buffer *bp)
{
	if (bp->archive != NULL) {
		free (bp->archive->path);
		archive_list_free (&bp->archive->list);
		free (bp->archive);
		bp->archive = NULL;
	}
}


/* Running the tools. */

/* The program for archives of `tool', or NULL if none is installed. */
static const char *
find_tool (enum ArchiveTool tool, bool create)
{
	static const char *const tar[] = { "tar", NULL }, *const unzip[] = { "unzip", NULL };
	static const char *const zip[] = { "zip", NULL }, *const sevenzip[] = { "7z", "7zz", "7za", NULL };
	const char *const *names = tool == ARCHIVE_TAR ? tar : tool == ARCHIVE_ZIP ? (create ? zip : unzip) : sevenzip;
	for (; *names != NULL; names++) {
		char *path = process_find_program (*names);
		free (path);
		if (path != NULL)
			return *names;
	}
	return NULL;
}

/* Run `argv' in `dir' (or here if NULL); false if it fails, with why in
   `*error' (to free). Options in the environment could have the tools
   write outside the directory or overwrite files, as UNZIP=-: or
   TAR_OPTIONS=--absolute-names, so they are cleared; dates are listed
   in English, and names in the editor's character set. */
static bool
run (const char *dir, const char *const *argv, StrBuf *out, char **error)
{
	const char *ctype = setlocale (LC_CTYPE, NULL);
	char *lc_ctype = xasprintf ("LC_CTYPE=%s", ctype != NULL ? ctype : "C");
	const char *const env[] = {
		"LC_ALL=", "LC_TIME=C", lc_ctype, "TAR_OPTIONS=", "UNZIP=", "UNZIPOPT=", "ZIPINFO=",
		"ZIPINFOOPT=", "ZIP=", "ZIPOPT=", NULL
	};
	StrBuf discard, err;
	sb_init (&discard);
	sb_init (&err);
	int status = process_run_in (dir, argv, env, NULL, 0, out != NULL ? out : &discard, &err);
	free (lc_ctype);
	if (status != 0) {
		/* The first line said is the likeliest to say why. */
		const char *s = err.s + strspn (err.s, "\n");
		size_t n = strcspn (s, "\n");
		*error = n > 0 ? xstrndup (s, n)
			: status < 0 ? xasprintf ("%s could not be run", argv[0])
			: xasprintf ("%s failed with status %d", argv[0], status);
	}
	sb_free (&discard);
	sb_free (&err);
	return status == 0;
}

/* unzip and 7z take `*', `?' and `[' in the name of an archive as a
   pattern, even after `--': such an archive is given to them as a link
   in a directory of its own. */
typedef struct {
	char *dir;		/* The directory, or NULL if there is no link. */
	char *path;		/* What to give the tool. */
} Alias;

static bool
alias_make (const char *path, const ArchiveType *type, Alias *a)
{
	a->dir = NULL;
	a->path = xstrdup (path);
	if (type->tool == ARCHIVE_TAR || strpbrk (path, "*?[\\") == NULL)
		return true;
	const char *tmp = getenv ("TMPDIR");
	char *dir = xasprintf ("%s/xzile-archive.XXXXXX", tmp != NULL && *tmp != '\0' ? tmp : "/tmp");
	if (mkdtemp (dir) == NULL) {
		free (dir);
		return false;
	}
	free (a->path);
	a->dir = dir;
	a->path = xasprintf ("%s/archive%s", dir, type->suffix);
	if (symlink (path, a->path) != 0) {
		int saved = errno;
		rmdir (dir);
		errno = saved;
		return false;
	}
	return true;
}

static void
alias_free (Alias *a)
{
	if (a->dir != NULL) {
		unlink (a->path);
		rmdir (a->dir);
		free (a->dir);
	}
	free (a->path);
}

/* Read the listing of the archive `path' into `l'; false with why in
   `*error' (to free) if it cannot be. */
static bool
read_list (const char *path, const ArchiveType *type, ArchiveList *l, char **error)
{
	const char *prog = find_tool (type->tool, false);
	if (prog == NULL) {
		*error = xstrdup (type->tool == ARCHIVE_TAR ? "tar is not installed" :
				  type->tool == ARCHIVE_ZIP ? "unzip is not installed" : "7z is not installed");
		return false;
	}
	Alias a;
	if (!alias_make (path, type, &a)) {
		*error = xstrdup (strerror (errno));
		return false;
	}
	/* -P: as the archive has them, or GNU tar hides a leading `../' of
	   hard links' targets. */
	const char *const tar[] = { prog, "-t", "-v", "-P", "--numeric-owner", "-f", a.path, NULL };
	const char *const zip[] = { prog, "-Z", "-s", "-T", "--", a.path, NULL };
	const char *const sevenzip[] = { prog, "l", "-slt", "--", a.path, NULL };
	const char *const *argv = type->tool == ARCHIVE_TAR ? tar : type->tool == ARCHIVE_ZIP ? zip : sevenzip;
	StrBuf out;
	sb_init (&out);
	bool ok = run (NULL, argv, &out, error);
	alias_free (&a);
	if (ok) {
		ok = type->tool == ARCHIVE_TAR ? archive_parse_tar (out.s, l) :
			type->tool == ARCHIVE_ZIP ? archive_parse_zipinfo (out.s, l) : archive_parse_7z (out.s, l);
		if (!ok)
			*error = xasprintf ("%s listed it in a way not understood", prog);
	}
	sb_free (&out);
	if (ok)
		archive_check (l);
	else
		archive_list_free (l);
	return ok;
}


/* The listing buffer. */

/* The name `path', an archive of `type', is extracted under if it has
   no one top directory: its name without the suffix. */
static char *
archive_stem (const char *path, const ArchiveType *type)
{
	char *base = path_basename (path);
	base[strlen (base) - strlen (type->suffix)] = '\0';
	if (strcmp (base, ".") == 0 || strcmp (base, "..") == 0) {
		free (base);
		base = xstrdup ("archive");
	}
	return base;
}
static char *
make_listing (const Archive *a, size_t *name_col)
{
	const ArchiveList *l = &a->list;
	size_t wm = 1, ws = 1, wd = 1;
	for (size_t i = 0; i < l->n; i++) {
		char size[32];
		wm = MAX (wm, strlen (l->v[i].mode));
		ws = MAX (ws, (size_t) snprintf (size, sizeof size, "%llu", l->v[i].size));
		wd = MAX (wd, strlen (l->v[i].date));
	}

	StrBuf sb;
	sb_init (&sb);
	char total[32];
	format_size (l->total, total, sizeof total);
	sb_addf (&sb, "  %s:\n", a->path);
	sb_addf (&sb, "  %zu file%s, %s in all; ", l->files, l->files == 1 ? "" : "s", total);
	if (l->unsafe > 0)
		sb_addf (&sb, "%zu unsafe, marked `!', so Z will not extract it\n", l->unsafe);
	else if (l->top != NULL)
		sb_addf (&sb, "Z extracts its directory %s/; q quits\n", l->top);
	else {
		char *stem = archive_stem (a->path, a->type);
		sb_addf (&sb, "Z extracts it into a new directory %s/; q quits\n", stem);
		free (stem);
	}

	/* Mark, mode, size, date, name. */
	*name_col = 2 + wm + 1 + ws + 1 + wd + 1;
	for (size_t i = 0; i < l->n; i++) {
		const ArchiveEntry *e = &l->v[i];
		sb_addf (&sb, "%c %-*s %*llu %-*s %s", e->unsafe ? '!' : ' ', (int) wm, e->mode, (int) ws, e->size,
			 (int) wd, e->date, e->name);
		if (e->link != NULL)
			sb_addf (&sb, e->type == 'h' ? " link to %s" : " -> %s", e->link);
		sb_addc (&sb, '\n');
	}
	return sb_take (&sb);
}

/* Put the listing of `bp' in it, with point on the same line. */
static void
fill_listing (Buffer *bp)
{
	size_t line = buffer_offset_to_line (bp, buffer_pt (bp));
	char *text = make_listing (bp->archive, &bp->archive->name_col);
	bp->readonly = false;
	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_cstr (text));
	free (text);
	bp->readonly = true;
	bp->modified = false;

	buffer_goto_offset (bp, 0);
	if (bp->archive->list.n > 0) {
		buffer_move_line (bp, (long) MIN (MAX (line, HEADER_LINES), HEADER_LINES + bp->archive->list.n - 1));
		buffer_goto_offset (bp, buffer_line_o (bp) + bp->archive->name_col);
	}
	thisflag |= FLAG_NEED_RESYNC;
}

static int
archive_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o, size_t len, int start_state,
		   const char **face_names)
{
	(void) mode;
	(void) start_o;
	(void) start_state;
	for (size_t i = 0; i < len; i++)
		face_names[i] = NULL;
	if (bp->archive == NULL)
		return SYNTAX_STATE_NORMAL;
	if (line_idx == 0) {
		for (size_t i = 2; i < len; i++)
			face_names[i] = FACE_FONT_LOCK_TYPE;
		return SYNTAX_STATE_NORMAL;
	}
	const ArchiveList *l = &bp->archive->list;
	size_t nc = bp->archive->name_col;
	if (line_idx < HEADER_LINES || line_idx - HEADER_LINES >= l->n || len <= nc)
		return SYNTAX_STATE_NORMAL;

	const ArchiveEntry *e = &l->v[line_idx - HEADER_LINES];
	const char *face = e->unsafe ? FACE_ERROR : e->type == 'd' ? FACE_FONT_LOCK_FUNCTION_NAME :
		e->type == 'l' || e->type == 'h' ? FACE_FONT_LOCK_KEYWORD : NULL;
	if (e->unsafe)
		face_names[0] = FACE_ERROR;
	for (size_t i = nc; i < MIN (len, nc + strlen (e->name)); i++)
		face_names[i] = face;
	return SYNTAX_STATE_NORMAL;
}

static const Mode archive_mode = { "Archive", archive_scan_line, NULL, NULL, 0 };

static void
init_archive_map (void)
{
	if (archive_map != NULL)
		return;
	archive_map = keymap_new ();
	keymap_bind (archive_map, "n", "next-line");
	keymap_bind (archive_map, "p", "previous-line");
	keymap_bind (archive_map, "g", "archive-revert");
	keymap_bind (archive_map, "Z", "archive-extract");
	keymap_bind (archive_map, "q", "quit-window");
}

/* The kind of archive `path' is, from its name, or NULL. */
static const ArchiveType *
type_of (const char *path)
{
	char *base = path_basename (path);
	const ArchiveType *type = archive_type (base);
	free (base);
	return type;
}

Buffer *
archive_visit (const char *filename)
{
	const ArchiveType *type = type_of (filename);
	if (type == NULL || !file_is_regular (filename) || find_tool (type->tool, false) == NULL)
		return NULL;
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp->archive != NULL && strcmp (bp->archive->path, filename) == 0)
			return bp;

	ArchiveList l = { NULL, 0, 0, 0, 0, 0, NULL };
	char *error;
	if (!read_list (filename, type, &l, &error)) {
		minibuf_error ("Cannot list %s: %s", filename, error);
		free (error);
		return NULL;
	}

	init_archive_map ();
	Buffer *bp = buffer_new (NULL);
	char *base = path_basename (filename);
	bp->name = buffer_unique_name (base);
	free (base);
	free (bp->dir);
	bp->dir = path_dirname (filename);
	bp->archive = xzalloc (sizeof (Archive));
	bp->archive->path = xstrdup (filename);
	bp->archive->type = type;
	bp->archive->list = l;
	bp->nosave = true;
	bp->noundo = true;
	bp->keymap = archive_map;
	buffer_set_highlighter (bp, &archive_mode);
	fill_listing (bp);
	recentf_add (filename);
	return bp;
}


/* Files. */

/* Remove `path', and all in it for a directory, whatever its modes. */
static void
remove_tree (const char *path)
{
	struct stat st;
	if (lstat (path, &st) != 0)
		return;
	if (!S_ISDIR (st.st_mode)) {
		unlink (path);
		return;
	}
	chmod (path, (st.st_mode & 07777) | S_IRWXU);
	DIR *dp = opendir (path);
	if (dp != NULL) {
		struct dirent *d;
		while ((d = readdir (dp)) != NULL)
			if (strcmp (d->d_name, ".") != 0 && strcmp (d->d_name, "..") != 0) {
				char *p = path_join (path, d->d_name);
				remove_tree (p);
				free (p);
			}
		closedir (dp);
	}
	rmdir (path);
}

/* Make a directory in `parent' called `name', or if that is taken
   `name-2', `name-3'...: making it is what claims the name. Returns its
   path, or NULL with errno set. */
static char *
claim_dir (const char *parent, const char *name)
{
	for (unsigned i = 1; i <= 1000; i++) {
		char *n = i == 1 ? xstrdup (name) : xasprintf ("%s-%u", name, i);
		char *path = path_join (parent, n);
		free (n);
		if (mkdir (path, 0777) == 0)
			return path;
		int saved = errno;
		free (path);
		if (saved != EEXIST) {
			errno = saved;
			return NULL;
		}
	}
	errno = EEXIST;
	return NULL;
}

/* A new directory in `dir', private to us until renamed, or NULL with
   errno set. */
static char *
make_staging (const char *dir, const char *what)
{
	char *path = xasprintf ("%s/.xzile-%s-XXXXXX", dir, what);
	if (mkdtemp (path) == NULL) {
		free (path);
		return NULL;
	}
	return path;
}

/* Whether `path' is `dir' or in it. */
static bool
path_in (const char *path, const char *dir)
{
	size_t n = strlen (dir);
	return strncmp (path, dir, n) == 0 && (path[n] == '\0' || path[n] == '/');
}


/* Extracting. */

/* What was extracted, as found on disk. */
typedef struct {
	const char *root;
	Map *inodes;		/* Files with other names, by "dev:ino". */
	unsigned long long size;	/* Of the files, each counted once. */
	char *bad;		/* The first thing that is not safe, or NULL. */
	const char *why;
} Tree;

typedef struct {
	nlink_t nlink;
	size_t seen;
	char *name;
} Inode;

static void
inode_free (void *p)
{
	Inode *ino = p;
	free (ino->name);
	free (ino);
}

static bool
tree_link (const char *path, void *data)
{
	const Tree *t = data;
	char *p = path_join (t->root, path);
	struct stat st;
	bool link = lstat (p, &st) == 0 && S_ISLNK (st.st_mode);
	free (p);
	return link;
}

static void
tree_bad (Tree *t, const char *name, const char *why)
{
	if (t->bad == NULL) {
		t->bad = xstrdup (name);
		t->why = why;
	}
}

/* Check the directory `rel' of the tree (relative to it, "" for the
   top): every link points inside, through no other link, and there is
   nothing but files, directories and links. False if it cannot be
   read. */
static bool
check_tree (Tree *t, const char *rel)
{
	char *dir = *rel != '\0' ? path_join (t->root, rel) : xstrdup (t->root);
	DIR *dp = opendir (dir);
	free (dir);
	if (dp == NULL)
		return false;
	bool ok = true;
	struct dirent *d;
	while (ok && t->bad == NULL && (d = readdir (dp)) != NULL) {
		if (strcmp (d->d_name, ".") == 0 || strcmp (d->d_name, "..") == 0)
			continue;
		char *name = *rel != '\0' ? path_join (rel, d->d_name) : xstrdup (d->d_name);
		char *path = path_join (t->root, name);
		struct stat st;
		if (lstat (path, &st) != 0)
			ok = false;
		else if (S_ISDIR (st.st_mode))
			ok = check_tree (t, name);
		else if (S_ISREG (st.st_mode)) {
			if (st.st_nlink <= 1)
				t->size += (unsigned long long) st.st_size;
			else {
				char *key = xasprintf ("%llu:%llu", (unsigned long long) st.st_dev,
						       (unsigned long long) st.st_ino);
				Inode *ino = map_get (t->inodes, key);
				if (ino == NULL) {
					ino = xzalloc (sizeof (Inode));
					ino->nlink = st.st_nlink;
					ino->name = xstrdup (name);
					map_set (t->inodes, key, ino);
					t->size += (unsigned long long) st.st_size;
				}
				ino->seen++;
				free (key);
			}
		} else if (S_ISLNK (st.st_mode)) {
			char target[4096];
			ssize_t n = readlink (path, target, sizeof target - 1);
			if (n < 0)
				ok = false;
			else {
				target[n] = '\0';
				if (!archive_link_safe (name, target) || archive_link_through (name, target, tree_link, t))
					tree_bad (t, name, "links outside");
			}
		} else
			tree_bad (t, name, "is not a file, directory or link");
		free (path);
		free (name);
	}
	int saved = errno;
	closedir (dp);
	errno = saved;
	return ok;
}

/* Check what was extracted into `root' from an archive listed as `l'. */
static bool
check_extracted (const char *root, const ArchiveList *l, char **error)
{
	Tree t = { root, map_new (), 0, NULL, NULL };
	bool ok = check_tree (&t, "");
	if (!ok)
		*error = xasprintf ("cannot read what was extracted: %s", strerror (errno));
	MapIter it;
	map_iter_init (&it);
	const char *key;
	void *val;
	while (ok && t.bad == NULL && map_iter_next (t.inodes, &it, &key, &val)) {
		const Inode *ino = val;
		if (ino->seen < ino->nlink)
			tree_bad (&t, ino->name, "is linked to a file outside");
	}
	if (ok && t.bad != NULL) {
		*error = xasprintf ("`%s' %s", t.bad, t.why);
		ok = false;
	} else if (ok && t.size > l->total) {
		*error = xstrdup ("it held more than it listed");
		ok = false;
	}
	free (t.bad);
	map_free (t.inodes, inode_free);
	return ok;
}

/* The limit the variable `name' sets, false if it sets none; or
   UINT64_MAX with an error if it is not understood. */
static bool
get_limit (const char *name, unsigned long long *limit)
{
	const char *s = get_variable (name);
	if (s == NULL || strcmp (s, "nil") == 0)
		return false;
	if (!archive_parse_size (s, limit)) {
		minibuf_error ("Invalid value of %s: %s", name, s);
		*limit = ULLONG_MAX;
		return false;
	}
	return true;
}

/* Ask whether to extract `base' though it is over a limit; 1 to go on,
   0 if not, -1 if cancelled. */
static int
confirm_limits (const char *base, const ArchiveList *l)
{
	unsigned long long max_size, max_entries;
	bool size_set = get_limit ("archive-max-size", &max_size);
	if (!size_set && max_size == ULLONG_MAX)
		return 0;
	bool entries_set = get_limit ("archive-max-entries", &max_entries);
	if (!entries_set && max_entries == ULLONG_MAX)
		return 0;
	int ans = 1;
	if (size_set && l->total > max_size) {
		char total[32], max[32];
		format_size (l->total, total, sizeof total);
		format_size (max_size, max, sizeof max);
		ans = minibuf_read_yesno ("%s would extract %s, more than archive-max-size (%s); extract anyway? (yes or no) ",
					  base, total, max);
	}
	if (ans == 1 && entries_set && l->n > max_entries)
		ans = minibuf_read_yesno ("%s holds %zu entries, more than archive-max-entries (%llu); extract anyway? (yes or no) ",
					  base, l->n, max_entries);
	return ans;
}


/* Whether the only thing in `dir' is the directory `name'. */
static bool
holds_only_dir (const char *dir, const char *name)
{
	DIR *dp = opendir (dir);
	if (dp == NULL)
		return false;
	size_t n = 0;
	bool found = false;
	struct dirent *d;
	while ((d = readdir (dp)) != NULL)
		if (strcmp (d->d_name, ".") != 0 && strcmp (d->d_name, "..") != 0) {
			n++;
			found = found || strcmp (d->d_name, name) == 0;
		}
	closedir (dp);
	char *path = path_join (dir, name);
	struct stat st;
	bool is_dir = lstat (path, &st) == 0 && S_ISDIR (st.st_mode);
	free (path);
	return n == 1 && found && is_dir;
}

/* Extract the archive `path' (absolute) beside it. Returns false if it
   was not, having said why. */
static bool
extract (const char *path)
{
	char *base = path_basename (path);
	const ArchiveType *type = archive_type (base);
	if (type == NULL) {
		minibuf_error ("%s is not an archive", base);
		free (base);
		return false;
	}

	ArchiveList l = { NULL, 0, 0, 0, 0, 0, NULL };
	char *error = NULL, *staging = NULL, *parent = path_dirname (path), *dest = NULL;
	bool ok = false;
	if (!read_list (path, type, &l, &error)) {
		minibuf_error ("Cannot list %s: %s", base, error);
		goto done;
	}
	if (l.unsafe > 0) {
		size_t i = 0;
		while (!l.v[i].unsafe)
			i++;
		minibuf_error ("Not extracting %s: %zu unsafe entr%s, such as `%s'", base, l.unsafe,
			       l.unsafe == 1 ? "y" : "ies", l.v[i].name);
		goto done;
	}
	int ans = confirm_limits (base, &l);
	if (ans < 0) {
		funcall ("keyboard-quit");
		goto done;
	} else if (ans == 0) {
		if (!minibuf_showing_error ())
			minibuf_error ("Not extracted");
		goto done;
	}

	const char *prog = find_tool (type->tool, false);
	staging = make_staging (parent, "extract");
	if (staging == NULL) {
		minibuf_error ("Cannot extract into %s: %s", parent, strerror (errno));
		goto done;
	}
	Alias a;
	if (!alias_make (path, type, &a)) {
		minibuf_error ("Cannot extract %s: %s", base, strerror (errno));
		goto done;
	}
	const char *const tar[] = { prog, "-x", "--no-same-owner", "--no-same-permissions", "-f", a.path, NULL };
	const char *const zip[] = { prog, "-q", "-n", "--", a.path, NULL };
	const char *const sevenzip[] = { prog, "x", "-bd", "-aos", "--", a.path, NULL };
	const char *const *argv = type->tool == ARCHIVE_TAR ? tar : type->tool == ARCHIVE_ZIP ? zip : sevenzip;
	bool ran = run (staging, argv, NULL, &error);
	alias_free (&a);
	/* What is moved into place is checked: the top directory, if that is
	   all there is, or everything. */
	bool by_top = ran && l.top != NULL && holds_only_dir (staging, l.top);
	char *from = by_top ? path_join (staging, l.top) : xstrdup (staging);
	if (!ran || !check_extracted (from, &l, &error)) {
		minibuf_error ("Cannot extract %s: %s; nothing was extracted", base, error);
		free (from);
		goto done;
	}

	if (by_top)
		dest = claim_dir (parent, l.top);
	else {
		char *stem = archive_stem (path, type);
		dest = claim_dir (parent, stem);
		free (stem);
		mode_t mask = umask (0);
		umask (mask);
		chmod (staging, 0777 & ~mask);
	}
	if (dest == NULL || rename (from, dest) != 0) {
		int saved = errno;
		if (dest != NULL)
			rmdir (dest);
		minibuf_error ("Cannot extract %s: %s", base, strerror (saved));
	} else {
		char *name = path_basename (dest);
		minibuf_write ("Extracted %s into %s/", base, name);
		free (name);
		ok = true;
	}
	free (from);

done:
	if (staging != NULL)
		remove_tree (staging);
	free (staging);
	free (dest);
	free (parent);
	free (error);
	free (base);
	archive_list_free (&l);
	return ok;
}


/* Creating. */

/* Make the archive `target' (absolute) of the files `paths', which are
   in one directory. Returns false if it was not, having said why. */
static bool
compress (const StrVec *paths, const char *target)
{
	char *tbase = path_basename (target), *tdir = path_dirname (target);
	char *dir = path_dirname (paths->v[0]), *staging = NULL, *tmp = NULL, *error = NULL;
	const ArchiveType *type = archive_type (tbase);
	const char *prog = type != NULL ? find_tool (type->tool, true) : NULL;
	const char **argv = NULL;
	bool ok = false;
	struct stat st;

	if (type == NULL || strcmp (type->suffix, ".rar") == 0) {
		minibuf_error ("Cannot tell what archive to make of `%s': name it .zip, .tar.gz, .tar.bz2, .tar.xz or .7z",
			       tbase);
		goto done;
	}
	if (prog == NULL) {
		minibuf_error ("Cannot make %s: %s is not installed", tbase,
			       type->tool == ARCHIVE_TAR ? "tar" : type->tool == ARCHIVE_ZIP ? "zip" : "7z");
		goto done;
	}
	for (size_t i = 0; i < paths->n; i++) {
		char *d = path_dirname (paths->v[i]);
		bool same = strcmp (d, dir) == 0;
		free (d);
		if (!same) {
			minibuf_error ("The files to compress must be in one directory");
			goto done;
		}
		if (path_in (target, paths->v[i])) {
			minibuf_error ("Cannot compress `%s' into itself", paths->v[i]);
			goto done;
		}
	}
	if (lstat (target, &st) == 0) {
		if (S_ISDIR (st.st_mode)) {
			minibuf_error ("%s is a directory", target);
			goto done;
		}
		int ans = minibuf_read_yesno ("File `%s' exists; overwrite? (yes or no) ", target);
		if (ans < 0) {
			funcall ("keyboard-quit");
			goto done;
		} else if (ans == 0) {
			minibuf_error ("Not compressed");
			goto done;
		}
	}

	/* Written beside the target under a name of our own, which no tool
	   takes as a pattern, and renamed over it when complete. */
	staging = make_staging (tdir, "compress");
	if (staging == NULL) {
		minibuf_error ("Cannot write in %s: %s", tdir, strerror (errno));
		goto done;
	}
	tmp = xasprintf ("%s/archive%s", staging, type->suffix);
	argv = xmalloc ((paths->n + 10) * sizeof (char *));
	size_t n = 0;
	argv[n++] = prog;
	if (type->tool == ARCHIVE_TAR) {
		argv[n++] = "-c";
		if (type->filter != NULL)
			argv[n++] = type->filter;
		argv[n++] = "-f";
		argv[n++] = tmp;
	} else if (type->tool == ARCHIVE_ZIP) {
		/* Links kept as links, and no patterns in names. */
		argv[n++] = "-q";
		argv[n++] = "-r";
		argv[n++] = "-y";
		argv[n++] = "-nw";
		argv[n++] = tmp;
	} else {
		argv[n++] = "a";
		argv[n++] = "-bd";
		argv[n++] = "-snl";
		argv[n++] = "-spd";
		argv[n++] = tmp;
	}
	argv[n++] = "--";
	char **names = xmalloc ((paths->n ? paths->n : 1) * sizeof (char *));
	for (size_t i = 0; i < paths->n; i++)
		argv[n++] = names[i] = path_basename (paths->v[i]);
	argv[n] = NULL;
	ok = run (dir, argv, NULL, &error);
	for (size_t i = 0; i < paths->n; i++)
		free (names[i]);
	free (names);
	if (!ok)
		minibuf_error ("Cannot make %s: %s", tbase, error);
	else if (rename (tmp, target) != 0) {
		minibuf_error ("Cannot write %s: %s", target, strerror (errno));
		ok = false;
	} else if (paths->n == 1) {
		char *name = path_basename (paths->v[0]);
		minibuf_write ("Compressed %s into %s", name, tbase);
		free (name);
	} else
		minibuf_write ("Compressed %zu files into %s", paths->n, tbase);

done:
	if (staging != NULL)
		remove_tree (staging);
	free (argv);
	free (tmp);
	free (staging);
	free (error);
	free (dir);
	free (tdir);
	free (tbase);
	return ok;
}


/* Commands. */

/* Read a file name with `prompt', starting at `initial' (a file, or a
   directory if `is_dir'); NULL if cancelled, with the reason given. */
static char *
read_path (const char *prompt, const char *initial, bool is_dir)
{
	char *name = minibuf_read_filename ("%s", initial, is_dir ? NULL : "", prompt);
	if (name == NULL) {
		funcall ("keyboard-quit");
		return NULL;
	}
	char *path = name[0] != '\0' ? expand_path (name) : NULL;
	free (name);
	if (path == NULL)
		minibuf_error ("No file name given");
	return path;
}

/* Re-read Dired's listing, which an archive was made or extracted in. */
static void
refresh_dired (void)
{
	if (cur_bp->dired != NULL)
		funcall ("dired-revert");
}

static bool
F_archive_extract (long uniarg, Args *args)
{
	(void) uniarg;
	if (remote_refuse (cur_bp, "archive-extract"))
		return false;
	StrVec paths = { NULL, 0, 0 };
	const char *arg = args_poll (args);
	if (arg != NULL) {
		char *path = expand_path (arg);
		if (path == NULL) {
			minibuf_error ("%s: No such file", arg);
			return false;
		}
		sv_push (&paths, path);
		free (path);
	} else if (cur_bp->archive != NULL)
		sv_push (&paths, cur_bp->archive->path);
	else if (cur_bp->dired != NULL) {
		if (!dired_target_files (cur_bp, &paths))
			return false;
	} else {
		char *path = read_path ("Extract archive: ", cur_bp->dir, true);
		if (path == NULL)
			return false;
		sv_push (&paths, path);
		free (path);
	}

	bool ok = true;
	for (size_t i = 0; ok && i < paths.n; i++) {
		if (!file_is_regular (paths.v[i])) {
			minibuf_error ("%s: No such file", paths.v[i]);
			ok = false;
		} else
			ok = extract (paths.v[i]);
	}
	if (ok && paths.n > 1)
		minibuf_write ("Extracted %zu archives", paths.n);
	sv_clear (&paths);
	refresh_dired ();
	return ok;
}

static bool
F_archive_compress (long uniarg, Args *args)
{
	(void) uniarg;
	if (remote_refuse (cur_bp, "archive-compress"))
		return false;
	const char *target_arg = args_poll (args), *file_arg = args_poll (args);
	StrVec paths = { NULL, 0, 0 };
	if (file_arg != NULL || cur_bp->dired == NULL) {
		char *path = file_arg != NULL ? expand_path (file_arg)
			: read_path ("Compress file: ", cur_bp->filename != NULL ? cur_bp->filename : cur_bp->dir,
				     cur_bp->filename == NULL);
		if (path == NULL)
			return false;
		/* As Dired names it: without a trailing slash. */
		size_t len = strlen (path);
		while (len > 1 && path[len - 1] == '/')
			path[--len] = '\0';
		sv_push (&paths, path);
		free (path);
		struct stat st;
		if (lstat (paths.v[0], &st) != 0) {
			minibuf_error ("%s: %s", paths.v[0], strerror (errno));
			sv_clear (&paths);
			return false;
		}
	} else if (!dired_target_files (cur_bp, &paths))
		return false;

	char *target;
	if (target_arg != NULL)
		target = expand_path (target_arg);
	else {
		char *dir = path_dirname (paths.v[0]);
		char *base = path_basename (paths.n == 1 ? paths.v[0] : dir);
		char *initial = xasprintf ("%s/%s.tar.gz", strcmp (dir, "/") == 0 ? "" : dir, base);
		char *prompt = paths.n == 1 ? xasprintf ("Compress %s to: ", strrchr (paths.v[0], '/') + 1)
			: xasprintf ("Compress %zu files to: ", paths.n);
		target = read_path (prompt, initial, false);
		free (prompt);
		free (initial);
		free (base);
		free (dir);
	}
	bool ok = target != NULL && compress (&paths, target);
	free (target);
	sv_clear (&paths);
	refresh_dired ();
	return ok;
}

static bool
F_archive_revert (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Archive *a = cur_bp->archive;
	if (a == NULL) {
		minibuf_error ("Buffer is not in Archive mode");
		return false;
	}
	ArchiveList l = { NULL, 0, 0, 0, 0, 0, NULL };
	char *error;
	if (!read_list (a->path, a->type, &l, &error)) {
		minibuf_error ("Cannot list %s: %s", a->path, error);
		free (error);
		return false;
	}
	archive_list_free (&a->list);
	a->list = l;
	fill_listing (cur_bp);
	return true;
}

void
archive_mode_init (void)
{
	lisp_func_new ("archive-extract", F_archive_extract, true,
		       "Extract the archive visited, the files marked or at point in Dired,\n"
		       "or the archive named, beside it.\n"
		       "An archive with one top directory is extracted as that directory;\n"
		       "another, into a new directory named after the archive.  Nothing is\n"
		       "overwritten: a name already taken gets `-2', `-3'... after it.\n"
		       "An archive whose listing has absolute names, `..', links pointing\n"
		       "outside or devices is not extracted; one bigger than\n"
		       "`archive-max-size' or `archive-max-entries' is, if you say so.");
	lisp_func_new ("archive-compress", F_archive_compress, true,
		       "Compress files into an archive, of the kind its name says: .zip,\n"
		       ".tar, .tar.gz, .tgz, .tar.bz2, .tar.xz, .tar.zst or .7z.\n"
		       "In Dired, the files are those marked, or the one at point; elsewhere,\n"
		       "or given FILE, the one named.  Asks before overwriting an archive.");
	lisp_func_new ("archive-revert", F_archive_revert, true,
		       "List the archive visited again.");
}
