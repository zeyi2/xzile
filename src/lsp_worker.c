/* Language Server Protocol client: the threads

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

/* Each server has a thread of its own, which starts the server with
   posix_spawn, on three pipes of its own (not through process.c, whose
   output is read on the main thread), and waits for it with waitpid on
   its pid alone, so that process.c, which also waits only for its own
   children, never takes its exit. The thread reads and writes without
   blocking: messages are framed as they come, in pieces or many at
   once, and what the server does not read yet is kept, up to a limit,
   so that a server that stops reading cannot stop the editor.

   The thread keeps a copy of each document it has open, changed as the
   buffer is, so that positions are worked out here and not on the main
   thread: what point is in lines and UTF-16 columns, and where the
   text edits of completion candidates are in bytes. Answers to
   requests that the document has changed since are dropped; a newer
   completion request replaces one not yet sent, and cancels one sent
   (latest wins). Only plain data goes back to the main thread.

   Before the server is ready, and while it has much it has not read,
   changes are only made in the copy, which is sent whole later: what
   is kept for a server stays about the size of its documents, however
   much is typed. */

#include "xzile.h"
#include "lsp.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char **environ;

#define READ_CHUNK 65536
#define READ_BUDGET (4u << 20)	/* Bytes read before looking at jobs again. */
#define MAX_HEADER 8192
#define STDERR_TAIL 2048
#define INIT_TIMEOUT_MS 30000
#define SHUTDOWN_MS 1000
#define EXIT_WAIT_MS 500
#define GROUP_WAIT_MS 200
#define FULL_SYNC_DELAY_MS 100
#define BACKLOG (1u << 20)	/* Unwritten bytes past which changes are merged. */
#define MAX_CANDIDATES 20000	/* Read from one answer, before sorting. */

typedef struct WDoc WDoc;
struct WDoc {
	WDoc *next;
	unsigned id;
	char *uri, *path, *language;
	char *text;
	size_t len, cap;
	long version;
	unsigned long edits;
	bool full_pending;	/* A full-text change is owed, */
	int64_t full_at;	/* from then, */
	bool save_pending;	/* and a didSave after it. */
	LspLineCache cache;
};

typedef struct Req Req;
struct Req {
	Req *next;
	long id;
	enum LspJobKind kind;
	unsigned doc;
	unsigned long token, edits;
	size_t offset;
	int64_t deadline;
};

typedef struct {
	LspServer *srv;
	int in, out, err;	/* The server's standard input, output, error. */
	pid_t pid;
	StrBuf outq;		/* Not written yet, from `outq_off'. */
	size_t outq_off;
	char *inbuf;		/* Read, not framed yet, from `in_off'. */
	size_t in_off, in_len, in_cap;
	long need;		/* Bytes of the body being read; -1 in headers. */
	size_t skip;		/* Bytes of a body too large, to drop. */
	char tail[STDERR_TAIL];	/* The end of its standard error. */
	size_t tail_len;
	WDoc *docs;
	Req *reqs;
	long next_id;
	long init_id, shutdown_id;
	int64_t init_deadline, shutdown_deadline;
	bool ready, stopping, done;
	char *failure;		/* Why it was given up. */
	LspJob *deferred, **deferred_tail;	/* Requests until it is ready. */
	LspJob *completion;	/* The completion request to send next, */
	int64_t completion_at;	/* then. */
	long completion_id;	/* The one sent and not answered, or 0. */
	int sync;		/* 0 none, 1 whole text, 2 changes. */
	bool can_complete, can_define, can_refer, can_rename;
} Worker;

/*--------------------------------------------------------------------------
 * Threads.
 *--------------------------------------------------------------------------*/

/* Threads leave signals to the main thread, which the frontends
   handle. */
static bool
start_thread (pthread_t *t, void *(*fn) (void *), void *arg, bool detach)
{
	sigset_t all, old;
	sigfillset (&all);
	pthread_sigmask (SIG_SETMASK, &all, &old);
	pthread_attr_t attr;
	pthread_attr_init (&attr);
	if (detach)
		pthread_attr_setdetachstate (&attr, PTHREAD_CREATE_DETACHED);
	bool ok = pthread_create (t, &attr, fn, arg) == 0;
	pthread_attr_destroy (&attr);
	pthread_sigmask (SIG_SETMASK, &old, NULL);
	return ok;
}

static void
set_nonblock_cloexec (int fd)
{
	fcntl (fd, F_SETFL, fcntl (fd, F_GETFL) | O_NONBLOCK);
	fcntl (fd, F_SETFD, FD_CLOEXEC);
}

static void
close_fd (int *fd)
{
	if (*fd >= 0) {
		close (*fd);
		*fd = -1;
	}
}

/*--------------------------------------------------------------------------
 * Output.
 *--------------------------------------------------------------------------*/

static void
give_up (Worker *w, const char *why)
{
	if (w->failure == NULL)
		w->failure = xstrdup (why);
	w->done = true;
}

static size_t
pending_output (const Worker *w)
{
	return w->outq.len - w->outq_off;
}

/* Whether the server is so far behind in reading that changes are
   better merged into one text, sent once it has caught up. */
static bool
backed_up (const Worker *w)
{
	return pending_output (w) > BACKLOG;
}

