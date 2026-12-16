/* Language Server Protocol client: the editor's side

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

/* A buffer visiting a C, C++, Objective-C or Python file is followed by
   clangd or pyright-langserver, found on PATH, with the closest
   directory above it holding .git as the project root (or none, for a
   single file). There is one server for each program and root, so a
   project in two languages has two.

   Nothing here waits for a server. Changes are collected as the buffer
   changes, and sent once a command is done (or the editor is idle), to
   the server's thread, which works out positions in its own copy of the
   text. Answers come back as events, read when the editor waits for a
   key; each is checked against the request it answers, which only the
   latest of its kind may be: an answer about a buffer or a point that
   has changed since is dropped. What an answer does to the screen, a
   jump or a picker or a rename, is done between commands, never while
   the minibuffer or a picker is read.

   A buffer larger than LSP_MAX_DOC is not sent (and is closed, should
   it grow past that); otherwise the whole text is copied once, when it
   is opened, and after that only changes, unless more of them pile up
   unsent than LSP_MAX_PENDING bytes or LSP_MAX_PENDING_CHANGES edits,
   when the whole text is sent once instead. While a server's thread
   has more than LSP_MAX_PENDING bytes it has not taken, the whole text
   is sent, and takes the place of the text waiting; should the thread
   be stuck, with LSP_MAX_QUEUED bytes or LSP_MAX_JOBS jobs waiting, the
   server is stopped, saying so, as changes cannot be dropped. */

#include "xzile.h"
#include "lsp.h"
#include "tui.h"

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#define POPUP_ROWS 10
#define MAX_JUMPS 64
#define SHUTDOWN_WAIT_MS 1500
#define LSP_KIND 0x4C

/*--------------------------------------------------------------------------
 * Languages.
 *--------------------------------------------------------------------------*/

typedef struct {
	const char *program;
	const char *const *args;
	const char *what;	/* For messages. */
} ServerKind;

static const char *const pyright_args[] = { "--stdio", NULL };

static const ServerKind server_kinds[] = {
	{ "clangd", NULL, "C, C++ and Objective-C" },
	{ "pyright-langserver", pyright_args, "Python" },
};

static const struct {
	const char *ext;
	const char *language;
	int kind;
} languages[] = {
	{ "c", "c", 0 }, { "h", "c", 0 },
	{ "cc", "cpp", 0 }, { "cpp", "cpp", 0 }, { "cxx", "cpp", 0 }, { "c++", "cpp", 0 }, { "C", "cpp", 0 },
	{ "hh", "cpp", 0 }, { "hpp", "cpp", 0 }, { "hxx", "cpp", 0 }, { "h++", "cpp", 0 }, { "H", "cpp", 0 },
	{ "inl", "cpp", 0 }, { "ipp", "cpp", 0 }, { "tpp", "cpp", 0 }, { "cppm", "cpp", 0 }, { "ixx", "cpp", 0 },
	{ "m", "objective-c", 0 }, { "mm", "objective-cpp", 0 },
	{ "py", "python", 1 }, { "pyi", "python", 1 },
};

/* The entry of `languages' for `path', or -1. */
static int
language_of (const char *path)
{
	if (path == NULL)
		return -1;
	const char *slash = strrchr (path, '/');
	const char *dot = strrchr (slash != NULL ? slash + 1 : path, '.');
	if (dot == NULL || dot[1] == '\0' || dot == (slash != NULL ? slash + 1 : path))
		return -1;
	for (size_t i = 0; i < sizeof languages / sizeof languages[0]; i++)
		if (strcmp (dot + 1, languages[i].ext) == 0)
			return (int) i;
	return -1;
}

/*--------------------------------------------------------------------------
 * State.
 *--------------------------------------------------------------------------*/

enum DocState {
	DOC_FINDING,		/* Looking for the server and root. */
	DOC_OPEN,		/* Followed by `srv'. */
	DOC_LARGE,		/* Too large to send; `srv' kept. */
	DOC_NONE,		/* No server (`missing' if not found). */
	DOC_EXITED,		/* Its server exited. */
};

struct LspDoc {
	LspDoc *next;
	unsigned id;
	Buffer *bp;
	int lang;		/* Index in `languages'. */
	enum DocState state;
	LspServer *srv;
	char *real, *uri;
	long version;
	bool missing;
	bool asked;		/* A command waits for the server to be found. */
	bool dirty;		/* Changed since last sent. */
	bool full;		/* Send all the text, not `changes'. */
	LspChange *changes;
	size_t nchanges, cap, pending;
	LspJobRef queued;	/* The change posted last. */
};

static LspDoc *docs;
static unsigned next_doc_id;
static LspServer *servers;
static unsigned long next_token;
static bool started;

/* A request for a definition, references or a rename: only the latest
   is answered. */
static struct {
	bool active, sent, answered;
	enum LspJobKind kind;
	unsigned long token;
	Buffer *bp;
	unsigned doc;
	LspServer *srv;
	size_t offset;
	unsigned long edits;
	char *name;		/* The new name, or the old, for messages. */
	char *old;
	Buffer **snap_bp;	/* Rename: the buffers then, and their changes. */
	size_t *snap_changes, nsnap;
} nav;

/* The completion being typed. */
static struct {
	bool active;
	Buffer *bp;
	LspDoc *doc;
	size_t start;		/* Where the word completed starts. */
	bool trigger;		/* Started by a trigger character. */
	bool is_explicit;
	unsigned long token;	/* Of the latest request. */
	long req_delta;		/* Bytes added since that request. */
	LspItem *items;		/* The latest answer, */
	size_t nitems;
	bool answered, incomplete;
	size_t items_offset;	/* asked about this point, */
	long items_delta;	/* with this many bytes added since. */
	size_t *shown;		/* Indices of the items that match. */
	size_t nshown;
	int sel, top;
	bool moved;		/* The selection was moved by the user. */
	bool visible;
	/* Dismissed with C-g: not shown again for this word. */
	Buffer *quiet_bp;
	size_t quiet_start;
} cs;

/* What the command loop is to do, between commands. */
static LspEvent *result;
static char *notice;
static bool notice_error;

static Marker *jumps[MAX_JUMPS];
static size_t njumps;

static LispFunc *self_insert_fn, *backward_delete_fn;
static LispFunc *next_fn, *prev_fn, *accept_fn, *dismiss_fn, *next_page_fn, *prev_page_fn, *complete_fn;

static void draw_popup (void *data);

/*--------------------------------------------------------------------------
 * Events and jobs.
 *--------------------------------------------------------------------------*/

static pthread_mutex_t event_lock = PTHREAD_MUTEX_INITIALIZER;
static LspEvent *events, **events_tail = &events;
static int event_pipe[2] = { -1, -1 };
static void (*waker) (void);

void
lsp_set_waker (void (*fn) (void))
{
	waker = fn;
}

LspEvent *
lsp_event_new (enum LspEventKind kind, LspServer *srv)
{
	LspEvent *ev = xzalloc (sizeof (LspEvent));
	ev->kind = kind;
	ev->srv = srv;
	return ev;
}

static void
free_items_of (LspItem *items, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		LspItem *it = &items[i];
		free (it->label);
		free (it->detail);
		free (it->filter);
		free (it->sort);
		free (it->text);
		for (size_t k = 0; k < it->nextra; k++)
			free (it->extra[k].text);
		free (it->extra);
	}
	free (items);
}

void
lsp_event_free (LspEvent *ev)
{
	if (ev == NULL)
		return;
	free (ev->message);
	free (ev->exe);
	free (ev->root);
	free (ev->real);
	free (ev->triggers);
	free_items_of (ev->items, ev->nitems);
	for (size_t i = 0; i < ev->nlocs; i++) {
		free (ev->locs[i].path);
		free (ev->locs[i].real);
		free (ev->locs[i].preview);
	}
	free (ev->locs);
	for (size_t i = 0; i < ev->nfiles; i++) {
		LspFileEdit *f = &ev->files[i];
		free (f->path);
		free (f->real);
		for (size_t k = 0; k < f->nedits; k++)
			free (f->edits[k].text);
		free (f->edits);
	}
	free (ev->files);
	free (ev);
}

void
lsp_post_event (LspEvent *ev)
{
	ev->next = NULL;
	pthread_mutex_lock (&event_lock);
	bool was_empty = events == NULL;
	*events_tail = ev;
	events_tail = &ev->next;
	pthread_mutex_unlock (&event_lock);
	if (was_empty) {
		if (write (event_pipe[1], "", 1) < 0) { /* Full: already awake. */ }
		if (waker != NULL)
			waker ();
	}
}

