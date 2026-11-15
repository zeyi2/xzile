/* Tests of the terminal emulator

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

#include <locale.h>

static int failures;

#define CHECK(cond, ...)						\
	do {								\
		if (!(cond)) {						\
			fprintf (stderr, "%s:%d: ", __FILE__, __LINE__); \
			fprintf (stderr, __VA_ARGS__);			\
			fputc ('\n', stderr);				\
			failures++;					\
		}							\
	} while (0)

/* What the terminal replied to the program. */
static char replied[256];

static void
on_reply (const char *s, size_t len, void *data)
{
	(void) data;
	size_t n = strlen (replied);
	if (n + len < sizeof replied) {
		memcpy (replied + n, s, len);
		replied[n + len] = '\0';
	}
}

static void
feed (VTerm *t, const char *s)
{
	vterm_write (t, s, strlen (s));
}

static void
check_cursor (VTerm *t, int want_y, int want_x, const char *when)
{
	int y, x;
	vterm_cursor (t, &y, &x);
	CHECK (y == want_y && x == want_x, "%s: the cursor is at %d,%d, not %d,%d", when, y, x, want_y, want_x);
}

/* While a synchronized update (mode 2026) runs, the cursor shown stays
   where it was when the update began. */
static void
test_synchronized_output (void)
{
	VTerm *t = vterm_new (24, 80, on_reply, NULL, NULL);
	feed (t, "\033[3;4H\033[?2026h\033[20;30H");
	check_cursor (t, 2, 3, "within the update");
	feed (t, "\033[?25l\033[?2026h\033[10;10H");
	check_cursor (t, 2, 3, "after a second start and a move");
	CHECK (vterm_cursor_visible (t), "the cursor hidden within the update was hidden at once");
	feed (t, "\033[?2026l");
	check_cursor (t, 9, 9, "once the update ended");
	CHECK (!vterm_cursor_visible (t), "the cursor hidden within the update is shown");

	/* The program can ask whether the mode is on. */
	replied[0] = '\0';
	feed (t, "\033[?2026$p\033[?2026h\033[?2026$p");
	CHECK (strcmp (replied, "\033[?2026;2$y\033[?2026;1$y") == 0, "DECRQM replied %s", replied + 1);

	/* Resizing or a full reset ends the update. */
	feed (t, "\033[5;5H");
	vterm_resize (t, 3, 3);
	check_cursor (t, 2, 2, "after resizing within an update");
	feed (t, "\033[?2026h\033[1;1H\033c\033[2;2H");
	check_cursor (t, 1, 1, "after a full reset within an update");

	/* So does the end of the program. */
	feed (t, "\033[?2026h\033[3;3H");
	vterm_end_sync (t);
	check_cursor (t, 2, 2, "after vterm_end_sync");
	vterm_free (t);
}

int
main (void)
{
	setlocale (LC_ALL, "C.UTF-8");
	test_synchronized_output ();
	if (failures > 0) {
		fprintf (stderr, "%d terminal emulator test(s) failed\n", failures);
		return 1;
	}
	printf ("terminal emulator tests passed\n");
	return 0;
}
