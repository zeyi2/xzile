/* Amp mode: Amp threads listed as Dired lists files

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

/* M-x amp-tasks lists the threads that `amp threads list --json' gives,
   a page at a time, in a read-only buffer. Their live status and
   project names come from one `amp top --stream-jsonl', kept running
   while the buffer lives, which prints a snapshot of the threads it
   knows whenever they change; snapshots and the list are merged by
   thread ID. The snapshot's schema is experimental: a line that is not
   one is ignored, and a thread missing from the last one is shown as
   unknown. The list has no project, only the tree a thread was started
   in, so the project names snapshots give are remembered, for the
   thread and for the other threads of its tree.

   RET opens a thread in a terminal buffer running `amp threads
   continue ID' on a pseudo-terminal, so that Amp shows its TUI rather
   than running in execute mode, in another window. Each thread has one
   such buffer, found again by its ID. */

#include "../src/xzile.h"
#include "../src/lsp.h"

#include <ctype.h>
#include <signal.h>
#include <strings.h>
#include <sys/wait.h>

#define PAGE 100		/* Threads listed at a time. */
#define MAX_OUTPUT (64u << 20)	/* Of a list, or of a snapshot line. */
#define HEADER_LINES 4		/* Before the first thread. */
#define PROJECT_WIDTH 24	/* At most, in columns. */
#define NAME_WIDTH 40		/* Of a title in a terminal's buffer name. */
/* A sole window at least this wide is split side by side for a thread,
   so that both halves are wide enough for a TUI or the list. */
#define SPLIT_WIDTH 140

#define ALL_PROJECTS "All projects"

enum Status { ST_UNKNOWN, ST_WORKING, ST_IDLE, ST_OFFLINE, ST_OTHER };

/* A thread as `amp threads list' gives it. */
typedef struct {
	char *id, *title, *updated;
	char *tree;		/* Where it was started, a URI; or NULL. */
	char *tree_name;	/* The last part of its path, or "". */
} Listed;

/* A thread in the last snapshot of `amp top'. */
typedef struct {
	char *id, *title, *project, *status, *updated;
	bool working, connected;
} Live;

/* A thread as shown, its parts as bytes of its line. */
typedef struct {
	char *id, *title;
	enum Status status;
	bool open;		/* It has a terminal running Amp. */
	size_t status_col, status_len, project_col, project_len, age_col, age_len, title_col, title_len;
} Row;

struct Amp {
	Buffer *bp;

	/* amp threads list. */
	Listed *listed;
	size_t nlisted;
	Map *listed_ids;	/* Index + 1 in `listed', by ID. */
	bool listed_once;	/* A list has been read. */
	bool more;		/* Its last page was full. */
	Process *list_proc;
	StrBuf list_out;
	size_t list_offset, list_limit;
	char *list_error;	/* Why the last list failed, or NULL. */

	/* amp top --stream-jsonl. */
	Process *top_proc;
	StrBuf top_line;	/* A line not yet complete. */
	bool top_skip;		/* Skipping a line too long to keep. */
	char *top_noise;	/* Its last line that was not a snapshot. */
	char *top_error;	/* Why it stopped, or NULL. */
	bool top_seen;		/* A snapshot has come since it started. */
	bool reconnecting;
	Live *live;
	size_t nlive;
	Map *live_ids;		/* Index + 1 in `live', by ID. */
	Map *projects;		/* Names snapshots gave, by thread ID, */
	Map *tree_projects;	/* and by tree; owned. */

	char *filter;		/* The project shown, or NULL for all. */
	Row *rows;
	size_t nrows;
	char *text;		/* As shown. */
	size_t footer_line;	/* The line saying + lists more, or 0. */
};

static Amp *tasks;
static Binding *amp_map;

/* truncate-lines, set in the buffer alone: set_variable would set it
   in every buffer. */
static VarEntry truncate_lines = { (char *) "truncate-lines", (char *) "nil", (char *) "t", true, (char *) "" };


/* Utilities. */

/* A copy of `s' that can be put on a line, with control characters as
   spaces; NULL if `s' is. */
static char *
clean_dup (const char *s)
{
	if (s == NULL)
		return NULL;
	char *c = xstrdup (s);
	for (char *p = c; *p != '\0'; p++)
		if ((unsigned char) *p < 0x20 || *p == 0x7f)
			*p = ' ';
	return c;
}

static const char *
json_field (const Json *obj, const char *key)
{
	return json_string (json_get (obj, key));
}

/* Whether `id' is a thread ID to give Amp as an argument: one that
   cannot be taken for an option. */
static bool
valid_id (const char *id)
{
	if (id == NULL || *id == '\0' || *id == '-')
		return false;
	for (const char *s = id; *s != '\0'; s++)
		if (!isalnum ((unsigned char) *s) && *s != '-' && *s != '_')
			return false;
	return true;
}

static size_t
text_width (const char *s, size_t len)
{
	size_t w = 0;
	for (size_t i = 0; i < len;) {
		size_t n;
		int cw = utf8_char_display_width (utf8_decode (s, len, i, &n));
		w += cw > 0 ? (size_t) cw : 0;
		i += n > 0 ? n : 1;
	}
	return w;
}

/* Add `s' to `sb' cut to `width' columns, and padded to them if `pad'. */
static void
add_cut (StrBuf *sb, const char *s, size_t width, bool pad)
{
	size_t len = strlen (s), w = 0, i = 0;
	while (i < len) {
		size_t n;
		int cw = utf8_char_display_width (utf8_decode (s, len, i, &n));
		size_t c = cw > 0 ? (size_t) cw : 0;
		if (n == 0)
			n = 1;
		if (w + c > width)
			break;
		w += c;
		i += n;
	}
	sb_addn (sb, s, i);
	for (; pad && w < width; w++)
		sb_addc (sb, ' ');
}

/* Seconds since the epoch of a UTC time such as
   "2026-11-15T11:04:50.961Z"; false if it is not one. */
