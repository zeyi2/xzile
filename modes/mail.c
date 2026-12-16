/* Mail mode: neomutt-inspired IMAP/SMTP email client for XZile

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

/* M-x mail (C-x m) opens *Mail*, a Dired-style email client backed by
   `xzile-mail' (IMAP/SMTP + local SQLite cache in ~/.xzile.d/mail.db).
   Pre-configured for Aliyun Enterprise Mail (zeyi2@nekoarch.cc), it syncs
   INBOX only by default and excludes noisy senders (github.com) server-side
   via IMAP UID SEARCH NOT FROM so no bandwidth or compute is wasted on them.

   Dired-native ergonomics in *Mail*:
   - Column 0 holds marks: `*' (marked) and `D' (flagged for deletion).
   - `n'/SPC/`C-n' and `p'/`C-p' move between messages, landing on the subject.
   - `m' marks, `d' flags for deletion, `u' unmarks, BACKSPACE unmarks backward,
     `U' unmarks all, `t' toggles marks, `%m'/`%d' mark/flag by regexp.
   - `x' deletes all `D'-flagged mail; `D' deletes `*'-marked (or current) mail;
     `N' toggles unread and `!' toggles star on marked (or current) mail;
     `k' hides marked/current lines (`g' restores); `w' copies to kill ring.
   - `RET'/`f'/`e' opens in this window, `o' opens in another window, `v'/TAB
     peeks in another window, `^' switches folders, `s' toggles sort/threads,
     `g' syncs (keeping marks), `+'/`c' composes, `r'/`R'/`F' reply/all/forward,
     `S' opens Account Setup, `?' shows help, and `q' buries *Mail*. */

#include "../src/xzile.h"
#include "../src/lsp.h"
#include "../src/tui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAIL_INDEX_BUF "*Mail*"
#define MAIL_VIEW_BUF "*Mail View*"
#define MAIL_COMPOSE_BUF "*Mail Compose*"
#define MAIL_SEP "--text follows this line--"
#define MAIL_MIN_WIDTH 54
#define MAIL_MAX_OUTPUT (16u << 20)

/* Modal TUI keys. */
#define MAIL_MODAL_KIND 0x4D
#define MAIL_MODAL_KEY(part, i) TUI_KEY (MAIL_MODAL_KIND, (uintptr_t) (part) * 256 + (uintptr_t) (i))
#define KEY_MAIL_SAVE (KBD_META | KBD_RET)
#define KEY_MAIL_TEST (KBD_META | 't')

enum MailBufKind {
	MB_INDEX = 0,
	MB_VIEW = 1,
	MB_COMPOSE = 2,
};

enum MailFilter {
	MF_ALL = 0,
	MF_UNREAD = 1,
	MF_STARRED = 2,
	MF_COUNT = 3,
};

typedef struct {
	long uid;
	char *message_id;
	char *in_reply_to;
	char *references;
	char *from_name;
	char *from_addr;
	char *to_addr;
	char *subject;
	long date_ts;
	char *date_raw;
	bool seen;
	bool flagged;
	bool answered;
	bool has_attachments;
	long size_bytes;
	char *snippet;
	bool body_fetched;
	int thread_depth;
	bool thread_last;
	int thread_size;
} MailSummary;

typedef struct {
	int idx;
	char *filename;
	char *content_type;
	long size_bytes;
} MailAttachment;

typedef struct {
	long uid;
	char *folder;
	char *message_id;
	char *in_reply_to;
	char *references;
	char *from_name;
	char *from_addr;
	char *to_addr;
	char *cc_addr;
	char *subject;
	long date_ts;
	char *date_raw;
	bool seen;
	bool flagged;
	bool answered;
	bool has_html;
	char *text_body;
	Map *folded;		/* Body offsets stay stable when earlier sections are hidden. */
	char *raw_headers;
	MailAttachment *atts;
	size_t natts;
} MailDetail;

/* Line metadata for *Mail* index. */
enum IndexLineKind {
	IL_HEADER = 0,
	IL_TOOLBAR,
	IL_RULE,
	IL_MSG,
	IL_INFO,
};

typedef struct {
	enum IndexLineKind kind;
	size_t msg_idx;		/* Index into index->msgs, for IL_MSG. */
	/* Byte spans within IL_MSG for precise syntax coloring. */
	size_t dot_start, dot_end;
	size_t flag_start, flag_end;
	size_t att_start, att_end;
	size_t sender_start, sender_end;
	size_t tree_start, tree_end;
	size_t subj_start, subj_end;
	size_t date_start, date_end;
} IndexLine;

/* Line metadata for *Mail View* reader. */
enum ViewLineKind {
	VL_BOX_TOP = 0,
	VL_BOX_ROW,
	VL_BOX_BOT,
	VL_TOOLBAR,
	VL_RAW_HDR,
	VL_BODY,
	VL_QUOTE1,
	VL_QUOTE2,
	VL_QUOTE3,
	VL_SIG,
	VL_HEADING,
	VL_DIFF_FILE,
	VL_DIFF_HUNK,
	VL_DIFF_ADD,
	VL_DIFF_DEL,
	VL_HR,
	VL_STATUS,
};

#define VIEW_MAX_LINKS 10
typedef struct {
	enum ViewLineKind kind;
	size_t diff_row;	/* Visible section heading, or zero outside a diff. */
	size_t body_offset;
	ListingLinks links;
	size_t key_start, key_end;	/* Header label inside box. */
	size_t val_start, val_end;	/* Header value inside box. */
	size_t badge_start, badge_end;	/* Star / unread badge on subject line. */
} ViewLine;

/* Unified Buffer->mail payload. */
struct Mail {
	enum MailBufKind kind;
	Buffer *bp;
	OffsetIndex rows;

	/* --- MB_INDEX state --- */
	char *email;
	char *folder;
	char *exclude_label;
	bool configured;
	enum MailFilter filter;
	char *query;
	bool threaded;
	long total_count;
	long unread_count;
	long starred_count;
	long last_sync;
	long low_uid;
	bool syncing;
	char *sync_status;
	MailSummary *msgs;
	size_t nmsgs;
	size_t width;
	IndexLine *ilines;
	ListingLinks toolbar;
	long last_selected_uid;
	Map *marks;		/* Decimal UID string -> (void *)(intptr_t)('*' or 'D'). */
	Map *killed;		/* Decimal UID string -> (void *) 1, hidden by `k' until `g'. */

	/* --- MB_VIEW state --- */
	MailDetail *detail;
	long loading_uid;
	char *loading_folder;
	bool show_raw_headers;
	bool loading_body;
	char *load_error;
	size_t vwidth;
	ViewLine *vlines;

	/* --- MB_COMPOSE state --- */
	char *in_reply_to;
	char *references;
	char *reply_folder;
	long reply_uid;
	bool sending;
};

enum MailJobKind {
	MJ_SYNC = 0,
	MJ_SYNC_OLDER,
	MJ_FETCH,
	MJ_FLAG,
	MJ_DELETE,
	MJ_SEND,
	MJ_FOLDERS,
};

typedef struct MailJob {
	struct MailJob *next;
	enum MailJobKind kind;
	Process *proc;
	StrBuf out;
	char *folder;
	long uid;
	char *extra;		/* e.g. flag name or temp file to clean up */
	Buffer *target_bp;	/* For MJ_SEND: compose buffer to close on success */
} MailJob;

static Mail *mail_index_view = NULL;
static Mail *mail_reader_view = NULL;
static MailJob *mail_jobs = NULL;

static Binding *mail_index_map = NULL;
static Binding *mail_view_map = NULL;
static Binding *mail_compose_map = NULL;

static int64_t last_spinner_ms = 0;

/* Forward declarations. */
static void mail_index_load_local (Mail *mv, bool keep_uid);
static void mail_index_render (Mail *mv, long keep_uid);
static void mail_view_render (Mail *vv);
enum MailOpenMode { MO_SAME_WINDOW = 0, MO_OTHER_WINDOW = 1, MO_PEEK = 2 };
static bool mail_open_message (const char *folder, long uid, enum MailOpenMode mode);
static bool mail_start_sync (Mail *mv, bool older);
static bool mail_open_setup_modal (void);
static void mail_show_help_modal (void);
static bool mail_open_compose (const char *to, const char *cc, const char *subject,
			       const char *body, const char *in_reply_to, const char *references,
			       const char *reply_folder, long reply_uid);

/*--------------------------------------------------------------------------
 * Helper lookup & subprocess execution
 *--------------------------------------------------------------------------*/

static bool
file_is_exec (const char *path)
{
	return path != NULL && access (path, X_OK) == 0;
}

static char *
mail_find_helper (bool report_error)
{
	char *p = process_find_helper ("mail-program");
	if (p != NULL)
		return p;

	/* Development / test fallback: look in <exe_dir>/../scripts/xzile-mail or ./scripts/xzile-mail. */
	char self[4096];
	ssize_t n = readlink ("/proc/self/exe", self, sizeof self - 1);
	if (n > 0) {
		self[n] = '\0';
		char *dir = path_dirname (self);
		char *parent = path_dirname (dir);
		char *cand = path_join (parent, "scripts/xzile-mail");
		free (dir);
		free (parent);
		if (file_is_exec (cand))
			return cand;
		free (cand);
	}
	if (file_is_exec ("scripts/xzile-mail"))
		return xstrdup ("scripts/xzile-mail");
	if (report_error)
		minibuf_error ("`xzile-mail' helper not found (check `mail-program' or PATH)");
	return NULL;
}

/* Run a fast local helper command (list / config / export) synchronously without shell. */
static bool
run_helper_sync (const char *const *argv, StrBuf *out, int *exit_code)
{
	int pipefd[2];
	if (pipe (pipefd) != 0)
		return false;
	pid_t pid = fork ();
	if (pid < 0) {
		close (pipefd[0]);
		close (pipefd[1]);
		return false;
	}
	if (pid == 0) {
		close (pipefd[0]);
		dup2 (pipefd[1], STDOUT_FILENO);
		dup2 (pipefd[1], STDERR_FILENO);
		close (pipefd[1]);
		int devnull = open ("/dev/null", O_RDONLY);
		if (devnull >= 0) {
			dup2 (devnull, STDIN_FILENO);
			close (devnull);
		}
		execvp (argv[0], (char *const *) argv);
		_exit (127);
	}
	close (pipefd[1]);
	char buf[8192];
	for (;;) {
		ssize_t r = read (pipefd[0], buf, sizeof buf);
		if (r > 0) {
			if (out->len < MAIL_MAX_OUTPUT)
				sb_addn (out, buf, MIN ((size_t) r, MAIL_MAX_OUTPUT - out->len));
		} else if (r == 0) {
			break;
		} else if (errno != EINTR) {
			break;
		}
	}
	close (pipefd[0]);
	int st = 0;
	while (waitpid (pid, &st, 0) < 0 && errno == EINTR)
		;
	if (exit_code != NULL)
		*exit_code = WIFEXITED (st) ? WEXITSTATUS (st) : -1;
	return WIFEXITED (st) && WEXITSTATUS (st) == 0;
}

static char *
write_secret_temp_json (const char *json_text, size_t len)
{
	char *dir = state_dir ();
	mkdir (dir, 0700);
	char *tmpl = xasprintf ("%s/.mail-tmp-%ld-XXXXXX", dir, (long) getpid ());
	free (dir);
	int fd = mkstemp (tmpl);
	if (fd < 0) {
		free (tmpl);
		return NULL;
	}
	fchmod (fd, 0600);
	bool wrote = write_all (fd, json_text, len) == 0;
	if (close (fd) != 0 || !wrote) {
		unlink (tmpl);
		free (tmpl);
		return NULL;
	}
	return tmpl;
}

static const char *
json_str_or (const Json *obj, const char *key, const char *def)
{
	const char *s = json_string (json_get (obj, key));
	return s != NULL ? s : def;
}

static long
json_long_or (const Json *obj, const char *key, long def)
{
	long v = def;
	if (json_long (json_get (obj, key), &v))
		return v;
	return def;
}

static bool
json_bool_or (const Json *obj, const char *key, bool def)
{
	Json *j = json_get (obj, key);
	if (j == NULL)
		return def;
	if (j->type == JSON_BOOL)
		return j->b;
	if (j->type == JSON_NUMBER)
		return j->num != 0;
	return def;
}

/*--------------------------------------------------------------------------
 * UTF-8 display-width truncation, padding & formatting helpers
 *--------------------------------------------------------------------------*/

static void
sb_add_spaces (StrBuf *sb, int n)
{
	for (int i = 0; i < n; i++)
		sb_addc (sb, ' ');
}

static void
sb_add_fitted (StrBuf *sb, const char *text, int width)
{
	if (width <= 0)
		return;
	const char *s = text != NULL ? text : "";
	size_t len = strlen (s);
	int used = tui_width (s, len);
	if (used <= width)
		sb_addn (sb, s, len);
	else {
		used = 0;
		size_t pos = 0;
		while (pos < len) {
			size_t next = utf8_next_char (s, len, pos);
			int cells = tui_width (s + pos, next - pos);
			if (used + cells >= width)
				break;
			used += cells;
			pos = next;
		}
		sb_addn (sb, s, pos);
		sb_add (sb, tui_unicode () ? "…" : ".");
		used++;
	}
	sb_add_spaces (sb, width - used);
}

static void
sb_add_repeat (StrBuf *sb, const char *s, int count)
{
	for (int i = 0; i < count; i++)
		sb_add (sb, s);
}

static void
format_smart_date (long ts, char out[16])
{
	if (ts <= 0) {
		snprintf (out, 16, "--");
		return;
	}
	time_t now = time (NULL);
	time_t t = (time_t) ts;
	struct tm tm_now, tm_msg;
	localtime_r (&now, &tm_now);
	localtime_r (&t, &tm_msg);

	if (tm_msg.tm_year == tm_now.tm_year && tm_msg.tm_yday == tm_now.tm_yday) {
		strftime (out, 16, "%H:%M", &tm_msg);
		return;
	}
	/* Check yesterday. */
	time_t yest_t = now - 86400;
	struct tm tm_yest;
	localtime_r (&yest_t, &tm_yest);
	if (tm_msg.tm_year == tm_yest.tm_year && tm_msg.tm_yday == tm_yest.tm_yday) {
		snprintf (out, 16, "Yesterday");
		return;
	}
	if (tm_msg.tm_year == tm_now.tm_year) {
		strftime (out, 16, "%b %d", &tm_msg);
		return;
	}
	strftime (out, 16, "%Y-%m", &tm_msg);
}

static void
format_size_human (long bytes, char out[24])
{
	if (bytes < 1024)
		snprintf (out, 24, "%ld B", bytes);
	else if (bytes < 1024 * 1024)
		snprintf (out, 24, "%.1f KB", (double) bytes / 1024.0);
	else
		snprintf (out, 24, "%.1f MB", (double) bytes / (1024.0 * 1024.0));
}

static void
format_sync_ago (long ts, char out[32])
{
	if (ts <= 0) {
		snprintf (out, 32, "not synced");
		return;
	}
	long diff = (long) time (NULL) - ts;
	if (diff < 10)
		snprintf (out, 32, "just now");
	else if (diff < 60)
		snprintf (out, 32, "%lds ago", diff);
	else if (diff < 3600)
		snprintf (out, 32, "%ldm ago", diff / 60);
	else if (diff < 86400)
		snprintf (out, 32, "%ldh ago", diff / 3600);
	else
		snprintf (out, 32, "%ldd ago", diff / 86400);
}

static const char *
spinner_glyph (void)
{
	static const char *const uni[] = {
		"\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9", "\xe2\xa0\xb8",
		"\xe2\xa0\xbc", "\xe2\xa0\xb4", "\xe2\xa0\xa6", "\xe2\xa0\xa7",
		"\xe2\xa0\x87", "\xe2\xa0\x8f"
	};
	static const char *const asc[] = { "|", "/", "-", "\\" };
	int64_t tick = monotonic_ms () / 90;
	if (tui_unicode ())
		return uni[(size_t) tick % (sizeof uni / sizeof uni[0])];
	return asc[(size_t) tick % (sizeof asc / sizeof asc[0])];
}

static void
open_url_external (const char *url)
{
	if (url == NULL || *url == '\0')
		return;
	char *opener = process_find_program ("xdg-open");
	if (opener == NULL)
		opener = process_find_program ("open");
	if (opener == NULL) {
		minibuf_error ("No URL opener (`xdg-open' / `open') found");
		return;
	}
	const char *argv[] = { opener, url, NULL };
	process_launch (argv, NULL);
	free (opener);
	minibuf_write ("Opening %s", url);
}

/*--------------------------------------------------------------------------
 * Data cleanup helpers
 *--------------------------------------------------------------------------*/

static void
mail_summary_free (MailSummary *m)
{
	free (m->message_id);
	free (m->in_reply_to);
	free (m->references);
	free (m->from_name);
	free (m->from_addr);
	free (m->to_addr);
	free (m->subject);
	free (m->date_raw);
	free (m->snippet);
}

static void
mail_index_clear_msgs (Mail *mv)
{
	for (size_t i = 0; i < mv->nmsgs; i++)
		mail_summary_free (&mv->msgs[i]);
	free (mv->msgs);
	mv->msgs = NULL;
	mv->nmsgs = 0;
}

static void
mail_detail_free (MailDetail *d)
{
	if (d == NULL)
		return;
	free (d->folder);
	free (d->message_id);
	free (d->in_reply_to);
	free (d->references);
	free (d->from_name);
	free (d->from_addr);
	free (d->to_addr);
	free (d->cc_addr);
	free (d->subject);
	free (d->date_raw);
	free (d->text_body);
	map_free (d->folded, NULL);
	free (d->raw_headers);
	for (size_t i = 0; i < d->natts; i++) {
		free (d->atts[i].filename);
		free (d->atts[i].content_type);
	}
	free (d->atts);
	free (d);
}

static void
mail_view_clear_links (Mail *vv)
{
	for (size_t i = 0; i < vv->rows.n; i++)
		free (vv->vlines[i].links.items);
	vv->rows.n = 0;
}

static void
mail_apply_clean_vars (Buffer *bp, bool truncate, bool no_linenum)
{
	buffer_set_local_bool (bp, "truncate-lines", truncate);
	if (!truncate)
		buffer_set_local_bool (bp, "word-wrap", true);
	if (no_linenum) {
		buffer_set_local_bool (bp, "line-number-mode", false);
		buffer_set_local_bool (bp, "relative-line-number-mode", false);
	}
}

/*--------------------------------------------------------------------------
 * Line lookup helpers
 *--------------------------------------------------------------------------*/

static MailSummary *
index_current_msg (Mail *mv)
{
	if (mv == NULL || mv->kind != MB_INDEX || mv->rows.n == 0 || !buffer_is_live (mv->bp))
		return NULL;
	size_t idx = offset_index_at (&mv->rows, buffer_pt (mv->bp));
	if (idx >= mv->rows.n || mv->ilines[idx].kind != IL_MSG)
		return NULL;
	size_t mi = mv->ilines[idx].msg_idx;
	if (mi >= mv->nmsgs)
		return NULL;
	return &mv->msgs[mi];
}

static long
index_current_uid (Mail *mv)
{
	MailSummary *m = index_current_msg (mv);
	return m != NULL ? m->uid : 0;
}

/*--------------------------------------------------------------------------
 * Dired-style Marks (`*' marked, `D' flagged for deletion) & Cursor Tracking
 *--------------------------------------------------------------------------*/

