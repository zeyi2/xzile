/* Amp mode: Amp threads listed as the sidebar of the Amp app lists them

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
   unknown. Background exports supply project IDs, resolved through
   `amp projects list --json'; `amp threads search parent:ID --json'
   supplies children. A working directory is never a project identity:
   unrelated orbs commonly have exactly the same directory.

   Conversations with Puck, Amp's cross-project assistant, are shown in
   a Puck section above Spaces; the other threads are shown in a space
   for each project, newest first, the first nine numbered for the digit
   that opens them. A space can be folded; the spaces folded are
   remembered by name, so that they stay folded as the list is laid out
   again. `a' archives or unarchives the thread at point (or the current
   thread buffer), and `A' toggles showing archived threads, listed with
   `amp threads list --json --include-archived'.

   RET opens a thread in a terminal buffer running `amp threads
   continue ID' on a pseudo-terminal, so that Amp shows its TUI rather
   than running in execute mode, in another window; `P' opens Puck. Each
   thread has one such buffer, found again by its ID. */

#include "amp.h"

#include <ctype.h>
#include <signal.h>
#include <strings.h>
#include <sys/wait.h>

#define PAGE 100		/* Threads listed at a time. */
#define MAX_OUTPUT (64u << 20)	/* Of a list, or of a snapshot line. */
#define HEADER_LINES 4		/* Before the first space. */
#define MIN_WIDTH 40		/* Of the listing, in columns. */
#define MIN_TITLE 8		/* Columns kept for a title in a narrow window. */
#define MIN_RULE 3		/* Columns of the rule after a space's name. */
#define NAME_WIDTH 40		/* Of a title in a terminal's buffer name. */
/* Of amp's thread details at once: each is one short-lived CLI process,
   mostly waiting on the network. */
#define METADATA_JOBS 12
/* A sole window at least this wide is split side by side for a thread,
   so that both halves are wide enough for a TUI or the list. */
#define SPLIT_WIDTH 140

#define ALL_SPACES "All spaces"
#define NO_SPACE "No project"
#define PUCK_SPACE "Puck"
#define PUCK_ID "puck"

enum Status { ST_UNKNOWN, ST_WORKING, ST_IDLE, ST_OFFLINE, ST_ARCHIVED, ST_OTHER };

/* A thread as `amp threads list' gives it. */
typedef struct {
	char *id, *title, *updated;
	char *tree;		/* Where it was started, a URI; or NULL. */
	char *tree_name;	/* The last part of its path, or "". */
	bool archived, puck;
} Listed;

/* A thread in the last snapshot of `amp top'. */
typedef struct {
	char *id, *title, *project, *status, *updated;
	bool working, connected, archived, puck;
} Live;

/* A thread as shown, its parts as bytes of its line. */
typedef struct {
	char *id, *title;
	char *space;		/* The name of its space. */
	enum Status status;
	bool open, puck;	/* It has a terminal running Amp; it is Puck. */
	bool children;
	int number;		/* The digit that opens it, 1 to 9; or 0. */
	size_t line;
	size_t fold_col;
	size_t status_col, status_len, age_col, age_len, title_col, title_len, number_col;
} Row;

/* A space: the threads of one project, under a line that folds them. */
typedef struct {
	char *name;		/* "" for the threads of no project. */
	size_t count, line;
	bool folded, puck;
	size_t mark_col, mark_len, name_col, name_len, rule_col;
} Space;

enum LineKind { LINE_TEXT, LINE_SPACES, LINE_SPACE, LINE_THREAD };

typedef struct {
	enum LineKind kind;
	size_t index;		/* Of its space or thread. */
} Line;

/* The listing as shown. */
typedef struct {
	char *text;
	Row *rows;
	size_t nrows;
	Space *spaces;
	size_t nspaces;
	Line *lines;		/* All but the empty one after the last newline. */
	size_t nlines;
	size_t *starts;		/* Of each line, and of the end. */
	size_t footer_line;	/* The line saying + lists more, or 0. */
	size_t new_col, new_len;	/* What says N starts a thread, on line 1. */
} Layout;

/* One read-only CLI request for thread details. The CLI gives no list
   with projects or parents, so each thread takes an export and a
   `parent:' search; they run METADATA_JOBS at a time. */
enum MetaKind { META_PROJECTS, META_EXPORT, META_CHILDREN };

typedef struct {
	Amp *a;
	Process *proc;		/* NULL when the slot is free. */
	StrBuf out;
	enum MetaKind kind;
	char *id;		/* The thread exported or searched; or NULL. */
} MetaJob;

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
	bool list_archived;	/* list_proc was given --include-archived. */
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
	Map *projects;		/* Names snapshots gave, by thread ID. */
	Map *project_names, *project_ids, *parents;
	Map *folded_threads;
	MetaJob jobs[METADATA_JOBS];
	Map *exports_started, *children_started;	/* By thread ID. */
	bool projects_started, projects_loaded, metadata_failed;

	bool show_archived;	/* Archived threads are shown. */
	bool unarchived_known;	/* A list without --include-archived has come. */
	Map *unarchived_ids;	/* Threads listed without --include-archived. */
	Map *archived_ids;	/* Threads known to be archived, by ID. */
	Map *user_archived;	/* 1 if archived here, 2 if unarchived here. */
	Map *puck_ids;		/* Threads known to be Puck, by ID. */

	char *filter;		/* The space shown, or NULL for all. */
	Map *folded;		/* The spaces folded, by name. */
	size_t width;		/* Of the listing, in columns. */
	Layout shown;
	bool settled;		/* The list and threads from amp top have been shown. */
	bool auto_placed;	/* Point was put on the first thread, */
	size_t auto_o;		/* here. */
};
static Amp *tasks;
static Binding *amp_map;
static Map *thread_archived;	/* 1 if archived, 2 if unarchived, by ID. */
/* Where each thread runs, as exports say; shared with f and v. */
static Map *executors;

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

/* Add `s' to `sb' cut to `width' columns, and padded to them if `pad';
   the columns of `s' added. */
static size_t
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
	for (size_t p = w; pad && p < width; p++)
		sb_addc (sb, ' ');
	return w;
}

/* Add `s' to `sb' cut to `width' columns, ending in an ellipsis if it
   is cut; the columns added. */
static size_t
add_title (StrBuf *sb, const char *s, size_t width)
{
	size_t len = strlen (s), w = text_width (s, len);
	if (w <= width) {
		sb_addn (sb, s, len);
		return w;
	}
	if (width == 0)
		return 0;
	w = add_cut (sb, s, width - 1, false);
	sb_add (sb, "…");
	return w + 1;
}

/* Add a rule `width' columns long to `sb'. */
static void
add_rule (StrBuf *sb, size_t width)
{
	for (size_t i = 0; i < width; i++)
		sb_add (sb, "─");
}

