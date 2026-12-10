/* Editor session persistence (layout, buffers, and unsaved drafts)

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

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SESSION_MAGIC "xzile-session 1"
#define AUTOSAVE_INTERVAL_MS 3000

static char *session_name = NULL;
static bool session_ready = false;
static bool session_restoring = false;
static bool session_saving = false;
static uint64_t last_saved_fp = 0;
static bool have_saved_fp = false;
static int64_t last_save_ms = 0;

static char *
sanitize_name (const char *name)
{
	if (name == NULL || name[0] == '\0')
		return NULL;
	StrBuf sb;
	sb_init (&sb);
	for (const unsigned char *p = (const unsigned char *) name; *p != '\0'; p++) {
		if (isalnum (*p) || *p == '-' || *p == '_' || *p == '.')
			sb_addc (&sb, (char) *p);
		else
			sb_addc (&sb, '_');
	}
	char *out = sb_take (&sb);
	if (out[0] == '\0' || strcmp (out, ".") == 0 || strcmp (out, "..") == 0) {
		free (out);
		return NULL;
	}
	return out;
}

void
session_set_name (const char *name)
{
	free (session_name);
	session_name = sanitize_name (name);
}

const char *
session_get_name (void)
{
	return session_name;
}

bool
session_active (void)
{
	return session_name != NULL;
}

bool
session_is_ready (void)
{
	return session_name != NULL && session_ready;
}

static char *
session_dir (void)
{
	if (session_name == NULL)
		return NULL;
	char *home = get_home_dir ();
	char *d1 = path_join (home, "." PACKAGE ".d");
	char *d2 = path_join (d1, "sessions");
	char *d3 = path_join (d2, session_name);
	free (home);
	free (d1);
	free (d2);
	return d3;
}

static bool
ensure_session_dir (char **out_dir)
{
	if (session_name == NULL)
		return false;
	char *home = get_home_dir ();
	char *d1 = path_join (home, "." PACKAGE ".d");
	char *d2 = path_join (d1, "sessions");
	char *d3 = path_join (d2, session_name);
	free (home);
	bool ok = (mkdir (d1, 0700) == 0 || errno == EEXIST) &&
		  (mkdir (d2, 0700) == 0 || errno == EEXIST) &&
		  (mkdir (d3, 0700) == 0 || errno == EEXIST);
	free (d1);
	free (d2);
	if (!ok) {
		free (d3);
		return false;
	}
	*out_dir = d3;
	return true;
}

static void
sb_add_escaped (StrBuf *sb, const char *s)
{
	if (s == NULL)
		return;
	for (const char *p = s; *p != '\0'; p++) {
		switch (*p) {
		case '\\': sb_add (sb, "\\\\"); break;
		case '\t': sb_add (sb, "\\t"); break;
		case '\n': sb_add (sb, "\\n"); break;
		case '\r': sb_add (sb, "\\r"); break;
		default:   sb_addc (sb, *p); break;
		}
	}
}

static char *
unescape_field (const char *s)
{
	StrBuf sb;
	sb_init (&sb);
	for (const char *p = s; *p != '\0'; p++) {
		if (*p == '\\' && p[1] != '\0') {
			p++;
			switch (*p) {
			case 't': sb_addc (&sb, '\t'); break;
			case 'n': sb_addc (&sb, '\n'); break;
			case 'r': sb_addc (&sb, '\r'); break;
			default:  sb_addc (&sb, *p); break;
			}
		} else
			sb_addc (&sb, *p);
	}
	return sb_take (&sb);
}

static const char *
eol_tag (const char *eol)
{
	if (eol == eol_crlf)
		return "crlf";
	if (eol == eol_cr)
		return "cr";
	return "lf";
}

static const char *
eol_from_tag (const char *tag)
{
	if (strcmp (tag, "crlf") == 0)
		return eol_crlf;
	if (strcmp (tag, "cr") == 0)
		return eol_cr;
	return eol_lf;
}

static bool
write_all (int fd, const char *data, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = write (fd, data + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		off += (size_t) n;
	}
	return true;
}

static bool
write_atomic_file (const char *path, const char *data, size_t len)
{
	char *tmp = xstrcat3 (path, ".tmp", "");
	int fd = open (tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		free (tmp);
		return false;
	}
	bool ok = write_all (fd, data, len);
	if (close (fd) != 0)
		ok = false;
	if (ok) {
		if (rename (tmp, path) != 0) {
			unlink (tmp);
			ok = false;
		}
	} else
		unlink (tmp);
	free (tmp);
	return ok;
}

static bool
write_buffer_draft (const char *path, const Buffer *bp)
{
	char *tmp = xstrcat3 (path, ".tmp", "");
	int fd = open (tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		free (tmp);
		return false;
	}
	EstrView pre = buffer_pre_point (bp);
	EstrView post = buffer_post_point (bp);
	bool ok = write_all (fd, pre.text, pre.len) && write_all (fd, post.text, post.len);
	if (close (fd) != 0)
		ok = false;
	if (ok) {
		if (rename (tmp, path) != 0) {
			unlink (tmp);
			ok = false;
		}
	} else
		unlink (tmp);
	free (tmp);
	return ok;
}

/* Classify a buffer for session persistence. Returns NULL if the buffer
   should be skipped (internal/transient/unsupported). */