static void
uid_key_str (long uid, char out[32])
{
	snprintf (out, 32, "%ld", uid);
}

static char
uid_mark (const Mail *mv, long uid)
{
	if (mv == NULL || mv->marks == NULL || uid <= 0)
		return ' ';
	char k[32];
	uid_key_str (uid, k);
	intptr_t v = (intptr_t) map_get (mv->marks, k);
	return (v == '*' || v == 'D') ? (char) v : ' ';
}

static void
set_uid_mark (Mail *mv, long uid, char c)
{
	if (mv == NULL || uid <= 0)
		return;
	if (mv->marks == NULL)
		mv->marks = map_new ();
	char k[32];
	uid_key_str (uid, k);
	if (c == '*' || c == 'D')
		map_set (mv->marks, k, (void *) (intptr_t) c);
	else
		map_remove (mv->marks, k);
}

static bool
uid_is_killed (const Mail *mv, long uid)
{
	if (mv == NULL || mv->killed == NULL || uid <= 0)
		return false;
	char k[32];
	uid_key_str (uid, k);
	return map_get (mv->killed, k) != NULL;
}

static void
set_uid_killed (Mail *mv, long uid)
{
	if (mv == NULL || uid <= 0)
		return;
	if (mv->killed == NULL)
		mv->killed = map_new ();
	char k[32];
	uid_key_str (uid, k);
	map_set (mv->killed, k, (void *) 1);
}

static void
count_index_marks (const Mail *mv, size_t *nstar, size_t *ndel)
{
	size_t ns = 0, nd = 0;
	if (mv != NULL) {
		for (size_t i = 0; i < mv->nmsgs; i++) {
			if (uid_is_killed (mv, mv->msgs[i].uid))
				continue;
			char mk = uid_mark (mv, mv->msgs[i].uid);
			if (mk == '*') ns++;
			else if (mk == 'D') nd++;
		}
	}
	*nstar = ns;
	*ndel = nd;
}

/* Place point on the Subject column of message line `idx', like Dired's goto_filename. */
static void
goto_subject_line (Mail *mv, size_t idx)
{
	if (mv == NULL || !buffer_is_live (mv->bp) || idx >= mv->rows.n)
		return;
	size_t off = mv->rows.starts[idx];
	if (mv->ilines[idx].kind == IL_MSG) {
		off += mv->ilines[idx].subj_start;
		if (mv->ilines[idx].msg_idx < mv->nmsgs)
			mv->last_selected_uid = mv->msgs[mv->ilines[idx].msg_idx].uid;
	}
	buffer_goto_offset (mv->bp, MIN (off, buffer_length (mv->bp)));
}

/* Update column 0 of line `idx' in-place without re-rendering the whole buffer. */
static void
set_index_line_mark (Mail *mv, size_t idx, char c)
{
	if (mv == NULL || !buffer_is_live (mv->bp) || idx >= mv->rows.n)
		return;
	if (mv->ilines[idx].kind != IL_MSG || mv->ilines[idx].msg_idx >= mv->nmsgs)
		return;
	long uid = mv->msgs[mv->ilines[idx].msg_idx].uid;
	set_uid_mark (mv, uid, c);
	buffer_set_row_mark (mv->bp, mv->rows.starts[idx], c);
}

typedef struct {
	long *uids; /* In mv->msgs order. */
	size_t n;
	const char *subject;
	bool any_unread, any_unstarred;
} MailTargets;

static void
add_target (MailTargets *t, const MailSummary *ms)
{
	t->uids[t->n++] = ms->uid;
	t->subject = ms->subject;
	t->any_unread |= !ms->seen;
	t->any_unstarred |= !ms->flagged;
}

/* Only `*' falls back to point. Never delete an unflagged message for `x'. */
static MailTargets
mail_targets (Mail *mv, char mark)
{
	MailTargets t = { 0 };
	if (mv == NULL || mv->kind != MB_INDEX)
		return t;
	for (size_t i = 0; i < mv->nmsgs; i++) {
		const MailSummary *ms = &mv->msgs[i];
		if (uid_is_killed (mv, ms->uid) || uid_mark (mv, ms->uid) != mark)
			continue;
		if (t.n == 0)
			t.uids = xmalloc (mv->nmsgs * sizeof *t.uids);
		add_target (&t, ms);
	}
	if (t.n == 0 && mark == '*') {
		MailSummary *ms = index_current_msg (mv);
		if (ms == NULL)
			minibuf_error ("No message on this line");
		else {
			t.uids = xmalloc (sizeof *t.uids);
			add_target (&t, ms);
		}
	}
	return t;
}

static char *
uids_to_csv (const long *uids, size_t n)
{
	StrBuf sb;
	sb_init (&sb);
	for (size_t i = 0; i < n; i++) {
		if (i > 0) sb_addc (&sb, ',');
		sb_addf (&sb, "%ld", uids[i]);
	}
	return sb_take (&sb);
}

/*--------------------------------------------------------------------------
 * JSON parsing for list & detail responses
 *--------------------------------------------------------------------------*/

static void
mail_index_load_local (Mail *mv, bool keep_uid)
{
	long prev_uid = keep_uid ? index_current_uid (mv) : 0;
	if (prev_uid == 0 && keep_uid)
		prev_uid = mv->last_selected_uid;

	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return;
	const char *filt = mv->filter == MF_UNREAD ? "unread"
		: mv->filter == MF_STARRED ? "starred" : "all";
	const char *argv[12];
	size_t argc = 0;
	argv[argc++] = helper;
	argv[argc++] = "list";
	argv[argc++] = "--folder";
	argv[argc++] = mv->folder != NULL ? mv->folder : "INBOX";
	argv[argc++] = "--filter";
	argv[argc++] = filt;
	if (mv->query != NULL && mv->query[0] != '\0') {
		argv[argc++] = "--query";
		argv[argc++] = mv->query;
	}
	if (mv->threaded)
		argv[argc++] = "--threaded";
	argv[argc] = NULL;

	StrBuf out;
	sb_init (&out);
	int rc = 0;
	bool ok = run_helper_sync (argv, &out, &rc);
	free (helper);

	if (!ok || out.len == 0) {
		sb_free (&out);
		return;
	}
	const char *err = NULL;
	Json *root = json_parse (out.s, out.len, &err);
	sb_free (&out);
	if (root == NULL || root->type != JSON_OBJECT) {
		json_free (root);
		return;
	}

	mv->configured = json_bool_or (root, "configured", false);
	free (mv->email);
	mv->email = xstrdup (json_str_or (root, "email", "zeyi2@nekoarch.cc"));
	free (mv->folder);
	mv->folder = xstrdup (json_str_or (root, "folder", "INBOX"));
	mv->total_count = json_long_or (root, "total", 0);
	mv->unread_count = json_long_or (root, "unread", 0);
	mv->starred_count = json_long_or (root, "starred", 0);
	mv->last_sync = json_long_or (root, "last_sync", 0);
	mv->low_uid = json_long_or (root, "low_uid", 0);

	/* Format exclude_from list cleanly for header badge. */
	free (mv->exclude_label);
	mv->exclude_label = NULL;
	Json *ex = json_get (root, "exclude_from");
	if (ex != NULL && ex->type == JSON_ARRAY && ex->n > 0) {
		StrBuf eb;
		sb_init (&eb);
		for (size_t i = 0; i < ex->n; i++) {
			const char *s = json_string (ex->items[i]);
			if (s != NULL && *s != '\0') {
				if (eb.len > 0)
					sb_add (&eb, ", ");
				sb_add (&eb, s);
			}
		}
		if (eb.len > 0)
			mv->exclude_label = sb_take (&eb);
		else
			sb_free (&eb);
	}

	mail_index_clear_msgs (mv);
	Json *arr = json_get (root, "messages");
	if (arr != NULL && arr->type == JSON_ARRAY && arr->n > 0) {
		mv->msgs = xzalloc (arr->n * sizeof *mv->msgs);
		for (size_t i = 0; i < arr->n; i++) {
			Json *o = arr->items[i];
			if (o == NULL || o->type != JSON_OBJECT)
				continue;
			MailSummary *m = &mv->msgs[mv->nmsgs++];
			m->uid = json_long_or (o, "uid", 0);
			m->message_id = xstrdup (json_str_or (o, "message_id", ""));
			m->in_reply_to = xstrdup (json_str_or (o, "in_reply_to", ""));
			m->references = xstrdup (json_str_or (o, "references_hdr", ""));
			m->from_name = xstrdup (json_str_or (o, "from_name", ""));
			m->from_addr = xstrdup (json_str_or (o, "from_addr", ""));
			m->to_addr = xstrdup (json_str_or (o, "to_addr", ""));
			m->subject = xstrdup (json_str_or (o, "subject", "(No Subject)"));
			m->date_ts = json_long_or (o, "date_ts", 0);
			m->date_raw = xstrdup (json_str_or (o, "date_raw", ""));
			m->seen = json_bool_or (o, "seen", false);
			m->flagged = json_bool_or (o, "flagged", false);
			m->answered = json_bool_or (o, "answered", false);
			m->has_attachments = json_bool_or (o, "has_attachments", false);
			m->size_bytes = json_long_or (o, "size_bytes", 0);
			m->snippet = xstrdup (json_str_or (o, "snippet", ""));
			m->body_fetched = json_bool_or (o, "body_fetched", false);
			m->thread_depth = (int) json_long_or (o, "thread_depth", 0);
			m->thread_last = json_bool_or (o, "thread_last", true);
			m->thread_size = (int) json_long_or (o, "thread_size", 1);
		}
	}
	json_free (root);
	mail_index_render (mv, prev_uid);
}

static MailDetail *
parse_detail_json (const Json *msg_obj)
{
	if (msg_obj == NULL || msg_obj->type != JSON_OBJECT)
		return NULL;
	MailDetail *d = xzalloc (sizeof *d);
	d->uid = json_long_or (msg_obj, "uid", 0);
	d->folder = xstrdup (json_str_or (msg_obj, "folder", "INBOX"));
	d->message_id = xstrdup (json_str_or (msg_obj, "message_id", ""));
	d->in_reply_to = xstrdup (json_str_or (msg_obj, "in_reply_to", ""));
	d->references = xstrdup (json_str_or (msg_obj, "references_hdr", ""));
	d->from_name = xstrdup (json_str_or (msg_obj, "from_name", ""));
	d->from_addr = xstrdup (json_str_or (msg_obj, "from_addr", ""));
	d->to_addr = xstrdup (json_str_or (msg_obj, "to_addr", ""));
	d->cc_addr = xstrdup (json_str_or (msg_obj, "cc_addr", ""));
	d->subject = xstrdup (json_str_or (msg_obj, "subject", "(No Subject)"));
	d->date_ts = json_long_or (msg_obj, "date_ts", 0);
	d->date_raw = xstrdup (json_str_or (msg_obj, "date_raw", ""));
	d->seen = json_bool_or (msg_obj, "seen", true);
	d->flagged = json_bool_or (msg_obj, "flagged", false);
	d->answered = json_bool_or (msg_obj, "answered", false);
	d->has_html = json_bool_or (msg_obj, "has_html", false);
	d->text_body = xstrdup (json_str_or (msg_obj, "text_body", ""));
	d->raw_headers = xstrdup (json_str_or (msg_obj, "raw_headers", ""));

	Json *atts = json_get (msg_obj, "attachments");
	if (atts != NULL && atts->type == JSON_ARRAY && atts->n > 0) {
		d->atts = xzalloc (atts->n * sizeof *d->atts);
		for (size_t i = 0; i < atts->n; i++) {
			Json *a = atts->items[i];
			if (a == NULL || a->type != JSON_OBJECT)
				continue;
			MailAttachment *ma = &d->atts[d->natts++];
			ma->idx = (int) json_long_or (a, "idx", (long) i);
			ma->filename = xstrdup (json_str_or (a, "filename", "attachment"));
			ma->content_type = xstrdup (json_str_or (a, "content_type", "application/octet-stream"));
			ma->size_bytes = json_long_or (a, "size_bytes", 0);
		}
	}
	return d;
}

/*--------------------------------------------------------------------------
 * Async Background Jobs (IMAP sync, fetch, flags, delete, SMTP send)
 *--------------------------------------------------------------------------*/

static void
mail_job_unlink_free (MailJob *j)
{
	for (MailJob **pp = &mail_jobs; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == j) {
			*pp = j->next;
			break;
		}
	}
	process_free (j->proc);
	sb_free (&j->out);
	free (j->folder);
	free (j->extra);
	free (j);
}

static char *
extract_error_msg (const char *s, size_t len, int status)
{
	if (s != NULL && len > 0) {
		const char *err = NULL;
		Json *root = json_parse (s, len, &err);
		if (root != NULL && root->type == JSON_OBJECT) {
			const char *e = json_string (json_get (root, "error"));
			if (e != NULL && *e != '\0') {
				char *out = xstrdup (e);
				json_free (root);
				return out;
			}
		}
		json_free (root);
		/* Fallback: first non-empty line. */
		size_t i = 0;
		while (i < len && (s[i] == '\r' || s[i] == '\n' || s[i] == ' '))
			i++;
		size_t end = i;
		while (end < len && s[end] != '\r' && s[end] != '\n' && end - i < 160)
			end++;
		if (end > i)
			return xstrndup (s + i, end - i);
	}
	return xasprintf ("xzile-mail exited with status %d", status);
}

static void
mail_job_exit (Process *p, int status, void *owner)
{
	(void) p;
	MailJob *j = owner;
	const char *err = NULL;
	Json *root = (j->out.s != NULL && j->out.len > 0) ? json_parse (j->out.s, j->out.len, &err) : NULL;
	bool ok = (status == 0) && root != NULL && root->type == JSON_OBJECT && json_bool_or (root, "ok", false);

	switch (j->kind) {
	case MJ_SYNC:
	case MJ_SYNC_OLDER:
		if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
			mail_index_view->syncing = false;
			free (mail_index_view->sync_status);
			if (ok) {
				long added = json_long_or (root, "new_count", 0);
				long skipped = json_long_or (root, "skipped_excluded", 0);
				mail_index_view->sync_status = NULL;
				mail_index_load_local (mail_index_view, true);
				if (added > 0 && skipped > 0)
					minibuf_write ("Synced %s: +%ld new (skipped ~%ld filtered)",
						       j->folder, added, skipped);
				else if (added > 0)
					minibuf_write ("Synced %s: +%ld new", j->folder, added);
				else if (j->kind == MJ_SYNC_OLDER)
					minibuf_write ("No older matching messages in %s", j->folder);
				else
					minibuf_write ("%s up to date (%ld unread)",
						       j->folder, mail_index_view->unread_count);
			} else {
				char *why = extract_error_msg (j->out.s, j->out.len, status);
				mail_index_view->sync_status = xasprintf ("sync error: %s", why);
				mail_index_render (mail_index_view, index_current_uid (mail_index_view));
				minibuf_error ("Mail sync failed: %s", why);
				free (why);
			}
		}
		break;

	case MJ_FETCH:
		if (mail_reader_view != NULL && buffer_is_live (mail_reader_view->bp) &&
		    mail_reader_view->loading_uid == j->uid) {
			mail_reader_view->loading_body = false;
			free (mail_reader_view->load_error);
			mail_reader_view->load_error = NULL;
			if (ok) {
				MailDetail *d = parse_detail_json (json_get (root, "message"));
				if (d != NULL) {
					mail_detail_free (mail_reader_view->detail);
					mail_reader_view->detail = d;
				}
				mail_view_render (mail_reader_view);
				if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp))
					mail_index_load_local (mail_index_view, true);
			} else {
				mail_reader_view->load_error = extract_error_msg (j->out.s, j->out.len, status);
				mail_view_render (mail_reader_view);
				minibuf_error ("Fetch failed: %s", mail_reader_view->load_error);
			}
		}
		break;

	case MJ_FLAG:
		if (!ok) {
			char *why = extract_error_msg (j->out.s, j->out.len, status);
			minibuf_error ("Flag sync failed: %s", why);
			free (why);
		}
		if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp))
			mail_index_load_local (mail_index_view, true);
		break;

	case MJ_DELETE:
		if (ok) {
			long ndel = json_long_or (root, "deleted", 1);
			minibuf_write ("Deleted %ld message%s", ndel, ndel == 1 ? "" : "s");
			if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp))
				mail_index_load_local (mail_index_view, true);
		} else {
			char *why = extract_error_msg (j->out.s, j->out.len, status);
			minibuf_error ("Delete failed: %s", why);
			free (why);
		}
		break;

	case MJ_SEND:
		if (j->extra != NULL)
			unlink (j->extra);
		if (ok) {
			const char *subj = json_str_or (root, "subject", "");
			minibuf_write ("Sent: %s", subj[0] != '\0' ? subj : "(no subject)");
			if (j->target_bp != NULL && buffer_is_live (j->target_bp)) {
				j->target_bp->modified = false;
				if (j->target_bp->mail != NULL)
					j->target_bp->mail->sending = false;
				Window *wp = window_showing (j->target_bp);
				bool close_win = wp != NULL && (head_wp != NULL && head_wp->next != NULL);
				Buffer *kill_bp = j->target_bp;
				if (close_win && wp == cur_wp)
					wm_delete (wp);
				buffer_kill (kill_bp);
			}
			if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp))
				mail_index_load_local (mail_index_view, true);
		} else {
			if (j->target_bp != NULL && buffer_is_live (j->target_bp) && j->target_bp->mail != NULL)
				j->target_bp->mail->sending = false;
			char *why = extract_error_msg (j->out.s, j->out.len, status);
			minibuf_error ("Send failed (draft preserved): %s", why);
			free (why);
		}
		break;

	case MJ_FOLDERS:
		if (ok) {
			Json *arr = json_get (root, "folders");
			if (arr != NULL && arr->type == JSON_ARRAY && arr->n > 0) {
				StrVec names = { NULL, 0, 0 };
				StrVec anns = { NULL, 0, 0 };
				StrVec raws = { NULL, 0, 0 };
				for (size_t i = 0; i < arr->n; i++) {
					Json *f = arr->items[i];
					const char *nm = json_str_or (f, "name", "");
					const char *rw = json_str_or (f, "raw", nm);
					if (nm[0] == '\0')
						continue;
					sv_push (&names, nm);
					sv_push (&raws, rw);
					sv_push (&anns, strcmp (nm, rw) == 0 ? "" : rw);
				}
				char *chosen = picker_read_name ("Switch folder: ", &names, &anns, NULL, true, 0);
				if (chosen != NULL && mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
					const char *target_raw = chosen;
					for (size_t i = 0; i < names.n; i++) {
						if (strcmp (names.v[i], chosen) == 0) {
							target_raw = raws.v[i];
							break;
						}
					}
					free (mail_index_view->folder);
					mail_index_view->folder = xstrdup (target_raw);
					mail_index_load_local (mail_index_view, false);
					mail_start_sync (mail_index_view, false);
					free (chosen);
				}
				sv_clear (&names); free (names.v);
				sv_clear (&anns); free (anns.v);
				sv_clear (&raws); free (raws.v);
			}
		} else {
			char *why = extract_error_msg (j->out.s, j->out.len, status);
			minibuf_error ("Could not list folders: %s", why);
			free (why);
		}
		break;
	}

	json_free (root);
	mail_job_unlink_free (j);
	redisplay_after_output ();
}

