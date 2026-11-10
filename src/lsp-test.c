/* Tests for the JSON, positions and URIs of the LSP client.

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
#include "lsp.h"

#include <fcntl.h>
#include <unistd.h>

static int failures;

#define CHECK(cond) check ((cond), #cond, __LINE__)

static void
check (bool ok, const char *what, int line)
{
	if (!ok) {
		printf ("lsp-test.c:%d: test failed: %s\n", line, what);
		failures++;
	}
}

static bool
same (const char *a, const char *b)
{
	return a != NULL && b != NULL && strcmp (a, b) == 0;
}

static Json *
parse (const char *s)
{
	return json_parse (s, strlen (s), NULL);
}

static void
test_json (void)
{
	Json *j = parse (" {\"a\": [1, -2.5e1, true, null], \"s\": \"q\\\"\\\\\\n\\u00e9\\ud83d\\ude00\", \"o\": {}} ");
	CHECK (j != NULL && j->type == JSON_OBJECT && j->n == 3);
	const Json *a = json_get (j, "a");
	long n;
	CHECK (a != NULL && a->type == JSON_ARRAY && a->n == 4);
	if (j == NULL || a == NULL || a->n != 4) {
		json_free (j);
		return;
	}
	CHECK (json_long (a->items[0], &n) && n == 1);
	CHECK (a->items[1]->num == -25 && json_long (a->items[1], &n) && n == -25);
	CHECK (json_true (a->items[2]) && a->items[3]->type == JSON_NULL);
	CHECK (same (json_string (json_get (j, "s")), "q\"\\\n\xc3\xa9\xf0\x9f\x98\x80"));
	CHECK (json_get (j, "missing") == NULL && json_get (a, "a") == NULL);
	json_free (j);

	j = parse ("1e3");
	CHECK (j != NULL && j->num == 1000);
	json_free (j);
	j = parse ("3.5");
	CHECK (j != NULL && !json_long (j, &n));
	json_free (j);
	j = parse ("\"\\ud800x\"");		/* A lone surrogate. */
	CHECK (j != NULL && same (j->str, "\xef\xbf\xbdx"));
	json_free (j);

	const char *bad[] = { "", "{", "[1,]", "{\"a\" 1}", "tru", "1 2", "\"\\x\"", "\"abc", "-", "{1:2}" };
	for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		const char *err = NULL;
		j = json_parse (bad[i], strlen (bad[i]), &err);
		CHECK (j == NULL && err != NULL);
	}
	char deep[600];
	memset (deep, '[', 300);
	memset (deep + 300, ']', 300);
	CHECK (json_parse (deep, 600, NULL) == NULL);
	memset (deep, '[', 100);
	memset (deep + 100, ']', 100);
	j = json_parse (deep, 200, NULL);
	CHECK (j != NULL);
	json_free (j);

	/* Strings are escaped; bytes that are not UTF-8 become U+FFFD. */
	StrBuf sb;
	sb_init (&sb);
	json_add_string (&sb, "a\"\\\n\t\x01\xc3\xa9\xff" "b", 10);
	CHECK (same (sb.s, "\"a\\\"\\\\\\n\\t\\u0001\xc3\xa9\\ufffdb\""));
	j = json_parse (sb.s, sb.len, NULL);
	CHECK (j != NULL && same (j->str, "a\"\\\n\t\x01\xc3\xa9\xef\xbf\xbd" "b"));
	json_free (j);
	sb_free (&sb);
}