static const char *
buffer_session_kind (const Buffer *bp)
{
	if (bp == NULL)
		return NULL;
	if (bp->amp != NULL || bp->amp_thread != NULL || bp->compilation != NULL ||
	    bp->html != NULL || bp->preview != NULL || bp->archive != NULL)
		return NULL;
	if (bp->todo != NULL)
		return "todo";
	if (bp->mail != NULL)
		return mail_is_index (bp) ? "mail" : NULL;
	if (bp->magit != NULL) {
		if (magit_buffer_is_transient (bp) || bp->remote != NULL)
			return NULL;
		return magit_directory (bp) != NULL ? "magit" : NULL;
	}
	if (bp->dired != NULL) {
		if (bp->remote != NULL)
			return NULL;
		return dired_directory (bp) != NULL ? "dired" : NULL;
	}
	if (bp->shell != NULL) {
		if (bp->remote != NULL)
			return NULL;
		return "shell";
	}
	if (bp->filename != NULL)
		return "file";
	if (bp->remote != NULL && bp->remote_path != NULL)
		return "remote";
	if (strcmp (bp->name, "*scratch*") == 0)
		return "scratch";
	if (!bp->temporary && !bp->nosave)
		return "scratch";
	return NULL;
}

static bool
buffer_needs_draft (const Buffer *bp, const char *kind)
{
	if (strcmp (kind, "scratch") == 0)
		return true;
	if (strcmp (kind, "file") == 0)
		return bp->modified || !file_exists (bp->filename);
	if (strcmp (kind, "remote") == 0)
		return bp->modified;
	return false;
}

/* Compute a fast state fingerprint to avoid redundant disk writes on autosave. */
static uint64_t
session_fingerprint (void)
{
	uint64_t h = 1469598103934665603ULL;
	#define MIX(v) do { h ^= (uint64_t) (v); h *= 1099511628211ULL; } while (0)
	MIX (layout_generation ());
	if (cur_wp != NULL) {
		MIX (cur_wp->id);
		MIX (window_o (cur_wp));
		MIX (cur_wp->topdelta);
	}
	for (Window *wp = head_wp; wp != NULL; wp = wp->next) {
		MIX (wp->id);
		MIX ((uintptr_t) wp->bp);
		MIX (window_o (wp));
		MIX (wp->topdelta);
		MIX (wp->start_column);
	}
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next) {
		MIX ((uintptr_t) bp);
		MIX (bp->changes);
		MIX (bp->modified ? 1 : 0);
		MIX (bp->readonly ? 1 : 0);
		MIX (buffer_pt (bp));
	}
	#undef MIX
	return h;
}

typedef struct {
	Buffer **v;
	size_t n;
} BufTable;

static long
buftable_index (const BufTable *bt, const Buffer *bp)
{
	for (size_t i = 0; i < bt->n; i++)
		if (bt->v[i] == bp)
			return (long) i;
	return -1;
}

static void
serialize_winnode (StrBuf *sb, const WinNode *n, const BufTable *bt)
{
	if (n == NULL)
		return;
	if (n->is_leaf) {
		Window *wp = n->wp;
		long bidx = buftable_index (bt, wp->bp);
		int is_cur = (wp == cur_wp) ? 1 : 0;
		sb_addf (sb, "L\t%ld\t%d\t%zu\t%zu\t%zu\n",
			 bidx, is_cur, window_o (wp), wp->topdelta, wp->start_column);
	} else {
		sb_addf (sb, "S\t%c\t%.6f\n",
			 n->kind == SPLIT_ROWS ? 'R' : 'C', n->ratio);
		serialize_winnode (sb, n->left_or_top, bt);
		serialize_winnode (sb, n->right_or_bottom, bt);
	}
}

