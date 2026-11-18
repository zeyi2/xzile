/* Tests for the mode dial of amp-new-thread (amp_dial.c).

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

#include "amp.h"

#define CHECK(cond) check ((cond), #cond, __LINE__)

/* The default of amp-mode-dial. */
#define DEFAULT_DIAL "agy=agy; droid=droid; Fable 5.1=anthropic/claude-fable-5-1; Fable 5.2=anthropic/claude-fable-5-2"

static void
check (bool ok, const char *what, int line)
{
	if (!ok) {
		printf ("amp test failed at line %d: %s\n", line, what);
		exit (EXIT_FAILURE);
	}
}

static bool
detent_is (const AmpDial *d, size_t i, const char *label, const char *mode, const char *about)
{
	const AmpDetent *e = &d->v[i];
	return i < d->n && strcmp (e->label, label) == 0 && strcmp (e->mode, mode) == 0 &&
		(about == NULL ? e->about == NULL : e->about != NULL && strcmp (e->about, about) == 0);
}

static void
test_parse (void)
{
	AmpDial d;
	char *error;
	CHECK (amp_dial_parse (DEFAULT_DIAL, &d, &error) && error == NULL);
	CHECK (d.n == 4);
	CHECK (detent_is (&d, 0, "agy", "agy", NULL));
	CHECK (detent_is (&d, 1, "droid", "droid", NULL));
	CHECK (detent_is (&d, 2, "Fable 5.1", "anthropic/claude-fable-5-1", NULL));
	CHECK (detent_is (&d, 3, "Fable 5.2", "anthropic/claude-fable-5-2", NULL));
	char *about = amp_detent_about (&d.v[2]);
	CHECK (strcmp (about, "The model claude-fable-5-1, from anthropic") == 0);
	free (about);
	about = amp_detent_about (&d.v[0]);
	CHECK (strcmp (about, "An agent mode: its model, system prompt and tools") == 0);
	free (about);
	amp_dial_free (&d);
	CHECK (d.n == 0 && d.v == NULL);

	/* Newlines, a mode alone, an about, and empty entries and labels. */
	CHECK (amp_dial_parse ("\n  smart \n;; Fast = rush = Quick and cheap ;\n=deep=\n", &d, &error));
	CHECK (d.n == 3);
	CHECK (detent_is (&d, 0, "smart", "smart", NULL));
	CHECK (detent_is (&d, 1, "Fast", "rush", "Quick and cheap"));
	CHECK (detent_is (&d, 2, "deep", "deep", NULL));
	about = amp_detent_about (&d.v[1]);
	CHECK (strcmp (about, "Quick and cheap") == 0);
	free (about);
	amp_dial_free (&d);

	/* An about may itself have `='. */
	CHECK (amp_dial_parse ("x=y=a=b", &d, &error) && d.n == 1 && detent_is (&d, 0, "x", "y", "a=b"));
	amp_dial_free (&d);

	CHECK (!amp_dial_parse ("", &d, &error) && strcmp (error, "it has no detents") == 0 && d.n == 0);
	free (error);
	CHECK (!amp_dial_parse (NULL, &d, &error) && error != NULL);
	free (error);
	CHECK (!amp_dial_parse (" ; \n ", &d, &error) && error != NULL);
	free (error);
	CHECK (!amp_dial_parse ("agy; Bad=", &d, &error) && strstr (error, "detent 2") != NULL &&
	       strstr (error, "no mode") != NULL && d.n == 0 && d.v == NULL);
	free (error);
	/* A mode is never taken for an option. */
	CHECK (!amp_dial_parse ("x=--dangerously-allow-all", &d, &error) && strstr (error, "starts with -") != NULL);
	free (error);
}