static int
compare_names (const void *p, const void *q)
{
	const char *a = *(char *const *) p, *b = *(char *const *) q;
	int c = strcasecmp (a, b);
	return c != 0 ? c : strcmp (a, b);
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

char *
amp_find (bool say)
{
	return say ? find_amp_or_say () : find_amp ();
}

char *
amp_first_line (const char *s, size_t len)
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

char *
amp_describe_exit (int status)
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
layout_free (Layout *l)
{
	for (size_t i = 0; i < l->nrows; i++) {
		free (l->rows[i].id);
		free (l->rows[i].title);
		free (l->rows[i].space);
	}
	for (size_t i = 0; i < l->nspaces; i++)
		free (l->spaces[i].name);
	free (l->rows);
	free (l->spaces);
	free (l->lines);
	free (l->starts);
	free (l->text);
	memset (l, 0, sizeof *l);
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

/* From the first line that starts with `open' to the last that ends
   with `close'. */
Json *
amp_parse_output (const char *s, size_t len, char open, char close)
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

static bool
is_puck_name (const char *s)
{
	return s != NULL && (strcasecmp (s, "puck") == 0 || strcasecmp (s, "project-puck") == 0);
}

/* Whether the thread JSON object `t' is a Puck conversation. */
static bool
json_is_puck (const Json *t)
{
	if (json_true (json_get (t, "puck")) || json_true (json_get (t, "isPuck")) ||
	    json_true (json_get (t, "fromPuck")))
		return true;
	if (is_puck_name (json_field (t, "agentMode")) || is_puck_name (json_field (t, "mode")) ||
	    is_puck_name (json_field (t, "agent")) || is_puck_name (json_field (t, "project")))
		return true;
	if (str_eq (json_field (t, "executorType"), "virtual"))
		return true;
	const Json *origin = json_get (t, "origin");
	return is_puck_name (json_string (origin)) || is_puck_name (json_field (origin, "kind"));
}

/* -1 if `t' does not say whether it is archived, 1 if true, 0 if false. */
static int
json_archived (const Json *t)
{
	const Json *v = json_get (t, "archived");
	if (v == NULL)
		v = json_get (t, "isArchived");
	if (v == NULL || v->type != JSON_BOOL)
		return -1;
	return v->b ? 1 : 0;
}

/* Read the threads in the output of `amp threads list --json', adding
   them to those of `a' (or replacing them, if `replace'); false if it
   is not a list. */
static bool
read_list (Amp *a, const char *s, size_t len, bool replace, size_t *count)
{
	Json *j = amp_parse_output (s, len, '[', ']');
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
		if (!a->list_archived) {
			map_free (a->unarchived_ids, NULL);
			a->unarchived_ids = map_new ();
		}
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
		if (l->updated == NULL)
			l->updated = clean_dup (json_field (t, "updatedAt"));
		l->tree = xstrdup_or_null (json_field (t, "tree"));
		l->tree_name = tree_name (l->tree);
		int arch = json_archived (t);
		uintptr_t u = (uintptr_t) map_get (a->user_archived, id);
		if (u == 0 && thread_archived != NULL)
			u = (uintptr_t) map_get (thread_archived, id);
		if (arch == 1 || u == 1) {
			l->archived = true;
			map_set (a->archived_ids, id, (void *) 1);
			map_remove (a->unarchived_ids, id);
		} else if (arch == 0 || u == 2 || !a->list_archived) {
			l->archived = false;
			map_remove (a->archived_ids, id);
			map_set (a->unarchived_ids, id, (void *) 1);
		} else if (map_get (a->archived_ids, id) != NULL ||
			   (a->unarchived_known && map_get (a->unarchived_ids, id) == NULL &&
			    map_get (a->live_ids, id) == NULL)) {
			l->archived = true;
			map_set (a->archived_ids, id, (void *) 1);
		} else
			l->archived = false;
		l->puck = json_is_puck (t) || is_puck_name (l->tree_name);
		if (l->puck)
			map_set (a->puck_ids, id, (void *) 1);
		map_set (a->listed_ids, id, (void *) (uintptr_t) a->nlisted);
	}
	if (replace && !a->list_archived)
		a->unarchived_known = true;
	json_free (j);
	return true;
}

static void
add_live_json (Amp *a, const Json *t, bool force_puck)
{
	const char *id = json_field (t, "id");
	if (!valid_id (id) || map_get (a->live_ids, id) != NULL)
		return;
	Live *l = &a->live[a->nlive++];
	l->id = xstrdup (id);
	l->title = clean_dup (json_field (t, "title"));
	l->project = clean_dup (json_field (t, "project"));
	l->status = clean_dup (json_field (t, "status"));
	l->updated = clean_dup (json_field (t, "updatedAt"));
	if (l->updated == NULL)
		l->updated = clean_dup (json_field (t, "updated"));
	l->working = json_true (json_get (t, "working"));
	l->connected = json_true (json_get (t, "executorConnected"));
	int arch = json_archived (t);
	l->archived = arch == 1;
	if (arch == 1)
		map_set (a->archived_ids, id, (void *) 1);
	else if (arch == 0)
		map_remove (a->archived_ids, id);
	l->puck = force_puck || json_is_puck (t);
	if (l->puck)
		map_set (a->puck_ids, id, (void *) 1);
	map_set (a->live_ids, id, (void *) (uintptr_t) a->nlive);
	if (l->project != NULL && *l->project != '\0' && !l->puck)
		remember (a->projects, id, l->project);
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
	const Json *puck = json_get (j, "puck");
	size_t extra = puck != NULL && puck->type == JSON_ARRAY ? puck->n : puck != NULL ? 1 : 0;
	live_clear (a);
	a->live = xzalloc ((threads->n + extra + 1) * sizeof *a->live);
	if (puck != NULL && puck->type == JSON_OBJECT)
		add_live_json (a, puck, true);
	else if (puck != NULL && puck->type == JSON_ARRAY)
		for (size_t i = 0; i < puck->n; i++)
			add_live_json (a, puck->items[i], true);
	for (size_t i = 0; i < threads->n; i++)
		add_live_json (a, threads->items[i], false);
	a->reconnecting = json_true (json_get (j, "reconnecting"));
	a->top_seen = true;
	json_free (j);
	return true;
}

static bool
thread_is_puck (const Amp *a, const char *id, const Listed *l, const Live *lv)
{
	return (l != NULL && l->puck) || (lv != NULL && lv->puck) ||
		map_get (a->puck_ids, id) != NULL || strcmp (id, PUCK_ID) == 0;
}

static bool
thread_is_archived (const Amp *a, const char *id, const Listed *l, const Live *lv)
{
	uintptr_t u = a != NULL ? (uintptr_t) map_get (a->user_archived, id) : 0;
	if (u == 0 && thread_archived != NULL)
		u = (uintptr_t) map_get (thread_archived, id);
	if (u == 1)
		return true;
	if (u == 2)
		return false;
	return (l != NULL && l->archived) || (lv != NULL && lv->archived) ||
		(a != NULL && map_get (a->archived_ids, id) != NULL);
}

/* Resolve only this thread's identity, never another thread's path. */
static const char *
project_of (const Amp *a, const char *id, const Listed *l, const Live *lv)
{
	if (thread_is_puck (a, id, l, lv))
		return PUCK_SPACE;
	/* Until the names come, a project ID would show as a space's name. */
	const char *pid = a->projects_loaded ? map_get (a->project_ids, id) : NULL;
	if (pid != NULL) {
		const char *name = map_get (a->project_names, pid);
		return name != NULL ? name : *pid != '\0' ? pid : "";
	}
	if (lv != NULL && lv->project != NULL && *lv->project != '\0')
		return lv->project;
	const char *p = map_get (a->projects, id);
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
	bool timed, archived, puck;
	int64_t when;
	size_t order;
	size_t parent, depth;
	bool children, hidden, last_child;
} View;

static void
view_of (const Amp *a, const char *id, const Listed *l, const Live *lv, View *v)
{
	v->id = id;
	v->title = lv != NULL && lv->title != NULL && *lv->title != '\0' ? lv->title
		: l != NULL && l->title != NULL ? l->title
		: strcmp (id, PUCK_ID) == 0 ? PUCK_SPACE : "";
	v->puck = thread_is_puck (a, id, l, lv);
	v->archived = thread_is_archived (a, id, l, lv);
	v->project = project_of (a, id, l, lv);
	if (v->archived) {
		v->st = ST_ARCHIVED;
		v->status = "archived";
	} else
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
	if (a->timed && a->when != b->when)
		return a->when > b->when ? -1 : 1;
	return a->order < b->order ? -1 : a->order > b->order;
}

/* All the threads known, newest first: those `amp top' knows of that
   were not listed (new ones, most likely), and those listed. Archived
   threads are left out unless `a->show_archived' is set. */
static View *
all_views (const Amp *a, size_t *n)
{
	Buffer *puck_term = task_terminal (PUCK_ID);
	bool extra_puck = puck_term != NULL && shell_process_alive (puck_term) &&
		listed_get (a, PUCK_ID) == NULL && live_get (a, PUCK_ID) == NULL;
	View *v = xmalloc ((a->nlisted + a->nlive + 2) * sizeof *v);
	size_t k = 0;
	if (extra_puck) {
		Live lv = { (char *) PUCK_ID, (char *) PUCK_SPACE, (char *) PUCK_SPACE,
			    (char *) "idle", NULL, false, true, false, true };
		view_of (a, PUCK_ID, NULL, &lv, &v[k]);
		if (!v[k].archived || a->show_archived)
			k++;
	}
	for (size_t i = 0; i < a->nlive; i++)
		if (listed_get (a, a->live[i].id) == NULL) {
			view_of (a, a->live[i].id, NULL, &a->live[i], &v[k]);
			if (!v[k].archived || a->show_archived)
				k++;
		}
	for (size_t i = 0; i < a->nlisted; i++) {
		view_of (a, a->listed[i].id, &a->listed[i], live_get (a, a->listed[i].id), &v[k]);
		if (!v[k].archived || a->show_archived)
			k++;
	}
	for (size_t i = 0; i < k; i++)
		v[i].order = i;
	qsort (v, k, sizeof *v, view_newer);
	/* Parents absent from this page (or hidden by archive filtering) leave
	   their children visible as roots. Never nest across projects. */
	for (size_t i = 0; i < k; i++) {
		v[i].parent = k;
		v[i].depth = 0;
		v[i].children = v[i].hidden = false;
		const char *parent = map_get (a->parents, v[i].id);
		for (size_t j = 0; parent != NULL && j < k; j++)
			if (i != j && strcmp (parent, v[j].id) == 0 &&
			    strcmp (v[i].project, v[j].project) == 0)
				v[i].parent = j;
	}
	/* Break malformed cycles before walking the forest. */
	for (size_t i = 0; i < k; i++) {
		size_t p = i, steps = 0;
		while (p < k && steps++ < k)
			p = v[p].parent;
		if (p < k)
			v[i].parent = k;
	}
	for (size_t i = 0; i < k; i++) {
		v[i].last_child = true;
		for (size_t j = i + 1; j < k; j++)
			if (v[j].parent == v[i].parent)
				v[i].last_child = false;
		if (v[i].parent < k)
			v[v[i].parent].children = true;
		for (size_t p = v[i].parent; p < k; p = v[p].parent) {
			v[i].depth++;
			v[i].hidden |= map_get (a->folded_threads, v[p].id) != NULL;
		}
	}
	/* Preorder, retaining the newest-first order among siblings. */
	View *ordered = xmalloc ((k + 1) * sizeof *ordered);
	size_t out = 0, current = k;
	for (size_t root = 0; root < k; root++) {
		if (v[root].parent != k)
			continue;
		current = root;
		while (current < k) {
			ordered[out++] = v[current];
			size_t child = 0;
			while (child < k && v[child].parent != current)
				child++;
			if (child < k) {
				current = child;
				continue;
			}
			while (current != root) {
				size_t next = current + 1;
				while (next < k && v[next].parent != v[current].parent)
					next++;
				if (next < k) {
					current = next;
					break;
				}
				current = v[current].parent;
			}
			if (current == root)
				break;
		}
	}
	free (v);
	*n = k;
	return ordered;
}


/* The listing. */

static bool
metadata_running (const Amp *a)
{
	for (size_t i = 0; i < METADATA_JOBS; i++)
		if (a->jobs[i].proc != NULL)
			return true;
	return false;
}

/* What the header says of `amp top'. */
static char *
live_state (const Amp *a)
{
	if (a->top_proc == NULL)
		return xasprintf ("status unknown: %s; g restarts it",
				  a->top_error != NULL ? a->top_error : "amp top is not running");
	if (!a->top_seen)
		return xstrdup ("connecting...");
	return xasprintf ("%s%s", a->reconnecting ? "reconnecting..." : "live",
			  metadata_running (a) ? "; loading thread details..." :
			  a->metadata_failed ? "; thread details unavailable (g retries)" : "");
}

/* Spaces by name, the threads of no project last. */
static int
compare_spaces (const void *p, const void *q)
{
	const char *a = *(char *const *) p, *b = *(char *const *) q;
	if ((*a == '\0') != (*b == '\0'))
		return *a == '\0' ? 1 : -1;
	return compare_names (p, q);
}

/* Add a rule to `sb' and then `count', ending at column `width' of a
   line whose first `used' columns are taken. */
static void
add_rule_count (StrBuf *sb, size_t used, size_t width, size_t count)
{
	char n[32];
	snprintf (n, sizeof n, "%zu", count);
	used += 2 + strlen (n);
	sb_addc (sb, ' ');
	add_rule (sb, width >= used + MIN_RULE ? width - used : MIN_RULE);
	sb_addc (sb, ' ');
	sb_add (sb, n);
}

/* Add the space `name' and its threads from `v' to `L' and `sb'. */
static void
add_space (Amp *a, Layout *L, StrBuf *sb, const char *name, bool is_puck, size_t count_val,
	   const View *v, char (*ages)[16], size_t n, size_t sw, size_t aw, int *number)
{
	size_t width = a->width;
	Space *sp = &L->spaces[L->nspaces];
	sp->name = xstrdup (name);
	sp->puck = is_puck;
	sp->count = count_val;
	sp->folded = map_get (a->folded, sp->name) != NULL;
	sp->line = L->nlines;
	size_t lo = sb->len;
	L->lines[L->nlines] = (Line) { LINE_SPACE, L->nspaces };
	L->starts[L->nlines] = sb->len;
	L->nlines++;
	L->nspaces++;
	sb_add (sb, "  ");
	sp->mark_col = sb->len - lo;
	sb_add (sb, sp->folded ? "▸" : "▾");
	sp->mark_len = sb->len - lo - sp->mark_col;
	sb_addc (sb, ' ');
	sp->name_col = sb->len - lo;
	char count[32];
	snprintf (count, sizeof count, "%zu", sp->count);
	/* Room for the rule and the count after it. */
	size_t rest = 4 + 2 + MIN_RULE + strlen (count);
	size_t nw = add_title (sb, *sp->name != '\0' ? sp->name : NO_SPACE,
			       MAX (width > rest ? width - rest : 0, (size_t) MIN_TITLE));
	sp->name_len = sb->len - lo - sp->name_col;
	sp->rule_col = sb->len - lo;
	add_rule_count (sb, 4 + nw, width, sp->count);
	sb_addc (sb, '\n');
	if (sp->folded)
		return;

	for (size_t i = 0; i < n; i++) {
		if (v[i].hidden || v[i].puck != is_puck || (!is_puck && strcmp (v[i].project, sp->name) != 0))
			continue;
		Row *r = &L->rows[L->nrows];
		r->line = L->nlines;
		lo = sb->len;
		L->lines[L->nlines] = (Line) { LINE_THREAD, L->nrows };
		L->starts[L->nlines] = sb->len;
		L->nlines++;
		L->nrows++;
		Buffer *term = task_terminal (v[i].id);
		r->id = xstrdup (v[i].id);
		r->title = xstrdup (v[i].title);
		r->space = xstrdup (sp->name);
		r->status = v[i].st;
		r->puck = v[i].puck;
		r->children = v[i].children;
		r->open = term != NULL && shell_process_alive (term);
		r->number = *number < 9 ? ++(*number) : 0;
		sb_add (sb, r->open ? ">   " : "    ");
		r->status_col = sb->len - lo;
		r->status_len = strlen (v[i].status);
		add_cut (sb, v[i].status, sw, true);
		sb_add (sb, "  ");
		r->age_col = sb->len - lo;
		r->age_len = strlen (ages[i]);
		add_cut (sb, ages[i], aw, true);
		sb_add (sb, "  ");
		size_t indent = MIN (v[i].depth * 2, width / 4);
		for (size_t d = 0; d < indent; d++)
			sb_addc (sb, ' ');
		r->fold_col = sb->len - lo;
		if (v[i].children)
			sb_add (sb, map_get (a->folded_threads, v[i].id) != NULL ? "▸ " : "▾ ");
		else if (v[i].depth != 0)
			sb_add (sb, v[i].last_child ? "└─ " : "├─ ");
		size_t prefix = indent + (v[i].children ? 2 : v[i].depth != 0 ? 3 : 0);
		r->title_col = sb->len - lo;
		/* The title is cut so that the number stays in sight. */
		size_t used = 4 + sw + 2 + aw + 2 + prefix + (r->number != 0 ? 3 : 0);
		size_t room = MAX (width > used ? width - used : 0, (size_t) MIN_TITLE);
		size_t tw = add_title (sb, v[i].title, room);
		r->title_len = sb->len - lo - r->title_col;
		if (r->number != 0) {
			for (; tw < room; tw++)
				sb_addc (sb, ' ');
			sb_add (sb, "  ");
			r->number_col = sb->len - lo;
			sb_addc (sb, (char) ('0' + r->number));
		}
		sb_addc (sb, '\n');
	}
}

/* Lay out what is known of the threads in the listing of `a', in the
   spaces of their projects, `a->width' columns wide. */
static void
make_layout (Amp *a, Layout *L)
{
	size_t nall, width = a->width;
	View *all = all_views (a, &nall);
	View *v = xmalloc ((nall + 1) * sizeof *v);
	size_t n = 0, working = 0, idle = 0, archived = 0, puck = 0;
	for (size_t i = 0; i < nall; i++)
		if (a->filter == NULL || strcmp (all[i].project, a->filter) == 0) {
			v[n++] = all[i];
			working += all[i].st == ST_WORKING;
			idle += all[i].st == ST_IDLE;
			archived += all[i].st == ST_ARCHIVED;
			puck += all[i].puck;
		}

	StrVec names = { NULL, 0, 0 };
	Map *counts = map_new ();
	char (*ages)[16] = xmalloc ((n + 1) * sizeof *ages);
	size_t sw = 0, aw = 0;
	int64_t now = (int64_t) time (NULL);
	for (size_t i = 0; i < n; i++) {
		if (!v[i].puck) {
			uintptr_t c = (uintptr_t) map_get (counts, v[i].project);
			if (c == 0)
				sv_push (&names, v[i].project);
			map_set (counts, v[i].project, (void *) (c + 1));
		}
		if (v[i].timed)
			format_age (now - v[i].when, ages[i], sizeof ages[i]);
		else
			snprintf (ages[i], sizeof ages[i], "-");
		sw = MAX (sw, text_width (v[i].status, strlen (v[i].status)));
		aw = MAX (aw, strlen (ages[i]));
	}
	if (names.n > 1)
		qsort (names.v, names.n, sizeof *names.v, compare_spaces);

	memset (L, 0, sizeof *L);
	size_t cap = n + names.n + HEADER_LINES + 5;
	L->lines = xzalloc (cap * sizeof *L->lines);
	L->starts = xmalloc ((cap + 1) * sizeof *L->starts);
	L->rows = xzalloc ((n + 1) * sizeof *L->rows);
	L->spaces = xzalloc ((names.n + 2) * sizeof *L->spaces);
	StrBuf sb;
	sb_init (&sb);
#define NEW_LINE(kind_, index_) \
	(L->lines[L->nlines] = (Line) { (kind_), (index_) }, L->starts[L->nlines] = sb.len, L->nlines++)

	char *state = live_state (a);
	NEW_LINE (LINE_TEXT, 0);
	if (!a->listed_once && a->list_error != NULL)
		sb_addf (&sb, "  Amp tasks: cannot list threads: %s", a->list_error);
	else {
		sb_add (&sb, "  Amp tasks");
		if (a->filter != NULL)
			sb_addf (&sb, " in %s", *a->filter != '\0' ? a->filter : NO_SPACE);
		if (a->show_archived)
			sb_add (&sb, " (with archived)");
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
			if (puck > 0 && (a->filter == NULL || strcmp (a->filter, PUCK_SPACE) != 0))
				sb_addf (&sb, ", %zu Puck", puck);
			if (archived > 0)
				sb_addf (&sb, ", %zu archived", archived);
		}
		sb_addf (&sb, " (%s)", state);
	}
	free (state);
	sb_addc (&sb, '\n');

	NEW_LINE (LINE_TEXT, 0);
	if (a->listed_once && a->list_error != NULL)
		sb_addf (&sb, "  Cannot list threads: %s; g tries again", a->list_error);
	else if (a->listed_once && a->list_proc != NULL)
		sb_add (&sb, "  Listing threads...");
	else {
		/* The widest that fits. */
		static const char *const normal_hints[] = {
			"  RET opens, N new thread, TAB folds, 1-9 open, a archives, A archived, P Puck, / filters, g refreshes, q quits",
			"  RET opens, N new thread, TAB folds, 1-9 open by number, / filters, g refreshes, q quits",
			"  RET opens, N new thread, TAB folds, / filters, g refreshes, q quits",
			"  RET opens, N new thread, TAB folds, q quits",
			"  RET opens, TAB folds, q quits",
		};
		static const char *const archived_hints[] = {
			"  RET opens, N new thread, TAB folds, 1-9 open, a unarchives, A hides archived, P Puck, / filters, g refreshes, q quits",
			"  RET opens, N new thread, TAB folds, a unarchives, A hides archived, / filters, q quits",
			"  RET opens, TAB folds, a unarchives, A hides archived, / filters, q quits",
			"  RET opens, N new thread, TAB folds, q quits",
			"  RET opens, TAB folds, q quits",
		};
		const char *const *hints = a->show_archived ? archived_hints : normal_hints;
		size_t nhints = a->show_archived ? sizeof archived_hints / sizeof archived_hints[0]
			: sizeof normal_hints / sizeof normal_hints[0];
		size_t h = 0;
		while (h + 1 < nhints && strlen (hints[h]) > width)
			h++;
		sb_add (&sb, hints[h]);
		if (strstr (hints[h], "N new thread") != NULL) {
			L->new_col = strlen ("  RET opens, ");
			L->new_len = strlen ("N new thread");
		}
	}
	sb_addc (&sb, '\n');
	NEW_LINE (LINE_TEXT, 0);
	sb_addc (&sb, '\n');

	int number = 0;
	if (n == 0) {
		NEW_LINE (LINE_TEXT, 0);
		if (a->filter != NULL)
			sb_addf (&sb, "  No threads in %s; / shows the others", *a->filter != '\0' ? a->filter : NO_SPACE);
		else if (a->listed_once)
			sb_add (&sb, "  No threads");
		sb_addc (&sb, '\n');
	} else {
		if (puck > 0)
			add_space (a, L, &sb, PUCK_SPACE, true, puck, v, ages, n, sw, aw, &number);
		if (names.n > 0) {
			NEW_LINE (LINE_SPACES, 0);
			sb_add (&sb, "  Spaces");
			add_rule_count (&sb, 8, width, names.n);
			sb_addc (&sb, '\n');
			for (size_t s = 0; s < names.n; s++) {
				size_t c = (uintptr_t) map_get (counts, names.v[s]);
				add_space (a, L, &sb, names.v[s], false, c, v, ages, n, sw, aw, &number);
			}
		}
	}
	if (a->more) {
		NEW_LINE (LINE_TEXT, 0);
		sb_addc (&sb, '\n');
		L->footer_line = L->nlines;
		NEW_LINE (LINE_TEXT, 0);
		sb_addf (&sb, "  + lists %d more", PAGE);
		sb_addc (&sb, '\n');
	}
#undef NEW_LINE
	L->starts[L->nlines] = sb.len;
	L->text = sb_take (&sb);

	sv_clear (&names);
	free (names.v);
	map_free (counts, NULL);
	free (ages);
	free (v);
	free (all);
}