void
lsp_job_free (LspJob *j)
{
	if (j == NULL)
		return;
	free (j->uri);
	free (j->path);
	free (j->language);
	free (j->text);
	for (size_t i = 0; i < j->nchanges; i++)
		free (j->changes[i].text);
	free (j->changes);
	free (j->name);
	free (j);
}

static LspJob *
job_new (enum LspJobKind kind, unsigned doc)
{
	LspJob *j = xzalloc (sizeof (LspJob));
	j->kind = kind;
	j->doc = doc;
	return j;
}

static void overloaded (LspServer *srv);

static void
post (LspServer *srv, LspJob *j, LspJobRef *last)
{
	if (!lsp_server_post (srv, j, last))
		overloaded (srv);
}

/*--------------------------------------------------------------------------
 * Messages, shown between commands.
 *--------------------------------------------------------------------------*/

static void
defer_notice (bool error, const char *fmt, ...) PRINTF_LIKE (2, 3);

static void
defer_notice (bool error, const char *fmt, ...)
{
	va_list ap;
	va_start (ap, fmt);
	free (notice);
	notice = xvasprintf (fmt, ap);
	notice_error = error;
	va_end (ap);
}

/*--------------------------------------------------------------------------
 * Documents.
 *--------------------------------------------------------------------------*/

static LspDoc *
find_doc (unsigned id)
{
	for (LspDoc *d = docs; d != NULL; d = d->next)
		if (d->id == id)
			return d;
	return NULL;
}

/* All the text of `bp', in one piece. */
static char *
buffer_text (Buffer *bp, size_t *len)
{
	EstrView pre = buffer_pre_point (bp), post = buffer_post_point (bp);
	char *s = xmalloc (pre.len + post.len + 1);
	memcpy (s, pre.text, pre.len);
	memcpy (s + pre.len, post.text, post.len);
	s[pre.len + post.len] = '\0';
	*len = pre.len + post.len;
	return s;
}

static void
drop_changes (LspDoc *d)
{
	for (size_t i = 0; i < d->nchanges; i++)
		free (d->changes[i].text);
	d->nchanges = 0;
	d->pending = 0;
	d->full = false;
}

static void
open_doc (LspDoc *d)
{
	drop_changes (d);
	d->dirty = false;
	if (buffer_length (d->bp) > LSP_MAX_DOC) {
		d->state = DOC_LARGE;
		return;
	}
	LspJob *j = job_new (JOB_OPEN, d->id);
	j->uri = xstrdup (d->uri);
	j->path = xstrdup (d->real);
	j->language = xstrdup (languages[d->lang].language);
	j->text = buffer_text (d->bp, &j->len);
	j->version = ++d->version;
	j->edits = d->bp->changes;
	d->state = DOC_OPEN;
	post (d->srv, j, &d->queued);
}

static void
flush_doc (LspDoc *d)
{
	if (!d->dirty)
		return;
	d->dirty = false;
	if (d->state == DOC_LARGE && d->srv != NULL && buffer_length (d->bp) <= LSP_MAX_DOC) {
		open_doc (d);
		return;
	}
	if (d->state != DOC_OPEN) {
		drop_changes (d);
		return;
	}
	if (buffer_length (d->bp) > LSP_MAX_DOC) {
		post (d->srv, job_new (JOB_CLOSE, d->id), &d->queued);
		drop_changes (d);
		d->state = DOC_LARGE;
		return;
	}
	if (!d->full && lsp_server_behind (d->srv)) {
		/* All the text, to replace the change still waiting. */
		drop_changes (d);
		d->full = true;
	}
	LspJob *j = job_new (JOB_CHANGE, d->id);
	j->version = ++d->version;
	j->edits = d->bp->changes;
	if (d->full) {
		j->full = true;
		j->text = buffer_text (d->bp, &j->len);
		drop_changes (d);
	} else {
		j->changes = xrealloc (d->changes, MAX (d->nchanges, 1) * sizeof (LspChange));
		j->nchanges = d->nchanges;
		d->changes = NULL;
		d->nchanges = d->cap = d->pending = 0;
	}
	post (d->srv, j, &d->queued);
}

static void
flush_all (void)
{
	for (LspDoc *d = docs; d != NULL; d = d->next)
		flush_doc (d);
}

static void end_session (void);

void
lsp_buffer_changed (Buffer *bp, size_t off, size_t del, const char *text, size_t len)
{
	if (cs.active && cs.bp == bp) {
		if (off < cs.start)
			end_session ();
		else {
			cs.req_delta += (long) len - (long) del;
			cs.items_delta += (long) len - (long) del;
		}
	}
	LspDoc *d = bp->lsp;
	if (d == NULL)
		return;
	d->dirty = true;
	if (d->state != DOC_OPEN || d->full)
		return;
	if (d->nchanges > 0) {
		/* Typing, and deleting what was just typed, make one change. */
		LspChange *c = &d->changes[d->nchanges - 1];
		if (off >= c->off && off + del <= c->off + c->len && c->len - del + len <= LSP_MAX_PENDING) {
			size_t at = off - c->off;
			size_t newlen = c->len - del + len;
			char *t = xmalloc (newlen + 1);
			memcpy (t, c->text, at);
			memcpy (t + at, text, len);
			memcpy (t + at + len, c->text + at + del, c->len - at - del);
			t[newlen] = '\0';
			free (c->text);
			c->text = t;
			d->pending += newlen - MIN (newlen, c->len);
			c->len = newlen;
			return;
		}
	}
	if (d->nchanges >= LSP_MAX_PENDING_CHANGES || d->pending + len > LSP_MAX_PENDING) {
		drop_changes (d);
		d->full = true;
		return;
	}
	if (d->nchanges == d->cap) {
		d->cap = MAX (8, d->cap * 2);
		d->changes = xrealloc (d->changes, d->cap * sizeof (LspChange));
	}
	d->changes[d->nchanges++] = (LspChange) { off, del, len, xstrndup (text, len) };
	d->pending += len;
}

/* Look for the server of `bp', if it visits a file in a language with
   one. */
static void
attach (Buffer *bp)
{
	if (bp->lsp != NULL || bp->filename == NULL || bp->remote != NULL)
		return;
	int lang = language_of (bp->filename);
	if (lang < 0)
		return;
	LspDoc *d = xzalloc (sizeof (LspDoc));
	d->id = ++next_doc_id;
	d->bp = bp;
	d->lang = lang;
	d->state = DOC_FINDING;
	d->next = docs;
	docs = d;
	bp->lsp = d;
	lsp_discover (d->id, bp->filename, server_kinds[languages[lang].kind].program, getenv ("PATH"));
}

/* Look again, as when the program may have been installed since. */
static void
rediscover (LspDoc *d)
{
	d->state = DOC_FINDING;
	d->srv = NULL;
	d->missing = false;
	lsp_discover (d->id, d->bp->filename, server_kinds[languages[d->lang].kind].program, getenv ("PATH"));
}

static void
detach (LspDoc *d)
{
	if (d->srv != NULL && d->state == DOC_OPEN)
		post (d->srv, job_new (JOB_CLOSE, d->id), &d->queued);
	if (cs.doc == d)
		end_session ();
	for (LspDoc **dp = &docs; *dp != NULL; dp = &(*dp)->next)
		if (*dp == d) {
			*dp = d->next;
			break;
		}
	d->bp->lsp = NULL;
	drop_changes (d);
	free (d->changes);
	free (d->real);
	free (d->uri);
	free (d);
}

void
lsp_after_visit (Buffer *bp)
{
	if (started)
		attach (bp);
}

void
lsp_buffer_renamed (Buffer *bp)
{
	if (!started)
		return;
	if (bp->lsp != NULL)
		detach (bp->lsp);
	attach (bp);
}

void
lsp_buffer_saved (Buffer *bp)
{
	LspDoc *d = bp->lsp;
	if (d == NULL || d->state != DOC_OPEN)
		return;
	flush_doc (d);
	if (d->state == DOC_OPEN)
		post (d->srv, job_new (JOB_SAVE, d->id), &d->queued);
}

void
lsp_free (Buffer *bp)
{
	if (cs.bp == bp)
		end_session ();
	if (cs.quiet_bp == bp)
		cs.quiet_bp = NULL;
	if (nav.bp == bp)
		nav.active = false;
	for (size_t i = 0; i < nav.nsnap; i++)
		if (nav.snap_bp[i] == bp)
			nav.snap_bp[i] = NULL;
	if (bp->lsp != NULL)
		detach (bp->lsp);
}

/*--------------------------------------------------------------------------
 * Servers.
 *--------------------------------------------------------------------------*/