static MailJob *
mail_job_start (enum MailJobKind kind, const char *const *argv, const char *folder,
		long uid, const char *extra, Buffer *target_bp)
{
	MailJob *j = xzalloc (sizeof *j);
	j->kind = kind;
	j->folder = folder != NULL ? xstrdup (folder) : xstrdup ("INBOX");
	j->uid = uid;
	j->extra = extra != NULL ? xstrdup (extra) : NULL;
	j->target_bp = target_bp;
	sb_init (&j->out);

	j->proc = process_capture (argv, NULL, NULL, &j->out, MAIL_MAX_OUTPUT, true, mail_job_exit, j);
	if (j->proc == NULL) {
		mail_job_unlink_free (j);
		return NULL;
	}
	j->next = mail_jobs;
	mail_jobs = j;
	return j;
}

static bool
mail_start_sync (Mail *mv, bool older)
{
	if (mv == NULL || !buffer_is_live (mv->bp))
		return false;
	if (!mv->configured) {
		minibuf_write ("Configure your Aliyun password first (press S)");
		return false;
	}
	if (mv->syncing) {
		minibuf_write ("Sync already in progress...");
		return false;
	}
	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	const char *folder = mv->folder != NULL ? mv->folder : "INBOX";
	const char *argv[8];
	size_t argc = 0;
	argv[argc++] = helper;
	argv[argc++] = "sync";
	argv[argc++] = "--folder";
	argv[argc++] = folder;
	if (older)
		argv[argc++] = "--older";
	argv[argc] = NULL;

	MailJob *j = mail_job_start (older ? MJ_SYNC_OLDER : MJ_SYNC, argv, folder, 0, NULL, NULL);
	free (helper);
	if (j == NULL) {
		minibuf_error ("Failed to start xzile-mail sync");
		return false;
	}
	mv->syncing = true;
	free (mv->sync_status);
	mv->sync_status = NULL;
	mail_index_render (mv, index_current_uid (mv));
	return true;
}

/*--------------------------------------------------------------------------
 * *Mail* Index Rendering & Syntax Highlighting (Neomutt Aesthetic)
 *--------------------------------------------------------------------------*/

static void
index_push_line (Mail *mv, StrBuf *buf, const char *line, const IndexLine *meta)
{
	mv->ilines = listing_add_line (&mv->rows, buf, line, mv->ilines, sizeof *mv->ilines);
	mv->ilines[mv->rows.n - 1] = *meta;
}

typedef struct {
	const char *label, *face, *command;
} MailAction;

static void
mail_actions (ListingLinks *links, StrBuf *line, const MailAction *actions, size_t n)
{
	bool first = true;
	for (size_t i = 0; i < n; i++) {
		if (actions[i].label == NULL)
			continue;
		if (!first)
			sb_add (line, "  ");
		listing_button (links, line, actions[i].label, actions[i].face, actions[i].command, NULL);
		first = false;
	}
}

static void
mail_index_render (Mail *mv, long keep_uid)
{
	if (mv == NULL || !buffer_is_live (mv->bp))
		return;
	Window *wp = window_showing (mv->bp);
	size_t width = (wp != NULL && wp->ewidth >= MAIL_MIN_WIDTH) ? wp->ewidth : 96;
	mv->width = width;
	bool u = tui_unicode ();

	mv->rows.n = 0;
	mv->toolbar.n = 0;

	StrBuf sb;
	sb_init (&sb);

	/* Line 0: Account + Mailbox header & right-aligned sync status. */
	{
		IndexLine m;
		memset (&m, 0, sizeof m);
		m.kind = IL_HEADER;
		StrBuf lb;
		sb_init (&lb);

		sb_add (&lb, u ? " \xe2\x9c\x89  " : " MAIL  ");
		m.subj_start = lb.len;
		sb_add (&lb, mv->folder != NULL ? mv->folder : "INBOX");
		m.subj_end = lb.len;
		sb_add (&lb, u ? "  \xc2\xb7  " : "  -  ");
		m.sender_start = lb.len;
		sb_add (&lb, mv->email != NULL ? mv->email : "zeyi2@nekoarch.cc");
		m.sender_end = lb.len;

		StrBuf rb;
		sb_init (&rb);
		size_t nstar = 0, ndel = 0;
		count_index_marks (mv, &nstar, &ndel);
		if (nstar > 0 || ndel > 0) {
			if (nstar > 0)
				sb_addf (&rb, "%zu* ", nstar);
			if (ndel > 0)
				sb_addf (&rb, "%zuD ", ndel);
			sb_add (&rb, u ? "\xc2\xb7 " : "| ");
		}
		if (mv->unread_count > 0)
			sb_addf (&rb, "%ld unread %s %ld shown",
				 mv->unread_count, u ? "\xc2\xb7" : "/", mv->total_count);
		else
			sb_addf (&rb, "%ld shown", mv->total_count);
		if (mv->exclude_label != NULL && mv->exclude_label[0] != '\0')
			sb_addf (&rb, "  (skip %s)", mv->exclude_label);
		sb_add (&rb, "   ");
		if (mv->syncing) {
			sb_addf (&rb, "%s syncing...", spinner_glyph ());
		} else if (mv->sync_status != NULL) {
			sb_add (&rb, mv->sync_status);
		} else if (mv->last_sync > 0) {
			char ago[32];
			format_sync_ago (mv->last_sync, ago);
			sb_addf (&rb, "%s %s", u ? "\xe2\x9c\x93" : "ok", ago);
		} else if (!mv->configured) {
			sb_add (&rb, "setup required");
		}
		sb_addc (&rb, ' ');

		int lw = tui_width (lb.s, lb.len);
		int rw = tui_width (rb.s, rb.len);
		int gap = (int) width - lw - rw;
		if (gap < 2)
			gap = 2;
		sb_add_spaces (&lb, gap);
		m.date_start = lb.len;
		sb_addn (&lb, rb.s, rb.len);
		m.date_end = lb.len;
		sb_free (&rb);

		index_push_line (mv, &sb, lb.s, &m);
		sb_free (&lb);
	}

	/* Line 1: Filter chips + action toolbar + active search pill. */
	{
		IndexLine m;
		memset (&m, 0, sizeof m);
		m.kind = IL_TOOLBAR;
		StrBuf lb;
		sb_init (&lb);
		const ListingFilter filters[MF_COUNT] = {
			{ "All", "mail-filter-all", NULL, 0 },
			{ "Unread", "mail-filter-unread", NULL, mv->unread_count },
			{ "Starred", "mail-filter-starred", NULL, mv->starred_count },
		};
		listing_filters (&mv->toolbar, &lb, filters, MF_COUNT, mv->filter);
		sb_add (&lb, u ? "  │  " : "  |  ");
		static const MailAction actions[] = {
			{ "[+ Compose]", FACE_SUCCESS, "mail-compose" },
			{ "[g Sync]", FACE_LINK, NULL }, /* Unlike keyboard refresh, keep hidden rows. */
			{ "[/ Search]", FACE_LINK, "mail-search" },
			{ "[L Older]", FACE_LINK, "mail-load-older" },
			{ "[^ Folder]", FACE_LINK, "mail-switch-folder" },
			{ "[S Setup]", FACE_LINK, "mail-setup" },
			{ "[?]", FACE_LINK, "mail-help" },
		};
		mail_actions (&mv->toolbar, &lb, actions, sizeof actions / sizeof *actions);
		if (mv->query != NULL && mv->query[0] != '\0') {
			sb_add (&lb, "   ");
			char *qpill = xasprintf ("filter:%s [x]", mv->query);
			listing_button (&mv->toolbar, &lb, qpill, FACE_WARNING, "mail-clear-search", NULL);
			free (qpill);
		}
		if (mv->threaded)
			sb_add (&lb, "  [threaded]");

		index_push_line (mv, &sb, lb.s, &m);
		sb_free (&lb);
	}

	/* Line 2: Clean hairline divider. */
	{
		IndexLine m;
		memset (&m, 0, sizeof m);
		m.kind = IL_RULE;
		StrBuf lb;
		sb_init (&lb);
		const char *rule = u ? "\xe2\x94\x80" : "-";
		sb_add_repeat (&lb, rule, (int) width);
		index_push_line (mv, &sb, lb.s, &m);
		sb_free (&lb);
	}

	/* Message rows or tasteful empty/welcome state. */
	size_t target_line = 0;
	if (mv->nmsgs == 0) {
		IndexLine m;
		memset (&m, 0, sizeof m);
		m.kind = IL_INFO;
		index_push_line (mv, &sb, "", &m);
		if (!mv->configured) {
			index_push_line (mv, &sb, "   Welcome to XZile Mail (Aliyun Enterprise Mail).", &m);
			index_push_line (mv, &sb, "", &m);
			char *acct = xasprintf ("   Account : %s  (imap.qiye.aliyun.com:993 / smtp.qiye.aliyun.com:465)",
						mv->email != NULL ? mv->email : "zeyi2@nekoarch.cc");
			index_push_line (mv, &sb, acct, &m);
			free (acct);
			index_push_line (mv, &sb, "   Filter  : INBOX only, skipping github.com server-side", &m);
			index_push_line (mv, &sb, "", &m);
			index_push_line (mv, &sb, "   Press `S' to enter your Aliyun App Password (三方客户端安全密码),", &m);
			index_push_line (mv, &sb, "   or set XZILE_MAIL_PASSWORD in your environment and press `g' to sync.", &m);
		} else if (mv->syncing) {
			char *msg = xasprintf ("   %s Connecting to %s (skipping github.com)...",
					       spinner_glyph (), mv->folder != NULL ? mv->folder : "INBOX");
			index_push_line (mv, &sb, msg, &m);
			free (msg);
		} else if (mv->query != NULL && mv->query[0] != '\0') {
			char *msg = xasprintf ("   No messages matching \"%s\". Press `/' and RET to clear filter.",
					       mv->query);
			index_push_line (mv, &sb, msg, &m);
			free (msg);
		} else if (mv->filter != MF_ALL) {
			index_push_line (mv, &sb, "   No messages in this filter. Press `1' for All messages.", &m);
		} else {
			index_push_line (mv, &sb, "   Inbox is empty. Press `g' to sync or `L' to load older messages.", &m);
		}
	} else {
		/* Responsive columns: [2 bar][2 dot][3 flags][sender_w][2][subj_w][2][9 date][1] */
		int date_w = 9;
		int fixed_left = 2 + 2 + 3 + 2;	/* bar + dot + flags + gap */
		int fixed_right = 2 + date_w + 1;
		int sender_w = (int) width >= 110 ? 24 : (int) width >= 84 ? 20 : 16;
		int subj_w = (int) width - fixed_left - sender_w - fixed_right;
		if (subj_w < 16)
			subj_w = 16;

		for (size_t i = 0; i < mv->nmsgs; i++) {
			const MailSummary *ms = &mv->msgs[i];
			if (uid_is_killed (mv, ms->uid))
				continue;
			if (keep_uid > 0 && ms->uid == keep_uid && target_line == 0)
				target_line = mv->rows.n;

			IndexLine m;
			memset (&m, 0, sizeof m);
			m.kind = IL_MSG;
			m.msg_idx = i;

			StrBuf lb;
			sb_init (&lb);

			/* Column 0: Dired mark (`*', `D', or ` ') + space (2 cols) */
			char mk = uid_mark (mv, ms->uid);
			sb_addc (&lb, mk);
			sb_addc (&lb, ' ');

			/* Unread indicator (2 cols) */
			m.dot_start = lb.len;
			if (!ms->seen)
				sb_add (&lb, u ? "\xe2\x97\x8f " : "* ");
			else
				sb_add (&lb, "  ");
			m.dot_end = lb.len;

			/* Star flag (2 cols) + attachment/replied slot (2 cols) */
			m.flag_start = lb.len;
			if (ms->flagged)
				sb_add (&lb, u ? "\xe2\x98\x85 " : "! ");
			else
				sb_add (&lb, "  ");
			m.flag_end = lb.len;

			m.att_start = lb.len;
			if (ms->has_attachments)
				sb_add (&lb, u ? "\xe2\x8a\x95 " : "+ ");
			else if (ms->answered)
				sb_add (&lb, u ? "\xe2\x86\xb3 " : "r ");
			else
				sb_add (&lb, "  ");
			m.att_end = lb.len;

			/* Sender (CJK display-width aligned) */
			m.sender_start = lb.len;
			const char *who = (ms->from_name != NULL && ms->from_name[0] != '\0')
				? ms->from_name : ms->from_addr;
			sb_add_fitted (&lb, who, sender_w);
			m.sender_end = lb.len;

			sb_add (&lb, "  ");

			/* Optional thread tree prefix */
			int used_subj = 0;
			if (mv->threaded && ms->thread_depth > 0) {
				m.tree_start = lb.len;
				int indent = (ms->thread_depth - 1) * 2;
				if (indent > 6)
					indent = 6;
				sb_add_spaces (&lb, indent);
				used_subj += indent;
				if (u) {
					sb_add (&lb, ms->thread_last ? "\xe2\x94\x94\xe2\x94\x80 " : "\xe2\x94\x9c\xe2\x94\x80 ");
					used_subj += 3;
				} else {
					sb_add (&lb, ms->thread_last ? "`- " : "|- ");
					used_subj += 3;
				}
				m.tree_end = lb.len;
			}

			/* Subject */
			int rem_subj = subj_w - used_subj;
			if (rem_subj < 8)
				rem_subj = 8;
			m.subj_start = lb.len;
			sb_add_fitted (&lb, ms->subject, rem_subj);
			m.subj_end = lb.len;

			sb_add (&lb, "  ");

			/* Right-aligned smart date */
			char dstr[16];
			format_smart_date (ms->date_ts, dstr);
			int dw = tui_width (dstr, strlen (dstr));
			if (dw < date_w)
				sb_add_spaces (&lb, date_w - dw);
			m.date_start = lb.len;
			sb_add (&lb, dstr);
			m.date_end = lb.len;
			sb_addc (&lb, ' ');

			/* Pad to full window width for clean selection bar highlight. */
			int line_w = tui_width (lb.s, lb.len);
			if (line_w < (int) width)
				sb_add_spaces (&lb, (int) width - line_w);

			index_push_line (mv, &sb, lb.s, &m);
			sb_free (&lb);
		}
	}

	buffer_replace_listing (mv->bp, ev_of (sb.s, sb.len, eol_lf));
	sb_free (&sb);

	if (target_line == 0) {
		for (size_t i = 0; i < mv->rows.n; i++) {
			if (mv->ilines[i].kind == IL_MSG) {
				target_line = i;
				break;
			}
		}
	}
	if (target_line < mv->rows.n)
		goto_subject_line (mv, target_line);
	thisflag |= FLAG_NEED_RESYNC;
}

/*--------------------------------------------------------------------------
 * *Mail View* Reader Rendering
 *--------------------------------------------------------------------------*/

static void
view_push_line (Mail *vv, StrBuf *buf, const char *line, const ViewLine *meta)
{
	vv->vlines = listing_add_line (&vv->rows, buf, line, vv->vlines, sizeof *vv->vlines);
	vv->vlines[vv->rows.n - 1] = *meta;
}

static void
view_detect_urls (const char *line, size_t len, ViewLine *m)
{
	size_t i = 0;
	while (i + 8 < len && m->links.n < VIEW_MAX_LINKS) {
		const char *p = NULL;
		if (len - i >= 8 && strncmp (line + i, "https://", 8) == 0)
			p = line + i;
		else if (len - i >= 7 && strncmp (line + i, "http://", 7) == 0)
			p = line + i;
		if (p == NULL) {
			i++;
			continue;
		}
		size_t start = i;
		size_t end = start;
		while (end < len) {
			unsigned char c = (unsigned char) line[end];
			if (c <= 0x20 || strchr ("<>\"'()[]{}", c) != NULL)
				break;
			end++;
		}
		while (end > start && strchr (".,;:!?", line[end - 1]) != NULL)
			end--;
		if (end > start + 10)
			listing_add_link (&m->links, (ListingLink) { { start, end }, FACE_LINK, NULL, NULL });
		i = end > i ? end : i + 1;
	}
}

static void
view_rule (Mail *vv, StrBuf *sb, int width, enum ViewLineKind kind)
{
	bool u = tui_unicode ();
	StrBuf line;
	sb_init (&line);
	sb_addc (&line, ' ');
	if (kind != VL_HR)
		sb_add (&line, !u ? "+" : kind == VL_BOX_TOP ? "╭" : "╰");
	sb_add_repeat (&line, u ? "─" : "-", width);
	if (kind != VL_HR)
		sb_add (&line, !u ? "+" : kind == VL_BOX_TOP ? "╮" : "╯");
	view_push_line (vv, sb, line.s, &(ViewLine) { .kind = kind });
	sb_free (&line);
}

static void
view_attachments (const MailDetail *d, StrBuf *line, ListingLinks *links, int room)
{
	for (size_t i = 0; i < d->natts && i < VIEW_MAX_LINKS; i++) {
		char size[24];
		format_size_human (d->atts[i].size_bytes, size);
		char *pill = xasprintf ("[%zu: %s (%s)]", i + 1, d->atts[i].filename, size);
		int width = tui_width (pill, strlen (pill));
		if (i && width + 2 > room) {
			free (pill);
			break;
		}
		if (i) {
			sb_add (line, "  ");
			room -= 2;
		}
		size_t start = line->len;
		if (width > room)
			sb_add_fitted (line, pill, room);
		else
			sb_add (line, pill);
		listing_add_link (links, (ListingLink) { { start, line->len }, FACE_LINK, NULL, NULL });
		room -= width;
		free (pill);
	}
	sb_add_spaces (line, room);
}

static void
view_card (Mail *vv, StrBuf *sb, int width, const char *from, const char *badge)
{
	const MailDetail *d = vv->detail;
	enum CardField { SUBJECT, REQUIRED, OPTIONAL, ATTACHMENTS };
	const struct { const char *label, *value; enum CardField kind; } rows[] = {
		{ "Subject", d->subject, SUBJECT }, { "From", from, REQUIRED },
		{ "To", d->to_addr, OPTIONAL }, { "Cc", d->cc_addr, OPTIONAL },
		{ "Date", d->date_raw, OPTIONAL }, { "Attach", NULL, ATTACHMENTS },
	};
	bool u = tui_unicode ();
	view_rule (vv, sb, width, VL_BOX_TOP);
	for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
		const char *value = rows[i].value;
		enum CardField kind = rows[i].kind;
		if ((kind == ATTACHMENTS && !d->natts) || (kind == OPTIONAL && (!value || !*value)))
			continue;
		ViewLine m = { .kind = VL_BOX_ROW };
		StrBuf line;
		sb_init (&line);
		sb_add (&line, u ? " │ " : " | ");
		m.key_start = line.len;
		sb_add_fitted (&line, rows[i].label, 8);
		m.key_end = line.len;
		sb_addc (&line, ' ');
		int room = width - 2 - 8 - 1; /* margins, label and gap */
		if (kind == ATTACHMENTS)
			view_attachments (d, &line, &m.links, room);
		else {
			bool show_badge = kind == SUBJECT && badge && *badge;
			if (show_badge)
				room -= tui_width (badge, strlen (badge)) + 2;
			m.val_start = line.len;
			sb_add_fitted (&line, value, room);
			m.val_end = line.len;
			if (show_badge) {
				sb_add (&line, "  ");
				m.badge_start = line.len;
				sb_add (&line, badge);
				m.badge_end = line.len;
			}
		}
		sb_add (&line, u ? " │" : " |");
		view_push_line (vv, sb, line.s, &m);
		sb_free (&line);
	}
	view_rule (vv, sb, width, VL_BOX_BOT);
}