static bool
is_item (const Line *ln)
{
	return ln->kind == LINE_SPACES || ln->kind == LINE_SPACE || ln->kind == LINE_THREAD;
}

/* Where the text of line `line' of `L' starts: the title of a thread,
   or the name of a space. */
static size_t
item_col (const Layout *L, size_t line)
{
	const Line *ln = &L->lines[line];
	if (ln->kind == LINE_THREAD)
		return L->rows[ln->index].title_col;
	if (ln->kind == LINE_SPACE)
		return L->spaces[ln->index].name_col;
	return ln->kind == LINE_SPACES ? 2 : 0;
}

/* The nearest line from `line' of `L' that is a thread or a space,
   looking forward if `forward', and from `line' itself if `from'; or
   NOPOS. */
static size_t
next_item (const Layout *L, size_t line, bool forward, bool from)
{
	if (forward) {
		for (size_t i = from ? line : line + 1; i < L->nlines; i++)
			if (is_item (&L->lines[i]))
				return i;
	} else
		for (size_t i = MIN (from ? line + 1 : line, L->nlines); i > 0; i--)
			if (is_item (&L->lines[i - 1]))
				return i - 1;
	return NOPOS;
}

/* Where a window's point, or the buffer's, was: on line `line', `col'
   bytes from its start, or from the thread's title or space's name it
   was in if `in_text'. */