static LspServer *
server_for (int kind, const char *exe, const char *root)
{
	char *key = xasprintf ("%s\n%s", exe, root != NULL ? root : "");
	for (LspServer *s = servers; s != NULL; s = s->next)
		if (!s->dying && strcmp (s->key, key) == 0) {
			free (key);
			return s;
		}
	LspServer *s = xzalloc (sizeof (LspServer));
	s->exe = xstrdup (exe);
	s->name = xstrdup (server_kinds[kind].program);
	s->root = xstrdup_or_null (root);
	s->args = server_kinds[kind].args;
	s->key = key;
	s->timeout_ms = LSP_TIMEOUT_MS;
	if (!lsp_server_start (s)) {
		free (s->exe);
		free (s->name);
		free (s->root);
		free (s->key);
		free (s);
		return NULL;
	}
	s->next = servers;
	servers = s;
	return s;
}

static void send_nav (LspDoc *d);

static void
discovered (LspEvent *ev)
{
	LspDoc *d = find_doc (ev->doc);
	if (d == NULL || d->state != DOC_FINDING)
		return;
	const ServerKind *k = &server_kinds[languages[d->lang].kind];
	bool waited = nav.active && !nav.sent && nav.doc == d->id;
	bool asked = d->asked;
	d->asked = false;
	if (ev->exe == NULL) {
		d->state = DOC_NONE;
		d->missing = true;
		if (waited)
			nav.active = false;
		if (asked)
			defer_notice (true, "%s, the language server for %s, is not on PATH", k->program, k->what);
		return;
	}
	free (d->real);
	d->real = ev->real;
	ev->real = NULL;
	free (d->uri);
	d->uri = lsp_uri_from_path (d->real);
	d->srv = server_for (languages[d->lang].kind, ev->exe, ev->root);
	if (d->srv == NULL) {
		d->state = DOC_NONE;
		if (waited)
			nav.active = false;
		if (asked)
			defer_notice (true, "Cannot start %s", ev->exe);
		return;
	}
	open_doc (d);
	if (waited)
		send_nav (d);
}

static void
server_exited (LspServer *srv, const char *why)
{
	for (LspServer **sp = &servers; *sp != NULL; sp = &(*sp)->next)
		if (*sp == srv) {
			*sp = srv->next;
			break;
		}
	pthread_join (srv->thread, NULL);
	close (srv->wake[0]);
	close (srv->wake[1]);
	pthread_mutex_destroy (&srv->lock);
	while (srv->jobs != NULL) {
		LspJob *j = srv->jobs;
		srv->jobs = j->next;
		lsp_job_free (j);
	}
	bool used = false;
	for (LspDoc *d = docs; d != NULL; d = d->next)
		if (d->srv == srv) {
			used = true;
			d->srv = NULL;
			d->state = DOC_EXITED;
			d->queued.job = NULL;
			drop_changes (d);
			if (cs.doc == d)
				end_session ();
		}
	if (nav.active && nav.srv == srv) {
		nav.active = false;
		if (!srv->dying)
			defer_notice (true, "%s exited before it answered%s%s", srv->name, why != NULL ? ": " : "",
				      why != NULL ? why : "");
	} else if (!srv->dying && used)
		defer_notice (true, "%s %s", srv->name, why != NULL ? why : "exited");
	debug_log ("lsp", "%s for %s is gone", srv->name, srv->root != NULL ? srv->root : "single files");
	free (srv->exe);
	free (srv->name);
	free (srv->root);
	free (srv->key);
	free (srv->triggers);
	free (srv);
}

static void
stop_server (LspServer *srv)
{
	if (!srv->dying) {
		srv->dying = true;
		lsp_server_post (srv, job_new (JOB_SHUTDOWN, 0), NULL);
	}
}

/* The server's thread has not taken what it was given, and is stuck.
   As changes cannot be dropped, its documents are no longer followed,
   and it is stopped. */
static void
overloaded (LspServer *srv)
{
	if (srv->dying)
		return;
	for (LspDoc *d = docs; d != NULL; d = d->next)
		if (d->srv == srv) {
			d->srv = NULL;
			d->state = DOC_EXITED;
			d->queued.job = NULL;
			drop_changes (d);
			if (cs.doc == d)
				end_session ();
		}
	if (nav.active && nav.srv == srv)
		nav.active = false;
	defer_notice (true, "%s was stopped: it fell too far behind the changes sent to it", srv->name);
	stop_server (srv);
}

/*--------------------------------------------------------------------------
 * The completion popup.
 *--------------------------------------------------------------------------*/

static void
set_visible (bool v)
{
	if (v && !cs.visible)
		tui_overlay_push (draw_popup, NULL);
	else if (!v && cs.visible)
		tui_overlay_pop (draw_popup, NULL);
	cs.visible = v;
}

static void
free_items (void)
{
	free_items_of (cs.items, cs.nitems);
	cs.items = NULL;
	cs.nitems = 0;
	free (cs.shown);
	cs.shown = NULL;
	cs.nshown = 0;
}

static void
end_session (void)
{
	if (!cs.active)
		return;
	cs.active = false;
	set_visible (false);
	free_items ();
	cs.bp = NULL;
	cs.doc = NULL;
	cs.answered = false;
}

/* Whether the popup is up, for its commands. */
static bool
popup_open (void)
{
	return cs.active && cs.visible && cs.bp == cur_bp && cs.nshown > 0;
}

/* Whether it is drawn, and takes keys: only between commands. */
static bool
popup_shown (void)
{
	return popup_open () && !command_running () && !term_minibuf_active ();
}

static bool
is_trigger (const LspServer *srv, char c)
{
	return srv != NULL && srv->triggers != NULL && c != '\0' && strchr (srv->triggers, c) != NULL;
}

/* The start of the word that ends at `o'. */
static size_t
word_start (Buffer *bp, size_t o)
{
	size_t lo = buffer_start_of_line (bp, o);
	while (o > lo && o - lo < 1024 && lsp_word_byte ((unsigned char) buffer_get_char (bp, o - 1)))
		o--;
	return o;
}

static bool
all_word (Buffer *bp, size_t from, size_t to)
{
	if (to < from || to - from > 1024)
		return false;
	for (size_t o = from; o < to; o++)
		if (!lsp_word_byte ((unsigned char) buffer_get_char (bp, o)))
			return false;
	return true;
}

/* Whether `typed' (`n' bytes) is in `s' in order, ignoring case; how
   well, in `*prefix'. */
static bool
matches (const char *s, const char *typed, size_t n, bool *prefix)
{
	*prefix = strncasecmp (s, typed, n) == 0;
	if (*prefix)
		return true;
	size_t i = 0;
	for (const char *p = s; *p != '\0' && i < n; p++)
		if (tolower ((unsigned char) *p) == tolower ((unsigned char) typed[i]))
			i++;
	return i == n;
}

static void
refilter (void)
{
	free (cs.shown);
	cs.shown = NULL;
	cs.nshown = 0;
	size_t pt = buffer_pt (cs.bp);
	if (cs.nitems == 0 || pt < cs.start) {
		set_visible (false);
		return;
	}
	size_t from = cs.start;
	for (size_t i = 0; i < cs.nitems; i++)
		if (cs.items[i].has_range && cs.items[i].start < from && cs.start - cs.items[i].start <= 256)
			from = cs.items[i].start;
	Estr *es = buffer_get_region (cs.bp, region_new (from, pt));
	const char *typed = es->text;
	size_t tlen = es->len;

	cs.shown = xmalloc (cs.nitems * sizeof (size_t));
	size_t *rest = xmalloc (cs.nitems * sizeof (size_t));
	size_t nrest = 0;
	for (size_t i = 0; i < cs.nitems; i++) {
		const LspItem *it = &cs.items[i];
		size_t s = cs.start;
		if (it->has_range && it->start >= from && it->start <= cs.start)
			s = it->start;
		size_t skip = MIN (s - from, tlen);
		bool prefix;
		if (!matches (it->filter, typed + skip, tlen - skip, &prefix))
			continue;
		if (prefix)
			cs.shown[cs.nshown++] = i;
		else
			rest[nrest++] = i;
	}
	memcpy (cs.shown + cs.nshown, rest, nrest * sizeof (size_t));
	cs.nshown += nrest;
	free (rest);
	estr_free (es);

	if (cs.sel >= (int) cs.nshown)
		cs.sel = 0;
	if (cs.top > cs.sel)
		cs.top = cs.sel;
	set_visible (cs.nshown > 0);
}