static void
flush_output (Worker *w)
{
	while (w->in >= 0 && pending_output (w) > 0) {
		ssize_t n = write (w->in, w->outq.s + w->outq_off, pending_output (w));
		if (n > 0) {
			w->outq_off += (size_t) n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			break;
		/* The server closed its input: it is exiting. */
		close_fd (&w->in);
	}
	if (pending_output (w) == 0) {
		w->outq.len = w->outq_off = 0;
		w->outq.s[0] = '\0';
	} else if (w->outq_off > (1u << 20) && w->outq_off > w->outq.len / 2) {
		memmove (w->outq.s, w->outq.s + w->outq_off, pending_output (w));
		w->outq.len -= w->outq_off;
		w->outq_off = 0;
	}
	if (pending_output (w) > LSP_MAX_OUTPUT)
		give_up (w, "stopped reading what it is sent");
}

static void
send_body (Worker *w, StrBuf *body)
{
	if (debug_enabled ("lsp"))
		debug_log ("lsp", "%s <- %.*s", w->srv->name, (int) MIN (body->len, 400), body->s);
	if (w->in >= 0) {
		sb_addf (&w->outq, "Content-Length: %zu\r\n\r\n", body->len);
		sb_addn (&w->outq, body->s, body->len);
	}
	sb_free (body);
	flush_output (w);
}

static long
send_request (Worker *w, const char *method, const char *params)
{
	long id = ++w->next_id;
	StrBuf b;
	sb_init (&b);
	sb_addf (&b, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"method\":\"%s\",\"params\":%s}", id, method, params);
	send_body (w, &b);
	return id;
}

static void
send_notification (Worker *w, const char *method, const char *params)
{
	StrBuf b;
	sb_init (&b);
	sb_addf (&b, "{\"jsonrpc\":\"2.0\",\"method\":\"%s\",\"params\":%s}", method, params);
	send_body (w, &b);
}

static void
add_id (StrBuf *b, const Json *id)
{
	long n;
	if (json_long (id, &n))
		sb_addf (b, "%ld", n);
	else if (json_string (id) != NULL)
		json_add_string (b, id->str, id->len);
	else
		sb_add (b, "null");
}

static void
send_reply (Worker *w, const Json *id, const char *result, const char *error)
{
	StrBuf b;
	sb_init (&b);
	sb_add (&b, "{\"jsonrpc\":\"2.0\",\"id\":");
	add_id (&b, id);
	if (error != NULL)
		sb_addf (&b, ",\"error\":%s}", error);
	else
		sb_addf (&b, ",\"result\":%s}", result);
	send_body (w, &b);
}

static void
send_cancel (Worker *w, long id)
{
	char params[64];
	snprintf (params, sizeof params, "{\"id\":%ld}", id);
	send_notification (w, "$/cancelRequest", params);
}

/*--------------------------------------------------------------------------
 * Documents.
 *--------------------------------------------------------------------------*/

static WDoc *
find_doc (Worker *w, unsigned id)
{
	for (WDoc *d = w->docs; d != NULL; d = d->next)
		if (d->id == id)
			return d;
	return NULL;
}

static void
free_doc (WDoc *d)
{
	free (d->uri);
	free (d->path);
	free (d->language);
	free (d->text);
	free (d);
}

static void
doc_replace (WDoc *d, size_t off, size_t del, const char *text, size_t len)
{
	off = MIN (off, d->len);
	del = MIN (del, d->len - off);
	lsp_line_cache_edit (d->text, &d->cache, off);
	size_t newlen = d->len - del + len;
	if (newlen + 1 > d->cap) {
		d->cap = MAX (newlen + 1, d->cap * 2);
		d->text = xrealloc (d->text, d->cap);
	}
	memmove (d->text + off + len, d->text + off + del, d->len - off - del);
	memcpy (d->text + off, text, len);
	d->len = newlen;
	d->text[d->len] = '\0';
}

static void
add_position (StrBuf *b, WDoc *d, size_t off)
{
	long line, col;
	lsp_offset_to_pos (d->text, d->len, off, &d->cache, &line, &col);
	sb_addf (b, "{\"line\":%ld,\"character\":%ld}", line, col);
}

static void
add_doc_id (StrBuf *b, WDoc *d)
{
	sb_add (b, "{\"uri\":");
	json_add_string (b, d->uri, strlen (d->uri));
	sb_add (b, "}");
}

static void
send_saved (Worker *w, WDoc *d)
{
	d->save_pending = false;
	StrBuf p;
	sb_init (&p);
	sb_add (&p, "{\"textDocument\":");
	add_doc_id (&p, d);
	sb_add (&p, "}");
	send_notification (w, "textDocument/didSave", p.s);
	sb_free (&p);
}

static void
send_full_text (Worker *w, WDoc *d)
{
	d->full_pending = false;
	StrBuf p;
	sb_init (&p);
	sb_add (&p, "{\"textDocument\":{\"uri\":");
	json_add_string (&p, d->uri, strlen (d->uri));
	sb_addf (&p, ",\"version\":%ld},\"contentChanges\":[{\"text\":", d->version);
	json_add_string (&p, d->text, d->len);
	sb_add (&p, "}]}");
	send_notification (w, "textDocument/didChange", p.s);
	sb_free (&p);
	if (d->save_pending)
		send_saved (w, d);
}

/* Owe the server the whole text, from `at'. */
static void
owe_full_text (WDoc *d, int64_t at)
{
	if (!d->full_pending) {
		d->full_pending = true;
		d->full_at = at;
	}
}

/* Before a request, the server must have the text it is about. */
static void
sync_doc (Worker *w, WDoc *d)
{
	if (d->full_pending)
		send_full_text (w, d);
}

static void
send_open (Worker *w, WDoc *d)
{
	d->full_pending = d->save_pending = false;
	StrBuf p;
	sb_init (&p);
	sb_add (&p, "{\"textDocument\":{\"uri\":");
	json_add_string (&p, d->uri, strlen (d->uri));
	sb_add (&p, ",\"languageId\":");
	json_add_string (&p, d->language, strlen (d->language));
	sb_addf (&p, ",\"version\":%ld,\"text\":", d->version);
	json_add_string (&p, d->text, d->len);
	sb_add (&p, "}}");
	send_notification (w, "textDocument/didOpen", p.s);
	sb_free (&p);
}

/* Before the server is ready, `sync' is 0: documents are only kept
   here, with their changes made, and opened in the server once it is
   ready, with the text they have then. */
static void
open_doc (Worker *w, LspJob *j)
{
	WDoc *d = xzalloc (sizeof (WDoc));
	d->id = j->doc;
	d->uri = j->uri;
	d->path = j->path;
	d->language = j->language;
	d->text = j->text;
	d->len = j->len;
	d->cap = j->len + 1;
	d->version = j->version;
	d->edits = j->edits;
	j->uri = j->path = j->language = j->text = NULL;
	d->next = w->docs;
	w->docs = d;
	if (w->sync != 0)
		send_open (w, d);
}

static void
change_doc (Worker *w, LspJob *j)
{
	WDoc *d = find_doc (w, j->doc);
	if (d == NULL)
		return;
	d->version = j->version;
	d->edits = j->edits;
	if (j->full) {
		free (d->text);
		d->text = j->text;
		d->len = j->len;
		d->cap = j->len + 1;
		j->text = NULL;
		d->cache.off = d->cache.line = 0;
		if (w->sync == 0)
			return;
		if (backed_up (w))
			owe_full_text (d, 0);
		else
			send_full_text (w, d);
		return;
	}
	/* Changes after an unsent full text, or to a server that has much
	   to read yet, are merged into the full text. */
	if (w->sync != 2 || d->full_pending || backed_up (w)) {
		for (size_t i = 0; i < j->nchanges; i++) {
			LspChange *c = &j->changes[i];
			doc_replace (d, c->off, c->del, c->text, c->len);
		}
		if (w->sync == 1)
			owe_full_text (d, monotonic_ms () + FULL_SYNC_DELAY_MS);
		else if (w->sync == 2)
			owe_full_text (d, 0);
		return;
	}
	StrBuf p;
	sb_init (&p);
	sb_add (&p, "{\"textDocument\":{\"uri\":");
	json_add_string (&p, d->uri, strlen (d->uri));
	sb_addf (&p, ",\"version\":%ld},\"contentChanges\":[", d->version);
	for (size_t i = 0; i < j->nchanges; i++) {
		LspChange *c = &j->changes[i];
		size_t off = MIN (c->off, d->len), del = MIN (c->del, d->len - off);
		sb_add (&p, i > 0 ? ",{\"range\":{\"start\":" : "{\"range\":{\"start\":");
		add_position (&p, d, off);
		sb_add (&p, ",\"end\":");
		add_position (&p, d, off + del);
		sb_add (&p, "},\"text\":");
		json_add_string (&p, c->text, c->len);
		sb_add (&p, "}");
		doc_replace (d, off, del, c->text, c->len);
	}
	sb_add (&p, "]}");
	send_notification (w, "textDocument/didChange", p.s);
	sb_free (&p);
}

static void
close_doc (Worker *w, unsigned id)
{
	for (WDoc **dp = &w->docs; *dp != NULL; dp = &(*dp)->next)
		if ((*dp)->id == id) {
			WDoc *d = *dp;
			*dp = d->next;
			if (w->sync != 0) {
				StrBuf p;
				sb_init (&p);
				sb_add (&p, "{\"textDocument\":");
				add_doc_id (&p, d);
				sb_add (&p, "}");
				send_notification (w, "textDocument/didClose", p.s);
				sb_free (&p);
			}
			free_doc (d);
			return;
		}
}

/*--------------------------------------------------------------------------
 * Requests.
 *--------------------------------------------------------------------------*/

static Req *
add_req (Worker *w, long id, enum LspJobKind kind, const LspJob *j, int64_t deadline)
{
	Req *r = xzalloc (sizeof (Req));
	r->id = id;
	r->kind = kind;
	if (j != NULL) {
		r->doc = j->doc;
		r->token = j->token;
		r->edits = j->edits;
		r->offset = j->offset;
	}
	r->deadline = deadline;
	r->next = w->reqs;
	w->reqs = r;
	return r;
}

static Req *
take_req (Worker *w, long id)
{
	for (Req **rp = &w->reqs; *rp != NULL; rp = &(*rp)->next)
		if ((*rp)->id == id) {
			Req *r = *rp;
			*rp = r->next;
			return r;
		}
	return NULL;
}

static void
post_error (Worker *w, enum LspJobKind kind, unsigned doc, unsigned long token, const char *msg)
{
	LspEvent *ev = lsp_event_new (EV_ERROR, w->srv);
	ev->request = kind;
	ev->doc = doc;
	ev->token = token;
	ev->message = xstrdup (msg);
	lsp_post_event (ev);
}

static const char *
request_method (enum LspJobKind kind)
{
	switch (kind) {
	case JOB_DEFINITION: return "textDocument/definition";
	case JOB_REFERENCES: return "textDocument/references";
	case JOB_RENAME: return "textDocument/rename";
	default: return "textDocument/completion";
	}
}

static bool
capable (Worker *w, enum LspJobKind kind)
{
	switch (kind) {
	case JOB_DEFINITION: return w->can_define;
	case JOB_REFERENCES: return w->can_refer;
	case JOB_RENAME: return w->can_rename;
	default: return w->can_complete;
	}
}

static void
send_position_request (Worker *w, LspJob *j)
{
	WDoc *d = find_doc (w, j->doc);
	if (!capable (w, j->kind)) {
		char *msg = xasprintf ("%s does not support %s", w->srv->name,
				       j->kind == JOB_DEFINITION ? "finding definitions"
				       : j->kind == JOB_REFERENCES ? "finding references" : "renaming");
		post_error (w, j->kind, j->doc, j->token, msg);
		free (msg);
		return;
	}
	if (d == NULL) {
		post_error (w, j->kind, j->doc, j->token, "The buffer is not open in the language server");
		return;
	}
	sync_doc (w, d);
	StrBuf p;
	sb_init (&p);
	sb_add (&p, "{\"textDocument\":");
	add_doc_id (&p, d);
	sb_add (&p, ",\"position\":");
	add_position (&p, d, MIN (j->offset, d->len));
	if (j->kind == JOB_REFERENCES)
		sb_add (&p, ",\"context\":{\"includeDeclaration\":true}");
	else if (j->kind == JOB_RENAME) {
		sb_add (&p, ",\"newName\":");
		json_add_string (&p, j->name, strlen (j->name));
	}
	sb_add (&p, "}");
	long id = send_request (w, request_method (j->kind), p.s);
	sb_free (&p);
	add_req (w, id, j->kind, j, monotonic_ms () + w->srv->timeout_ms);
}

/* Whether the waiting completion request may be sent: once it is due,
   and the server has read what it was sent before, so that a server
   that is slow to read gets the latest request, not a queue of old
   ones. */
static bool
completion_due (const Worker *w, int64_t now)
{
	return w->ready && w->completion != NULL && now >= w->completion_at && pending_output (w) == 0;
}

static void
send_completion (Worker *w, int64_t now)
{
	if (!completion_due (w, now))
		return;
	LspJob *j = w->completion;
	w->completion = NULL;
	WDoc *d = find_doc (w, j->doc);
	if (d == NULL || d->edits != j->edits || !w->can_complete) {
		lsp_job_free (j);
		return;
	}
	if (w->completion_id != 0) {
		free (take_req (w, w->completion_id));
		send_cancel (w, w->completion_id);
		w->completion_id = 0;
	}
	sync_doc (w, d);
	StrBuf p;
	sb_init (&p);
	sb_add (&p, "{\"textDocument\":");
	add_doc_id (&p, d);
	sb_add (&p, ",\"position\":");
	add_position (&p, d, MIN (j->offset, d->len));
	if (j->name != NULL) {
		sb_add (&p, ",\"context\":{\"triggerKind\":2,\"triggerCharacter\":");
		json_add_string (&p, j->name, strlen (j->name));
		sb_add (&p, "}}");
	} else
		sb_add (&p, ",\"context\":{\"triggerKind\":1}}");
	w->completion_id = send_request (w, "textDocument/completion", p.s);
	sb_free (&p);
	add_req (w, w->completion_id, JOB_COMPLETION, j, now + w->srv->timeout_ms);
	lsp_job_free (j);
}

static void
cancel_request (Worker *w, unsigned long token)
{
	for (LspJob **jp = &w->deferred; *jp != NULL; jp = &(*jp)->next)
		if ((*jp)->token == token && (*jp)->kind != JOB_CANCEL) {
			LspJob *j = *jp;
			*jp = j->next;
			if (*jp == NULL)
				w->deferred_tail = jp;
			lsp_job_free (j);
			break;
		}
	for (Req *r = w->reqs; r != NULL; r = r->next)
		if (r->token == token && r->kind != JOB_COMPLETION) {
			long id = r->id;
			free (take_req (w, id));
			send_cancel (w, id);
			return;
		}
}

static void start_shutdown (Worker *w);

static void
do_job (Worker *w, LspJob *j)
{
	switch (j->kind) {
	case JOB_OPEN: open_doc (w, j); break;
	case JOB_CHANGE: change_doc (w, j); break;
	case JOB_CLOSE: close_doc (w, j->doc); break;
	case JOB_SAVE: {
		WDoc *d = find_doc (w, j->doc);
		if (d == NULL || w->sync == 0)
			break;
		if (d->full_pending && backed_up (w))
			d->save_pending = true;
		else {
			sync_doc (w, d);
			send_saved (w, d);
		}
		break;
	}
	case JOB_DEFINITION:
	case JOB_REFERENCES:
	case JOB_RENAME:
		send_position_request (w, j);
		break;
	default:
		break;
	}
	lsp_job_free (j);
}

static void
take_job (Worker *w, LspJob *j)
{
	j->next = NULL;
	if (j->kind == JOB_SHUTDOWN) {
		lsp_job_free (j);
		start_shutdown (w);
		return;
	}
	if (w->stopping) {
		lsp_job_free (j);
		return;
	}
	if (j->kind == JOB_COMPLETION) {
		lsp_job_free (w->completion);
		w->completion = j;
		w->completion_at = monotonic_ms () + j->delay;
		return;
	}
	if (j->kind == JOB_CANCEL) {
		cancel_request (w, j->token);
		lsp_job_free (j);
		return;
	}
	/* Only requests wait for the server to be ready, and only the
	   latest of them, as the main thread cancels the one before. */
	if (!w->ready && (j->kind == JOB_DEFINITION || j->kind == JOB_REFERENCES || j->kind == JOB_RENAME)) {
		*w->deferred_tail = j;
		w->deferred_tail = &j->next;
		return;
	}
	do_job (w, j);
}

static void
take_jobs (Worker *w)
{
	char buf[256];
	while (read (w->srv->wake[0], buf, sizeof buf) > 0)
		;
	LspJob *jobs = lsp_server_take (w->srv);
	while (jobs != NULL) {
		LspJob *next = jobs->next;
		take_job (w, jobs);
		jobs = next;
	}
}

/*--------------------------------------------------------------------------
 * Answers.
 *--------------------------------------------------------------------------*/

/* A copy of `s', cut short at a character boundary. */
static char *
field (const char *s)
{
	if (s == NULL)
		return NULL;
	size_t len = strlen (s);
	if (len <= LSP_MAX_FIELD)
		return xstrdup (s);
	size_t cut = LSP_MAX_FIELD;
	while (cut > 0 && ((unsigned char) s[cut] & 0xC0) == 0x80)
		cut--;
	return xstrndup (s, cut);
}

static bool
range_pos (const Json *range, const char *which, long *line, long *col)
{
	const Json *p = json_get (range, which);
	return json_long (json_get (p, "line"), line) && json_long (json_get (p, "character"), col);
}

static bool
range_offsets (WDoc *d, const Json *range, size_t *start, size_t *end)
{
	long sl, sc, el, ec;
	if (!range_pos (range, "start", &sl, &sc) || !range_pos (range, "end", &el, &ec) ||
	    !lsp_pos_to_offset (d->text, d->len, sl, sc, &d->cache, start) ||
	    !lsp_pos_to_offset (d->text, d->len, el, ec, &d->cache, end))
		return false;
	return *start <= *end;
}

static void
free_item (LspItem *it)
{
	free (it->label);
	free (it->detail);
	free (it->filter);
	free (it->sort);
	free (it->text);
	for (size_t i = 0; i < it->nextra; i++)
		free (it->extra[i].text);
	free (it->extra);
}

static int
compare_items (const void *a, const void *b)
{
	const LspItem *x = a, *y = b;
	int c = strcmp (x->sort, y->sort);
	return c != 0 ? c : strcmp (x->label, y->label);
}

static bool
make_item (WDoc *d, const Json *it, const Json *defaults, size_t point, LspItem *out)
{
	const char *label = json_string (json_get (it, "label"));
	if (label == NULL)
		return false;
	memset (out, 0, sizeof *out);
	while (*label == ' ' || *label == '\t')
		label++;
	long kind = 0;
	json_long (json_get (it, "kind"), &kind);
	out->kind = (int) kind;
	const char *detail = json_string (json_get (it, "detail"));
	const Json *ld = json_get (it, "labelDetails");
	if (detail == NULL || *detail == '\0')
		detail = json_string (json_get (ld, "description"));
	if (detail == NULL || *detail == '\0')
		detail = json_string (json_get (ld, "detail"));
	const char *filter = json_string (json_get (it, "filterText"));
	const char *sort = json_string (json_get (it, "sortText"));

	const Json *te = json_get (it, "textEdit"), *range = NULL;
	const char *text = NULL;
	if (te != NULL && te->type == JSON_OBJECT) {
		text = json_string (json_get (te, "newText"));
		range = json_get (te, "range");
		if (range == NULL)
			range = json_get (te, "insert");
	} else if (json_get (defaults, "editRange") != NULL) {
		range = json_get (defaults, "editRange");
		if (json_get (range, "insert") != NULL)
			range = json_get (range, "insert");
		text = json_string (json_get (it, "textEditText"));
	} else
		text = json_string (json_get (it, "insertText"));
	if (text == NULL)
		text = label;
	long format = 1;
	if (!json_long (json_get (it, "insertTextFormat"), &format))
		json_long (json_get (defaults, "insertTextFormat"), &format);

	size_t start, end;
	if (range != NULL && range_offsets (d, range, &start, &end) && start <= point && point <= end) {
		/* On the line of point, as the protocol says. */
		bool one_line = true;
		for (size_t i = start; i < end && one_line; i++)
			one_line = d->text[i] != '\n' && d->text[i] != '\r';
		if (one_line) {
			out->has_range = true;
			out->start = start;
			out->end = end;
		}
	}

	const Json *extra = json_get (it, "additionalTextEdits");
	if (extra != NULL && extra->type == JSON_ARRAY && extra->n > 0) {
		out->extra = xzalloc (extra->n * sizeof (LspByteEdit));
		for (size_t i = 0; i < extra->n; i++) {
			const char *t = json_string (json_get (extra->items[i], "newText"));
			size_t s, e;
			if (t == NULL || !range_offsets (d, json_get (extra->items[i], "range"), &s, &e)) {
				free_item (out);
				return false;
			}
			out->extra[out->nextra++] = (LspByteEdit) { s, e, xstrdup (t) };
		}
	}

	out->label = field (label);
	out->detail = detail != NULL && *detail != '\0' ? field (detail) : NULL;
	out->filter = xstrdup (filter != NULL ? filter : label);
	out->sort = xstrdup (sort != NULL ? sort : label);
	out->text = format == 2 ? lsp_snippet_text (text) : xstrdup (text);
	return true;
}

static void
completion_answer (Worker *w, Req *r, const Json *result)
{
	WDoc *d = find_doc (w, r->doc);
	if (d == NULL || d->edits != r->edits)
		return;
	const Json *items = result, *defaults = NULL;
	bool incomplete = false;
	if (result != NULL && result->type == JSON_OBJECT) {
		incomplete = json_true (json_get (result, "isIncomplete"));
		items = json_get (result, "items");
		defaults = json_get (result, "itemDefaults");
	}
	LspEvent *ev = lsp_event_new (EV_COMPLETION, w->srv);
	ev->doc = r->doc;
	ev->token = r->token;
	ev->edits = r->edits;
	ev->offset = r->offset;
	ev->incomplete = incomplete;
	if (items != NULL && items->type == JSON_ARRAY && items->n > 0) {
		size_t n = MIN (items->n, MAX_CANDIDATES);
		ev->items = xmalloc (n * sizeof (LspItem));
		for (size_t i = 0; i < n; i++)
			if (make_item (d, items->items[i], defaults, MIN (r->offset, d->len), &ev->items[ev->nitems]))
				ev->nitems++;
		if (items->n > n)
			ev->incomplete = true;
		qsort (ev->items, ev->nitems, sizeof (LspItem), compare_items);
		if (ev->nitems > LSP_MAX_ITEMS) {
			for (size_t i = LSP_MAX_ITEMS; i < ev->nitems; i++)
				free_item (&ev->items[i]);
			ev->nitems = LSP_MAX_ITEMS;
			ev->incomplete = true;
		}
	}
	lsp_post_event (ev);
}

/* Files read for previews, for one answer. */
typedef struct {
	char *path;
	char *text;
	size_t len;
	LspLineCache cache;
} LinePreview;

static char *
preview_line (Worker *w, LinePreview **files, size_t *nfiles, const char *path, long line)
{
	const char *text = NULL;
	size_t len = 0;
	LspLineCache *cache = NULL;
	for (WDoc *d = w->docs; d != NULL && text == NULL; d = d->next)
		if (strcmp (d->path, path) == 0) {
			text = d->text;
			len = d->len;
			cache = &d->cache;
		}
	for (size_t i = 0; i < *nfiles && text == NULL; i++)
		if (strcmp ((*files)[i].path, path) == 0) {
			text = (*files)[i].text;
			len = (*files)[i].len;
			cache = &(*files)[i].cache;
		}
	if (text == NULL) {
		struct stat st;
		char *data = NULL;
		size_t n = 0;
		if (*nfiles >= 256 || stat (path, &st) != 0 || !S_ISREG (st.st_mode) || st.st_size > LSP_MAX_DOC ||
		    !read_file (path, &data, &n))
			return NULL;
		*files = xrealloc (*files, (*nfiles + 1) * sizeof (LinePreview));
		LinePreview *f = &(*files)[(*nfiles)++];
		f->path = xstrdup (path);
		f->text = data;
		f->len = n;
		f->cache.off = f->cache.line = 0;
		text = data;
		len = n;
		cache = &f->cache;
	}
	size_t start;
	if (line < 0 || !lsp_line_start (text, len, (size_t) line, cache, &start))
		return NULL;
	size_t end = start;
	while (end < len && text[end] != '\n' && text[end] != '\r')
		end++;
	while (start < end && (text[start] == ' ' || text[start] == '\t'))
		start++;
	char *s = xstrndup (text + start, end - start);
	char *f = field (s);
	free (s);
	for (char *p = f; *p != '\0'; p++)
		if ((unsigned char) *p < ' ')
			*p = ' ';
	return f;
}

static int
compare_locations (const void *a, const void *b)
{
	const LspLocation *x = a, *y = b;
	int c = strcmp (x->path, y->path);
	if (c != 0)
		return c;
	return x->line != y->line ? (x->line < y->line ? -1 : 1) : (x->col < y->col ? -1 : x->col > y->col);
}

static void
locations_answer (Worker *w, Req *r, const Json *result)
{
	LspEvent *ev = lsp_event_new (EV_LOCATIONS, w->srv);
	ev->request = r->kind;
	ev->doc = r->doc;
	ev->token = r->token;
	ev->edits = r->edits;
	ev->offset = r->offset;
	const Json *const *v = NULL;
	size_t n = 0;
	if (result != NULL && result->type == JSON_OBJECT) {
		v = (const Json *const *) &result;
		n = 1;
	} else if (result != NULL && result->type == JSON_ARRAY) {
		v = (const Json *const *) result->items;
		n = result->n;
	}
	LinePreview *files = NULL;
	size_t nfiles = 0;
	if (n > 0)
		ev->locs = xzalloc (MIN (n, LSP_MAX_LOCATIONS) * sizeof (LspLocation));
	for (size_t i = 0; i < n && ev->nlocs < LSP_MAX_LOCATIONS; i++) {
		const Json *e = v[i];
		const char *uri = json_string (json_get (e, "uri"));
		const Json *range = json_get (e, "range");
		if (uri == NULL) {
			uri = json_string (json_get (e, "targetUri"));
			range = json_get (e, "targetSelectionRange");
			if (range == NULL)
				range = json_get (e, "targetRange");
		}
		long line, col;
		char *path = lsp_uri_to_path (uri);
		if (path == NULL || !range_pos (range, "start", &line, &col)) {
			free (path);
			continue;
		}
		bool dup = false;
		for (size_t k = 0; k < ev->nlocs && !dup; k++)
			dup = ev->locs[k].line == line && ev->locs[k].col == col && strcmp (ev->locs[k].path, path) == 0;
		if (dup) {
			free (path);
			continue;
		}
		LspLocation *l = &ev->locs[ev->nlocs++];
		l->path = path;
		l->real = realpath (path, NULL);
		l->line = line;
		l->col = col;
		l->preview = preview_line (w, &files, &nfiles, path, line);
	}
	for (size_t i = 0; i < nfiles; i++) {
		free (files[i].path);
		free (files[i].text);
	}
	free (files);
	if (r->kind == JOB_REFERENCES)
		qsort (ev->locs, ev->nlocs, sizeof (LspLocation), compare_locations);
	lsp_post_event (ev);
}

/* The edits of a file, added to those already listed for it. */
static bool
add_file_edits (LspEvent *ev, const char *uri, long version, const Json *edits, size_t *total, const char **why)
{
	char *path = lsp_uri_to_path (uri);
	if (path == NULL) {
		*why = "it would change something that is not a local file";
		return false;
	}
	LspFileEdit *f = NULL;
	for (size_t i = 0; i < ev->nfiles && f == NULL; i++)
		if (strcmp (ev->files[i].path, path) == 0)
			f = &ev->files[i];
	if (f == NULL) {
		ev->files = xrealloc (ev->files, (ev->nfiles + 1) * sizeof (LspFileEdit));
		f = &ev->files[ev->nfiles++];
		memset (f, 0, sizeof *f);
		f->path = path;
		f->real = realpath (path, NULL);
		f->version = version;
	} else {
		free (path);
		if (f->version != version) {
			*why = "it gives one file two versions";
			return false;
		}
	}
	if (edits == NULL || edits->type != JSON_ARRAY) {
		*why = "its edits are not understood";
		return false;
	}
	if (*total + edits->n > LSP_MAX_EDITS) {
		*why = "it makes too many changes";
		return false;
	}
	f->edits = xrealloc (f->edits, (f->nedits + edits->n + 1) * sizeof (LspRangeEdit));
	for (size_t i = 0; i < edits->n; i++) {
		const Json *e = edits->items[i];
		const char *text = json_string (json_get (e, "newText"));
		LspRangeEdit *re = &f->edits[f->nedits];
		const Json *range = json_get (e, "range");
		if (text == NULL || !range_pos (range, "start", &re->line, &re->col) ||
		    !range_pos (range, "end", &re->end_line, &re->end_col)) {
			*why = "its edits are not understood";
			return false;
		}
		if (json_get (e, "insertTextFormat") != NULL || json_get (e, "snippet") != NULL) {
			*why = "it uses snippet edits";
			return false;
		}
		re->text = xstrdup (text);
		f->nedits++;
		(*total)++;
	}
	return true;
}

static void
rename_answer (Worker *w, Req *r, const Json *result)
{
	LspEvent *ev = lsp_event_new (EV_RENAME, w->srv);
	ev->doc = r->doc;
	ev->token = r->token;
	ev->edits = r->edits;
	ev->offset = r->offset;
	const char *why = NULL;
	size_t total = 0;
	const Json *dc = json_get (result, "documentChanges"), *ch = json_get (result, "changes");
	if (dc != NULL && dc->type == JSON_ARRAY) {
		for (size_t i = 0; i < dc->n && why == NULL; i++) {
			const Json *e = dc->items[i];
			if (json_get (e, "kind") != NULL) {
				why = "it would create, rename or delete files";
				break;
			}
			const Json *td = json_get (e, "textDocument");
			long version = -1;
			if (!json_long (json_get (td, "version"), &version))
				version = -1;
			add_file_edits (ev, json_string (json_get (td, "uri")), version, json_get (e, "edits"), &total, &why);
		}
	} else if (ch != NULL && ch->type == JSON_OBJECT) {
		for (size_t i = 0; i < ch->n && why == NULL; i++)
			add_file_edits (ev, ch->keys[i], -1, ch->items[i], &total, &why);
	} else if (result != NULL && result->type != JSON_NULL)
		why = "its answer is not understood";
	if (why != NULL) {
		lsp_event_free (ev);
		char *msg = xasprintf ("Rename refused: %s", why);
		post_error (w, JOB_RENAME, r->doc, r->token, msg);
		free (msg);
		return;
	}
	lsp_post_event (ev);
}

static void
initialized (Worker *w, const Json *result)
{
	const Json *caps = json_get (result, "capabilities");
	const Json *sync = json_get (caps, "textDocumentSync");
	long k = 1;
	if (sync != NULL && sync->type == JSON_OBJECT) {
		if (!json_long (json_get (sync, "change"), &k))
			k = 0;
	} else if (!json_long (sync, &k))
		k = 1;
	w->sync = k == 2 ? 2 : k == 1 ? 1 : 0;
	const Json *cp = json_get (caps, "completionProvider");
	w->can_complete = cp != NULL && cp->type == JSON_OBJECT;
	const Json *v;
	w->can_define = (v = json_get (caps, "definitionProvider")) != NULL && (json_true (v) || v->type == JSON_OBJECT);
	w->can_refer = (v = json_get (caps, "referencesProvider")) != NULL && (json_true (v) || v->type == JSON_OBJECT);
	w->can_rename = (v = json_get (caps, "renameProvider")) != NULL && (json_true (v) || v->type == JSON_OBJECT);

	StrBuf trig;
	sb_init (&trig);
	const Json *tc = json_get (cp, "triggerCharacters");
	for (size_t i = 0; tc != NULL && tc->type == JSON_ARRAY && i < tc->n; i++) {
		const char *t = json_string (tc->items[i]);
		if (t != NULL && strlen (t) == 1 && (unsigned char) t[0] > ' ' && (unsigned char) t[0] < 0x7f &&
		    strchr (trig.s, t[0]) == NULL)
			sb_addc (&trig, t[0]);
	}
	send_notification (w, "initialized", "{}");
	w->ready = true;
	if (w->sync != 0)
		for (WDoc *d = w->docs; d != NULL; d = d->next)
			send_open (w, d);
	LspEvent *ev = lsp_event_new (EV_READY, w->srv);
	ev->triggers = sb_take (&trig);
	lsp_post_event (ev);

	LspJob *jobs = w->deferred;
	w->deferred = NULL;
	w->deferred_tail = &w->deferred;
	while (jobs != NULL) {
		LspJob *next = jobs->next;
		do_job (w, jobs);
		jobs = next;
	}
}

static void
answer (Worker *w, long id, const Json *msg)
{
	const Json *result = json_get (msg, "result"), *error = json_get (msg, "error");
	if (id == w->init_id) {
		w->init_id = 0;
		if (error != NULL) {
			const char *m = json_string (json_get (error, "message"));
			char *why = xasprintf ("failed to start: %s", m != NULL ? m : "an error");
			give_up (w, why);
			free (why);
		} else
			initialized (w, result);
		return;
	}
	if (id == w->shutdown_id) {
		w->shutdown_deadline = 0;
		return;
	}
	Req *r = take_req (w, id);
	if (r == NULL)
		return;
	if (r->kind == JOB_COMPLETION && r->id == w->completion_id)
		w->completion_id = 0;
	long code = 0;
	if (error != NULL) {
		json_long (json_get (error, "code"), &code);
		const char *m = json_string (json_get (error, "message"));
		if (r->kind != JOB_COMPLETION && code != -32800) {
			char *msg2 = xasprintf ("%s: %s", w->srv->name, m != NULL ? m : "the request failed");
			post_error (w, r->kind, r->doc, r->token, msg2);
			free (msg2);
		}
	} else if (r->kind == JOB_COMPLETION)
		completion_answer (w, r, result);
	else if (r->kind == JOB_RENAME)
		rename_answer (w, r, result);
	else
		locations_answer (w, r, result);
	free (r);
}

/* Requests from the server: what it may ask for, answered so that it
   goes on. Edits it would make itself are refused. */
static void
server_request (Worker *w, const char *method, const Json *id, const Json *params)
{
	if (strcmp (method, "workspace/configuration") == 0) {
		const Json *items = json_get (params, "items");
		StrBuf b;
		sb_init (&b);
		sb_addc (&b, '[');
		for (size_t i = 0; items != NULL && items->type == JSON_ARRAY && i < items->n; i++)
			sb_add (&b, i > 0 ? ",null" : "null");
		sb_addc (&b, ']');
		send_reply (w, id, b.s, NULL);
		sb_free (&b);
	} else if (strcmp (method, "workspace/workspaceFolders") == 0) {
		if (w->srv->root == NULL) {
			send_reply (w, id, "null", NULL);
			return;
		}
		StrBuf b;
		sb_init (&b);
		char *uri = lsp_uri_from_path (w->srv->root);
		sb_add (&b, "[{\"uri\":");
		json_add_string (&b, uri, strlen (uri));
		sb_add (&b, ",\"name\":");
		json_add_string (&b, w->srv->root, strlen (w->srv->root));
		sb_add (&b, "}]");
		send_reply (w, id, b.s, NULL);
		sb_free (&b);
		free (uri);
	} else if (strcmp (method, "workspace/applyEdit") == 0)
		send_reply (w, id, "{\"applied\":false,\"failureReason\":\"XZile does not apply edits from the server\"}",
			    NULL);
	else if (strcmp (method, "client/registerCapability") == 0 ||
		 strcmp (method, "client/unregisterCapability") == 0 ||
		 strcmp (method, "window/workDoneProgress/create") == 0 ||
		 strcmp (method, "window/showMessageRequest") == 0 ||
		 strcmp (method, "window/showDocument") == 0)
		send_reply (w, id, "null", NULL);
	else
		send_reply (w, id, NULL, "{\"code\":-32601,\"message\":\"Method not found\"}");
}

static void
message (Worker *w, const char *s, size_t len)
{
	if (debug_enabled ("lsp"))
		debug_log ("lsp", "%s -> %.*s", w->srv->name, (int) MIN (len, 400), s);
	const char *err;
	Json *msg = json_parse (s, len, &err);
	if (msg == NULL || msg->type != JSON_OBJECT) {
		debug_log ("lsp", "%s: bad message: %s", w->srv->name, msg == NULL ? err : "not an object");
		json_free (msg);
		return;
	}
	const char *method = json_string (json_get (msg, "method"));
	const Json *id = json_get (msg, "id");
	long n;
	if (method != NULL && id != NULL)
		server_request (w, method, id, json_get (msg, "params"));
	else if (method == NULL && json_long (id, &n))
		answer (w, n, msg);
	json_free (msg);
}

/*--------------------------------------------------------------------------
 * Input.
 *--------------------------------------------------------------------------*/

/* The Content-Length of the header `h' (`len' bytes), or -1. */
static long
content_length (const char *h, size_t len)
{
	long n = -1;
	for (size_t i = 0; i < len;) {
		size_t e = i;
		while (e < len && h[e] != '\r' && h[e] != '\n')
			e++;
		if (e - i > 15 && strncasecmp (h + i, "Content-Length:", 15) == 0) {
			size_t k = i + 15;
			while (k < e && (h[k] == ' ' || h[k] == '\t'))
				k++;
			long v = 0;
			bool digits = false;
			while (k < e && h[k] >= '0' && h[k] <= '9' && v < (1L << 40)) {
				v = v * 10 + (h[k++] - '0');
				digits = true;
			}
			if (digits)
				n = v;
		}
		while (e < len && (h[e] == '\r' || h[e] == '\n'))
			e++;
		i = e;
	}
	return n;
}

static void
frame (Worker *w)
{
	while (!w->done) {
		char *p = w->inbuf + w->in_off;
		size_t avail = w->in_len - w->in_off;
		if (w->skip > 0) {
			size_t n = MIN (w->skip, avail);
			w->skip -= n;
			w->in_off += n;
			if (w->skip > 0)
				break;
			continue;
		}
		if (w->need < 0) {
			const char *end = xmemmem (p, avail, "\r\n\r\n", 4);
			if (end == NULL) {
				if (avail > MAX_HEADER)
					give_up (w, "sent a message that is not understood");
				break;
			}
			size_t hlen = (size_t) (end - p);
			long n = content_length (p, hlen);
			if (n < 0) {
				give_up (w, "sent a message that is not understood");
				break;
			}
			w->in_off += hlen + 4;
			if ((unsigned long) n > LSP_MAX_MESSAGE) {
				debug_log ("lsp", "%s: skipping a message of %ld bytes", w->srv->name, n);
				w->skip = (size_t) n;
				continue;
			}
			w->need = n;
			continue;
		}
		if (avail < (size_t) w->need)
			break;
		w->in_off += (size_t) w->need;
		size_t n = (size_t) w->need;
		w->need = -1;
		message (w, p, n);
	}
	if (w->in_off == w->in_len)
		w->in_off = w->in_len = 0;
	else if (w->in_off > 0 && (w->in_off > (1u << 20) || w->in_len == w->in_cap)) {
		memmove (w->inbuf, w->inbuf + w->in_off, w->in_len - w->in_off);
		w->in_len -= w->in_off;
		w->in_off = 0;
	}
}

static void
read_output (Worker *w)
{
	size_t total = 0;
	while (w->out >= 0 && total < READ_BUDGET && !w->done) {
		/* Room for the message being read, in one piece. */
		size_t want = READ_CHUNK;
		if (w->need > 0 && w->skip == 0)
			want = MAX (want, (size_t) w->need - MIN ((size_t) w->need, w->in_len - w->in_off));
		if (w->in_cap - w->in_len < want) {
			w->in_cap = MAX (w->in_cap * 2, w->in_len + want);
			w->inbuf = xrealloc (w->inbuf, w->in_cap);
		}
		ssize_t n = read (w->out, w->inbuf + w->in_len, MIN (w->in_cap - w->in_len, (size_t) READ_BUDGET));
		if (n > 0) {
			w->in_len += (size_t) n;
			total += (size_t) n;
			frame (w);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			break;
		close_fd (&w->out);
		w->done = true;
	}
}

static void
read_error (Worker *w)
{
	char buf[4096];
	for (;;) {
		ssize_t n = read (w->err, buf, sizeof buf);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0 || errno != EAGAIN)
				close_fd (&w->err);
			return;
		}
		if (debug_enabled ("lsp")) {
			int show = 0;
			while (show < (int) MIN (n, 200) && buf[show] != '\n')
				show++;
			debug_log ("lsp", "%s stderr: %.*s%s", w->srv->name, show, buf, show < n ? "..." : "");
		}
		size_t k = (size_t) n;
		if (k >= STDERR_TAIL) {
			memcpy (w->tail, buf + k - STDERR_TAIL, STDERR_TAIL);
			w->tail_len = STDERR_TAIL;
		} else {
			if (w->tail_len + k > STDERR_TAIL) {
				size_t drop = w->tail_len + k - STDERR_TAIL;
				memmove (w->tail, w->tail + drop, w->tail_len - drop);
				w->tail_len -= drop;
			}
			memcpy (w->tail + w->tail_len, buf, k);
			w->tail_len += k;
		}
	}
}