static bool
parse_time (const char *s, int64_t *out)
{
	int y, mo, d, h, mi, sec;
	if (s == NULL || sscanf (s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6 ||
	    mo < 1 || mo > 12 || d < 1 || d > 31)
		return false;
	/* Days from 1970-01-01 of the proleptic Gregorian calendar. */
	int64_t yy = y - (mo <= 2);
	int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
	int64_t yoe = yy - era * 400;
	int64_t doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
	*out = days * 86400 + h * 3600 + mi * 60 + sec;
	return true;
}

/* How long ago `secs' seconds is, as "now", "5m", "3h", "2d", "6w" or
   "1y". */
static void
format_age (int64_t secs, char *buf, size_t size)
{
	if (secs < 60)
		snprintf (buf, size, "now");
	else if (secs < 3600)
		snprintf (buf, size, "%ldm", (long) (secs / 60));
	else if (secs < 86400)
		snprintf (buf, size, "%ldh", (long) (secs / 3600));
	else if (secs < 14 * 86400)
		snprintf (buf, size, "%ldd", (long) (secs / 86400));
	else if (secs < 365 * 86400)
		snprintf (buf, size, "%ldw", (long) (secs / (7 * 86400)));
	else
		snprintf (buf, size, "%ldy", (long) (secs / (365 * 86400)));
}

/* Whether a status from `amp top' says how long a thread has been
   idle, as "54m" does, rather than what it is doing. */
static bool
is_age (const char *s)
{
	size_t i = 0;
	while (isdigit ((unsigned char) s[i]))
		i++;
	if (i == 0 || s[i] == '\0')
		return false;
	for (; s[i] != '\0'; i++)
		if (!isalpha ((unsigned char) s[i]))
			return false;
	return true;
}

/* Set `key' to a copy of `val' in `m', which owns its values. */
static void
remember (Map *m, const char *key, const char *val)
{
	char *old = map_get (m, key);
	if (old != NULL && strcmp (old, val) == 0)
		return;
	free (old);
	map_set (m, key, xstrdup (val));
}

/* The last part of the path of the URI `tree', or "". */
static char *
tree_name (const char *tree)
{
	if (tree == NULL)
		return xstrdup ("");
	char *path = lsp_uri_to_path (tree);
	if (path == NULL)
		path = xstrdup (tree);
	size_t n = strlen (path);
	while (n > 1 && path[n - 1] == '/')
		path[--n] = '\0';
	const char *slash = strrchr (path, '/');
	char *name = clean_dup (slash != NULL && slash[1] != '\0' ? slash + 1 : path);
	free (path);
	return name;
}

/* The program amp-program names, or NULL. */
static char *
find_amp (void)
{
	const char *name = get_variable ("amp-program");
	if (name == NULL || *name == '\0' || strcmp (name, "nil") == 0)
		return NULL;
	char *path = strchr (name, '/') != NULL ? expand_path (name) : xstrdup (name);
	char *found = path != NULL ? process_find_program (path) : NULL;
	free (path);
	return found;
}

/* Like find_amp, saying why if it is not found. */
static char *
find_amp_or_say (void)
{
	char *amp = find_amp ();
	if (amp == NULL) {
		const char *name = get_variable ("amp-program");
		if (name == NULL || *name == '\0' || strcmp (name, "nil") == 0)
			minibuf_error ("amp-program is nil; set it to the Amp CLI");
		else
			minibuf_error ("Cannot find %s, the Amp CLI; install it or set amp-program", name);
	}
	return amp;
}

/* The first line said in `s', the likeliest to say why a program
   failed, or NULL. */
static char *
first_line (const char *s, size_t len)
{
	for (size_t i = 0; i < len;) {
		size_t end = i;
		while (end < len && s[end] != '\n')
			end++;
		size_t a = i, b = end;
		while (a < b && isspace ((unsigned char) s[a]))
			a++;
		while (b > a && isspace ((unsigned char) s[b - 1]))
			b--;
		if (b > a) {
			char *line = xstrndup (s + a, MIN (b - a, (size_t) 200));
			char *clean = clean_dup (line);
			free (line);
			return clean;
		}
		i = end + 1;
	}
	return NULL;
}

/* What a program's exit status says, as "exited with code 1". */
static char *
describe_exit (int status)
{
	if (WIFEXITED (status))
		return xasprintf ("exited with code %d", WEXITSTATUS (status));
	return xasprintf ("was killed by signal %d", WIFSIGNALED (status) ? WTERMSIG (status) : 0);
}


/* The threads. */

static void
listed_clear (Listed *v, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		free (v[i].id);
		free (v[i].title);
		free (v[i].updated);
		free (v[i].tree);
		free (v[i].tree_name);
	}
	free (v);
}

static void
live_clear (Amp *a)
{
	for (size_t i = 0; i < a->nlive; i++) {
		Live *l = &a->live[i];
		free (l->id);
		free (l->title);
		free (l->project);
		free (l->status);
		free (l->updated);
	}
	free (a->live);
	a->live = NULL;
	a->nlive = 0;
	map_free (a->live_ids, NULL);
	a->live_ids = map_new ();
}

static void
rows_clear (Amp *a)
{
	for (size_t i = 0; i < a->nrows; i++) {
		free (a->rows[i].id);
		free (a->rows[i].title);
	}
	free (a->rows);
	a->rows = NULL;
	a->nrows = 0;
}

static Listed *
listed_get (const Amp *a, const char *id)
{
	size_t i = (size_t) (uintptr_t) map_get (a->listed_ids, id);
	return i > 0 ? &a->listed[i - 1] : NULL;
}

static Live *
live_get (const Amp *a, const char *id)
{
	size_t i = (size_t) (uintptr_t) map_get (a->live_ids, id);
	return i > 0 ? &a->live[i - 1] : NULL;
}

/* The JSON value in `len' bytes of output, which may have lines from
   the program's standard error before or after it: from the first line
   that starts with `open' to the last that ends with `close'. */
static Json *
parse_output (const char *s, size_t len, char open, char close)
{
	const char *err;
	Json *j = json_parse (s, len, &err);
	if (j != NULL || len == 0)
		return j;
	size_t start = len, end = 0;
	for (size_t i = 0; i < len && start == len; i++)
		if (s[i] == open && (i == 0 || s[i - 1] == '\n'))
			start = i;
	for (size_t i = len; i > start && end == 0; i--)
		if (s[i - 1] == close && (i == len || s[i] == '\n' || s[i] == '\r'))
			end = i;
	return start < end ? json_parse (s + start, end - start, &err) : NULL;
}

/* Read the threads in the output of `amp threads list --json', adding
   them to those of `a' (or replacing them, if `replace'); false if it
   is not a list. */