static void
request_completion (char trigger, bool now)
{
	LspDoc *d = cs.doc;
	if (d == NULL || d->state != DOC_OPEN || d->srv == NULL)
		return;
	flush_doc (d);
	if (d->state != DOC_OPEN)
		return;
	LspJob *j = job_new (JOB_COMPLETION, d->id);
	j->offset = buffer_pt (cs.bp);
	j->edits = cs.bp->changes;
	j->token = cs.token = ++next_token;
	if (trigger != '\0')
		j->name = xstrndup (&trigger, 1);
	j->delay = now ? 0 : LSP_DEBOUNCE_MS;
	cs.req_delta = 0;
	post (d->srv, j, NULL);
}

static void
start_session (Buffer *bp, size_t start, bool trigger, bool is_explicit)
{
	end_session ();
	cs.active = true;
	cs.bp = bp;
	cs.doc = bp->lsp;
	cs.start = start;
	cs.trigger = trigger;
	cs.is_explicit = is_explicit;
	cs.answered = cs.incomplete = false;
	cs.sel = cs.top = 0;
	cs.moved = false;
}

/* After a command, at the top level: follow what was typed. */
static void
update_session (LispFunc *f)
{
	if (f == next_fn || f == prev_fn || f == next_page_fn || f == prev_page_fn || f == accept_fn ||
	    f == dismiss_fn || f == complete_fn)
		return;
	Buffer *bp = cur_bp;
	if (cs.active && cs.bp != bp)
		end_session ();
	bool typed = f == self_insert_fn, deleted = f == backward_delete_fn;
	LspDoc *d = bp != NULL ? bp->lsp : NULL;
	if ((!typed && !deleted) || d == NULL || d->state != DOC_OPEN || d->srv == NULL) {
		end_session ();
		cs.quiet_bp = NULL;
		return;
	}
	size_t pt = buffer_pt (bp);
	char c = pt > 0 ? buffer_get_char (bp, pt - 1) : '\0';
	if (typed && !lsp_word_byte ((unsigned char) c)) {
		end_session ();
		cs.quiet_bp = NULL;
		if (is_trigger (d->srv, c)) {
			start_session (bp, pt, true, false);
			request_completion (c, false);
		}
		return;
	}
	if (cs.active) {
		if (pt < cs.start || !all_word (bp, cs.start, pt) || (pt == cs.start && !cs.trigger && !cs.is_explicit)) {
			end_session ();
			return;
		}
		if (cs.answered)
			refilter ();
		if (deleted || cs.incomplete || !cs.answered)
			request_completion ('\0', false);
		return;
	}
	if (deleted)
		return;
	size_t start = word_start (bp, pt);
	if (start == pt || isdigit ((unsigned char) buffer_get_char (bp, start)))
		return;
	if (cs.quiet_bp == bp && cs.quiet_start == start)
		return;
	cs.quiet_bp = NULL;
	start_session (bp, start, false, false);
	request_completion ('\0', false);
}

static bool
completion_answer (LspEvent *ev)
{
	if (!cs.active || ev->token != cs.token || cs.doc == NULL || ev->doc != cs.doc->id)
		return false;
	free_items ();
	cs.items = ev->items;
	cs.nitems = ev->nitems;
	ev->items = NULL;
	ev->nitems = 0;
	cs.answered = true;
	cs.incomplete = ev->incomplete;
	cs.items_offset = ev->offset;
	cs.items_delta = cs.req_delta;
	cs.sel = cs.top = 0;
	cs.moved = false;
	refilter ();
	if (cs.nshown == 0 && cs.is_explicit) {
		defer_notice (false, "No completions");
		cs.is_explicit = false;
	}
	return true;
}

/* Kinds of candidates, as CompletionItemKind numbers them. */
static const struct {
	const char *icon;
	const char *face;
} kinds[] = {
	{ " ", FACE_TUI_MUTED },
	{ "w", FACE_TUI_MUTED },			/* Text */
	{ "m", FACE_FONT_LOCK_FUNCTION_NAME },		/* Method */
	{ "f", FACE_FONT_LOCK_FUNCTION_NAME },		/* Function */
	{ "c", FACE_FONT_LOCK_FUNCTION_NAME },		/* Constructor */
	{ ".", FACE_FONT_LOCK_VARIABLE_NAME },		/* Field */
	{ "v", FACE_FONT_LOCK_VARIABLE_NAME },		/* Variable */
	{ "C", FACE_FONT_LOCK_TYPE },			/* Class */
	{ "I", FACE_FONT_LOCK_TYPE },			/* Interface */
	{ "M", FACE_FONT_LOCK_BUILTIN },		/* Module */
	{ "p", FACE_FONT_LOCK_VARIABLE_NAME },		/* Property */
	{ "u", FACE_FONT_LOCK_CONSTANT },		/* Unit */
	{ "n", FACE_FONT_LOCK_CONSTANT },		/* Value */
	{ "E", FACE_FONT_LOCK_TYPE },			/* Enum */
	{ "k", FACE_FONT_LOCK_KEYWORD },		/* Keyword */
	{ "s", FACE_FONT_LOCK_PREPROCESSOR },		/* Snippet */
	{ "#", FACE_FONT_LOCK_CONSTANT },		/* Color */
	{ "F", FACE_FONT_LOCK_BUILTIN },		/* File */
	{ "r", FACE_FONT_LOCK_BUILTIN },		/* Reference */
	{ "D", FACE_FONT_LOCK_BUILTIN },		/* Folder */
	{ "e", FACE_FONT_LOCK_CONSTANT },		/* EnumMember */
	{ "K", FACE_FONT_LOCK_CONSTANT },		/* Constant */
	{ "S", FACE_FONT_LOCK_TYPE },			/* Struct */
	{ "!", FACE_FONT_LOCK_BUILTIN },		/* Event */
	{ "o", FACE_FONT_LOCK_KEYWORD },		/* Operator */
	{ "T", FACE_FONT_LOCK_TYPE },			/* TypeParameter */
};

static bool
popup_event (const TuiEvent *ev, void *data)
{
	(void) data;
	if (ev->kind == TUI_WHEEL) {
		cs.top = MAX (0, MIN (cs.top + ev->wheel * term_wheel_lines (), (int) cs.nshown - POPUP_ROWS));
		return true;
	}
	if (ev->kind != TUI_PRESS)
		return true;
	if (ev->a >= 0 && ev->a < (long) cs.nshown) {
		cs.sel = (int) ev->a;
		cs.moved = true;
		run_command_after_click ("lsp-completion-accept");
	}
	return true;
}

static void
popup_scroll (double offset, void *data, long a, long b)
{
	(void) data;
	(void) a;
	(void) b;
	cs.top = MAX (0, MIN ((int) offset, (int) cs.nshown - POPUP_ROWS));
}

/* The kind of a candidate, as a letter on a chip of its colour. */
static void
paint_kind (TuiRect r, void *data)
{
	const char *const *kind = data;
	int fg = tui_face_fg (kind[1]);
	int under = tui_cell_bg (r.y, r.x);
	int bg = tui_mix (under, fg, 0.26);
	tui_put_ink (r.y, r.x, r.w, kind[0], tui_legible (fg, bg, 3), bg, TUI_BOLD);
}