/* The last line the server wrote on its standard error. */
static char *
last_error_line (Worker *w)
{
	size_t end = w->tail_len;
	while (end > 0 && (w->tail[end - 1] == '\n' || w->tail[end - 1] == '\r' || w->tail[end - 1] == ' '))
		end--;
	size_t start = end;
	while (start > 0 && w->tail[start - 1] != '\n' && w->tail[start - 1] != '\r')
		start--;
	if (end == start)
		return NULL;
	char *s = xstrndup (w->tail + start, MIN (end - start, 200));
	for (char *p = s; *p != '\0'; p++)
		if ((unsigned char) *p < ' ')
			*p = ' ';
	return s;
}

/*--------------------------------------------------------------------------
 * The server process.
 *--------------------------------------------------------------------------*/

static bool
make_pipe (int fds[2])
{
	if (pipe (fds) != 0) {
		fds[0] = fds[1] = -1;
		return false;
	}
	fcntl (fds[0], F_SETFD, FD_CLOEXEC);
	fcntl (fds[1], F_SETFD, FD_CLOEXEC);
	return true;
}

static bool
spawn (Worker *w, char **why)
{
	int in[2] = { -1, -1 }, out[2] = { -1, -1 }, err[2] = { -1, -1 };
	if (!make_pipe (in) || !make_pipe (out) || !make_pipe (err)) {
		*why = xasprintf ("cannot make pipes: %s", strerror (errno));
		for (int i = 0; i < 2; i++) {
			close_fd (&in[i]);
			close_fd (&out[i]);
			close_fd (&err[i]);
		}
		return false;
	}
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init (&fa);
	posix_spawn_file_actions_adddup2 (&fa, in[0], 0);
	posix_spawn_file_actions_adddup2 (&fa, out[1], 1);
	posix_spawn_file_actions_adddup2 (&fa, err[1], 2);
	posix_spawnattr_t attr;
	posix_spawnattr_init (&attr);
	sigset_t mask, def;
	sigemptyset (&mask);
	sigemptyset (&def);
	int sigs[] = { SIGPIPE, SIGINT, SIGQUIT, SIGTSTP, SIGCHLD, SIGWINCH, SIGHUP, SIGTERM };
	for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		sigaddset (&def, sigs[i]);
	posix_spawnattr_setsigmask (&attr, &mask);
	posix_spawnattr_setsigdefault (&attr, &def);
	short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_SETSID
	/* Off the editor's terminal, and in a process group of its own, to
	   end with what it starts. */
	flags |= POSIX_SPAWN_SETSID;
#else
	flags |= POSIX_SPAWN_SETPGROUP;
	posix_spawnattr_setpgroup (&attr, 0);
#endif
	posix_spawnattr_setflags (&attr, flags);

	size_t nargs = 0;
	while (w->srv->args != NULL && w->srv->args[nargs] != NULL)
		nargs++;
	const char **argv = xmalloc ((nargs + 2) * sizeof (char *));
	argv[0] = w->srv->exe;
	for (size_t i = 0; i < nargs; i++)
		argv[i + 1] = w->srv->args[i];
	argv[nargs + 1] = NULL;
	pid_t pid;
	int rc = posix_spawn (&pid, w->srv->exe, &fa, &attr, (char *const *) argv, environ);
	free (argv);
	posix_spawn_file_actions_destroy (&fa);
	posix_spawnattr_destroy (&attr);
	close_fd (&in[0]);
	close_fd (&out[1]);
	close_fd (&err[1]);
	if (rc != 0) {
		*why = xasprintf ("cannot run %s: %s", w->srv->exe, strerror (rc));
		close_fd (&in[1]);
		close_fd (&out[0]);
		close_fd (&err[0]);
		return false;
	}
	w->in = in[1];
	w->out = out[0];
	w->err = err[0];
	set_nonblock_cloexec (w->in);
	set_nonblock_cloexec (w->out);
	set_nonblock_cloexec (w->err);
	w->pid = pid;
	pthread_mutex_lock (&w->srv->lock);
	w->srv->pid = pid;
	pthread_mutex_unlock (&w->srv->lock);
	debug_log ("lsp", "started %s (pid %ld) for %s", w->srv->exe, (long) pid,
		   w->srv->root != NULL ? w->srv->root : "single files");
	return true;
}