static bool
read_list (Amp *a, const char *s, size_t len, bool replace, size_t *count)
{
	Json *j = parse_output (s, len, '[', ']');
	if (j == NULL || j->type != JSON_ARRAY) {
		json_free (j);
		return false;
	}
	if (replace) {
		listed_clear (a->listed, a->nlisted);
		a->listed = NULL;
		a->nlisted = 0;
		map_free (a->listed_ids, NULL);
		a->listed_ids = map_new ();
	}
	a->listed = xrealloc (a->listed, (a->nlisted + j->n + 1) * sizeof *a->listed);
	*count = j->n;
	for (size_t i = 0; i < j->n; i++) {
		const Json *t = j->items[i];
		const char *id = json_field (t, "id");
		if (!valid_id (id) || map_get (a->listed_ids, id) != NULL)
			continue;
		Listed *l = &a->listed[a->nlisted++];
		l->id = xstrdup (id);
		l->title = clean_dup (json_field (t, "title"));
		l->updated = clean_dup (json_field (t, "updated"));
		l->tree = xstrdup_or_null (json_field (t, "tree"));
		l->tree_name = tree_name (l->tree);
		map_set (a->listed_ids, id, (void *) (uintptr_t) a->nlisted);
	}
	json_free (j);
	return true;
}

/* Take a line of `amp top --stream-jsonl'; false if it is not a
   snapshot of the threads. */
static bool
read_snapshot (Amp *a, const char *s, size_t len)
{
	const char *err;
	Json *j = json_parse (s, len, &err);
	const Json *threads = json_get (j, "threads");
	if (threads == NULL || threads->type != JSON_ARRAY) {
		json_free (j);
		return false;
	}
	live_clear (a);
	a->live = xzalloc ((threads->n + 1) * sizeof *a->live);
	for (size_t i = 0; i < threads->n; i++) {
		const Json *t = threads->items[i];
		const char *id = json_field (t, "id");
		if (!valid_id (id) || map_get (a->live_ids, id) != NULL)
			continue;
		Live *l = &a->live[a->nlive++];
		l->id = xstrdup (id);
		l->title = clean_dup (json_field (t, "title"));
		l->project = clean_dup (json_field (t, "project"));
		l->status = clean_dup (json_field (t, "status"));
		l->updated = clean_dup (json_field (t, "updatedAt"));
		l->working = json_true (json_get (t, "working"));
		l->connected = json_true (json_get (t, "executorConnected"));
		map_set (a->live_ids, id, (void *) (uintptr_t) a->nlive);
		if (l->project != NULL && *l->project != '\0')
			remember (a->projects, id, l->project);
	}
	a->reconnecting = json_true (json_get (j, "reconnecting"));
	a->top_seen = true;
	json_free (j);
	return true;
}

/* Remember the project of each tree a snapshot named a project for. */
static void
learn_tree_projects (Amp *a)
{
	for (size_t i = 0; i < a->nlisted; i++) {
		const Listed *l = &a->listed[i];
		const char *project = map_get (a->projects, l->id);
		if (l->tree != NULL && project != NULL)
			remember (a->tree_projects, l->tree, project);
	}
}

/* The project of a thread: as `amp top' names it, for the thread or
   others of its tree, or else the last part of its tree. */
static const char *
project_of (const Amp *a, const char *id, const Listed *l, const Live *lv)
{
	if (lv != NULL && lv->project != NULL && *lv->project != '\0')
		return lv->project;
	const char *p = map_get (a->projects, id);
	if (p == NULL && l != NULL && l->tree != NULL)
		p = map_get (a->tree_projects, l->tree);
	if (p == NULL && l != NULL)
		p = l->tree_name;
	return p != NULL ? p : "";
}

static enum Status
status_of (const Live *l, const char **text)
{
	if (l == NULL) {
		*text = "unknown";
		return ST_UNKNOWN;
	}
	if (l->working || str_eq (l->status, "working")) {
		*text = "working";
		return ST_WORKING;
	}
	if (l->status != NULL && *l->status != '\0' && !is_age (l->status)) {
		*text = l->status;
		return ST_OTHER;
	}
	*text = l->connected ? "idle" : "offline";
	return l->connected ? ST_IDLE : ST_OFFLINE;
}

/* The terminal running Amp for the thread `id', or NULL. */
static Buffer *
task_terminal (const char *id)
{
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp->amp_thread != NULL && strcmp (bp->amp_thread, id) == 0)
			return bp;
	return NULL;
}

/* A thread as it is to be shown. */
typedef struct {
	const char *id, *title, *project, *status;
	enum Status st;
	bool timed;
	int64_t when;
} View;

static void
view_of (const Amp *a, const char *id, const Listed *l, const Live *lv, View *v)
{
	v->id = id;
	v->title = lv != NULL && lv->title != NULL && *lv->title != '\0' ? lv->title
		: l != NULL && l->title != NULL ? l->title : "";
	v->project = project_of (a, id, l, lv);
	v->st = status_of (lv, &v->status);
	int64_t t;
	v->timed = false;
	if (l != NULL && parse_time (l->updated, &t)) {
		v->when = t;
		v->timed = true;
	}
	if (lv != NULL && parse_time (lv->updated, &t) && (!v->timed || t > v->when)) {
		v->when = t;
		v->timed = true;
	}
}

static int
view_newer (const void *p, const void *q)
{
	const View *a = p, *b = q;
	if (a->timed != b->timed)
		return a->timed ? -1 : 1;
	return a->when > b->when ? -1 : a->when < b->when;
}

/* All the threads known, in the order shown: those `amp top' knows of
   that were not listed (new ones, most likely), newest first, then
   those listed, in their order. */
static View *
all_views (const Amp *a, size_t *n)
{
	View *v = xmalloc ((a->nlisted + a->nlive + 1) * sizeof *v);
	size_t k = 0;
	for (size_t i = 0; i < a->nlive; i++)
		if (listed_get (a, a->live[i].id) == NULL)
			view_of (a, a->live[i].id, NULL, &a->live[i], &v[k++]);
	qsort (v, k, sizeof *v, view_newer);
	for (size_t i = 0; i < a->nlisted; i++)
		view_of (a, a->listed[i].id, &a->listed[i], live_get (a, a->listed[i].id), &v[k++]);
	*n = k;
	return v;
}