static void
draw_popup (void *data)
{
	(void) data;
	if (!popup_shown () || cs.nshown == 0)
		return;
	size_t cy, cx;
	term_get_cursor (&cy, &cx);
	int width = (int) term_width (), height = (int) term_height ();
	int rows = (int) MIN (cs.nshown, POPUP_ROWS);
	if (cs.sel < cs.top)
		cs.top = cs.sel;
	if (cs.sel >= cs.top + rows)
		cs.top = cs.sel - rows + 1;
	cs.top = MAX (0, MIN (cs.top, (int) cs.nshown - rows));

	int label_w = 8, detail_w = 0;
	for (size_t i = 0; i < cs.nshown; i++) {
		const LspItem *it = &cs.items[cs.shown[i]];
		label_w = MAX (label_w, tui_width (it->label, strlen (it->label)));
		if (it->detail != NULL)
			detail_w = MAX (detail_w, tui_width (it->detail, strlen (it->detail)));
	}
	label_w = MIN (label_w, 48);
	detail_w = MIN (detail_w, 40);
	bool bar = (int) cs.nshown > rows;
	int pw = 2 + label_w + (detail_w > 0 ? 2 + detail_w : 0) + 1 + (bar ? 1 : 0);
	pw = MIN (pw, width);
	if (pw < 8 || height < 4)
		return;
	label_w = MIN (label_w, pw - 3 - (bar ? 1 : 0));

	/* Below point, or above it when there is no room. */
	int py = (int) cy + 1;
	if (py + rows > height - 2) {
		if ((int) cy - rows >= 0)
			py = (int) cy - rows;
		else
			rows = MAX (1, height - 2 - py);
	}
	/* The labels under the word typed. */
	size_t pt = buffer_pt (cs.bp);
	int typed_w = 0;
	char typed[256] = "";
	if (pt >= cs.start && pt - cs.start < 256 && buffer_start_of_line (cs.bp, pt) <= cs.start) {
		Estr *es = buffer_get_region (cs.bp, region_new (cs.start, pt));
		typed_w = tui_width (es->text, es->len);
		memcpy (typed, es->text, es->len);
		typed[es->len] = '\0';
		estr_free (es);
	}
	size_t typed_len = strlen (typed);
	int px = (int) cx - typed_w - 2;
	px = MAX (0, MIN (px, width - pw));

	TuiNode *list = tui_column (NULL);
	for (int r = 0; r < rows && cs.top + r < (int) cs.nshown; r++) {
		int i = cs.top + r;
		const LspItem *it = &cs.items[cs.shown[i]];
		int k = it->kind > 0 && it->kind < (int) (sizeof kinds / sizeof kinds[0]) ? it->kind : 0;
		bool sel = i == cs.sel;
		/* What was typed, picked out in the accent. */
		size_t lead = typed_len > 0 && strncasecmp (it->label, typed, typed_len) == 0 ? typed_len : 0;
		char *head = xasprintf ("%.*s", (int) lead, it->label);
		TuiSpan label[] = {
			{ head, FACE_TUI_KEY, TUI_BOLD },
			{ it->label + lead, NULL, sel ? TUI_BOLD : 0 },
		};
		TuiNode *row = tui_row (tui_custom (1, 1, paint_kind, (void *) &kinds[k]), tui_text (" ", NULL),
					tui_sized (label_w, 1, tui_spans (label, 2)), NULL);
		free (head);
		if (detail_w > 0)
			tui_add (row, tui_expanded (1, tui_text_fill (tui_text (it->detail != NULL ? it->detail : "",
										FACE_TUI_MUTED), 2)));
		else
			tui_add (row, tui_spacer ());
		tui_add (row, tui_text (" ", NULL));
		TuiKey key = TUI_KEY (LSP_KIND, i + 1);
		const char *bg = sel ? FACE_PICKER_SELECTION : tui_hovered (key) ? FACE_TUI_HOVER : FACE_TUI_PANEL;
		TuiRegionSpec spec = { key, popup_event, NULL, 0, i, 0, TUI_CURSOR_POINTER, true };
		tui_add (list, tui_clickable (&spec, tui_fill (bg, row)));
	}
	TuiNode *body = list;
	if (bar) {
		TuiScroll s = { (double) cs.nshown, (double) rows, (double) cs.top };
		body = tui_row (tui_expanded (1, list),
				tui_fill (FACE_TUI_PANEL, tui_scrollbar (&s, TUI_KEY (LSP_KIND + 1, 0), popup_scroll,
									 NULL, 0, 0)),
				NULL);
	}
	TuiRegionSpec wheel = { TUI_KEY (LSP_KIND, 0), popup_event, NULL, 0, -1, 0, TUI_CURSOR_DEFAULT, true };
	tui_render (tui_clickable (&wheel, tui_fill (FACE_TUI_PANEL, body)), (TuiRect) { px, py, pw, rows });
	term_move (cy, cx);
}

LispFunc *
lsp_popup_command (Keystroke key)
{
	if (!popup_shown ())
		return NULL;
	switch (key) {
	case KBD_DOWN:
	case KBD_META | 'n':
		return next_fn;
	case KBD_UP:
	case KBD_META | 'p':
		return prev_fn;
	case KBD_PGDN:
		return next_page_fn;
	case KBD_PGUP:
		return prev_page_fn;
	case KBD_TAB:
		return accept_fn;
	case KBD_RET:
		return cs.moved ? accept_fn : NULL;
	case KBD_CANCEL:
		return dismiss_fn;
	default:
		return NULL;
	}
}

static bool
move_selection (int by)
{
	if (!popup_open ())
		return false;
	int n = (int) cs.nshown;
	if (by == 1 || by == -1)
		cs.sel = (cs.sel + by + n) % n;
	else
		cs.sel = MAX (0, MIN (n - 1, cs.sel + by));
	cs.moved = true;
	return true;
}

static bool
F_lsp_completion_next (long uniarg, Args *args)
{
	(void) args;
	return move_selection (uniarg < 0 ? -1 : 1);
}

static bool
F_lsp_completion_previous (long uniarg, Args *args)
{
	(void) args;
	return move_selection (uniarg < 0 ? 1 : -1);
}

static bool
F_lsp_completion_next_page (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return move_selection (POPUP_ROWS);
}

static bool
F_lsp_completion_previous_page (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return move_selection (-POPUP_ROWS);
}

static bool
F_lsp_completion_dismiss (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (!cs.active)
		return false;
	cs.quiet_bp = cs.bp;
	cs.quiet_start = cs.start;
	end_session ();
	return true;
}

/*--------------------------------------------------------------------------
 * Applying edits.
 *--------------------------------------------------------------------------*/

typedef struct {
	size_t start, end;
	const char *text;
	size_t order;
} Edit;

static int
compare_edits (const void *a, const void *b)
{
	const Edit *x = a, *y = b;
	if (x->start != y->start)
		return x->start < y->start ? -1 : 1;
	if (x->end != y->end)
		return x->end < y->end ? -1 : 1;
	return x->order < y->order ? -1 : x->order > y->order;
}

/* Sort `edits' and check that they are in a text of `len' bytes and
   do not overlap. */
static bool
check_edits (Edit *edits, size_t n, size_t len)
{
	qsort (edits, n, sizeof (Edit), compare_edits);
	for (size_t i = 0; i < n; i++) {
		if (edits[i].start > edits[i].end || edits[i].end > len)
			return false;
		if (i > 0 && edits[i].start < edits[i - 1].end)
			return false;
	}
	return true;
}

static EstrView
edit_view (const char *text)
{
	const char *eol = eol_lf;
	if (strstr (text, "\r\n") != NULL)
		eol = eol_crlf;
	else if (strchr (text, '\r') != NULL)
		eol = eol_cr;
	return ev_of (text, strlen (text), eol);
}

/* Apply checked edits, from the last; returns where the end of the text
   of edit `mark' (if not SIZE_MAX, by its order) ends up. */
static size_t
apply_edits (Buffer *bp, Edit *edits, size_t n, size_t mark)
{
	size_t mark_at = SIZE_MAX;
	long shift = 0;
	for (size_t i = n; i-- > 0;) {
		EstrView ev = edit_view (edits[i].text);
		size_t newlen = ev_len_with_eol (ev, buffer_eol (bp));
		buffer_goto_offset (bp, edits[i].start);
		buffer_replace_estr (bp, edits[i].end - edits[i].start, ev);
		if (edits[i].order == mark)
			mark_at = edits[i].start + newlen;
		else if (mark_at != SIZE_MAX)
			shift += (long) newlen - (long) (edits[i].end - edits[i].start);
	}
	return mark_at != SIZE_MAX ? (size_t) ((long) mark_at + shift) : SIZE_MAX;
}

static bool
F_lsp_completion_accept (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (!popup_open ())
		return false;
	Buffer *bp = cs.bp;
	const LspItem *it = &cs.items[cs.shown[cs.sel]];
	size_t pt = buffer_pt (bp), len = buffer_length (bp);
	long d = cs.items_delta;
	size_t req = cs.items_offset;

	Edit *edits = xmalloc ((it->nextra + 1) * sizeof (Edit));
	size_t n = 0;
	size_t s = cs.start, e = pt;
	if (it->has_range) {
		long end = (long) it->end + (it->end >= req ? d : 0);
		if (it->start <= pt && end >= (long) pt) {
			s = it->start;
			e = (size_t) end;
		}
	}
	/* The texts are copied: applying the edits ends the session, and
	   frees the candidates. */
	edits[n++] = (Edit) { s, e, xstrdup (it->text), 0 };
	bool ok = true;
	for (size_t i = 0; i < it->nextra && ok; i++) {
		const LspByteEdit *x = &it->extra[i];
		if (x->end <= cs.start && x->end <= req)
			edits[n++] = (Edit) { x->start, x->end, xstrdup (x->text), i + 1 };
		else if (x->start >= req && (long) x->start + d >= 0)
			edits[n++] = (Edit) { (size_t) ((long) x->start + d), (size_t) ((long) x->end + d),
					      xstrdup (x->text), i + 1 };
		else
			ok = false;
	}
	if (ok)
		ok = check_edits (edits, n, len);
	char *label = xstrdup (it->label);
	end_session ();
	if (ok) {
		size_t at = apply_edits (bp, edits, n, 0);
		if (at != SIZE_MAX)
			buffer_goto_offset (bp, at);
		thisflag |= FLAG_NEED_RESYNC;
	} else
		minibuf_error ("Completion `%s' not inserted: its edits overlap", label);
	for (size_t i = 0; i < n; i++)
		free ((char *) edits[i].text);
	free (label);
	free (edits);
	return ok;
}