static void
test_centres (void)
{
	AmpDial d;
	char *error;
	int xs[4];
	CHECK (amp_dial_parse (DEFAULT_DIAL, &d, &error));
	amp_dial_centres (&d, 68, xs);
	CHECK (xs[0] == 1 && xs[1] == 22 && xs[2] == 42 && xs[3] == 63);
	/* The labels are inside, centred under their detents. */
	CHECK (xs[0] - (3 - 1) / 2 >= 0);
	CHECK (xs[3] - (9 - 1) / 2 + 9 <= 68);
	for (int k = 1; k < 4; k++)
		CHECK (xs[k] > xs[k - 1]);

	/* Clicks go to the nearest detent; a tie to the lower. */
	CHECK (amp_dial_nearest (xs, 4, -5) == 0);
	CHECK (amp_dial_nearest (xs, 4, 11) == 0);
	CHECK (amp_dial_nearest (xs, 4, 12) == 1);
	CHECK (amp_dial_nearest (xs, 4, 32) == 1);
	CHECK (amp_dial_nearest (xs, 4, 33) == 2);
	CHECK (amp_dial_nearest (xs, 4, 1000) == 3);

	/* Too narrow: still in order, never past the left. */
	amp_dial_centres (&d, 6, xs);
	for (int k = 0; k < 4; k++)
		CHECK (xs[k] >= 0 && (k == 0 || xs[k] >= xs[k - 1]));
	amp_dial_free (&d);

	CHECK (amp_dial_parse ("one", &d, &error));
	amp_dial_centres (&d, 40, xs);
	CHECK (xs[0] == 20 && amp_dial_nearest (xs, 1, 0) == 0);
	amp_dial_free (&d);

	/* Wide characters count twice. */
	CHECK (amp_dial_parse ("快=a; b", &d, &error));
	amp_dial_centres (&d, 10, xs);
	CHECK (xs[0] == 0 && xs[1] == 9);
	amp_dial_free (&d);
}

static void
test_ease (void)
{
	double v = 0;
	int frames = 0;
	double was = v;
	while (amp_ease (&v, 3, 16, 70)) {
		CHECK (v > was && v < 3);
		was = v;
		CHECK (++frames < 200);
	}
	CHECK (v == 3);
	/* Most of the way after about tau. */
	v = 0;
	amp_ease (&v, 1, 70, 70);
	CHECK (v >= 0.45 && v < 1);
	/* Downwards too, and no time is no move. */
	v = 1;
	amp_ease (&v, 0, 0, 70);
	CHECK (v == 1);
	CHECK (amp_ease (&v, 0, 16, 70) && v < 1);
	v = 0.5;
	CHECK (!amp_ease (&v, 0.5, 16, 70));
	v = 0;
	CHECK (!amp_ease (&v, 1, 16, 0) && v == 1);
}

static void
test_orb (void)
{
	CHECK (amp_orb_size ("tiny") == 0);
	CHECK (amp_orb_size ("a1.medium") == 2);
	CHECK (amp_orb_size ("A1.XXLarge") == 4);
	CHECK (amp_orb_size ("3xlarge") == 5);
	CHECK (amp_orb_size ("huge") == -1);
	CHECK (amp_orb_size ("a1.") == -1);
	CHECK (amp_orb_size (NULL) == -1);

	StrVec args = { NULL, 0, 0 };
	amp_orb_args (&args, "anthropic/claude-fable-5-2", "zeyi2/xzile", 3, "-v is broken");
	static const char *const want[] = { "--execute=-v is broken", "--orb-execute", "--project", "zeyi2/xzile",
					    "--orb-size", "a1.large", "--mode", "anthropic/claude-fable-5-2",
					    "--no-archive-after-execute" };
	CHECK (args.n == sizeof want / sizeof want[0]);
	for (size_t i = 0; i < args.n; i++)
		CHECK (strcmp (args.v[i], want[i]) == 0);
	sv_clear (&args);

	amp_orb_args (&args, "agy", NULL, 2, "hello");
	static const char *const want_none[] = { "--execute=hello", "--orb-execute",
						 "--orb-size", "a1.medium", "--mode", "agy",
						 "--no-archive-after-execute" };
	CHECK (args.n == sizeof want_none / sizeof want_none[0]);
	for (size_t i = 0; i < args.n; i++)
		CHECK (strcmp (args.v[i], want_none[i]) == 0);
	sv_clear (&args);
	free (args.v);
}