/* The listing. */

/* What the header says of `amp top'. */
static char *
live_state (const Amp *a)
{
	if (a->top_proc == NULL)
		return xasprintf ("status unknown: %s; g restarts it",
				  a->top_error != NULL ? a->top_error : "amp top is not running");
	if (!a->top_seen)
		return xstrdup ("connecting...");
	return xstrdup (a->reconnecting ? "reconnecting..." : "live");
}

static char *
make_listing (Amp *a, Row **rows_out, size_t *nrows_out, size_t **starts_out, size_t *nlines_out)
{
	learn_tree_projects (a);
	size_t nall;
	View *all = all_views (a, &nall);
	View *v = xmalloc ((nall + 1) * sizeof *v);
	size_t n = 0, working = 0, idle = 0;
	for (size_t i = 0; i < nall; i++)
		if (a->filter == NULL || strcmp (all[i].project, a->filter) == 0) {
			v[n++] = all[i];
			working += all[i].st == ST_WORKING;
			idle += all[i].st == ST_IDLE;
		}

	size_t sw = strlen ("STATUS"), pw = strlen ("PROJECT"), aw = strlen ("UPDATED");
	for (size_t i = 0; i < n; i++) {
		sw = MAX (sw, text_width (v[i].status, strlen (v[i].status)));
		pw = MAX (pw, MIN (text_width (v[i].project, strlen (v[i].project)), (size_t) PROJECT_WIDTH));
	}

	StrBuf sb;
	sb_init (&sb);
	size_t cap = n + HEADER_LINES + 4, nlines = 0;
	size_t *starts = xmalloc (cap * sizeof *starts);
#define NEW_LINE() (starts[nlines++] = sb.len)

	char *state = live_state (a);
	NEW_LINE ();
	if (!a->listed_once && a->list_error != NULL)
		sb_addf (&sb, "  Amp tasks: cannot list threads: %s", a->list_error);
	else {
		sb_add (&sb, "  Amp tasks");
		if (a->filter != NULL)
			sb_addf (&sb, " in %s", a->filter);
		sb_add (&sb, ": ");
		if (!a->listed_once && a->list_proc != NULL && n == 0)
			sb_add (&sb, "listing threads...");
		else {
			if (a->filter != NULL)
				sb_addf (&sb, "%zu of %zu thread%s", n, nall, nall == 1 ? "" : "s");
			else
				sb_addf (&sb, "%zu thread%s", n, n == 1 ? "" : "s");
			if (working > 0)
				sb_addf (&sb, ", %zu working", working);
			if (idle > 0)
				sb_addf (&sb, ", %zu idle", idle);
		}
		sb_addf (&sb, " (%s)", state);
	}
	free (state);
	sb_addc (&sb, '\n');

	NEW_LINE ();
	if (a->listed_once && a->list_error != NULL)
		sb_addf (&sb, "  Cannot list threads: %s; g tries again", a->list_error);
	else if (a->listed_once && a->list_proc != NULL)
		sb_add (&sb, "  Listing threads...");
	else
		sb_add (&sb, "  RET opens a thread, C-o shows it, / picks a project, g refreshes, q quits");
	sb_addc (&sb, '\n');
	NEW_LINE ();
	sb_addc (&sb, '\n');

	NEW_LINE ();
	if (n == 0) {
		if (a->filter != NULL)
			sb_addf (&sb, "  No threads in %s; / shows the others", a->filter);
		else if (a->listed_once)
			sb_add (&sb, "  No threads");
	} else {
		sb_add (&sb, "  ");
		add_cut (&sb, "STATUS", sw, true);
		sb_add (&sb, "  ");
		add_cut (&sb, "PROJECT", pw, true);
		sb_add (&sb, "  ");
		add_cut (&sb, "UPDATED", aw, true);
		sb_add (&sb, "  TITLE");
	}
	sb_addc (&sb, '\n');

	Row *rows = xzalloc ((n + 1) * sizeof *rows);
	int64_t now = (int64_t) time (NULL);
	for (size_t i = 0; i < n; i++) {
		Row *r = &rows[i];
		size_t lo = NEW_LINE ();
		Buffer *term = task_terminal (v[i].id);
		r->id = xstrdup (v[i].id);
		r->title = xstrdup (v[i].title);
		r->status = v[i].st;
		r->open = term != NULL && shell_process_alive (term);
		sb_add (&sb, r->open ? "> " : "  ");
		r->status_col = sb.len - lo;
		r->status_len = strlen (v[i].status);
		add_cut (&sb, v[i].status, sw, true);
		sb_add (&sb, "  ");
		r->project_col = sb.len - lo;
		add_cut (&sb, *v[i].project != '\0' ? v[i].project : "-", pw, false);
		r->project_len = sb.len - lo - r->project_col;
		for (size_t w = text_width (sb.s + lo + r->project_col, r->project_len); w < pw; w++)
			sb_addc (&sb, ' ');
		sb_add (&sb, "  ");
		char age[32];
		if (v[i].timed)
			format_age (now - v[i].when, age, sizeof age);
		else
			snprintf (age, sizeof age, "-");
		r->age_col = sb.len - lo;
		r->age_len = strlen (age);
		add_cut (&sb, age, aw, true);
		sb_add (&sb, "  ");
		r->title_col = sb.len - lo;
		r->title_len = strlen (v[i].title);
		sb_add (&sb, v[i].title);
		sb_addc (&sb, '\n');
	}
	a->footer_line = 0;
	if (a->more) {
		NEW_LINE ();
		sb_addc (&sb, '\n');
		a->footer_line = nlines;
		NEW_LINE ();
		sb_addf (&sb, "  + lists %d more", PAGE);
		sb_addc (&sb, '\n');
	}
#undef NEW_LINE
	/* The line after the last newline. */
	starts[nlines] = sb.len;

	free (v);
	free (all);
	*rows_out = rows;
	*nrows_out = n;
	*starts_out = starts;
	*nlines_out = nlines;
	return sb_take (&sb);
}

/* Where a window's point, or the buffer's, was: on the thread `id',
   `col' bytes after its title if `in_title', else on line `line'. */
typedef struct {
	Marker *m;		/* A window's point, or NULL for the buffer's. */
	char *id;
	size_t line, col;
	bool in_title;
} Place;