typedef struct {
	Marker *m;		/* A window's point, or NULL for the buffer's. */
	char *id, *space;	/* The thread and space it was on, or NULL. */
	size_t line, col;
	bool in_text;
} Place;

static void
note_place (const Amp *a, size_t o, Marker *m, Place *pl)
{
	const Layout *L = &a->shown;
	Buffer *bp = a->bp;
	*pl = (Place) { m, NULL, NULL, buffer_offset_to_line (bp, o), 0, false };
	pl->col = o - buffer_start_of_line (bp, o);
	if (pl->line >= L->nlines)
		return;
	const Line *ln = &L->lines[pl->line];
	if (ln->kind == LINE_THREAD) {
		pl->id = xstrdup (L->rows[ln->index].id);
		pl->space = xstrdup (L->rows[ln->index].space);
	} else if (ln->kind == LINE_SPACE)
		pl->space = xstrdup (L->spaces[ln->index].name);
	size_t text = item_col (L, pl->line);
	if (is_item (ln) && pl->col >= text) {
		pl->col -= text;
		pl->in_text = true;
	}
}

/* The offset of `pl' in the listing `L', `had_rows' if the one before
   had threads in it. */
static size_t
place_offset (const Layout *L, const Place *pl, bool had_rows)
{
	size_t line = pl->line, col = pl->col;
	bool found = false, in_text = pl->in_text;
	for (size_t i = 0; pl->id != NULL && i < L->nrows && !found; i++)
		if (strcmp (L->rows[i].id, pl->id) == 0) {
			line = L->rows[i].line;
			found = true;
		}
	/* A thread folded away goes to its space. */
	for (size_t i = 0; pl->space != NULL && i < L->nspaces && !found; i++)
		if (strcmp (L->spaces[i].name, pl->space) == 0) {
			line = L->spaces[i].line;
			found = true;
			if (pl->id != NULL)
				col = 0, in_text = true;
		}
	if (!found && (pl->id != NULL || pl->space != NULL)) {
		/* Gone: the nearest thread or space. */
		size_t near = next_item (L, line, true, true);
		if (near == NOPOS)
			near = next_item (L, line, false, false);
		if (near != NOPOS)
			line = near, col = 0, in_text = true;
	} else if (!found && !had_rows && L->nrows > 0)
		/* The threads have come: the first. */
		line = L->rows[0].line, col = 0, in_text = true;
	line = MIN (line, L->nlines > 0 ? L->nlines - 1 : 0);
	if (in_text && line < L->nlines && is_item (&L->lines[line]))
		col += item_col (L, line);
	size_t len = L->starts[line + 1] - L->starts[line];
	if (len > 0 && L->text[L->starts[line + 1] - 1] == '\n')
		len--;
	return L->starts[line] + MIN (col, len);
}

/* The columns the listing of `a' may take: those of the narrowest
   window showing it, but one. */
static size_t
list_width (const Amp *a)
{
	size_t w = 0;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (wp->bp == a->bp && find_leaf_for (wp) != NULL) {
			size_t ew = wp->ewidth > wp->gutter_width ? wp->ewidth - wp->gutter_width : 0;
			if (w == 0 || ew < w)
				w = ew;
		}
	if (w == 0 && a->width != 0)
		return a->width;
	if (w == 0 && cur_wp != NULL)
		w = cur_wp->ewidth > cur_wp->gutter_width ? cur_wp->ewidth - cur_wp->gutter_width : 0;
	/* A line as wide as the window would be marked as cut. */
	return MAX (w > 1 ? w - 1 : 0, (size_t) MIN_WIDTH);
}

/* Show what is known of the threads in the listing of `a', keeping each
   window's point on the thread it was on. */
static void
render (Amp *a)
{
	Buffer *bp = a->bp;
	a->width = list_width (a);
	Layout L;
	make_layout (a, &L);
	/* Until both the list and threads from amp top have come, threads
	   move between spaces as their projects are learned: point left
	   on the first thread stays on the first. */
	bool on_first = !a->settled && a->auto_placed && buffer_pt (bp) == a->auto_o;
	a->settled = a->listed_once && (a->nlive > 0 || a->top_proc == NULL);
	if (a->shown.text != NULL && strcmp (a->shown.text, L.text) == 0) {
		layout_free (&a->shown);
		a->shown = L;
		return;
	}

	size_t nplaces = 1;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		nplaces++;
	Place *places = xmalloc (nplaces * sizeof *places);
	size_t k = 0;
	note_place (a, on_first ? 0 : buffer_pt (bp), NULL, &places[k++]);
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (wp->bp == bp && wp != cur_wp && wp->saved_pt != NULL)
			note_place (a, wp->saved_pt->o, wp->saved_pt, &places[k++]);

	bool had_rows = a->shown.nrows > 0 && !on_first;
	layout_free (&a->shown);
	a->shown = L;

	bp->readonly = false;
	buffer_goto_offset (bp, 0);
	buffer_replace_estr (bp, buffer_length (bp), ev_cstr (L.text));
	bp->readonly = true;
	bp->modified = false;

	for (size_t i = 0; i < k; i++) {
		size_t o = place_offset (&a->shown, &places[i], had_rows);
		if (places[i].m != NULL)
			places[i].m->o = o;
		else {
			buffer_goto_offset (bp, o);
			bp->goalc = buffer_calculate_goalc (bp, o);
			a->auto_placed = !had_rows && places[i].id == NULL && places[i].space == NULL &&
				a->shown.nrows > 0;
			a->auto_o = o;
		}
		free (places[i].id);
		free (places[i].space);
	}
	free (places);
	thisflag |= FLAG_NEED_RESYNC;
}

