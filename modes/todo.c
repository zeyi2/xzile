/* TODO mode: GitHub-Issue-style tracker with TUI, voice input, and Amp/Droid links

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

/* M-x todo (C-x t) opens the *TODO* issue tracker stored in ~/.xzile.d/todos.json
   (shared with the `xzile-todo' CLI so Amp and Droid can read and update TODOs).
   Each issue has an ID, status (open / in_progress / done), title, multi-line
   body, working directory, fix/reference links (files, URLs, or text notes),
   and linked Amp / Droid (`dr') agent sessions.

   `c' (or M-x todo-new from any buffer) and `e' open a TUI dialog with full
   UTF-8 editing, mouse support, and voice dictation (C-x C-d). `a' / `A' send
   an issue to Amp (local TUI or Orb), `d' sends it to Droid (`dr'), and `r'
   or RET on a session resumes the linked session directly in a split terminal. */

#include "amp.h"
#include "../src/tui.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define TODO_BUF_NAME "*TODO*"
#define MIN_WIDTH 48
#define MAX_CMD_OUTPUT (1u << 20)
#define DR_WATCH_POLL_MS 1500
#define DR_WATCH_TIMEOUT_MS 120000
#define STORE_CHECK_MS 1000

/* Modal TUI constants. */
#define MODAL_KIND 0x54
#define MODAL_KEY(part, i) TUI_KEY (MODAL_KIND, (uintptr_t) (part) * 256 + (uintptr_t) (i))
#define KEY_SAVE (KBD_META | KBD_RET)
#define KEY_SPEECH (KBD_META | KBD_CTRL | 'd')
#define KEY_SEND_AMP (KBD_META | 'a')
#define KEY_SEND_DR (KBD_META | 'd')

enum TodoStatus {
	TODO_OPEN = 0,
	TODO_IN_PROGRESS = 1,
	TODO_BLOCKED = 2,
	TODO_POSTPONED = 3,
	TODO_DONE = 4,
	TODO_STATUS_COUNT = 5,
};
enum TodoFilter {
	FILTER_ALL = 0,
	FILTER_OPEN = 1,
	FILTER_WIP = 2,
	FILTER_DONE = 3,
	FILTER_BLOCKED = 4,
	FILTER_POSTPONED = 5,
	FILTER_COUNT = 6,
};

typedef struct {
	char *kind;		/* "file", "url", or "text" */
	char *value;
	char *label;
} TodoRef;

typedef struct {
	char *agent;		/* "amp" or "dr" */
	char *id;
	char *dir;
	long created;
} TodoSession;

typedef struct {
	long id;
	enum TodoStatus status;
	char *date;		/* "YYYY-MM-DD", or "" for unscheduled backlog */
	char *title;
	char *body;
	char *dir;
	TodoRef *refs;
	size_t nrefs;
	TodoSession *sessions;
	size_t nsessions;
	long created;
	long updated;
} TodoItem;

typedef struct {
	long next_id;
	TodoItem *items;
	size_t nitems;
	bool loaded;
	struct timespec mtime;
	off_t size;
	ino_t ino;
	int64_t last_check_ms;
} TodoStore;

/* Rendered line metadata for syntax faces, navigation, and clicks. */
enum TodoLineKind {
	TL_TEXT = 0,
	TL_DAYNAV,
	TL_FILTER,
	TL_SECTION,
	TL_ISSUE,
	TL_BODY,
	TL_DIR,
	TL_REF,
	TL_SESSION,
};

typedef struct {
	enum TodoLineKind kind;
	long todo_id;
	size_t sub_idx;		/* Ref or session index, when applicable. */
	char section_date[12];	/* For TL_SECTION: "YYYY-MM-DD", "" (backlog), or "overdue". */
	bool is_overdue;	/* For TL_SECTION / TL_ISSUE styling. */
	size_t link_start;	/* Clickable span within line (bytes). */
	size_t link_end;
	/* Clickable chip spans on TL_DAYNAV (5 chips) and TL_FILTER (FILTER_COUNT filters). */
	size_t chip_start[FILTER_COUNT];
	size_t chip_end[FILTER_COUNT];
	/* Issue badge spans on TL_ISSUE line. */
	size_t icon_start, icon_end;
	size_t id_start, id_end;
	size_t status_start, status_end;
	size_t meta_start, meta_end;
	enum TodoStatus issue_status;
} TodoLine;

struct Todo {
	Buffer *bp;
	enum TodoFilter filter;
	bool all_days;		/* false = single day agenda (default: today), true = all days timeline */
	char day[12];		/* Focused date "YYYY-MM-DD" in Day view */
	char *search;		/* Optional keyword filter, or NULL. */
	Map *expanded;		/* Keyed by decimal id string -> (void *) 1. */
	size_t width;
	TodoLine *lines;
	size_t nlines;
	size_t *starts;		/* Byte offset of each line + end. */
};

/* Background Amp thread creation job (`amp threads new` or `amp -x -ox ...`). */
typedef struct AmpJob {
	struct AmpJob *next;
	long todo_id;
	bool orb;
	char *title;
	char *dir;
	char *prompt;
	Process *proc;
	StrBuf out;
} AmpJob;

/* Background watcher for a newly spawned Droid (`dr`) session file. */
typedef struct DrWatch {
	struct DrWatch *next;
	long todo_id;
	char *dir;
	char *sessions_dir;
	StrVec before;
	Buffer *term_bp;
	int64_t started_ms;
	int64_t last_poll_ms;
} DrWatch;

static TodoStore store = { 1, NULL, 0, false, { 0, 0 }, 0, 0, 0 };
static Todo *todo_view = NULL;
static Binding *todo_map = NULL;
static AmpJob *amp_jobs = NULL;
static DrWatch *dr_watches = NULL;

static VarEntry todo_truncate = { (char *) "truncate-lines", (char *) "nil", (char *) "t", true, (char *) "" };

static void todo_render (Todo *tv, bool keep_id);
static bool todo_dispatch_amp (long todo_id, bool orb);
static bool todo_dispatch_dr (long todo_id);
static bool todo_open_modal (TodoItem *edit_item, const char *default_dir, const char *default_date);

/*--------------------------------------------------------------------------
 * Date helpers (YYYY-MM-DD local calendar)
 *--------------------------------------------------------------------------*/

static void
date_from_time (time_t t, char out[12])
{
	struct tm tm;
	localtime_r (&t, &tm);
	if (strftime (out, 12, "%Y-%m-%d", &tm) == 0)
		out[0] = '\0';
}

static void
date_today (char out[12])
{
	date_from_time (time (NULL), out);
}

static bool
date_parse_ymd (const char *s, int *y, int *m, int *d)
{
	if (s == NULL || strlen (s) != 10 || s[4] != '-' || s[7] != '-')
		return false;
	for (int i = 0; i < 10; i++)
		if (i != 4 && i != 7 && !isdigit ((unsigned char) s[i]))
			return false;
	*y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
	*m = (s[5] - '0') * 10 + (s[6] - '0');
	*d = (s[8] - '0') * 10 + (s[9] - '0');
	return *y >= 1970 && *m >= 1 && *m <= 12 && *d >= 1 && *d <= 31;
}

static void
date_shift (const char *ymd, int delta_days, char out[12])
{
	int y, m, d;
	struct tm tm;
	memset (&tm, 0, sizeof tm);
	if (date_parse_ymd (ymd, &y, &m, &d)) {
		tm.tm_year = y - 1900;
		tm.tm_mon = m - 1;
		tm.tm_mday = d + delta_days;
		tm.tm_hour = 12;
		tm.tm_isdst = -1;
		time_t t = mktime (&tm);
		date_from_time (t, out);
	} else {
		time_t now = time (NULL);
		localtime_r (&now, &tm);
		tm.tm_mday += delta_days;
		tm.tm_hour = 12;
		tm.tm_isdst = -1;
		date_from_time (mktime (&tm), out);
	}
}

static const char *
date_weekday (const char *ymd)
{
	static const char *const wdays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	int y, m, d;
	if (!date_parse_ymd (ymd, &y, &m, &d))
		return "";
	struct tm tm;
	memset (&tm, 0, sizeof tm);
	tm.tm_year = y - 1900;
	tm.tm_mon = m - 1;
	tm.tm_mday = d;
	tm.tm_hour = 12;
	tm.tm_isdst = -1;
	if (mktime (&tm) == (time_t) -1 || tm.tm_wday < 0 || tm.tm_wday > 6)
		return "";
	return wdays[tm.tm_wday];
}

/* Parse human-friendly date input into YYYY-MM-DD (or "" for backlog).
   Accepts: "", "none", "backlog", "-", "today", "tomorrow", "yesterday",
   "+Nd", "-Nd", "YYYY-MM-DD", or "MM-DD". Returns false if unrecognized. */
static bool
date_normalize (const char *raw, const char *base_ymd, char out[12])
{
	while (raw != NULL && isspace ((unsigned char) *raw))
		raw++;
	if (raw == NULL || *raw == '\0') {
		out[0] = '\0';
		return true;
	}
	char buf[32];
	size_t n = strlen (raw);
	while (n > 0 && isspace ((unsigned char) raw[n - 1]))
		n--;
	if (n == 0 || n >= sizeof buf)
		return false;
	memcpy (buf, raw, n);
	buf[n] = '\0';

	if (strcasecmp (buf, "none") == 0 || strcasecmp (buf, "backlog") == 0 || strcmp (buf, "-") == 0) {
		out[0] = '\0';
		return true;
	}
	char today[12];
	date_today (today);
	if (strcasecmp (buf, "today") == 0 || strcasecmp (buf, "t") == 0 || strcmp (buf, ".") == 0) {
		strcpy (out, today);
		return true;
	}
	if (strcasecmp (buf, "tomorrow") == 0 || strcasecmp (buf, "tmr") == 0 || strcasecmp (buf, "tom") == 0) {
		date_shift (today, 1, out);
		return true;
	}
	if (strcasecmp (buf, "yesterday") == 0 || strcasecmp (buf, "y") == 0) {
		date_shift (today, -1, out);
		return true;
	}
	if (buf[0] == '+' || buf[0] == '-') {
		size_t end = n;
		if (end > 1 && (buf[end - 1] == 'd' || buf[end - 1] == 'D'))
			end--;
		char num[24];
		if (end <= 1 || end >= sizeof num)
			return false;
		memcpy (num, buf, end);
		num[end] = '\0';
		long delta = 0;
		if (!parse_long (num, &delta) || delta < -3650 || delta > 3650)
			return false;
		const char *anchor = (base_ymd != NULL && base_ymd[0] != '\0') ? base_ymd : today;
		date_shift (anchor, (int) delta, out);
		return true;
	}
	/* MM-DD shorthand -> current year. */
	if (n == 5 && buf[2] == '-' && isdigit ((unsigned char) buf[0]) && isdigit ((unsigned char) buf[1]) &&
	    isdigit ((unsigned char) buf[3]) && isdigit ((unsigned char) buf[4])) {
		char full[12];
		snprintf (full, sizeof full, "%.4s-%.5s", today, buf);
		int y, m, d;
		if (!date_parse_ymd (full, &y, &m, &d))
			return false;
		date_shift (full, 0, out);
		return true;
	}
	int y, m, d;
	if (!date_parse_ymd (buf, &y, &m, &d))
		return false;
	date_shift (buf, 0, out);
	return true;
}

static char *
date_friendly_label (const char *ymd, const char *today)
{
	if (ymd == NULL || ymd[0] == '\0')
		return xstrdup ("Backlog (Unscheduled)");
	char tmr[12], yest[12];
	date_shift (today, 1, tmr);
	date_shift (today, -1, yest);
	const char *wd = date_weekday (ymd);
	if (strcmp (ymd, today) == 0)
		return xasprintf ("Today · %s (%s)", ymd, wd);
	if (strcmp (ymd, tmr) == 0)
		return xasprintf ("Tomorrow · %s (%s)", ymd, wd);
	if (strcmp (ymd, yest) == 0)
		return xasprintf ("Yesterday · %s (%s)", ymd, wd);
	return xasprintf ("%s (%s)", ymd, wd);
}

/*--------------------------------------------------------------------------
 * Status helpers & JSON store (~/.xzile.d/todos.json)
 *--------------------------------------------------------------------------*/

static const char *
status_str (enum TodoStatus s)
{
	switch (s) {
	case TODO_IN_PROGRESS: return "in_progress";
	case TODO_BLOCKED:     return "blocked";
	case TODO_POSTPONED:   return "postponed";
	case TODO_DONE:        return "done";
	default:               return "open";
	}
}

static const char *
status_badge (enum TodoStatus s)
{
	switch (s) {
	case TODO_IN_PROGRESS: return "wip";
	case TODO_BLOCKED:     return "blocked";
	case TODO_POSTPONED:   return "postponed";
	case TODO_DONE:        return "done";
	default:               return "open";
	}
}

static const char *
status_icon (enum TodoStatus s)
{
	bool u = tui_unicode ();
	switch (s) {
	case TODO_IN_PROGRESS: return u ? "\xe2\x97\x90" : "~"; /* ◐ */
	case TODO_BLOCKED:     return u ? "\xe2\x8a\x98" : "!"; /* ⊘ */
	case TODO_POSTPONED:   return u ? "\xc2\xbb" : "p";     /* » */
	case TODO_DONE:        return u ? "\xe2\x9c\x93" : "x"; /* ✓ */
	default:               return u ? "\xe2\x97\x8b" : "o"; /* ○ */
	}
}

static enum TodoStatus
status_parse (const char *s)
{
	if (s == NULL)
		return TODO_OPEN;
	if (strcmp (s, "in_progress") == 0 || strcmp (s, "in-progress") == 0 || strcmp (s, "wip") == 0)
		return TODO_IN_PROGRESS;
	if (strcmp (s, "blocked") == 0 || strcmp (s, "block") == 0 || strcmp (s, "blk") == 0)
		return TODO_BLOCKED;
	if (strcmp (s, "postponed") == 0 || strcmp (s, "postpone") == 0 ||
	    strcmp (s, "deferred") == 0 || strcmp (s, "defer") == 0)
		return TODO_POSTPONED;
	if (strcmp (s, "done") == 0 || strcmp (s, "closed") == 0)
		return TODO_DONE;
	return TODO_OPEN;
}

static const char *
guess_ref_kind (const char *value)
{
	if (value == NULL)
		return "text";
	if (str_has_prefix (value, "http://") || str_has_prefix (value, "https://"))
		return "url";
	if (value[0] == '/' || str_has_prefix (value, "~/") || str_has_prefix (value, "./") ||
	    str_has_prefix (value, "../"))
		return "file";
	/* Strip optional :line suffix and check if it exists as a path. */
	const char *colon = strrchr (value, ':');
	if (colon != NULL && colon > value && isdigit ((unsigned char) colon[1])) {
		char *base = xstrndup (value, (size_t) (colon - value));
		char *exp = expand_path (base);
		bool ex = exp != NULL && file_exists (exp);
		free (exp);
		free (base);
		if (ex)
			return "file";
	}
	char *exp = expand_path (value);
	bool ex = exp != NULL && file_exists (exp);
	free (exp);
	return ex ? "file" : "text";
}

static void
todo_item_free (TodoItem *it)
{
	free (it->date);
	free (it->title);
	free (it->body);
	free (it->dir);
	for (size_t i = 0; i < it->nrefs; i++) {
		free (it->refs[i].kind);
		free (it->refs[i].value);
		free (it->refs[i].label);
	}
	free (it->refs);
	for (size_t i = 0; i < it->nsessions; i++) {
		free (it->sessions[i].agent);
		free (it->sessions[i].id);
		free (it->sessions[i].dir);
	}
	free (it->sessions);
}