static void
send_initialize (Worker *w)
{
	StrBuf p;
	sb_init (&p);
	sb_addf (&p, "{\"processId\":%ld,\"clientInfo\":{\"name\":\"" PACKAGE_NAME "\",\"version\":\"" VERSION "\"},",
		 (long) getpid ());
	if (w->srv->root != NULL) {
		char *uri = lsp_uri_from_path (w->srv->root);
		sb_add (&p, "\"rootUri\":");
		json_add_string (&p, uri, strlen (uri));
		sb_add (&p, ",\"rootPath\":");
		json_add_string (&p, w->srv->root, strlen (w->srv->root));
		sb_add (&p, ",\"workspaceFolders\":[{\"uri\":");
		json_add_string (&p, uri, strlen (uri));
		sb_add (&p, ",\"name\":");
		char *base = path_basename (w->srv->root);
		json_add_string (&p, base, strlen (base));
		free (base);
		sb_add (&p, "}],");
		free (uri);
	} else
		sb_add (&p, "\"rootUri\":null,\"rootPath\":null,\"workspaceFolders\":null,");
	sb_add (&p, "\"capabilities\":{"
		"\"general\":{\"positionEncodings\":[\"utf-16\"]},"
		"\"workspace\":{\"applyEdit\":false,\"configuration\":true,\"workspaceFolders\":true,"
		"\"workspaceEdit\":{\"documentChanges\":true,\"resourceOperations\":[],\"failureHandling\":\"abort\"}},"
		"\"textDocument\":{"
		"\"synchronization\":{\"didSave\":true,\"willSave\":false,\"willSaveWaitUntil\":false},"
		"\"completion\":{\"contextSupport\":true,\"completionItem\":{\"snippetSupport\":false,"
		"\"insertReplaceSupport\":true,\"labelDetailsSupport\":true,\"deprecatedSupport\":false,"
		"\"commitCharactersSupport\":false,\"documentationFormat\":[\"plaintext\"]},"
		"\"completionItemKind\":{\"valueSet\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25]},"
		"\"completionList\":{\"itemDefaults\":[\"editRange\",\"insertTextFormat\"]}},"
		"\"definition\":{\"linkSupport\":true},"
		"\"references\":{},"
		"\"rename\":{\"prepareSupport\":false}},"
		"\"window\":{\"workDoneProgress\":false}}}");
	w->init_id = send_request (w, "initialize", p.s);
	w->init_deadline = monotonic_ms () + INIT_TIMEOUT_MS;
	sb_free (&p);
}