void
amp_redisplay (void)
{
	if (tasks == NULL || list_width (tasks) == tasks->width)
		return;
	render (tasks);
	if (cur_wp->bp == tasks->bp)
		window_resync (cur_wp);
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
	const Layout *L = &a->shown;
	const Line *ln = line_idx < L->nlines ? &L->lines[line_idx] : NULL;
#define PAINT(from, n, face) \
	for (size_t i_ = (from); i_ < MIN (len, (size_t) (from) + (n)); i_++) \
		face_names[i_] = (face)

	if (ln == NULL)
		;
	else if (line_idx == 0)
		PAINT (2, len, a->list_error != NULL && !a->listed_once ? FACE_ERROR : FACE_FONT_LOCK_TYPE);
	else if (line_idx == 1)
		PAINT (2, len, a->list_error != NULL ? FACE_ERROR : FACE_FONT_LOCK_COMMENT);
	else if (ln->kind == LINE_SPACES) {
		PAINT (2, 6, FACE_FONT_LOCK_TYPE);
		PAINT (8, len, FACE_FONT_LOCK_COMMENT);
	} else if (ln->kind == LINE_SPACE) {
		const Space *sp = &L->spaces[ln->index];
		PAINT (sp->mark_col, sp->mark_len, FACE_FONT_LOCK_COMMENT);
		PAINT (sp->name_col, sp->name_len, sp->puck ? FACE_FONT_LOCK_KEYWORD : FACE_FONT_LOCK_CONSTANT);
		PAINT (sp->rule_col, len, FACE_FONT_LOCK_COMMENT);
	} else if (ln->kind == LINE_THREAD) {
		const Row *r = &L->rows[ln->index];
		static const char *const status_faces[] = {
			[ST_UNKNOWN] = FACE_FONT_LOCK_COMMENT,
			[ST_WORKING] = FACE_SUCCESS,
			[ST_IDLE] = FACE_FONT_LOCK_FUNCTION_NAME,
			[ST_OFFLINE] = FACE_FONT_LOCK_COMMENT,
			[ST_ARCHIVED] = FACE_WARNING,
			[ST_OTHER] = FACE_WARNING,
		};
		if (r->open)
			PAINT (0, 1, FACE_FONT_LOCK_KEYWORD);
		PAINT (r->status_col, r->status_len, status_faces[r->status]);
		PAINT (r->age_col, r->age_len, FACE_FONT_LOCK_COMMENT);
		if (r->status == ST_ARCHIVED && r->title_len != 0)
			PAINT (r->title_col, r->title_len, FACE_FONT_LOCK_COMMENT);
		if (r->number != 0)
			PAINT (r->number_col, 1, FACE_FONT_LOCK_COMMENT);
	} else if (line_idx == HEADER_LINES - 1 || (L->footer_line != 0 && line_idx == L->footer_line))
		PAINT (2, len, FACE_FONT_LOCK_COMMENT);
#undef PAINT
	return SYNTAX_STATE_NORMAL;
}

static const Mode amp_mode = { "Amp", amp_scan_line, NULL, NULL, 0 };

/* Running amp. */

static void start_metadata (Amp *a);

static void
metadata_output (Process *p, const char *data, size_t len, void *owner)
{
	MetaJob *job = owner;
	if (job->out.len + len <= MAX_OUTPUT)
		sb_addn (&job->out, data, len);
}

static void
job_clear (MetaJob *job)
{
	process_free (job->proc);
	job->proc = NULL;
	sb_free (&job->out);
	sb_init (&job->out);
	free (job->id);
	job->id = NULL;
}

static void
metadata_exit (Process *p, int status, void *owner)
{
	MetaJob *job = owner;
	Amp *a = job->a;
	bool object = job->kind == META_EXPORT;
	Json *j = WIFEXITED (status) && WEXITSTATUS (status) == 0
		? amp_parse_output (job->out.s != NULL ? job->out.s : "",
				    job->out.len, object ? '{' : '[', object ? '}' : ']') : NULL;
	if (j == NULL || j->type != (object ? JSON_OBJECT : JSON_ARRAY))
		a->metadata_failed = true;
	if (job->kind == META_PROJECTS) {
		a->projects_loaded = true;
		if (j != NULL && j->type == JSON_ARRAY)
			for (size_t i = 0; i < j->n; i++) {
				const char *id = json_field (j->items[i], "id");
				char *name = clean_dup (json_field (j->items[i], "name"));
				if (id != NULL && name != NULL) {
					bool duplicate = false;
					for (size_t k = 0; k < j->n; k++)
						duplicate |= k != i && str_eq (json_field (j->items[k], "name"), name);
					const char *ns = json_field (j->items[i], "namespace");
					char *label = duplicate && ns != NULL ? xasprintf ("%s/%s", ns, name) : xstrdup (name);
					remember (a->project_names, id, label);
					free (label);
				}
				free (name);
			}
	} else if (job->kind == META_EXPORT) {
		const Json *meta = json_get (j, "meta");
		const char *type = json_field (meta, "executorType");
		if (type != NULL) {
			if (executors == NULL)
				executors = map_new ();
			remember (executors, job->id, type);
		}
		const Json *pid = json_get (meta, "projectID");
		if (pid != NULL) {
			const char *id = json_string (pid);
			remember (a->project_ids, job->id, id != NULL ? id : "");
		}
	} else {
		if (j != NULL && j->type == JSON_ARRAY) {
			/* Replace this parent's edges, including children removed since g. */
			MapIter it;
			const char *child;
			void *parent;
			StrVec old = { NULL, 0, 0 };
			map_iter_init (&it);
			while (map_iter_next (a->parents, &it, &child, &parent))
				if (strcmp (parent, job->id) == 0)
					sv_push (&old, child);
			for (size_t i = 0; i < old.n; i++) {
				free (map_get (a->parents, old.v[i]));
				map_remove (a->parents, old.v[i]);
			}
			sv_clear (&old);
			for (size_t i = 0; i < j->n; i++) {
				const char *id = json_field (j->items[i], "id");
				if (valid_id (id) && strcmp (id, job->id) != 0)
					remember (a->parents, id, job->id);
			}
		}
	}
	json_free (j);
	job_clear (job);
	start_metadata (a);
	if (!metadata_running (a) && a->listed_once)
		debug_log ("amp", "thread details done: %zu listed, %zu live", a->nlisted, a->nlive);
	render (a);
}

/* The next request for thread details: the project names, then for
   each thread, newest first, its export and then its children. The
   thread's ID is put in `*id'; false if nothing is left to ask. */
static bool
next_metadata (Amp *a, enum MetaKind *kind, const char **id)
{
	if (!a->projects_started) {
		*kind = META_PROJECTS;
		*id = NULL;
		return true;
	}
	for (size_t pass = 0; pass < 2; pass++)
		for (size_t i = 0; i < (pass == 0 ? a->nlisted : a->nlive); i++) {
			const char *t = pass == 0 ? a->listed[i].id : a->live[i].id;
			if (map_get (a->exports_started, t) == NULL) {
				*kind = META_EXPORT;
				*id = t;
				return true;
			}
			if (map_get (a->children_started, t) == NULL) {
				*kind = META_CHILDREN;
				*id = t;
				return true;
			}
		}
	return false;
}

/* Fill the free job slots with read-only CLI requests; never block
   editor input. */
static void
start_metadata (Amp *a)
{
	char *amp = NULL;
	for (size_t s = 0; s < METADATA_JOBS; s++) {
		MetaJob *job = &a->jobs[s];
		if (job->proc != NULL)
			continue;
		enum MetaKind kind;
		const char *id;
		if (!next_metadata (a, &kind, &id))
			break;
		if (amp == NULL && (amp = find_amp ()) == NULL)
			return;
		if (kind == META_PROJECTS)
			a->projects_started = true;
		else
			map_set (kind == META_EXPORT ? a->exports_started : a->children_started, id, (void *) 1);
		char *query = kind == META_CHILDREN ? xasprintf ("parent:%s", id) : NULL;
		const char *projects[] = { amp, "projects", "list", "--json", NULL };
		const char *export[] = { amp, "threads", "export", id, NULL };
		const char *children[] = { amp, "threads", "search", query, "--json", "--limit", "500", NULL };
		job->a = a;
		job->kind = kind;
		job->id = id != NULL ? xstrdup (id) : NULL;
		job->proc = process_start (kind == META_PROJECTS ? projects : kind == META_EXPORT ? export : children,
			NULL, a->bp->dir, false, 0, 0, NULL, metadata_output, metadata_exit, job);
		free (query);
		if (job->proc == NULL) {
			/* Marked started all the same, lest it be tried forever. */
			if (kind == META_PROJECTS)
				a->projects_loaded = true;
			a->metadata_failed = true;
			job_clear (job);
		} else
			process_set_background (job->proc);
	}
	free (amp);
}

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
		debug_log ("amp", "list read: %zu threads", count);
	} else {
		char *why = amp_first_line (out, a->list_out.len);
		char *how = amp_describe_exit (status);
		a->list_error = why != NULL && !(WIFEXITED (status) && WEXITSTATUS (status) == 0) ? why
			: why != NULL ? xasprintf ("amp printed what is not a list: %s", why)
			: xasprintf ("amp %s", how);
		if (a->list_error != why)
			free (why);
		free (how);
	}
	sb_free (&a->list_out);
	sb_init (&a->list_out);
	start_metadata (a);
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
	const char *argv[10];
	int k = 0;
	argv[k++] = amp;
	argv[k++] = "threads";
	argv[k++] = "list";
	argv[k++] = "--json";
	if (a->show_archived)
		argv[k++] = "--include-archived";
	argv[k++] = "--limit";
	argv[k++] = lim;
	if (offset != 0) {
		argv[k++] = "--offset";
		argv[k++] = off;
	}
	argv[k] = NULL;
	a->list_offset = offset;
	a->list_limit = limit;
	a->list_archived = a->show_archived;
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
	for (size_t i = 0; i < METADATA_JOBS; i++)
		job_clear (&a->jobs[i]);
	a->projects_started = false;
	a->metadata_failed = false;
	map_free (a->exports_started, NULL);
	a->exports_started = map_new ();
	map_free (a->children_started, NULL);
	a->children_started = map_new ();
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
		a->top_noise = amp_first_line (s, len);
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
	if (any) {
		if (a->listed_once)
			start_metadata (a);
		render (a);
	}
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
	char *how = amp_describe_exit (status);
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
	for (size_t i = 0; i < METADATA_JOBS; i++)
		job_clear (&a->jobs[i]);
	sb_free (&a->list_out);
	sb_free (&a->top_line);
	listed_clear (a->listed, a->nlisted);
	map_free (a->listed_ids, NULL);
	map_free (a->unarchived_ids, NULL);
	map_free (a->archived_ids, NULL);
	map_free (a->user_archived, NULL);
	map_free (a->puck_ids, NULL);
	live_clear (a);
	map_free (a->live_ids, NULL);
	map_free (a->projects, free);
	map_free (a->project_names, free);
	map_free (a->project_ids, free);
	map_free (a->parents, free);
	map_free (a->exports_started, NULL);
	map_free (a->children_started, NULL);
	map_free (a->folded_threads, NULL);
	layout_free (&a->shown);
	free (a->list_error);
	free (a->top_noise);
	free (a->top_error);
	free (a->filter);
	map_free (a->folded, NULL);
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
	return tasks != NULL ? xstrdup (tasks->bp->dir) : xstrdup (cur_bp->dir);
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
		const char *continue_argv[] = { amp, "threads", "continue", id, NULL };
		const char *puck_argv[] = { amp, "-m", "puck", NULL };
		const char **argv = strcmp (id, PUCK_ID) == 0 ? puck_argv : continue_argv;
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