static void
store_clear (void)
{
	for (size_t i = 0; i < store.nitems; i++)
		todo_item_free (&store.items[i]);
	free (store.items);
	store.items = NULL;
	store.nitems = 0;
	store.next_id = 1;
}

static char *
store_path (void)
{
	char *home = get_home_dir ();
	char *d = path_join (home, "." PACKAGE ".d");
	char *p = path_join (d, "todos.json");
	free (home);
	free (d);
	return p;
}

static bool
ensure_store_dir (void)
{
	char *home = get_home_dir ();
	char *d = path_join (home, "." PACKAGE ".d");
	free (home);
	bool ok = mkdir (d, 0700) == 0 || errno == EEXIST;
	free (d);
	return ok;
}

static TodoItem *
store_find (long id)
{
	for (size_t i = 0; i < store.nitems; i++)
		if (store.items[i].id == id)
			return &store.items[i];
	return NULL;
}

static void
item_add_ref (TodoItem *it, const char *kind, const char *value, const char *label)
{
	if (value == NULL || *value == '\0')
		return;
	const char *k = (kind != NULL && *kind != '\0') ? kind : guess_ref_kind (value);
	it->refs = xrealloc (it->refs, (it->nrefs + 1) * sizeof *it->refs);
	it->refs[it->nrefs].kind = xstrdup (k);
	it->refs[it->nrefs].value = xstrdup (value);
	it->refs[it->nrefs].label = xstrdup (label != NULL ? label : "");
	it->nrefs++;
	it->updated = (long) time (NULL);
}

static bool
item_add_session (TodoItem *it, const char *agent, const char *id, const char *dir)
{
	if (agent == NULL || id == NULL || *id == '\0')
		return false;
	for (size_t i = 0; i < it->nsessions; i++)
		if (strcmp (it->sessions[i].agent, agent) == 0 && strcmp (it->sessions[i].id, id) == 0)
			return false;
	it->sessions = xrealloc (it->sessions, (it->nsessions + 1) * sizeof *it->sessions);
	it->sessions[it->nsessions].agent = xstrdup (agent);
	it->sessions[it->nsessions].id = xstrdup (id);
	it->sessions[it->nsessions].dir = xstrdup (dir != NULL ? dir : "");
	it->sessions[it->nsessions].created = (long) time (NULL);
	it->nsessions++;
	it->updated = (long) time (NULL);
	return true;
}

static void
note_store_stat (const char *path)
{
	struct stat st;
	if (stat (path, &st) == 0) {
		store.mtime = ST_MTIM (st);
		store.size = st.st_size;
		store.ino = st.st_ino;
	} else {
		store.mtime.tv_sec = 0;
		store.mtime.tv_nsec = 0;
		store.size = 0;
		store.ino = 0;
	}
	store.last_check_ms = monotonic_ms ();
}

static bool
store_changed_on_disk (void)
{
	int64_t now = monotonic_ms ();
	if (store.loaded && now - store.last_check_ms < STORE_CHECK_MS)
		return false;
	store.last_check_ms = now;
	char *path = store_path ();
	struct stat st;
	bool changed = false;
	if (stat (path, &st) == 0) {
		if (!store.loaded || st.st_ino != store.ino || st.st_size != store.size ||
		    ST_MTIM (st).tv_sec != store.mtime.tv_sec || ST_MTIM (st).tv_nsec != store.mtime.tv_nsec)
			changed = true;
	} else if (store.loaded && store.ino != 0)
		changed = true;
	free (path);
	return changed;
}

static bool
store_load (void)
{
	char *path = store_path ();
	char *raw = NULL;
	size_t len = 0;
	bool ok = read_file (path, &raw, &len);
	store_clear ();
	store.loaded = true;
	note_store_stat (path);
	free (path);

	if (!ok || raw == NULL || len == 0) {
		free (raw);
		return true;
	}

	const char *err = NULL;
	Json *root = json_parse (raw, len, &err);
	free (raw);
	if (root == NULL || root->type != JSON_OBJECT) {
		json_free (root);
		return false;
	}

	long nid = 1;
	if (json_long (json_get (root, "next_id"), &nid) && nid >= 1)
		store.next_id = nid;

	Json *items = json_get (root, "items");
	if (items != NULL && items->type == JSON_ARRAY) {
		for (size_t i = 0; i < items->n; i++) {
			Json *obj = items->items[i];
			if (obj == NULL || obj->type != JSON_OBJECT)
				continue;
			TodoItem it;
			memset (&it, 0, sizeof it);
			if (!json_long (json_get (obj, "id"), &it.id) || it.id < 1)
				it.id = store.next_id++;
			if (it.id >= store.next_id)
				store.next_id = it.id + 1;
			it.status = status_parse (json_string (json_get (obj, "status")));
			const char *t = json_string (json_get (obj, "title"));
			const char *b = json_string (json_get (obj, "body"));
			const char *d = json_string (json_get (obj, "dir"));
			it.title = xstrdup (t != NULL ? t : "(untitled)");
			it.body = xstrdup (b != NULL ? b : "");
			it.dir = xstrdup (d != NULL ? d : "");
			json_long (json_get (obj, "created"), &it.created);
			json_long (json_get (obj, "updated"), &it.updated);
			Json *dj = json_get (obj, "date");
			if (dj != NULL && dj->type == JSON_STRING)
				it.date = xstrdup (dj->str);
			else if (it.created > 0) {
				char dbuf[12];
				date_from_time ((time_t) it.created, dbuf);
				it.date = xstrdup (dbuf);
			} else
				it.date = xstrdup ("");

			Json *refs = json_get (obj, "refs");
			if (refs != NULL && refs->type == JSON_ARRAY) {
				for (size_t j = 0; j < refs->n; j++) {
					Json *ro = refs->items[j];
					if (ro == NULL || ro->type != JSON_OBJECT)
						continue;
					const char *rv = json_string (json_get (ro, "value"));
					if (rv == NULL || *rv == '\0')
						continue;
					const char *rk = json_string (json_get (ro, "kind"));
					const char *rl = json_string (json_get (ro, "label"));
					it.refs = xrealloc (it.refs, (it.nrefs + 1) * sizeof *it.refs);
					it.refs[it.nrefs].kind = xstrdup (rk != NULL ? rk : guess_ref_kind (rv));
					it.refs[it.nrefs].value = xstrdup (rv);
					it.refs[it.nrefs].label = xstrdup (rl != NULL ? rl : "");
					it.nrefs++;
				}
			}

			Json *sess = json_get (obj, "sessions");
			if (sess != NULL && sess->type == JSON_ARRAY) {
				for (size_t j = 0; j < sess->n; j++) {
					Json *so = sess->items[j];
					if (so == NULL || so->type != JSON_OBJECT)
						continue;
					const char *sa = json_string (json_get (so, "agent"));
					const char *si = json_string (json_get (so, "id"));
					const char *sd = json_string (json_get (so, "dir"));
					if (sa == NULL || si == NULL || *si == '\0')
						continue;
					long sc = 0;
					json_long (json_get (so, "created"), &sc);
					it.sessions = xrealloc (it.sessions, (it.nsessions + 1) * sizeof *it.sessions);
					it.sessions[it.nsessions].agent = xstrdup (sa);
					it.sessions[it.nsessions].id = xstrdup (si);
					it.sessions[it.nsessions].dir = xstrdup (sd != NULL ? sd : "");
					it.sessions[it.nsessions].created = sc;
					it.nsessions++;
				}
			}

			store.items = xrealloc (store.items, (store.nitems + 1) * sizeof *store.items);
			store.items[store.nitems++] = it;
		}
	}

	json_free (root);
	return true;
}

static bool
write_all_fd (int fd, const char *s, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = write (fd, s + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		off += (size_t) n;
	}
	return true;
}

static void
sb_add_json_str (StrBuf *sb, const char *s)
{
	const char *p = s != NULL ? s : "";
	json_add_string (sb, p, strlen (p));
}

static bool
store_save (void)
{
	if (!ensure_store_dir ())
		return false;

	StrBuf sb;
	sb_init (&sb);
	sb_addf (&sb, "{\n  \"version\": 1,\n  \"next_id\": %ld,\n  \"items\": [\n", store.next_id);
	for (size_t i = 0; i < store.nitems; i++) {
		const TodoItem *it = &store.items[i];
		sb_add (&sb, "    {\n");
		sb_addf (&sb, "      \"id\": %ld,\n", it->id);
		sb_add (&sb, "      \"status\": ");
		sb_add_json_str (&sb, status_str (it->status));
		sb_add (&sb, ",\n      \"date\": ");
		sb_add_json_str (&sb, it->date);
		sb_add (&sb, ",\n      \"title\": ");
		sb_add_json_str (&sb, it->title);
		sb_add (&sb, ",\n      \"body\": ");
		sb_add_json_str (&sb, it->body);
		sb_add (&sb, ",\n      \"dir\": ");
		sb_add_json_str (&sb, it->dir);
		sb_add (&sb, ",\n      \"refs\": [");
		for (size_t j = 0; j < it->nrefs; j++) {
			sb_add (&sb, j == 0 ? "\n        {" : ",\n        {");
			sb_add (&sb, "\"kind\": ");
			sb_add_json_str (&sb, it->refs[j].kind);
			sb_add (&sb, ", \"value\": ");
			sb_add_json_str (&sb, it->refs[j].value);
			sb_add (&sb, ", \"label\": ");
			sb_add_json_str (&sb, it->refs[j].label);
			sb_addc (&sb, '}');
		}
		sb_add (&sb, it->nrefs > 0 ? "\n      ],\n" : "],\n");
		sb_add (&sb, "      \"sessions\": [");
		for (size_t j = 0; j < it->nsessions; j++) {
			sb_add (&sb, j == 0 ? "\n        {" : ",\n        {");
			sb_add (&sb, "\"agent\": ");
			sb_add_json_str (&sb, it->sessions[j].agent);
			sb_add (&sb, ", \"id\": ");
			sb_add_json_str (&sb, it->sessions[j].id);
			sb_add (&sb, ", \"dir\": ");
			sb_add_json_str (&sb, it->sessions[j].dir);
			sb_addf (&sb, ", \"created\": %ld}", it->sessions[j].created);
		}
		sb_add (&sb, it->nsessions > 0 ? "\n      ],\n" : "],\n");
		sb_addf (&sb, "      \"created\": %ld,\n      \"updated\": %ld\n    }%s\n",
			 it->created, it->updated, i + 1 < store.nitems ? "," : "");
	}
	sb_add (&sb, "  ]\n}\n");

	char *path = store_path ();
	char *tmp = xstrcat3 (path, ".tmp", "");
	int fd = open (tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	bool ok = false;
	if (fd >= 0) {
		ok = write_all_fd (fd, sb.s, sb.len);
		if (close (fd) != 0)
			ok = false;
		if (ok) {
			if (rename (tmp, path) != 0) {
				unlink (tmp);
				ok = false;
			}
		} else
			unlink (tmp);
	}
	if (ok)
		note_store_stat (path);
	free (tmp);
	free (path);
	sb_free (&sb);
	return ok;
}

static TodoItem *
store_create (const char *title, const char *body, enum TodoStatus status,
	      const char *date, const char *dir, const char *initial_ref)
{
	if (!store.loaded)
		store_load ();
	TodoItem it;
	memset (&it, 0, sizeof it);
	it.id = store.next_id++;
	it.status = status;
	if (date != NULL)
		it.date = xstrdup (date);
	else {
		char today[12];
		date_today (today);
		it.date = xstrdup (today);
	}
	it.title = xstrdup (title != NULL && *title != '\0' ? title : "(untitled)");
	it.body = xstrdup (body != NULL ? body : "");
	it.dir = xstrdup (dir != NULL ? dir : "");
	it.created = (long) time (NULL);
	it.updated = it.created;
	if (initial_ref != NULL && *initial_ref != '\0')
		item_add_ref (&it, NULL, initial_ref, "");
	/* Insert newest at the front so new issues appear at the top. */
	store.items = xrealloc (store.items, (store.nitems + 1) * sizeof *store.items);
	memmove (store.items + 1, store.items, store.nitems * sizeof *store.items);
	store.items[0] = it;
	store.nitems++;
	store_save ();
	return &store.items[0];
}

static bool
store_delete (long id)
{
	for (size_t i = 0; i < store.nitems; i++)
		if (store.items[i].id == id) {
			todo_item_free (&store.items[i]);
			memmove (store.items + i, store.items + i + 1,
				 (store.nitems - i - 1) * sizeof *store.items);
			store.nitems--;
			store_save ();
			return true;
		}
	return false;
}

/*--------------------------------------------------------------------------
 * Droid (`dr') session directory encoding & auto-link watcher
 *--------------------------------------------------------------------------*/

/* Matches dr's encodeCwd(): realpath(dir) with '/' replaced by '-'. */
static char *
dr_sessions_dir_for (const char *dir)
{
	char resolved[PATH_MAX];
	const char *base = dir;
	if (dir != NULL && realpath (dir, resolved) != NULL)
		base = resolved;
	if (base == NULL || *base == '\0')
		return NULL;
	char *enc = xstrdup (base);
	for (char *p = enc; *p != '\0'; p++)
		if (*p == '/')
			*p = '-';
	char *home = get_home_dir ();
	char *f1 = path_join (home, ".factory");
	char *f2 = path_join (f1, "sessions");
	char *out = path_join (f2, enc);
	free (home);
	free (f1);
	free (f2);
	free (enc);
	return out;
}

static void
snapshot_jsonl_dir (const char *dir, StrVec *out)
{
	if (dir == NULL)
		return;
	DIR *dp = opendir (dir);
	if (dp == NULL)
		return;
	struct dirent *de;
	while ((de = readdir (dp)) != NULL)
		if (str_has_suffix (de->d_name, ".jsonl"))
			sv_add_sorted (out, de->d_name);
	closedir (dp);
}

static void
dr_watch_free (DrWatch *w)
{
	free (w->dir);
	free (w->sessions_dir);
	sv_clear (&w->before);
	free (w->before.v);
	free (w);
}

static void
todo_poll_dr_watches (void)
{
	if (dr_watches == NULL)
		return;
	int64_t now = monotonic_ms ();
	DrWatch **pp = &dr_watches;
	bool changed = false;
	while (*pp != NULL) {
		DrWatch *w = *pp;
		if (now - w->started_ms > DR_WATCH_TIMEOUT_MS) {
			*pp = w->next;
			dr_watch_free (w);
			continue;
		}
		if (now - w->last_poll_ms < DR_WATCH_POLL_MS) {
			pp = &w->next;
			continue;
		}
		w->last_poll_ms = now;

		char *found_id = NULL;
		DIR *dp = w->sessions_dir != NULL ? opendir (w->sessions_dir) : NULL;
		if (dp != NULL) {
			struct dirent *de;
			while ((de = readdir (dp)) != NULL) {
				if (!str_has_suffix (de->d_name, ".jsonl"))
					continue;
				if (!sv_contains (&w->before, de->d_name)) {
					size_t nlen = strlen (de->d_name);
					if (nlen > 6)
						found_id = xstrndup (de->d_name, nlen - 6);
					break;
				}
			}
			closedir (dp);
		}

		if (found_id != NULL) {
			if (store_changed_on_disk ())
				store_load ();
			TodoItem *it = store_find (w->todo_id);
			if (it != NULL) {
				item_add_session (it, "dr", found_id, w->dir);
				store_save ();
				if (w->term_bp != NULL && buffer_is_live (w->term_bp)) {
					free (w->term_bp->dr_session);
					w->term_bp->dr_session = xstrdup (found_id);
				}
				minibuf_write ("Linked Droid session %.8s to TODO #%ld", found_id, w->todo_id);
				changed = true;
			}
			free (found_id);
			*pp = w->next;
			dr_watch_free (w);
		} else
			pp = &w->next;
	}
	if (changed && todo_view != NULL && buffer_is_live (todo_view->bp))
		todo_render (todo_view, true);
}

/*--------------------------------------------------------------------------
 * Prompt formatting & Agent launching (Amp and Droid `dr')
 *--------------------------------------------------------------------------*/

static char *
format_todo_prompt (const TodoItem *it)
{
	StrBuf sb;
	sb_init (&sb);
	sb_addf (&sb, "Please work on TODO #%ld: %s\n", it->id, it->title);
	if (it->date != NULL && it->date[0] != '\0')
		sb_addf (&sb, "Scheduled date: %s\n", it->date);
	if (it->body != NULL && it->body[0] != '\0') {
		sb_add (&sb, "\nDetails:\n");
		sb_add (&sb, it->body);
		if (it->body[strlen (it->body) - 1] != '\n')
			sb_addc (&sb, '\n');
	}
	if (it->nrefs > 0) {
		sb_add (&sb, "\nReferences / Fix links:\n");
		for (size_t i = 0; i < it->nrefs; i++) {
			sb_addf (&sb, "- [%s] %s", it->refs[i].kind, it->refs[i].value);
			if (it->refs[i].label[0] != '\0')
				sb_addf (&sb, " (%s)", it->refs[i].label);
			sb_addc (&sb, '\n');
		}
	}
	sb_addf (&sb,
		 "\n(You can update this TODO from the shell via:\n"
		 "  xzile-todo ref %ld <file-or-url-or-note>\n"
		 "  xzile-todo status %ld done)\n",
		 it->id, it->id);
	return sb_take (&sb);
}

static const char *
effective_dir (const TodoItem *it)
{
	if (it != NULL && it->dir != NULL && it->dir[0] != '\0' && file_is_dir (it->dir))
		return it->dir;
	if (cur_bp != NULL && cur_bp->dir != NULL && file_is_dir (cur_bp->dir))
		return cur_bp->dir;
	return NULL;
}

static Buffer *
find_dr_terminal (const char *session_id)
{
	if (session_id == NULL || *session_id == '\0')
		return NULL;
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp->dr_session != NULL && strcmp (bp->dr_session, session_id) == 0 &&
		    shell_process_alive (bp))
			return bp;
	return NULL;
}