static void
note_place (const Amp *a, size_t o, Marker *m, Place *pl)
{
	Buffer *bp = a->bp;
	pl->m = m;
	pl->line = buffer_offset_to_line (bp, o);
	pl->col = o - buffer_start_of_line (bp, o);
	pl->id = NULL;
	pl->in_title = false;
	if (pl->line >= HEADER_LINES && pl->line - HEADER_LINES < a->nrows) {
		const Row *r = &a->rows[pl->line - HEADER_LINES];
		pl->id = xstrdup (r->id);
		if (pl->col >= r->title_col) {
			pl->in_title = true;
			pl->col -= r->title_col;
		}
	}
}

/* The offset of `pl' in the new listing, `had_rows' if the old one had
   any. */
static size_t
place_offset (const Amp *a, const Place *pl, const size_t *starts, size_t nlines, bool had_rows)
{
	size_t line = pl->line, col = pl->col;
	bool on_row = false;
	for (size_t i = 0; pl->id != NULL && i < a->nrows && !on_row; i++)
		if (strcmp (a->rows[i].id, pl->id) == 0) {
			line = HEADER_LINES + i;
			on_row = true;
			if (pl->in_title)
				col += a->rows[i].title_col;
		}
	if (!on_row && a->nrows > 0 && ((pl->id != NULL || !had_rows) || line >= HEADER_LINES + a->nrows)) {
		/* Its thread is gone, or the threads have come: the nearest. */
		if (pl->id != NULL || line >= HEADER_LINES)
			line = MIN (MAX (line, (size_t) HEADER_LINES), HEADER_LINES + a->nrows - 1);
		else
			line = HEADER_LINES;
		col = a->rows[line - HEADER_LINES].title_col;
	}
	line = MIN (line, nlines > 0 ? nlines - 1 : 0);
	size_t len = starts[line + 1] - starts[line];
	if (len > 0 && line + 1 < nlines)
		len--;		/* The newline. */
	return starts[line] + MIN (col, len);
}

/* Show what is known of the threads in the listing of `a', keeping each
   window's point on the thread it was on. */
static void
render (Amp *a)
{
	Buffer *bp = a->bp;
	Row *rows;
	size_t nrows, *starts, nlines;
	char *text = make_listing (a, &rows, &nrows, &starts, &nlines);
	if (a->text != NULL && strcmp (a->text, text) == 0) {
		rows_clear (a);
		a->rows = rows;
		a->nrows = nrows;
		free (starts);
		free (text);
		return;
	}

	size_t nplaces = 1;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		nplaces++;
	Place *places = xmalloc (nplaces * sizeof *places);
	size_t k = 0;
	note_place (a, buffer_pt (bp), NULL, &places[k++]);
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (wp->bp == bp && wp != cur_wp && wp->saved_pt != NULL)
			note_place (a, wp->saved_pt->o, wp->saved_pt, &places[k++]);

	bool had_rows = a->nrows > 0;
	rows_clear (a);
	a->rows = rows;
	a->nrows = nrows;
	free (a->text);
	a->text = text;

	bp->readonly = false;
	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_cstr (text));
	bp->readonly = true;
	bp->modified = false;

	for (size_t i = 0; i < k; i++) {
		size_t o = place_offset (a, &places[i], starts, nlines, had_rows);
		if (places[i].m != NULL)
			places[i].m->o = o;
		else {
			buffer_goto_offset (bp, o);
			bp->goalc = buffer_calculate_goalc (bp, o);
		}
		free (places[i].id);
	}
	free (places);
	free (starts);
	thisflag |= FLAG_NEED_RESYNC;
}

static int
amp_scan_line (const Mode *mode, Buffer *bp, size_t line_idx, size_t start_o, size_t len, int start_state,
	       const char **face_names)
{
	(void) mode;
	(void) start_o;
	(void) start_state;
	for (size_t i = 0; i < len; i++)
		face_names[i] = NULL;
	Amp *a = bp->amp;
	if (a == NULL)
		return SYNTAX_STATE_NORMAL;
#define PAINT(from, n, face) \
	for (size_t i_ = (from); i_ < MIN (len, (size_t) (from) + (n)); i_++) \
		face_names[i_] = (face)

	if (line_idx == 0)
		PAINT (2, len, a->list_error != NULL && !a->listed_once ? FACE_ERROR : FACE_FONT_LOCK_TYPE);
	else if (line_idx == 1)
		PAINT (2, len, a->list_error != NULL ? FACE_ERROR : FACE_FONT_LOCK_COMMENT);
	else if (line_idx == HEADER_LINES - 1 || (a->footer_line != 0 && line_idx == a->footer_line))
		PAINT (2, len, FACE_FONT_LOCK_COMMENT);
	else if (line_idx >= HEADER_LINES && line_idx - HEADER_LINES < a->nrows) {
		const Row *r = &a->rows[line_idx - HEADER_LINES];
		static const char *const status_faces[] = {
			[ST_UNKNOWN] = FACE_FONT_LOCK_COMMENT,
			[ST_WORKING] = FACE_SUCCESS,
			[ST_IDLE] = FACE_FONT_LOCK_FUNCTION_NAME,
			[ST_OFFLINE] = FACE_FONT_LOCK_COMMENT,
			[ST_OTHER] = FACE_WARNING,
		};
		if (r->open)
			PAINT (0, 1, FACE_FONT_LOCK_KEYWORD);
		PAINT (r->status_col, r->status_len, status_faces[r->status]);
		PAINT (r->project_col, r->project_len, FACE_FONT_LOCK_CONSTANT);
		PAINT (r->age_col, r->age_len, FACE_FONT_LOCK_COMMENT);
	}
#undef PAINT
	return SYNTAX_STATE_NORMAL;
}

static const Mode amp_mode = { "Amp", amp_scan_line, NULL, NULL, 0 };


/* Running amp. */

static void
list_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	Amp *a = owner;
	if (a->list_out.len + len <= MAX_OUTPUT)
		sb_addn (&a->list_out, data, len);
}