bool
amp_open_thread (const char *id, const char *title, bool select)
{
	return open_task (id, title, select);
}

bool
amp_start_terminal (const char *const *args, const char *name, const char *dir)
{
	char *amp = find_amp_or_say ();
	if (amp == NULL)
		return false;
	size_t n = 0;
	while (args[n] != NULL)
		n++;
	const char **argv = xmalloc ((n + 2) * sizeof *argv);
	argv[0] = amp;
	memcpy (argv + 1, args, (n + 1) * sizeof *argv);
	Window *from = cur_wp;
	Window *wp = task_window (from, NULL);
	if (wp != cur_wp)
		window_set_current (wp);
	Buffer *bp = terminal_start (NULL, name, argv, "amp", dir);
	if (bp == NULL)
		for (Window *w = head_wp; w != NULL; w = w->next)
			if (w == from)
				window_set_current (from);
	free (argv);
	free (amp);
	return bp != NULL;
}

/* The directory `tree', a URI, if it is one here; or NULL. */
static char *
tree_dir (const char *tree)
{
	char *path = tree != NULL ? lsp_uri_to_path (tree) : NULL;
	if (path != NULL && file_is_dir (path))
		return path;
	free (path);
	return NULL;
}

char *
amp_project_dir (const char *name)
{
	if (tasks == NULL || name == NULL || *name == '\0')
		return NULL;
	for (size_t i = 0; i < tasks->nlisted; i++)
		if (strcasecmp (project_of (tasks, tasks->listed[i].id, &tasks->listed[i],
					   live_get (tasks, tasks->listed[i].id)), name) == 0) {
			char *dir = tree_dir (tasks->listed[i].tree);
			if (dir != NULL)
				return dir;
		}
	return NULL;
}

int64_t
amp_project_recent (const char *name)
{
	if (tasks == NULL || name == NULL || *name == '\0')
		return 0;
	const char *slash = strrchr (name, '/');
	const char *short_name = slash != NULL ? slash + 1 : name;
	size_t n;
	View *v = all_views (tasks, &n);
	int64_t best = 0;
	for (size_t i = 0; i < n; i++)
		if (strcasecmp (v[i].project, name) == 0 || strcasecmp (v[i].project, short_name) == 0) {
			int64_t when = v[i].timed && v[i].when > 0 ? v[i].when : (int64_t) (n - i);
			best = MAX (best, when);
		}
	free (v);
	return best;
}

void
amp_tasks_relist (void)
{
	if (tasks == NULL)
		return;
	start_top (tasks);
	relist (tasks);
	render (tasks);
}

static Amp *
check_tasks (void)
{
	if (cur_bp->amp == NULL)
		minibuf_error ("Not in the Amp tasks buffer");
	return cur_bp->amp;
}

/* The line of the listing at `o', or NULL. */
static const Line *
line_at (const Amp *a, size_t o)
{
	size_t line = buffer_offset_to_line (a->bp, o);
	return line < a->shown.nlines ? &a->shown.lines[line] : NULL;
}

/* The thread on the line at `o', or NULL. */
static const Row *
row_at (const Amp *a, size_t o)
{
	const Line *ln = line_at (a, o);
	return ln != NULL && ln->kind == LINE_THREAD ? &a->shown.rows[ln->index] : NULL;
}

static bool
open_row (const Row *r, bool select)
{
	/* Copied: opening it shows the listing again. */
	char *id = xstrdup (r->id), *title = xstrdup (r->title);
	bool ok = open_task (id, title, select);
	free (id);
	free (title);
	return ok;
}

/* Fold or unfold what the line at point is in: its space, or on the
   Spaces line every space (all are folded unless all are already). */
static bool
toggle_at_point (Amp *a)
{
	const Line *ln = line_at (a, buffer_pt (a->bp));
	const Layout *L = &a->shown;
	if (ln == NULL || ln->kind == LINE_TEXT) {
		minibuf_error ("No space on this line");
		return false;
	}
	if (ln->kind == LINE_SPACES) {
		bool fold = false;
		for (size_t i = 0; i < L->nspaces; i++)
			if (!L->spaces[i].puck)
				fold |= !L->spaces[i].folded;
		for (size_t i = 0; i < L->nspaces; i++)
			if (!L->spaces[i].puck) {
				if (fold)
					map_set (a->folded, L->spaces[i].name, (void *) 1);
				else
					map_remove (a->folded, L->spaces[i].name);
			}
	} else if (ln->kind == LINE_THREAD && L->rows[ln->index].children) {
		const char *id = L->rows[ln->index].id;
		if (map_get (a->folded_threads, id) != NULL)
			map_remove (a->folded_threads, id);
		else
			map_set (a->folded_threads, id, (void *) 1);
	} else if (ln->kind == LINE_SPACE && L->spaces[ln->index].folded)
		map_remove (a->folded, L->spaces[ln->index].name);
	else
		map_set (a->folded, ln->kind == LINE_SPACE ? L->spaces[ln->index].name : L->rows[ln->index].space,
			 (void *) 1);
	render (a);
	return true;
}

/* Open the thread at point, or fold or unfold the space there. */
static bool
open_at_point (bool select)
{
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	const Line *ln = line_at (a, buffer_pt (cur_bp));
	if (ln != NULL && ln->kind == LINE_THREAD)
		return open_row (&a->shown.rows[ln->index], select);
	if (select && ln != NULL && (ln->kind == LINE_SPACE || ln->kind == LINE_SPACES))
		return toggle_at_point (a);
	minibuf_error ("No thread on this line");
	return false;
}

/* Whether byte `i' of the line at `lo' is in what says N starts a
   thread. */
static bool
on_new_link (const Amp *a, size_t lo, size_t i)
{
	const Layout *L = &a->shown;
	return L->new_len > 0 && buffer_offset_to_line (a->bp, lo) == 1 && i >= L->new_col &&
		i < L->new_col + L->new_len;
}

bool
amp_link_at (Buffer *bp, size_t lo, size_t i, LinkSpan *span, char **target, enum LinkKind *kind)
{
	if (bp->amp == NULL)
		return false;
	const Line *ln = line_at (bp->amp, lo);
	const Layout *L = &bp->amp->shown;
	if (on_new_link (bp->amp, lo, i)) {
		*span = (LinkSpan) { L->new_col, L->new_col + L->new_len };
		*target = xstrdup ("A new Amp thread, from the mode dial");
		*kind = LINK_TERMINAL;
		return true;
	}
	if (ln != NULL && ln->kind == LINE_SPACE) {
		const Space *sp = &L->spaces[ln->index];
		if (i < sp->name_col || i >= sp->name_col + sp->name_len)
			return false;
		*span = (LinkSpan) { sp->name_col, sp->name_col + sp->name_len };
		*target = xasprintf ("%s: %zu thread%s", *sp->name != '\0' ? sp->name : NO_SPACE, sp->count,
				     sp->count == 1 ? "" : "s");
		*kind = LINK_FOLD;
		return true;
	}
	const Row *r = ln != NULL && ln->kind == LINE_THREAD ? &L->rows[ln->index] : NULL;
	if (r != NULL && r->children && i >= r->fold_col && i < r->title_col) {
		*span = (LinkSpan) { r->fold_col, r->title_col - 1 };
		*target = xstrdup ("Fold or unfold child threads");
		*kind = LINK_FOLD;
		return true;
	}
	if (r == NULL || r->title_len == 0 || i < r->title_col || i >= r->title_col + r->title_len)
		return false;
	*span = (LinkSpan) { r->title_col, r->title_col + r->title_len };
	*target = xasprintf ("Amp thread %s", r->id);
	*kind = LINK_TERMINAL;
	return true;
}

bool
amp_follow_link (size_t o)
{
	Buffer *bp = cur_bp;
	size_t lo = buffer_start_of_line (bp, o);
	LinkSpan span;
	char *target;
	enum LinkKind kind;
	if (!amp_link_at (bp, lo, o - lo, &span, &target, &kind))
		return false;
	free (target);
	if (on_new_link (bp->amp, lo, o - lo))
		/* The dial reads the keyboard and mouse itself, once the click
		   is done with. */
		run_command_after_click ("amp-new-thread");
	else if (kind == LINK_FOLD)
		toggle_at_point (bp->amp);
	else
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
		{ "\\TAB", "amp-tasks-toggle" },
		{ "\\SPC", "amp-tasks-toggle" },
		{ "c", "amp-tasks-toggle" },
		{ "a", "amp-tasks-archive" },
		{ "u", "amp-tasks-unarchive" },
		{ "A", "amp-tasks-archived" },
		{ "P", "amp-tasks-puck" },
		{ "g", "amp-tasks-refresh" },
		{ "+", "amp-tasks-more" },
		{ "/", "amp-tasks-filter" },
		{ "w", "amp-tasks-copy-id" },
		{ "f", "amp-tasks-find-file" },
		{ "v", "amp-tasks-magit" },
		{ "n", "amp-tasks-next" },
		{ "N", "amp-new-thread" },
		{ "p", "amp-tasks-previous" },
		{ "q", "quit-window" },
	};
	amp_map = keymap_new ();
	for (size_t i = 0; i < sizeof bindings / sizeof bindings[0]; i++)
		keymap_bind (amp_map, bindings[i].keys, bindings[i].func);
	for (char d = '1'; d <= '9'; d++) {
		char key[2] = { d, '\0' };
		keymap_bind (amp_map, key, "amp-tasks-open-number");
	}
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
	a->unarchived_ids = map_new ();
	a->archived_ids = map_new ();
	a->user_archived = map_new ();
	a->puck_ids = map_new ();
	a->live_ids = map_new ();
	a->projects = map_new ();
	a->project_names = map_new ();
	a->project_ids = map_new ();
	a->parents = map_new ();
	a->exports_started = map_new ();
	a->children_started = map_new ();
	for (size_t i = 0; i < METADATA_JOBS; i++)
		sb_init (&a->jobs[i].out);
	a->folded_threads = map_new ();
	a->folded = map_new ();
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
	start_metadata (a);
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
F_amp_tasks_toggle (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Amp *a = check_tasks ();
	return a != NULL && toggle_at_point (a);
}