static bool
open_dr_session (long todo_id, const char *session_id, const char *dir)
{
	Buffer *existing = find_dr_terminal (session_id);
	Window *from = cur_wp;
	Window *wp = window_for_link (from, existing);
	if (wp != cur_wp)
		window_set_current (wp);
	if (existing != NULL) {
		buffer_switch_to (existing, true);
		return true;
	}
	char *dr = process_find_program ("dr");
	if (dr == NULL) {
		minibuf_error ("`dr' not found on PATH");
		if (cur_wp != from)
			window_set_current (from);
		return false;
	}
	char *bname = xasprintf ("*dr #%ld %.8s*", todo_id, session_id);
	const char *argv[] = { dr, "-r", session_id, NULL };
	const char *rundir = (dir != NULL && *dir != '\0' && file_is_dir (dir)) ? dir : NULL;
	Buffer *bp = terminal_start (NULL, bname, argv, "dr", rundir);
	free (bname);
	free (dr);
	if (bp == NULL) {
		if (cur_wp != from)
			window_set_current (from);
		return false;
	}
	free (bp->dr_session);
	bp->dr_session = xstrdup (session_id);
	return true;
}

static bool
open_amp_session (long todo_id, const char *thread_id, const char *title, const char *dir)
{
	/* Check if already open via amp_open_thread, otherwise start in item dir. */
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp->amp_thread != NULL && strcmp (bp->amp_thread, thread_id) == 0 &&
		    shell_process_alive (bp))
			return amp_open_thread (thread_id, title, true);

	if (dir == NULL || *dir == '\0' || !file_is_dir (dir))
		return amp_open_thread (thread_id, title, true);

	char *amp = amp_find (true);
	if (amp == NULL)
		return false;
	Window *from = cur_wp;
	Window *wp = window_for_link (from, NULL);
	if (wp != cur_wp)
		window_set_current (wp);
	char *bname = xasprintf ("*amp #%ld %s*", todo_id, title != NULL ? title : thread_id);
	const char *argv[] = { amp, "threads", "continue", thread_id, NULL };
	Buffer *bp = terminal_start (NULL, bname, argv, "amp", dir);
	free (bname);
	free (amp);
	if (bp == NULL) {
		if (cur_wp != from)
			window_set_current (from);
		return false;
	}
	free (bp->amp_thread);
	bp->amp_thread = xstrdup (thread_id);
	amp_sessions_changed ();
	return true;
}

static void
amp_job_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	AmpJob *j = owner;
	if (j->out.len < MAX_CMD_OUTPUT)
		sb_addn (&j->out, data, MIN (len, MAX_CMD_OUTPUT - j->out.len));
}

static void
amp_job_unlink_free (AmpJob *j)
{
	for (AmpJob **pp = &amp_jobs; *pp != NULL; pp = &(*pp)->next)
		if (*pp == j) {
			*pp = j->next;
			break;
		}
	process_free (j->proc);
	sb_free (&j->out);
	free (j->title);
	free (j->dir);
	free (j->prompt);
	free (j);
}

static void
amp_job_exit (Process *p, int status, void *owner)
{
	(void) p;
	AmpJob *j = owner;
	char *tid = amp_thread_in_output (j->out.s != NULL ? j->out.s : "", j->out.len);
	if (status != 0 || tid == NULL) {
		char *why = amp_first_line (j->out.s != NULL ? j->out.s : "", j->out.len);
		if (why == NULL)
			why = amp_describe_exit (status);
		minibuf_error ("Amp failed for TODO #%ld: %s", j->todo_id, why);
		free (why);
		free (tid);
		amp_job_unlink_free (j);
		return;
	}

	if (store_changed_on_disk ())
		store_load ();
	TodoItem *it = store_find (j->todo_id);
	if (it != NULL) {
		item_add_session (it, "amp", tid, j->dir);
		if (it->status == TODO_OPEN)
			it->status = TODO_IN_PROGRESS;
		store_save ();
	}
	if (todo_view != NULL && buffer_is_live (todo_view->bp))
		todo_render (todo_view, true);

	if (j->orb) {
		amp_open_thread (tid, j->title, true);
		amp_tasks_relist ();
		minibuf_write ("Started Amp Orb %s for TODO #%ld", tid, j->todo_id);
	} else {
		/* Rename thread asynchronously, copy prompt to clipboard, and open TUI. */
		char *amp = amp_find (false);
		if (amp != NULL) {
			char *tname = xasprintf ("#%ld: %s", j->todo_id, j->title);
			const char *rargv[] = { amp, "threads", "rename", tid, tname, NULL };
			Process *rp = process_start (rargv, NULL, j->dir, false, 0, 0, NULL, NULL, NULL, NULL);
			if (rp != NULL)
				process_set_background (rp);
			free (tname);
			free (amp);
		}
		kill_ring_set (j->prompt, strlen (j->prompt));
		clipboard_changed ();
		open_amp_session (j->todo_id, tid, j->title, j->dir);
		amp_tasks_relist ();
		minibuf_write ("Linked Amp %s to TODO #%ld — prompt copied to clipboard (paste to send)",
			       tid, j->todo_id);
	}

	free (tid);
	amp_job_unlink_free (j);
}

static bool
todo_dispatch_amp (long todo_id, bool orb)
{
	TodoItem *it = store_find (todo_id);
	if (it == NULL)
		return false;
	char *amp = amp_find (true);
	if (amp == NULL)
		return false;

	const char *dir = effective_dir (it);
	char *prompt = format_todo_prompt (it);
	AmpJob *j = xzalloc (sizeof *j);
	j->todo_id = it->id;
	j->orb = orb;
	j->title = xstrdup (it->title);
	j->dir = xstrdup (dir != NULL ? dir : "");
	j->prompt = prompt;
	sb_init (&j->out);

	Process *proc = NULL;
	if (orb) {
		char *tname = xasprintf ("#%ld: %s", it->id, it->title);
		const char *argv[] = {
			amp, "-x", "-ox", "--no-archive-after-execute",
			"--title", tname, prompt, NULL
		};
		proc = process_start (argv, NULL, dir, false, 0, 0, NULL, amp_job_output, amp_job_exit, j);
		free (tname);
	} else {
		const char *argv[] = { amp, "threads", "new", NULL };
		proc = process_start (argv, NULL, dir, false, 0, 0, NULL, amp_job_output, amp_job_exit, j);
	}
	free (amp);

	if (proc == NULL) {
		sb_free (&j->out);
		free (j->title);
		free (j->dir);
		free (j->prompt);
		free (j);
		minibuf_error ("Failed to run amp");
		return false;
	}
	j->proc = proc;
	j->next = amp_jobs;
	amp_jobs = j;
	minibuf_write ("Starting Amp%s thread for TODO #%ld...", orb ? " Orb" : "", it->id);
	return true;
}

static bool
todo_dispatch_dr (long todo_id)
{
	TodoItem *it = store_find (todo_id);
	if (it == NULL)
		return false;
	char *dr = process_find_program ("dr");
	if (dr == NULL) {
		minibuf_error ("`dr' not found on PATH");
		return false;
	}

	const char *dir = effective_dir (it);
	char *cwd_owned = dir != NULL ? xstrdup (dir) : get_current_dir ();
	char *sdir = dr_sessions_dir_for (cwd_owned);
	StrVec before = { NULL, 0, 0 };
	snapshot_jsonl_dir (sdir, &before);

	char *prompt = format_todo_prompt (it);
	char *bname = xasprintf ("*dr #%ld %s*", it->id, it->title);

	Window *from = cur_wp;
	Window *wp = window_for_link (from, NULL);
	if (wp != cur_wp)
		window_set_current (wp);

	const char *argv[] = { dr, prompt, NULL };
	Buffer *bp = terminal_start (NULL, bname, argv, "dr", cwd_owned);
	free (bname);
	free (prompt);
	free (dr);

	if (bp == NULL) {
		if (cur_wp != from)
			window_set_current (from);
		sv_clear (&before);
		free (before.v);
		free (sdir);
		free (cwd_owned);
		return false;
	}

	if (it->status == TODO_OPEN) {
		it->status = TODO_IN_PROGRESS;
		it->updated = (long) time (NULL);
		store_save ();
		if (todo_view != NULL && buffer_is_live (todo_view->bp))
			todo_render (todo_view, true);
	}

	DrWatch *w = xzalloc (sizeof *w);
	w->todo_id = todo_id;
	w->dir = cwd_owned;
	w->sessions_dir = sdir;
	w->before = before;
	w->term_bp = bp;
	w->started_ms = monotonic_ms ();
	w->last_poll_ms = w->started_ms;
	w->next = dr_watches;
	dr_watches = w;

	minibuf_write ("Sent TODO #%ld to Droid (dr) — tracking session automatically", todo_id);
	return true;
}

/*--------------------------------------------------------------------------
 * Reference opening (file[:line], URL, directory, text)
 *--------------------------------------------------------------------------*/

static bool
open_ref (const TodoRef *ref, const char *base_dir)
{
	if (ref == NULL || ref->value == NULL)
		return false;
	if (strcmp (ref->kind, "url") == 0) {
		const char *opener = process_find_program ("xdg-open");
		if (opener == NULL)
			opener = process_find_program ("open");
		if (opener == NULL) {
			kill_ring_set (ref->value, strlen (ref->value));
			clipboard_changed ();
			minibuf_write ("Copied URL: %s", ref->value);
			return true;
		}
		const char *argv[] = { opener, ref->value, NULL };
		Process *p = process_start (argv, NULL, NULL, false, 0, 0, NULL, NULL, NULL, NULL);
		if (p != NULL)
			process_set_background (p);
		free ((char *) opener);
		minibuf_write ("Opening %s", ref->value);
		return true;
	}
	if (strcmp (ref->kind, "file") == 0) {
		long line = 0;
		char *path = xstrdup (ref->value);
		char *colon = strrchr (path, ':');
		if (colon != NULL && colon > path && isdigit ((unsigned char) colon[1])) {
			long n = 0;
			if (parse_long (colon + 1, &n) && n > 0) {
				line = n;
				*colon = '\0';
			}
		}
		char *full = NULL;
		if (path[0] == '/' || path[0] == '~')
			full = expand_path (path);
		else if (base_dir != NULL && *base_dir != '\0')
			full = path_join (base_dir, path);
		else
			full = expand_path (path);
		free (path);
		if (full == NULL)
			return false;
		Window *wp = window_for_link (cur_wp, NULL);
		if (wp != cur_wp)
			window_set_current (wp);
		bool ok = find_file (full);
		if (ok && line > 0 && cur_bp->dired == NULL)
			funcall_n ("goto-line", line);
		free (full);
		return ok;
	}
	kill_ring_set (ref->value, strlen (ref->value));
	clipboard_changed ();
	minibuf_write ("Copied note: %s", ref->value);
	return true;
}

/*--------------------------------------------------------------------------
 * *TODO* buffer rendering, faces, and mouse links
 *--------------------------------------------------------------------------*/

static bool
is_expanded (Todo *tv, long id)
{
	char key[32];
	snprintf (key, sizeof key, "%ld", id);
	return tv->expanded != NULL && map_get (tv->expanded, key) != NULL;
}

static void
set_expanded (Todo *tv, long id, bool on)
{
	if (tv->expanded == NULL)
		tv->expanded = map_new ();
	char key[32];
	snprintf (key, sizeof key, "%ld", id);
	if (on)
		map_set (tv->expanded, key, (void *) 1);
	else
		map_remove (tv->expanded, key);
}

static bool
matches_search_ci (const char *hay, const char *needle)
{
	if (needle == NULL || *needle == '\0')
		return true;
	if (hay == NULL || *hay == '\0')
		return false;
	size_t nlen = strlen (needle);
	for (const char *p = hay; *p != '\0'; p++)
		if (strncasecmp (p, needle, nlen) == 0)
			return true;
	return false;
}

static bool
item_matches_view (const Todo *tv, const TodoItem *it)
{
	if (tv->filter == FILTER_ALL) {
		if (it->status == TODO_POSTPONED)
			return false;
	} else if (tv->filter == FILTER_OPEN && it->status != TODO_OPEN)
		return false;
	else if (tv->filter == FILTER_WIP && it->status != TODO_IN_PROGRESS)
		return false;
	else if (tv->filter == FILTER_DONE && it->status != TODO_DONE)
		return false;
	else if (tv->filter == FILTER_BLOCKED && it->status != TODO_BLOCKED)
		return false;
	else if (tv->filter == FILTER_POSTPONED && it->status != TODO_POSTPONED)
		return false;
	if (tv->search != NULL && tv->search[0] != '\0') {
		if (matches_search_ci (it->title, tv->search) ||
		    matches_search_ci (it->body, tv->search) ||
		    matches_search_ci (it->dir, tv->search))
			return true;
		for (size_t i = 0; i < it->nrefs; i++)
			if (matches_search_ci (it->refs[i].value, tv->search) ||
			    matches_search_ci (it->refs[i].label, tv->search))
				return true;
		for (size_t i = 0; i < it->nsessions; i++)
			if (matches_search_ci (it->sessions[i].id, tv->search))
				return true;
		return false;
	}
	return true;
}

static void
push_line (Todo *tv, StrBuf *sb, const char *text, const TodoLine *meta)
{
	tv->lines = xrealloc (tv->lines, (tv->nlines + 1) * sizeof *tv->lines);
	tv->starts = xrealloc (tv->starts, (tv->nlines + 2) * sizeof *tv->starts);
	tv->starts[tv->nlines] = sb->len;
	tv->lines[tv->nlines] = *meta;
	sb_add (sb, text);
	sb_addc (sb, '\n');
	tv->nlines++;
	tv->starts[tv->nlines] = sb->len;
}