/*--------------------------------------------------------------------------
 * Requests the user waits for.
 *--------------------------------------------------------------------------*/

static void
clear_nav (void)
{
	if (nav.active && nav.sent && !nav.answered && nav.srv != NULL) {
		LspJob *j = job_new (JOB_CANCEL, nav.doc);
		j->token = nav.token;
		for (LspServer *s = servers; s != NULL; s = s->next)
			if (s == nav.srv)
				lsp_server_post (s, j, NULL), j = NULL;
		lsp_job_free (j);
	}
	nav.active = nav.sent = nav.answered = false;
	free (nav.name);
	free (nav.old);
	nav.name = nav.old = NULL;
	free (nav.snap_bp);
	free (nav.snap_changes);
	nav.snap_bp = NULL;
	nav.snap_changes = NULL;
	nav.nsnap = 0;
}

static const char *
nav_what (enum LspJobKind kind)
{
	return kind == JOB_DEFINITION ? "Finding the definition"
		: kind == JOB_REFERENCES ? "Finding references" : "Renaming";
}

static void
send_nav (LspDoc *d)
{
	flush_doc (d);
	if (d->state != DOC_OPEN) {
		nav.active = false;
		if (d->state == DOC_LARGE)
			defer_notice (true, "The buffer is too large for the language server");
		return;
	}
	LspJob *j = job_new (nav.kind, d->id);
	j->offset = nav.offset;
	j->edits = nav.edits;
	j->token = nav.token;
	j->name = xstrdup_or_null (nav.name);
	nav.srv = d->srv;
	nav.sent = true;
	post (d->srv, j, NULL);
}

/* The document of the current buffer, to ask its server; NULL, having
   said why, if it has none. */
static LspDoc *
command_doc (void)
{
	Buffer *bp = cur_bp;
	int lang = language_of (bp->filename);
	if (bp->filename == NULL || bp->remote != NULL || lang < 0) {
		minibuf_error ("No language server for this buffer");
		return NULL;
	}
	attach (bp);
	LspDoc *d = bp->lsp;
	const ServerKind *k = &server_kinds[languages[lang].kind];
	switch (d->state) {
	case DOC_NONE:
	case DOC_EXITED:
		/* It may have been installed, or have been fixed, since. */
		rediscover (d);
		d->asked = true;
		break;
	case DOC_FINDING:
		d->asked = true;
		break;
	case DOC_LARGE:
		minibuf_error ("%s is too large for %s (over %u MB)", bp->name, k->program, LSP_MAX_DOC >> 20);
		return NULL;
	default:
		break;
	}
	return d;
}

static bool
start_nav (enum LspJobKind kind, const char *name, const char *old)
{
	LspDoc *d = command_doc ();
	if (d == NULL)
		return false;
	clear_nav ();
	nav.active = true;
	nav.kind = kind;
	nav.token = ++next_token;
	nav.bp = cur_bp;
	nav.doc = d->id;
	nav.offset = buffer_pt (cur_bp);
	nav.edits = cur_bp->changes;
	nav.name = xstrdup_or_null (name);
	nav.old = xstrdup_or_null (old);
	if (kind == JOB_RENAME) {
		size_t n = 0;
		for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
			n++;
		nav.snap_bp = xmalloc (MAX (n, 1) * sizeof (Buffer *));
		nav.snap_changes = xmalloc (MAX (n, 1) * sizeof (size_t));
		for (Buffer *bp = head_bp; bp != NULL; bp = bp->next) {
			nav.snap_bp[nav.nsnap] = bp;
			nav.snap_changes[nav.nsnap++] = bp->changes;
		}
	}
	const char *program = server_kinds[languages[d->lang].kind].program;
	if (d->state == DOC_OPEN) {
		send_nav (d);
		if (nav.active)
			minibuf_write ("%s%s...", nav_what (kind), d->srv->ready ? "" : " (starting the server)");
	} else
		minibuf_write ("%s (starting %s)...", nav_what (kind), program);
	return true;
}

/* Whether the request answered is still what the user waits for. */
static bool
nav_current (const LspEvent *ev)
{
	return nav.active && nav.sent && ev->token == nav.token;
}

static bool
nav_unchanged (void)
{
	return buffer_is_live (nav.bp) && cur_bp == nav.bp && nav.bp->changes == nav.edits &&
		buffer_pt (nav.bp) == nav.offset;
}

static void
push_jump (void)
{
	if (njumps == MAX_JUMPS) {
		marker_free (jumps[0]);
		memmove (jumps, jumps + 1, (MAX_JUMPS - 1) * sizeof (Marker *));
		njumps--;
	}
	Marker *m = xzalloc (sizeof (Marker));
	marker_move (m, cur_bp, buffer_pt (cur_bp));
	jumps[njumps++] = m;
}

static bool
same_file (const char *a, const char *b)
{
	if (strcmp (a, b) == 0)
		return true;
	char *ra = realpath (a, NULL), *rb = realpath (b, NULL);
	bool same = ra != NULL && rb != NULL && strcmp (ra, rb) == 0;
	free (ra);
	free (rb);
	return same;
}

static Buffer *
buffer_visiting (const char *path)
{
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp->filename != NULL && strcmp (bp->filename, path) == 0)
			return bp;
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp->filename != NULL && bp->remote == NULL &&
		    ((bp->lsp != NULL && bp->lsp->real != NULL && strcmp (bp->lsp->real, path) == 0) ||
		     same_file (bp->filename, path)))
			return bp;
	return NULL;
}

/* The offset of line `line', UTF-16 column `col', in `bp'. */
static size_t
position_offset (Buffer *bp, long line, long col)
{
	size_t o = 0;
	for (long i = 0; i < line; i++) {
		size_t next = buffer_next_line (bp, o);
		if (next == NOPOS)
			break;
		o = next;
	}
	size_t len = buffer_line_len (bp, o);
	Estr *es = buffer_get_region (bp, region_new (o, o + len));
	LspLineCache c = { 0, 0 };
	size_t off = 0;
	if (!lsp_pos_to_offset (es->text, es->len, 0, col, &c, &off)) {
		/* In the middle of a character: its start. */
		long units = 0;
		for (off = 0; off < es->len;) {
			size_t next = utf8_next_char (es->text, es->len, off);
			units += (long) lsp_utf16_len (es->text + off, next - off);
			if (units > col)
				break;
			off = next;
		}
	}
	estr_free (es);
	return o + off;
}

static bool
visit_location (const LspLocation *l)
{
	Buffer *bp = buffer_visiting (l->path);
	if (bp == NULL && l->real != NULL)
		bp = buffer_visiting (l->real);
	push_jump ();
	if (bp != NULL)
		buffer_switch_to (bp, true);
	else if (!find_file (l->path)) {
		marker_free (jumps[--njumps]);
		return false;
	}
	buffer_goto_offset (cur_bp, position_offset (cur_bp, l->line, l->col));
	thisflag |= FLAG_NEED_RESYNC;
	return true;
}

/* `path' as shown: from the root of the server, else from home. */
static char *
show_path (const char *path, const LspServer *srv)
{
	const char *root = srv != NULL ? srv->root : NULL;
	size_t n = root != NULL ? strlen (root) : 0;
	if (root != NULL && strncmp (path, root, n) == 0 && path[n] == '/')
		return xstrdup (path + n + 1);
	return compact_path (path);
}

static void
deliver_locations (LspEvent *ev)
{
	enum LspJobKind kind = nav.kind;
	if (!nav_unchanged ()) {
		clear_nav ();
		minibuf_write ("The buffer or point changed; the answer was not used");
		return;
	}
	clear_nav ();
	if (ev->nlocs == 0) {
		minibuf_error (kind == JOB_DEFINITION ? "No definition found" : "No references found");
		return;
	}
	if (ev->nlocs == 1 && kind == JOB_DEFINITION) {
		if (visit_location (&ev->locs[0]))
			minibuf_write ("Definition found; %s goes back", "M-,");
		return;
	}
	char *prompt = kind == JOB_DEFINITION ? xasprintf ("Definitions (%zu): ", ev->nlocs)
		: xasprintf ("References (%zu): ", ev->nlocs);
	PickerSpec spec;
	memset (&spec, 0, sizeof spec);
	spec.prompt = prompt;
	spec.require_match = true;
	spec.default_item = -1;
	Picker *p = picker_new (&spec);
	for (size_t i = 0; i < ev->nlocs; i++) {
		const LspLocation *l = &ev->locs[i];
		char *where = show_path (l->path, ev->srv);
		char *text = xasprintf ("%s:%ld:%ld: %s", where, l->line + 1, l->col + 1,
					l->preview != NULL ? l->preview : "");
		picker_add (p, text, NULL, 0, NULL);
		free (text);
		free (where);
	}
	PickerChoice choice;
	picker_run (p, &choice);
	if (choice.kind == PICK_ITEM && choice.item >= 0 && (size_t) choice.item < ev->nlocs)
		visit_location (&ev->locs[choice.item]);
	else if (choice.kind == PICK_CANCEL)
		funcall ("keyboard-quit");
	free (choice.input);
	picker_free (p);
	free (prompt);
}