static void
prune_stale_drafts (const char *dir, const bool *keep_draft, size_t nbufs)
{
	DIR *dp = opendir (dir);
	if (dp == NULL)
		return;
	struct dirent *de;
	while ((de = readdir (dp)) != NULL) {
		if (!str_has_prefix (de->d_name, "draft-"))
			continue;
		long idx = -1;
		bool keep = false;
		if (parse_long (de->d_name + 6, &idx) && idx >= 0 && (size_t) idx < nbufs)
			keep = keep_draft[idx];
		if (!keep) {
			char *p = path_join (dir, de->d_name);
			unlink (p);
			free (p);
		}
	}
	closedir (dp);
}

bool
session_save (void)
{
	if (session_name == NULL || session_restoring || session_saving)
		return false;
	if (head_bp == NULL || root_node == NULL)
		return false;

	session_saving = true;
	char *dir = NULL;
	if (!ensure_session_dir (&dir)) {
		session_saving = false;
		return false;
	}

	/* Collect persistable buffers (newest/MRU first, then reverse on save
	   so restoring preserves MRU order). */
	size_t cap = 16, nbufs = 0;
	Buffer **bufs = xmalloc (cap * sizeof (Buffer *));
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next) {
		if (buffer_session_kind (bp) == NULL)
			continue;
		if (nbufs == cap) {
			cap *= 2;
			bufs = xrealloc (bufs, cap * sizeof (Buffer *));
		}
		bufs[nbufs++] = bp;
	}

	/* Reverse so index 0 is oldest and index nbufs-1 is most recent. */
	for (size_t i = 0; i < nbufs / 2; i++) {
		Buffer *tmp = bufs[i];
		bufs[i] = bufs[nbufs - 1 - i];
		bufs[nbufs - 1 - i] = tmp;
	}

	bool *keep_draft = xzalloc (nbufs > 0 ? nbufs : 1);
	StrBuf manifest;
	sb_init (&manifest);
	sb_add (&manifest, SESSION_MAGIC "\n");

	for (size_t i = 0; i < nbufs; i++) {
		Buffer *bp = bufs[i];
		const char *kind = buffer_session_kind (bp);
		const char *arg1 = "";
		const char *arg2 = "";

		if (strcmp (kind, "file") == 0) {
			arg1 = bp->filename != NULL ? bp->filename : "";
			arg2 = bp->dir != NULL ? bp->dir : "";
		} else if (strcmp (kind, "remote") == 0) {
			arg1 = bp->remote != NULL ? remote_label (bp->remote) : "";
			arg2 = bp->remote_path != NULL ? bp->remote_path : "";
		} else if (strcmp (kind, "dired") == 0) {
			arg1 = dired_directory (bp);
		} else if (strcmp (kind, "magit") == 0) {
			arg1 = magit_directory (bp);
		} else if (strcmp (kind, "shell") == 0) {
			const char *sd = shell_directory (bp);
			arg1 = (sd != NULL && sd[0] != '\0') ? sd : (bp->dir != NULL ? bp->dir : "");
		} else if (strcmp (kind, "scratch") == 0) {
			arg1 = bp->dir != NULL ? bp->dir : "";
		}

		bool has_draft = false;
		if (buffer_needs_draft (bp, kind)) {
			char *dname = xasprintf ("draft-%zu", i);
			char *dpath = path_join (dir, dname);
			has_draft = write_buffer_draft (dpath, bp);
			free (dpath);
			free (dname);
			keep_draft[i] = has_draft;
		}

		sb_addf (&manifest, "B\t%zu\t%s\t%d\t%d\t%d\t%zu\t%s\t",
			 i, kind, bp->modified ? 1 : 0, bp->readonly ? 1 : 0,
			 has_draft ? 1 : 0, buffer_pt (bp), eol_tag (buffer_eol (bp)));
		sb_add_escaped (&manifest, bp->name);
		sb_addc (&manifest, '\t');
		sb_add_escaped (&manifest, arg1);
		sb_addc (&manifest, '\t');
		sb_add_escaped (&manifest, arg2);
		sb_addc (&manifest, '\n');
	}

	BufTable bt = { bufs, nbufs };
	serialize_winnode (&manifest, root_node, &bt);

	char *state_path = path_join (dir, "state");
	bool ok = write_atomic_file (state_path, manifest.s, manifest.len);
	free (state_path);
	sb_free (&manifest);

	if (ok) {
		prune_stale_drafts (dir, keep_draft, nbufs);
		last_saved_fp = session_fingerprint ();
		have_saved_fp = true;
		last_save_ms = monotonic_ms ();
	}

	free (keep_draft);
	free (bufs);
	free (dir);
	session_saving = false;
	return ok;
}

