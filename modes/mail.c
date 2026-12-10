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

/* Buffer-local variables (static so map_free(bp->vars, NULL) stays clean). */
static VarEntry mail_var_trunc_on = { (char *) "truncate-lines", (char *) "nil", (char *) "t", true, (char *) "" };
static VarEntry mail_var_trunc_off = { (char *) "truncate-lines", (char *) "nil", (char *) "nil", true, (char *) "" };
static VarEntry mail_var_wrap_on = { (char *) "word-wrap", (char *) "t", (char *) "t", true, (char *) "" };
static VarEntry mail_var_linenum_off = { (char *) "line-number-mode", (char *) "nil", (char *) "nil", true, (char *) "" };
static VarEntry mail_var_relline_off = { (char *) "relative-line-number-mode", (char *) "nil", (char *) "nil", true, (char *) "" };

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

#define INDEX_MAX_CHIPS 10
typedef struct {
	enum IndexLineKind kind;
	size_t msg_idx;		/* Index into index->msgs, for IL_MSG. */
	size_t chip_start[INDEX_MAX_CHIPS];
	size_t chip_end[INDEX_MAX_CHIPS];
	int chip_action[INDEX_MAX_CHIPS];
	size_t nchips;
	/* Byte spans within IL_MSG for precise syntax coloring. */
	size_t dot_start, dot_end;
	size_t flag_start, flag_end;
	size_t att_start, att_end;
	size_t sender_start, sender_end;
	size_t tree_start, tree_end;
	size_t subj_start, subj_end;
	size_t date_start, date_end;
} IndexLine;

enum IndexChipAct {
	ICA_FILTER_ALL = 1,
	ICA_FILTER_UNREAD,
	ICA_FILTER_STARRED,
	ICA_COMPOSE,
	ICA_SYNC,
	ICA_SEARCH,
	ICA_OLDER,
	ICA_FOLDER,
	ICA_SETUP,
	ICA_HELP,
	ICA_CLEAR_SEARCH,
};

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
	size_t key_start, key_end;	/* Header label inside box. */
	size_t val_start, val_end;	/* Header value inside box. */
	size_t badge_start, badge_end;	/* Star / unread badge on subject line. */
	size_t link_start[VIEW_MAX_LINKS];
	size_t link_end[VIEW_MAX_LINKS];
	int link_kind[VIEW_MAX_LINKS];	/* 1=action, 2=attachment, 3=url */
	int link_arg[VIEW_MAX_LINKS];
	size_t nlinks;
} ViewLine;

enum ViewAction {
	VA_REPLY = 1,
	VA_REPLY_ALL,
	VA_FORWARD,
	VA_STAR,
	VA_UNREAD,
	VA_DELETE,
	VA_ATTACH,
	VA_HTML,
	VA_TODO,
	VA_CLOSE,
};