static void
list_exit (Process *p, int status, void *owner)
{
	Amp *a = owner;
	a->list_proc = NULL;
	process_free (p);
	const char *out = a->list_out.s != NULL ? a->list_out.s : "";
	size_t count = 0;
	free (a->list_error);
	a->list_error = NULL;
	if (WIFEXITED (status) && WEXITSTATUS (status) == 0 &&
	    read_list (a, out, a->list_out.len, a->list_offset == 0, &count)) {
		a->listed_once = true;
		a->more = count >= a->list_limit;
	} else {
		char *why = first_line (out, a->list_out.len);
		char *how = describe_exit (status);
		a->list_error = why != NULL && !(WIFEXITED (status) && WEXITSTATUS (status) == 0) ? why
			: why != NULL ? xasprintf ("amp printed what is not a list: %s", why)
			: xasprintf ("amp %s", how);
		if (a->list_error != why)
			free (why);
		free (how);
	}
	sb_free (&a->list_out);
	sb_init (&a->list_out);
	render (a);
}

/* List `limit' threads from `offset', replacing those listed if
   `offset' is 0, else adding to them. */
static void
start_list (Amp *a, size_t offset, size_t limit)
{
	process_free (a->list_proc);
	a->list_proc = NULL;
	sb_free (&a->list_out);
	sb_init (&a->list_out);
	free (a->list_error);
	a->list_error = NULL;
	char *amp = find_amp ();
	if (amp == NULL) {
		a->list_error = xstrdup ("the Amp CLI is not found; set amp-program");
		return;
	}
	char lim[32], off[32];
	snprintf (lim, sizeof lim, "%zu", limit);
	snprintf (off, sizeof off, "%zu", offset);
	const char *argv[] = { amp, "threads", "list", "--json", "--limit", lim, "--offset", off, NULL };
	if (offset == 0)
		argv[6] = NULL;
	a->list_offset = offset;
	a->list_limit = limit;
	a->list_proc = process_start (argv, NULL, a->bp->dir, false, 0, 0, NULL, list_output, list_exit, a);
	if (a->list_proc == NULL)
		a->list_error = xasprintf ("cannot run %s", amp);
	else
		process_set_background (a->list_proc);
	free (amp);
}

/* List again the threads listed, in as many pages as they took. */
static void
relist (Amp *a)
{
	size_t pages = MAX ((a->nlisted + PAGE - 1) / PAGE, (size_t) 1);
	start_list (a, 0, pages * PAGE);
}

static void
top_take_line (Amp *a, const char *s, size_t len)
{
	while (len > 0 && (s[len - 1] == '\r' || isspace ((unsigned char) s[len - 1])))
		len--;
	if (len == 0)
		return;
	if (!read_snapshot (a, s, len)) {
		free (a->top_noise);
		a->top_noise = first_line (s, len);
	}
}

static void
top_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	Amp *a = owner;
	bool any = false;
	for (size_t i = 0; i < len;) {
		const char *nl = memchr (data + i, '\n', len - i);
		size_t n = nl != NULL ? (size_t) (nl - (data + i)) : len - i;
		if (!a->top_skip) {
			if (a->top_line.len + n > MAX_OUTPUT) {
				/* Too long to be a snapshot worth waiting for. */
				a->top_skip = true;
				sb_free (&a->top_line);
				sb_init (&a->top_line);
			} else
				sb_addn (&a->top_line, data + i, n);
		}
		if (nl == NULL)
			break;
		if (!a->top_skip && a->top_line.len > 0) {
			top_take_line (a, a->top_line.s, a->top_line.len);
			any = true;
		}
		a->top_skip = false;
		sb_free (&a->top_line);
		sb_init (&a->top_line);
		i += n + 1;
	}
	if (any)
		render (a);
}

static void
top_exit (Process *p, int status, void *owner)
{
	Amp *a = owner;
	a->top_proc = NULL;
	process_free (p);
	if (!a->top_skip && a->top_line.len > 0)
		top_take_line (a, a->top_line.s, a->top_line.len);
	sb_free (&a->top_line);
	sb_init (&a->top_line);
	char *how = describe_exit (status);
	free (a->top_error);
	a->top_error = a->top_noise != NULL ? xasprintf ("amp top %s: %s", how, a->top_noise)
		: xasprintf ("amp top %s", how);
	free (how);
	live_clear (a);
	a->reconnecting = false;
	render (a);
}

/* Start the one `amp top' of the editor, unless it runs. */
static void
start_top (Amp *a)
{
	if (a->top_proc != NULL)
		return;
	char *amp = find_amp ();
	free (a->top_error);
	a->top_error = NULL;
	free (a->top_noise);
	a->top_noise = NULL;
	a->top_seen = false;
	a->top_skip = false;
	sb_free (&a->top_line);
	sb_init (&a->top_line);
	if (amp == NULL) {
		a->top_error = xstrdup ("the Amp CLI is not found; set amp-program");
		return;
	}
	const char *argv[] = { amp, "top", "--stream-jsonl", NULL };
	a->top_proc = process_start (argv, NULL, a->bp->dir, false, 0, 0, NULL, top_output, top_exit, a);
	if (a->top_proc == NULL)
		a->top_error = xasprintf ("cannot run %s", amp);
	else
		process_set_background (a->top_proc);
	free (amp);
}

void
amp_free (Buffer *bp)
{
	if (bp->amp_thread != NULL) {
		free (bp->amp_thread);
		bp->amp_thread = NULL;
		if (tasks != NULL && tasks->bp != bp)
			render (tasks);
	}
	Amp *a = bp->amp;
	if (a == NULL)
		return;
	process_free (a->list_proc);
	process_free (a->top_proc);
	sb_free (&a->list_out);
	sb_free (&a->top_line);
	listed_clear (a->listed, a->nlisted);
	map_free (a->listed_ids, NULL);
	live_clear (a);
	map_free (a->live_ids, NULL);
	map_free (a->projects, free);
	map_free (a->tree_projects, free);
	rows_clear (a);
	free (a->list_error);
	free (a->top_noise);
	free (a->top_error);
	free (a->filter);
	free (a->text);
	free (a);
	bp->amp = NULL;
	if (tasks == a)
		tasks = NULL;
}

void
amp_sessions_changed (void)
{
	if (tasks != NULL)
		render (tasks);
}


/* Opening threads. */

/* The window to show the terminal `term' (NULL if there is none yet)
   of a thread chosen in the window `from': one showing it already, or
   another thread, else another window, one not showing the list if
   possible. A sole window is split: side by side if it is wide, else
   one above the other. */