enum BodyState { PLAIN_BODY, IN_DIFF, IN_HUNK, IN_SIGNATURE };

static enum ViewLineKind
body_line_kind (const char *s, enum BodyState *state)
{
	if (str_eq (s, "-- ") || (*state != IN_HUNK && str_eq (s, "--")))
		*state = IN_SIGNATURE;
	if (*state == IN_SIGNATURE)
		return VL_SIG;
	if (strncmp (s, "diff --git ", 11) == 0) {
		*state = IN_DIFF;
		return VL_DIFF_FILE;
	}
	if (strncmp (s, "@@ ", 3) == 0) {
		*state = IN_HUNK;
		return VL_DIFF_HUNK;
	}
	if (!*s || *s == '>' || (*state == IN_HUNK && !strchr (" +-\\", *s)))
		*state = PLAIN_BODY;
	if (*s == '>') {
		int depth = 0;
		for (; *s == '>' || *s == ' '; s++)
			depth += *s == '>';
		return depth >= 3 ? VL_QUOTE3 : depth == 2 ? VL_QUOTE2 : VL_QUOTE1;
	}
	if (*state == IN_DIFF || *state == IN_HUNK) {
		if (*state == IN_DIFF && (strncmp (s, "--- ", 4) == 0 || strncmp (s, "+++ ", 4) == 0))
			return VL_DIFF_FILE;
		if (*s == '+' || *s == '-')
			return *s == '+' ? VL_DIFF_ADD : VL_DIFF_DEL;
	}
	if (strncmp (s, "# ", 2) == 0 || strncmp (s, "## ", 3) == 0)
		return VL_HEADING;
	return strncmp (s, "──", strlen ("──")) == 0 ? VL_HR : VL_BODY;
}

static void
view_text (Mail *vv, StrBuf *sb, const char *text, bool raw_headers)
{
	enum BodyState state = PLAIN_BODY;
	const char *body = text;
	size_t heading = 0;
	bool file_hidden = false, hunk_hidden = false;
	StrBuf line;
	sb_init (&line);
	sb_addc (&line, ' ');
	while (*text) {
		size_t n = strcspn (text, "\n");
		const char *next = text + n;
		while (n && text[n - 1] == '\r')
			n--;
		line.len = 1;
		line.s[1] = '\0';
		sb_addn (&line, text, n);
		const char *s = line.s + 1;
		size_t offset = text - body;
		text = *next ? next + 1 : next;
		ViewLine m = { .kind = raw_headers ? VL_RAW_HDR : body_line_kind (s, &state) };
		if (state == PLAIN_BODY || state == IN_SIGNATURE) {
			heading = 0;
			file_hidden = hunk_hidden = false;
		}
		bool file = m.kind == VL_DIFF_FILE && *s == 'd';
		if (file || m.kind == VL_DIFF_HUNK) {
			if (!file && file_hidden)
				continue;
			char key[32];
			snprintf (key, sizeof key, "%zu", offset);
			Map *folded = vv->detail->folded;
			bool hidden = folded && map_get (folded, key);
			if (file) {
				file_hidden = hidden;
				hunk_hidden = false;
			} else
				hunk_hidden = hidden;
			heading = vv->rows.n;
			m.body_offset = offset;
			if (hidden)
				sb_add (&line, " ...");
		} else if (file_hidden || hunk_hidden)
			continue;
		m.diff_row = heading;
		if (!raw_headers)
			view_detect_urls (line.s, line.len, &m);
		view_push_line (vv, sb, line.s, &m);
	}
	sb_free (&line);
}

static void
mail_view_render (Mail *vv)
{
	if (vv == NULL || !buffer_is_live (vv->bp))
		return;
	Window *wp = window_showing (vv->bp);
	size_t width = (wp != NULL && wp->ewidth >= MAIL_MIN_WIDTH) ? wp->ewidth : 92;
	vv->vwidth = width;
	bool u = tui_unicode ();

	mail_view_clear_links (vv);

	StrBuf sb;
	sb_init (&sb);

	const MailDetail *d = vv->detail;
	int inner_w = (int) MIN (width - 2, (size_t) 112) - 2;
	if (d != NULL) {
		/* Subject + Star/Unread/Reply badges */
		StrBuf badge;
		sb_init (&badge);
		if (d->flagged)
			sb_add (&badge, u ? "\xe2\x98\x85" : "*");
		if (d->answered) {
			if (badge.len > 0) sb_addc (&badge, ' ');
			sb_add (&badge, u ? "\xe2\x86\xb3" : "Re");
		}
		if (!d->seen) {
			if (badge.len > 0) sb_addc (&badge, ' ');
			sb_add (&badge, u ? "\xe2\x97\x8f NEW" : "NEW");
		}

		/* From */
		char *from_disp = (d->from_name[0] != '\0' && d->from_addr[0] != '\0' &&
				   strcasecmp (d->from_name, d->from_addr) != 0)
			? xasprintf ("%s <%s>", d->from_name, d->from_addr)
			: xstrdup (d->from_addr[0] != '\0' ? d->from_addr : d->from_name);
		view_card (vv, &sb, inner_w, from_disp, badge.s);
		free (from_disp);
		sb_free (&badge);

		/* Action toolbar */
		{
			ViewLine m = { .kind = VL_TOOLBAR };
			StrBuf lb;
			sb_init (&lb);
			sb_addc (&lb, ' ');
			const MailAction actions[] = {
				{ "[r Reply]", FACE_SUCCESS, "mail-view-reply" },
				{ "[R All]", FACE_LINK, "mail-view-reply-all" },
				{ "[F Fwd]", FACE_LINK, "mail-view-forward" },
				{ d->flagged ? "[! Unstar]" : "[! Star]", FACE_WARNING, "mail-view-toggle-star" },
				{ d->seen ? "[N Unread]" : "[N Read]", FACE_LINK, "mail-view-toggle-unread" },
				{ "[D Del]", FACE_ERROR, "mail-view-delete" },
				{ d->natts > 0 ? "[a Save]" : NULL, FACE_LINK, "mail-view-save-attachment" },
				{ d->has_html ? "[H HTML]" : NULL, FACE_LINK, "mail-view-open-html" },
				{ "[T TODO]", FACE_LINK, "mail-view-create-todo" },
				{ "[q Close]", FACE_LINK, "mail-view-quit" },
			};
			mail_actions (&m.links, &lb, actions, sizeof actions / sizeof *actions);
			view_push_line (vv, &sb, lb.s, &m);
			sb_free (&lb);
		}
		view_push_line (vv, &sb, "", &(ViewLine) { .kind = VL_BODY });
		if (vv->show_raw_headers && d->raw_headers && *d->raw_headers) {
			view_text (vv, &sb, d->raw_headers, true);
			view_rule (vv, &sb, inner_w, VL_HR);
		}
	}

	const ViewLine status = { .kind = VL_STATUS };
	if (vv->loading_body || vv->load_error) {
		char *msg = vv->loading_body ? xasprintf (" %s Fetching message body from IMAP...", spinner_glyph ())
			: xasprintf (" Error loading message: %s", vv->load_error);
		view_push_line (vv, &sb, msg, &status);
		free (msg);
	} else if (d && d->text_body && *d->text_body)
		view_text (vv, &sb, d->text_body, false);
	else if (d)
		view_push_line (vv, &sb, " (Empty message body)", &status);

	Buffer *bp = vv->bp;
	buffer_replace_listing (bp, ev_of (sb.s, sb.len, eol_lf));
	sb_free (&sb);
	buffer_goto_offset (bp, 0);
	thisflag |= FLAG_NEED_RESYNC;
}

/*--------------------------------------------------------------------------
 * Syntax Highlighters for *Mail*, *Mail View*, and *Mail Compose*
 *--------------------------------------------------------------------------*/

static int
mail_index_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o,
		      size_t len, int start_state, const char **face_names)
{
	(void) mode;
	(void) start_state;
	Mail *mv = bp->mail;
	if (mv == NULL || mv->kind != MB_INDEX || line_idx >= mv->rows.n)
		return SYNTAX_STATE_NORMAL;

	const IndexLine *ln = &mv->ilines[line_idx];
	switch (ln->kind) {
	case IL_HEADER:
		syntax_paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		syntax_paint_span (face_names, len, 0, ln->subj_start, FACE_TUI_KEY);
		syntax_paint_span (face_names, len, ln->subj_start, ln->subj_end, FACE_TUI_TITLE);
		syntax_paint_span (face_names, len, ln->sender_start, ln->sender_end, FACE_TUI_MUTED);
		syntax_paint_span (face_names, len, ln->date_start, ln->date_end,
			    mv->syncing ? FACE_WARNING : mv->sync_status != NULL ? FACE_ERROR : FACE_SUCCESS);
		break;
	case IL_TOOLBAR:
		syntax_paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		listing_paint_links (&mv->toolbar, face_names, len);
		break;
	case IL_RULE:
		syntax_paint_span (face_names, len, 0, len, FACE_TUI_BORDER);
		break;
	case IL_INFO:
		syntax_paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		break;
	case IL_MSG: {
		size_t pt = buffer_pt (bp);
		bool selected = (pt >= start_o && pt <= start_o + len);
		char mk = len > 0 ? buffer_get_char (bp, start_o) : ' ';
		const char *mk_face = mk == 'D' ? FACE_ERROR : mk == '*' ? FACE_WARNING : NULL;
		const MailSummary *ms = ln->msg_idx < mv->nmsgs ? &mv->msgs[ln->msg_idx] : NULL;
		if (selected) {
			syntax_paint_span (face_names, len, 0, len, FACE_PICKER_SELECTION);
			if (mk_face != NULL)
				syntax_paint_span (face_names, len, 0, 1, mk_face);
		} else if (ms != NULL) {
			bool unread = !ms->seen;
			syntax_paint_span (face_names, len, 0, len, FACE_DEFAULT);
			if (mk_face != NULL)
				syntax_paint_span (face_names, len, 0, 1, mk_face);
			if (unread)
				syntax_paint_span (face_names, len, ln->dot_start, ln->dot_end, FACE_TUI_KEY);
			if (ms->flagged)
				syntax_paint_span (face_names, len, ln->flag_start, ln->flag_end, FACE_WARNING);
			if (ms->has_attachments)
				syntax_paint_span (face_names, len, ln->att_start, ln->att_end, FACE_FONT_LOCK_TYPE);
			else if (ms->answered)
				syntax_paint_span (face_names, len, ln->att_start, ln->att_end, FACE_SUCCESS);
			syntax_paint_span (face_names, len, ln->sender_start, ln->sender_end,
				    mk == 'D' ? FACE_ERROR
				    : unread ? FACE_TUI_TITLE : FACE_FONT_LOCK_FUNCTION_NAME);
			if (ln->tree_end > ln->tree_start)
				syntax_paint_span (face_names, len, ln->tree_start, ln->tree_end, FACE_TUI_MUTED);
			syntax_paint_span (face_names, len, ln->subj_start, ln->subj_end,
				    mk_face != NULL ? mk_face
				    : unread ? FACE_TUI_TITLE : FACE_DEFAULT);
			syntax_paint_span (face_names, len, ln->date_start, ln->date_end,
				    unread ? FACE_TUI_KEY : FACE_TUI_MUTED);
		}
		break;
	}
	}
	return SYNTAX_STATE_NORMAL;
}

static int
mail_view_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o,
		     size_t len, int start_state, const char **face_names)
{
	(void) mode;
	(void) start_o;
	(void) start_state;
	Mail *vv = bp->mail;
	if (vv == NULL || vv->kind != MB_VIEW || line_idx >= vv->rows.n)
		return SYNTAX_STATE_NORMAL;

	const ViewLine *ln = &vv->vlines[line_idx];
	static const char *const base[] = {
		[VL_BOX_TOP] = FACE_TUI_BORDER, [VL_BOX_BOT] = FACE_TUI_BORDER,
		[VL_BOX_ROW] = FACE_TUI_BORDER, [VL_TOOLBAR] = FACE_TUI_MUTED,
		[VL_RAW_HDR] = FACE_TUI_MUTED, [VL_BODY] = FACE_DEFAULT,
		[VL_QUOTE1] = FACE_MARKDOWN_BLOCKQUOTE, [VL_QUOTE2] = FACE_FONT_LOCK_TYPE,
		[VL_QUOTE3] = FACE_FONT_LOCK_COMMENT, [VL_SIG] = FACE_TUI_MUTED,
		[VL_HEADING] = FACE_MARKDOWN_HEADER_2, [VL_HR] = FACE_TUI_BORDER,
		[VL_DIFF_FILE] = FACE_MAGIT_DIFF_FILE_HEADING, [VL_DIFF_HUNK] = FACE_MAGIT_DIFF_HUNK_HEADING,
		[VL_DIFF_ADD] = FACE_MAGIT_DIFF_ADDED, [VL_DIFF_DEL] = FACE_MAGIT_DIFF_REMOVED,
		[VL_STATUS] = FACE_WARNING,
	};
	syntax_paint_span (face_names, len, 0, len,
			   ln->kind == VL_STATUS && vv->load_error != NULL ? FACE_ERROR : base[ln->kind]);
	if (ln->kind == VL_BOX_ROW) {
		syntax_paint_span (face_names, len, ln->key_start, ln->key_end, FACE_TUI_MUTED);
		syntax_paint_span (face_names, len, ln->val_start, ln->val_end,
				   line_idx == 1 ? FACE_TUI_TITLE : line_idx == 2 ? FACE_TUI_KEY : FACE_DEFAULT);
		syntax_paint_span (face_names, len, ln->badge_start, ln->badge_end, FACE_WARNING);
	}
	listing_paint_links (&ln->links, face_names, len);
	return SYNTAX_STATE_NORMAL;
}

static int
mail_compose_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o,
			size_t len, int start_state, const char **face_names)
{
	(void) mode;
	(void) line_idx;
	/* State 0 = headers, state 1 = body after separator. */
	char *line = xmalloc (len + 1);
	for (size_t i = 0; i < len; i++)
		line[i] = buffer_get_char (bp, start_o + i);
	line[len] = '\0';

	int next_state = start_state;
	if (start_state == 0) {
		if (strcmp (line, MAIL_SEP) == 0) {
			syntax_paint_span (face_names, len, 0, len, FACE_TUI_BORDER);
			next_state = 1;
		} else {
			char *colon = strchr (line, ':');
			if (colon != NULL && (size_t) (colon - line) <= 16) {
				size_t klen = (size_t) (colon - line) + 1;
				syntax_paint_span (face_names, len, 0, klen, FACE_TUI_KEY);
				syntax_paint_span (face_names, len, klen, len, FACE_DEFAULT);
			}
		}
	} else {
		if (len > 0 && line[0] == '>')
			syntax_paint_span (face_names, len, 0, len, FACE_MARKDOWN_BLOCKQUOTE);
	}
	free (line);
	return next_state;
}

static const Mode mail_index_hl_mode = { "Mail", mail_index_scan_line, NULL, NULL, 0 };
static const Mode mail_view_hl_mode = { "Mail View", mail_view_scan_line, NULL, NULL, 0 };
static const Mode mail_compose_hl_mode = { "Mail Compose", mail_compose_scan_line, NULL, NULL, 0 };

/*--------------------------------------------------------------------------
 * Links & Mouse Click Handling
 *--------------------------------------------------------------------------*/

static const ListingLink *
mail_button_at (const Mail *mb, size_t idx, size_t col)
{
	if (mb->kind == MB_VIEW)
		return listing_link_at (&mb->vlines[idx].links, col);
	if (mb->kind == MB_INDEX && mb->ilines[idx].kind == IL_TOOLBAR)
		return listing_link_at (&mb->toolbar, col);
	return NULL;
}

static char *
mail_url (Mail *mb, size_t idx, LinkSpan span)
{
	char *url = xmalloc (span.end - span.start + 1);
	for (size_t i = span.start; i < span.end; i++)
		url[i - span.start] = buffer_get_char (mb->bp, mb->rows.starts[idx] + i);
	url[span.end - span.start] = '\0';
	return url;
}

bool
mail_link_at (Buffer *bp, size_t lo, size_t i, LinkSpan *span, char **target, enum LinkKind *kind)
{
	if (bp == NULL || bp->mail == NULL)
		return false;
	Mail *mb = bp->mail;
	size_t idx = offset_index_at (&mb->rows, lo);
	if (idx >= mb->rows.n)
		return false;
	const ListingLink *link = mail_button_at (mb, idx, i);
	if (link != NULL) {
		*span = link->span;
		*kind = LINK_ACTION;
		if (link->command != NULL) {
			const LispFunc *cmd = lisp_func_find (link->command);
			*target = xstrdup (cmd != NULL ? cmd->doc : link->command);
		} else if (mb->kind == MB_INDEX)
			*target = xstrdup ("Sync the current mailbox.");
		else if (mb->vlines[idx].kind == VL_BOX_ROW)
			*target = xstrdup ("Save this attachment.");
		else
			*target = mail_url (mb, idx, *span);
	} else if (mb->kind == MB_INDEX) {
		const IndexLine *ln = &mb->ilines[idx];
		if (ln->kind != IL_MSG || ln->msg_idx >= mb->nmsgs || i < ln->subj_start || i >= ln->subj_end)
			return false;
		*span = (LinkSpan) { ln->subj_start, ln->subj_end };
		*target = xstrdup (mb->msgs[ln->msg_idx].subject);
		*kind = LINK_FILE;
	} else
		return false;
	return true;
}

static bool mail_save_attachment_interactive (MailDetail *d, int att_idx);
static bool mail_export_and_open_html (MailDetail *d);
static bool mail_create_todo_from (const char *subject, const char *from_name, const char *from_addr,
				   const char *date_raw, const char *snippet);
static bool mail_reply_message (const MailDetail *d, const MailSummary *ms, bool reply_all, bool forward);
static bool mail_toggle_flag (const char *folder, long uid, const char *flag_name, bool currently_set);
static bool mail_delete_uid (const char *folder, long uid);

bool
mail_follow_link (size_t o)
{
	if (cur_bp == NULL || cur_bp->mail == NULL)
		return false;
	Mail *mb = cur_bp->mail;
	size_t idx = offset_index_at (&mb->rows, o);
	if (idx >= mb->rows.n)
		return false;
	/* The whole message row opens, although only its subject is underlined. */
	if (mb->kind == MB_INDEX && mb->ilines[idx].kind == IL_MSG) {
		size_t mi = mb->ilines[idx].msg_idx;
		if (mi >= mb->nmsgs)
			return false;
		mb->last_selected_uid = mb->msgs[mi].uid;
		return mail_open_message (mb->folder, mb->last_selected_uid, MO_OTHER_WINDOW);
	}
	const ListingLink *link = mail_button_at (mb, idx, o - mb->rows.starts[idx]);
	if (link == NULL)
		return false;
	if (link->command != NULL)
		return funcall (link->command);
	if (mb->kind == MB_INDEX)
		return mail_start_sync (mb, false);
	const ViewLine *ln = &mb->vlines[idx];
	if (ln->kind == VL_BOX_ROW)
		return mb->detail != NULL && mail_save_attachment_interactive (mb->detail, (int) (link - ln->links.items));
	char *url = mail_url (mb, idx, link->span);
	open_url_external (url);
	free (url);
	return true;
}