static size_t
line_index_at (const Todo *tv, size_t offset)
{
	if (tv->nlines == 0)
		return 0;
	size_t lo = 0, hi = tv->nlines;
	while (lo + 1 < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (tv->starts[mid] <= offset)
			lo = mid;
		else
			hi = mid;
	}
	return lo;
}

static long
current_todo_id (const Todo *tv)
{
	if (tv == NULL || tv->nlines == 0)
		return 0;
	size_t idx = line_index_at (tv, buffer_pt (tv->bp));
	return tv->lines[idx].todo_id;
}

static void
render_section_header (Todo *tv, StrBuf *sb, const char *title, const char *section_date,
		       bool overdue, size_t width)
{
	TodoLine m;
	memset (&m, 0, sizeof m);
	m.kind = TL_SECTION;
	m.is_overdue = overdue;
	snprintf (m.section_date, sizeof m.section_date, "%s", section_date != NULL ? section_date : "");

	StrBuf lb;
	sb_init (&lb);
	const char *rule = tui_unicode () ? "\xe2\x94\x80" : "-";
	sb_add (&lb, " ");
	sb_add (&lb, rule);
	sb_add (&lb, rule);
	sb_add (&lb, " ");
	m.link_start = lb.len;
	sb_add (&lb, title);
	m.link_end = lb.len;
	sb_add (&lb, " ");
	int used = tui_width (lb.s, lb.len);
	int target = (int) (width > 2 ? width - 1 : 40);
	while (used < target) {
		sb_add (&lb, rule);
		used++;
	}
	push_line (tv, sb, lb.s, &m);
	sb_free (&lb);
}

static void
render_issue_entry (Todo *tv, StrBuf *sb, const TodoItem *it, size_t width,
		    bool show_date_tag, bool overdue, long prev_id, size_t *target_line)
{
	bool exp = is_expanded (tv, it->id);
	if (it->id == prev_id && *target_line == 0)
		*target_line = tv->nlines;

	/* Issue header row */
	{
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_ISSUE;
		m.todo_id = it->id;
		m.issue_status = it->status;
		m.is_overdue = overdue;

		StrBuf lb;
		sb_init (&lb);
		sb_add (&lb, exp ? (tui_unicode () ? " \xe2\x96\xbe " : " v ")
				 : (tui_unicode () ? " \xe2\x96\xb8 " : " > "));
		m.icon_start = lb.len;
		sb_add (&lb, status_icon (it->status));
		m.icon_end = lb.len;
		sb_addc (&lb, ' ');
		m.id_start = lb.len;
		sb_addf (&lb, "#%-3ld", it->id);
		m.id_end = lb.len;
		sb_addc (&lb, ' ');
		m.status_start = lb.len;
		if (show_date_tag && it->date != NULL && strlen (it->date) == 10)
			sb_addf (&lb, "[%s %s]", it->date + 5, status_badge (it->status));
		else
			sb_addf (&lb, "[%-4s]", status_badge (it->status));
		m.status_end = lb.len;
		sb_add (&lb, "  ");
		m.link_start = lb.len;
		sb_add (&lb, it->title);
		m.link_end = lb.len;

		if (it->nrefs > 0 || it->nsessions > 0) {
			sb_add (&lb, "   ");
			m.meta_start = lb.len;
			sb_addc (&lb, '(');
			bool need_sep = false;
			if (it->nrefs > 0) {
				sb_addf (&lb, "%zu %s", it->nrefs, it->nrefs == 1 ? "ref" : "refs");
				need_sep = true;
			}
			for (size_t s = 0; s < it->nsessions; s++) {
				if (need_sep)
					sb_add (&lb, " · ");
				sb_addf (&lb, "%s:%.8s", it->sessions[s].agent, it->sessions[s].id);
				need_sep = true;
			}
			sb_addc (&lb, ')');
			m.meta_end = lb.len;
		}
		push_line (tv, sb, lb.s, &m);
		sb_free (&lb);
	}

	if (!exp)
		return;

	/* Expanded GitHub-issue detail card */
	if (it->body != NULL && it->body[0] != '\0') {
		int body_w = (int) (width > 12 ? width - 10 : 40);
		AmpMsgLine *wlines = NULL;
		size_t nw = amp_wrap_message (it->body, strlen (it->body), 0, body_w, &wlines, NULL, NULL);
		for (size_t k = 0; k < nw; k++) {
			TodoLine m;
			memset (&m, 0, sizeof m);
			m.kind = TL_BODY;
			m.todo_id = it->id;
			StrBuf lb;
			sb_init (&lb);
			sb_add (&lb, "      ");
			sb_addn (&lb, it->body + wlines[k].start, wlines[k].end - wlines[k].start);
			push_line (tv, sb, lb.s, &m);
			sb_free (&lb);
		}
		free (wlines);
	}

	if (it->dir != NULL && it->dir[0] != '\0') {
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_DIR;
		m.todo_id = it->id;
		char *short_dir = compact_path (it->dir);
		StrBuf lb;
		sb_init (&lb);
		sb_add (&lb, "      dir:  ");
		m.link_start = lb.len;
		sb_add (&lb, short_dir != NULL ? short_dir : it->dir);
		m.link_end = lb.len;
		push_line (tv, sb, lb.s, &m);
		sb_free (&lb);
		free (short_dir);
	}

	for (size_t r = 0; r < it->nrefs; r++) {
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_REF;
		m.todo_id = it->id;
		m.sub_idx = r;
		StrBuf lb;
		sb_init (&lb);
		sb_addf (&lb, "      fix:  [%s] ", it->refs[r].kind);
		m.link_start = lb.len;
		if (it->refs[r].label[0] != '\0')
			sb_addf (&lb, "%s — %s", it->refs[r].label, it->refs[r].value);
		else
			sb_add (&lb, it->refs[r].value);
		m.link_end = lb.len;
		push_line (tv, sb, lb.s, &m);
		sb_free (&lb);
	}

	for (size_t s = 0; s < it->nsessions; s++) {
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_SESSION;
		m.todo_id = it->id;
		m.sub_idx = s;
		StrBuf lb;
		sb_init (&lb);
		sb_addf (&lb, "      run:  [%s] ", it->sessions[s].agent);
		m.link_start = lb.len;
		sb_add (&lb, it->sessions[s].id);
		m.link_end = lb.len;
		if (it->sessions[s].dir[0] != '\0') {
			char *sd = compact_path (it->sessions[s].dir);
			sb_addf (&lb, "  (%s)", sd != NULL ? sd : it->sessions[s].dir);
			free (sd);
		}
		push_line (tv, sb, lb.s, &m);
		sb_free (&lb);
	}

	/* Blank spacer line after expanded card */
	{
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_TEXT;
		m.todo_id = it->id;
		push_line (tv, sb, "", &m);
	}
}

static int
cmp_date_desc (const void *a, const void *b)
{
	const char *sa = *(const char *const *) a;
	const char *sb = *(const char *const *) b;
	/* Empty string (Backlog) goes last. */
	if (sa[0] == '\0' && sb[0] == '\0') return 0;
	if (sa[0] == '\0') return 1;
	if (sb[0] == '\0') return -1;
	return strcmp (sb, sa);
}

static void
todo_render (Todo *tv, bool keep_id)
{
	if (tv == NULL || !buffer_is_live (tv->bp))
		return;

	long prev_id = keep_id ? current_todo_id (tv) : 0;
	size_t prev_line = keep_id ? line_index_at (tv, buffer_pt (tv->bp)) : 0;

	Window *wp = window_showing (tv->bp);
	size_t width = wp != NULL && wp->ewidth >= MIN_WIDTH ? wp->ewidth : 80;
	tv->width = width;

	char today[12];
	date_today (today);
	if (tv->day[0] == '\0')
		strcpy (tv->day, today);

	free (tv->lines);
	free (tv->starts);
	tv->lines = NULL;
	tv->starts = NULL;
	tv->nlines = 0;

	StrBuf sb;
	sb_init (&sb);

	/* Line 0: Day Navigator Bar */
	{
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_DAYNAV;
		StrBuf lb;
		sb_init (&lb);
		sb_add (&lb, " ");
		m.chip_start[0] = lb.len;
		sb_add (&lb, tui_unicode () ? "[\xe2\x97\x80 Prev]" : "[< Prev]");
		m.chip_end[0] = lb.len;
		sb_add (&lb, "  ");
		m.chip_start[1] = lb.len;
		char *dlabel = tv->filter == FILTER_POSTPONED ? xstrdup ("Postponed")
			: tv->all_days ? xstrdup ("All Days Timeline")
			: date_friendly_label (tv->day, today);
		sb_add (&lb, dlabel);
		free (dlabel);
		m.chip_end[1] = lb.len;
		sb_add (&lb, "  ");
		m.chip_start[2] = lb.len;
		sb_add (&lb, tui_unicode () ? "[Next \xe2\x96\xb6]" : "[Next >]");
		m.chip_end[2] = lb.len;
		sb_add (&lb, "   ");
		m.chip_start[3] = lb.len;
		sb_add (&lb, (tv->filter != FILTER_POSTPONED && tv->all_days) ? "[Day View (v)]" : "[All Days (v)]");
		m.chip_end[3] = lb.len;
		sb_add (&lb, "  ");
		m.chip_start[4] = lb.len;
		sb_add (&lb, "[+ New (c)]");
		m.chip_end[4] = lb.len;
		push_line (tv, &sb, lb.s, &m);
		sb_free (&lb);
	}

	/* Count active statuses for current scope + total postponed items */
	size_t n_open = 0, n_wip = 0, n_blocked = 0, n_done = 0, n_postponed = 0;
	for (size_t i = 0; i < store.nitems; i++) {
		if (store.items[i].status == TODO_POSTPONED) {
			n_postponed++;
			continue;
		}
		if (!tv->all_days && tv->filter != FILTER_POSTPONED && strcmp (store.items[i].date, tv->day) != 0)
			continue;
		if (store.items[i].status == TODO_OPEN) n_open++;
		else if (store.items[i].status == TODO_IN_PROGRESS) n_wip++;
		else if (store.items[i].status == TODO_BLOCKED) n_blocked++;
		else if (store.items[i].status == TODO_DONE) n_done++;
	}

	/* Line 1: Filter chips + counts + active search */
	{
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_FILTER;
		StrBuf lb;
		sb_init (&lb);
		const char *labels[FILTER_COUNT] = { "All", "Open", "In Progress", "Done", "Blocked", "Postponed" };
		sb_add (&lb, " ");
		for (int f = 0; f < FILTER_COUNT; f++) {
			m.chip_start[f] = lb.len;
			if ((int) tv->filter == f)
				sb_addf (&lb, "[%s]", labels[f]);
			else
				sb_addf (&lb, " %s ", labels[f]);
			m.chip_end[f] = lb.len;
			sb_add (&lb, " ");
		}
		sb_addf (&lb, "  (%zu open · %zu wip · %zu blk · %zu done | %zu postponed)",
			 n_open, n_wip, n_blocked, n_done, n_postponed);
		if (tv->search != NULL && tv->search[0] != '\0')
			sb_addf (&lb, "   search: %s", tv->search);
		push_line (tv, &sb, lb.s, &m);
		sb_free (&lb);
	}

	/* Line 2: Key hints */
	{
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_TEXT;
		push_line (tv, &sb,
			   " [ ] day  . today  v all-days  s sched  T->today  < -1d  > +1d  c new  e edit  x status  b block  P postpone  f ref  a amp  d dr",
			   &m);
	}

	/* Line 3: Blank separator */
	{
		TodoLine m;
		memset (&m, 0, sizeof m);
		m.kind = TL_TEXT;
		push_line (tv, &sb, "", &m);
	}

	size_t shown_count = 0;
	size_t target_line = 0;

	if (tv->filter == FILTER_POSTPONED) {
		/* Dedicated Postponed Page: all postponed items across all dates */
		size_t n_post = 0;
		for (size_t i = 0; i < store.nitems; i++)
			if (item_matches_view (tv, &store.items[i]))
				n_post++;
		char *hdr = xasprintf ("Postponed (%zu — press P or T to restore)", n_post);
		render_section_header (tv, &sb, hdr, "postponed", false, width);
		free (hdr);
		for (size_t i = 0; i < store.nitems; i++) {
			const TodoItem *it = &store.items[i];
			if (item_matches_view (tv, it)) {
				render_issue_entry (tv, &sb, it, width, true, false, prev_id, &target_line);
				shown_count++;
			}
		}
		if (n_post == 0) {
			TodoLine m;
			memset (&m, 0, sizeof m);
			m.kind = TL_TEXT;
			push_line (tv, &sb,
				   "   No postponed TODOs. Press `P' on any TODO to postpone it here.", &m);
		}
	} else if (!tv->all_days) {
		/* Single-Day Agenda View */
		bool viewing_today_or_future = strcmp (tv->day, today) >= 0;

		/* 1. Overdue unfinished items (only shown when viewing Today) */
		if (strcmp (tv->day, today) == 0 && tv->filter != FILTER_DONE) {
			size_t n_overdue = 0;
			for (size_t i = 0; i < store.nitems; i++) {
				const TodoItem *it = &store.items[i];
				if (it->status != TODO_DONE && it->status != TODO_POSTPONED &&
				    it->date[0] != '\0' && strcmp (it->date, today) < 0 &&
				    item_matches_view (tv, it))
					n_overdue++;
			}
			if (n_overdue > 0) {
				char *hdr = xasprintf ("Overdue (%zu unfinished — press T to pull to Today)", n_overdue);
				render_section_header (tv, &sb, hdr, "overdue", true, width);
				free (hdr);
				for (size_t i = 0; i < store.nitems; i++) {
					const TodoItem *it = &store.items[i];
					if (it->status != TODO_DONE && it->status != TODO_POSTPONED &&
					    it->date[0] != '\0' && strcmp (it->date, today) < 0 &&
					    item_matches_view (tv, it)) {
						render_issue_entry (tv, &sb, it, width, true, true, prev_id, &target_line);
						shown_count++;
					}
				}
				TodoLine blank;
				memset (&blank, 0, sizeof blank);
				blank.kind = TL_TEXT;
				push_line (tv, &sb, "", &blank);
			}
		}

		/* 2. Selected Day Section */
		size_t n_day = 0;
		for (size_t i = 0; i < store.nitems; i++) {
			const TodoItem *it = &store.items[i];
			if (strcmp (it->date, tv->day) == 0 && item_matches_view (tv, it))
				n_day++;
		}
		char *flabel = date_friendly_label (tv->day, today);
		char *dhdr = xasprintf ("%s (%zu)", flabel, n_day);
		render_section_header (tv, &sb, dhdr, tv->day, false, width);
		free (dhdr);
		free (flabel);

		for (size_t i = 0; i < store.nitems; i++) {
			const TodoItem *it = &store.items[i];
			if (strcmp (it->date, tv->day) == 0 && item_matches_view (tv, it)) {
				render_issue_entry (tv, &sb, it, width, false, false, prev_id, &target_line);
				shown_count++;
			}
		}
		if (n_day == 0) {
			TodoLine m;
			memset (&m, 0, sizeof m);
			m.kind = TL_TEXT;
			char *empty = xasprintf ("   Nothing scheduled for %s. Press `c' to add one, or `v' for All Days.",
						 tv->day);
			push_line (tv, &sb, empty, &m);
			free (empty);
		}

		/* 3. Backlog (unscheduled) shown below Today */
		if (viewing_today_or_future && strcmp (tv->day, today) == 0) {
			size_t n_back = 0;
			for (size_t i = 0; i < store.nitems; i++)
				if (store.items[i].date[0] == '\0' && item_matches_view (tv, &store.items[i]))
					n_back++;
			if (n_back > 0) {
				TodoLine blank;
				memset (&blank, 0, sizeof blank);
				blank.kind = TL_TEXT;
				push_line (tv, &sb, "", &blank);
				char *bhdr = xasprintf ("Backlog · Unscheduled (%zu)", n_back);
				render_section_header (tv, &sb, bhdr, "", false, width);
				free (bhdr);
				for (size_t i = 0; i < store.nitems; i++) {
					const TodoItem *it = &store.items[i];
					if (it->date[0] == '\0' && item_matches_view (tv, it)) {
						render_issue_entry (tv, &sb, it, width, false, false, prev_id, &target_line);
						shown_count++;
					}
				}
			}
		}
	} else {
		/* All-Days Timeline View: group all matching items by date (newest first, backlog last) */
		StrVec dates = { NULL, 0, 0 };
		for (size_t i = 0; i < store.nitems; i++) {
			const TodoItem *it = &store.items[i];
			if (!item_matches_view (tv, it))
				continue;
			if (!sv_contains (&dates, it->date))
				sv_push (&dates, it->date);
		}
		if (dates.n > 1)
			qsort (dates.v, dates.n, sizeof (char *), cmp_date_desc);

		for (size_t d = 0; d < dates.n; d++) {
			const char *ymd = dates.v[d];
			size_t cnt = 0, unfinished = 0;
			for (size_t i = 0; i < store.nitems; i++) {
				const TodoItem *it = &store.items[i];
				if (strcmp (it->date, ymd) == 0 && item_matches_view (tv, it)) {
					cnt++;
					if (it->status != TODO_DONE && it->status != TODO_POSTPONED)
						unfinished++;
				}
			}
			bool overdue = ymd[0] != '\0' && strcmp (ymd, today) < 0 && unfinished > 0;
			char *flabel = date_friendly_label (ymd, today);
			char *hdr = xasprintf ("%s (%zu)", flabel, cnt);
			render_section_header (tv, &sb, hdr, ymd, overdue, width);
			free (hdr);
			free (flabel);

			for (size_t i = 0; i < store.nitems; i++) {
				const TodoItem *it = &store.items[i];
				if (strcmp (it->date, ymd) == 0 && item_matches_view (tv, it)) {
					render_issue_entry (tv, &sb, it, width, false,
							    overdue && it->status != TODO_DONE && it->status != TODO_POSTPONED,
							    prev_id, &target_line);
					shown_count++;
				}
			}
			TodoLine blank;
			memset (&blank, 0, sizeof blank);
			blank.kind = TL_TEXT;
			push_line (tv, &sb, "", &blank);
		}
		sv_clear (&dates);
		free (dates.v);

		if (shown_count == 0) {
			TodoLine m;
			memset (&m, 0, sizeof m);
			m.kind = TL_TEXT;
			push_line (tv, &sb, "   No TODO items match this filter. Press `c' to create one (C-x C-d for voice).", &m);
		}
	}

	Buffer *bp = tv->bp;
	bool old_ro = bp->readonly;
	bp->readonly = false;
	bp->noundo = true;
	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_of (sb.s != NULL ? sb.s : "", sb.len, eol_lf));
	bp->readonly = old_ro;
	bp->modified = false;
	sb_free (&sb);

	size_t goto_idx = 0;
	if (keep_id && prev_line < tv->nlines && tv->lines[prev_line].todo_id == prev_id && prev_id > 0)
		goto_idx = prev_line;
	else if (target_line > 0 && target_line < tv->nlines)
		goto_idx = target_line;
	else {
		for (size_t i = 0; i < tv->nlines; i++)
			if (tv->lines[i].kind == TL_ISSUE) {
				goto_idx = i;
				break;
			}
	}
	if (goto_idx < tv->nlines)
		buffer_goto_offset (bp, tv->starts[goto_idx]);
	thisflag |= FLAG_NEED_RESYNC;
}

