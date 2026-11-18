/* Amp mode: what its files share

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

/* For the files of modes/ only: the editor sees the hooks in xzile.h.

   amp.c       the *Amp Tasks* listing, and the terminals running Amp
   amp_dial.c  the detents of the mode dial, orb sizes, and the command
               that starts a thread in an orb
   amp_new.c   amp-new-thread: the dial, and starting the thread */

#ifndef MODES_AMP_H
#define MODES_AMP_H

#include "../src/xzile.h"
#include "../src/lsp.h"

/*--------------------------------------------------------------------------
 * amp_dial.c
 *--------------------------------------------------------------------------*/

/* A detent of the mode dial. */
typedef struct {
	char *label;		/* Shown under it. */
	char *mode;		/* What amp --mode is given. */
	char *about;		/* A line saying what it is, or NULL. */
} AmpDetent;

typedef struct {
	AmpDetent *v;
	size_t n;
} AmpDial;

/* Read the detents of `spec', as amp-mode-dial gives them: separated by
   semicolons or newlines, lowest first, each LABEL=MODE, MODE alone, or
   LABEL=MODE=ABOUT, with the spaces around each part left out. False,
   with why in `*error', if there is none, or a mode is empty or starts
   with `-'. */
bool amp_dial_parse (const char *spec, AmpDial *dial, char **error);
void amp_dial_free (AmpDial *dial);
/* What the detent is: its ABOUT, or what its mode says. */
char *amp_detent_about (const AmpDetent *d);

/* The centres of the detents of `dial', in columns from 0, spread over
   `width' columns with their labels centred under them and inside. */
void amp_dial_centres (const AmpDial *dial, int width, int *xs);
/* The detent of those centred at `xs' nearest column `x'. */
size_t amp_dial_nearest (const int *xs, size_t n, int x);

/* Move `*v' towards `target' as if for `dt' ms, slowing as it nears,
   having gone most of the way after about `tau' ms; whether it has
   still to arrive. */
bool amp_ease (double *v, double target, double dt, double tau);

/* The sizes of Amp's orbs, smallest first, as amp --orb-size names
   them after "a1.". */
#define AMP_ORB_SIZES 6
extern const char *const amp_orb_sizes[AMP_ORB_SIZES];
/* The index of the size `name', with or without "a1.", in any case;
   -1 if it is not one. */
int amp_orb_size (const char *name);

/* The ID of the thread whose URL Amp printed last in `s'; NULL if it
   printed none. */
char *amp_thread_in_output (const char *s, size_t len);

/* The arguments after the program of the command starting a thread
   on `message' in an orb of size `size' for `project'
   (namespace/name, or NULL for no project), in `mode', and leaving it
   unarchived; Amp prints its URL and exits as the agent starts. */
void amp_orb_args (StrVec *args, const char *mode, const char *project, int size, const char *message);

/* A visual row of the wrapped message in amp-new-thread. */
typedef struct {
	size_t start;		/* First byte of the row. */
	size_t end;		/* Byte after the last character on the row. */
	size_t next;		/* First byte of the next row. */
} AmpMsgLine;

/* Wrap `len' bytes of `s' into rows at most `width' columns wide,
   breaking at spaces where possible. Returns the number of rows (at
   least 1) in `*out' (to free), and the row and display column of byte
   offset `pos' in `*cursor_line' and `*cursor_col'. */
size_t amp_wrap_message (const char *s, size_t len, size_t pos, int width,
			 AmpMsgLine **out, size_t *cursor_line, int *cursor_col);
/* Byte offset in `s' (`len' bytes) at display column `target_col' on
   row `line' of `lines' (`nlines' rows). */
size_t amp_line_offset (const char *s, size_t len, const AmpMsgLine *lines, size_t nlines,
			size_t line, int target_col);
/* Match `query' against project `text' and `note' (description/path).
   Sets bits in `*bits' for the characters of `text' matched, and
   stores a ranking score in `*score'. */
bool amp_fuzzy_match (const char *text, const char *note, const char *query,
		      uint64_t *bits, int *score);

/*--------------------------------------------------------------------------
 * amp.c
 *--------------------------------------------------------------------------*/

/* The program amp-program names, or NULL; saying why if `say'. */
char *amp_find (bool say);
/* The first line said in `s', the likeliest to say why a program
   failed, or NULL. */
char *amp_first_line (const char *s, size_t len);
/* What a program's exit status says, as "exited with code 1". */
char *amp_describe_exit (int status);
/* The JSON value in `len' bytes of output, which may have lines from
   the program's standard error before or after it. */
Json *amp_parse_output (const char *s, size_t len, char open, char close);
/* Show the thread `id' in its Amp TUI in another window, as RET in the
   listing does. */
bool amp_open_thread (const char *id, const char *title, bool select);
/* Run Amp with `args' (after the program) in a new terminal called
   `name', in `dir', in the window a thread would be shown in; select
   it. */
bool amp_start_terminal (const char *const *args, const char *name, const char *dir);
/* A directory here that threads of the project `name' were started
   in, as the listing knows them; or NULL. */
char *amp_project_dir (const char *name);
/* When the latest thread of the project `name' was updated, as the
   listing knows it; or 0. */
int64_t amp_project_recent (const char *name);
/* List the threads again, if they are listed, to show a new one. */
void amp_tasks_relist (void);

/*--------------------------------------------------------------------------
 * amp_new.c
 *--------------------------------------------------------------------------*/

void amp_new_init (void);

#endif