static Window *
task_window (Window *from, const Buffer *term)
{
	for (Window *wp = head_wp; term != NULL && wp != NULL; wp = wp->next)
		if (wp != from && wp->bp == term && find_leaf_for (wp) != NULL)
			return wp;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (wp != from && wp->bp->amp_thread != NULL && find_leaf_for (wp) != NULL)
			return wp;
	Window *other = NULL;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (wp != from && find_leaf_for (wp) != NULL && (other == NULL || other->bp == from->bp))
			other = wp;
	if (other != NULL)
		return other;
	if (funcall (from->fwidth >= SPLIT_WIDTH ? "split-window-right" : "split-window"))
		return from->next;
	return from;
}

/* The name of a terminal for the thread `title' (or `id'). */
static char *
terminal_name (const char *id, const char *title)
{
	StrBuf sb;
	sb_init (&sb);
	sb_add (&sb, "*amp: ");
	if (*title != '\0') {
		add_cut (&sb, title, NAME_WIDTH, false);
		while (sb.len > 0 && sb.s[sb.len - 1] == ' ')
			sb.s[--sb.len] = '\0';
	} else
		sb_add (&sb, id);
	sb_addc (&sb, '*');
	return sb_take (&sb);
}

/* Where to run Amp for the thread `id': the directory it was started
   in, if it is here, else that of the list. */
static char *
task_dir (const char *id)
{
	const Listed *l = tasks != NULL ? listed_get (tasks, id) : NULL;
	char *path = l != NULL && l->tree != NULL ? lsp_uri_to_path (l->tree) : NULL;
	if (path != NULL && file_is_dir (path))
		return path;
	free (path);
	return tasks != NULL ? xstrdup (tasks->bp->dir) : NULL;
}

/* Show the thread `id' in another window, in the terminal running Amp
   for it, started if it has none or Amp has exited there; select that
   window if `select'. */
static bool
open_task (const char *id, const char *title, bool select)
{
	char *amp = find_amp_or_say ();
	if (amp == NULL)
		return false;
	Window *from = cur_wp;
	Buffer *term = task_terminal (id);
	Window *wp = task_window (from, term);
	if (wp != cur_wp)
		window_set_current (wp);
	bool ok = true;
	if (term != NULL && shell_process_alive (term))
		buffer_switch_to (term, true);
	else {
		char *name = terminal_name (id, title);
		/* On a pseudo-terminal: on a pipe, Amp would run in execute
		   mode rather than show its TUI. */
		const char *argv[] = { amp, "threads", "continue", id, NULL };
		char *dir = task_dir (id);
		Buffer *bp = terminal_start (term, name, argv, "amp", dir);
		free (dir);
		free (name);
		if (bp == NULL)
			ok = false;
		else if (bp->amp_thread == NULL)
			bp->amp_thread = xstrdup (id);
	}
	free (amp);
	if (!select || !ok) {
		for (Window *w = head_wp; w != NULL; w = w->next)
			if (w == from)
				window_set_current (from);
	}
	amp_sessions_changed ();
	return ok;
}

static Amp *
check_tasks (void)
{
	if (cur_bp->amp == NULL)
		minibuf_error ("Not in the Amp tasks buffer");
	return cur_bp->amp;
}

/* The thread on the line at `o', or NULL. */
static const Row *
row_at (const Amp *a, size_t o)
{
	size_t line = buffer_offset_to_line (a->bp, o);
	return line >= HEADER_LINES && line - HEADER_LINES < a->nrows ? &a->rows[line - HEADER_LINES] : NULL;
}

static bool
open_at_point (bool select)
{
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	const Row *r = row_at (a, buffer_pt (cur_bp));
	if (r == NULL) {
		minibuf_error ("No thread on this line");
		return false;
	}
	char *id = xstrdup (r->id), *title = xstrdup (r->title);
	bool ok = open_task (id, title, select);
	free (id);
	free (title);
	return ok;
}

bool
amp_link_at (Buffer *bp, size_t lo, size_t i, LinkSpan *span, char **target)
{
	if (bp->amp == NULL)
		return false;
	const Row *r = row_at (bp->amp, lo);
	if (r == NULL || r->title_len == 0 || i < r->title_col || i >= r->title_col + r->title_len)
		return false;
	*span = (LinkSpan) { r->title_col, r->title_col + r->title_len };
	*target = xasprintf ("Amp thread %s", r->id);
	return true;
}

bool
amp_follow_link (size_t o)
{
	Buffer *bp = cur_bp;
	size_t lo = buffer_start_of_line (bp, o);
	LinkSpan span;
	char *target;
	if (!amp_link_at (bp, lo, o - lo, &span, &target))
		return false;
	free (target);
	open_at_point (true);
	return true;
}


/* Commands. */

static void
init_amp_map (void)
{
	if (amp_map != NULL)
		return;
	static const struct {
		const char *keys;
		const char *func;
	} bindings[] = {
		{ "\\RET", "amp-tasks-open" },
		{ "o", "amp-tasks-open" },
		{ "\\C-o", "amp-tasks-display" },
		{ "g", "amp-tasks-refresh" },
		{ "+", "amp-tasks-more" },
		{ "/", "amp-tasks-filter" },
		{ "w", "amp-tasks-copy-id" },
		{ "n", "next-line" },
		{ "p", "previous-line" },
		{ "q", "quit-window" },
	};
	amp_map = keymap_new ();
	for (size_t i = 0; i < sizeof bindings / sizeof bindings[0]; i++)
		keymap_bind (amp_map, bindings[i].keys, bindings[i].func);
}

static bool
F_amp_tasks (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	char *amp = find_amp_or_say ();
	if (amp == NULL)
		return false;
	free (amp);
	if (tasks != NULL) {
		buffer_switch_to (tasks->bp, true);
		start_top (tasks);
		if (tasks->list_proc == NULL)
			relist (tasks);
		render (tasks);
		return true;
	}

	init_amp_map ();
	Amp *a = xzalloc (sizeof (Amp));
	sb_init (&a->list_out);
	sb_init (&a->top_line);
	a->listed_ids = map_new ();
	a->live_ids = map_new ();
	a->projects = map_new ();
	a->tree_projects = map_new ();
	Buffer *bp = buffer_new (NULL);
	bp->name = buffer_unique_name ("*Amp Tasks*");
	free (bp->dir);
	bp->dir = xstrdup (cur_bp->dir);
	bp->nosave = true;
	bp->noundo = true;
	bp->readonly = true;
	bp->keymap = amp_map;
	bp->vars = map_new ();
	map_set (bp->vars, truncate_lines.name, &truncate_lines);
	buffer_set_highlighter (bp, &amp_mode);
	bp->amp = a;
	a->bp = bp;
	tasks = a;
	start_list (a, 0, PAGE);
	start_top (a);
	render (a);
	buffer_switch_to (bp, true);
	return true;
}