static void
paint_span (const char **face_names, size_t len, size_t a, size_t b, const char *face)
{
	if (a >= len)
		return;
	if (b > len)
		b = len;
	for (size_t i = a; i < b; i++)
		face_names[i] = face;
}

static int
todo_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o,
		size_t len, int start_state, const char **face_names)
{
	(void) mode;
	(void) start_o;
	(void) start_state;
	Todo *tv = bp->todo;
	if (tv == NULL || line_idx >= tv->nlines)
		return SYNTAX_STATE_NORMAL;
	const TodoLine *ln = &tv->lines[line_idx];
	switch (ln->kind) {
	case TL_DAYNAV:
		paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		paint_span (face_names, len, ln->chip_start[0], ln->chip_end[0], FACE_LINK);
		paint_span (face_names, len, ln->chip_start[1], ln->chip_end[1], FACE_TUI_TITLE);
		paint_span (face_names, len, ln->chip_start[2], ln->chip_end[2], FACE_LINK);
		paint_span (face_names, len, ln->chip_start[3], ln->chip_end[3], FACE_TUI_KEY);
		paint_span (face_names, len, ln->chip_start[4], ln->chip_end[4], FACE_SUCCESS);
		break;
	case TL_FILTER:
		paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		for (int f = 0; f < FILTER_COUNT; f++) {
			const char *fc = ((int) tv->filter == f) ? FACE_TUI_KEY : FACE_LINK;
			paint_span (face_names, len, ln->chip_start[f], ln->chip_end[f], fc);
		}
		break;
	case TL_SECTION:
		paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		paint_span (face_names, len, ln->link_start, ln->link_end,
			    ln->is_overdue ? FACE_WARNING : FACE_TUI_TITLE);
		break;
	case TL_TEXT:
		paint_span (face_names, len, 0, len, FACE_TUI_MUTED);
		break;
	case TL_ISSUE: {
		const char *st_face;
		if (ln->issue_status == TODO_DONE)
			st_face = FACE_SUCCESS;
		else if (ln->issue_status == TODO_BLOCKED)
			st_face = FACE_ERROR;
		else if (ln->issue_status == TODO_POSTPONED)
			st_face = FACE_FONT_LOCK_CONSTANT;
		else if (ln->is_overdue || ln->issue_status == TODO_IN_PROGRESS)
			st_face = FACE_WARNING;
		else
			st_face = FACE_FONT_LOCK_KEYWORD;
		paint_span (face_names, len, ln->icon_start, ln->icon_end, st_face);
		paint_span (face_names, len, ln->id_start, ln->id_end, FACE_MAGIT_HASH);
		paint_span (face_names, len, ln->status_start, ln->status_end, st_face);
		if (ln->issue_status == TODO_DONE)
			paint_span (face_names, len, ln->link_start, ln->link_end, FACE_TUI_MUTED);
		else
			paint_span (face_names, len, ln->link_start, ln->link_end, FACE_MAGIT_SECTION_HEADING);
		if (ln->meta_end > ln->meta_start)
			paint_span (face_names, len, ln->meta_start, ln->meta_end, FACE_TUI_MUTED);
		break;
	}
	case TL_BODY:
		paint_span (face_names, len, 0, len, FACE_DEFAULT);
		break;
	case TL_DIR:
	case TL_REF:
	case TL_SESSION:
		paint_span (face_names, len, 0, ln->link_start, FACE_TUI_MUTED);
		paint_span (face_names, len, ln->link_start, ln->link_end, FACE_LINK);
		if (ln->link_end < len)
			paint_span (face_names, len, ln->link_end, len, FACE_TUI_MUTED);
		break;
	}
	return SYNTAX_STATE_NORMAL;
}

static const Mode todo_hl_mode = { "TODO", todo_scan_line, NULL, NULL, 0 };

bool
todo_link_at (Buffer *bp, size_t lo, size_t i, LinkSpan *span, char **target, enum LinkKind *kind)
{
	Todo *tv = bp->todo;
	if (tv == NULL || tv->nlines == 0)
		return false;
	size_t idx = line_index_at (tv, lo);
	if (idx >= tv->nlines)
		return false;
	const TodoLine *ln = &tv->lines[idx];

	if (ln->kind == TL_DAYNAV) {
		const char *names[5] = {
			"Previous day ([)",
			"Jump to Today (.)",
			"Next day (])",
			tv->all_days ? "Switch to single-day agenda (v)" : "Switch to All-Days timeline (v)",
			"Create new TODO (c)",
		};
		for (int c = 0; c < 5; c++)
			if (i >= ln->chip_start[c] && i < ln->chip_end[c]) {
				span->start = ln->chip_start[c];
				span->end = ln->chip_end[c];
				*target = xstrdup (names[c]);
				*kind = LINK_FOLD;
				return true;
			}
		return false;
	}
	if (ln->kind == TL_FILTER) {
		const char *names[FILTER_COUNT] = {
			"Show active TODOs (0)",
			"Show open TODOs (1)",
			"Show in-progress TODOs (2)",
			"Show done TODOs (3)",
			"Show blocked TODOs (4)",
			"Show postponed TODOs page (5)",
		};
		for (int c = 0; c < FILTER_COUNT; c++)
			if (i >= ln->chip_start[c] && i < ln->chip_end[c]) {
				span->start = ln->chip_start[c];
				span->end = ln->chip_end[c];
				*target = xstrdup (names[c]);
				*kind = LINK_FOLD;
				return true;
			}
		return false;
	}
	if (ln->kind == TL_SECTION) {
		if (tv->all_days && ln->section_date[0] != '\0' && strcmp (ln->section_date, "overdue") != 0 &&
		    i >= ln->link_start && i < ln->link_end) {
			span->start = ln->link_start;
			span->end = ln->link_end;
			*target = xasprintf ("Focus day %s", ln->section_date);
			*kind = LINK_FOLD;
			return true;
		}
		return false;
	}
	if (ln->link_end <= ln->link_start || i < ln->link_start || i >= ln->link_end)
		return false;

	TodoItem *it = store_find (ln->todo_id);
	if (it == NULL)
		return false;
	span->start = ln->link_start;
	span->end = ln->link_end;

	if (ln->kind == TL_ISSUE) {
		*target = xasprintf ("#%ld %s", it->id, it->title);
		*kind = LINK_FOLD;
		return true;
	}
	if (ln->kind == TL_DIR) {
		*target = xstrdup (it->dir);
		*kind = LINK_DIR;
		return true;
	}
	if (ln->kind == TL_REF && ln->sub_idx < it->nrefs) {
		*target = xstrdup (it->refs[ln->sub_idx].value);
		*kind = LINK_FILE;
		return true;
	}
	if (ln->kind == TL_SESSION && ln->sub_idx < it->nsessions) {
		*target = xasprintf ("%s session %s", it->sessions[ln->sub_idx].agent,
				     it->sessions[ln->sub_idx].id);
		*kind = LINK_TERMINAL;
		return true;
	}
	return false;
}

bool
todo_follow_link (size_t o)
{
	Todo *tv = cur_bp != NULL ? cur_bp->todo : NULL;
	if (tv == NULL || tv->nlines == 0)
		return false;
	size_t idx = line_index_at (tv, o);
	if (idx >= tv->nlines)
		return false;
	const TodoLine *ln = &tv->lines[idx];
	size_t col = o - tv->starts[idx];

	if (ln->kind == TL_DAYNAV) {
		if (col >= ln->chip_start[0] && col < ln->chip_end[0]) {
			if (tv->filter == FILTER_POSTPONED)
				tv->filter = FILTER_ALL;
			tv->all_days = false;
			date_shift (tv->day, -1, tv->day);
			todo_render (tv, false);
			return true;
		}
		if (col >= ln->chip_start[1] && col < ln->chip_end[1]) {
			if (tv->filter == FILTER_POSTPONED)
				tv->filter = FILTER_ALL;
			tv->all_days = false;
			date_today (tv->day);
			todo_render (tv, false);
			return true;
		}
		if (col >= ln->chip_start[2] && col < ln->chip_end[2]) {
			if (tv->filter == FILTER_POSTPONED)
				tv->filter = FILTER_ALL;
			tv->all_days = false;
			date_shift (tv->day, 1, tv->day);
			todo_render (tv, false);
			return true;
		}
		if (col >= ln->chip_start[3] && col < ln->chip_end[3]) {
			if (tv->filter == FILTER_POSTPONED) {
				tv->filter = FILTER_ALL;
				tv->all_days = true;
			} else
				tv->all_days = !tv->all_days;
			todo_render (tv, false);
			return true;
		}
		if (col >= ln->chip_start[4] && col < ln->chip_end[4])
			return todo_open_modal (NULL, cur_bp->dir, tv->day);
		return false;
	}
	if (ln->kind == TL_FILTER) {
		for (int c = 0; c < FILTER_COUNT; c++)
			if (col >= ln->chip_start[c] && col < ln->chip_end[c]) {
				tv->filter = (enum TodoFilter) c;
				todo_render (tv, false);
				return true;
			}
		return false;
	}
	if (ln->kind == TL_SECTION) {
		if (tv->all_days && ln->section_date[0] != '\0' && strcmp (ln->section_date, "overdue") != 0) {
			tv->all_days = false;
			snprintf (tv->day, sizeof tv->day, "%s", ln->section_date);
			todo_render (tv, false);
			return true;
		}
		return false;
	}

	TodoItem *it = store_find (ln->todo_id);
	if (it == NULL)
		return false;

	if (ln->kind == TL_ISSUE) {
		set_expanded (tv, it->id, !is_expanded (tv, it->id));
		todo_render (tv, true);
		return true;
	}
	if (ln->kind == TL_DIR && it->dir[0] != '\0' && file_is_dir (it->dir))
		return dired (it->dir);
	if (ln->kind == TL_REF && ln->sub_idx < it->nrefs)
		return open_ref (&it->refs[ln->sub_idx], it->dir);
	if (ln->kind == TL_SESSION && ln->sub_idx < it->nsessions) {
		const TodoSession *s = &it->sessions[ln->sub_idx];
		if (strcmp (s->agent, "amp") == 0)
			return open_amp_session (it->id, s->id, it->title, s->dir[0] ? s->dir : it->dir);
		if (strcmp (s->agent, "dr") == 0)
			return open_dr_session (it->id, s->id, s->dir[0] ? s->dir : it->dir);
	}
	return false;
}

void
todo_redisplay (void)
{
	todo_poll_dr_watches ();
	if (todo_view == NULL || !buffer_is_live (todo_view->bp))
		return;
	bool need = false;
	if (store_changed_on_disk ()) {
		store_load ();
		need = true;
	}
	Window *wp = window_showing (todo_view->bp);
	if (wp != NULL && wp->ewidth >= MIN_WIDTH && wp->ewidth != todo_view->width)
		need = true;
	if (need)
		todo_render (todo_view, true);
}

void
todo_free (Buffer *bp)
{
	if (bp == NULL || bp->todo == NULL)
		return;
	Todo *tv = bp->todo;
	if (todo_view == tv)
		todo_view = NULL;
	if (tv->expanded != NULL)
		map_free (tv->expanded, NULL);
	free (tv->search);
	free (tv->lines);
	free (tv->starts);
	free (tv);
	bp->todo = NULL;
}

/*--------------------------------------------------------------------------
 * Create / Edit TODO Modal Dialog (TUI overlay + voice input + Amp/Droid)
 *--------------------------------------------------------------------------*/

enum ModalField { MF_TITLE = 0, MF_STATUS, MF_DATE, MF_DIR, MF_BODY, MF_REF, MF_COUNT };
enum ModalAction { MA_CANCEL = 0, MA_SAVE, MA_SAVE_AMP, MA_SAVE_DR };
enum ModalPart { MP_BACKDROP, MP_PANEL, MP_FIELD, MP_STATUS_CHIP };