void
mail_redisplay (void)
{
	int64_t now = monotonic_ms ();
	bool spin_tick = (now - last_spinner_ms >= 140);
	if (spin_tick)
		last_spinner_ms = now;

	if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
		Window *wp = window_showing (mail_index_view->bp);
		if (wp != NULL) {
			size_t w = wp->ewidth >= MAIL_MIN_WIDTH ? wp->ewidth : 96;
			if (w != mail_index_view->width || (mail_index_view->syncing && spin_tick))
				mail_index_render (mail_index_view, index_current_uid (mail_index_view));
		}
	}
	if (mail_reader_view != NULL && buffer_is_live (mail_reader_view->bp)) {
		Window *wp = window_showing (mail_reader_view->bp);
		if (wp != NULL) {
			size_t w = wp->ewidth >= MAIL_MIN_WIDTH ? wp->ewidth : 92;
			if (w != mail_reader_view->vwidth || (mail_reader_view->loading_body && spin_tick))
				mail_view_render (mail_reader_view);
		}
	}
}

bool
mail_is_index (const Buffer *bp)
{
	return bp != NULL && bp->mail != NULL && bp->mail->kind == MB_INDEX;
}

void
mail_free (Buffer *bp)
{
	if (bp == NULL || bp->mail == NULL)
		return;
	Mail *mb = bp->mail;
	if (mail_index_view == mb)
		mail_index_view = NULL;
	if (mail_reader_view == mb)
		mail_reader_view = NULL;

	/* Detach any pending jobs referencing this buffer. */
	for (MailJob *j = mail_jobs; j != NULL; j = j->next)
		if (j->target_bp == bp)
			j->target_bp = NULL;

	free (mb->email);
	free (mb->folder);
	free (mb->exclude_label);
	free (mb->query);
	free (mb->sync_status);
	mail_index_clear_msgs (mb);
	free (mb->ilines);
	free (mb->toolbar.items);
	free (mb->rows.starts);
	if (mb->marks != NULL)
		map_free (mb->marks, NULL);
	if (mb->killed != NULL)
		map_free (mb->killed, NULL);

	mail_detail_free (mb->detail);
	free (mb->loading_folder);
	free (mb->load_error);
	if (mb->kind == MB_VIEW)
		mail_view_clear_links (mb);
	free (mb->vlines);

	free (mb->in_reply_to);
	free (mb->references);
	free (mb->reply_folder);

	free (mb);
	bp->mail = NULL;
}

/*--------------------------------------------------------------------------
 * Opening Messages (Split Pager like Neomutt pager_index_lines)
 *--------------------------------------------------------------------------*/

static Mail *
ensure_reader_buffer (void)
{
	if (mail_reader_view != NULL && buffer_is_live (mail_reader_view->bp))
		return mail_reader_view;

	Buffer *bp = create_auto_buffer (MAIL_VIEW_BUF);
	bp->temporary = false;
	buffer_init_listing (bp, mail_view_map, &mail_view_hl_mode);
	mail_apply_clean_vars (bp, false, true);

	Mail *vv = xzalloc (sizeof *vv);
	vv->kind = MB_VIEW;
	vv->bp = bp;
	bp->mail = vv;
	mail_reader_view = vv;
	return vv;
}

static void
show_reader_split (Buffer *view_bp, bool focus_view)
{
	Window *vwp = window_showing (view_bp);
	if (vwp != NULL) {
		if (focus_view)
			window_set_current (vwp);
		return;
	}
	Window *orig = cur_wp;
	if (head_wp != NULL && head_wp->next == NULL && orig->fheight >= 12 &&
	    funcall ("split-window")) {
		Window *bot = orig->next;
		if (bot != NULL) {
			window_show_buffer (bot, view_bp, 0);
			if (focus_view)
				window_set_current (bot);
			return;
		}
	}
	Window *target = window_for_link (orig, view_bp);
	if (target != NULL) {
		window_show_buffer (target, view_bp, 0);
		if (focus_view)
			window_set_current (target);
	}
}

static bool
mail_open_message (const char *folder, long uid, enum MailOpenMode mode)
{
	if (uid <= 0)
		return false;
	const char *fld = folder != NULL ? folder : "INBOX";
	bool peek = (mode == MO_PEEK);
	Mail *vv = ensure_reader_buffer ();
	if (mode == MO_SAME_WINDOW)
		buffer_switch_to (vv->bp, true);
	else
		show_reader_split (vv->bp, mode == MO_OTHER_WINDOW);

	/* Seed header card immediately from index summary so the reader appears instantaneously. */
	if (mail_index_view != NULL) {
		for (size_t i = 0; i < mail_index_view->nmsgs; i++) {
			const MailSummary *ms = &mail_index_view->msgs[i];
			if (ms->uid == uid) {
				MailDetail *pre = xzalloc (sizeof *pre);
				pre->uid = ms->uid;
				pre->folder = xstrdup (fld);
				pre->message_id = xstrdup (ms->message_id);
				pre->in_reply_to = xstrdup (ms->in_reply_to);
				pre->references = xstrdup (ms->references);
				pre->from_name = xstrdup (ms->from_name);
				pre->from_addr = xstrdup (ms->from_addr);
				pre->to_addr = xstrdup (ms->to_addr);
				pre->cc_addr = xstrdup ("");
				pre->subject = xstrdup (ms->subject);
				pre->date_ts = ms->date_ts;
				pre->date_raw = xstrdup (ms->date_raw);
				pre->seen = peek ? ms->seen : true;
				pre->flagged = ms->flagged;
				pre->answered = ms->answered;
				pre->text_body = xstrdup ("");
				pre->raw_headers = xstrdup ("");
				mail_detail_free (vv->detail);
				vv->detail = pre;
				break;
			}
		}
	}

	vv->loading_uid = uid;
	free (vv->loading_folder);
	vv->loading_folder = xstrdup (fld);
	free (vv->load_error);
	vv->load_error = NULL;
	vv->loading_body = true;
	vv->show_raw_headers = false;
	mail_view_render (vv);

	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	char uid_s[32];
	snprintf (uid_s, sizeof uid_s, "%ld", uid);
	const char *argv[10];
	size_t argc = 0;
	argv[argc++] = helper;
	argv[argc++] = "fetch";
	argv[argc++] = "--folder";
	argv[argc++] = fld;
	argv[argc++] = "--uid";
	argv[argc++] = uid_s;
	if (peek)
		argv[argc++] = "--peek";
	argv[argc] = NULL;

	MailJob *j = mail_job_start (MJ_FETCH, argv, fld, uid, NULL, NULL);
	free (helper);
	return j != NULL;
}

/*--------------------------------------------------------------------------
 * Actions: Flags, Delete, Attachments, HTML Preview, TODO Integration
 *--------------------------------------------------------------------------*/

static bool
mail_flag_uids (const char *folder, const long *uids, size_t n, const char *flag_name, bool set_val)
{
	if (uids == NULL || n == 0)
		return false;
	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	char *csv = uids_to_csv (uids, n);
	const char *fld = folder != NULL ? folder : "INBOX";
	const char *state = set_val ? "set" : "clear";
	const char *argv[] = {
		helper, "flag", "--folder", fld, "--uids", csv,
		"--name", flag_name, "--state", state, NULL
	};
	MailJob *j = mail_job_start (MJ_FLAG, argv, fld, uids[0], flag_name, NULL);
	free (helper);
	free (csv);
	if (j == NULL)
		return false;

	/* Batch UIDs follow index order; the reader supplies a single UID. */
	Mail *mv = mail_index_view;
	if (mv != NULL && buffer_is_live (mv->bp)) {
		for (size_t i = 0, k = 0; i < mv->nmsgs && k < n; i++) {
			MailSummary *ms = &mv->msgs[i];
			if (ms->uid != uids[k])
				continue;
			k++;
			if (strcmp (flag_name, "seen") == 0 && ms->seen != set_val) {
				ms->seen = set_val;
				mv->unread_count = MAX (0, mv->unread_count + (set_val ? -1 : 1));
			} else if (strcmp (flag_name, "flagged") == 0 && ms->flagged != set_val) {
				ms->flagged = set_val;
				mv->starred_count = MAX (0, mv->starred_count + (set_val ? 1 : -1));
			}
		}
		mail_index_render (mv, index_current_uid (mv));
	}
	if (mail_reader_view != NULL && mail_reader_view->detail != NULL) {
		for (size_t k = 0; k < n; k++) {
			if (mail_reader_view->detail->uid == uids[k]) {
				if (strcmp (flag_name, "seen") == 0)
					mail_reader_view->detail->seen = set_val;
				else if (strcmp (flag_name, "flagged") == 0)
					mail_reader_view->detail->flagged = set_val;
				mail_view_render (mail_reader_view);
				break;
			}
		}
	}
	return true;
}

static bool
mail_toggle_flag (const char *folder, long uid, const char *flag_name, bool currently_set)
{
	return mail_flag_uids (folder, &uid, 1, flag_name, !currently_set);
}

static bool
mail_delete_uids (const char *folder, const long *uids, size_t n, const char *what_label)
{
	if (uids == NULL || n == 0)
		return false;
	int ans = (n == 1 && what_label != NULL)
		? minibuf_read_y_or_n ("Delete `%s'? ", what_label)
		: minibuf_read_y_or_n ("Delete %zu %s? ", n, what_label != NULL ? what_label : "messages");
	if (ans != 1) {
		minibuf_clear ();
		return false;
	}
	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	char *csv = uids_to_csv (uids, n);
	const char *fld = folder != NULL ? folder : "INBOX";
	const char *argv[] = { helper, "delete", "--folder", fld, "--uids", csv, NULL };
	MailJob *j = mail_job_start (MJ_DELETE, argv, fld, uids[0], NULL, NULL);
	free (helper);
	free (csv);
	if (j != NULL) {
		if (mail_index_view != NULL) {
			for (size_t i = 0; i < n; i++)
				set_uid_mark (mail_index_view, uids[i], ' ');
		}
		minibuf_write ("Deleting %zu message%s...", n, n == 1 ? "" : "s");
	}
	return j != NULL;
}

static bool
mail_delete_uid (const char *folder, long uid)
{
	return mail_delete_uids (folder, &uid, 1, "message");
}

static bool
mail_save_attachment_interactive (MailDetail *d, int att_idx)
{
	if (d == NULL || d->natts == 0) {
		minibuf_error ("This message has no attachments");
		return false;
	}
	if (att_idx < 0 || (size_t) att_idx >= d->natts) {
		if (d->natts == 1) {
			att_idx = 0;
		} else {
			StrVec names = { NULL, 0, 0 };
			StrVec anns = { NULL, 0, 0 };
			for (size_t i = 0; i < d->natts; i++) {
				char sz[24];
				format_size_human (d->atts[i].size_bytes, sz);
				char *ann = xasprintf ("%s · %s", d->atts[i].content_type, sz);
				sv_push (&names, d->atts[i].filename);
				sv_push (&anns, ann);
				free (ann);
			}
			char *chosen = picker_read_name ("Save attachment: ", &names, &anns, NULL, true, 0);
			att_idx = -1;
			if (chosen != NULL) {
				for (size_t i = 0; i < names.n; i++) {
					if (strcmp (names.v[i], chosen) == 0) {
						att_idx = (int) i;
						break;
					}
				}
				free (chosen);
			}
			sv_clear (&names); free (names.v);
			sv_clear (&anns); free (anns.v);
			if (att_idx < 0)
				return false;
		}
	}

	const MailAttachment *ma = &d->atts[att_idx];
	char *home = get_home_dir ();
	char *dl = path_join (home, "Downloads");
	free (home);
	char *def_dest = path_join (dl, ma->filename);
	free (dl);
	char *dest = minibuf_read ("Save `%s' to: ", def_dest, ma->filename);
	free (def_dest);
	if (dest == NULL)
		return funcall ("keyboard-quit");
	if (dest[0] == '\0') {
		free (dest);
		return false;
	}

	char *helper = mail_find_helper (true);
	if (helper == NULL) {
		free (dest);
		return false;
	}
	char uid_s[32], idx_s[16];
	snprintf (uid_s, sizeof uid_s, "%ld", d->uid);
	snprintf (idx_s, sizeof idx_s, "%d", ma->idx);
	const char *argv[] = {
		helper, "save-attachment", "--folder", d->folder, "--uid", uid_s,
		"--index", idx_s, "--dest", dest, NULL
	};
	StrBuf out;
	sb_init (&out);
	int rc = 0;
	bool ok = run_helper_sync (argv, &out, &rc);
	free (helper);
	if (ok) {
		minibuf_write ("Saved attachment to %s", dest);
	} else {
		char *why = extract_error_msg (out.s, out.len, rc);
		minibuf_error ("Save failed: %s", why);
		free (why);
	}
	sb_free (&out);
	free (dest);
	return ok;
}

static bool
mail_export_and_open_html (MailDetail *d)
{
	if (d == NULL || !d->has_html) {
		minibuf_error ("This message has no HTML part");
		return false;
	}
	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	char *home = get_home_dir ();
	char *dest = xasprintf ("%s/.xzile.d/mail-preview-%ld.html", home, d->uid);
	free (home);
	char uid_s[32];
	snprintf (uid_s, sizeof uid_s, "%ld", d->uid);
	const char *argv[] = {
		helper, "export-html", "--folder", d->folder, "--uid", uid_s, "--dest", dest, NULL
	};
	StrBuf out;
	sb_init (&out);
	int rc = 0;
	bool ok = run_helper_sync (argv, &out, &rc);
	free (helper);
	if (!ok) {
		char *why = extract_error_msg (out.s, out.len, rc);
		minibuf_error ("HTML export failed: %s", why);
		free (why);
		sb_free (&out);
		free (dest);
		return false;
	}
	sb_free (&out);

	char *viewer = process_find_helper ("html-preview-program");
	if (viewer == NULL)
		viewer = process_find_program ("xdg-open");
	if (viewer == NULL)
		viewer = process_find_program ("open");
	if (viewer == NULL) {
		minibuf_write ("Exported HTML to %s (no viewer found)", dest);
		free (dest);
		return true;
	}
	const char *vargv[] = { viewer, dest, NULL };
	process_launch (vargv, NULL);
	free (viewer);
	minibuf_write ("Opened HTML preview for %s", d->subject);
	free (dest);
	return true;
}

static bool
mail_create_todo_from (const char *subject, const char *from_name, const char *from_addr,
		       const char *date_raw, const char *snippet)
{
	char *todo_cli = process_find_program ("xzile-todo");
	if (todo_cli == NULL && file_is_exec ("scripts/xzile-todo"))
		todo_cli = xstrdup ("scripts/xzile-todo");
	if (todo_cli == NULL) {
		minibuf_error ("`xzile-todo' not found on PATH");
		return false;
	}
	char *title = xasprintf ("Email: %s", subject != NULL && subject[0] != '\0' ? subject : "(No Subject)");
	StrBuf body;
	sb_init (&body);
	sb_addf (&body, "From: %s <%s>\n",
		 from_name != NULL ? from_name : "", from_addr != NULL ? from_addr : "");
	if (date_raw != NULL && date_raw[0] != '\0')
		sb_addf (&body, "Date: %s\n", date_raw);
	if (snippet != NULL && snippet[0] != '\0')
		sb_addf (&body, "\n%s\n", snippet);

	const char *argv[] = { todo_cli, "add", title, "--body", body.s, NULL };
	StrBuf out;
	sb_init (&out);
	int rc = 0;
	bool ok = run_helper_sync (argv, &out, &rc);
	free (todo_cli);
	free (title);
	sb_free (&body);
	if (ok)
		minibuf_write ("Added email to *TODO* (C-x t to view)");
	else
		minibuf_error ("Failed to add TODO (status %d)", rc);
	sb_free (&out);
	return ok;
}

/*--------------------------------------------------------------------------
 * *Mail Compose* Buffer (Real Editable Emacs/Neomutt Draft)
 *--------------------------------------------------------------------------*/

static bool
has_prefix_nocase (const char *s, const char *pfx)
{
	size_t n = strlen (pfx);
	return strncasecmp (s, pfx, n) == 0;
}

static bool
mail_open_compose (const char *to, const char *cc, const char *subject,
		   const char *body, const char *in_reply_to, const char *references,
		   const char *reply_folder, long reply_uid)
{
	Buffer *bp = create_auto_buffer (MAIL_COMPOSE_BUF);
	bp->temporary = false;
	bp->keymap = mail_compose_map;
	mail_apply_clean_vars (bp, false, false);
	buffer_set_highlighter (bp, &mail_compose_hl_mode);

	Mail *cm = xzalloc (sizeof *cm);
	cm->kind = MB_COMPOSE;
	cm->bp = bp;
	cm->in_reply_to = in_reply_to != NULL ? xstrdup (in_reply_to) : xstrdup ("");
	cm->references = references != NULL ? xstrdup (references) : xstrdup ("");
	cm->reply_folder = reply_folder != NULL ? xstrdup (reply_folder) : xstrdup ("");
	cm->reply_uid = reply_uid;
	bp->mail = cm;

	const char *from_email = (mail_index_view != NULL && mail_index_view->email != NULL)
		? mail_index_view->email : "zeyi2@nekoarch.cc";

	StrBuf sb;
	sb_init (&sb);
	sb_addf (&sb, "From: %s\n", from_email);
	size_t to_off = sb.len + 4;
	sb_addf (&sb, "To: %s\n", to != NULL ? to : "");
	sb_addf (&sb, "Cc: %s\n", cc != NULL ? cc : "");
	size_t subj_off = sb.len + 9;
	sb_addf (&sb, "Subject: %s\n", subject != NULL ? subject : "");
	sb_add (&sb, "Attach: \n");
	sb_add (&sb, MAIL_SEP "\n");
	size_t body_off = sb.len;
	if (body != NULL && body[0] != '\0')
		sb_add (&sb, body);
	else
		sb_addc (&sb, '\n');

	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_of (sb.s, sb.len, eol_lf));
	bp->modified = false;
	sb_free (&sb);

	buffer_switch_to (bp, true);
	if (to == NULL || to[0] == '\0')
		buffer_goto_offset (bp, to_off);
	else if (subject == NULL || subject[0] == '\0')
		buffer_goto_offset (bp, subj_off);
	else
		buffer_goto_offset (bp, body_off);

	minibuf_write ("Compose: C-c C-c send · C-c C-a attach · C-c C-k cancel · C-x C-d voice");
	return true;
}