static void
start_shutdown (Worker *w)
{
	if (w->stopping)
		return;
	w->stopping = true;
	if (w->ready && w->in >= 0) {
		w->shutdown_id = send_request (w, "shutdown", "null");
		w->shutdown_deadline = monotonic_ms () + SHUTDOWN_MS;
	} else
		w->done = true;
}

static void
check_timers (Worker *w, int64_t now)
{
	if (w->init_id != 0 && now >= w->init_deadline) {
		give_up (w, "did not start in 30 seconds");
		return;
	}
	if (w->stopping && w->shutdown_deadline <= now) {
		send_notification (w, "exit", "null");
		w->done = true;
		return;
	}
	for (WDoc *d = w->docs; d != NULL && !backed_up (w); d = d->next)
		if (d->full_pending && now >= d->full_at)
			send_full_text (w, d);
	send_completion (w, now);
	for (Req **rp = &w->reqs; *rp != NULL;) {
		Req *r = *rp;
		if (now < r->deadline) {
			rp = &r->next;
			continue;
		}
		*rp = r->next;
		send_cancel (w, r->id);
		if (r->kind == JOB_COMPLETION) {
			if (r->id == w->completion_id)
				w->completion_id = 0;
		} else {
			char *msg = xasprintf ("%s did not answer in %ld seconds", w->srv->name,
					       (w->srv->timeout_ms + 999) / 1000);
			post_error (w, r->kind, r->doc, r->token, msg);
			free (msg);
		}
		free (r);
	}
}