static void
test_positions (void)
{
	/* Lines end at CRLF, CR and LF; é is one UTF-16 unit, U+1F600 two. */
	const char *s = "a\r\nb\xc3\xa9\xf0\x9f\x98\x80" "c\rd\ne";
	size_t len = strlen (s);
	LspLineCache c = { 0, 0 };
	long line, col;
	size_t off;

	lsp_offset_to_pos (s, len, 10, &c, &line, &col);	/* "c" */
	CHECK (line == 1 && col == 4);
	lsp_offset_to_pos (s, len, 1, &c, &line, &col);		/* The CR of CRLF. */
	CHECK (line == 0 && col == 1);
	lsp_offset_to_pos (s, len, 12, &c, &line, &col);	/* "d" */
	CHECK (line == 2 && col == 0);
	lsp_offset_to_pos (s, len, len, &c, &line, &col);
	CHECK (line == 3 && col == 1);

	CHECK (lsp_pos_to_offset (s, len, 1, 2, &c, &off) && off == 6);
	CHECK (!lsp_pos_to_offset (s, len, 1, 3, &c, &off));	/* Inside U+1F600. */
	CHECK (lsp_pos_to_offset (s, len, 1, 4, &c, &off) && off == 10);
	CHECK (lsp_pos_to_offset (s, len, 1, 99, &c, &off) && off == 11);	/* The end of the line. */
	CHECK (lsp_pos_to_offset (s, len, 0, 5, &c, &off) && off == 1);
	CHECK (lsp_pos_to_offset (s, len, 3, 1, &c, &off) && off == len);
	CHECK (!lsp_pos_to_offset (s, len, 9, 0, &c, &off));
	CHECK (!lsp_pos_to_offset (s, len, -1, 0, &c, &off));
	CHECK (lsp_utf16_len (s, len) == 12);
	CHECK (lsp_utf16_len ("\xff\xc3", 2) == 2);

	/* Every character boundary goes there and back, in any order, with
	   one cache. */
	static const char text[] = "x\xc3\xa9y\r\n\r\n\xf0\x9f\x98\x80z\rw\n\nend";
	size_t tl = sizeof text - 1;
	size_t order[] = { 0, 20, 3, 17, 1, 9, 5, 6, 7, 11, 15, 16, 13, 4, 18, 19, 14, 8, 2, 12, 10 };
	c = (LspLineCache) { 0, 0 };
	for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
		size_t o = order[k];
		if (o > tl || (o < tl && ((unsigned char) text[o] & 0xC0) == 0x80))
			continue;
		if (o > 0 && text[o - 1] == '\r' && text[o] == '\n')
			continue;	/* Inside a CRLF. */
		lsp_offset_to_pos (text, tl, o, &c, &line, &col);
		LspLineCache fresh = { 0, 0 };
		size_t back, back2;
		CHECK (lsp_pos_to_offset (text, tl, line, col, &c, &back) && back == o);
		CHECK (lsp_pos_to_offset (text, tl, line, col, &fresh, &back2) && back2 == o);
	}

	/* After an edit, a cache past it is moved back before it. */
	char buf[64];
	strcpy (buf, "1\n2\n3\n4\n");
	c = (LspLineCache) { 0, 0 };
	CHECK (lsp_line_start (buf, strlen (buf), 3, &c, &off) && off == 6 && c.line == 3);
	lsp_line_cache_edit (buf, &c, 3);
	CHECK (c.off < 3);
	memmove (buf + 3, buf + 5, strlen (buf + 5) + 1);	/* Remove "\n3". */
	CHECK (lsp_line_start (buf, strlen (buf), 2, &c, &off) && off == 4);
}

static void
test_uris (void)
{
	char *u = lsp_uri_from_path ("/tmp/a b/\xc3\xbc#%.c");
	CHECK (same (u, "file:///tmp/a%20b/%C3%BC%23%25.c"));
	char *p = lsp_uri_to_path (u);
	CHECK (same (p, "/tmp/a b/\xc3\xbc#%.c"));
	free (u);
	free (p);
	p = lsp_uri_to_path ("file://localhost/x%2fy");
	CHECK (same (p, "/x/y"));
	free (p);
	p = lsp_uri_to_path ("FILE:/z");
	CHECK (same (p, "/z"));
	free (p);
	CHECK (lsp_uri_to_path ("file://host/x") == NULL);
	CHECK (lsp_uri_to_path ("http://localhost/x") == NULL);
	CHECK (lsp_uri_to_path ("file:///a%00b") == NULL);
	CHECK (lsp_uri_to_path ("file:///a%zz") == NULL);
	CHECK (lsp_uri_to_path ("file://") == NULL);
	p = lsp_uri_to_path ("file:///a?q#f");
	CHECK (same (p, "/a"));
	free (p);
}

static void
test_snippets (void)
{
	static const char *const cases[][2] = {
		{ "foo(${1:x}, $2)$0", "foo(x, )" },
		{ "a\\$1 \\} \\\\", "a$1 } \\" },
		{ "${1|one,two|}", "one" },
		{ "${1:a${2:b}c}", "abc" },
		{ "$TM_FILENAME x", " x" },
		{ "cost $", "cost $" },
		{ "plain", "plain" },
	};
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		char *t = lsp_snippet_text (cases[i][0]);
		if (!same (t, cases[i][1]))
			printf ("snippet %s gave %s\n", cases[i][0], t);
		CHECK (same (t, cases[i][1]));
		free (t);
	}
}

/* What lsp_worker.c has from the rest of the editor. */

bool
debug_enabled (const char *category)
{
	(void) category;
	return false;
}

void
debug_log (const char *category, const char *fmt, ...)
{
	(void) category;
	(void) fmt;
}

LspEvent *
lsp_event_new (enum LspEventKind kind, LspServer *srv)
{
	LspEvent *ev = xzalloc (sizeof (LspEvent));
	ev->kind = kind;
	ev->srv = srv;
	return ev;
}

void
lsp_event_free (LspEvent *ev)
{
	free (ev);
}