typedef struct {
	bool is_edit;
	long edit_id;
	enum ModalField focus;
	enum TodoStatus status;

	StrBuf title;
	size_t title_pos;

	StrBuf date;
	size_t date_pos;

	StrBuf dir;
	size_t dir_pos;

	StrBuf body;
	size_t body_pos;
	size_t body_top;

	StrBuf ref;
	size_t ref_pos;

	int cursor_y, cursor_x;
	bool cursor_on;
	bool backdrop_clicked;
	char *notice;
} TodoModal;

static StrBuf *
modal_active_buf (TodoModal *m, size_t **pos_out)
{
	switch (m->focus) {
	case MF_TITLE: *pos_out = &m->title_pos; return &m->title;
	case MF_DATE:  *pos_out = &m->date_pos;  return &m->date;
	case MF_DIR:   *pos_out = &m->dir_pos;   return &m->dir;
	case MF_BODY:  *pos_out = &m->body_pos;  return &m->body;
	case MF_REF:   *pos_out = &m->ref_pos;   return &m->ref;
	default:       *pos_out = NULL;          return NULL;
	}
}

static void
sb_splice (StrBuf *sb, size_t *pos, size_t a, size_t b, const char *ins, size_t n)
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

static void
modal_speech_insert (const char *text, void *data)
{
	TodoModal *m = data;
	if (text == NULL || *text == '\0')
		return;
	if (m->focus == MF_STATUS)
		m->focus = MF_BODY;
	size_t *pos = NULL;
	StrBuf *sb = modal_active_buf (m, &pos);
	if (sb == NULL)
		return;
	size_t len = strlen (text);
	const char *before = "", *after = "";
	unsigned char first = (unsigned char) text[0];
	unsigned char last = (unsigned char) text[len - 1];
	if (*pos > 0 && sb->s != NULL && first < 0x80 && isalnum (first)) {
		unsigned char c = (unsigned char) sb->s[*pos - 1];
		if (c < 0x80 && (isalnum (c) || strchr (".,;:!?", c) != NULL))
			before = " ";
	}
	if (*pos < sb->len && sb->s != NULL && last < 0x80 && (isalnum (last) || strchr (".,;:!?", last) != NULL)) {
		unsigned char c = (unsigned char) sb->s[*pos];
		if (c < 0x80 && isalnum (c))
			after = " ";
	}
	StrBuf full;
	sb_init (&full);
	sb_add (&full, before);
	sb_addn (&full, text, len);
	sb_add (&full, after);
	sb_splice (sb, pos, *pos, *pos, full.s, full.len);
	sb_free (&full);
}

static bool
modal_on_backdrop (const TuiEvent *ev, void *data)
{
	TodoModal *m = data;
	if (ev->kind == TUI_PRESS) {
		m->backdrop_clicked = true;
		return true;
	}
	return false;
}

static bool
modal_on_field (const TuiEvent *ev, void *data)
{
	TodoModal *m = data;
	if (ev->kind == TUI_PRESS) {
		m->focus = (enum ModalField) ev->a;
		return true;
	}
	return false;
}

static bool
modal_on_status (const TuiEvent *ev, void *data)
{
	TodoModal *m = data;
	if (ev->kind == TUI_PRESS) {
		m->focus = MF_STATUS;
		m->status = (enum TodoStatus) ev->a;
		return true;
	}
	return false;
}

static void
paint_single_input (TuiRect r, TodoModal *m, enum ModalField field, const StrBuf *sb, size_t pos,
		    const char *placeholder)
{
	bool focused = (m->focus == field);
	const char *bg = focused ? FACE_PICKER_SELECTION : FACE_TUI_PANEL;
	tui_clear (r, bg);
	const char *txt = sb->s != NULL ? sb->s : "";
	size_t len = sb->len;
	if (len == 0 && !focused && placeholder != NULL) {
		tui_put (r.y, r.x, r.w, placeholder, FACE_TUI_MUTED, 0);
		return;
	}
	/* Scroll horizontally so cursor stays inside `r.w'. */
	int cur_col = tui_width (txt, MIN (pos, len));
	int scroll = 0;
	if (cur_col >= r.w)
		scroll = cur_col - r.w + 1;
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

static void
paint_title_cb (TuiRect r, void *data)
{
	TodoModal *m = data;
	paint_single_input (r, m, MF_TITLE, &m->title, m->title_pos, "Issue title (required)...");
}

static void
paint_date_cb (TuiRect r, void *data)
{
	TodoModal *m = data;
	paint_single_input (r, m, MF_DATE, &m->date, m->date_pos, "YYYY-MM-DD, today, tomorrow, +Nd, or empty (backlog)");
}

static void
paint_dir_cb (TuiRect r, void *data)
{
	TodoModal *m = data;
	paint_single_input (r, m, MF_DIR, &m->dir, m->dir_pos, "Working directory for Amp / Droid...");
}

static void
paint_ref_cb (TuiRect r, void *data)
{
	TodoModal *m = data;
	paint_single_input (r, m, MF_REF, &m->ref, m->ref_pos,
			    m->is_edit ? "Add fix/ref (file[:line], URL, or note)..."
				       : "Optional fix/ref (file[:line], URL, or note)...");
}

static void
paint_body_cb (TuiRect r, void *data)
{
	TodoModal *m = data;
	bool focused = (m->focus == MF_BODY);
	tui_clear (r, FACE_TUI_PANEL);
	const char *txt = m->body.s != NULL ? m->body.s : "";
	size_t len = m->body.len;
	if (len == 0 && !focused) {
		tui_put (r.y, r.x, r.w, "Multi-line description... (C-x C-d for voice input)", FACE_TUI_MUTED, 0);
		return;
	}
	AmpMsgLine *lines = NULL;
	size_t cur_line = 0;
	int cur_col = 0;
	size_t nlines = amp_wrap_message (txt, len, m->body_pos, MAX (r.w, 8), &lines, &cur_line, &cur_col);
	if (cur_line < m->body_top)
		m->body_top = cur_line;
	if (cur_line >= m->body_top + (size_t) MAX (r.h, 1))
		m->body_top = cur_line - (size_t) MAX (r.h, 1) + 1;
	for (int row = 0; row < r.h && m->body_top + (size_t) row < nlines; row++) {
		AmpMsgLine *wl = &lines[m->body_top + (size_t) row];
		char *seg = xstrndup (txt + wl->start, wl->end - wl->start);
		tui_put (r.y + row, r.x, r.w, seg, FACE_DEFAULT, 0);
		free (seg);
	}
	if (focused) {
		int ry = (int) (cur_line - m->body_top);
		if (ry >= 0 && ry < r.h) {
			m->cursor_y = r.y + ry;
			m->cursor_x = r.x + MIN (cur_col, MAX (r.w - 1, 0));
			m->cursor_on = true;
		}
	}
	free (lines);
}

static TuiNode *
make_field_row (TodoModal *m, const char *label, enum ModalField f, int h, TuiPaint paint)
{
	TuiRegionSpec spec;
	memset (&spec, 0, sizeof spec);
	spec.key = MODAL_KEY (MP_FIELD, (int) f);
	spec.handler = modal_on_field;
	spec.data = m;
	spec.a = (long) f;
	spec.cursor = TUI_CURSOR_POINTER;

	const char *lface = (m->focus == f) ? FACE_TUI_KEY : FACE_TUI_MUTED;
	TuiNode *lbl = tui_sized (10, 1, tui_text (label, lface));
	TuiNode *box = tui_expanded (1, tui_clickable (&spec, tui_custom (-1, h, paint, m)));
	return tui_gap (tui_row (lbl, box, NULL), 1);
}

static void
modal_draw (void *data)
{
	TodoModal *m = data;
	m->cursor_on = false;

	int sw = (int) term_width ();
	int sh = (int) term_height ();
	TuiRect full = { 0, 0, sw, sh };
	tui_dim (full);
	TuiRegionSpec back;
	memset (&back, 0, sizeof back);
	back.key = MODAL_KEY (MP_BACKDROP, 0);
	back.handler = modal_on_backdrop;
	back.data = m;
	back.opaque = true;
	tui_region (full, &back);

	int pw = MIN (MAX (sw - 8, 52), 86);
	int body_h = MIN (MAX (sh - 18, 4), 10);
	int ph = body_h + 13 + (m->notice != NULL ? 1 : 0);
	if (ph > sh - 2) {
		ph = MAX (sh - 2, 14);
		body_h = MAX (ph - 13, 2);
	}
	TuiRect area = { MAX ((sw - pw) / 2, 0), MAX ((sh - ph) / 2, 0), pw, ph };

	/* Status chips row */
	TuiNode *chips = tui_gap (tui_row (NULL), 1);
	const char *snames[TODO_STATUS_COUNT] = { "open", "wip", "blocked", "postponed", "done" };
	for (int s = 0; s < TODO_STATUS_COUNT; s++) {
		TuiRegionSpec cs;
		memset (&cs, 0, sizeof cs);
		cs.key = MODAL_KEY (MP_STATUS_CHIP, s);
		cs.handler = modal_on_status;
		cs.data = m;
		cs.a = s;
		cs.cursor = TUI_CURSOR_POINTER;
		bool sel = ((int) m->status == s);
		char *lbl = xasprintf (sel ? "[%s %s]" : " %s %s ", status_icon ((enum TodoStatus) s), snames[s]);
		const char *fc = sel ? FACE_TUI_KEY : FACE_TUI_MUTED;
		tui_add (chips, tui_clickable (&cs, tui_text (lbl, fc)));
		free (lbl);
	}
	TuiNode *status_row = tui_gap (
		tui_row (tui_sized (10, 1, tui_text ("Status", m->focus == MF_STATUS ? FACE_TUI_KEY : FACE_TUI_MUTED)),
			 chips, NULL),
		1);

	TuiNode *col = tui_gap (
		tui_column (
			make_field_row (m, "Title", MF_TITLE, 1, paint_title_cb),
			status_row,
			make_field_row (m, "Date", MF_DATE, 1, paint_date_cb),
			make_field_row (m, "Directory", MF_DIR, 1, paint_dir_cb),
			make_field_row (m, "Body", MF_BODY, body_h, paint_body_cb),
			make_field_row (m, "Fix / Ref", MF_REF, 1, paint_ref_cb),
			NULL),
		1);
	if (m->notice != NULL)
		tui_add (col, tui_text (m->notice, FACE_ERROR));

	static const TuiHint hints[] = {
		{ "M-RET", "Save", KEY_SAVE },
		{ "M-a", "Amp", KEY_SEND_AMP },
		{ "M-d", "Droid", KEY_SEND_DR },
		{ "C-x C-d", "Voice", KEY_SPEECH },
		{ "TAB", "Next", KBD_TAB },
		{ "C-g", "Cancel", KBD_CANCEL },
	};
	char *title = m->is_edit ? xasprintf ("Edit TODO #%ld", m->edit_id) : xstrdup ("New TODO");
	TuiPanel panel = {
		.border = TUI_BORDER_ROUNDED,
		.face = FACE_TUI_PANEL,
		.border_face = FACE_TUI_BORDER,
		.title = title,
		.badge = speech_active () ? "VOICE" : NULL,
		.hints = hints,
		.nhints = sizeof hints / sizeof hints[0],
		.pad_x = 1,
		.pad_y = 0,
	};
	TuiRegionSpec pspec;
	memset (&pspec, 0, sizeof pspec);
	pspec.key = MODAL_KEY (MP_PANEL, 0);
	pspec.opaque = true;

	tui_render (tui_clickable (&pspec, tui_panel (&panel, col)), area);
	free (title);
}

static bool
is_speech_chord (Keystroke k1, Keystroke k2, size_t n)
{
	Keystroke v[2] = { k1, k2 };
	KeyVec kv = { v, n, n };
	LispFunc *f = get_function_by_keys (&kv);
	return f != NULL && f == lisp_func_find ("speech-input");
}

static bool
modal_validate (TodoModal *m, char norm_date[12])
{
	if (m->title.len == 0) {
		m->notice = xstrdup ("Title cannot be empty");
		m->focus = MF_TITLE;
		return false;
	}
	if (!date_normalize (m->date.s != NULL ? m->date.s : "", NULL, norm_date)) {
		m->notice = xstrdup ("Invalid date (use YYYY-MM-DD, today, tomorrow, +Nd, or empty)");
		m->focus = MF_DATE;
		return false;
	}
	return true;
}

static bool
todo_open_modal (TodoItem *edit_item, const char *default_dir, const char *default_date)
{
	TodoModal m;
	memset (&m, 0, sizeof m);
	sb_init (&m.title);
	sb_init (&m.date);
	sb_init (&m.dir);
	sb_init (&m.body);
	sb_init (&m.ref);

	if (edit_item != NULL) {
		m.is_edit = true;
		m.edit_id = edit_item->id;
		m.status = edit_item->status;
		sb_add (&m.title, edit_item->title);
		m.title_pos = m.title.len;
		sb_add (&m.date, edit_item->date != NULL ? edit_item->date : "");
		m.date_pos = m.date.len;
		sb_add (&m.dir, edit_item->dir);
		m.dir_pos = m.dir.len;
		sb_add (&m.body, edit_item->body);
		m.body_pos = m.body.len;
	} else {
		m.status = TODO_OPEN;
		if (default_date != NULL && *default_date != '\0')
			sb_add (&m.date, default_date);
		else {
			char today[12];
			date_today (today);
			sb_add (&m.date, today);
		}
		m.date_pos = m.date.len;
		if (default_dir != NULL && *default_dir != '\0') {
			sb_add (&m.dir, default_dir);
			m.dir_pos = m.dir.len;
		}
	}
	m.focus = MF_TITLE;

	Utf8Pending utf8 = { { 0 }, 0, 0 };
	tui_overlay_push (modal_draw, &m);
	speech_set_target (modal_speech_insert, &m);

	char norm_date[12] = "";
	enum ModalAction action = MA_CANCEL;
	for (;;) {
		term_redisplay ();
		if (m.cursor_on) {
			term_move ((size_t) m.cursor_y, (size_t) m.cursor_x);
			term_set_cursor_visible (true);
		}
		term_refresh ();

		Keystroke k = getkeystroke (speech_active () ? 80 : GETKEY_DEFAULT);
		if (k == KBD_NOKEY) {
			if (term_input_eof ())
				break;
			continue;
		}

		if (KBD_IS_MOUSE (k)) {
			tui_dispatch_mouse (k);
			const char *mcmd = take_mouse_command ();
			if (mcmd != NULL && str_eq (mcmd, "speech-input")) {
				speech_after_command ();
				funcall ("speech-input");
			}
			if (m.backdrop_clicked) {
				action = MA_CANCEL;
				break;
			}
			continue;
		}

		free (m.notice);
		m.notice = NULL;

		if (k == KBD_CANCEL || k == KBD_ESCAPE) {
			if (speech_cancel ())
				continue;
			action = MA_CANCEL;
			break;
		}
		if (k == KEY_SPEECH || is_speech_chord (k, 0, 1)) {
			speech_after_command ();
			funcall ("speech-input");
			continue;
		}
		if (k == (KBD_CTRL | 'x')) {
			Keystroke k2 = getkeystroke (GETKEY_DEFAULT);
			if (is_speech_chord (k, k2, 2)) {
				speech_after_command ();
				funcall ("speech-input");
				continue;
			}
			continue;
		}
		if (k == (KBD_CTRL | 'c')) {
			Keystroke k2 = getkeystroke (GETKEY_DEFAULT);
			if (k2 == (KBD_CTRL | 'c')) {
				if (!modal_validate (&m, norm_date))
					continue;
				action = MA_SAVE;
				break;
			}
			if (k2 == 'a') {
				if (!modal_validate (&m, norm_date))
					continue;
				action = MA_SAVE_AMP;
				break;
			}
			if (k2 == 'd') {
				if (!modal_validate (&m, norm_date))
					continue;
				action = MA_SAVE_DR;
				break;
			}
			continue;
		}
		if (k == KEY_SAVE || k == KEY_SEND_AMP || k == KEY_SEND_DR) {
			if (!modal_validate (&m, norm_date))
				continue;
			action = (k == KEY_SEND_AMP) ? MA_SAVE_AMP
				: (k == KEY_SEND_DR) ? MA_SAVE_DR : MA_SAVE;
			break;
		}
		if (k == KBD_TAB) {
			m.focus = (enum ModalField) ((m.focus + 1) % MF_COUNT);
			continue;
		}
		if (k == (KBD_META | KBD_TAB)) {
			m.focus = (enum ModalField) ((m.focus + MF_COUNT - 1) % MF_COUNT);
			continue;
		}
		if (m.focus == MF_STATUS) {
			if (k == KBD_LEFT || k == (KBD_CTRL | 'b') || k == 'p')
				m.status = (enum TodoStatus) ((m.status + TODO_STATUS_COUNT - 1) % TODO_STATUS_COUNT);
			else if (k == KBD_RIGHT || k == (KBD_CTRL | 'f') || k == 'n' || k == ' ')
				m.status = (enum TodoStatus) ((m.status + 1) % TODO_STATUS_COUNT);
			else if (k == KBD_RET)
				m.focus = MF_DATE;
			continue;
		}

		size_t *pos = NULL;
		StrBuf *sb = modal_active_buf (&m, &pos);
		if (sb == NULL)
			continue;

		if (k == KBD_BRACKETED_PASTE) {
			char *paste = term_take_pending_paste ();
			if (paste != NULL) {
				size_t plen = strlen (paste);
				if (m.focus != MF_BODY) {
					for (size_t i = 0; i < plen; i++)
						if (paste[i] == '\n' || paste[i] == '\r')
							paste[i] = ' ';
				}
				sb_splice (sb, pos, *pos, *pos, paste, plen);
				free (paste);
			}
			continue;
		}
		if (k == KBD_RET) {
			if (m.focus == MF_BODY)
				sb_splice (sb, pos, *pos, *pos, "\n", 1);
			else if (m.focus == MF_REF) {
				if (modal_validate (&m, norm_date)) {
					action = MA_SAVE;
					break;
				}
			} else
				m.focus = (enum ModalField) ((m.focus + 1) % MF_COUNT);
			continue;
		}
		if (k == KBD_BS || k == (KBD_CTRL | 'h')) {
			if (*pos > 0 && sb->s != NULL) {
				size_t prev = utf8_prev_char (sb->s, sb->len, *pos);
				sb_splice (sb, pos, prev, *pos, "", 0);
			}
			continue;
		}
		if (k == KBD_DEL || k == (KBD_CTRL | 'd')) {
			if (*pos < sb->len && sb->s != NULL) {
				size_t next = utf8_next_char (sb->s, sb->len, *pos);
				sb_splice (sb, pos, *pos, next, "", 0);
			}
			continue;
		}
		if (k == KBD_LEFT || k == (KBD_CTRL | 'b')) {
			if (*pos > 0 && sb->s != NULL)
				*pos = utf8_prev_char (sb->s, sb->len, *pos);
			continue;
		}
		if (k == KBD_RIGHT || k == (KBD_CTRL | 'f')) {
			if (*pos < sb->len && sb->s != NULL)
				*pos = utf8_next_char (sb->s, sb->len, *pos);
			continue;
		}
		if (k == KBD_HOME || k == (KBD_CTRL | 'a')) {
			if (m.focus == MF_BODY && sb->s != NULL) {
				size_t p = *pos;
				while (p > 0 && sb->s[p - 1] != '\n')
					p--;
				*pos = p;
			} else
				*pos = 0;
			continue;
		}
		if (k == KBD_END || k == (KBD_CTRL | 'e')) {
			if (m.focus == MF_BODY && sb->s != NULL) {
				size_t p = *pos;
				while (p < sb->len && sb->s[p] != '\n')
					p++;
				*pos = p;
			} else
				*pos = sb->len;
			continue;
		}
		if (k == (KBD_CTRL | 'k')) {
			if (sb->s != NULL && *pos < sb->len) {
				size_t end = *pos;
				while (end < sb->len && sb->s[end] != '\n')
					end++;
				if (end == *pos && end < sb->len)
					end++;
				sb_splice (sb, pos, *pos, end, "", 0);
			}
			continue;
		}
		if (k == (KBD_CTRL | 'u')) {
			sb_splice (sb, pos, 0, *pos, "", 0);
			continue;
		}
		if ((k == KBD_UP || k == KBD_DOWN) && m.focus == MF_BODY && sb->s != NULL) {
			AmpMsgLine *lines = NULL;
			size_t cur_line = 0;
			int cur_col = 0;
			size_t nl = amp_wrap_message (sb->s, sb->len, *pos, 60, &lines, &cur_line, &cur_col);
			if (k == KBD_UP && cur_line > 0)
				*pos = amp_line_offset (sb->s, sb->len, lines, nl, cur_line - 1, cur_col);
			else if (k == KBD_DOWN && cur_line + 1 < nl)
				*pos = amp_line_offset (sb->s, sb->len, lines, nl, cur_line + 1, cur_col);
			free (lines);
			continue;
		}
		if (k < 0x100 && (k >= 0x20 || k >= 0x80)) {
			char buf[4];
			size_t out_len = 0;
			if (utf8_pending_feed (&utf8, (unsigned char) k, buf, &out_len) && out_len > 0)
				sb_splice (sb, pos, *pos, *pos, buf, out_len);
		}
	}

	speech_set_target (NULL, NULL);
	tui_overlay_pop (modal_draw, &m);
	free (m.notice);

	long saved_id = 0;
	if (action != MA_CANCEL && m.title.len > 0) {
		if (store_changed_on_disk ())
			store_load ();
		if (m.is_edit) {
			TodoItem *it = store_find (m.edit_id);
			if (it != NULL) {
				free (it->title);
				free (it->date);
				free (it->body);
				free (it->dir);
				it->title = xstrdup (m.title.s);
				it->date = xstrdup (norm_date);
				it->body = xstrdup (m.body.s != NULL ? m.body.s : "");
				it->dir = xstrdup (m.dir.s != NULL ? m.dir.s : "");
				it->status = m.status;
				it->updated = (long) time (NULL);
				if (m.ref.len > 0)
					item_add_ref (it, NULL, m.ref.s, "");
				store_save ();
				saved_id = it->id;
			}
		} else {
			TodoItem *it = store_create (m.title.s, m.body.s, m.status, norm_date, m.dir.s, m.ref.s);
			saved_id = it->id;
			if (todo_view != NULL) {
				set_expanded (todo_view, saved_id, true);
				if (!todo_view->all_days && norm_date[0] != '\0')
					snprintf (todo_view->day, sizeof todo_view->day, "%s", norm_date);
			}
		}
		if (todo_view != NULL && buffer_is_live (todo_view->bp))
			todo_render (todo_view, true);
	}

	sb_free (&m.title);
	sb_free (&m.date);
	sb_free (&m.dir);
	sb_free (&m.body);
	sb_free (&m.ref);

	if (saved_id > 0) {
		if (action == MA_SAVE_AMP)
			todo_dispatch_amp (saved_id, false);
		else if (action == MA_SAVE_DR)
			todo_dispatch_dr (saved_id);
		else
			minibuf_write ("%s TODO #%ld", m.is_edit ? "Updated" : "Created", saved_id);
		return true;
	}
	return false;
}

/*--------------------------------------------------------------------------
 * Interactive commands in *TODO* buffer
 *--------------------------------------------------------------------------*/

static bool
ensure_todo_buffer (void)
{
	if (store_changed_on_disk () || !store.loaded)
		store_load ();
	if (todo_view != NULL && buffer_is_live (todo_view->bp)) {
		buffer_switch_to (todo_view->bp, true);
		todo_render (todo_view, true);
		return true;
	}

	Buffer *bp = create_auto_buffer (TODO_BUF_NAME);
	bp->readonly = true;
	bp->nosave = true;
	bp->noundo = true;
	bp->temporary = false;
	bp->keymap = todo_map;
	free (bp->mode_label);
	bp->mode_label = xstrdup ("TODO");
	if (bp->vars == NULL)
		bp->vars = map_new ();
	map_set (bp->vars, "truncate-lines", &todo_truncate);
	buffer_set_highlighter (bp, &todo_hl_mode);

	Todo *tv = xzalloc (sizeof *tv);
	tv->bp = bp;
	tv->filter = FILTER_ALL;
	tv->all_days = false;
	date_today (tv->day);
	bp->todo = tv;
	todo_view = tv;

	buffer_switch_to (bp, true);
	todo_render (tv, false);
	return true;
}

static bool
F_todo (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return ensure_todo_buffer ();
}

static bool
F_todo_new (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	const char *dir = cur_bp != NULL ? cur_bp->dir : NULL;
	const char *day = (cur_bp != NULL && cur_bp->todo != NULL && !cur_bp->todo->all_days)
		? cur_bp->todo->day : NULL;
	return todo_open_modal (NULL, dir, day);
}

static bool
F_todo_edit (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp->todo == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (cur_bp->todo));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	return todo_open_modal (it, it->dir, it->date);
}