/* Unified Buffer->mail payload. */
struct Mail {
	enum MailBufKind kind;
	Buffer *bp;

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
	size_t nilines;
	size_t *istarts;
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
	size_t nvlines;
	size_t *vstarts;
	char **urls;
	size_t nurls;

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
	char *home = get_home_dir ();
	char *dir = path_join (home, ".xzile.d");
	free (home);
	mkdir (dir, 0700);
	char *tmpl = xasprintf ("%s/.mail-tmp-%ld-XXXXXX", dir, (long) getpid ());
	free (dir);
	int fd = mkstemp (tmpl);
	if (fd < 0) {
		free (tmpl);
		return NULL;
	}
	fchmod (fd, 0600);
	size_t off = 0;
	while (off < len) {
		ssize_t w = write (fd, json_text + off, len - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			close (fd);
			unlink (tmpl);
			free (tmpl);
			return NULL;
		}
		off += (size_t) w;
	}
	close (fd);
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
sb_add_fitted (StrBuf *sb, const char *text, int max_cols, bool pad_right)
{
	if (max_cols <= 0)
		return;
	const char *s = text != NULL ? text : "";
	size_t len = strlen (s);
	int total_w = tui_width (s, len);
	if (total_w <= max_cols) {
		sb_addn (sb, s, len);
		if (pad_right) {
			for (int i = total_w; i < max_cols; i++)
				sb_addc (sb, ' ');
		}
		return;
	}
	const char *ell = tui_unicode () ? "\xe2\x80\xa6" : ".";
	int ell_w = 1;
	int target = max_cols - ell_w;
	if (target < 0)
		target = 0;
	size_t pos = 0;
	int col = 0;
	while (pos < len) {
		size_t clen = 0;
		uint32_t cp = utf8_decode (s, len, pos, &clen);
		if (clen == 0)
			clen = 1;
		int cw = utf8_char_display_width (cp);
		if (cw < 0)
			cw = 0;
		if (col + cw > target)
			break;
		sb_addn (sb, s + pos, clen);
		col += cw;
		pos += clen;
	}
	if (max_cols >= ell_w) {
		sb_add (sb, ell);
		col += ell_w;
	}
	if (pad_right) {
		for (int i = col; i < max_cols; i++)
			sb_addc (sb, ' ');
	}
}

static void
sb_add_spaces (StrBuf *sb, int n)
{
	for (int i = 0; i < n; i++)
		sb_addc (sb, ' ');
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
	Process *p = process_start (argv, NULL, NULL, false, 0, 0, NULL, NULL, NULL, NULL);
	if (p != NULL)
		process_set_background (p);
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
	free (d->raw_headers);
	for (size_t i = 0; i < d->natts; i++) {
		free (d->atts[i].filename);
		free (d->atts[i].content_type);
	}
	free (d->atts);
	free (d);
}

static void
mail_view_clear_urls (Mail *vv)
{
	for (size_t i = 0; i < vv->nurls; i++)
		free (vv->urls[i]);
	free (vv->urls);
	vv->urls = NULL;
	vv->nurls = 0;
}

static void
mail_apply_clean_vars (Buffer *bp, bool truncate, bool no_linenum)
{
	if (bp->vars == NULL)
		bp->vars = map_new ();
	map_set (bp->vars, "truncate-lines", truncate ? &mail_var_trunc_on : &mail_var_trunc_off);
	if (!truncate)
		map_set (bp->vars, "word-wrap", &mail_var_wrap_on);
	if (no_linenum) {
		map_set (bp->vars, "line-number-mode", &mail_var_linenum_off);
		map_set (bp->vars, "relative-line-number-mode", &mail_var_relline_off);
	}
}

/*--------------------------------------------------------------------------
 * Line lookup helpers
 *--------------------------------------------------------------------------*/

static size_t
index_line_at (const Mail *mv, size_t off)
{
	if (mv == NULL || mv->nilines == 0 || mv->istarts == NULL)
		return 0;
	size_t lo = 0, hi = mv->nilines;
	while (lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (mv->istarts[mid] <= off)
			lo = mid;
		else
			hi = mid;
	}
	return lo;
}

static MailSummary *
index_current_msg (Mail *mv)
{
	if (mv == NULL || mv->nilines == 0 || !buffer_is_live (mv->bp))
		return NULL;
	size_t idx = index_line_at (mv, buffer_pt (mv->bp));
	if (idx >= mv->nilines || mv->ilines[idx].kind != IL_MSG)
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

static size_t
view_line_at (const Mail *vv, size_t off)
{
	if (vv == NULL || vv->nvlines == 0 || vv->vstarts == NULL)
		return 0;
	size_t lo = 0, hi = vv->nvlines;
	while (lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (vv->vstarts[mid] <= off)
			lo = mid;
		else
			hi = mid;
	}
	return lo;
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
	if (mv == NULL || !buffer_is_live (mv->bp) || idx >= mv->nilines)
		return;
	size_t off = mv->istarts[idx];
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
	if (mv == NULL || !buffer_is_live (mv->bp) || idx >= mv->nilines)
		return;
	if (mv->ilines[idx].kind != IL_MSG || mv->ilines[idx].msg_idx >= mv->nmsgs)
		return;
	long uid = mv->msgs[mv->ilines[idx].msg_idx].uid;
	set_uid_mark (mv, uid, c);
	size_t lo = mv->istarts[idx];
	if (lo < buffer_length (mv->bp) && buffer_get_char (mv->bp, lo) != c) {
		size_t pt = buffer_pt (mv->bp);
		bool old_ro = mv->bp->readonly;
		mv->bp->readonly = false;
		buffer_goto_offset (mv->bp, lo);
		buffer_replace_estr (mv->bp, 1, ev_of (&c, 1, eol_lf));
		buffer_goto_offset (mv->bp, pt);
		mv->bp->readonly = old_ro;
		mv->bp->modified = false;
	}
}

static size_t
collect_marked_uids (const Mail *mv, char mark, long **out_uids)
{
	*out_uids = NULL;
	if (mv == NULL)
		return 0;
	long *v = NULL;
	size_t n = 0;
	for (size_t i = 0; i < mv->nmsgs; i++) {
		if (uid_is_killed (mv, mv->msgs[i].uid))
			continue;
		if (uid_mark (mv, mv->msgs[i].uid) == mark) {
			v = xrealloc (v, (n + 1) * sizeof *v);
			v[n++] = mv->msgs[i].uid;
		}
	}
	*out_uids = v;
	return n;
}

/* Dired rule: operate on `*'-marked messages, or else the message at point. */
static size_t
collect_target_uids (Mail *mv, long **out_uids)
{
	size_t n = collect_marked_uids (mv, '*', out_uids);
	if (n > 0)
		return n;
	MailSummary *ms = index_current_msg (mv);
	if (ms == NULL) {
		minibuf_error ("No message on this line");
		return 0;
	}
	long *v = xmalloc (sizeof *v);
	v[0] = ms->uid;
	*out_uids = v;
	return 1;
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

static void
mail_job_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	MailJob *j = owner;
	if (j->out.len < MAIL_MAX_OUTPUT)
		sb_addn (&j->out, data, MIN (len, MAIL_MAX_OUTPUT - j->out.len));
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

	Process *proc = process_start (argv, NULL, NULL, false, 0, 0, NULL, mail_job_output, mail_job_exit, j);
	if (proc == NULL) {
		sb_free (&j->out);
		free (j->folder);
		free (j->extra);
		free (j);
		return NULL;
	}
	process_set_background (proc);
	j->proc = proc;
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
	size_t idx = mv->nilines;
	mv->ilines = xrealloc (mv->ilines, (idx + 1) * sizeof *mv->ilines);
	mv->istarts = xrealloc (mv->istarts, (idx + 2) * sizeof *mv->istarts);
	mv->ilines[idx] = *meta;
	mv->istarts[idx] = buf->len;
	sb_add (buf, line);
	sb_addc (buf, '\n');
	mv->istarts[idx + 1] = buf->len;
	mv->nilines = idx + 1;
}

static void
index_add_chip (StrBuf *lb, IndexLine *m, const char *label, int action)
{
	if (m->nchips >= INDEX_MAX_CHIPS) {
		sb_add (lb, label);
		return;
	}
	size_t k = m->nchips++;
	m->chip_start[k] = lb->len;
	sb_add (lb, label);
	m->chip_end[k] = lb->len;
	m->chip_action[k] = action;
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

	free (mv->ilines);
	free (mv->istarts);
	mv->ilines = NULL;
	mv->istarts = NULL;
	mv->nilines = 0;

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
		sb_addc (&lb, ' ');

		char buf[64];
		snprintf (buf, sizeof buf, mv->filter == MF_ALL ? "[All]" : " All ");
		index_add_chip (&lb, &m, buf, ICA_FILTER_ALL);
		sb_addc (&lb, ' ');

		if (mv->unread_count > 0)
			snprintf (buf, sizeof buf, mv->filter == MF_UNREAD ? "[Unread %ld]" : " Unread %ld ",
				  mv->unread_count);
		else
			snprintf (buf, sizeof buf, mv->filter == MF_UNREAD ? "[Unread]" : " Unread ");
		index_add_chip (&lb, &m, buf, ICA_FILTER_UNREAD);
		sb_addc (&lb, ' ');

		if (mv->starred_count > 0)
			snprintf (buf, sizeof buf, mv->filter == MF_STARRED ? "[Starred %ld]" : " Starred %ld ",
				  mv->starred_count);
		else
			snprintf (buf, sizeof buf, mv->filter == MF_STARRED ? "[Starred]" : " Starred ");
		index_add_chip (&lb, &m, buf, ICA_FILTER_STARRED);

		sb_add (&lb, u ? "  \xe2\x94\x82  " : "  |  ");
		index_add_chip (&lb, &m, "[+ Compose]", ICA_COMPOSE);
		sb_add (&lb, "  ");
		index_add_chip (&lb, &m, "[g Sync]", ICA_SYNC);
		sb_add (&lb, "  ");
		index_add_chip (&lb, &m, "[/ Search]", ICA_SEARCH);
		sb_add (&lb, "  ");
		index_add_chip (&lb, &m, "[L Older]", ICA_OLDER);
		sb_add (&lb, "  ");
		index_add_chip (&lb, &m, "[^ Folder]", ICA_FOLDER);
		sb_add (&lb, "  ");
		index_add_chip (&lb, &m, "[S Setup]", ICA_SETUP);
		sb_add (&lb, "  ");
		index_add_chip (&lb, &m, "[?]", ICA_HELP);

		if (mv->query != NULL && mv->query[0] != '\0') {
			sb_add (&lb, "   ");
			char *qpill = xasprintf ("filter:%s [x]", mv->query);
			index_add_chip (&lb, &m, qpill, ICA_CLEAR_SEARCH);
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
				target_line = mv->nilines;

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
			sb_add_fitted (&lb, who, sender_w, true);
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
			sb_add_fitted (&lb, ms->subject, rem_subj, true);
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

	Buffer *bp = mv->bp;
	bool old_ro = bp->readonly;
	bp->readonly = false;
	bp->noundo = true;
	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_of (sb.s != NULL ? sb.s : "", sb.len, eol_lf));
	bp->readonly = old_ro;
	bp->modified = false;
	sb_free (&sb);

	if (target_line == 0) {
		for (size_t i = 0; i < mv->nilines; i++) {
			if (mv->ilines[i].kind == IL_MSG) {
				target_line = i;
				break;
			}
		}
	}
	if (target_line < mv->nilines)
		goto_subject_line (mv, target_line);
	thisflag |= FLAG_NEED_RESYNC;
}

/*--------------------------------------------------------------------------
 * *Mail View* Reader Rendering
 *--------------------------------------------------------------------------*/

static void
view_push_line (Mail *vv, StrBuf *buf, const char *line, const ViewLine *meta)
{
	size_t idx = vv->nvlines;
	vv->vlines = xrealloc (vv->vlines, (idx + 1) * sizeof *vv->vlines);
	vv->vstarts = xrealloc (vv->vstarts, (idx + 2) * sizeof *vv->vstarts);
	vv->vlines[idx] = *meta;
	vv->vstarts[idx] = buf->len;
	sb_add (buf, line);
	sb_addc (buf, '\n');
	vv->vstarts[idx + 1] = buf->len;
	vv->nvlines = idx + 1;
}

static void
view_add_link (StrBuf *lb, ViewLine *m, const char *text, int kind, int arg)
{
	if (m->nlinks >= VIEW_MAX_LINKS) {
		sb_add (lb, text);
		return;
	}
	size_t k = m->nlinks++;
	m->link_start[k] = lb->len;
	sb_add (lb, text);
	m->link_end[k] = lb->len;
	m->link_kind[k] = kind;
	m->link_arg[k] = arg;
}

static void
view_detect_urls (Mail *vv, const char *line, size_t len, ViewLine *m)
{
	size_t i = 0;
	while (i + 8 < len && m->nlinks < VIEW_MAX_LINKS) {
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
		if (end > start + 10) {
			vv->urls = xrealloc (vv->urls, (vv->nurls + 1) * sizeof *vv->urls);
			int uidx = (int) vv->nurls;
			vv->urls[vv->nurls++] = xstrndup (line + start, end - start);
			size_t k = m->nlinks++;
			m->link_start[k] = start;
			m->link_end[k] = end;
			m->link_kind[k] = 3;
			m->link_arg[k] = uidx;
		}
		i = end > i ? end : i + 1;
	}
}

static void
view_push_box_row (Mail *vv, StrBuf *sb, int inner_w, const char *label, const char *value,
		   const char *badge, bool u)
{
	ViewLine m;
	memset (&m, 0, sizeof m);
	m.kind = VL_BOX_ROW;
	StrBuf lb;
	sb_init (&lb);
	sb_add (&lb, u ? " \xe2\x94\x82 " : " | ");
	m.key_start = lb.len;
	sb_add_fitted (&lb, label, 8, true);
	m.key_end = lb.len;
	sb_add (&lb, " ");

	int badge_w = (badge != NULL && badge[0] != '\0') ? tui_width (badge, strlen (badge)) + 2 : 0;
	int val_w = inner_w - 2 - 9 - badge_w;
	if (val_w < 10)
		val_w = 10;

	m.val_start = lb.len;
	sb_add_fitted (&lb, value != NULL ? value : "", val_w, true);
	m.val_end = lb.len;

	if (badge_w > 0) {
		sb_add (&lb, "  ");
		m.badge_start = lb.len;
		sb_add (&lb, badge);
		m.badge_end = lb.len;
	}
	sb_add (&lb, u ? " \xe2\x94\x82" : " |");
	view_push_line (vv, sb, lb.s, &m);
	sb_free (&lb);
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

	free (vv->vlines);
	free (vv->vstarts);
	vv->vlines = NULL;
	vv->vstarts = NULL;
	vv->nvlines = 0;
	mail_view_clear_urls (vv);

	StrBuf sb;
	sb_init (&sb);

	const MailDetail *d = vv->detail;
	int box_w = (int) MIN (width > 2 ? width - 2 : 52, (size_t) 112);
	int inner_w = box_w - 2;

	if (d != NULL) {
		/* Top border */
		{
			ViewLine m;
			memset (&m, 0, sizeof m);
			m.kind = VL_BOX_TOP;
			StrBuf lb;
			sb_init (&lb);
			sb_add (&lb, u ? " \xe2\x95\xad" : " +");
			sb_add_repeat (&lb, u ? "\xe2\x94\x80" : "-", inner_w);
			sb_add (&lb, u ? "\xe2\x95\xae" : "+");
			view_push_line (vv, &sb, lb.s, &m);
			sb_free (&lb);
		}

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
		view_push_box_row (vv, &sb, inner_w, "Subject", d->subject, badge.s, u);
		sb_free (&badge);

		/* From */
		char *from_disp = (d->from_name[0] != '\0' && d->from_addr[0] != '\0' &&
				   strcasecmp (d->from_name, d->from_addr) != 0)
			? xasprintf ("%s <%s>", d->from_name, d->from_addr)
			: xstrdup (d->from_addr[0] != '\0' ? d->from_addr : d->from_name);
		view_push_box_row (vv, &sb, inner_w, "From", from_disp, NULL, u);
		free (from_disp);

		if (d->to_addr != NULL && d->to_addr[0] != '\0')
			view_push_box_row (vv, &sb, inner_w, "To", d->to_addr, NULL, u);
		if (d->cc_addr != NULL && d->cc_addr[0] != '\0')
			view_push_box_row (vv, &sb, inner_w, "Cc", d->cc_addr, NULL, u);
		if (d->date_raw != NULL && d->date_raw[0] != '\0')
			view_push_box_row (vv, &sb, inner_w, "Date", d->date_raw, NULL, u);

		/* Attachments inside header card (clickable pills!) */
		if (d->natts > 0) {
			ViewLine m;
			memset (&m, 0, sizeof m);
			m.kind = VL_BOX_ROW;
			StrBuf lb;
			sb_init (&lb);
			sb_add (&lb, u ? " \xe2\x94\x82 " : " | ");
			m.key_start = lb.len;
			sb_add_fitted (&lb, "Attach", 8, true);
			m.key_end = lb.len;
			sb_addc (&lb, ' ');
			int used = 11;
			for (size_t i = 0; i < d->natts && m.nlinks < VIEW_MAX_LINKS; i++) {
				char sz[24];
				format_size_human (d->atts[i].size_bytes, sz);
				char *pill = xasprintf ("[%zu: %s (%s)]", i + 1, d->atts[i].filename, sz);
				int pw = tui_width (pill, strlen (pill));
				if (used + pw + 2 > inner_w && i > 0) {
					free (pill);
					break;
				}
				if (i > 0) {
					sb_add (&lb, "  ");
					used += 2;
				}
				view_add_link (&lb, &m, pill, 2, (int) i);
				used += pw;
				free (pill);
			}
			int pad = inner_w - used;
			if (pad > 0)
				sb_add_spaces (&lb, pad);
			sb_add (&lb, u ? " \xe2\x94\x82" : " |");
			view_push_line (vv, &sb, lb.s, &m);
			sb_free (&lb);
		}

		/* Bottom border */
		{
			ViewLine m;
			memset (&m, 0, sizeof m);
			m.kind = VL_BOX_BOT;
			StrBuf lb;
			sb_init (&lb);
			sb_add (&lb, u ? " \xe2\x95\xb0" : " +");
			sb_add_repeat (&lb, u ? "\xe2\x94\x80" : "-", inner_w);
			sb_add (&lb, u ? "\xe2\x95\xaf" : "+");
			view_push_line (vv, &sb, lb.s, &m);
			sb_free (&lb);
		}

		/* Action toolbar */
		{
			ViewLine m;
			memset (&m, 0, sizeof m);
			m.kind = VL_TOOLBAR;
			StrBuf lb;
			sb_init (&lb);
			sb_addc (&lb, ' ');
			view_add_link (&lb, &m, "[r Reply]", 1, VA_REPLY);
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, "[R All]", 1, VA_REPLY_ALL);
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, "[F Fwd]", 1, VA_FORWARD);
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, d->flagged ? "[! Unstar]" : "[! Star]", 1, VA_STAR);
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, d->seen ? "[N Unread]" : "[N Read]", 1, VA_UNREAD);
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, "[D Del]", 1, VA_DELETE);
			if (d->natts > 0) {
				sb_add (&lb, "  ");
				view_add_link (&lb, &m, "[a Save]", 1, VA_ATTACH);
			}
			if (d->has_html) {
				sb_add (&lb, "  ");
				view_add_link (&lb, &m, "[H HTML]", 1, VA_HTML);
			}
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, "[T TODO]", 1, VA_TODO);
			sb_add (&lb, "  ");
			view_add_link (&lb, &m, "[q Close]", 1, VA_CLOSE);
			view_push_line (vv, &sb, lb.s, &m);
			sb_free (&lb);
		}

		/* Blank breathing line */
		{
			ViewLine m;
			memset (&m, 0, sizeof m);
			m.kind = VL_BODY;
			view_push_line (vv, &sb, "", &m);
		}

		/* Optional raw headers toggle (`h`) */
		if (vv->show_raw_headers && d->raw_headers != NULL && d->raw_headers[0] != '\0') {
			const char *p = d->raw_headers;
			while (*p != '\0') {
				const char *nl = strchr (p, '\n');
				size_t len = nl != NULL ? (size_t) (nl - p) : strlen (p);
				while (len > 0 && p[len - 1] == '\r')
					len--;
				char *ln = xasprintf (" %.*s", (int) len, p);
				ViewLine m;
				memset (&m, 0, sizeof m);
				m.kind = VL_RAW_HDR;
				view_push_line (vv, &sb, ln, &m);
				free (ln);
				if (nl == NULL)
					break;
				p = nl + 1;
			}
			ViewLine sep;
			memset (&sep, 0, sizeof sep);
			sep.kind = VL_HR;
			StrBuf hr;
			sb_init (&hr);
			sb_addc (&hr, ' ');
			sb_add_repeat (&hr, u ? "\xe2\x94\x80" : "-", inner_w);
			view_push_line (vv, &sb, hr.s, &sep);
			sb_free (&hr);
		}
	}

	if (vv->loading_body) {
		ViewLine m;
		memset (&m, 0, sizeof m);
		m.kind = VL_STATUS;
		char *msg = xasprintf (" %s Fetching message body from IMAP...", spinner_glyph ());
		view_push_line (vv, &sb, msg, &m);
		free (msg);
	} else if (vv->load_error != NULL) {
		ViewLine m;
		memset (&m, 0, sizeof m);
		m.kind = VL_STATUS;
		char *msg = xasprintf (" Error loading message: %s", vv->load_error);
		view_push_line (vv, &sb, msg, &m);
		free (msg);
	} else if (d != NULL) {
		const char *body = d->text_body != NULL ? d->text_body : "";
		if (body[0] == '\0') {
			ViewLine m;
			memset (&m, 0, sizeof m);
			m.kind = VL_STATUS;
			view_push_line (vv, &sb, " (Empty message body)", &m);
		} else {
			bool in_sig = false;
			bool in_diff = false;
			const char *p = body;
			while (*p != '\0') {
				const char *nl = strchr (p, '\n');
				size_t len = nl != NULL ? (size_t) (nl - p) : strlen (p);
				while (len > 0 && p[len - 1] == '\r')
					len--;

				if (len == 2 && p[0] == '-' && p[1] == '-')
					in_sig = true;
				else if (len == 3 && p[0] == '-' && p[1] == '-' && p[2] == ' ')
					in_sig = true;

				if (len >= 10 && strncmp (p, "diff --git", 10) == 0)
					in_diff = true;

				StrBuf lb;
				sb_init (&lb);
				sb_addc (&lb, ' ');
				sb_addn (&lb, p, len);

				ViewLine m;
				memset (&m, 0, sizeof m);
				if (in_sig) {
					m.kind = VL_SIG;
				} else if (len > 0 && p[0] == '>') {
					int depth = 0;
					for (size_t k = 0; k < len; k++) {
						if (p[k] == '>')
							depth++;
						else if (p[k] != ' ')
							break;
					}
					m.kind = depth >= 3 ? VL_QUOTE3 : depth == 2 ? VL_QUOTE2 : VL_QUOTE1;
				} else if (len >= 10 && strncmp (p, "diff --git", 10) == 0) {
					m.kind = VL_DIFF_FILE;
				} else if (in_diff && len >= 4 && (strncmp (p, "--- ", 4) == 0 || strncmp (p, "+++ ", 4) == 0)) {
					m.kind = VL_DIFF_FILE;
				} else if (len >= 3 && strncmp (p, "@@ ", 3) == 0) {
					m.kind = VL_DIFF_HUNK;
					in_diff = true;
				} else if (in_diff && len >= 1 && p[0] == '+') {
					m.kind = VL_DIFF_ADD;
				} else if (in_diff && len >= 1 && p[0] == '-') {
					m.kind = VL_DIFF_DEL;
				} else if (len >= 2 && p[0] == '#' && (p[1] == ' ' || (len >= 3 && p[1] == '#' && p[2] == ' '))) {
					m.kind = VL_HEADING;
				} else if (len >= 6 && strncmp (p, "\xe2\x94\x80\xe2\x94\x80", 6) == 0) {
					m.kind = VL_HR;
				} else {
					m.kind = VL_BODY;
				}

				view_detect_urls (vv, lb.s, lb.len, &m);
				view_push_line (vv, &sb, lb.s, &m);
				sb_free (&lb);

				if (nl == NULL)
					break;
				p = nl + 1;
			}
		}
	}

	Buffer *bp = vv->bp;
	bool old_ro = bp->readonly;
	bp->readonly = false;
	bp->noundo = true;
	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_of (sb.s != NULL ? sb.s : "", sb.len, eol_lf));
	bp->readonly = old_ro;
	bp->modified = false;
	sb_free (&sb);
	buffer_goto_offset (bp, 0);
	thisflag |= FLAG_NEED_RESYNC;
}