static bool
mail_reply_message (const MailDetail *d, const MailSummary *ms, bool reply_all, bool forward)
{
	const char *from_name = d != NULL ? d->from_name : (ms != NULL ? ms->from_name : "");
	const char *from_addr = d != NULL ? d->from_addr : (ms != NULL ? ms->from_addr : "");
	const char *to_orig = d != NULL ? d->to_addr : (ms != NULL ? ms->to_addr : "");
	const char *cc_orig = d != NULL ? d->cc_addr : "";
	const char *subj_orig = d != NULL ? d->subject : (ms != NULL ? ms->subject : "");
	const char *date_raw = d != NULL ? d->date_raw : (ms != NULL ? ms->date_raw : "");
	const char *mid = d != NULL ? d->message_id : (ms != NULL ? ms->message_id : "");
	const char *refs_orig = d != NULL ? d->references : (ms != NULL ? ms->references : "");
	const char *orig_body = d != NULL ? d->text_body : (ms != NULL ? ms->snippet : "");
	const char *fld = d != NULL ? d->folder
		: (mail_index_view != NULL && mail_index_view->folder != NULL ? mail_index_view->folder : "INBOX");
	long uid = d != NULL ? d->uid : (ms != NULL ? ms->uid : 0);

	char *to = NULL;
	char *cc = NULL;
	char *subj = NULL;
	if (forward) {
		to = xstrdup ("");
		cc = xstrdup ("");
		subj = has_prefix_nocase (subj_orig, "fwd:") || has_prefix_nocase (subj_orig, "fw:")
			? xstrdup (subj_orig) : xasprintf ("Fwd: %s", subj_orig);
	} else {
		to = xstrdup (from_addr);
		if (reply_all) {
			StrBuf cb;
			sb_init (&cb);
			if (to_orig != NULL && to_orig[0] != '\0')
				sb_add (&cb, to_orig);
			if (cc_orig != NULL && cc_orig[0] != '\0') {
				if (cb.len > 0) sb_add (&cb, ", ");
				sb_add (&cb, cc_orig);
			}
			cc = sb_take (&cb);
		} else {
			cc = xstrdup ("");
		}
		subj = has_prefix_nocase (subj_orig, "re:")
			? xstrdup (subj_orig) : xasprintf ("Re: %s", subj_orig);
	}

	StrBuf body;
	sb_init (&body);
	sb_add (&body, "\n\n");
	if (forward) {
		sb_add (&body, "---------- Forwarded message ----------\n");
		sb_addf (&body, "From: %s <%s>\n", from_name, from_addr);
		if (date_raw[0] != '\0')
			sb_addf (&body, "Date: %s\n", date_raw);
		sb_addf (&body, "Subject: %s\n\n", subj_orig);
		sb_add (&body, orig_body != NULL ? orig_body : "");
		sb_addc (&body, '\n');
	} else {
		sb_addf (&body, "On %s, %s wrote:\n",
			 date_raw[0] != '\0' ? date_raw : "earlier",
			 from_name[0] != '\0' ? from_name : from_addr);
		const char *p = orig_body != NULL ? orig_body : "";
		while (*p != '\0') {
			const char *nl = strchr (p, '\n');
			size_t len = nl != NULL ? (size_t) (nl - p) : strlen (p);
			sb_add (&body, len > 0 && p[0] == '>' ? ">" : "> ");
			sb_addn (&body, p, len);
			sb_addc (&body, '\n');
			if (nl == NULL)
				break;
			p = nl + 1;
		}
	}

	char *refs = NULL;
	if (!forward && mid[0] != '\0') {
		if (refs_orig[0] != '\0')
			refs = xasprintf ("%s %s", refs_orig, mid);
		else
			refs = xstrdup (mid);
	}

	bool ok = mail_open_compose (to, cc, subj, body.s, forward ? "" : mid, refs != NULL ? refs : "",
				     forward ? "" : fld, forward ? 0 : uid);
	free (to);
	free (cc);
	free (subj);
	free (refs);
	sb_free (&body);
	return ok;
}

static char *
trim_dup (const char *s, size_t len)
{
	while (len > 0 && (*s == ' ' || *s == '\t' || *s == '\r')) {
		s++;
		len--;
	}
	while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r'))
		len--;
	return xstrndup (s, len);
}

static bool
F_mail_compose_send (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp == NULL || cur_bp->mail == NULL || cur_bp->mail->kind != MB_COMPOSE)
		return false;
	Mail *cm = cur_bp->mail;
	if (cm->sending) {
		minibuf_write ("Sending already in progress...");
		return false;
	}

	size_t blen = buffer_length (cur_bp);
	char *text = xmalloc (blen + 1);
	for (size_t i = 0; i < blen; i++)
		text[i] = buffer_get_char (cur_bp, i);
	text[blen] = '\0';

	char *to = NULL, *cc = NULL, *bcc = NULL, *subject = NULL;
	StrVec atts = { NULL, 0, 0 };
	const char *body = "";
	bool found_sep = false;

	const char *p = text;
	while (*p != '\0') {
		const char *nl = strchr (p, '\n');
		size_t llen = nl != NULL ? (size_t) (nl - p) : strlen (p);
		if (llen == strlen (MAIL_SEP) && strncmp (p, MAIL_SEP, llen) == 0) {
			body = nl != NULL ? nl + 1 : "";
			found_sep = true;
			break;
		}
		const char *colon = memchr (p, ':', llen);
		if (colon != NULL) {
			size_t klen = (size_t) (colon - p);
			const char *val = colon + 1;
			size_t vlen = llen - klen - 1;
			if (klen == 2 && strncasecmp (p, "To", 2) == 0) {
				free (to); to = trim_dup (val, vlen);
			} else if (klen == 2 && strncasecmp (p, "Cc", 2) == 0) {
				free (cc); cc = trim_dup (val, vlen);
			} else if (klen == 3 && strncasecmp (p, "Bcc", 3) == 0) {
				free (bcc); bcc = trim_dup (val, vlen);
			} else if (klen == 7 && strncasecmp (p, "Subject", 7) == 0) {
				free (subject); subject = trim_dup (val, vlen);
			} else if (klen == 6 && strncasecmp (p, "Attach", 6) == 0) {
				char *ap = trim_dup (val, vlen);
				if (ap[0] != '\0')
					sv_push (&atts, ap);
				free (ap);
			}
		}
		if (nl == NULL)
			break;
		p = nl + 1;
	}

	if (!found_sep) {
		minibuf_error ("Missing `%s' separator line", MAIL_SEP);
		goto fail;
	}
	if (to == NULL || to[0] == '\0') {
		minibuf_error ("Please fill in the To: header before sending");
		goto fail;
	}

	if (minibuf_read_y_or_n ("Send email to %s? ", to) != 1) {
		minibuf_clear ();
		goto fail;
	}

	StrBuf jb;
	sb_init (&jb);
	sb_add (&jb, "{\"to\":");
	json_add_string (&jb, to, strlen (to));
	sb_add (&jb, ",\"cc\":");
	json_add_string (&jb, cc != NULL ? cc : "", cc != NULL ? strlen (cc) : 0);
	sb_add (&jb, ",\"bcc\":");
	json_add_string (&jb, bcc != NULL ? bcc : "", bcc != NULL ? strlen (bcc) : 0);
	sb_add (&jb, ",\"subject\":");
	json_add_string (&jb, subject != NULL ? subject : "", subject != NULL ? strlen (subject) : 0);
	sb_add (&jb, ",\"body\":");
	json_add_string (&jb, body, strlen (body));
	sb_add (&jb, ",\"in_reply_to\":");
	json_add_string (&jb, cm->in_reply_to, strlen (cm->in_reply_to));
	sb_add (&jb, ",\"references\":");
	json_add_string (&jb, cm->references, strlen (cm->references));
	sb_add (&jb, ",\"reply_folder\":");
	json_add_string (&jb, cm->reply_folder, strlen (cm->reply_folder));
	sb_addf (&jb, ",\"reply_uid\":%ld,\"attachments\":[", cm->reply_uid);
	for (size_t i = 0; i < atts.n; i++) {
		if (i > 0) sb_addc (&jb, ',');
		json_add_string (&jb, atts.v[i], strlen (atts.v[i]));
	}
	sb_add (&jb, "]}");

	char *tmp = write_secret_temp_json (jb.s, jb.len);
	sb_free (&jb);
	if (tmp == NULL) {
		minibuf_error ("Failed to write temporary send payload");
		goto fail;
	}

	char *helper = mail_find_helper (true);
	if (helper == NULL) {
		unlink (tmp);
		free (tmp);
		goto fail;
	}
	const char *argv[] = { helper, "send", "--payload-file", tmp, "--unlink", NULL };
	MailJob *j = mail_job_start (MJ_SEND, argv, "INBOX", 0, tmp, cur_bp);
	free (helper);
	free (tmp);
	if (j == NULL) {
		minibuf_error ("Failed to start xzile-mail send");
		goto fail;
	}
	cm->sending = true;
	minibuf_write ("Sending email to %s...", to);

	free (text); free (to); free (cc); free (bcc); free (subject);
	sv_clear (&atts); free (atts.v);
	return true;

fail:
	free (text); free (to); free (cc); free (bcc); free (subject);
	sv_clear (&atts); free (atts.v);
	return false;
}

static bool
F_mail_compose_attach (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp == NULL || cur_bp->mail == NULL || cur_bp->mail->kind != MB_COMPOSE)
		return false;
	char *path = picker_read_file ("Attach file: ", cur_bp->dir != NULL ? cur_bp->dir : "", NULL, false);
	if (path == NULL || path[0] == '\0') {
		free (path);
		return false;
	}
	/* Insert an Attach: header right before MAIL_SEP. */
	size_t blen = buffer_length (cur_bp);
	size_t o = 0;
	size_t insert_at = NOPOS;
	while (o < blen) {
		size_t llen = buffer_line_len (cur_bp, o);
		if (llen == strlen (MAIL_SEP)) {
			bool eq = true;
			for (size_t k = 0; k < llen; k++)
				if (buffer_get_char (cur_bp, o + k) != MAIL_SEP[k]) {
					eq = false;
					break;
				}
			if (eq) {
				insert_at = o;
				break;
			}
		}
		o = buffer_next_line (cur_bp, o);
		if (o == NOPOS)
			break;
	}
	if (insert_at != NOPOS) {
		size_t old_pt = buffer_pt (cur_bp);
		char *line = xasprintf ("Attach: %s\n", path);
		buffer_goto_offset (cur_bp, insert_at);
		buffer_replace_estr (cur_bp, 0, ev_of (line, strlen (line), eol_lf));
		buffer_goto_offset (cur_bp, old_pt >= insert_at ? old_pt + strlen (line) : old_pt);
		minibuf_write ("Attached %s", path);
		free (line);
	}
	free (path);
	return true;
}

static bool
F_mail_compose_cancel (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp == NULL || cur_bp->mail == NULL || cur_bp->mail->kind != MB_COMPOSE)
		return false;
	if (cur_bp->modified && minibuf_read_y_or_n ("Discard this email draft? ") != 1) {
		minibuf_clear ();
		return false;
	}
	cur_bp->modified = false;
	Buffer *bp = cur_bp;
	if (head_wp != NULL && head_wp->next != NULL)
		wm_delete (cur_wp);
	buffer_kill (bp);
	minibuf_write ("Draft discarded");
	return true;
}

/*--------------------------------------------------------------------------
 * Account Setup TUI Modal (`S` / M-x mail-setup)
 *--------------------------------------------------------------------------*/

enum SetupField {
	SF_EMAIL = 0,
	SF_NAME,
	SF_IMAP,
	SF_SMTP,
	SF_PASSWORD,
	SF_PASS_CMD,
	SF_EXCLUDE,
	SF_LIMIT,
	SF_COUNT,
};

typedef struct {
	enum SetupField focus;
	StrBuf fields[SF_COUNT];
	size_t pos[SF_COUNT];
	bool has_existing_pw;
	TuiModal modal;
	char *notice;
	bool notice_ok;
} SetupModal;

static bool
setup_on_field (const TuiEvent *ev, void *data)
{
	SetupModal *m = data;
	if (ev->kind == TUI_PRESS) {
		m->focus = (enum SetupField) ev->a;
		return true;
	}
	return false;
}

static void
setup_modal_draw (void *data)
{
	SetupModal *m = data;
	const TuiForm form = { &m->modal, m->focus, 11, MAIL_MODAL_KEY (1, 0), setup_on_field, m };
	const struct { const char *label, *placeholder; } fields[SF_COUNT] = {
		[SF_EMAIL] = { "Email", "zeyi2@nekoarch.cc" },
		[SF_NAME] = { "Name", "Display name" },
		[SF_IMAP] = { "IMAP", "imap.qiye.aliyun.com:993" },
		[SF_SMTP] = { "SMTP", "smtp.qiye.aliyun.com:465" },
		[SF_PASSWORD] = { "Password", m->has_existing_pw ? "(saved — leave blank to keep current password)"
			: "Aliyun App Password (三方客户端安全密码)" },
		[SF_PASS_CMD] = { "Pass Cmd", "Optional shell cmd (e.g. pass show mail/nekoarch)" },
		[SF_EXCLUDE] = { "Exclude", "github.com (comma-separated, skipped server-side)" },
		[SF_LIMIT] = { "Sync Limit", "80" },
	};
	TuiNode *col = tui_column (NULL);
	for (int i = 0; i < SF_COUNT; i++)
		tui_add (col, tui_form_input (&form, i, fields[i].label, &m->fields[i], m->pos[i],
					      fields[i].placeholder, i == SF_PASSWORD));
	if (m->notice != NULL) {
		tui_add (col, tui_sized (1, 1, NULL));
		tui_add (col, tui_text (m->notice, m->notice_ok ? FACE_SUCCESS : FACE_ERROR));
	}

	static const TuiHint hints[] = {
		{ "M-RET", "Save & Sync", KEY_MAIL_SAVE },
		{ "M-t", "Test IMAP", KEY_MAIL_TEST },
		{ "TAB", "Next", KBD_TAB },
		{ "C-g", "Cancel", KBD_CANCEL },
	};
	TuiPanel panel = { .title = "Aliyun Enterprise Mail Setup", .badge = "0600", .pad_y = 1,
		.hints = hints, .nhints = sizeof hints / sizeof hints[0] };
	tui_modal_render (&m->modal, MAIL_MODAL_KEY (0, 0), 56, 82, SF_COUNT + (m->notice ? 8 : 6), panel, col);
}

static void
split_host_port (const char *spec, char **host_out, int *port_out, int def_port)
{
	const char *colon = strrchr (spec, ':');
	if (colon != NULL && colon[1] != '\0') {
		*host_out = xstrndup (spec, (size_t) (colon - spec));
		int p = atoi (colon + 1);
		*port_out = p > 0 ? p : def_port;
	} else {
		*host_out = xstrdup (spec);
		*port_out = def_port;
	}
}

static bool
setup_modal_save_config (SetupModal *m)
{
	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	char *imap_host = NULL, *smtp_host = NULL;
	int imap_port = 993, smtp_port = 465;
	split_host_port (m->fields[SF_IMAP].s != NULL ? m->fields[SF_IMAP].s : "imap.qiye.aliyun.com:993",
			 &imap_host, &imap_port, 993);
	split_host_port (m->fields[SF_SMTP].s != NULL ? m->fields[SF_SMTP].s : "smtp.qiye.aliyun.com:465",
			 &smtp_host, &smtp_port, 465);
	int lim = atoi (m->fields[SF_LIMIT].s != NULL ? m->fields[SF_LIMIT].s : "80");
	if (lim < 10) lim = 80;

	StrBuf jb;
	sb_init (&jb);
	sb_add (&jb, "{\"email\":");
	json_add_string (&jb, m->fields[SF_EMAIL].s ? m->fields[SF_EMAIL].s : "", m->fields[SF_EMAIL].len);
	sb_add (&jb, ",\"name\":");
	json_add_string (&jb, m->fields[SF_NAME].s ? m->fields[SF_NAME].s : "", m->fields[SF_NAME].len);
	sb_add (&jb, ",\"imap_host\":");
	json_add_string (&jb, imap_host, strlen (imap_host));
	sb_addf (&jb, ",\"imap_port\":%d,\"smtp_host\":", imap_port);
	json_add_string (&jb, smtp_host, strlen (smtp_host));
	sb_addf (&jb, ",\"smtp_port\":%d,\"password_cmd\":", smtp_port);
	json_add_string (&jb, m->fields[SF_PASS_CMD].s ? m->fields[SF_PASS_CMD].s : "", m->fields[SF_PASS_CMD].len);
	sb_add (&jb, ",\"exclude_from\":");
	json_add_string (&jb, m->fields[SF_EXCLUDE].s ? m->fields[SF_EXCLUDE].s : "", m->fields[SF_EXCLUDE].len);
	sb_addf (&jb, ",\"sync_limit\":%d", lim);
	if (m->fields[SF_PASSWORD].len > 0) {
		sb_add (&jb, ",\"password\":");
		json_add_string (&jb, m->fields[SF_PASSWORD].s, m->fields[SF_PASSWORD].len);
	}
	sb_addc (&jb, '}');
	free (imap_host);
	free (smtp_host);

	char *tmp = write_secret_temp_json (jb.s, jb.len);
	sb_free (&jb);
	if (tmp == NULL) {
		free (helper);
		return false;
	}
	const char *argv[] = { helper, "config", "--set-file", tmp, "--unlink", NULL };
	StrBuf out;
	sb_init (&out);
	int rc = 0;
	bool ok = run_helper_sync (argv, &out, &rc);
	unlink (tmp);
	free (tmp);
	free (helper);
	sb_free (&out);
	return ok;
}