static void
test_thread_id (void)
{
	const char *out = "Starting...\nThread: https://ampcode.com/threads/T-019b2c3d-aaaa-4bbb-8ccc-0123456789ab\n";
	char *id = amp_thread_in_output (out, strlen (out));
	CHECK (id != NULL && strcmp (id, "T-019b2c3d-aaaa-4bbb-8ccc-0123456789ab") == 0);
	free (id);
	/* The last printed, and the URL's end at punctuation. */
	out = "see https://ampcode.com/threads/T-old (old), now https://ampcode.com/threads/T-new.";
	id = amp_thread_in_output (out, strlen (out));
	CHECK (id != NULL && strcmp (id, "T-new") == 0);
	free (id);
	out = "error: https://ampcode.com/threads/T-\nno thread";
	CHECK (amp_thread_in_output (out, strlen (out)) == NULL);
	CHECK (amp_thread_in_output ("", 0) == NULL);
	/* Only the bytes given are read. */
	out = "https://ampcode.com/threads/T-abcdef";
	id = amp_thread_in_output (out, strlen (out) - 3);
	CHECK (id != NULL && strcmp (id, "T-abc") == 0);
	free (id);
}

static void
test_wrap_message (void)
{
	AmpMsgLine *lines = NULL;
	size_t cline = 99;
	int ccol = 99;

	/* Empty message: one empty line, cursor at (0, 0). */
	size_t n = amp_wrap_message ("", 0, 0, 20, &lines, &cline, &ccol);
	CHECK (n == 1 && cline == 0 && ccol == 0 && lines[0].start == 0 && lines[0].end == 0);
	free (lines);

	/* Soft word wrap at spaces, plus hard newlines and trailing newline. */
	const char *msg = "hello world again\nsecond line\n";
	size_t len = strlen (msg);
	n = amp_wrap_message (msg, len, 6, 11, &lines, &cline, &ccol);
	CHECK (n == 4);
	/* Line 0: "hello " (0..6), Line 1: "world again" (6..17), Line 2: "second line" (18..29), Line 3: "" (30..30). */
	CHECK (lines[0].start == 0 && lines[0].end == 6 && lines[0].next == 6);
	CHECK (lines[1].start == 6 && lines[1].end == 17 && lines[1].next == 18);
	CHECK (lines[2].start == 18 && lines[2].end == 29 && lines[2].next == 30);
	CHECK (lines[3].start == 30 && lines[3].end == 30 && lines[3].next == 30);
	/* Offset 6 ('w' of "world") is at the start of soft-wrapped line 1. */
	CHECK (cline == 1 && ccol == 0);
	/* Clicking/moving to line 0 col 10 clamps before the soft-wrap boundary. */
	CHECK (amp_line_offset (msg, len, lines, n, 0, 10) == 5);
	CHECK (amp_line_offset (msg, len, lines, n, 1, 5) == 11);
	CHECK (amp_line_offset (msg, len, lines, n, 2, 100) == 29);
	free (lines);

	/* Cursor at trailing newline sits on the final empty row. */
	n = amp_wrap_message (msg, len, len, 11, &lines, &cline, &ccol);
	CHECK (cline == 3 && ccol == 0);
	free (lines);
}

static void
test_fuzzy_match (void)
{
	uint64_t bits = 0;
	int score1 = 0, score2 = 0;
	CHECK (amp_fuzzy_match ("zeyi2/alpha", "The alpha project", "", &bits, &score1) && bits == 0);
	CHECK (amp_fuzzy_match ("zeyi2/alpha", "The alpha project", "alp", &bits, &score1));
	/* Matches 'a','l','p' right after "zeyi2/" (indices 6, 7, 8). */
	CHECK (bits == (((uint64_t) 1 << 6) | ((uint64_t) 1 << 7) | ((uint64_t) 1 << 8)));
	CHECK (amp_fuzzy_match ("zeyi2/a_long_proj", NULL, "alp", NULL, &score2));
	CHECK (score1 > score2);
	/* Matches description when name does not match. */
	CHECK (amp_fuzzy_match ("zeyi2/alpha", "compiler backend", "backend", &bits, &score1) && bits == 0 && score1 > 0);
	CHECK (!amp_fuzzy_match ("zeyi2/alpha", "The alpha project", "xyz", &bits, &score1));
}

int
main (void)
{
	test_parse ();
	test_centres ();
	test_ease ();
	test_orb ();
	test_thread_id ();
	test_wrap_message ();
	test_fuzzy_match ();
	printf ("amp tests passed\n");
	return EXIT_SUCCESS;
}