static int
poll_timeout (Worker *w, int64_t now)
{
	int64_t next = INT64_MAX;
	if (w->init_id != 0)
		next = MIN (next, w->init_deadline);
	if (w->stopping)
		next = MIN (next, w->shutdown_deadline);
	if (w->ready && w->completion != NULL && pending_output (w) == 0)
		next = MIN (next, w->completion_at);
	/* While backed up, writing is waited for instead. */
	for (WDoc *d = w->docs; d != NULL && !backed_up (w); d = d->next)
		if (d->full_pending)
			next = MIN (next, d->full_at);
	for (Req *r = w->reqs; r != NULL; r = r->next)
		next = MIN (next, r->deadline);
	if (next == INT64_MAX)
		return -1;
	return next <= now ? 0 : (int) MIN (next - now, 60000);
}

static void
signal_server (Worker *w, int sig)
{
	if (kill (-w->pid, sig) != 0)
		kill (w->pid, sig);
}

/* End what the server started and left behind, in its process group,
   which keeps its number while it has any process (so that no other
   group can have it). */
static void
end_group (pid_t pgid)
{
	if (kill (-pgid, SIGTERM) != 0)
		return;
	int64_t end = monotonic_ms () + GROUP_WAIT_MS;
	while (kill (-pgid, 0) == 0) {
		if (monotonic_ms () >= end) {
			kill (-pgid, SIGKILL);
			return;
		}
		poll (NULL, 0, 10);
	}
}