/* Archive or unarchive the thread at point in `*Amp Tasks*' or the
   thread of the current terminal buffer. If `toggle', archive when
   unarchived and unarchive when archived; otherwise unarchive if
   `unarchive'. */
static bool
archive_current_thread (bool unarchive, bool toggle)
{
	Amp *a = cur_bp->amp != NULL ? cur_bp->amp : tasks;
	char *id = NULL, *title = NULL;
	bool was_archived = false;
	if (cur_bp->amp != NULL) {
		const Row *r = row_at (cur_bp->amp, buffer_pt (cur_bp));
		if (r == NULL) {
			minibuf_error ("No thread on this line");
			return false;
		}
		if (strcmp (r->id, PUCK_ID) == 0) {
			minibuf_error ("Puck has no thread ID to archive");
			return false;
		}
		id = xstrdup (r->id);
		title = xstrdup (r->title);
		was_archived = r->status == ST_ARCHIVED;
	} else if (cur_bp->amp_thread != NULL) {
		if (strcmp (cur_bp->amp_thread, PUCK_ID) == 0) {
			minibuf_error ("Puck has no thread ID to archive");
			return false;
		}
		id = xstrdup (cur_bp->amp_thread);
		const Listed *l = a != NULL ? listed_get (a, id) : NULL;
		const Live *lv = a != NULL ? live_get (a, id) : NULL;
		const char *t = lv != NULL && lv->title != NULL && *lv->title != '\0' ? lv->title
			: l != NULL && l->title != NULL ? l->title : NULL;
		title = xstrdup_or_null (t);
		was_archived = thread_is_archived (a, id, l, lv);
	} else {
		minibuf_error ("Not in the Amp tasks buffer or an Amp thread");
		return false;
	}

	bool do_unarchive = toggle ? was_archived : unarchive;
	char *amp = find_amp_or_say ();
	if (amp == NULL) {
		free (id);
		free (title);
		return false;
	}
	const char *argv[6];
	int k = 0;
	argv[k++] = amp;
	argv[k++] = "threads";
	argv[k++] = "archive";
	if (do_unarchive)
		argv[k++] = "--unarchive";
	argv[k++] = id;
	argv[k] = NULL;
	StrBuf out, err;
	sb_init (&out);
	sb_init (&err);
	const char *dir = a != NULL ? a->bp->dir : cur_bp->dir;
	int rc = process_run_in (dir, argv, NULL, NULL, 0, &out, &err);
	free (amp);
	if (rc != 0) {
		const char *msg = err.len > 0 ? err.s : out.len > 0 ? out.s : NULL;
		size_t mlen = err.len > 0 ? err.len : out.len;
		char *why = msg != NULL ? amp_first_line (msg, mlen) : NULL;
		minibuf_error ("Cannot %s %s%s%s", do_unarchive ? "unarchive" : "archive", id,
			       why != NULL ? ": " : "", why != NULL ? why : "");
		free (why);
		sb_free (&out);
		sb_free (&err);
		free (id);
		free (title);
		return false;
	}
	sb_free (&out);
	sb_free (&err);

	if (thread_archived == NULL)
		thread_archived = map_new ();
	map_set (thread_archived, id, (void *) (uintptr_t) (do_unarchive ? 2 : 1));
	if (a != NULL) {
		map_set (a->user_archived, id, (void *) (uintptr_t) (do_unarchive ? 2 : 1));
		if (do_unarchive) {
			map_remove (a->archived_ids, id);
			map_set (a->unarchived_ids, id, (void *) 1);
		} else {
			map_set (a->archived_ids, id, (void *) 1);
			map_remove (a->unarchived_ids, id);
		}
		Listed *l = listed_get (a, id);
		if (l != NULL)
			l->archived = !do_unarchive;
		render (a);
	}
	if (title != NULL && *title != '\0')
		minibuf_write ("%s %s (%s)", do_unarchive ? "Unarchived" : "Archived", id, title);
	else
		minibuf_write ("%s %s", do_unarchive ? "Unarchived" : "Archived", id);
	free (id);
	free (title);
	return true;
}

static bool
F_amp_tasks_archive (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return archive_current_thread (false, true);
}

static bool
F_amp_tasks_unarchive (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return archive_current_thread (true, false);
}

static bool
F_amp_tasks_archived (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	a->show_archived = !a->show_archived;
	relist (a);
	render (a);
	minibuf_write (a->show_archived ? "Showing archived threads" : "Hiding archived threads");
	return true;
}

static bool
F_amp_tasks_puck (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Amp *a = cur_bp->amp != NULL ? cur_bp->amp : tasks;
	if (a != NULL) {
		for (size_t i = 0; i < a->shown.nrows; i++)
			if (a->shown.rows[i].puck) {
				const Row *r = &a->shown.rows[i];
				if (cur_bp == a->bp) {
					size_t o = a->shown.starts[r->line] + r->title_col;
					buffer_goto_offset (cur_bp, o);
					cur_bp->goalc = buffer_calculate_goalc (cur_bp, o);
				}
				return open_row (r, true);
			}
		size_t n = 0;
		View *v = all_views (a, &n);
		for (size_t i = 0; i < n; i++)
			if (v[i].puck) {
				char *id = xstrdup (v[i].id), *title = xstrdup (v[i].title);
				free (v);
				bool ok = open_task (id, title, true);
				free (id);
				free (title);
				return ok;
			}
		free (v);
	}
	return open_task (PUCK_ID, PUCK_SPACE, true);
}

/* Move over `n' threads and spaces, back if `n' is negative, to the
   title or name of the last. */
static bool
move_items (long n)
{
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	const Layout *L = &a->shown;
	size_t line = buffer_offset_to_line (cur_bp, buffer_pt (cur_bp)), to = NOPOS;
	for (long k = labs (n); k > 0; k--) {
		size_t next = next_item (L, line, n > 0, false);
		if (next == NOPOS)
			break;
		line = to = next;
	}
	if (to == NOPOS)
		return false;
	size_t o = L->starts[to] + item_col (L, to);
	buffer_goto_offset (cur_bp, o);
	cur_bp->goalc = buffer_calculate_goalc (cur_bp, o);
	return true;
}

static bool
F_amp_tasks_next (long uniarg, Args *args)
{
	long n = 1;
	if (!noarg (args) && !int_or_uniarg (args, &n, uniarg))
		return false;
	return move_items (n);
}

static bool
F_amp_tasks_previous (long uniarg, Args *args)
{
	long n = 1;
	if (!noarg (args) && !int_or_uniarg (args, &n, uniarg))
		return false;
	return move_items (-n);
}

static bool
F_amp_tasks_open_number (long uniarg, Args *args)
{
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	long n = 0;
	if (noarg (args)) {
		Keystroke key = lastkey ();
		if (key >= '1' && key <= '9')
			n = (long) (key - '0');
	} else if (!int_or_uniarg (args, &n, uniarg))
		return false;
	for (size_t i = 0; i < a->shown.nrows; i++)
		if (a->shown.rows[i].number == n && n != 0) {
			const Row *r = &a->shown.rows[i];
			size_t o = a->shown.starts[r->line] + r->title_col;
			buffer_goto_offset (cur_bp, o);
			cur_bp->goalc = buffer_calculate_goalc (cur_bp, o);
			return open_row (r, true);
		}
	minibuf_error ("No thread numbered %ld", n);
	return false;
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
			if (*v[i].project != '\0' && !v[i].puck) {
				uintptr_t c = (uintptr_t) map_get (counts, v[i].project);
				if (c == 0)
					sv_push (&names, v[i].project);
				map_set (counts, v[i].project, (void *) (c + 1));
			} else if (v[i].puck) {
				uintptr_t c = (uintptr_t) map_get (counts, PUCK_SPACE);
				map_set (counts, PUCK_SPACE, (void *) (c + 1));
			}
		if (names.n > 1)
			qsort (names.v, names.n, sizeof *names.v, compare_names);
		StrVec all_names = { NULL, 0, 0 };
		if (map_get (counts, PUCK_SPACE) != NULL)
			sv_push (&all_names, PUCK_SPACE);
		for (size_t i = 0; i < names.n; i++)
			sv_push (&all_names, names.v[i]);
		sv_push (&notes, a->filter != NULL ? "show every thread" : "shown");
		for (size_t i = 0; i < all_names.n; i++) {
			uintptr_t c = (uintptr_t) map_get (counts, all_names.v[i]);
			char *note = xasprintf ("%lu thread%s", (unsigned long) c, c == 1 ? "" : "s");
			sv_push (&notes, note);
			free (note);
		}
		/* Without a filter, RET picks the space of the thread or space
		   at point; with one, it shows them all again. */
		int def = 0;
		const Line *ln = line_at (a, buffer_pt (cur_bp));
		const char *here = ln == NULL ? NULL : ln->kind == LINE_THREAD ? a->shown.rows[ln->index].space
			: ln->kind == LINE_SPACE ? a->shown.spaces[ln->index].name : NULL;
		for (size_t i = 0; a->filter == NULL && here != NULL && i < all_names.n; i++)
			if (strcmp (all_names.v[i], here) == 0)
				def = (int) i + 1;
		StrVec items = { NULL, 0, 0 };
		sv_push (&items, ALL_SPACES);
		for (size_t i = 0; i < all_names.n; i++)
			sv_push (&items, all_names.v[i]);
		choice = picker_read_name ("Show space: ", &items, &notes, NULL, true, def);
		sv_clear (&items);
		free (items.v);
		sv_clear (&all_names);
		free (all_names.v);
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
	if (*choice != '\0' && strcmp (choice, ALL_SPACES) != 0) {
		a->filter = choice;
		/* What is asked for is shown. */
		map_remove (a->folded, choice);
	} else
		free (choice);
	render (a);
	return true;
}