static bool
mail_open_setup_modal (void)
{
	SetupModal m;
	memset (&m, 0, sizeof m);
	for (int i = 0; i < SF_COUNT; i++)
		sb_init (&m.fields[i]);

	/* Load existing config from xzile-mail. */
	char *helper = mail_find_helper (true);
	if (helper != NULL) {
		const char *argv[] = { helper, "config", NULL };
		StrBuf out;
		sb_init (&out);
		int rc = 0;
		if (run_helper_sync (argv, &out, &rc) && out.len > 0) {
			const char *err = NULL;
			Json *root = json_parse (out.s, out.len, &err);
			Json *cfg = root != NULL ? json_get (root, "config") : NULL;
			if (cfg != NULL && cfg->type == JSON_OBJECT) {
				sb_add (&m.fields[SF_EMAIL], json_str_or (cfg, "email", "zeyi2@nekoarch.cc"));
				sb_add (&m.fields[SF_NAME], json_str_or (cfg, "name", "Zeyi2"));
				sb_addf (&m.fields[SF_IMAP], "%s:%ld",
					 json_str_or (cfg, "imap_host", "imap.qiye.aliyun.com"),
					 json_long_or (cfg, "imap_port", 993));
				sb_addf (&m.fields[SF_SMTP], "%s:%ld",
					 json_str_or (cfg, "smtp_host", "smtp.qiye.aliyun.com"),
					 json_long_or (cfg, "smtp_port", 465));
				sb_add (&m.fields[SF_PASS_CMD], json_str_or (cfg, "password_cmd", ""));
				m.has_existing_pw = json_bool_or (cfg, "has_password", false);
				Json *ex = json_get (cfg, "exclude_from");
				if (ex != NULL && ex->type == JSON_ARRAY) {
					for (size_t i = 0; i < ex->n; i++) {
						const char *s = json_string (ex->items[i]);
						if (s != NULL && *s != '\0') {
							if (m.fields[SF_EXCLUDE].len > 0)
								sb_add (&m.fields[SF_EXCLUDE], ", ");
							sb_add (&m.fields[SF_EXCLUDE], s);
						}
					}
				}
				sb_addf (&m.fields[SF_LIMIT], "%ld", json_long_or (cfg, "sync_limit", 80));
			}
			json_free (root);
		}
		sb_free (&out);
		free (helper);
	}
	if (m.fields[SF_EMAIL].len == 0) sb_add (&m.fields[SF_EMAIL], "zeyi2@nekoarch.cc");
	if (m.fields[SF_IMAP].len == 0) sb_add (&m.fields[SF_IMAP], "imap.qiye.aliyun.com:993");
	if (m.fields[SF_SMTP].len == 0) sb_add (&m.fields[SF_SMTP], "smtp.qiye.aliyun.com:465");
	if (m.fields[SF_EXCLUDE].len == 0) sb_add (&m.fields[SF_EXCLUDE], "github.com");
	if (m.fields[SF_LIMIT].len == 0) sb_add (&m.fields[SF_LIMIT], "80");

	for (int i = 0; i < SF_COUNT; i++)
		m.pos[i] = m.fields[i].len;
	/* Focus Password directly if email is already set and password isn't! */
	m.focus = !m.has_existing_pw ? SF_PASSWORD : SF_EMAIL;

	Utf8Pending utf8 = { { 0 }, 0, 0 };
	tui_overlay_push (setup_modal_draw, &m);
	bool saved = false;

	for (;;) {
		Keystroke k = tui_modal_key (&m.modal, false);
		if (k == KBD_NOKEY || k == KBD_CANCEL || k == KBD_ESCAPE || k == 0x1b)
			break;

		if (k == KEY_MAIL_SAVE) {
			if (setup_modal_save_config (&m)) {
				saved = true;
				break;
			}
			free (m.notice);
			m.notice = xstrdup ("Failed to save ~/.xzile.d/mail.json");
			m.notice_ok = false;
			continue;
		}
		if (k == KEY_MAIL_TEST) {
			if (setup_modal_save_config (&m)) {
				free (m.notice);
				m.notice = xstrdup ("Testing IMAP connection...");
				m.notice_ok = true;
				term_redisplay ();
				term_refresh ();
				char *h = mail_find_helper (false);
				if (h != NULL) {
					const char *argv[] = { h, "test", NULL };
					StrBuf out;
					sb_init (&out);
					int rc = 0;
					bool ok = run_helper_sync (argv, &out, &rc);
					free (h);
					free (m.notice);
					if (ok) {
						const char *err = NULL;
						Json *r = json_parse (out.s, out.len, &err);
						long ex = r != NULL ? json_long_or (r, "inbox_exists", 0) : 0;
						json_free (r);
						m.notice = xasprintf ("Connected! INBOX has %ld total messages", ex);
						m.notice_ok = true;
						m.has_existing_pw = true;
					} else {
						char *why = extract_error_msg (out.s, out.len, rc);
						m.notice = xasprintf ("Test failed: %s", why);
						m.notice_ok = false;
						free (why);
					}
					sb_free (&out);
				}
			}
			continue;
		}
		if (k == KBD_TAB || k == KBD_DOWN || k == (KBD_CTRL | 'n') || k == KBD_RET) {
			m.focus = (enum SetupField) (((int) m.focus + 1) % SF_COUNT);
			continue;
		}
		if (k == KBD_UP || k == (KBD_CTRL | 'p')) {
			m.focus = (enum SetupField) (((int) m.focus + SF_COUNT - 1) % SF_COUNT);
			continue;
		}

		StrBuf *sb = &m.fields[m.focus];
		size_t *pos = &m.pos[m.focus];
		if (k == (KBD_CTRL | 'y') || k == KBD_BRACKETED_PASTE) {
			size_t plen = 0;
			char *paste = NULL;
			if (k == KBD_BRACKETED_PASTE) {
				paste = term_take_pending_paste ();
				plen = paste != NULL ? strlen (paste) : 0;
			} else {
				paste = clipboard_fetch (&plen);
			}
			if (paste != NULL && plen > 0) {
				size_t slen = 0;
				char *clean = minibuf_sanitize_paste (paste, plen, &slen);
				if (clean != NULL && slen > 0)
					sb_splice (sb, pos, *pos, *pos, clean, slen);
				free (clean);
			}
			free (paste);
		} else
			tui_edit_field (sb, pos, &utf8, k == 127 ? KBD_BS : k, false);
	}

	tui_overlay_pop (setup_modal_draw, &m);
	tui_forget (&m);
	free (m.notice);
	for (int i = 0; i < SF_COUNT; i++)
		sb_free (&m.fields[i]);

	if (saved) {
		minibuf_write ("Saved Aliyun Mail settings (~/.xzile.d/mail.json)");
		if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
			mail_index_load_local (mail_index_view, true);
			mail_start_sync (mail_index_view, false);
		}
	}
	return saved;
}

/*--------------------------------------------------------------------------
 * Keybinding Cheat-Sheet Overlay (`?`)
 *--------------------------------------------------------------------------*/

static TuiNode *
help_pair (const char *k, const char *desc)
{
	return tui_row (tui_sized (12, 1, tui_text (k, FACE_TUI_KEY)),
			tui_expanded (1, tui_text (desc, FACE_DEFAULT)), NULL);
}

static void
help_modal_draw (void *data)
{
	TuiNode *left = tui_column (
		tui_text ("*Mail* (Dired-style)", FACE_TUI_TITLE),
		help_pair ("n / SPC / p", "Next / prev message"),
		help_pair ("RET / f / e", "Open in this window"),
		help_pair ("o", "Open in other window"),
		help_pair ("v / TAB", "Peek in other window"),
		help_pair ("m / u / BS", "Mark * / unmark / back"),
		help_pair ("d / x / D", "Flag D / expunge / del"),
		help_pair ("U / t", "Unmark all / toggle *"),
		help_pair ("%m / %d", "Mark / flag by regexp"),
		help_pair ("N / !", "Batch unread / star"),
		help_pair ("k / w", "Kill lines / copy kill"),
		help_pair ("g / s / ^", "Sync / sort / folders"),
		help_pair ("+ / c", "Compose new email"),
		help_pair ("r / R / F", "Reply / All / Forward"),
		NULL);
	TuiNode *right = tui_column (
		tui_text ("Filter & Tools", FACE_TUI_TITLE),
		help_pair ("/ or l", "Search / limit"),
		help_pair ("1 / 2 / 3", "All / Unread / Starred"),
		help_pair ("L / T / S", "Older / TODO / Setup"),
		help_pair ("q", "Bury *Mail* (keep marks)"),
		tui_sized (1, 1, NULL),
		tui_text ("*Mail View* & Compose", FACE_TUI_TITLE),
		help_pair ("SPC / b", "Page down / up"),
		help_pair ("n / p", "Next / prev message"),
		help_pair ("z / i", "Zoom / focus *Mail*"),
		help_pair ("TAB", "Toggle diff file / hunk"),
		help_pair ("a / H / h", "Attach / HTML / headers"),
		help_pair ("q", "Return to *Mail*"),
		help_pair ("C-c C-c", "Send draft"),
		help_pair ("C-c C-a/k", "Attach / cancel draft"),
		NULL);

	TuiNode *body = tui_gap (tui_row (tui_expanded (1, left), tui_expanded (1, right), NULL), 2);
	static const TuiHint hints[] = {
		{ "q / ESC", "Close", KBD_CANCEL },
	};
	TuiPanel panel = { .title = "XZile Mail Shortcuts (Dired-style)", .hints = hints, .nhints = 1 };
	tui_modal_render (data, MAIL_MODAL_KEY (4, 0), 60, 78, 18, panel, body);
}

static void
mail_show_help_modal (void)
{
	TuiModal modal = { 0 };
	tui_overlay_push (help_modal_draw, &modal);
	tui_modal_key (&modal, false);
	tui_overlay_pop (help_modal_draw, &modal);
}

/*--------------------------------------------------------------------------
 * Interactive Commands (*Mail* Index & *Mail View* Reader)
 *--------------------------------------------------------------------------*/

static bool
ensure_mail_index (void)
{
	if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
		buffer_switch_to (mail_index_view->bp, true);
		mail_index_load_local (mail_index_view, true);
		return true;
	}

	Buffer *bp = create_auto_buffer (MAIL_INDEX_BUF);
	bp->temporary = false;
	buffer_init_listing (bp, mail_index_map, &mail_index_hl_mode);
	mail_apply_clean_vars (bp, true, true);

	Mail *mv = xzalloc (sizeof *mv);
	mv->kind = MB_INDEX;
	mv->bp = bp;
	mv->folder = xstrdup ("INBOX");
	mv->email = xstrdup ("zeyi2@nekoarch.cc");
	mv->filter = MF_ALL;
	bp->mail = mv;
	mail_index_view = mv;

	buffer_switch_to (bp, true);
	mail_index_load_local (mv, false);

	/* Auto-sync in background if configured and cache is older than 60s (or empty). */
	long now = (long) time (NULL);
	if (mv->configured && (mv->last_sync == 0 || now - mv->last_sync > 60))
		mail_start_sync (mv, false);

	return true;
}

static bool
F_mail (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return ensure_mail_index ();
}

static bool
F_mail_setup (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return mail_open_setup_modal ();
}

static bool
F_mail_compose (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return mail_open_compose ("", "", "", "", "", "", "", 0);
}

static bool
index_step_msg (Mail *mv, long delta)
{
	if (mv == NULL || mv->rows.n == 0 || mv->nmsgs == 0)
		return false;
	long steps = delta < 0 ? -delta : delta;
	long dir = delta < 0 ? -1 : 1;
	size_t idx = offset_index_at (&mv->rows, buffer_pt (mv->bp));
	long cur = (long) idx;
	bool moved = false;
	for (long s = 0; s < steps; s++) {
		long next = cur + dir;
		while (next >= 0 && (size_t) next < mv->rows.n && mv->ilines[next].kind != IL_MSG)
			next += dir;
		if (next < 0 || (size_t) next >= mv->rows.n)
			break;
		cur = next;
		moved = true;
	}
	goto_subject_line (mv, (size_t) cur);
	thisflag |= FLAG_NEED_RESYNC;
	return moved;
}

static bool
F_mail_next (long uniarg, Args *args)
{
	(void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	return index_step_msg (cur_bp->mail, uniarg);
}

static bool
F_mail_prev (long uniarg, Args *args)
{
	(void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	return index_step_msg (cur_bp->mail, -uniarg);
}

/* Mark `n' lines (backwards if negative) with `c' (`*', `D', or ` '), moving over them. */
static bool
mail_mark_lines (long n, char c)
{
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	if (mv->rows.n == 0)
		return false;
	long count = n < 0 ? -n : n;
	size_t idx = offset_index_at (&mv->rows, buffer_pt (mv->bp));
	for (long i = 0; i < count; i++) {
		if (n < 0) {
			long prev = (long) idx - 1;
			while (prev >= 0 && mv->ilines[prev].kind != IL_MSG)
				prev--;
			if (prev < 0)
				break;
			idx = (size_t) prev;
		}
		if (idx < mv->rows.n && mv->ilines[idx].kind == IL_MSG)
			set_index_line_mark (mv, idx, c);
		if (n > 0) {
			size_t next = idx + 1;
			while (next < mv->rows.n && mv->ilines[next].kind != IL_MSG)
				next++;
			if (next >= mv->rows.n)
				break;
			idx = next;
		}
	}
	goto_subject_line (mv, idx);
	thisflag |= FLAG_NEED_RESYNC;
	return true;
}

static bool
F_mail_mark (long uniarg, Args *args)
{
	(void) args;
	return mail_mark_lines (uniarg, '*');
}

static bool
F_mail_unmark (long uniarg, Args *args)
{
	(void) args;
	return mail_mark_lines (uniarg, ' ');
}

static bool
F_mail_unmark_backward (long uniarg, Args *args)
{
	(void) args;
	return mail_mark_lines (-uniarg, ' ');
}

static bool
F_mail_flag_deletion (long uniarg, Args *args)
{
	(void) args;
	return mail_mark_lines (uniarg, 'D');
}

static bool
F_mail_unmark_all (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	if (mv->marks != NULL) {
		map_free (mv->marks, NULL);
		mv->marks = NULL;
	}
	mail_index_render (mv, index_current_uid (mv));
	minibuf_write ("All marks removed");
	return true;
}

static bool
F_mail_toggle_marks (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	for (size_t i = 0; i < mv->rows.n; i++) {
		if (mv->ilines[i].kind != IL_MSG || mv->ilines[i].msg_idx >= mv->nmsgs)
			continue;
		long uid = mv->msgs[mv->ilines[i].msg_idx].uid;
		char mk = uid_mark (mv, uid);
		if (mk == '*')
			set_index_line_mark (mv, i, ' ');
		else if (mk == ' ')
			set_index_line_mark (mv, i, '*');
	}
	thisflag |= FLAG_NEED_RESYNC;
	return true;
}

static bool
mail_mark_by_regexp (char mark)
{
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	char *pattern = minibuf_read (mark == 'D' ? "Flag messages for deletion (regexp): "
						  : "Mark messages (regexp): ", "");
	if (pattern == NULL)
		return funcall ("keyboard-quit");
	const char *err = NULL;
	Regex *re = regex_compile (pattern, strlen (pattern), false, true, &err);
	free (pattern);
	if (re == NULL) {
		minibuf_error ("Invalid regexp: %s", err);
		return false;
	}
	size_t count = 0;
	for (size_t i = 0; i < mv->rows.n; i++) {
		if (mv->ilines[i].kind != IL_MSG || mv->ilines[i].msg_idx >= mv->nmsgs)
			continue;
		const MailSummary *ms = &mv->msgs[mv->ilines[i].msg_idx];
		char *hay = xasprintf ("%s %s %s", ms->from_name, ms->from_addr, ms->subject);
		size_t end = 0;
		if (regex_search (re, hay, strlen (hay), true, -1, -1, &end) >= 0) {
			set_index_line_mark (mv, i, mark);
			count++;
		}
		free (hay);
	}
	regex_free (re);
	thisflag |= FLAG_NEED_RESYNC;
	minibuf_write ("%zu matching message%s %s", count, count == 1 ? "" : "s",
		       mark == 'D' ? "flagged" : "marked");
	return true;
}

static bool
F_mail_mark_regexp (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return mail_mark_by_regexp ('*');
}

static bool
F_mail_flag_regexp (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return mail_mark_by_regexp ('D');
}

static bool
F_mail_do_flagged_delete (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	MailTargets t = mail_targets (mv, 'D');
	if (t.n == 0) {
		minibuf_write ("(No deletions requested)");
		return true;
	}
	bool ok = mail_delete_uids (mv->folder, t.uids, t.n, t.n == 1 ? "flagged message" : "flagged messages");
	free (t.uids);
	return ok;
}

static bool
F_mail_do_delete (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	Mail *mv = cur_bp->mail;
	MailTargets t = mail_targets (mv, '*');
	if (t.n == 0)
		return false;
	const char *lbl = t.n == 1 ? t.subject : "marked messages";
	bool ok = mail_delete_uids (mv->folder, t.uids, t.n, lbl);
	free (t.uids);
	return ok;
}

static bool
F_mail_do_kill_lines (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	Mail *mv = cur_bp->mail;
	MailTargets t = mail_targets (mv, '*');
	if (t.n == 0)
		return false;
	for (size_t i = 0; i < t.n; i++) {
		set_uid_killed (mv, t.uids[i]);
		set_uid_mark (mv, t.uids[i], ' ');
	}
	free (t.uids);
	mail_index_render (mv, 0);
	minibuf_write ("Killed %zu line%s (`g' restores)", t.n, t.n == 1 ? "" : "s");
	return true;
}

static bool
F_mail_copy_as_kill (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	Mail *mv = cur_bp->mail;
	MailTargets t = mail_targets (mv, '*');
	if (t.n == 0)
		return false;
	StrBuf sb;
	sb_init (&sb);
	for (size_t i = 0, k = 0; i < mv->nmsgs && k < t.n; i++) {
		const MailSummary *ms = &mv->msgs[i];
		if (ms->uid != t.uids[k])
			continue;
		if (k++ > 0)
			sb_addc (&sb, '\n');
		const char *who = ms->from_name[0] != '\0' ? ms->from_name : ms->from_addr;
		sb_addf (&sb, "%s — %s", who, ms->subject);
	}
	free (t.uids);
	if (sb.len > 0) {
		kill_ring_set (sb.s, sb.len);
		clipboard_changed ();
		minibuf_write ("Copied %zu message%s to kill ring", t.n, t.n == 1 ? "" : "s");
	}
	sb_free (&sb);
	return true;
}

static bool
mail_open_at_point (enum MailOpenMode mode)
{
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	size_t idx = offset_index_at (&mv->rows, buffer_pt (cur_bp));
	if (mode == MO_SAME_WINDOW && idx < mv->rows.n && mv->ilines[idx].kind == IL_TOOLBAR)
		return mail_follow_link (buffer_pt (cur_bp));
	MailSummary *ms = index_current_msg (mv);
	if (ms == NULL) {
		if (!mv->configured)
			return mail_open_setup_modal ();
		minibuf_error ("No message on this line");
		return false;
	}
	mv->last_selected_uid = ms->uid;
	return mail_open_message (mv->folder, ms->uid, mode);
}

static bool
F_mail_open (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return mail_open_at_point (MO_SAME_WINDOW);
}

static bool
F_mail_open_other_window (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return mail_open_at_point (MO_OTHER_WINDOW);
}

static bool
F_mail_peek (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return mail_open_at_point (MO_PEEK);
}

static bool
F_mail_sync (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL)
		return false;
	if (mail_index_view->killed != NULL) {
		map_free (mail_index_view->killed, NULL);
		mail_index_view->killed = NULL;
	}
	mail_index_load_local (mail_index_view, true);
	if (mail_index_view->configured)
		return mail_start_sync (mail_index_view, false);
	return true;
}

static bool
F_mail_load_older (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL)
		return false;
	return mail_start_sync (mail_index_view, true);
}

static bool
F_mail_toggle_star (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	Mail *mv = cur_bp->mail;
	MailTargets t = mail_targets (mv, '*');
	if (t.n == 0)
		return false;
	bool ok = mail_flag_uids (mv->folder, t.uids, t.n, "flagged", t.any_unstarred);
	free (t.uids);
	return ok;
}

static bool
F_mail_toggle_unread (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	Mail *mv = cur_bp->mail;
	MailTargets t = mail_targets (mv, '*');
	if (t.n == 0)
		return false;
	bool ok = mail_flag_uids (mv->folder, t.uids, t.n, "seen", t.any_unread);
	free (t.uids);
	return ok;
}

static bool
index_reply (bool reply_all, bool forward)
{
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	MailSummary *ms = index_current_msg (cur_bp->mail);
	if (ms == NULL)
		return false;
	const MailDetail *d = (mail_reader_view != NULL && mail_reader_view->detail != NULL &&
			       mail_reader_view->detail->uid == ms->uid) ? mail_reader_view->detail : NULL;
	return mail_reply_message (d, ms, reply_all, forward);
}

static bool
F_mail_reply (long uniarg, Args *args)
{
	return index_reply (false, false);
}

static bool
F_mail_reply_all (long uniarg, Args *args)
{
	return index_reply (true, false);
}

static bool
F_mail_forward (long uniarg, Args *args)
{
	return index_reply (false, true);
}

static bool
F_mail_search (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (mail_index_view == NULL)
		return false;
	char *q = minibuf_read ("Search / limit mail (empty clears): ",
				mail_index_view->query != NULL ? mail_index_view->query : "");
	if (q == NULL)
		return funcall ("keyboard-quit");
	free (mail_index_view->query);
	mail_index_view->query = q[0] != '\0' ? q : NULL;
	if (q[0] == '\0')
		free (q);
	mail_index_load_local (mail_index_view, false);
	return true;
}

static bool
F_mail_clear_search (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL)
		return false;
	free (mail_index_view->query);
	mail_index_view->query = NULL;
	mail_index_load_local (mail_index_view, false);
	return true;
}

static bool
F_mail_filter_all (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL) return false;
	mail_index_view->filter = MF_ALL;
	mail_index_load_local (mail_index_view, false);
	return true;
}

static bool
F_mail_filter_unread (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL) return false;
	mail_index_view->filter = MF_UNREAD;
	mail_index_load_local (mail_index_view, false);
	return true;
}