static bool
F_todo_toggle_detail (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	long id = current_todo_id (tv);
	if (id <= 0)
		return false;
	set_expanded (tv, id, !is_expanded (tv, id));
	todo_render (tv, true);
	return true;
}

static bool
F_todo_activate (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL || tv->nlines == 0)
		return false;
	size_t idx = line_index_at (tv, buffer_pt (cur_bp));
	const TodoLine *ln = &tv->lines[idx];
	if (ln->kind == TL_DAYNAV || ln->kind == TL_FILTER)
		return todo_follow_link (buffer_pt (cur_bp));
	if (ln->kind == TL_SECTION)
		return todo_follow_link (tv->starts[idx] + ln->link_start);
	if (ln->kind == TL_ISSUE) {
		set_expanded (tv, ln->todo_id, !is_expanded (tv, ln->todo_id));
		todo_render (tv, true);
		return true;
	}
	if (ln->kind == TL_DIR || ln->kind == TL_REF || ln->kind == TL_SESSION)
		return todo_follow_link (tv->starts[idx] + ln->link_start);
	return false;
}

static bool
F_todo_cycle_status (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL)
		return false;
	switch (it->status) {
	case TODO_OPEN:
	case TODO_BLOCKED:
		it->status = TODO_IN_PROGRESS;
		break;
	case TODO_IN_PROGRESS:
		it->status = TODO_DONE;
		break;
	default:
		it->status = TODO_OPEN;
		break;
	}
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	minibuf_write ("TODO #%ld -> %s", it->id, status_str (it->status));
	return true;
}

static bool
F_todo_toggle_blocked (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	it->status = (it->status == TODO_BLOCKED) ? TODO_OPEN : TODO_BLOCKED;
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	minibuf_write ("TODO #%ld -> %s", it->id, status_str (it->status));
	return true;
}

static bool
F_todo_toggle_postponed (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	bool postponing = (it->status != TODO_POSTPONED);
	it->status = postponing ? TODO_POSTPONED : TODO_OPEN;
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	if (postponing)
		minibuf_write ("Postponed TODO #%ld (press 5 for Postponed page)", it->id);
	else
		minibuf_write ("Restored TODO #%ld -> open", it->id);
	return true;
}

static bool
F_todo_add_ref (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	char *val = minibuf_read ("Add Fix/Ref to #%ld (file[:line], URL, or note): ", "", it->id);
	if (val == NULL)
		return funcall ("keyboard-quit");
	if (val[0] == '\0') {
		free (val);
		return false;
	}
	char *label = minibuf_read ("Optional label (RET to skip): ", "");
	item_add_ref (it, NULL, val, label != NULL ? label : "");
	store_save ();
	set_expanded (tv, it->id, true);
	todo_render (tv, true);
	minibuf_write ("Added ref to TODO #%ld", it->id);
	free (label);
	free (val);
	return true;
}

static bool
F_todo_send_amp (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	long id = current_todo_id (tv);
	if (id <= 0) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	return todo_dispatch_amp (id, false);
}

static bool
F_todo_send_amp_orb (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	long id = current_todo_id (tv);
	if (id <= 0) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	return todo_dispatch_amp (id, true);
}

static bool
F_todo_send_dr (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	long id = current_todo_id (tv);
	if (id <= 0) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	return todo_dispatch_dr (id);
}

static bool
F_todo_resume_session (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	size_t idx = line_index_at (tv, buffer_pt (cur_bp));
	TodoItem *it = store_find (tv->lines[idx].todo_id);
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	if (it->nsessions == 0) {
		minibuf_error ("TODO #%ld has no linked sessions (press `a' for Amp or `d' for Droid)", it->id);
		return false;
	}
	/* If cursor is directly on a session row, open that one; else latest. */
	size_t pick = it->nsessions - 1;
	if (tv->lines[idx].kind == TL_SESSION && tv->lines[idx].sub_idx < it->nsessions)
		pick = tv->lines[idx].sub_idx;
	else if (it->nsessions > 1) {
		StrVec names = { NULL, 0, 0 };
		StrVec anns = { NULL, 0, 0 };
		for (size_t s = it->nsessions; s-- > 0;) {
			char *lbl = xasprintf ("%s: %s", it->sessions[s].agent, it->sessions[s].id);
			sv_push (&names, lbl);
			sv_push (&anns, it->sessions[s].dir);
			free (lbl);
		}
		char *chosen = picker_read_name ("Resume session: ", &names, &anns, NULL, true, 0);
		if (chosen != NULL) {
			for (size_t i = 0; i < names.n; i++)
				if (strcmp (names.v[i], chosen) == 0) {
					pick = it->nsessions - 1 - i;
					break;
				}
		}
		sv_clear (&names);
		free (names.v);
		sv_clear (&anns);
		free (anns.v);
		if (chosen == NULL)
			return false;
		free (chosen);
	}

	const TodoSession *s = &it->sessions[pick];
	const char *dir = s->dir[0] != '\0' ? s->dir : it->dir;
	if (strcmp (s->agent, "amp") == 0)
		return open_amp_session (it->id, s->id, it->title, dir);
	if (strcmp (s->agent, "dr") == 0)
		return open_dr_session (it->id, s->id, dir);
	return false;
}

static bool
F_todo_link_session (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	char *raw = minibuf_read ("Link session ID to #%ld (T-... for Amp, UUID for Droid): ", "", it->id);
	if (raw == NULL)
		return funcall ("keyboard-quit");
	if (raw[0] == '\0') {
		free (raw);
		return false;
	}
	const char *agent = str_has_prefix (raw, "T-") ? "amp" : "dr";
	item_add_session (it, agent, raw, it->dir);
	store_save ();
	set_expanded (tv, it->id, true);
	todo_render (tv, true);
	minibuf_write ("Linked %s session %s to TODO #%ld", agent, raw, it->id);
	free (raw);
	return true;
}

static bool
F_todo_delete (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL)
		return false;
	int ans = minibuf_read_yesno ("Delete TODO #%ld (`%s')? (yes or no) ", it->id, it->title);
	if (ans <= 0)
		return false;
	long id = it->id;
	store_delete (id);
	todo_render (tv, false);
	minibuf_write ("Deleted TODO #%ld", id);
	return true;
}