void
lsp_post_event (LspEvent *ev)
{
	free (ev);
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
job (enum LspJobKind kind, unsigned doc)
{
	LspJob *j = xzalloc (sizeof (LspJob));
	j->kind = kind;
	j->doc = doc;
	return j;
}

static char *
filler (size_t len)
{
	char *s = xmalloc (len + 1);
	memset (s, 'x', len);
	s[len] = '\0';
	return s;
}

/* A change to `doc' of `len' bytes: all the text if `full'. */
static LspJob *
change (unsigned doc, size_t len, bool full, long version)
{
	LspJob *j = job (JOB_CHANGE, doc);
	j->version = version;
	if (full) {
		j->full = true;
		j->text = filler (len);
		j->len = len;
	} else {
		j->changes = xzalloc (sizeof (LspChange));
		j->nchanges = 1;
		j->changes[0] = (LspChange) { 0, 0, len, filler (len) };
	}
	return j;
}

static void
free_jobs (LspJob *j)
{
	while (j != NULL) {
		LspJob *next = j->next;
		lsp_job_free (j);
		j = next;
	}
}

/* The jobs a server's thread has not taken stay bounded, however many
   are posted while it takes none. */
static void
test_queue (void)
{
	LspServer srv;
	memset (&srv, 0, sizeof srv);
	pthread_mutex_init (&srv.lock, NULL);
	srv.jobs_tail = &srv.jobs;
	CHECK (pipe (srv.wake) == 0);
	fcntl (srv.wake[1], F_SETFL, O_NONBLOCK);

	/* All the text takes the place of the change waiting, with
	   requests posted between; 200 MB are posted, 2 MB kept. */
	LspJobRef a = { NULL, 0 }, b = { NULL, 0 };
	CHECK (lsp_server_post (&srv, change (1, 10, false, 1), &a));
	CHECK (lsp_server_post (&srv, change (2, 10, false, 1), &b));
	for (long v = 2; v <= 100; v++) {
		CHECK (lsp_server_post (&srv, change (1, 2u << 20, true, v), &a));
		CHECK (lsp_server_post (&srv, job (JOB_COMPLETION, 1), NULL));
		CHECK (lsp_server_post (&srv, change (2, 10, true, v), &b));
	}
	CHECK (srv.njobs == 2 + 99 && srv.queued < (3u << 20));
	CHECK (lsp_server_behind (&srv));
	CHECK (srv.jobs->doc == 1 && srv.jobs->full && srv.jobs->version == 100 && srv.jobs->len == 2u << 20);
	CHECK (srv.jobs->next->doc == 2 && srv.jobs->next->full && srv.jobs->next->version == 100);

	/* Not past another job about the document, nor into what the
	   thread took. */
	CHECK (lsp_server_post (&srv, job (JOB_SAVE, 1), &a));
	CHECK (lsp_server_post (&srv, change (1, 10, true, 101), &a));
	CHECK (srv.njobs == 103);
	LspJob *taken = lsp_server_take (&srv);
	CHECK (srv.njobs == 0 && srv.queued == 0 && !lsp_server_behind (&srv));
	CHECK (lsp_server_post (&srv, change (1, 10, true, 102), &a));
	CHECK (srv.njobs == 1);
	size_t n = 0;
	long last = 0;
	for (LspJob *j = taken; j != NULL; j = j->next, n++)
		if (j->doc == 1 && j->kind == JOB_CHANGE)
			last = j->version;
	CHECK (n == 103 && last == 101);
	free_jobs (taken);
	free_jobs (lsp_server_take (&srv));

	/* Changes that cannot replace one another are refused past the
	   limit, and the job freed; shutting down still works. */
	size_t posted = 0;
	while (posted < 1000 && lsp_server_post (&srv, change (1, 1u << 20, false, 1), &a))
		posted++;
	CHECK (posted > 0 && posted < 1000 && srv.queued <= LSP_MAX_QUEUED);
	CHECK (lsp_server_post (&srv, job (JOB_CANCEL, 1), NULL));
	CHECK (lsp_server_post (&srv, job (JOB_CLOSE, 1), &a));
	CHECK (lsp_server_post (&srv, job (JOB_SHUTDOWN, 0), NULL));
	CHECK (srv.njobs == posted + 3);
	free_jobs (lsp_server_take (&srv));

	/* Nor may a larger text replacing one waiting go past it: the
	   job is refused, and what waits is kept. */
	CHECK (lsp_server_post (&srv, change (1, 10, true, 1), &a));
	posted = 0;
	while (posted < 1000 && lsp_server_post (&srv, change (2, 1u << 20, false, 1), &b))
		posted++;
	size_t queued = srv.queued;
	CHECK (posted > 0 && posted < 1000 && queued + (2u << 20) > LSP_MAX_QUEUED);
	CHECK (!lsp_server_post (&srv, change (1, 2u << 20, true, 2), &a));
	CHECK (srv.queued == queued && srv.jobs->version == 1 && srv.jobs->len == 10);
	CHECK (lsp_server_post (&srv, change (1, 20, true, 3), &a));
	CHECK (srv.queued == queued + 10 && srv.jobs->version == 3 && srv.queued <= LSP_MAX_QUEUED);
	free_jobs (lsp_server_take (&srv));
	posted = 0;
	while (posted < 2 * LSP_MAX_JOBS && lsp_server_post (&srv, job (JOB_COMPLETION, 1), NULL))
		posted++;
	CHECK (posted == LSP_MAX_JOBS);
	free_jobs (lsp_server_take (&srv));

	close (srv.wake[0]);
	close (srv.wake[1]);
	pthread_mutex_destroy (&srv.lock);
}

int
main (void)
{
	test_json ();
	test_positions ();
	test_uris ();
	test_snippets ();
	test_queue ();
	if (failures > 0)
		return EXIT_FAILURE;
	printf ("lsp test successful.\n");
	return EXIT_SUCCESS;
}