void
session_enable_autosave (void)
{
	if (session_name == NULL)
		return;
	session_ready = true;
	if (!have_saved_fp && head_bp != NULL && root_node != NULL) {
		last_saved_fp = session_fingerprint ();
		have_saved_fp = true;
		last_save_ms = monotonic_ms ();
	}
}

void
session_after_command (void)
{
	if (session_name == NULL || !session_ready || session_restoring || session_saving)
		return;
	int64_t now = monotonic_ms ();
	if (have_saved_fp && now - last_save_ms < AUTOSAVE_INTERVAL_MS)
		return;
	uint64_t fp = session_fingerprint ();
	if (have_saved_fp && fp == last_saved_fp) {
		last_save_ms = now;
		return;
	}
	session_save ();
}

/*--------------------------------------------------------------------------
 * Restoration.
 *--------------------------------------------------------------------------*/

struct SavedTreeNode {
	bool is_leaf;
	enum SplitKind kind;
	double ratio;
	struct SavedTreeNode *left;
	struct SavedTreeNode *right;
	long buf_idx;
	bool is_current;
	size_t point;
	size_t topdelta;
	size_t start_column;
};

static void
saved_tree_free (struct SavedTreeNode *n)
{
	if (n == NULL)
		return;
	saved_tree_free (n->left);
	saved_tree_free (n->right);
	free (n);
}

static size_t
split_tabs (char *line, char **fields, size_t max_fields)
{
	size_t n = 0;
	char *p = line;
	while (n < max_fields) {
		fields[n++] = p;
		char *tab = strchr (p, '\t');
		if (tab == NULL)
			break;
		*tab = '\0';
		p = tab + 1;
	}
	return n;
}

static bool
parse_size_t (const char *s, size_t *out)
{
	long v;
	if (!parse_long (s, &v) || v < 0)
		return false;
	*out = (size_t) v;
	return true;
}

static struct SavedTreeNode *
parse_tree_lines (char **lines, size_t nlines, size_t *pos)
{
	while (*pos < nlines) {
		char *line = lines[*pos];
		if (line[0] == 'S' && line[1] == '\t') {
			(*pos)++;
			char *f[4];
			if (split_tabs (line, f, 4) < 3)
				return NULL;
			struct SavedTreeNode *n = xzalloc (sizeof (*n));
			n->is_leaf = false;
			n->kind = (f[1][0] == 'R') ? SPLIT_ROWS : SPLIT_COLS;
			char *end = NULL;
			double r = strtod (f[2], &end);
			if (end == f[2] || r < 0.05 || r > 0.95)
				r = 0.5;
			n->ratio = r;
			n->left = parse_tree_lines (lines, nlines, pos);
			n->right = parse_tree_lines (lines, nlines, pos);
			if (n->left == NULL || n->right == NULL) {
				saved_tree_free (n);
				return NULL;
			}
			return n;
		}
		if (line[0] == 'L' && line[1] == '\t') {
			(*pos)++;
			char *f[8];
			if (split_tabs (line, f, 8) < 6)
				return NULL;
			struct SavedTreeNode *n = xzalloc (sizeof (*n));
			n->is_leaf = true;
			long bidx = -1, is_cur = 0;
			parse_long (f[1], &bidx);
			parse_long (f[2], &is_cur);
			n->buf_idx = bidx;
			n->is_current = is_cur != 0;
			parse_size_t (f[3], &n->point);
			parse_size_t (f[4], &n->topdelta);
			parse_size_t (f[5], &n->start_column);
			return n;
		}
		(*pos)++;
	}
	return NULL;
}