static bool
F_amp_tasks_open (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return open_at_point (true);
}

static bool
F_amp_tasks_display (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return open_at_point (false);
}

static bool
F_amp_tasks_refresh (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	start_top (a);
	relist (a);
	render (a);
	return true;
}

static bool
F_amp_tasks_more (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	if (a->list_proc != NULL) {
		minibuf_error ("Still listing threads");
		return false;
	}
	if (!a->more) {
		minibuf_error ("No more threads");
		return false;
	}
	start_list (a, a->nlisted, PAGE);
	render (a);
	return true;
}

static int
compare_names (const void *p, const void *q)
{
	const char *a = *(char *const *) p, *b = *(char *const *) q;
	int c = strcasecmp (a, b);
	return c != 0 ? c : strcmp (a, b);
}

static bool
F_amp_tasks_filter (long uniarg, Args *args)
{
	(void) uniarg;
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	char *choice = xstrdup_or_null (args_poll (args));
	if (choice == NULL) {
		size_t n;
		View *v = all_views (a, &n);
		Map *counts = map_new ();
		StrVec names = { NULL, 0, 0 }, notes = { NULL, 0, 0 };
		for (size_t i = 0; i < n; i++)
			if (*v[i].project != '\0') {
				uintptr_t c = (uintptr_t) map_get (counts, v[i].project);
				if (c == 0)
					sv_push (&names, v[i].project);
				map_set (counts, v[i].project, (void *) (c + 1));
			}
		qsort (names.v, names.n, sizeof *names.v, compare_names);
		sv_push (&notes, a->filter != NULL ? "show every thread" : "shown");
		for (size_t i = 0; i < names.n; i++) {
			uintptr_t c = (uintptr_t) map_get (counts, names.v[i]);
			char *note = xasprintf ("%lu thread%s", (unsigned long) c, c == 1 ? "" : "s");
			sv_push (&notes, note);
			free (note);
		}
		/* Without a filter, RET picks the project of the thread at
		   point; with one, it shows them all again. */
		int def = 0;
		const Row *r = row_at (a, buffer_pt (cur_bp));
		const View *rv = NULL;
		for (size_t i = 0; r != NULL && rv == NULL && i < n; i++)
			if (strcmp (v[i].id, r->id) == 0)
				rv = &v[i];
		for (size_t i = 0; a->filter == NULL && rv != NULL && i < names.n; i++)
			if (strcmp (names.v[i], rv->project) == 0)
				def = (int) i + 1;
		StrVec items = { NULL, 0, 0 };
		sv_push (&items, ALL_PROJECTS);
		for (size_t i = 0; i < names.n; i++)
			sv_push (&items, names.v[i]);
		choice = picker_read_name ("Show project: ", &items, &notes, NULL, true, def);
		sv_clear (&items);
		free (items.v);
		sv_clear (&names);
		free (names.v);
		sv_clear (&notes);
		free (notes.v);
		map_free (counts, NULL);
		free (v);
		if (choice == NULL)
			return false;
	}
	free (a->filter);
	a->filter = NULL;
	if (*choice != '\0' && strcmp (choice, ALL_PROJECTS) != 0)
		a->filter = choice;
	else
		free (choice);
	render (a);
	return true;
}

static bool
F_amp_tasks_copy_id (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	const Row *r = row_at (a, buffer_pt (cur_bp));
	if (r == NULL) {
		minibuf_error ("No thread on this line");
		return false;
	}
	estr_free (kill_ring_text);
	kill_ring_text = NULL;
	kill_ring_push (ev_cstr (r->id));
	minibuf_write ("%s", r->id);
	return true;
}

void
amp_mode_init (void)
{
	lisp_func_new ("amp-tasks", F_amp_tasks, true,
		       "List your Amp threads, with their projects and live status, to open\n"
		       "each in its Amp TUI.\n"
		       "The threads are those `amp threads list' gives, newest first; their\n"
		       "status (working, idle, offline, or unknown if `amp top' does not\n"
		       "report the thread) and project names come from one `amp top', kept\n"
		       "running while the list is, and the list follows it as it changes.\n"
		       "\n"
		       "RET, `o' or a click on a title opens the thread in another window,\n"
		       "running `amp threads continue' in a terminal, or switches to the one\n"
		       "already running; `>' marks the threads that have one. C-x o comes\n"
		       "back. C-o shows the thread without leaving the list. `/' shows the\n"
		       "threads of one project, `g' lists them again, `+' lists more, `w'\n"
		       "copies the thread ID, `n' and `p' move and `q' quits.\n"
		       "The program run is `amp-program'.");
	lisp_func_new ("amp-tasks-open", F_amp_tasks_open, true,
		       "Open the Amp thread on this line in its TUI, in another window, and\n"
		       "select it. The thread has one terminal, reused while Amp runs there.");
	lisp_func_new ("amp-tasks-display", F_amp_tasks_display, true,
		       "Show the Amp thread on this line in its TUI, in another window,\n"
		       "staying in the list.");
	lisp_func_new ("amp-tasks-refresh", F_amp_tasks_refresh, true,
		       "List the Amp threads again, and restart `amp top' if it stopped.");
	lisp_func_new ("amp-tasks-more", F_amp_tasks_more, true,
		       "List the next page of older Amp threads.");
	lisp_func_new ("amp-tasks-filter", F_amp_tasks_filter, true,
		       "Show only the Amp threads of PROJECT, or all if it is empty.\n"
		       "Interactively, RET picks the project of the thread at point, or all\n"
		       "of them if one is shown already.");
	lisp_func_new ("amp-tasks-copy-id", F_amp_tasks_copy_id, true,
		       "Copy the ID of the Amp thread on this line into the kill ring.");
}