static bool
F_mail_filter_starred (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL) return false;
	mail_index_view->filter = MF_STARRED;
	mail_index_load_local (mail_index_view, false);
	return true;
}

static bool
F_mail_toggle_threaded (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL) return false;
	mail_index_view->threaded = !mail_index_view->threaded;
	mail_index_load_local (mail_index_view, true);
	minibuf_write ("Sort: %s", mail_index_view->threaded ? "threaded" : "newest first");
	return true;
}

static bool
F_mail_switch_folder (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL || !mail_index_view->configured) {
		minibuf_error ("Configure mail first (press S)");
		return false;
	}
	char *helper = mail_find_helper (true);
	if (helper == NULL)
		return false;
	const char *argv[] = { helper, "folders", NULL };
	MailJob *j = mail_job_start (MJ_FOLDERS, argv, mail_index_view->folder, 0, NULL, NULL);
	free (helper);
	if (j != NULL)
		minibuf_write ("Fetching IMAP folder list...");
	return j != NULL;
}

static bool
F_mail_create_todo (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	MailSummary *ms = index_current_msg (cur_bp->mail);
	if (ms == NULL)
		return false;
	return mail_create_todo_from (ms->subject, ms->from_name, ms->from_addr, ms->date_raw, ms->snippet);
}

static bool
F_mail_help (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	mail_show_help_modal ();
	return true;
}

static bool
F_mail_quit (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_reader_view != NULL && buffer_is_live (mail_reader_view->bp)) {
		Window *vwp = window_showing (mail_reader_view->bp);
		Buffer *vbp = mail_reader_view->bp;
		if (vwp != NULL && head_wp != NULL && head_wp->next != NULL)
			wm_delete (vwp);
		buffer_kill (vbp);
	}
	if (cur_bp != NULL && cur_bp->mail != NULL && cur_bp->mail->kind == MB_INDEX)
		buffer_kill (cur_bp);
	return true;
}

/* --- *Mail View* Reader Commands --- */

static bool
view_jump_relative (int delta)
{
	if (mail_index_view == NULL || !buffer_is_live (mail_index_view->bp) || mail_index_view->nmsgs == 0)
		return false;
	if (!index_step_msg (mail_index_view, delta)) {
		minibuf_write (delta > 0 ? "End of mailbox" : "Top of mailbox");
		return false;
	}
	MailSummary *ms = index_current_msg (mail_index_view);
	if (ms == NULL)
		return false;
	return mail_open_message (mail_index_view->folder, ms->uid,
				  window_showing (mail_index_view->bp) != NULL ? MO_OTHER_WINDOW : MO_SAME_WINDOW);
}

static bool
F_mail_view_next (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return view_jump_relative (1);
}

static bool
F_mail_view_prev (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return view_jump_relative (-1);
}

static bool
F_mail_view_focus_index (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (mail_index_view == NULL || !buffer_is_live (mail_index_view->bp))
		return ensure_mail_index ();
	Window *wp = window_showing (mail_index_view->bp);
	if (wp != NULL)
		window_set_current (wp);
	else
		buffer_switch_to (mail_index_view->bp, true);
	return true;
}

static bool
F_mail_view_tab (long uniarg, Args *args)
{
	Mail *vv = cur_bp->mail;
	if (vv == NULL || vv->kind != MB_VIEW)
		return false;
	size_t row = offset_index_at (&vv->rows, buffer_pt (cur_bp));
	if (row >= vv->rows.n || !vv->vlines[row].diff_row)
		return F_mail_view_focus_index (uniarg, args);

	size_t heading = vv->vlines[row].diff_row;
	char key[32];
	snprintf (key, sizeof key, "%zu", vv->vlines[heading].body_offset);
	if (!vv->detail->folded)
		vv->detail->folded = map_new ();
	Map *folded = vv->detail->folded;
	if (map_get (folded, key))
		map_remove (folded, key);
	else
		map_set (folded, key, (void *) 1);
	mail_view_render (vv);
	buffer_goto_offset (cur_bp, vv->rows.starts[heading]);
	return true;
}

static bool
F_mail_view_zoom (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (head_wp != NULL && head_wp->next != NULL)
		return funcall ("delete-other-windows");
	if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp) && cur_wp->fheight >= 12) {
		Buffer *vbp = cur_bp;
		Window *top = cur_wp;
		if (funcall ("split-window")) {
			Window *bot = top->next;
			if (bot != NULL) {
				window_show_buffer (top, mail_index_view->bp, buffer_pt (mail_index_view->bp));
				window_show_buffer (bot, vbp, buffer_pt (vbp));
				window_set_current (bot);
			}
		}
		return true;
	}
	return false;
}

static bool
F_mail_view_quit (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	Buffer *vbp = cur_bp;
	Window *iwp = (mail_index_view != NULL && buffer_is_live (mail_index_view->bp))
		? window_showing (mail_index_view->bp) : NULL;
	if (head_wp != NULL && head_wp->next != NULL) {
		wm_delete (cur_wp);
		if (iwp != NULL)
			window_set_current (iwp);
	} else if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
		buffer_switch_to (mail_index_view->bp, true);
	}
	if (vbp != NULL && buffer_is_live (vbp) && vbp->mail != NULL && vbp->mail->kind == MB_VIEW)
		buffer_kill (vbp);
	return true;
}

static bool
F_mail_view_reply (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	return mail_reply_message (cur_bp->mail->detail, NULL, false, false);
}

static bool
F_mail_view_reply_all (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	return mail_reply_message (cur_bp->mail->detail, NULL, true, false);
}

static bool
F_mail_view_forward (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	return mail_reply_message (cur_bp->mail->detail, NULL, false, true);
}

static bool
F_mail_view_toggle_star (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	MailDetail *d = cur_bp->mail->detail;
	return mail_toggle_flag (d->folder, d->uid, "flagged", d->flagged);
}

static bool
F_mail_view_toggle_unread (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	MailDetail *d = cur_bp->mail->detail;
	return mail_toggle_flag (d->folder, d->uid, "seen", d->seen);
}

static bool
F_mail_view_delete (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	MailDetail *d = cur_bp->mail->detail;
	if (!mail_delete_uid (d->folder, d->uid))
		return false;
	if (!view_jump_relative (1))
		F_mail_view_quit (0, NULL);
	return true;
}

static bool
F_mail_view_save_attachment (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	return mail_save_attachment_interactive (cur_bp->mail->detail, -1);
}

static bool
F_mail_view_open_html (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	return mail_export_and_open_html (cur_bp->mail->detail);
}

static bool
F_mail_view_toggle_headers (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_VIEW) return false;
	cur_bp->mail->show_raw_headers = !cur_bp->mail->show_raw_headers;
	mail_view_render (cur_bp->mail);
	return true;
}

static bool
F_mail_view_create_todo (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->detail == NULL) return false;
	MailDetail *d = cur_bp->mail->detail;
	return mail_create_todo_from (d->subject, d->from_name, d->from_addr, d->date_raw, d->text_body);
}

static bool
F_mail_view_activate (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	return mail_follow_link (buffer_pt (cur_bp));
}

/*--------------------------------------------------------------------------
 * Initialization & Keymaps (Neomutt + Emacs ergonomics)
 *--------------------------------------------------------------------------*/

void
mail_mode_init (void)
{
	lisp_func_new ("mail", F_mail, true, "Open the *Mail* inbox client (Aliyun Enterprise Mail).");
	lisp_func_new ("mail-setup", F_mail_setup, true, "Configure the email account and filters.");
	lisp_func_new ("mail-compose", F_mail_compose, true, "Compose a new email in *Mail Compose*.");
	lisp_func_new ("mail-next", F_mail_next, true, "Move to the next email.");
	lisp_func_new ("mail-prev", F_mail_prev, true, "Move to the previous email.");
	lisp_func_new ("mail-open", F_mail_open, true, "Open the email at point in this window.");
	lisp_func_new ("mail-open-other-window", F_mail_open_other_window, true,
		       "Open the email at point in another window.");
	lisp_func_new ("mail-peek", F_mail_peek, true, "Preview the email at point without leaving *Mail*.");
	lisp_func_new ("mail-mark", F_mail_mark, true, "Mark the email at point with `*'.");
	lisp_func_new ("mail-unmark", F_mail_unmark, true, "Unmark the email at point.");
	lisp_func_new ("mail-unmark-backward", F_mail_unmark_backward, true,
		       "Move up and remove the mark or deletion flag.");
	lisp_func_new ("mail-unmark-all", F_mail_unmark_all, true, "Remove all marks in *Mail*.");
	lisp_func_new ("mail-toggle-marks", F_mail_toggle_marks, true,
		       "Toggle `*' marks (leaving `D' flags untouched).");
	lisp_func_new ("mail-flag-deletion", F_mail_flag_deletion, true,
		       "Flag the email at point for deletion with `D'.");
	lisp_func_new ("mail-mark-regexp", F_mail_mark_regexp, true,
		       "Mark emails matching REGEXP with `*'.");
	lisp_func_new ("mail-flag-regexp", F_mail_flag_regexp, true,
		       "Flag emails matching REGEXP for deletion with `D'.");
	lisp_func_new ("mail-do-flagged-delete", F_mail_do_flagged_delete, true,
		       "Delete all emails flagged with `D'.");
	lisp_func_new ("mail-do-delete", F_mail_do_delete, true,
		       "Delete `*'-marked emails (or the email at point).");
	lisp_func_new ("mail-do-kill-lines", F_mail_do_kill_lines, true,
		       "Hide `*'-marked emails (or the one at point); `g' restores them.");
	lisp_func_new ("mail-copy-as-kill", F_mail_copy_as_kill, true,
		       "Copy sender and subject of marked (or current) emails to the kill ring.");
	lisp_func_new ("mail-sync", F_mail_sync, true, "Sync the current mailbox over IMAP (preserving marks).");
	lisp_func_new ("mail-load-older", F_mail_load_older, true, "Load older non-excluded messages from IMAP.");
	lisp_func_new ("mail-toggle-star", F_mail_toggle_star, true,
		       "Toggle star on `*'-marked emails (or the email at point).");
	lisp_func_new ("mail-toggle-unread", F_mail_toggle_unread, true,
		       "Toggle unread/read on `*'-marked emails (or the email at point).");
	lisp_func_new ("mail-reply", F_mail_reply, true, "Reply to the email at point.");
	lisp_func_new ("mail-reply-all", F_mail_reply_all, true, "Reply to all recipients of the email at point.");
	lisp_func_new ("mail-forward", F_mail_forward, true, "Forward the email at point.");
	lisp_func_new ("mail-search", F_mail_search, true, "Search / limit displayed emails.");
	lisp_func_new ("mail-clear-search", F_mail_clear_search, true, "Clear the mail search.");
	lisp_func_new ("mail-filter-all", F_mail_filter_all, true, "Show all cached emails.");
	lisp_func_new ("mail-filter-unread", F_mail_filter_unread, true, "Show only unread emails.");
	lisp_func_new ("mail-filter-starred", F_mail_filter_starred, true, "Show only starred emails.");
	lisp_func_new ("mail-sort-toggle", F_mail_toggle_threaded, true, "Toggle date vs threaded sort.");
	lisp_func_new ("mail-switch-folder", F_mail_switch_folder, true, "Switch IMAP folder.");
	lisp_func_new ("mail-create-todo", F_mail_create_todo, true, "Create a *TODO* item from this email.");
	lisp_func_new ("mail-help", F_mail_help, true, "Show XZile Mail keyboard shortcuts.");
	lisp_func_new ("mail-quit", F_mail_quit, true, "Close *Mail* and *Mail View*.");

	lisp_func_new ("mail-view-next", F_mail_view_next, true, "Open the next email in *Mail View*.");
	lisp_func_new ("mail-view-prev", F_mail_view_prev, true, "Open the previous email in *Mail View*.");
	lisp_func_new ("mail-view-focus-index", F_mail_view_focus_index, true, "Return focus to *Mail* index.");
	lisp_func_new ("mail-view-tab", F_mail_view_tab, true, "Toggle the diff file or hunk at point, otherwise focus *Mail*.");
	lisp_func_new ("mail-view-zoom", F_mail_view_zoom, true, "Toggle full-screen vs split *Mail View*.");
	lisp_func_new ("mail-view-quit", F_mail_view_quit, true, "Close *Mail View* and return to *Mail*.");
	lisp_func_new ("mail-view-reply", F_mail_view_reply, true, "Reply to this email.");
	lisp_func_new ("mail-view-reply-all", F_mail_view_reply_all, true, "Reply all to this email.");
	lisp_func_new ("mail-view-forward", F_mail_view_forward, true, "Forward this email.");
	lisp_func_new ("mail-view-toggle-star", F_mail_view_toggle_star, true, "Toggle star on this email.");
	lisp_func_new ("mail-view-toggle-unread", F_mail_view_toggle_unread, true, "Toggle unread on this email.");
	lisp_func_new ("mail-view-delete", F_mail_view_delete, true, "Delete this email.");
	lisp_func_new ("mail-view-save-attachment", F_mail_view_save_attachment, true, "Save an attachment.");
	lisp_func_new ("mail-view-open-html", F_mail_view_open_html, true, "Open HTML version in viewer.");
	lisp_func_new ("mail-view-toggle-headers", F_mail_view_toggle_headers, true, "Toggle raw headers.");
	lisp_func_new ("mail-view-create-todo", F_mail_view_create_todo, true, "Create a *TODO* from this email.");
	lisp_func_new ("mail-view-activate", F_mail_view_activate, true, "Activate link/attachment at point.");

	lisp_func_new ("mail-compose-send", F_mail_compose_send, true, "Send the email in *Mail Compose*.");
	lisp_func_new ("mail-compose-attach", F_mail_compose_attach, true, "Attach a file to *Mail Compose*.");
	lisp_func_new ("mail-compose-cancel", F_mail_compose_cancel, true, "Discard the current email draft.");

	/* *Mail* Index keymap (Dired-native ergonomics). */
	mail_index_map = keymap_new ();
	keymap_bind (mail_index_map, "n", "mail-next");
	keymap_bind (mail_index_map, " ", "mail-next");
	keymap_bind (mail_index_map, "\\C-n", "mail-next");
	keymap_bind (mail_index_map, "\\DOWN", "mail-next");
	keymap_bind (mail_index_map, "p", "mail-prev");
	keymap_bind (mail_index_map, "\\C-p", "mail-prev");
	keymap_bind (mail_index_map, "\\UP", "mail-prev");
	keymap_bind (mail_index_map, "\\RET", "mail-open");
	keymap_bind (mail_index_map, "f", "mail-open");
	keymap_bind (mail_index_map, "e", "mail-open");
	keymap_bind (mail_index_map, "o", "mail-open-other-window");
	keymap_bind (mail_index_map, "v", "mail-peek");
	keymap_bind (mail_index_map, "\\TAB", "mail-peek");
	keymap_bind (mail_index_map, "^", "mail-switch-folder");
	keymap_bind (mail_index_map, "g", "mail-sync");
	keymap_bind (mail_index_map, "G", "mail-sync");
	keymap_bind (mail_index_map, "m", "mail-mark");
	keymap_bind (mail_index_map, "u", "mail-unmark");
	keymap_bind (mail_index_map, "\\BACKSPACE", "mail-unmark-backward");
	keymap_bind (mail_index_map, "U", "mail-unmark-all");
	keymap_bind (mail_index_map, "t", "mail-toggle-marks");
	keymap_bind (mail_index_map, "d", "mail-flag-deletion");
	keymap_bind (mail_index_map, "x", "mail-do-flagged-delete");
	keymap_bind (mail_index_map, "D", "mail-do-delete");
	keymap_bind (mail_index_map, "k", "mail-do-kill-lines");
	keymap_bind (mail_index_map, "w", "mail-copy-as-kill");
	keymap_bind (mail_index_map, "s", "mail-sort-toggle");
	keymap_bind (mail_index_map, "%m", "mail-mark-regexp");
	keymap_bind (mail_index_map, "%d", "mail-flag-regexp");
	keymap_bind (mail_index_map, "+", "mail-compose");
	keymap_bind (mail_index_map, "c", "mail-compose");
	keymap_bind (mail_index_map, "r", "mail-reply");
	keymap_bind (mail_index_map, "R", "mail-reply-all");
	keymap_bind (mail_index_map, "F", "mail-forward");
	keymap_bind (mail_index_map, "!", "mail-toggle-star");
	keymap_bind (mail_index_map, "I", "mail-toggle-star");
	keymap_bind (mail_index_map, "N", "mail-toggle-unread");
	keymap_bind (mail_index_map, "L", "mail-load-older");
	keymap_bind (mail_index_map, "/", "mail-search");
	keymap_bind (mail_index_map, "l", "mail-search");
	keymap_bind (mail_index_map, "1", "mail-filter-all");
	keymap_bind (mail_index_map, "2", "mail-filter-unread");
	keymap_bind (mail_index_map, "3", "mail-filter-starred");
	keymap_bind (mail_index_map, "S", "mail-setup");
	keymap_bind (mail_index_map, "T", "mail-create-todo");
	keymap_bind (mail_index_map, "?", "mail-help");
	keymap_bind (mail_index_map, "q", "quit-window");

	/* *Mail View* Reader keymap. */
	mail_view_map = keymap_new ();
	keymap_bind (mail_view_map, "n", "mail-view-next");
	keymap_bind (mail_view_map, "\\C-n", "mail-view-next");
	keymap_bind (mail_view_map, "p", "mail-view-prev");
	keymap_bind (mail_view_map, "\\C-p", "mail-view-prev");
	keymap_bind (mail_view_map, " ", "scroll-up");
	keymap_bind (mail_view_map, "b", "scroll-down");
	keymap_bind (mail_view_map, "\\BACKSPACE", "scroll-down");
	keymap_bind (mail_view_map, "i", "mail-view-focus-index");
	keymap_bind (mail_view_map, "\\TAB", "mail-view-tab");
	keymap_bind (mail_view_map, "z", "mail-view-zoom");
	keymap_bind (mail_view_map, "+", "mail-compose");
	keymap_bind (mail_view_map, "c", "mail-compose");
	keymap_bind (mail_view_map, "r", "mail-view-reply");
	keymap_bind (mail_view_map, "R", "mail-view-reply-all");
	keymap_bind (mail_view_map, "F", "mail-view-forward");
	keymap_bind (mail_view_map, "!", "mail-view-toggle-star");
	keymap_bind (mail_view_map, "I", "mail-view-toggle-star");
	keymap_bind (mail_view_map, "N", "mail-view-toggle-unread");
	keymap_bind (mail_view_map, "D", "mail-view-delete");
	keymap_bind (mail_view_map, "a", "mail-view-save-attachment");
	keymap_bind (mail_view_map, "H", "mail-view-open-html");
	keymap_bind (mail_view_map, "h", "mail-view-toggle-headers");
	keymap_bind (mail_view_map, "T", "mail-view-create-todo");
	keymap_bind (mail_view_map, "\\RET", "mail-view-activate");
	keymap_bind (mail_view_map, "?", "mail-help");
	keymap_bind (mail_view_map, "q", "mail-view-quit");

	/* *Mail Compose* keymap (inherits full normal editing, adds C-c chords). */
	mail_compose_map = keymap_new ();
	keymap_bind (mail_compose_map, "\\C-c\\C-c", "mail-compose-send");
	keymap_bind (mail_compose_map, "\\C-c\\C-a", "mail-compose-attach");
	keymap_bind (mail_compose_map, "\\C-c\\C-k", "mail-compose-cancel");
}