/* A file a rename changes: its buffer, and its edits in bytes. */
typedef struct {
	const LspFileEdit *fe;
	Buffer *bp;
	bool opened;		/* Visited for the rename. */
	Edit *edits;
	size_t nedits;
} Target;

static void
free_targets (Target *t, size_t n, bool kill_opened)
{
	for (size_t i = 0; i < n; i++) {
		free (t[i].edits);
		if (kill_opened && t[i].opened && buffer_is_live (t[i].bp) && !t[i].bp->modified &&
		    window_showing (t[i].bp) == NULL)
			buffer_kill (t[i].bp);
	}
	free (t);
}

/* Why the buffers would not take the rename as it is, or NULL. */
static char *
check_target (Target *t)
{
	Buffer *bp = t->bp;
	const LspFileEdit *fe = t->fe;
	if (bp->readonly)
		return xasprintf ("%s is read-only", bp->name);
	if (!t->opened && buffer_disk_conflict (bp))
		return xasprintf ("%s changed on disk", bp->name);
	for (size_t i = 0; i < nav.nsnap; i++)
		if (nav.snap_bp[i] == bp && nav.snap_changes[i] != bp->changes)
			return xasprintf ("%s changed since the rename was asked for", bp->name);
	if (fe->version >= 0) {
		LspDoc *d = bp->lsp;
		if (d == NULL || d->state != DOC_OPEN || d->dirty || d->version != fe->version)
			return xasprintf ("it is for another version of %s", bp->name);
	}
	if (buffer_length (bp) > LSP_MAX_DOC)
		return xasprintf ("%s is too large", bp->name);
	size_t len;
	char *text = buffer_text (bp, &len);
	LspLineCache c = { 0, 0 };
	t->edits = xmalloc (MAX (fe->nedits, 1) * sizeof (Edit));
	char *why = NULL;
	for (size_t i = 0; i < fe->nedits && why == NULL; i++) {
		const LspRangeEdit *re = &fe->edits[i];
		size_t s, e;
		if (!lsp_pos_to_offset (text, len, re->line, re->col, &c, &s) ||
		    !lsp_pos_to_offset (text, len, re->end_line, re->end_col, &c, &e) || s > e)
			why = xasprintf ("it changes a place that is not in %s", bp->name);
		else
			t->edits[t->nedits++] = (Edit) { s, e, re->text, i };
	}
	free (text);
	if (why == NULL && !check_edits (t->edits, t->nedits, len))
		why = xasprintf ("its changes to %s overlap", bp->name);
	return why;
}

static void
deliver_rename (LspEvent *ev)
{
	if (!buffer_is_live (nav.bp)) {
		clear_nav ();
		return;
	}
	if (ev->nfiles == 0) {
		clear_nav ();
		minibuf_error ("Nothing to rename here");
		return;
	}
	/* Every file must take its edits before any is changed. */
	Target *t = xzalloc (ev->nfiles * sizeof (Target));
	char *why = NULL;
	for (size_t i = 0; i < ev->nfiles && why == NULL; i++) {
		const LspFileEdit *fe = &ev->files[i];
		t[i].fe = fe;
		t[i].bp = buffer_visiting (fe->path);
		if (t[i].bp == NULL && fe->real != NULL)
			t[i].bp = buffer_visiting (fe->real);
		if (t[i].bp == NULL) {
			struct stat st;
			if (stat (fe->path, &st) != 0 || !S_ISREG (st.st_mode))
				why = xasprintf ("%s is not a file here", fe->path);
			else if (st.st_size > (off_t) LSP_MAX_DOC)
				why = xasprintf ("%s is too large", fe->path);
			else if ((t[i].bp = find_file_noselect (fe->path)) == NULL)
				why = xasprintf ("cannot read %s", fe->path);
			else
				t[i].opened = true;
		}
		for (size_t k = 0; k < i && why == NULL; k++)
			if (t[k].bp == t[i].bp)
				why = xasprintf ("it names %s twice", t[i].bp->name);
		if (why == NULL)
			why = check_target (&t[i]);
	}
	if (why != NULL) {
		free_targets (t, ev->nfiles, true);
		clear_nav ();
		minibuf_error ("Rename refused, nothing changed: %s", why);
		free (why);
		return;
	}

	size_t total = 0;
	for (size_t i = 0; i < ev->nfiles; i++) {
		Buffer *bp = t[i].bp;
		Marker *pt = xzalloc (sizeof (Marker));
		marker_move (pt, bp, buffer_pt (bp));
		if (bp != cur_bp)
			undo_start_sequence_in (bp);
		apply_edits (bp, t[i].edits, t[i].nedits, SIZE_MAX);
		if (bp != cur_bp)
			undo_end_sequence_in (bp);
		buffer_goto_offset (bp, pt->o);
		marker_free (pt);
		total += t[i].nedits;
	}
	thisflag |= FLAG_NEED_RESYNC;
	size_t nfiles = ev->nfiles;
	free_targets (t, nfiles, false);
	minibuf_write ("Renamed `%s' to `%s': %zu change%s in %zu file%s, not saved yet",
		       nav.old != NULL ? nav.old : "", nav.name != NULL ? nav.name : "", total, total == 1 ? "" : "s",
		       nfiles, nfiles == 1 ? "" : "s");
	clear_nav ();
}

/* Run what answers asked for, as a command of its own. */
static bool
F_deliver (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (notice != NULL) {
		char *s = notice;
		notice = NULL;
		if (notice_error)
			minibuf_error ("%s", s);
		else
			minibuf_write ("%s", s);
		free (s);
	}
	LspEvent *ev = result;
	result = NULL;
	if (ev != NULL && nav_current (ev)) {
		if (ev->kind == EV_LOCATIONS)
			deliver_locations (ev);
		else
			deliver_rename (ev);
	}
	lsp_event_free (ev);
	return true;
}

static LispFunc deliver_fn = { "lsp-deliver", F_deliver, false, NULL };

/*--------------------------------------------------------------------------
 * The event loop.
 *--------------------------------------------------------------------------*/

static bool
handle_event (LspEvent *ev)
{
	switch (ev->kind) {
	case EV_DISCOVERED:
		discovered (ev);
		return false;
	case EV_READY:
		ev->srv->ready = true;
		free (ev->srv->triggers);
		ev->srv->triggers = ev->triggers;
		ev->triggers = NULL;
		return false;
	case EV_EXITED:
		server_exited (ev->srv, ev->message);
		return true;
	case EV_COMPLETION:
		return completion_answer (ev);
	case EV_LOCATIONS:
	case EV_RENAME:
		if (nav_current (ev)) {
			lsp_event_free (result);
			result = ev;
			nav.answered = true;
			return true;
		}
		return false;
	case EV_ERROR:
		if (ev->request != JOB_COMPLETION && nav_current (ev)) {
			nav.active = false;
			defer_notice (true, "%s", ev->message != NULL ? ev->message : "The request failed");
		}
		return false;
	}
	return false;
}

static bool
handle_events (void)
{
	char buf[256];
	while (read (event_pipe[0], buf, sizeof buf) > 0)
		;
	pthread_mutex_lock (&event_lock);
	LspEvent *list = events;
	events = NULL;
	events_tail = &events;
	pthread_mutex_unlock (&event_lock);
	bool redraw = false;
	while (list != NULL) {
		LspEvent *next = list->next;
		list->next = NULL;
		redraw |= handle_event (list);
		if (list != result)
			lsp_event_free (list);
		list = next;
	}
	return redraw;
}

static bool
on_wake (void)
{
	return handle_events ();
}

bool
lsp_wants_idle (void)
{
	return (result != NULL || notice != NULL) && !command_running ();
}