/*--------------------------------------------------------------------------
 * Syntax Highlighters for *Mail*, *Mail View*, and *Mail Compose*
 *--------------------------------------------------------------------------*/

static void
mail_paint (const char **faces, size_t len, size_t a, size_t b, const char *face)
{
	if (a >= len || face == NULL)
		return;
	if (b > len)
		b = len;
	for (size_t i = a; i < b; i++)
		faces[i] = face;
}

static int
mail_index_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o,
		      size_t len, int start_state, const char **face_names)
{
	(void) mode;
	(void) start_state;
	Mail *mv = bp->mail;
	if (mv == NULL || mv->kind != MB_INDEX || line_idx >= mv->nilines)
		return SYNTAX_STATE_NORMAL;

	const IndexLine *ln = &mv->ilines[line_idx];
	switch (ln->kind) {
	case IL_HEADER:
		mail_paint (face_names, len, 0, len, FACE_TUI_MUTED);
		mail_paint (face_names, len, 0, ln->subj_start, FACE_TUI_KEY);
		mail_paint (face_names, len, ln->subj_start, ln->subj_end, FACE_TUI_TITLE);
		mail_paint (face_names, len, ln->sender_start, ln->sender_end, FACE_TUI_MUTED);
		mail_paint (face_names, len, ln->date_start, ln->date_end,
			    mv->syncing ? FACE_WARNING : mv->sync_status != NULL ? FACE_ERROR : FACE_SUCCESS);
		break;
	case IL_TOOLBAR:
		mail_paint (face_names, len, 0, len, FACE_TUI_MUTED);
		for (size_t c = 0; c < ln->nchips; c++) {
			int act = ln->chip_action[c];
			bool active = (act == ICA_FILTER_ALL && mv->filter == MF_ALL) ||
				(act == ICA_FILTER_UNREAD && mv->filter == MF_UNREAD) ||
				(act == ICA_FILTER_STARRED && mv->filter == MF_STARRED);
			const char *fc = active ? FACE_TUI_KEY
				: act == ICA_COMPOSE ? FACE_SUCCESS
				: act == ICA_CLEAR_SEARCH ? FACE_WARNING
				: FACE_LINK;
			mail_paint (face_names, len, ln->chip_start[c], ln->chip_end[c], fc);
		}
		break;
	case IL_RULE:
		mail_paint (face_names, len, 0, len, FACE_TUI_BORDER);
		break;
	case IL_INFO:
		mail_paint (face_names, len, 0, len, FACE_TUI_MUTED);
		break;
	case IL_MSG: {
		size_t pt = buffer_pt (bp);
		bool selected = (pt >= start_o && pt <= start_o + len);
		char mk = len > 0 ? buffer_get_char (bp, start_o) : ' ';
		const char *mk_face = mk == 'D' ? FACE_ERROR : mk == '*' ? FACE_WARNING : NULL;
		const MailSummary *ms = ln->msg_idx < mv->nmsgs ? &mv->msgs[ln->msg_idx] : NULL;
		if (selected) {
			mail_paint (face_names, len, 0, len, FACE_PICKER_SELECTION);
			if (mk_face != NULL)
				mail_paint (face_names, len, 0, 1, mk_face);
		} else if (ms != NULL) {
			bool unread = !ms->seen;
			mail_paint (face_names, len, 0, len, FACE_DEFAULT);
			if (mk_face != NULL)
				mail_paint (face_names, len, 0, 1, mk_face);
			if (unread)
				mail_paint (face_names, len, ln->dot_start, ln->dot_end, FACE_TUI_KEY);
			if (ms->flagged)
				mail_paint (face_names, len, ln->flag_start, ln->flag_end, FACE_WARNING);
			if (ms->has_attachments)
				mail_paint (face_names, len, ln->att_start, ln->att_end, FACE_FONT_LOCK_TYPE);
			else if (ms->answered)
				mail_paint (face_names, len, ln->att_start, ln->att_end, FACE_SUCCESS);
			mail_paint (face_names, len, ln->sender_start, ln->sender_end,
				    mk == 'D' ? FACE_ERROR
				    : unread ? FACE_TUI_TITLE : FACE_FONT_LOCK_FUNCTION_NAME);
			if (ln->tree_end > ln->tree_start)
				mail_paint (face_names, len, ln->tree_start, ln->tree_end, FACE_TUI_MUTED);
			mail_paint (face_names, len, ln->subj_start, ln->subj_end,
				    mk_face != NULL ? mk_face
				    : unread ? FACE_TUI_TITLE : FACE_DEFAULT);
			mail_paint (face_names, len, ln->date_start, ln->date_end,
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
	if (vv == NULL || vv->kind != MB_VIEW || line_idx >= vv->nvlines)
		return SYNTAX_STATE_NORMAL;

	const ViewLine *ln = &vv->vlines[line_idx];
	switch (ln->kind) {
	case VL_BOX_TOP:
	case VL_BOX_BOT:
		mail_paint (face_names, len, 0, len, FACE_TUI_BORDER);
		break;
	case VL_BOX_ROW:
		mail_paint (face_names, len, 0, len, FACE_TUI_BORDER);
		mail_paint (face_names, len, ln->key_start, ln->key_end, FACE_TUI_MUTED);
		mail_paint (face_names, len, ln->val_start, ln->val_end,
			    line_idx == 1 ? FACE_TUI_TITLE : line_idx == 2 ? FACE_TUI_KEY : FACE_DEFAULT);
		if (ln->badge_end > ln->badge_start)
			mail_paint (face_names, len, ln->badge_start, ln->badge_end, FACE_WARNING);
		for (size_t k = 0; k < ln->nlinks; k++)
			mail_paint (face_names, len, ln->link_start[k], ln->link_end[k], FACE_LINK);
		break;
	case VL_TOOLBAR:
		mail_paint (face_names, len, 0, len, FACE_TUI_MUTED);
		for (size_t k = 0; k < ln->nlinks; k++) {
			const char *fc = ln->link_arg[k] == VA_REPLY ? FACE_SUCCESS
				: ln->link_arg[k] == VA_DELETE ? FACE_ERROR
				: ln->link_arg[k] == VA_STAR ? FACE_WARNING
				: FACE_LINK;
			mail_paint (face_names, len, ln->link_start[k], ln->link_end[k], fc);
		}
		break;
	case VL_RAW_HDR:
		mail_paint (face_names, len, 0, len, FACE_TUI_MUTED);
		break;
	case VL_QUOTE1:
		mail_paint (face_names, len, 0, len, FACE_MARKDOWN_BLOCKQUOTE);
		break;
	case VL_QUOTE2:
		mail_paint (face_names, len, 0, len, FACE_FONT_LOCK_TYPE);
		break;
	case VL_QUOTE3:
		mail_paint (face_names, len, 0, len, FACE_FONT_LOCK_COMMENT);
		break;
	case VL_SIG:
		mail_paint (face_names, len, 0, len, FACE_TUI_MUTED);
		break;
	case VL_HEADING:
		mail_paint (face_names, len, 0, len, FACE_MARKDOWN_HEADER_2);
		break;
	case VL_DIFF_FILE:
		mail_paint (face_names, len, 0, len, FACE_MAGIT_DIFF_FILE_HEADING);
		break;
	case VL_DIFF_HUNK:
		mail_paint (face_names, len, 0, len, FACE_MAGIT_DIFF_HUNK_HEADING);
		break;
	case VL_DIFF_ADD:
		mail_paint (face_names, len, 0, len, FACE_MAGIT_DIFF_ADDED);
		break;
	case VL_DIFF_DEL:
		mail_paint (face_names, len, 0, len, FACE_MAGIT_DIFF_REMOVED);
		break;
	case VL_HR:
		mail_paint (face_names, len, 0, len, FACE_TUI_BORDER);
		break;
	case VL_STATUS:
		mail_paint (face_names, len, 0, len, vv->load_error != NULL ? FACE_ERROR : FACE_WARNING);
		break;
	case VL_BODY:
		mail_paint (face_names, len, 0, len, FACE_DEFAULT);
		break;
	}
	/* Paint detected URLs on any body/quote line. */
	if (ln->kind != VL_BOX_ROW && ln->kind != VL_TOOLBAR) {
		for (size_t k = 0; k < ln->nlinks; k++) {
			if (ln->link_kind[k] == 3)
				mail_paint (face_names, len, ln->link_start[k], ln->link_end[k], FACE_LINK);
		}
	}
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
			mail_paint (face_names, len, 0, len, FACE_TUI_BORDER);
			next_state = 1;
		} else {
			char *colon = strchr (line, ':');
			if (colon != NULL && (size_t) (colon - line) <= 16) {
				size_t klen = (size_t) (colon - line) + 1;
				mail_paint (face_names, len, 0, klen, FACE_TUI_KEY);
				mail_paint (face_names, len, klen, len, FACE_DEFAULT);
			}
		}
	} else {
		if (len > 0 && line[0] == '>')
			mail_paint (face_names, len, 0, len, FACE_MARKDOWN_BLOCKQUOTE);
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

bool
mail_link_at (Buffer *bp, size_t lo, size_t i, LinkSpan *span, char **target, enum LinkKind *kind)
{
	if (bp == NULL || bp->mail == NULL)
		return false;
	Mail *mb = bp->mail;
	if (mb->kind == MB_INDEX) {
		size_t idx = index_line_at (mb, lo);
		if (idx >= mb->nilines)
			return false;
		const IndexLine *ln = &mb->ilines[idx];
		if (ln->kind == IL_TOOLBAR) {
			for (size_t c = 0; c < ln->nchips; c++) {
				if (i >= ln->chip_start[c] && i < ln->chip_end[c]) {
					span->start = ln->chip_start[c];
					span->end = ln->chip_end[c];
					*target = xstrdup ("mail action");
					*kind = LINK_FILE;
					return true;
				}
			}
		} else if (ln->kind == IL_MSG && ln->msg_idx < mb->nmsgs) {
			if (i >= ln->subj_start && i < ln->subj_end) {
				span->start = ln->subj_start;
				span->end = ln->subj_end;
				*target = xstrdup (mb->msgs[ln->msg_idx].subject);
				*kind = LINK_FILE;
				return true;
			}
		}
		return false;
	}
	if (mb->kind == MB_VIEW) {
		size_t idx = view_line_at (mb, lo);
		if (idx >= mb->nvlines)
			return false;
		const ViewLine *ln = &mb->vlines[idx];
		for (size_t k = 0; k < ln->nlinks; k++) {
			if (i >= ln->link_start[k] && i < ln->link_end[k]) {
				span->start = ln->link_start[k];
				span->end = ln->link_end[k];
				if (ln->link_kind[k] == 3 && ln->link_arg[k] >= 0 &&
				    (size_t) ln->link_arg[k] < mb->nurls)
					*target = xstrdup (mb->urls[ln->link_arg[k]]);
				else
					*target = xstrdup ("mail action");
				*kind = LINK_FILE;
				return true;
			}
		}
	}
	return false;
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

	if (mb->kind == MB_INDEX) {
		size_t idx = index_line_at (mb, o);
		if (idx >= mb->nilines)
			return false;
		const IndexLine *ln = &mb->ilines[idx];
		size_t col_b = o - mb->istarts[idx];
		if (ln->kind == IL_TOOLBAR) {
			for (size_t c = 0; c < ln->nchips; c++) {
				if (col_b >= ln->chip_start[c] && col_b < ln->chip_end[c]) {
					switch (ln->chip_action[c]) {
					case ICA_FILTER_ALL:
						mb->filter = MF_ALL;
						mail_index_load_local (mb, false);
						return true;
					case ICA_FILTER_UNREAD:
						mb->filter = MF_UNREAD;
						mail_index_load_local (mb, false);
						return true;
					case ICA_FILTER_STARRED:
						mb->filter = MF_STARRED;
						mail_index_load_local (mb, false);
						return true;
					case ICA_COMPOSE:
						return funcall ("mail-compose");
					case ICA_SYNC:
						return mail_start_sync (mb, false);
					case ICA_SEARCH:
						return funcall ("mail-search");
					case ICA_OLDER:
						return mail_start_sync (mb, true);
					case ICA_FOLDER:
						return funcall ("mail-switch-folder");
					case ICA_SETUP:
						return mail_open_setup_modal ();
					case ICA_HELP:
						mail_show_help_modal ();
						return true;
					case ICA_CLEAR_SEARCH:
						free (mb->query);
						mb->query = NULL;
						mail_index_load_local (mb, false);
						return true;
					}
				}
			}
			return false;
		}
		if (ln->kind == IL_MSG && ln->msg_idx < mb->nmsgs) {
			const MailSummary *ms = &mb->msgs[ln->msg_idx];
			mb->last_selected_uid = ms->uid;
			/* Like dired_follow_link, clicking opens in another window keeping *Mail* visible. */
			return mail_open_message (mb->folder, ms->uid, MO_OTHER_WINDOW);
		}
		return false;
	}

	if (mb->kind == MB_VIEW) {
		size_t idx = view_line_at (mb, o);
		if (idx >= mb->nvlines)
			return false;
		const ViewLine *ln = &mb->vlines[idx];
		size_t col_b = o - mb->vstarts[idx];
		for (size_t k = 0; k < ln->nlinks; k++) {
			if (col_b >= ln->link_start[k] && col_b < ln->link_end[k]) {
				if (ln->link_kind[k] == 3 && ln->link_arg[k] >= 0 &&
				    (size_t) ln->link_arg[k] < mb->nurls) {
					open_url_external (mb->urls[ln->link_arg[k]]);
					return true;
				}
				if (ln->link_kind[k] == 2 && mb->detail != NULL) {
					return mail_save_attachment_interactive (mb->detail, ln->link_arg[k]);
				}
				if (ln->link_kind[k] == 1 && mb->detail != NULL) {
					switch (ln->link_arg[k]) {
					case VA_REPLY:     return funcall ("mail-view-reply");
					case VA_REPLY_ALL: return funcall ("mail-view-reply-all");
					case VA_FORWARD:   return funcall ("mail-view-forward");
					case VA_STAR:      return funcall ("mail-view-toggle-star");
					case VA_UNREAD:    return funcall ("mail-view-toggle-unread");
					case VA_DELETE:    return funcall ("mail-view-delete");
					case VA_ATTACH:    return funcall ("mail-view-save-attachment");
					case VA_HTML:      return funcall ("mail-view-open-html");
					case VA_TODO:      return funcall ("mail-view-create-todo");
					case VA_CLOSE:     return funcall ("mail-view-quit");
					}
				}
			}
		}
	}
	return false;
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
	free (mb->istarts);
	if (mb->marks != NULL)
		map_free (mb->marks, NULL);
	if (mb->killed != NULL)
		map_free (mb->killed, NULL);

	mail_detail_free (mb->detail);
	free (mb->loading_folder);
	free (mb->load_error);
	free (mb->vlines);
	free (mb->vstarts);
	mail_view_clear_urls (mb);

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
	bp->readonly = true;
	bp->nosave = true;
	bp->noundo = true;
	bp->temporary = false;
	bp->keymap = mail_view_map;
	free (bp->mode_label);
	bp->mode_label = xstrdup ("Mail View");
	mail_apply_clean_vars (bp, false, true);
	buffer_set_highlighter (bp, &mail_view_hl_mode);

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

	/* Optimistically update local UI immediately for snappy Dired feel. */
	if (mail_index_view != NULL && buffer_is_live (mail_index_view->bp)) {
		for (size_t k = 0; k < n; k++) {
			for (size_t i = 0; i < mail_index_view->nmsgs; i++) {
				MailSummary *ms = &mail_index_view->msgs[i];
				if (ms->uid != uids[k])
					continue;
				if (strcmp (flag_name, "seen") == 0 && ms->seen != set_val) {
					ms->seen = set_val;
					mail_index_view->unread_count += set_val ? -1 : 1;
					if (mail_index_view->unread_count < 0)
						mail_index_view->unread_count = 0;
				} else if (strcmp (flag_name, "flagged") == 0 && ms->flagged != set_val) {
					ms->flagged = set_val;
					mail_index_view->starred_count += set_val ? 1 : -1;
					if (mail_index_view->starred_count < 0)
						mail_index_view->starred_count = 0;
				}
				break;
			}
		}
		mail_index_render (mail_index_view, index_current_uid (mail_index_view));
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
	Process *p = process_start (vargv, NULL, NULL, false, 0, 0, NULL, NULL, NULL, NULL);
	if (p != NULL)
		process_set_background (p);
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
	bp->readonly = false;
	bp->nosave = true;
	bp->noundo = false;
	bp->temporary = false;
	bp->keymap = mail_compose_map;
	free (bp->mode_label);
	bp->mode_label = xstrdup ("Mail Compose");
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
	int cursor_y, cursor_x;
	bool cursor_on;
	bool backdrop_clicked;
	char *notice;
	bool notice_ok;
} SetupModal;

static void
sb_edit_splice (StrBuf *sb, size_t *pos, size_t a, size_t b, const char *ins, size_t n)
{
	size_t old_len = sb->len;
	if (a > old_len) a = old_len;
	if (b > old_len) b = old_len;
	if (b < a) b = a;
	size_t tail = old_len - b;
	size_t new_len = a + n + tail;
	if (new_len + 1 > sb->cap) {
		size_t cap = sb->cap ? sb->cap : 64;
		while (cap < new_len + 1)
			cap *= 2;
		sb->s = xrealloc (sb->s, cap);
		sb->cap = cap;
	}
	memmove (sb->s + a + n, sb->s + b, tail);
	if (n > 0)
		memcpy (sb->s + a, ins, n);
	sb->len = new_len;
	sb->s[sb->len] = '\0';
	*pos = a + n;
}

static bool
setup_on_backdrop (const TuiEvent *ev, void *data)
{
	SetupModal *m = data;
	if (ev->kind == TUI_PRESS) {
		m->backdrop_clicked = true;
		return true;
	}
	return false;
}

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
setup_paint_field (TuiRect r, void *data, enum SetupField f, const char *placeholder, bool mask)
{
	SetupModal *m = data;
	bool focused = (m->focus == f);
	tui_clear (r, focused ? FACE_PICKER_SELECTION : FACE_TUI_PANEL);
	const char *txt = m->fields[f].s != NULL ? m->fields[f].s : "";
	size_t len = m->fields[f].len;
	if (len == 0 && !focused && placeholder != NULL) {
		tui_put (r.y, r.x, r.w, placeholder, FACE_TUI_MUTED, 0);
		return;
	}
	if (mask) {
		/* Count UTF-8 chars to show bullets instead of raw password. */
		size_t nchars = 0, cur_chars = 0, p = 0;
		while (p < len) {
			size_t clen = 0;
			utf8_decode (txt, len, p, &clen);
			if (clen == 0) clen = 1;
			if (p < m->pos[f])
				cur_chars++;
			nchars++;
			p += clen;
		}
		StrBuf dots;
		sb_init (&dots);
		const char *dot = tui_unicode () ? "\xe2\x80\xa2" : "*";
		size_t start_c = (int) cur_chars >= r.w ? cur_chars - (size_t) r.w + 1 : 0;
		for (size_t i = start_c; i < nchars && (int) (i - start_c) < r.w; i++)
			sb_add (&dots, dot);
		tui_put (r.y, r.x, r.w, dots.s != NULL ? dots.s : "", focused ? FACE_DEFAULT : FACE_TUI_PANEL, 0);
		sb_free (&dots);
		if (focused) {
			m->cursor_y = r.y;
			m->cursor_x = r.x + MIN ((int) (cur_chars - start_c), MAX (r.w - 1, 0));
			m->cursor_on = true;
		}
		return;
	}
	int cur_col = tui_width (txt, MIN (m->pos[f], len));
	int scroll = cur_col >= r.w ? cur_col - r.w + 1 : 0;
	size_t start = 0;
	int col = 0;
	while (start < len && col < scroll) {
		size_t clen = 0;
		uint32_t cp = utf8_decode (txt, len, start, &clen);
		int cw = utf8_char_display_width (cp);
		col += cw > 0 ? cw : 0;
		start += clen > 0 ? clen : 1;
	}
	tui_put (r.y, r.x, r.w, txt + start, focused ? FACE_DEFAULT : FACE_TUI_PANEL, 0);
	if (focused) {
		m->cursor_y = r.y;
		m->cursor_x = r.x + MIN (MAX (cur_col - col, 0), MAX (r.w - 1, 0));
		m->cursor_on = true;
	}
}

static void paint_sf_email (TuiRect r, void *d) { setup_paint_field (r, d, SF_EMAIL, "zeyi2@nekoarch.cc", false); }
static void paint_sf_name (TuiRect r, void *d) { setup_paint_field (r, d, SF_NAME, "Display name", false); }
static void paint_sf_imap (TuiRect r, void *d) { setup_paint_field (r, d, SF_IMAP, "imap.qiye.aliyun.com:993", false); }
static void paint_sf_smtp (TuiRect r, void *d) { setup_paint_field (r, d, SF_SMTP, "smtp.qiye.aliyun.com:465", false); }
static void paint_sf_pass (TuiRect r, void *d)
{
	SetupModal *m = d;
	setup_paint_field (r, d, SF_PASSWORD,
			   m->has_existing_pw ? "(saved — leave blank to keep current password)"
					      : "Aliyun App Password (三方客户端安全密码)",
			   true);
}
static void paint_sf_cmd (TuiRect r, void *d) { setup_paint_field (r, d, SF_PASS_CMD, "Optional shell cmd (e.g. pass show mail/nekoarch)", false); }
static void paint_sf_excl (TuiRect r, void *d) { setup_paint_field (r, d, SF_EXCLUDE, "github.com (comma-separated, skipped server-side)", false); }
static void paint_sf_lim (TuiRect r, void *d) { setup_paint_field (r, d, SF_LIMIT, "80", false); }

static TuiNode *
setup_row (SetupModal *m, const char *label, enum SetupField f, TuiPaint paint)
{
	TuiRegionSpec spec;
	memset (&spec, 0, sizeof spec);
	spec.key = MAIL_MODAL_KEY (1, (int) f);
	spec.handler = setup_on_field;
	spec.data = m;
	spec.a = (long) f;
	spec.cursor = TUI_CURSOR_POINTER;

	const char *lface = (m->focus == f) ? FACE_TUI_KEY : FACE_TUI_MUTED;
	TuiNode *lbl = tui_sized (11, 1, tui_text (label, lface));
	TuiNode *box = tui_expanded (1, tui_clickable (&spec, tui_custom (-1, 1, paint, m)));
	return tui_gap (tui_row (lbl, box, NULL), 1);
}

static void
setup_modal_draw (void *data)
{
	SetupModal *m = data;
	m->cursor_on = false;

	int sw = (int) term_width ();
	int sh = (int) term_height ();
	TuiRect full = { 0, 0, sw, sh };
	tui_dim (full);
	TuiRegionSpec back;
	memset (&back, 0, sizeof back);
	back.key = MAIL_MODAL_KEY (0, 0);
	back.handler = setup_on_backdrop;
	back.data = m;
	back.opaque = true;
	tui_region (full, &back);

	int pw = MIN (MAX (sw - 8, 56), 82);
	int ph = 14 + (m->notice != NULL ? 2 : 0);
	if (ph > sh - 2) ph = sh - 2;
	TuiRect area = { (sw - pw) / 2, (sh - ph) / 2, pw, ph };

	TuiNode *col = tui_gap (
		tui_column (
			setup_row (m, "Email", SF_EMAIL, paint_sf_email),
			setup_row (m, "Name", SF_NAME, paint_sf_name),
			setup_row (m, "IMAP", SF_IMAP, paint_sf_imap),
			setup_row (m, "SMTP", SF_SMTP, paint_sf_smtp),
			setup_row (m, "Password", SF_PASSWORD, paint_sf_pass),
			setup_row (m, "Pass Cmd", SF_PASS_CMD, paint_sf_cmd),
			setup_row (m, "Exclude", SF_EXCLUDE, paint_sf_excl),
			setup_row (m, "Sync Limit", SF_LIMIT, paint_sf_lim),
			NULL),
		0);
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
	TuiPanel panel = {
		.border = TUI_BORDER_ROUNDED,
		.face = FACE_TUI_PANEL,
		.border_face = FACE_TUI_BORDER,
		.title = "Aliyun Enterprise Mail Setup",
		.badge = "0600",
		.hints = hints,
		.nhints = sizeof hints / sizeof hints[0],
		.pad_x = 1,
		.pad_y = 1,
	};
	TuiRegionSpec pspec;
	memset (&pspec, 0, sizeof pspec);
	pspec.key = MAIL_MODAL_KEY (2, 0);
	pspec.opaque = true;
	tui_render (tui_clickable (&pspec, tui_panel (&panel, col)), area);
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
		term_redisplay ();
		if (m.cursor_on) {
			term_move ((size_t) m.cursor_y, (size_t) m.cursor_x);
			term_set_cursor_visible (true);
		}
		term_refresh ();

		Keystroke k = getkeystroke (GETKEY_DEFAULT);
		if (k == KBD_NOKEY) {
			if (term_input_eof ())
				break;
			continue;
		}
		if (KBD_IS_MOUSE (k)) {
			tui_dispatch_mouse (k);
			if (m.backdrop_clicked)
				break;
			continue;
		}
		if (k == KBD_CANCEL || k == (KBD_CTRL | 'g') || k == 0x1b)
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
		if (k == KBD_LEFT || k == (KBD_CTRL | 'b')) {
			if (*pos > 0 && sb->s != NULL)
				*pos = utf8_prev_char (sb->s, sb->len, *pos);
		} else if (k == KBD_RIGHT || k == (KBD_CTRL | 'f')) {
			if (*pos < sb->len && sb->s != NULL)
				*pos = utf8_next_char (sb->s, sb->len, *pos);
		} else if (k == KBD_HOME || k == (KBD_CTRL | 'a')) {
			*pos = 0;
		} else if (k == KBD_END || k == (KBD_CTRL | 'e')) {
			*pos = sb->len;
		} else if (k == KBD_BS || k == 127 || k == (KBD_CTRL | 'h')) {
			if (*pos > 0 && sb->s != NULL) {
				size_t prev = utf8_prev_char (sb->s, sb->len, *pos);
				sb_edit_splice (sb, pos, prev, *pos, "", 0);
			}
		} else if (k == KBD_DEL || k == (KBD_CTRL | 'd')) {
			if (*pos < sb->len && sb->s != NULL) {
				size_t nxt = utf8_next_char (sb->s, sb->len, *pos);
				sb_edit_splice (sb, pos, *pos, nxt, "", 0);
			}
		} else if (k == (KBD_CTRL | 'k')) {
			sb_edit_splice (sb, pos, *pos, sb->len, "", 0);
		} else if (k == (KBD_CTRL | 'u')) {
			sb_edit_splice (sb, pos, 0, *pos, "", 0);
		} else if (k == (KBD_CTRL | 'y') || k == KBD_BRACKETED_PASTE) {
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
					sb_edit_splice (sb, pos, *pos, *pos, clean, slen);
				free (clean);
			}
			free (paste);
		} else if (k < 0x100 && k >= 0x20 && k != 0x7f) {
			char buf[4];
			size_t out_len = 0;
			if (utf8_pending_feed (&utf8, (unsigned char) k, buf, &out_len) && out_len > 0)
				sb_edit_splice (sb, pos, *pos, *pos, buf, out_len);
		}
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

static bool help_dismiss = false;

static bool
help_on_backdrop (const TuiEvent *ev, void *data)
{
	(void) data;
	if (ev->kind == TUI_PRESS) {
		help_dismiss = true;
		return true;
	}
	return false;
}

static TuiNode *
help_pair (const char *k, const char *desc)
{
	return tui_row (tui_sized (11, 1, tui_text (k, FACE_TUI_KEY)),
			tui_expanded (1, tui_text (desc, FACE_DEFAULT)), NULL);
}

static void
help_modal_draw (void *data)
{
	(void) data;
	int sw = (int) term_width ();
	int sh = (int) term_height ();
	TuiRect full = { 0, 0, sw, sh };
	tui_dim (full);
	TuiRegionSpec back;
	memset (&back, 0, sizeof back);
	back.key = MAIL_MODAL_KEY (4, 0);
	back.handler = help_on_backdrop;
	back.opaque = true;
	tui_region (full, &back);

	int pw = MIN (MAX (sw - 8, 60), 78);
	int ph = 18;
	if (ph > sh - 2) ph = sh - 2;
	TuiRect area = { (sw - pw) / 2, (sh - ph) / 2, pw, ph };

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
		help_pair ("a / H / h", "Attach / HTML / headers"),
		help_pair ("q", "Return to *Mail*"),
		help_pair ("C-c C-c", "Send draft"),
		help_pair ("C-c C-a/k", "Attach / cancel draft"),
		NULL);

	TuiNode *body = tui_gap (tui_row (tui_expanded (1, left), tui_expanded (1, right), NULL), 2);
	static const TuiHint hints[] = {
		{ "q / ESC", "Close", KBD_CANCEL },
	};
	TuiPanel panel = {
		.border = TUI_BORDER_ROUNDED,
		.face = FACE_TUI_PANEL,
		.border_face = FACE_TUI_BORDER,
		.title = "XZile Mail Shortcuts (Dired-style)",
		.hints = hints,
		.nhints = 1,
		.pad_x = 1,
		.pad_y = 0,
	};
	tui_render (tui_panel (&panel, body), area);
}

static void
mail_show_help_modal (void)
{
	help_dismiss = false;
	tui_overlay_push (help_modal_draw, NULL);
	for (;;) {
		term_redisplay ();
		term_set_cursor_visible (false);
		term_refresh ();
		Keystroke k = getkeystroke (GETKEY_DEFAULT);
		if (k == KBD_NOKEY) {
			if (term_input_eof ())
				break;
			continue;
		}
		if (KBD_IS_MOUSE (k)) {
			tui_dispatch_mouse (k);
			if (help_dismiss)
				break;
			continue;
		}
		break;
	}
	tui_overlay_pop (help_modal_draw, NULL);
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
	bp->readonly = true;
	bp->nosave = true;
	bp->noundo = true;
	bp->temporary = false;
	bp->keymap = mail_index_map;
	free (bp->mode_label);
	bp->mode_label = xstrdup ("Mail");
	mail_apply_clean_vars (bp, true, true);
	buffer_set_highlighter (bp, &mail_index_hl_mode);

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
	if (mv == NULL || mv->nilines == 0 || mv->nmsgs == 0)
		return false;
	long steps = delta < 0 ? -delta : delta;
	long dir = delta < 0 ? -1 : 1;
	size_t idx = index_line_at (mv, buffer_pt (mv->bp));
	long cur = (long) idx;
	bool moved = false;
	for (long s = 0; s < steps; s++) {
		long next = cur + dir;
		while (next >= 0 && (size_t) next < mv->nilines && mv->ilines[next].kind != IL_MSG)
			next += dir;
		if (next < 0 || (size_t) next >= mv->nilines)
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
	if (mv->nilines == 0)
		return false;
	long count = n < 0 ? -n : n;
	size_t idx = index_line_at (mv, buffer_pt (mv->bp));
	for (long i = 0; i < count; i++) {
		if (n < 0) {
			long prev = (long) idx - 1;
			while (prev >= 0 && mv->ilines[prev].kind != IL_MSG)
				prev--;
			if (prev < 0)
				break;
			idx = (size_t) prev;
		}
		if (idx < mv->nilines && mv->ilines[idx].kind == IL_MSG)
			set_index_line_mark (mv, idx, c);
		if (n > 0) {
			size_t next = idx + 1;
			while (next < mv->nilines && mv->ilines[next].kind != IL_MSG)
				next++;
			if (next >= mv->nilines)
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
	for (size_t i = 0; i < mv->nilines; i++) {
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
	for (size_t i = 0; i < mv->nilines; i++) {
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
	long *uids = NULL;
	size_t n = collect_marked_uids (mv, 'D', &uids);
	if (n == 0) {
		minibuf_write ("(No deletions requested)");
		return true;
	}
	bool ok = mail_delete_uids (mv->folder, uids, n, n == 1 ? "flagged message" : "flagged messages");
	free (uids);
	return ok;
}

static bool
F_mail_do_delete (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	long *uids = NULL;
	size_t n = collect_target_uids (mv, &uids);
	if (n == 0)
		return false;
	const char *lbl = n == 1 ? index_current_msg (mv) != NULL ? index_current_msg (mv)->subject : "message"
				 : "marked messages";
	bool ok = mail_delete_uids (mv->folder, uids, n, lbl);
	free (uids);
	return ok;
}

static bool
F_mail_do_kill_lines (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	long *uids = NULL;
	size_t n = collect_target_uids (mv, &uids);
	if (n == 0)
		return false;
	for (size_t i = 0; i < n; i++) {
		set_uid_killed (mv, uids[i]);
		set_uid_mark (mv, uids[i], ' ');
	}
	free (uids);
	mail_index_render (mv, 0);
	minibuf_write ("Killed %zu line%s (`g' restores)", n, n == 1 ? "" : "s");
	return true;
}

static bool
F_mail_copy_as_kill (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	long *uids = NULL;
	size_t n = collect_target_uids (mv, &uids);
	if (n == 0)
		return false;
	StrBuf sb;
	sb_init (&sb);
	for (size_t k = 0; k < n; k++) {
		for (size_t i = 0; i < mv->nmsgs; i++) {
			if (mv->msgs[i].uid != uids[k])
				continue;
			if (sb.len > 0)
				sb_addc (&sb, '\n');
			const char *who = mv->msgs[i].from_name[0] != '\0'
				? mv->msgs[i].from_name : mv->msgs[i].from_addr;
			sb_addf (&sb, "%s — %s", who, mv->msgs[i].subject);
			break;
		}
	}
	free (uids);
	if (sb.len > 0) {
		kill_ring_set (sb.s, sb.len);
		clipboard_changed ();
		minibuf_write ("Copied %zu message%s to kill ring", n, n == 1 ? "" : "s");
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
	size_t idx = index_line_at (mv, buffer_pt (cur_bp));
	if (mode == MO_SAME_WINDOW && idx < mv->nilines && mv->ilines[idx].kind == IL_TOOLBAR)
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
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	long *uids = NULL;
	size_t n = collect_target_uids (mv, &uids);
	if (n == 0)
		return false;
	/* If any target is unstarred, star all; otherwise unstar all. */
	bool any_unstarred = false;
	for (size_t k = 0; k < n && !any_unstarred; k++)
		for (size_t i = 0; i < mv->nmsgs; i++)
			if (mv->msgs[i].uid == uids[k] && !mv->msgs[i].flagged)
				any_unstarred = true;
	bool ok = mail_flag_uids (mv->folder, uids, n, "flagged", any_unstarred);
	free (uids);
	return ok;
}

static bool
F_mail_toggle_unread (long uniarg, Args *args)
{
	(void) uniarg; (void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	Mail *mv = cur_bp->mail;
	long *uids = NULL;
	size_t n = collect_target_uids (mv, &uids);
	if (n == 0)
		return false;
	/* If any target is unread, mark all read (\Seen); else mark all unread. */
	bool any_unread = false;
	for (size_t k = 0; k < n && !any_unread; k++)
		for (size_t i = 0; i < mv->nmsgs; i++)
			if (mv->msgs[i].uid == uids[k] && !mv->msgs[i].seen)
				any_unread = true;
	bool ok = mail_flag_uids (mv->folder, uids, n, "seen", any_unread);
	free (uids);
	return ok;
}

static bool
F_mail_reply (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	MailSummary *ms = index_current_msg (cur_bp->mail);
	if (ms == NULL)
		return false;
	const MailDetail *d = (mail_reader_view != NULL && mail_reader_view->detail != NULL &&
			       mail_reader_view->detail->uid == ms->uid) ? mail_reader_view->detail : NULL;
	return mail_reply_message (d, ms, false, false);
}

static bool
F_mail_reply_all (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	MailSummary *ms = index_current_msg (cur_bp->mail);
	if (ms == NULL)
		return false;
	const MailDetail *d = (mail_reader_view != NULL && mail_reader_view->detail != NULL &&
			       mail_reader_view->detail->uid == ms->uid) ? mail_reader_view->detail : NULL;
	return mail_reply_message (d, ms, true, false);
}

static bool
F_mail_forward (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp->mail == NULL || cur_bp->mail->kind != MB_INDEX)
		return false;
	MailSummary *ms = index_current_msg (cur_bp->mail);
	if (ms == NULL)
		return false;
	const MailDetail *d = (mail_reader_view != NULL && mail_reader_view->detail != NULL &&
			       mail_reader_view->detail->uid == ms->uid) ? mail_reader_view->detail : NULL;
	return mail_reply_message (d, ms, false, true);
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
	keymap_bind (mail_view_map, "\\TAB", "mail-view-focus-index");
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