static void
apply_draft_to_buffer (Buffer *bp, const char *data, size_t len, const char *eol, bool modified)
{
	bool was_ro = bp->readonly;
	bool was_noundo = bp->noundo;
	bp->readonly = false;
	bp->noundo = true;
	bp->text->eol = eol;
	buffer_goto_offset (bp, 0);
	size_t old_len = buffer_length (bp);
	buffer_replace_estr (bp, old_len, ev_of (data, len, eol));
	bp->noundo = was_noundo;
	bp->readonly = was_ro;
	bp->modified = modified;
	undo_free_all (bp);
}

static Buffer *
restore_one_buffer (const char *dir, size_t idx, const char *kind, bool modified, bool readonly,
		    bool has_draft, size_t point, const char *eol, const char *name,
		    const char *arg1, const char *arg2)
{
	char *draft_data = NULL;
	size_t draft_len = 0;
	if (has_draft) {
		char *dname = xasprintf ("draft-%zu", idx);
		char *dpath = path_join (dir, dname);
		if (!read_file (dpath, &draft_data, &draft_len)) {
			draft_data = NULL;
			draft_len = 0;
		}
		free (dpath);
		free (dname);
	}

	Buffer *bp = NULL;
	if (strcmp (kind, "file") == 0) {
		if (arg1[0] != '\0') {
			bp = find_file_noselect (arg1);
			if (bp == NULL && (draft_data != NULL || modified)) {
				/* New file not yet saved to disk: recreate buffer with filename. */
				bp = buffer_new (estr_new (eol));
				buffer_set_names (bp, arg1);
				if (arg2[0] != '\0' && file_is_dir (arg2)) {
					free (bp->dir);
					bp->dir = xstrdup (arg2);
				}
			}
			if (bp != NULL && draft_data != NULL)
				apply_draft_to_buffer (bp, draft_data, draft_len, eol, modified);
			if (bp != NULL) {
				bp->readonly = readonly;
				buffer_goto_offset (bp, MIN (point, buffer_length (bp)));
			}
		}
	} else if (strcmp (kind, "remote") == 0) {
		if (arg1[0] != '\0' && arg2[0] != '\0') {
			Remote *r = remote_parse (arg1);
			if (r != NULL && find_file_remote (r, arg2)) {
				bp = cur_bp;
				if (draft_data != NULL)
					apply_draft_to_buffer (bp, draft_data, draft_len, eol, modified);
				bp->readonly = readonly;
				buffer_goto_offset (bp, MIN (point, buffer_length (bp)));
			} else if (draft_data != NULL) {
				/* Remote unreachable right now: still recover the unsaved draft! */
				char *fallback_name = xasprintf ("%s (draft)", name);
				bp = create_auto_buffer (fallback_name);
				free (fallback_name);
				bp->temporary = false;
				bp->nosave = false;
				bp->needname = true;
				apply_draft_to_buffer (bp, draft_data, draft_len, eol, true);
				buffer_goto_offset (bp, MIN (point, buffer_length (bp)));
			}
		}
	} else if (strcmp (kind, "scratch") == 0) {
		if (strcmp (name, "*scratch*") == 0) {
			bp = buffer_find ("*scratch*");
			if (bp == NULL)
				bp = create_scratch_buffer ();
		} else {
			bp = buffer_find (name);
			if (bp == NULL) {
				bp = buffer_new (estr_new (eol));
				bp->name = buffer_unique_name (name);
				bp->needname = true;
			}
		}
		if (arg1[0] != '\0' && file_is_dir (arg1)) {
			free (bp->dir);
			bp->dir = xstrdup (arg1);
		}
		if (draft_data != NULL)
			apply_draft_to_buffer (bp, draft_data, draft_len, eol, modified);
		bp->readonly = readonly;
		buffer_goto_offset (bp, MIN (point, buffer_length (bp)));
	} else if (strcmp (kind, "dired") == 0) {
		if (arg1[0] != '\0' && file_is_dir (arg1) && dired (arg1)) {
			bp = cur_bp;
			buffer_goto_offset (bp, MIN (point, buffer_length (bp)));
		}
	} else if (strcmp (kind, "magit") == 0) {
		if (arg1[0] != '\0' && file_is_dir (arg1) && magit_status_in (NULL, arg1)) {
			bp = cur_bp;
			buffer_goto_offset (bp, MIN (point, buffer_length (bp)));
		}
	} else if (strcmp (kind, "todo") == 0) {
		if (funcall ("todo"))
			bp = cur_bp;
	} else if (strcmp (kind, "mail") == 0) {
		if (funcall ("mail"))
			bp = cur_bp;
	} else if (strcmp (kind, "shell") == 0) {
		const char *sdir = (arg1[0] != '\0' && file_is_dir (arg1)) ? arg1 : NULL;
		bp = terminal_restore_shell (name[0] != '\0' ? name : "*shell*", sdir);
	}

	free (draft_data);
	return bp;
}