static bool
F_amp_tasks_copy_id (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	const char *id = NULL;
	if (cur_bp->amp != NULL) {
		const Row *r = row_at (cur_bp->amp, buffer_pt (cur_bp));
		if (r == NULL) {
			minibuf_error ("No thread on this line");
			return false;
		}
		id = r->id;
	} else if (cur_bp->amp_thread != NULL)
		id = cur_bp->amp_thread;
	else {
		minibuf_error ("Not in the Amp tasks buffer");
		return false;
	}
	estr_free (kill_ring_text);
	kill_ring_text = NULL;
	kill_ring_push (ev_cstr (id));
	minibuf_write ("%s", id);
	return true;
}

/* Whether the thread `id' runs in an Orb, in `*orb'; false, having said
   why, if Amp cannot tell. */
static bool
thread_in_orb (const char *id, bool *orb)
{
	if (executors == NULL)
		executors = map_new ();
	const char *known = map_get (executors, id);
	if (known == NULL) {
		char *amp = find_amp_or_say ();
		if (amp == NULL)
			return false;
		minibuf_write ("Asking Amp where %s runs...", id);
		const char *argv[] = { amp, "threads", "export", id, NULL };
		StrBuf out, err;
		sb_init (&out);
		sb_init (&err);
		int st = process_run (argv, NULL, NULL, 0, &out, &err);
		minibuf_clear ();
		free (amp);
		Json *j = st == 0 ? amp_parse_output (out.s, out.len, '{', '}') : NULL;
		const char *type = json_field (json_get (j, "meta"), "executorType");
		if (type != NULL) {
			map_set (executors, id, xstrdup (type));
			known = map_get (executors, id);
		} else {
			char *why = amp_first_line (err.s, err.len);
			if (why == NULL)
				why = amp_first_line (out.s, out.len);
			minibuf_error ("Cannot tell where %s runs: %s", id,
				       why != NULL ? why : st != 0 ? "amp threads export failed"
				       : "amp threads export gave no executor type");
			free (why);
		}
		json_free (j);
		sb_free (&out);
		sb_free (&err);
		if (known == NULL)
			return false;
	}
	*orb = strcmp (known, "sandbox") == 0;
	return true;
}

/* The thread on point's line, its working directory in `*dir' and its
   machine in `*r' (NULL for this one, else its Orb); false, having said
   why, if it has none. */
static bool
thread_place (Remote **r, char **dir)
{
	Amp *a = check_tasks ();
	if (a == NULL)
		return false;
	const Row *row = row_at (a, buffer_pt (cur_bp));
	if (row == NULL) {
		minibuf_error ("No thread on this line");
		return false;
	}
	char *id = xstrdup (row->id);
	const Listed *l = listed_get (a, id);
	char *path = l != NULL && l->tree != NULL ? lsp_uri_to_path (l->tree) : NULL;
	bool orb, ok = thread_in_orb (id, &orb);
	if (ok && orb) {
		*r = remote_get (id, NULL, NULL);
		*dir = path != NULL ? path : xstrdup ("~");
		path = NULL;
		ok = *r != NULL;
		if (!ok)
			minibuf_error ("%s", remote_last_error ());
	} else if (ok) {
		*r = NULL;
		if (path == NULL || !file_is_dir (path)) {
			minibuf_error ("%s runs here, but its directory %s is not here", id,
				       path != NULL ? path : "is not known");
			ok = false;
		} else {
			*dir = path;
			path = NULL;
		}
	}
	free (path);
	free (id);
	return ok;
}

static bool
F_amp_tasks_find_file (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Remote *r;
	char *dir;
	if (!thread_place (&r, &dir))
		return false;
	bool ok = r != NULL ? dired_remote (r, dir) : dired (dir);
	free (dir);
	return ok;
}

static bool
F_amp_tasks_magit (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	Remote *r;
	char *dir;
	if (!thread_place (&r, &dir))
		return false;
	bool ok = magit_status_in (r, dir);
	free (dir);
	return ok;
}

void
amp_mode_init (void)
{
	lisp_func_new ("amp-tasks", F_amp_tasks, true,
		       "List your Amp threads in their spaces, with their live status, to open\n"
		       "each in its Amp TUI.\n"
		       "Puck conversations are shown first under Puck; a space holds the\n"
		       "threads of one project, resolved by project ID, newest first with\n"
		       "children nested under their parent. The threads are those\n"
		       "`amp threads list' gives; their status (working, idle, offline,\n"
		       "archived, or unknown if `amp top' does not report the thread) comes\n"
		       "from one `amp top', kept running while the list is, and the list\n"
		       "follows it as it changes.\n"
		       "\n"
		       "RET, `o' or a click on a title opens the thread in another window,\n"
		       "running `amp threads continue' in a terminal, or switches to the one\n"
		       "already running; `>' marks the threads that have one. C-x o comes\n"
		       "back. C-o shows the thread without leaving the list. The digits 1\n"
		       "to 9 open the threads numbered so at the right, `P' opens Puck, and\n"
		       "`N' starts a new thread, with amp-new-thread.\n"
		       "TAB folds a parent's children, or a leaf's space. RET on a space\n"
		       "folds or unfolds it; TAB on the Spaces\n"
		       "line, every space. `a' archives or unarchives the thread at point (or\n"
		       "the thread of the current terminal buffer), `u' unarchives it, and `A'\n"
		       "toggles showing archived threads in the list. `/' shows the threads\n"
		       "of one space, `g' lists them again, `+' lists more, `w' copies the\n"
		       "thread ID, `n' and `p' move between threads and spaces and `q' quits.\n"
		       "`f' lists the thread's working directory and `v' shows the Git\n"
		       "status there; for a thread in an Orb (an Amp sandbox), that of the\n"
		       "Orb, its files edited there directly.\n"
		       "The program run is `amp-program'.");
	lisp_func_new ("amp-tasks-open", F_amp_tasks_open, true,
		       "Open the Amp thread on this line in its TUI, in another window, and\n"
		       "select it; on a space, fold or unfold it. The thread has one\n"
		       "terminal, reused while Amp runs there.");
	lisp_func_new ("amp-tasks-display", F_amp_tasks_display, true,
		       "Show the Amp thread on this line in its TUI, in another window,\n"
		       "staying in the list.");
	lisp_func_new ("amp-tasks-toggle", F_amp_tasks_toggle, true,
		       "Fold or unfold a parent's children, fold a leaf's space, or toggle the\n"
		       "space on it. On the Spaces line, fold every space, or unfold them\n"
		       "all if they are folded.");
	lisp_func_new ("amp-tasks-archive", F_amp_tasks_archive, true,
		       "Archive the Amp thread on this line (or of the current Amp terminal\n"
		       "buffer), or unarchive it if it is archived.");
	lisp_func_new ("amp-tasks-unarchive", F_amp_tasks_unarchive, true,
		       "Unarchive the Amp thread on this line (or of the current Amp terminal\n"
		       "buffer).");
	lisp_func_new ("amp-tasks-archived", F_amp_tasks_archived, true,
		       "Toggle showing archived threads in the Amp tasks list.");
	lisp_func_new ("amp-tasks-puck", F_amp_tasks_puck, true,
		       "Open the newest Puck thread in its Amp TUI, or start Puck with\n"
		       "`amp -m puck' if there is none.");
	lisp_func_new ("amp-tasks-next", F_amp_tasks_next, true,
		       "Move to the next thread or space, or the ARGth.");
	lisp_func_new ("amp-tasks-previous", F_amp_tasks_previous, true,
		       "Move to the previous thread or space, or the ARGth.");
	lisp_func_new ("amp-tasks-open-number", F_amp_tasks_open_number, true,
		       "Open the Amp thread numbered N at the right, as amp-tasks-open does.\n"
		       "Typed as a digit, N is that digit.");
	lisp_func_new ("amp-tasks-refresh", F_amp_tasks_refresh, true,
		       "List the Amp threads again, and restart `amp top' if it stopped.");
	lisp_func_new ("amp-tasks-more", F_amp_tasks_more, true,
		       "List the next page of older Amp threads.");
	lisp_func_new ("amp-tasks-filter", F_amp_tasks_filter, true,
		       "Show only the Amp threads of the space PROJECT, or all if it is\n"
		       "empty. Interactively, RET picks the space at point, or all of them\n"
		       "if one is shown already.");
	lisp_func_new ("amp-tasks-copy-id", F_amp_tasks_copy_id, true,
		       "Copy the ID of the Amp thread on this line (or of the current Amp\n"
		       "terminal buffer) into the kill ring.");
	lisp_func_new ("amp-tasks-find-file", F_amp_tasks_find_file, true,
		       "List the working directory of the Amp thread on this line in Dired.\n"
		       "For a thread in an Orb (an Amp sandbox), that is the directory in the\n"
		       "Orb, reached through the thread's Amp portal with the Amp CLI's login\n"
		       "(see `amp-orb-tunnel-program'): its files are read and saved there,\n"
		       "and buffers follow them as Amp changes them (see\n"
		       "`global-auto-revert-mode'). For a thread here, the directory here.");
	lisp_func_new ("amp-tasks-magit", F_amp_tasks_magit, true,
		       "Show the Git status of the working directory of the Amp thread on\n"
		       "this line, as `magit-status' does: in its Orb for a thread in one, git\n"
		       "running there, as for `amp-tasks-find-file'.");
	amp_new_init ();
}