void
lsp_idle (void)
{
	if (!started)
		return;
	handle_events ();
	flush_all ();
	/* Not between the keys of a C-u argument, either. */
	if ((result == NULL && notice == NULL) || command_running () || term_minibuf_active () ||
	    (lastflag & FLAG_SET_UNIARG))
		return;
	winhist_before_command ();
	call_command (&deliver_fn, 1, NULL);
	winhist_after_command ();
	if (lastflag & FLAG_NEED_RESYNC)
		window_resync (cur_wp);
}

void
lsp_after_command (void)
{
	if (!started)
		return;
	if (self_insert_fn == NULL) {
		self_insert_fn = lisp_func_find ("self-insert-command");
		backward_delete_fn = lisp_func_find ("backward-delete-char");
	}
	if (cur_bp != NULL)
		attach (cur_bp);
	update_session (last_command ());
	flush_all ();
}

/*--------------------------------------------------------------------------
 * Commands.
 *--------------------------------------------------------------------------*/

static bool
F_lsp_find_definition (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return start_nav (JOB_DEFINITION, NULL, NULL);
}

static bool
F_lsp_find_references (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return start_nav (JOB_REFERENCES, NULL, NULL);
}

static bool
F_lsp_pop_back (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	while (njumps > 0) {
		Marker *m = jumps[--njumps];
		Buffer *bp = m->bp;
		size_t o = m->o;
		marker_free (m);
		if (bp == NULL || !buffer_is_live (bp))
			continue;
		if (bp != cur_bp)
			buffer_switch_to (bp, true);
		buffer_goto_offset (cur_bp, MIN (o, buffer_length (cur_bp)));
		thisflag |= FLAG_NEED_RESYNC;
		return true;
	}
	minibuf_error ("No previous location");
	return false;
}

static bool
F_lsp_rename (long uniarg, Args *args)
{
	(void) uniarg;
	char *name = NULL;
	if (args != NULL && !args_empty (args))
		name = args_poll (args);
	size_t pt = buffer_pt (cur_bp), s = word_start (cur_bp, pt), e = pt;
	while (e < buffer_length (cur_bp) && e - s < 1024 && lsp_word_byte ((unsigned char) buffer_get_char (cur_bp, e)))
		e++;
	Estr *es = buffer_get_region (cur_bp, region_new (s, e));
	char *old = xstrndup (es->text, es->len);
	estr_free (es);
	if (*old == '\0') {
		free (old);
		free (name);
		minibuf_error ("No name at point to rename");
		return false;
	}
	if (cur_bp->lsp == NULL && language_of (cur_bp->filename) < 0) {
		free (old);
		free (name);
		minibuf_error ("No language server for this buffer");
		return false;
	}
	if (name == NULL) {
		name = minibuf_read ("Rename `%s' to: ", old, old);
		if (name == NULL) {
			free (old);
			return funcall ("keyboard-quit");
		}
	}
	bool ok = false;
	if (*name == '\0' || strcmp (name, old) == 0)
		minibuf_error ("The name is the same");
	else
		ok = start_nav (JOB_RENAME, name, old);
	free (name);
	free (old);
	return ok;
}

static bool
F_lsp_complete (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	LspDoc *d = command_doc ();
	if (d == NULL)
		return false;
	if (d->state != DOC_OPEN) {
		minibuf_write ("Starting %s...", server_kinds[languages[d->lang].kind].program);
		return true;
	}
	size_t pt = buffer_pt (cur_bp);
	size_t start = word_start (cur_bp, pt);
	start_session (cur_bp, start, false, true);
	request_completion ('\0', true);
	return true;
}

static bool
F_lsp_restart (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	LspDoc *d = command_doc ();
	if (d == NULL)
		return false;
	LspServer *srv = d->srv;
	if (srv == NULL)
		return true;
	stop_server (srv);
	if (nav.srv == srv)
		clear_nav ();
	for (LspDoc *x = docs; x != NULL; x = x->next)
		if (x->srv == srv) {
			if (cs.doc == x)
				end_session ();
			rediscover (x);
		}
	minibuf_write ("Restarting %s...", srv->name);
	return true;
}

static void
describe_doc (void *data)
{
	(void) data;
	bprintf ("Language servers:\n\n");
	if (servers == NULL)
		bprintf ("  None running.\n");
	for (LspServer *s = servers; s != NULL; s = s->next) {
		pid_t pid = lsp_server_pid (s);
		bprintf ("  %s (pid %ld)%s%s\n    root: %s\n", s->exe, (long) pid, s->ready ? "" : ", starting",
			 s->dying ? ", stopping" : "", s->root != NULL ? s->root : "(single files)");
	}
	bprintf ("\nBuffers:\n\n");
	static const char *const states[] = { "finding its server", "open", "too large to send",
					      "no server", "its server exited" };
	for (LspDoc *d = docs; d != NULL; d = d->next) {
		const char *program = server_kinds[languages[d->lang].kind].program;
		bprintf ("  %s: %s, %s%s\n", d->bp->name, program, states[d->state],
			 d->missing ? " (not on PATH)" : "");
	}
}

static bool
F_lsp_describe (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	write_temp_buffer ("*Language servers*", true, describe_doc, NULL);
	return true;
}

/*--------------------------------------------------------------------------
 * Starting and stopping.
 *--------------------------------------------------------------------------*/

void
lsp_shutdown (bool graceful)
{
	if (!started)
		return;
	if (graceful) {
		for (LspServer *s = servers; s != NULL; s = s->next)
			stop_server (s);
		int64_t end = monotonic_ms () + SHUTDOWN_WAIT_MS;
		while (servers != NULL) {
			int64_t left = end - monotonic_ms ();
			if (left <= 0)
				break;
			struct pollfd fd = { event_pipe[0], POLLIN, 0 };
			poll (&fd, 1, (int) MIN (left, 50));
			handle_events ();
		}
	}
	/* What did not exit in time is killed, with what it started. */
	for (LspServer *s = servers; s != NULL; s = s->next) {
		pid_t pid = 0;
		if (pthread_mutex_trylock (&s->lock) == 0) {
			pid = s->pid;
			pthread_mutex_unlock (&s->lock);
		}
		if (pid > 0 && kill (-pid, SIGKILL) != 0)
			kill (pid, SIGKILL);
	}
}

void
lsp_init (void)
{
	if (cloexec_pipe (event_pipe, true)) {
		process_watch_fd (event_pipe[0], on_wake);
		started = true;
	}

	lisp_func_new ("lsp-find-definition", F_lsp_find_definition, true,
		       "Go to the definition of the name at point, as the language server\n"
		       "finds it; with more than one, choose. M-, goes back.");
	lisp_func_new ("lsp-find-references", F_lsp_find_references, true,
		       "List the references to the name at point, as the language server\n"
		       "finds them, and go to the one chosen. M-, goes back.");
	lisp_func_new ("lsp-pop-back", F_lsp_pop_back, true,
		       "Go back to where point was before the last jump to a definition or\n"
		       "a reference.");
	lisp_func_new ("lsp-rename", F_lsp_rename, true,
		       "Rename the name at point everywhere the language server finds it,\n"
		       "in all the files of the project. The files changed are left unsaved.");
	lisp_func_new ("lsp-complete", F_lsp_complete, true,
		       "Show the completions of the word before point. The popup also\n"
		       "appears by itself as you type.");
	lisp_func_new ("lsp-restart", F_lsp_restart, true,
		       "Restart the language server of the current buffer.");
	lisp_func_new ("lsp-describe", F_lsp_describe, true,
		       "Show the language servers running, and the buffers they follow.");
	lisp_func_new ("lsp-completion-next", F_lsp_completion_next, true,
		       "Select the next completion in the popup.");
	lisp_func_new ("lsp-completion-previous", F_lsp_completion_previous, true,
		       "Select the previous completion in the popup.");
	lisp_func_new ("lsp-completion-next-page", F_lsp_completion_next_page, true,
		       "Select the completion a page further down the popup.");
	lisp_func_new ("lsp-completion-previous-page", F_lsp_completion_previous_page, true,
		       "Select the completion a page further up the popup.");
	lisp_func_new ("lsp-completion-accept", F_lsp_completion_accept, true,
		       "Insert the completion selected in the popup.");
	lisp_func_new ("lsp-completion-dismiss", F_lsp_completion_dismiss, true,
		       "Close the completion popup until another word is typed.");
	next_fn = lisp_func_find ("lsp-completion-next");
	prev_fn = lisp_func_find ("lsp-completion-previous");
	next_page_fn = lisp_func_find ("lsp-completion-next-page");
	prev_page_fn = lisp_func_find ("lsp-completion-previous-page");
	accept_fn = lisp_func_find ("lsp-completion-accept");
	dismiss_fn = lisp_func_find ("lsp-completion-dismiss");
	complete_fn = lisp_func_find ("lsp-complete");
}