typedef struct {
	Window *wp;
	size_t point;
} RestoredWinPt;

static void
restore_tree_node (WinNode *leaf, const struct SavedTreeNode *sn,
		   Buffer **bufs, size_t nbufs, Buffer *fallback_bp,
		   Window **want_cur, RestoredWinPt **pts, size_t *npts)
{
	if (sn->is_leaf) {
		Window *wp = leaf->wp;
		Buffer *bp = fallback_bp;
		if (sn->buf_idx >= 0 && (size_t) sn->buf_idx < nbufs && bufs[sn->buf_idx] != NULL)
			bp = bufs[sn->buf_idx];
		wp->bp = bp;
		wp->topdelta = sn->topdelta;
		wp->start_column = sn->start_column;
		size_t clamped = MIN (sn->point, buffer_length (bp));
		*pts = xrealloc (*pts, (*npts + 1) * sizeof (**pts));
		(*pts)[*npts].wp = wp;
		(*pts)[*npts].point = clamped;
		(*npts)++;
		if (sn->is_current)
			*want_cur = wp;
		return;
	}

	Window *w1 = leaf->wp;
	wm_split_raw (w1, sn->kind, sn->ratio);
	WinNode *split = find_leaf_for (w1)->parent;
	restore_tree_node (split->left_or_top, sn->left, bufs, nbufs, fallback_bp, want_cur, pts, npts);
	restore_tree_node (split->right_or_bottom, sn->right, bufs, nbufs, fallback_bp, want_cur, pts, npts);
}