static bool
F_todo_move (long dir)
{
	Todo *tv = cur_bp->todo;
	if (tv == NULL || tv->nlines == 0)
		return false;
	size_t idx = line_index_at (tv, buffer_pt (cur_bp));
	long i = (long) idx + dir;
	while (i >= 0 && (size_t) i < tv->nlines) {
		enum TodoLineKind k = tv->lines[i].kind;
		if (k == TL_ISSUE || k == TL_DIR || k == TL_REF || k == TL_SESSION) {
			buffer_goto_offset (cur_bp, tv->starts[i]);
			thisflag |= FLAG_NEED_RESYNC;
			return true;
		}
		i += dir;
	}
	return false;
}

static bool F_todo_next (long u, Args *a) { (void) u; (void) a; return F_todo_move (1); }
static bool F_todo_prev (long u, Args *a) { (void) u; (void) a; return F_todo_move (-1); }

static bool
set_filter_cmd (enum TodoFilter f)
{
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	tv->filter = f;
	todo_render (tv, false);
	return true;
}

static bool F_todo_filter_all       (long u, Args *a) { (void) u; (void) a; return set_filter_cmd (FILTER_ALL); }
static bool F_todo_filter_open      (long u, Args *a) { (void) u; (void) a; return set_filter_cmd (FILTER_OPEN); }
static bool F_todo_filter_wip       (long u, Args *a) { (void) u; (void) a; return set_filter_cmd (FILTER_WIP); }
static bool F_todo_filter_done      (long u, Args *a) { (void) u; (void) a; return set_filter_cmd (FILTER_DONE); }
static bool F_todo_filter_blocked   (long u, Args *a) { (void) u; (void) a; return set_filter_cmd (FILTER_BLOCKED); }
static bool F_todo_filter_postponed (long u, Args *a) { (void) u; (void) a; return set_filter_cmd (FILTER_POSTPONED); }

static bool
F_todo_prev_day (long uniarg, Args *args)
{
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	long step = uniarg > 0 ? uniarg : 1;
	if (tv->filter == FILTER_POSTPONED)
		tv->filter = FILTER_ALL;
	tv->all_days = false;
	date_shift (tv->day, (int) -step, tv->day);
	todo_render (tv, false);
	return true;
}

static bool
F_todo_next_day (long uniarg, Args *args)
{
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	long step = uniarg > 0 ? uniarg : 1;
	if (tv->filter == FILTER_POSTPONED)
		tv->filter = FILTER_ALL;
	tv->all_days = false;
	date_shift (tv->day, (int) step, tv->day);
	todo_render (tv, false);
	return true;
}

static bool
F_todo_today (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	if (tv->filter == FILTER_POSTPONED)
		tv->filter = FILTER_ALL;
	tv->all_days = false;
	date_today (tv->day);
	todo_render (tv, false);
	return true;
}

static bool
F_todo_toggle_view (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	if (tv->filter == FILTER_POSTPONED) {
		tv->filter = FILTER_ALL;
		tv->all_days = true;
	} else
		tv->all_days = !tv->all_days;
	todo_render (tv, true);
	minibuf_write ("TODO view: %s", tv->all_days ? "All Days Timeline" : tv->day);
	return true;
}

static bool
F_todo_schedule (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	char *raw = minibuf_read ("Schedule #%ld (YYYY-MM-DD, today, tomorrow, +Nd, or none): ",
				  it->date != NULL ? it->date : "", it->id);
	if (raw == NULL)
		return funcall ("keyboard-quit");
	char norm[12];
	if (!date_normalize (raw, it->date, norm)) {
		minibuf_error ("Invalid date `%s'", raw);
		free (raw);
		return false;
	}
	free (raw);
	free (it->date);
	it->date = xstrdup (norm);
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	minibuf_write ("Scheduled TODO #%ld -> %s", it->id, norm[0] ? norm : "backlog");
	return true;
}

static bool
pull_overdue_to_today (Todo *tv, const char *only_date)
{
	char today[12];
	date_today (today);
	long now = (long) time (NULL);
	size_t moved = 0;

	for (size_t i = 0; i < store.nitems; i++) {
		TodoItem *it = &store.items[i];
		if (it->status == TODO_DONE || it->status == TODO_POSTPONED)
			continue;
		if (it->date == NULL || it->date[0] == '\0' || strcmp (it->date, today) >= 0)
			continue;
		if (only_date != NULL && only_date[0] != '\0' && strcmp (it->date, only_date) != 0)
			continue;
		if (!item_matches_view (tv, it))
			continue;
		free (it->date);
		it->date = xstrdup (today);
		it->updated = now;
		moved++;
	}
	if (moved == 0) {
		minibuf_write ("No overdue TODOs to pull to Today");
		return false;
	}
	store_save ();
	todo_render (tv, false);
	minibuf_write ("Pulled %zu overdue TODO%s to Today (%s)",
		       moved, moved == 1 ? "" : "s", today);
	return true;
}

static bool
F_todo_pull_overdue (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	return pull_overdue_to_today (tv, NULL);
}

static bool
F_todo_move_today (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	if (lastflag & FLAG_SET_UNIARG)
		return pull_overdue_to_today (tv, NULL);
	if (tv->nlines > 0) {
		size_t idx = line_index_at (tv, buffer_pt (cur_bp));
		const TodoLine *ln = &tv->lines[idx];
		if (ln->kind == TL_SECTION && strcmp (ln->section_date, "overdue") == 0)
			return pull_overdue_to_today (tv, NULL);
		if (ln->kind == TL_SECTION && ln->is_overdue && ln->section_date[0] != '\0')
			return pull_overdue_to_today (tv, ln->section_date);
	}
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	char today[12];
	date_today (today);
	bool was_postponed = (it->status == TODO_POSTPONED);
	if (was_postponed)
		it->status = TODO_OPEN;
	free (it->date);
	it->date = xstrdup (today);
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	minibuf_write (was_postponed ? "Restored TODO #%ld to Today (%s)" : "Moved TODO #%ld to Today (%s)",
		       it->id, today);
	return true;
}

static bool
F_todo_move_earlier (long uniarg, Args *args)
{
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	long step = uniarg > 0 ? uniarg : 1;
	char today[12], prev[12];
	date_today (today);
	const char *base = (it->date != NULL && it->date[0] != '\0') ? it->date : today;
	date_shift (base, (int) -step, prev);
	free (it->date);
	it->date = xstrdup (prev);
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	minibuf_write ("Moved TODO #%ld -> %s", it->id, prev);
	return true;
}

static bool
F_todo_postpone (long uniarg, Args *args)
{
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	TodoItem *it = store_find (current_todo_id (tv));
	if (it == NULL) {
		minibuf_error ("No TODO on this line");
		return false;
	}
	long step = uniarg > 0 ? uniarg : 1;
	char today[12], next[12];
	date_today (today);
	const char *base = (it->date != NULL && it->date[0] != '\0' && strcmp (it->date, today) >= 0)
		? it->date : today;
	date_shift (base, (int) step, next);
	free (it->date);
	it->date = xstrdup (next);
	it->updated = (long) time (NULL);
	store_save ();
	todo_render (tv, true);
	minibuf_write ("Postponed TODO #%ld -> %s", it->id, next);
	return true;
}

static bool
F_todo_search (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL)
		return false;
	char *q = minibuf_read ("Filter TODOs (empty clears): ", tv->search != NULL ? tv->search : "");
	if (q == NULL)
		return funcall ("keyboard-quit");
	free (tv->search);
	tv->search = q[0] != '\0' ? q : NULL;
	if (tv->search == NULL)
		free (q);
	todo_render (tv, false);
	return true;
}

static bool
F_todo_copy (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Todo *tv = cur_bp->todo;
	if (tv == NULL || tv->nlines == 0)
		return false;
	size_t idx = line_index_at (tv, buffer_pt (cur_bp));
	const TodoLine *ln = &tv->lines[idx];
	TodoItem *it = store_find (ln->todo_id);
	if (it == NULL)
		return false;
	char *text = NULL;
	if (ln->kind == TL_REF && ln->sub_idx < it->nrefs)
		text = xstrdup (it->refs[ln->sub_idx].value);
	else if (ln->kind == TL_SESSION && ln->sub_idx < it->nsessions)
		text = xstrdup (it->sessions[ln->sub_idx].id);
	else
		text = format_todo_prompt (it);
	kill_ring_set (text, strlen (text));
	clipboard_changed ();
	minibuf_write ("Copied to clipboard");
	free (text);
	return true;
}

static bool
F_todo_reload (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp->todo == NULL)
		return false;
	store_load ();
	todo_render (cur_bp->todo, true);
	minibuf_write ("Reloaded %zu TODOs", store.nitems);
	return true;
}

static bool
F_todo_quit (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_bp->todo == NULL)
		return false;
	buffer_kill (cur_bp);
	return true;
}

void
todo_mode_init (void)
{
	lisp_func_new ("todo", F_todo, true,
		       "Open the *TODO* issue tracker buffer.");
	lisp_func_new ("todo-new", F_todo_new, true,
		       "Create a new TODO issue via the TUI dialog (supports C-x C-d voice input).");
	lisp_func_new ("todo-edit", F_todo_edit, true, "Edit the TODO at point.");
	lisp_func_new ("todo-activate", F_todo_activate, true,
		       "Toggle TODO detail, open a ref/dir, or resume an Amp/Droid session.");
	lisp_func_new ("todo-toggle-detail", F_todo_toggle_detail, true,
		       "Expand or collapse the TODO detail card at point.");
	lisp_func_new ("todo-cycle-status", F_todo_cycle_status, true,
		       "Cycle the TODO status between open, in_progress, and done.");
	lisp_func_new ("todo-toggle-blocked", F_todo_toggle_blocked, true,
		       "Toggle the TODO at point between blocked and open.");
	lisp_func_new ("todo-toggle-postponed", F_todo_toggle_postponed, true,
		       "Move the TODO at point to or from the Postponed page.");
	lisp_func_new ("todo-add-ref", F_todo_add_ref, true,
		       "Attach a file, URL, or note as a Fix/Ref on the TODO at point.");
	lisp_func_new ("todo-send-amp", F_todo_send_amp, true,
		       "Create and link an Amp thread for the TODO at point.");
	lisp_func_new ("todo-send-amp-orb", F_todo_send_amp_orb, true,
		       "Start and link an Amp Orb thread with the TODO prompt.");
	lisp_func_new ("todo-send-dr", F_todo_send_dr, true,
		       "Send the TODO at point to Droid (`dr') and auto-link its session.");
	lisp_func_new ("todo-resume-session", F_todo_resume_session, true,
		       "Resume a linked Amp or Droid session for the TODO at point.");
	lisp_func_new ("todo-link-session", F_todo_link_session, true,
		       "Manually link an Amp thread ID or Droid session UUID to the TODO at point.");
	lisp_func_new ("todo-delete", F_todo_delete, true, "Delete the TODO at point.");
	lisp_func_new ("todo-next", F_todo_next, true, "Move to the next TODO entry or link.");
	lisp_func_new ("todo-prev", F_todo_prev, true, "Move to the previous TODO entry or link.");
	lisp_func_new ("todo-filter-all", F_todo_filter_all, true, "Show all active TODOs.");
	lisp_func_new ("todo-filter-open", F_todo_filter_open, true, "Show only open TODOs.");
	lisp_func_new ("todo-filter-wip", F_todo_filter_wip, true, "Show only in-progress TODOs.");
	lisp_func_new ("todo-filter-done", F_todo_filter_done, true, "Show only done TODOs.");
	lisp_func_new ("todo-filter-blocked", F_todo_filter_blocked, true, "Show only blocked TODOs.");
	lisp_func_new ("todo-filter-postponed", F_todo_filter_postponed, true,
		       "Open the dedicated Postponed TODOs page.");
	lisp_func_new ("todo-prev-day", F_todo_prev_day, true, "View the previous day's TODOs.");
	lisp_func_new ("todo-next-day", F_todo_next_day, true, "View the next day's TODOs.");
	lisp_func_new ("todo-today", F_todo_today, true, "Jump to Today's TODO agenda.");
	lisp_func_new ("todo-toggle-view", F_todo_toggle_view, true,
		       "Toggle between single-day agenda and all-days timeline.");
	lisp_func_new ("todo-schedule", F_todo_schedule, true,
		       "Reschedule the TODO at point to a date (or backlog).");
	lisp_func_new ("todo-move-today", F_todo_move_today, true,
		       "Move the TODO at point to Today (or pull all overdue TODOs on the Overdue header or with C-u).");
	lisp_func_new ("todo-pull-overdue", F_todo_pull_overdue, true,
		       "Pull all visible overdue unfinished TODOs to Today.");
	lisp_func_new ("todo-move-earlier", F_todo_move_earlier, true,
		       "Move the TODO at point earlier by one day (or C-u N days).");
	lisp_func_new ("todo-postpone", F_todo_postpone, true,
		       "Postpone the TODO at point by one day (or C-u N days).");
	lisp_func_new ("todo-search", F_todo_search, true, "Filter TODOs by keyword.");
	lisp_func_new ("todo-copy", F_todo_copy, true, "Copy TODO prompt, ref, or session ID.");
	lisp_func_new ("todo-reload", F_todo_reload, true, "Reload TODOs from disk.");
	lisp_func_new ("todo-quit", F_todo_quit, true, "Close the *TODO* buffer.");

	todo_map = keymap_new ();
	keymap_bind (todo_map, "n", "todo-next");
	keymap_bind (todo_map, "p", "todo-prev");
	keymap_bind (todo_map, "\\RET", "todo-activate");
	keymap_bind (todo_map, "o", "todo-activate");
	keymap_bind (todo_map, "\\TAB", "todo-toggle-detail");
	keymap_bind (todo_map, "c", "todo-new");
	keymap_bind (todo_map, "+", "todo-new");
	keymap_bind (todo_map, "e", "todo-edit");
	keymap_bind (todo_map, "x", "todo-cycle-status");
	keymap_bind (todo_map, " ", "todo-cycle-status");
	keymap_bind (todo_map, "b", "todo-toggle-blocked");
	keymap_bind (todo_map, "P", "todo-toggle-postponed");
	keymap_bind (todo_map, "f", "todo-add-ref");
	keymap_bind (todo_map, "a", "todo-send-amp");
	keymap_bind (todo_map, "A", "todo-send-amp-orb");
	keymap_bind (todo_map, "d", "todo-send-dr");
	keymap_bind (todo_map, "r", "todo-resume-session");
	keymap_bind (todo_map, "l", "todo-link-session");
	keymap_bind (todo_map, "D", "todo-delete");
	keymap_bind (todo_map, "0", "todo-filter-all");
	keymap_bind (todo_map, "1", "todo-filter-open");
	keymap_bind (todo_map, "2", "todo-filter-wip");
	keymap_bind (todo_map, "3", "todo-filter-done");
	keymap_bind (todo_map, "4", "todo-filter-blocked");
	keymap_bind (todo_map, "5", "todo-filter-postponed");
	keymap_bind (todo_map, "[", "todo-prev-day");
	keymap_bind (todo_map, "]", "todo-next-day");
	keymap_bind (todo_map, ".", "todo-today");
	keymap_bind (todo_map, "v", "todo-toggle-view");
	keymap_bind (todo_map, "s", "todo-schedule");
	keymap_bind (todo_map, "t", "todo-move-today");
	keymap_bind (todo_map, "T", "todo-move-today");
	keymap_bind (todo_map, "<", "todo-move-earlier");
	keymap_bind (todo_map, ">", "todo-postpone");
	keymap_bind (todo_map, "/", "todo-search");
	keymap_bind (todo_map, "w", "todo-copy");
	keymap_bind (todo_map, "g", "todo-reload");
	keymap_bind (todo_map, "q", "todo-quit");
}