/* Wait up to `ms' for the server to exit. */
static bool
reap (Worker *w, int ms, int *status)
{
	int64_t end = monotonic_ms () + ms;
	for (;;) {
		pid_t r = waitpid (w->pid, status, WNOHANG);
		if (r == w->pid || (r < 0 && errno == ECHILD))
			return true;
		if (monotonic_ms () >= end)
			return false;
		/* Its output is still drained, so that it is not stuck writing. */
		struct pollfd fds[2];
		nfds_t n = 0;
		if (w->out >= 0)
			fds[n++] = (struct pollfd) { w->out, POLLIN, 0 };
		if (w->err >= 0)
			fds[n++] = (struct pollfd) { w->err, POLLIN, 0 };
		poll (fds, n, 10);
		char buf[4096];
		if (w->out >= 0 && read (w->out, buf, sizeof buf) == 0)
			close_fd (&w->out);
		if (w->err >= 0)
			read_error (w);
	}
}

static char *
describe_exit (Worker *w, int status, bool exited)
{
	char *how = !exited ? xstrdup ("did not exit, and was killed")
		: WIFEXITED (status) ? xasprintf ("exited with code %d", WEXITSTATUS (status))
		: WIFSIGNALED (status) ? xasprintf ("was killed by signal %d", WTERMSIG (status))
		: xstrdup ("exited");
	char *line = last_error_line (w);
	char *msg = line != NULL ? xasprintf ("%s: %s", how, line) : xstrdup (how);
	free (how);
	free (line);
	return msg;
}

static void *
run (void *arg)
{
	LspServer *srv = arg;
	Worker *w = xzalloc (sizeof (Worker));
	w->srv = srv;
	w->in = w->out = w->err = -1;
	w->need = -1;
	w->deferred_tail = &w->deferred;
	sb_init (&w->outq);
	char *why = NULL;
	if (spawn (w, &why)) {
		send_initialize (w);
		while (!w->done) {
			int64_t now = monotonic_ms ();
			check_timers (w, now);
			if (w->done)
				break;
			struct pollfd fds[4];
			int which[4];
			nfds_t n = 0;
			fds[n] = (struct pollfd) { srv->wake[0], POLLIN, 0 };
			which[n++] = 0;
			if (w->out >= 0) {
				fds[n] = (struct pollfd) { w->out, POLLIN, 0 };
				which[n++] = 1;
			}
			if (w->err >= 0) {
				fds[n] = (struct pollfd) { w->err, POLLIN, 0 };
				which[n++] = 2;
			}
			if (w->in >= 0 && pending_output (w) > 0) {
				fds[n] = (struct pollfd) { w->in, POLLOUT, 0 };
				which[n++] = 3;
			}
			if (poll (fds, n, poll_timeout (w, now)) < 0) {
				if (errno == EINTR)
					continue;
				give_up (w, "cannot be waited for");
				break;
			}
			for (nfds_t i = 0; i < n && !w->done; i++) {
				if (!(fds[i].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR | POLLNVAL)))
					continue;
				switch (which[i]) {
				case 0: take_jobs (w); break;
				case 1: read_output (w); break;
				case 2: read_error (w); break;
				case 3:
					if (fds[i].revents & (POLLERR | POLLNVAL))
						close_fd (&w->in);
					else
						flush_output (w);
					break;
				}
			}
		}
		flush_output (w);
		close_fd (&w->in);
		int status = 0;
		bool exited = reap (w, w->failure == NULL ? EXIT_WAIT_MS : 0, &status);
		if (!exited) {
			signal_server (w, SIGTERM);
			exited = reap (w, 300, &status);
		}
		if (!exited) {
			signal_server (w, SIGKILL);
			while (waitpid (w->pid, &status, 0) < 0 && errno == EINTR)
				;
		}
		end_group (w->pid);
		pthread_mutex_lock (&srv->lock);
		srv->pid = 0;
		pthread_mutex_unlock (&srv->lock);
		if (w->failure != NULL)
			why = xstrdup (w->failure);
		else if (!w->stopping)
			why = describe_exit (w, status, exited);
		debug_log ("lsp", "%s (pid %ld) ended%s%s", srv->exe, (long) w->pid, why != NULL ? ": " : "",
			   why != NULL ? why : "");
	}
	close_fd (&w->out);
	close_fd (&w->err);

	while (w->docs != NULL) {
		WDoc *d = w->docs;
		w->docs = d->next;
		free_doc (d);
	}
	while (w->reqs != NULL) {
		Req *r = w->reqs;
		w->reqs = r->next;
		free (r);
	}
	while (w->deferred != NULL) {
		LspJob *j = w->deferred;
		w->deferred = j->next;
		lsp_job_free (j);
	}
	lsp_job_free (w->completion);
	sb_free (&w->outq);
	free (w->inbuf);
	free (w->failure);
	free (w);

	/* The last the main thread hears of this thread, which it then
	   joins; the jobs not taken it frees. */
	LspEvent *ev = lsp_event_new (EV_EXITED, srv);
	ev->message = why;
	lsp_post_event (ev);
	return NULL;
}