bool
session_restore (void)
{
	if (session_name == NULL)
		return false;

	char *dir = session_dir ();
	if (dir == NULL)
		return false;
	char *state_path = path_join (dir, "state");
	char *raw = NULL;
	size_t raw_len = 0;
	if (!read_file (state_path, &raw, &raw_len)) {
		free (state_path);
		free (dir);
		return false;
	}
	free (state_path);

	/* Split into lines. */
	size_t nlines = 0, cap_lines = 32;
	char **lines = xmalloc (cap_lines * sizeof (char *));
	for (char *p = raw, *line; (line = strsep (&p, "\n")) != NULL;) {
		if (line[0] == '\0')
			continue;
		if (nlines == cap_lines) {
			cap_lines *= 2;
			lines = xrealloc (lines, cap_lines * sizeof (char *));
		}
		lines[nlines++] = line;
	}

	if (nlines == 0 || strcmp (lines[0], SESSION_MAGIC) != 0) {
		free (lines);
		free (raw);
		free (dir);
		return false;
	}

	session_restoring = true;

	/* First pass: restore all buffers. */
	size_t max_idx = 0;
	bool any_buf = false;
	for (size_t i = 1; i < nlines; i++) {
		if (lines[i][0] == 'B' && lines[i][1] == '\t') {
			long idx = -1;
			char *tab = strchr (lines[i] + 2, '\t');
			if (tab != NULL) {
				char *num = xstrndup (lines[i] + 2, (size_t) (tab - (lines[i] + 2)));
				if (parse_long (num, &idx) && idx >= 0 && (size_t) idx >= max_idx)
					max_idx = (size_t) idx + 1;
				free (num);
				any_buf = true;
			}
		}
	}

	Buffer **bufs = xzalloc ((max_idx > 0 ? max_idx : 1) * sizeof (Buffer *));
	size_t tree_start = nlines;
	for (size_t i = 1; i < nlines; i++) {
		if (lines[i][0] == 'S' || lines[i][0] == 'L') {
			tree_start = i;
			break;
		}
		if (lines[i][0] != 'B' || lines[i][1] != '\t')
			continue;
		char *f[12];
		size_t nf = split_tabs (lines[i], f, 12);
		if (nf < 11)
			continue;
		long idx = -1, mod = 0, ro = 0, has_draft = 0;
		size_t pt = 0;
		if (!parse_long (f[1], &idx) || idx < 0 || (size_t) idx >= max_idx)
			continue;
		parse_long (f[3], &mod);
		parse_long (f[4], &ro);
		parse_long (f[5], &has_draft);
		parse_size_t (f[6], &pt);
		const char *eol = eol_from_tag (f[7]);
		char *name = unescape_field (f[8]);
		char *arg1 = unescape_field (f[9]);
		char *arg2 = unescape_field (f[10]);

		Buffer *bp = restore_one_buffer (dir, (size_t) idx, f[2], mod != 0, ro != 0,
						 has_draft != 0, pt, eol, name, arg1, arg2);
		bufs[idx] = bp;

		free (name);
		free (arg1);
		free (arg2);
	}

	/* Parse window layout tree. */
	size_t pos = tree_start;
	struct SavedTreeNode *tree = parse_tree_lines (lines, nlines, &pos);

	/* Collapse any existing splits down to a single window before rebuilding. */
	while (head_wp != NULL && head_wp->next != NULL) {
		Window *victim = (head_wp == cur_wp) ? head_wp->next : head_wp;
		wm_delete (victim);
	}

	Buffer *fallback_bp = buffer_find ("*scratch*");
	if (fallback_bp == NULL)
		fallback_bp = head_bp != NULL ? head_bp : create_scratch_buffer ();

	bool restored = false;
	if (tree != NULL && root_node != NULL && root_node->is_leaf) {
		Window *want_cur = NULL;
		RestoredWinPt *pts = NULL;
		size_t npts = 0;

		restore_tree_node (root_node, tree, bufs, max_idx, fallback_bp, &want_cur, &pts, &npts);
		update_windows_geometry (0, 0, term_width (), get_main_window_height ());

		if (want_cur == NULL)
			want_cur = head_wp;

		/* Establish Window/Buffer invariants: cur_wp has saved_pt == NULL
		   and cur_bp == cur_wp->bp; all other windows store point in saved_pt. */
		cur_wp = want_cur;
		cur_bp = cur_wp->bp;
		for (size_t i = 0; i < npts; i++) {
			Window *wp = pts[i].wp;
			size_t pt = MIN (pts[i].point, buffer_length (wp->bp));
			marker_free (wp->saved_pt);
			wp->saved_pt = NULL;
			if (wp == cur_wp) {
				buffer_goto_offset (cur_bp, pt);
			} else {
				wp->saved_pt = xzalloc (sizeof (Marker));
				marker_move (wp->saved_pt, wp->bp, pt);
			}
		}
		for (Window *wp = head_wp; wp != NULL; wp = wp->next)
			window_resync (wp);

		free (pts);
		restored = true;
	} else if (any_buf) {
		/* No tree lines, still switch to the most recent restored buffer. */
		for (size_t i = max_idx; i-- > 0;)
			if (bufs[i] != NULL) {
				buffer_switch_to (bufs[i], true);
				restored = true;
				break;
			}
	}

	saved_tree_free (tree);
	free (bufs);
	free (lines);
	free (raw);
	free (dir);

	session_restoring = false;
	if (restored) {
		last_saved_fp = session_fingerprint ();
		have_saved_fp = true;
		last_save_ms = monotonic_ms ();
		thisflag |= FLAG_NEED_RESYNC;
	}
	return restored;
}

static bool
F_session_save (long uniarg, Args *args)
{
	(void) uniarg;
	char *arg = xstrdup_or_null (args_poll (args));
	if (arg != NULL && arg[0] != '\0')
		session_set_name (arg);
	free (arg);
	if (session_name == NULL) {
		minibuf_error ("No active session (start with --session NAME)");
		return false;
	}
	if (!session_save ()) {
		minibuf_error ("Failed to save session `%s'", session_name);
		return false;
	}
	minibuf_write ("Saved session `%s'", session_name);
	return true;
}

static bool
F_session_restore (long uniarg, Args *args)
{
	(void) uniarg;
	char *arg = xstrdup_or_null (args_poll (args));
	if (arg != NULL && arg[0] != '\0')
		session_set_name (arg);
	free (arg);
	if (session_name == NULL) {
		minibuf_error ("No active session (start with --session NAME)");
		return false;
	}
	if (!session_restore ()) {
		minibuf_error ("No saved session `%s'", session_name);
		return false;
	}
	minibuf_write ("Restored session `%s'", session_name);
	return true;
}

void
session_init (void)
{
	lisp_func_new ("session-save", F_session_save, true,
		       "Save the current window layout, buffers, and unsaved drafts.");
	lisp_func_new ("session-restore", F_session_restore, true,
		       "Restore the saved window layout, buffers, and unsaved drafts.");
}