bool
lsp_server_start (LspServer *srv)
{
	if (!make_pipe (srv->wake))
		return false;
	set_nonblock_cloexec (srv->wake[0]);
	set_nonblock_cloexec (srv->wake[1]);
	pthread_mutex_init (&srv->lock, NULL);
	srv->jobs = NULL;
	srv->jobs_tail = &srv->jobs;
	if (!start_thread (&srv->thread, run, srv, false)) {
		pthread_mutex_destroy (&srv->lock);
		close (srv->wake[0]);
		close (srv->wake[1]);
		return false;
	}
	return true;
}

static size_t
job_bytes (const LspJob *j)
{
	size_t n = sizeof (LspJob) + j->len;
	for (size_t i = 0; i < j->nchanges; i++)
		n += sizeof (LspChange) + j->changes[i].len;
	return n;
}

static void
swap_text (LspJob *a, LspJob *b)
{
	LspJob t = *a;
	a->text = b->text;
	a->len = b->len;
	a->full = b->full;
	a->changes = b->changes;
	a->nchanges = b->nchanges;
	a->version = b->version;
	a->edits = b->edits;
	b->text = t.text;
	b->len = t.len;
	b->full = t.full;
	b->changes = t.changes;
	b->nchanges = t.nchanges;
	b->version = t.version;
	b->edits = t.edits;
}

bool
lsp_server_post (LspServer *srv, LspJob *job, LspJobRef *last)
{
	job->next = NULL;
	size_t bytes = job_bytes (job);
	bool always = job->kind == JOB_SHUTDOWN || job->kind == JOB_CLOSE || job->kind == JOB_CANCEL;
	bool merged = false, taken = true;
	pthread_mutex_lock (&srv->lock);
	if (job->kind == JOB_CHANGE && job->full && last != NULL && last->job != NULL &&
	    last->batch == srv->batch) {
		/* What is waiting is replaced, if the text replacing it
		   fits: the old text is freed with `job', after the lock. */
		LspJob *q = last->job;
		size_t rest = srv->queued - job_bytes (q);
		if (rest + bytes > LSP_MAX_QUEUED)
			taken = false;
		else {
			swap_text (q, job);
			srv->queued = rest + bytes;
			merged = true;
		}
	} else if (!always && (srv->njobs >= LSP_MAX_JOBS || srv->queued + bytes > LSP_MAX_QUEUED))
		taken = false;
	else {
		*srv->jobs_tail = job;
		srv->jobs_tail = &job->next;
		srv->queued += bytes;
		srv->njobs++;
		if (last != NULL)
			*last = (LspJobRef) { job->kind == JOB_CHANGE ? job : NULL, srv->batch };
	}
	pthread_mutex_unlock (&srv->lock);
	if (merged || !taken) {
		lsp_job_free (job);
		return taken;
	}
	/* Full, it is already awake. */
	if (write (srv->wake[1], "", 1) < 0) { /* Ignore error. */ }
	return true;
}

bool
lsp_server_behind (LspServer *srv)
{
	pthread_mutex_lock (&srv->lock);
	bool behind = srv->queued > LSP_MAX_PENDING;
	pthread_mutex_unlock (&srv->lock);
	return behind;
}

LspJob *
lsp_server_take (LspServer *srv)
{
	pthread_mutex_lock (&srv->lock);
	LspJob *jobs = srv->jobs;
	srv->jobs = NULL;
	srv->jobs_tail = &srv->jobs;
	srv->queued = srv->njobs = 0;
	srv->batch++;
	pthread_mutex_unlock (&srv->lock);
	return jobs;
}

pid_t
lsp_server_pid (LspServer *srv)
{
	pthread_mutex_lock (&srv->lock);
	pid_t pid = srv->pid;
	pthread_mutex_unlock (&srv->lock);
	return pid;
}

/*--------------------------------------------------------------------------
 * Finding servers and roots.
 *--------------------------------------------------------------------------*/

typedef struct Discovery Discovery;
struct Discovery {
	Discovery *next;
	unsigned doc;
	char *path, *program, *path_env;
};

static pthread_mutex_t discover_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t discover_cond = PTHREAD_COND_INITIALIZER;
static Discovery *discoveries;
static bool discover_started;

static char *
find_program (const char *program, const char *path_env)
{
	char *dirs = xstrdup (path_env != NULL ? path_env : "/usr/local/bin:/usr/bin:/bin");
	char *found = NULL;
	for (char *dir = dirs, *end; found == NULL && dir != NULL; dir = end) {
		end = strchr (dir, ':');
		if (end != NULL)
			*end++ = '\0';
		char *path = path_join (*dir != '\0' ? dir : ".", program);
		if (file_is_regular (path) && access (path, X_OK) == 0 && path[0] == '/')
			found = path;
		else
			free (path);
	}
	free (dirs);
	return found;
}

/* `path' with links resolved; for a file not made yet, its directory. */
static char *
real_path (const char *path)
{
	char *real = realpath (path, NULL);
	if (real != NULL)
		return real;
	char *dir = path_dirname (path), *base = path_basename (path);
	char *rdir = realpath (dir, NULL);
	char *r = rdir != NULL ? path_join (rdir, base) : xstrdup (path);
	free (dir);
	free (base);
	free (rdir);
	return r;
}

/* The closest directory above `path' with a .git, which a work tree
   has as a directory and a linked work tree or submodule as a file. */
static char *
find_root (const char *path)
{
	char *dir = path_dirname (path);
	for (;;) {
		char *git = path_join (dir, ".git");
		struct stat st;
		bool found = stat (git, &st) == 0 && (S_ISDIR (st.st_mode) || S_ISREG (st.st_mode));
		free (git);
		if (found)
			return dir;
		if (strcmp (dir, "/") == 0 || dir[0] != '/') {
			free (dir);
			return NULL;
		}
		char *up = path_dirname (dir);
		free (dir);
		dir = up;
	}
}

static void *
discover_thread (void *arg)
{
	(void) arg;
	for (;;) {
		pthread_mutex_lock (&discover_lock);
		while (discoveries == NULL)
			pthread_cond_wait (&discover_cond, &discover_lock);
		Discovery *d = discoveries;
		discoveries = d->next;
		pthread_mutex_unlock (&discover_lock);

		LspEvent *ev = lsp_event_new (EV_DISCOVERED, NULL);
		ev->doc = d->doc;
		ev->exe = find_program (d->program, d->path_env);
		ev->real = real_path (d->path);
		ev->root = find_root (ev->real);
		debug_log ("lsp", "%s: server %s, root %s", d->path, ev->exe != NULL ? ev->exe : "(none)",
			   ev->root != NULL ? ev->root : "(none)");
		lsp_post_event (ev);
		free (d->path);
		free (d->program);
		free (d->path_env);
		free (d);
	}
	return NULL;
}

void
lsp_discover (unsigned doc, const char *path, const char *program, const char *path_env)
{
	Discovery *d = xzalloc (sizeof (Discovery));
	d->doc = doc;
	d->path = xstrdup (path);
	d->program = xstrdup (program);
	d->path_env = xstrdup_or_null (path_env);
	pthread_mutex_lock (&discover_lock);
	if (!discover_started) {
		pthread_t t;
		discover_started = start_thread (&t, discover_thread, NULL, true);
	}
	bool queued = discover_started;
	if (queued) {
		Discovery **dp = &discoveries;
		while (*dp != NULL)
			dp = &(*dp)->next;
		*dp = d;
		pthread_cond_signal (&discover_cond);
	}
	pthread_mutex_unlock (&discover_lock);
	if (!queued) {
		/* No thread: no server, as if none was found. */
		LspEvent *ev = lsp_event_new (EV_DISCOVERED, NULL);
		ev->doc = doc;
		lsp_post_event (ev);
		free (d->path);
		free (d->program);
		free (d->path_env);
		free (d);
	}
}
