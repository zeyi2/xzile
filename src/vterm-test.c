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

/* Programs show pictures with the Kitty graphics protocol and iTerm2's
   OSC 1337; the picture tests send them to vterm.c and read back its
   replies, cells and cursor, with 8 by 16 pixel cells. */

#include "xzile.h"
#include "../modes/preview.h"

#include <locale.h>
#include <unistd.h>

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

/* The header of a 16 by 32 PNG, which is all that is read of it. */
static const unsigned char png[] = {
	0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R',
	0, 0, 0, 16, 0, 0, 0, 32, 8, 6, 0, 0, 0, 0x12, 0x34, 0x56, 0x78,
};

static StrBuf replies;
static bool allow_files;

static void
on_reply (const char *s, size_t len, void *data)
{
	(void) data;
	sb_addn (&replies, s, len);
}

static bool
on_file (const char *path, void *data)
{
	(void) path;
	(void) data;
	return allow_files;
}

static VTerm *
new_term (int rows, int cols)
{
	sb_free (&replies);
	VTerm *t = vterm_new (rows, cols, on_reply, NULL, on_file, NULL);
	vterm_set_cell_size (t, 8, 16);
	return t;
}

static void
put (VTerm *t, const char *s)
{
	vterm_write (t, s, strlen (s));
}

static const char *
reply_text (void)
{
	return replies.s != NULL ? replies.s : "";
}

static void
clear_replies (void)
{
	sb_free (&replies);
}

static char *
b64 (const void *data, size_t n)
{
	StrBuf sb;
	sb_init (&sb);
	sb_add_base64 (&sb, data, n);
	return sb_take (&sb);
}

static char *
png_b64 (void)
{
	return b64 (png, sizeof png);
}

/* Send a Kitty graphics command with `data' (NULL for none). */
static void
kitty (VTerm *t, const char *keys, const char *data)
{
	put (t, "\033_G");
	put (t, keys);
	if (data != NULL) {
		put (t, ";");
		put (t, data);
	}
	put (t, "\033\\");
}

static bool
image_at (const VTerm *t, int y, int x, VImageCell *ic)
{
	return vterm_image_cell (t, vterm_cell (t, y, x), ic);
}

static int
image_cells (const VTerm *t)
{
	int n = 0;
	for (int y = 0; y < vterm_rows (t); y++)
		for (int x = 0; x < vterm_cols (t); x++)
			n += (vterm_cell (t, y, x)->attr.flags & VATTR_IMAGE) != 0;
	return n;
}

/* Row `y' as text, as line mode shows it. */
static char *
row_string (const VTerm *t, int y)
{
	StrBuf sb;
	sb_init (&sb);
	for (int x = 0; x < vterm_cols (t); x++)
		sb_addc (&sb, (char) vterm_cell_char (t, vterm_cell (t, y, x)));
	return sb_take (&sb);
}

static void
check_cursor (const VTerm *t, int y, int x, const char *what)
{
	int cy, cx;
	vterm_cursor (t, &cy, &cx);
	CHECK (cy == y && cx == x, "%s: cursor at %d,%d, not %d,%d", what, cy, cx, y, x);
}

/* While a synchronized update (mode 2026) runs, the cursor shown stays
   where it was when the update began. */
static void
test_synchronized_output (void)
{
	VTerm *t = new_term (24, 80);
	put (t, "\033[3;4H\033[?2026h\033[20;30H");
	check_cursor (t, 2, 3, "within the update");
	put (t, "\033[?25l\033[?2026h\033[10;10H");
	check_cursor (t, 2, 3, "after a second start and a move");
	CHECK (vterm_cursor_visible (t), "the cursor hidden within the update was hidden at once");
	put (t, "\033[?2026l");
	check_cursor (t, 9, 9, "once the update ended");
	CHECK (!vterm_cursor_visible (t), "the cursor hidden within the update is shown");

	/* The program can ask whether the mode is on. */
	clear_replies ();
	put (t, "\033[?2026$p\033[?2026h\033[?2026$p");
	CHECK (strcmp (reply_text (), "\033[?2026;2$y\033[?2026;1$y") == 0, "DECRQM replied %s", reply_text () + 1);

	/* Resizing or a full reset ends the update. */
	put (t, "\033[5;5H");
	vterm_resize (t, 3, 3);
	check_cursor (t, 2, 2, "after resizing within an update");
	put (t, "\033[?2026h\033[1;1H\033c\033[2;2H");
	check_cursor (t, 1, 1, "after a full reset within an update");

	/* So does the end of the program. */
	put (t, "\033[?2026h\033[3;3H");
	vterm_end_sync (t);
	check_cursor (t, 2, 2, "after vterm_end_sync");
	vterm_free (t);
}
/* A picture sent in chunks, also a byte at a time, is put at the
   cursor, which goes after its last row; it is answered OK. */
static void
test_kitty_chunks (void)
{
	char *data = png_b64 ();
	size_t n = strlen (data);
	CHECK (n == 44, "base64 of the PNG is %zu long", n);
	for (int bytewise = 0; bytewise < 2; bytewise++) {
		VTerm *t = new_term (24, 80);
		StrBuf in;
		sb_init (&in);
		sb_addf (&in, "\033_Ga=T,f=100,i=7,m=1;%.16s\033\\", data);
		sb_addf (&in, "\033_Gm=1;%.16s\033\\", data + 16);
		sb_addf (&in, "\033_Gm=0;%s\033\\", data + 32);
		if (bytewise)
			for (size_t i = 0; i < in.len; i++)
				vterm_write (t, in.s + i, 1);
		else
			vterm_write (t, in.s, in.len);
		sb_free (&in);

		CHECK (strcmp (reply_text (), "\033_Gi=7;OK\033\\") == 0, "reply: %s", reply_text () + 1);
		VImageCell ic;
		CHECK (image_at (t, 0, 0, &ic) && ic.row == 0 && ic.col == 0, "no picture at 0,0");
		CHECK (ic.rows == 2 && ic.cols == 2, "picture of %d by %d cells", ic.rows, ic.cols);
		CHECK (ic.width == 16 && ic.height == 32 && ic.format == IMAGE_PNG && ic.raw == 0, "image info");
		CHECK (image_at (t, 1, 1, &ic) && ic.row == 1 && ic.col == 1, "no picture at 1,1");
		CHECK (image_cells (t) == 4, "%d picture cells", image_cells (t));
		check_cursor (t, 1, 2, "after a=T");
		size_t len;
		const unsigned char *bytes = vterm_image_data (ic.serial, &len);
		CHECK (bytes != NULL && len == sizeof png && memcmp (bytes, png, len) == 0, "image data");

		/* Text written afterwards goes after the picture. */
		put (t, "ok");
		CHECK (vterm_cell (t, 1, 2)->cp == 'o' && vterm_cell (t, 1, 3)->cp == 'k', "text after the picture");
		vterm_free (t);
	}
	free (data);
}

/* Queries are answered and show nothing; shared memory is refused, so
   that `kitten icat' sends the data itself. */
static void
test_kitty_query (void)
{
	VTerm *t = new_term (24, 80);
	put (t, "ab");
	kitty (t, "a=q,i=31,s=1,v=1,f=24,t=d", "AAAA");
	CHECK (strcmp (reply_text (), "\033_Gi=31;OK\033\\") == 0, "query reply: %s", reply_text () + 1);
	CHECK (image_cells (t) == 0, "a query showed a picture");
	check_cursor (t, 0, 2, "after a=q");

	clear_replies ();
	char *name = b64 ("/dev/shm/x", 10);
	kitty (t, "a=q,i=32,s=1,v=1,f=24,t=s", name);
	free (name);
	CHECK (str_has_prefix (reply_text (), "\033_Gi=32;E") && str_has_suffix (reply_text (), "\033\\"),
	       "shared memory reply: %s", reply_text () + 1);

	clear_replies ();
	kitty (t, "a=q,i=33,s=1,v=1,f=24,q=2", "AAAA");
	kitty (t, "a=q,s=1,v=1,f=24", "AAAA");
	CHECK (replies.len == 0, "quiet or anonymous query answered: %s", reply_text () + 1);

	/* Bad data. */
	kitty (t, "a=T,i=34,f=100", "AAAA");
	CHECK (strstr (reply_text (), "i=34;EBADPNG") != NULL, "bad PNG reply: %s", reply_text () + 1);
	clear_replies ();
	kitty (t, "a=T,i=35,f=24,s=2,v=1", "AAAA");
	CHECK (strstr (reply_text (), "i=35;ENODATA") != NULL, "short pixels reply: %s", reply_text () + 1);
	CHECK (image_cells (t) == 0, "bad data showed a picture");

	/* Placement IDs must be echoed in replies (required by viewers like tdf). */
	clear_replies ();
	char *png = png_b64 ();
	kitty (t, "a=t,i=36,f=100", png);
	free (png);
	CHECK (strcmp (reply_text (), "\033_Gi=36;OK\033\\") == 0, "upload reply: %s", reply_text () + 1);
	clear_replies ();
	kitty (t, "a=p,i=36,p=9,C=1", NULL);
	CHECK (strcmp (reply_text (), "\033_Gi=36,p=9;OK\033\\") == 0, "placement reply: %s", reply_text () + 1);
	vterm_free (t);
}

/* RGB pixels are kept as they were sent, to send on. */
static void
test_kitty_pixels (void)
{
	VTerm *t = new_term (24, 80);
	static const unsigned char rgb[6] = { 255, 0, 0, 0, 255, 0 };
	char *data = b64 (rgb, sizeof rgb);
	kitty (t, "a=T,f=24,s=2,v=1,c=3,r=1,q=2", data);
	free (data);
	VImageCell ic;
	CHECK (image_at (t, 0, 0, &ic) && ic.raw == 24 && ic.width == 2 && ic.height == 1 && ic.cols == 3 && ic.rows == 1,
	       "pixels: raw %d, %ldx%ld, %d by %d cells", ic.raw, ic.width, ic.height, ic.cols, ic.rows);
	char *row = row_string (t, 0);
	CHECK (strncmp (row, "[im", 3) == 0 && row[3] == ' ', "pixels as text: %s", row);
	free (row);
	vterm_free (t);
}

/* With C=1 the cursor stays; the cells below the screen are cut off. */
static void
test_kitty_no_move (void)
{
	VTerm *t = new_term (3, 10);
	put (t, "\033[3;4H");
	char *data = png_b64 ();
	kitty (t, "a=T,f=100,C=1,q=2", data);
	free (data);
	CHECK (replies.len == 0, "q=2 answered: %s", reply_text () + 1);
	check_cursor (t, 2, 3, "after C=1");
	VImageCell ic;
	CHECK (image_at (t, 2, 3, &ic) && image_at (t, 2, 4, &ic) && image_cells (t) == 2,
	       "%d picture cells", image_cells (t));
	CHECK (vterm_scrollback_len (t) == 0, "C=1 scrolled");

	/* Without, the screen scrolls to make room. */
	data = png_b64 ();
	put (t, "\033[3;1H");
	kitty (t, "a=T,f=100,q=2", data);
	free (data);
	CHECK (vterm_scrollback_len (t) == 1, "scrolled %zu lines", vterm_scrollback_len (t));
	CHECK (image_at (t, 1, 0, &ic) && ic.row == 0 && image_at (t, 2, 1, &ic) && ic.row == 1,
	       "picture not on the last two rows");
	check_cursor (t, 2, 2, "after scrolling");
	vterm_free (t);
}

/* Amp uploads virtual placements before drawing its text-based image
   grid. Uploading at the bottom must neither paint nor scroll the TUI. */
static void
test_kitty_placeholders (void)
{
	VTerm *t = new_term (6, 12);
	char *data = png_b64 ();
	put (t, "HEADER\033[6;10H");
	kitty (t, "a=T,U=1,f=100,i=33554474,c=3,r=2,q=2", data);
	check_cursor (t, 5, 9, "after virtual upload");
	CHECK (image_cells (t) == 0 && vterm_scrollback_len (t) == 0, "virtual upload painted or scrolled");
	CHECK (vterm_cell (t, 0, 0)->cp == 'H', "upload moved the header");
	/* Explicit row/column/high byte, then omitted coordinates. Feed one
	   byte at a time, including the four-byte placeholder character. */
	const char *grid = "\033[2;3H\033[38;5;42m"
		"\U0010eeee\u0305\u0305\u030e\U0010eeee\u0305\U0010eeee"
		"\033[3;3H\U0010eeee\u030d\u0305\u030e"
		"\U0010eeee\u030d\u030d\U0010eeee\033[0m!";
	for (const char *p = grid; *p; p++)
		vterm_write (t, p, 1);
	VImageCell ic;
	for (int y = 0; y < 2; y++)
		for (int x = 0; x < 3; x++)
			CHECK (image_at (t, y + 1, x + 2, &ic) && ic.row == y && ic.col == x &&
			       ic.rows == 2 && ic.cols == 3, "placeholder %d,%d", y, x);
	check_cursor (t, 2, 6, "after placeholder grid and text");
	CHECK (vterm_cell (t, 2, 5)->cp == '!', "text after the image shifted");
	kitty (t, "a=d,d=A", NULL);
	CHECK (image_at (t, 1, 2, &ic), "delete visible placements removed a virtual image");
	put (t, "\033[2;4HX");
	CHECK (!image_at (t, 1, 3, &ic) && image_at (t, 1, 4, &ic), "text overwrite damaged adjacent image cells");
	put (t, "\033[6;1H\n");
	CHECK (image_at (t, 0, 2, &ic) && ic.row == 0, "placeholder did not scroll with text");
	kitty (t, "a=d,d=I,i=33554474", NULL);
	CHECK (!image_at (t, 0, 2, &ic), "deleted virtual image still visible");
	CHECK (vterm_cell_char (t, vterm_cell (t, 0, 2)) == ' ', "missing image is not blank");

	/* Truecolor IDs and underline-colour placement selection. */
	kitty (t, "a=T,U=1,f=100,i=66051,p=7,c=2,r=1,q=2", data);
	kitty (t, "a=p,U=1,i=66051,p=8,c=4,r=2,q=2", NULL);
	put (t, "\033[5;11H\033[38;2;1;2;3;58;5;8m"
	     "\U0010eeee\u030d\u030e\U0010eeee\u030d\u0310");
	CHECK (image_at (t, 4, 11, &ic) && ic.row == 1 && ic.col == 3 && ic.cols == 4,
	       "right-margin diacritics or placement selection failed");
	put (t, "\033[4;1H\033[58;5;7m\U0010eeee\u0305\u0305");
	CHECK (image_at (t, 3, 0, &ic) && ic.cols == 2, "second virtual placement lost");
	kitty (t, "a=p,U=1,i=66051,p=7,c=3,r=1,q=2", NULL);
	CHECK (image_at (t, 3, 0, &ic) && ic.cols == 3, "replacement placement did not resize");
	/* Refreshing another image must not exhaust the placement slots and
	   evict the older image that is still on screen. */
	for (int i = 0; i < 300; i++)
		kitty (t, "a=T,U=1,f=100,i=43,c=1,r=1,q=2", data);
	CHECK (image_at (t, 3, 0, &ic), "repeated uploads evicted an unrelated image");
	put (t, "\033[4;2H\033[38;5;43;59m\U0010eeee");
	CHECK (image_at (t, 3, 1, &ic) && ic.row == 0 && ic.col == 0,
	       "different image inherited its neighbour's coordinates");
	put (t, "\033[4;3H\033[39m\U0010eeee");
	CHECK (!image_at (t, 3, 2, &ic), "default foreground selected an image");
	free (data);
	vterm_free (t);
}

/* Transmitted images are placed by id, and deleted by id. */
static void
test_kitty_place_delete (void)
{
	VTerm *t = new_term (24, 80);
	char *data = png_b64 ();
	kitty (t, "a=t,f=100,i=9,q=2", data);
	free (data);
	CHECK (image_cells (t) == 0, "a=t showed a picture");
	kitty (t, "a=p,i=9,c=4,r=1", NULL);
	CHECK (strcmp (reply_text (), "\033_Gi=9;OK\033\\") == 0, "a=p reply: %s", reply_text () + 1);
	CHECK (image_cells (t) == 4, "a=p: %d picture cells", image_cells (t));
	check_cursor (t, 0, 4, "after a=p");

	kitty (t, "a=d,d=i,i=9", NULL);
	CHECK (image_cells (t) == 0, "a=d,d=i left %d picture cells", image_cells (t));

	/* It can be placed again until deleted with d=I. */
	kitty (t, "a=p,i=9,q=2", NULL);
	CHECK (image_cells (t) == 4, "placed again: %d picture cells", image_cells (t));
	kitty (t, "a=d,d=I,i=9", NULL);
	CHECK (image_cells (t) == 0, "a=d,d=I left %d picture cells", image_cells (t));
	clear_replies ();
	kitty (t, "a=p,i=9", NULL);
	CHECK (strstr (reply_text (), "i=9;ENOENT") != NULL, "deleted image placed: %s", reply_text () + 1);

	/* d=a deletes all; an image number gets an id. */
	data = png_b64 ();
	kitty (t, "a=T,f=100,I=3,q=1", data);
	kitty (t, "a=T,f=100,i=10,q=2", data);
	free (data);
	CHECK (image_cells (t) == 8, "%d picture cells", image_cells (t));
	kitty (t, "a=d", NULL);
	CHECK (image_cells (t) == 0, "a=d left %d picture cells", image_cells (t));
	clear_replies ();
	kitty (t, "a=p,I=3", NULL);
	CHECK (strstr (reply_text (), ",I=3;OK") != NULL && str_has_prefix (reply_text (), "\033_Gi="),
	       "a=p by number: %s", reply_text () + 1);
	vterm_free (t);
}

/* iTerm2's inline images, sized in cells, pixels or automatically. */
static void
test_iterm (void)
{
	VTerm *t = new_term (24, 80);
	char *data = png_b64 ();
	StrBuf in;
	sb_init (&in);
	sb_addf (&in, "\033]1337;File=name=eC5wbmc=;size=%zu;width=30;height=1;preserveAspectRatio=0;inline=1:%s\a",
		 sizeof png, data);
	vterm_write (t, in.s, in.len);
	VImageCell ic;
	CHECK (image_at (t, 0, 29, &ic) && ic.cols == 30 && ic.rows == 1 && ic.col == 29, "OSC 1337 picture");
	check_cursor (t, 0, 30, "after OSC 1337");
	char *row = row_string (t, 0);
	CHECK (str_has_prefix (row, "[image 1: 16x32 PNG]          "), "as text: '%s'", row);
	free (row);
	CHECK (replies.len == 0, "OSC 1337 answered");

	/* Automatic size, ended by ST. */
	put (t, "\r\n");
	in.len = 0;
	sb_addf (&in, "\033]1337;File=inline=1:%s\033\\", data);
	vterm_write (t, in.s, in.len);
	CHECK (image_at (t, 1, 0, &ic) && ic.cols == 2 && ic.rows == 2, "auto size: %d by %d", ic.cols, ic.rows);
	check_cursor (t, 2, 2, "after the second");
	/* Pixels, and a box the image keeps its shape in. */
	put (t, "\r\n");
	in.len = 0;
	sb_addf (&in, "\033]1337;File=inline=1;width=32px;height=10:%s\a", data);
	vterm_write (t, in.s, in.len);
	CHECK (image_at (t, 3, 0, &ic) && ic.cols == 4 && ic.rows == 4, "fitted: %d by %d", ic.cols, ic.rows);

	/* Not inline: a download, which is not shown. */
	int before = image_cells (t);
	in.len = 0;
	sb_addf (&in, "\033]1337;File=inline=0:%s\a", data);
	vterm_write (t, in.s, in.len);
	CHECK (image_cells (t) == before, "a download was shown");
	sb_free (&in);
	free (data);
	vterm_free (t);
}

/* Pictures are erased like text, and scroll into the scrollback. */
static void
test_erase_scroll (void)
{
	VTerm *t = new_term (24, 80);
	char *data = png_b64 ();
	kitty (t, "a=T,f=100,q=2", data);
	CHECK (image_cells (t) == 4, "%d picture cells", image_cells (t));
	put (t, "\033[H\033[2J");
	CHECK (image_cells (t) == 0, "ED 2 left %d picture cells", image_cells (t));

	kitty (t, "a=T,f=100,q=2", data);
	put (t, "\033[1;1H\033[K");
	CHECK (image_cells (t) == 2, "EL left %d picture cells", image_cells (t));
	put (t, "\033[2;2H\033[X");
	CHECK (image_cells (t) == 1, "ECH left %d picture cells", image_cells (t));
	put (t, "\033[2;1Hx");
	CHECK (image_cells (t) == 0 && vterm_cell (t, 1, 0)->cp == 'x', "text did not replace the picture");

	vterm_free (t);
	t = new_term (3, 30);
	kitty (t, "a=T,f=100,c=25,r=2,q=2", data);
	put (t, "\r\n\r\n\r\n");
	size_t n = vterm_scrollback_len (t);
	CHECK (n == 2, "%zu lines in the scrollback", n);
	size_t len;
	const VCell *line = n > 0 ? vterm_scrollback_line (t, 0, &len) : NULL;
	CHECK (line != NULL && len == 25 && (line[0].attr.flags & VATTR_IMAGE), "scrollback line of %zu cells", len);
	if (line != NULL && len > 1)
		CHECK (vterm_cell_char (t, &line[0]) == '[' && vterm_cell_char (t, &line[1]) == 'i',
		       "scrolled picture as text");
	line = n > 1 ? vterm_scrollback_line (t, 1, &len) : NULL;
	CHECK (line != NULL && len == 25 && vterm_cell_char (t, &line[0]) == ' ', "second row as text");
	free (data);
	vterm_free (t);
}

/* Old pictures make way for new ones, however many are sent. */
static void
test_many (void)
{
	VTerm *t = new_term (24, 80);
	char *data = png_b64 ();
	for (int i = 0; i < 600; i++) {
		kitty (t, "a=T,f=100,c=1,r=1,q=2", data);
		put (t, "\r\n");
	}
	VImageCell ic;
	CHECK (image_at (t, 22, 0, &ic), "last picture missing");
	int shown = 0;
	for (size_t i = 0; i < vterm_scrollback_len (t); i++) {
		size_t len;
		const VCell *line = vterm_scrollback_line (t, i, &len);
		shown += len > 0 && vterm_image_cell (t, line, &ic);
	}
	CHECK (shown > 200 && shown < 256, "%d pictures kept in the scrollback", shown);
	free (data);
	vterm_free (t);
}

/* Files, if the terminal allows them; temporary ones are deleted. */
static void
test_files (void)
{
	char path[] = "/tmp/xzile-tty-graphics-protocol-XXXXXX";
	int fd = mkstemp (path);
	CHECK (fd >= 0 && write (fd, png, sizeof png) == (ssize_t) sizeof png, "cannot write %s", path);
	if (fd >= 0)
		close (fd);
	char *name = b64 (path, strlen (path));
	VTerm *t = new_term (24, 80);
	allow_files = false;
	kitty (t, "a=T,f=100,t=f,i=1", name);
	CHECK (strstr (reply_text (), "i=1;EPERM") != NULL, "file not refused: %s", reply_text () + 1);
	allow_files = true;
	clear_replies ();
	kitty (t, "a=T,f=100,t=f,i=2", name);
	CHECK (strcmp (reply_text (), "\033_Gi=2;OK\033\\") == 0 && image_cells (t) == 4, "file: %s", reply_text () + 1);
	CHECK (access (path, F_OK) == 0, "t=f deleted the file");
	kitty (t, "a=T,f=100,t=t,q=2", name);
	CHECK (image_cells (t) == 8 && access (path, F_OK) != 0, "t=t: %d cells, file kept", image_cells (t));
	unlink (path);
	free (name);
	vterm_free (t);
}

/* Lines are made above the cursor, which moves down if need be. */
static void
test_show_image (void)
{
	VTerm *t = new_term (5, 10);
	put (t, "$ ");
	CHECK (vterm_show_image (t, png, sizeof png) == NULL, "show-image failed");
	check_cursor (t, 2, 2, "after show-image");
	CHECK (vterm_cell (t, 2, 0)->cp == '$', "the prompt did not move down");
	VImageCell ic;
	CHECK (image_at (t, 0, 0, &ic) && image_at (t, 1, 1, &ic) && image_cells (t) == 4, "%d picture cells",
	       image_cells (t));
	put (t, "\033[5;1H");
	CHECK (vterm_show_image (t, png, sizeof png) == NULL, "second show-image failed");
	check_cursor (t, 4, 0, "after the second");
	CHECK (image_at (t, 2, 0, &ic) && image_at (t, 3, 1, &ic), "second picture not above the cursor");
	CHECK (vterm_show_image (t, (const unsigned char *) "text", 4) != NULL, "text shown as an image");
	vterm_free (t);

	/* Too large for the screen: scaled down. */
	t = new_term (3, 10);
	unsigned char big[sizeof png];
	memcpy (big, png, sizeof png);
	big[18] = 0x10;		/* 4096 by 32 */
	CHECK (vterm_show_image (t, big, sizeof big) == NULL, "large show-image failed");
	CHECK (image_at (t, 0, 0, &ic) && ic.cols == 10 && ic.rows == 1, "scaled to %d by %d", ic.cols, ic.rows);
	vterm_free (t);
}

/* Other sequences are as before. */
static void
test_other (void)
{
	VTerm *t = new_term (24, 80);
	put (t, "\033[14t\033[16t\033[18t");
	CHECK (strcmp (reply_text (), "\033[4;384;640t\033[6;16;8t\033[8;24;80t") == 0, "window reports: %s",
	       reply_text () + 1);
	/* The frontend's cells, as xzile-gui's are, which it tells the
	   program about again only when they change. */
	CHECK (!vterm_set_cell_size (t, 8, 16) && !vterm_set_cell_size (t, 0, 20), "cell size unchanged");
	CHECK (vterm_set_cell_size (t, 9, 21), "cell size changed");
	sb_free (&replies);
	put (t, "\033[14t\033[16t");
	CHECK (strcmp (reply_text (), "\033[4;504;720t\033[6;21;9t") == 0, "window reports: %s", reply_text () + 1);
	vterm_set_cell_size (t, 8, 16);
	put (t, "\033_Xignored\033\\a\033Pq#0\033\\b\033_Gbad\033\\c");
	CHECK (vterm_cell (t, 0, 0)->cp == 'a' && vterm_cell (t, 0, 1)->cp == 'b' && vterm_cell (t, 0, 2)->cp == 'c',
	       "strings not ignored");
	check_cursor (t, 0, 3, "after strings");
	CHECK (image_cells (t) == 0 && vterm_cell_char (t, vterm_cell (t, 0, 5)) == ' ', "blank cells");
	vterm_free (t);

	size_t len;
	unsigned char *d = base64_decode ("aGVs\nbG8", 8, &len);
	CHECK (d != NULL && len == 5 && memcmp (d, "hello", 5) == 0, "base64 without padding");
	free (d);
	CHECK (base64_decode ("aGVsbG8=x", 9, &len) == NULL, "base64 after padding");
	CHECK (base64_decode ("a", 1, &len) == NULL, "base64 of one digit");
}

/* Scrolling the viewport into the scrollback, keeping it pinned as new
   lines arrive, resetting on clear/alt-screen, and clipping wide
   characters when the terminal narrows. */
static void
test_scroll_view (void)
{
	VTerm *t = new_term (4, 10);
	for (int i = 0; i < 8; i++) {
		char line[32];
		snprintf (line, sizeof line, "line-%d%s", i, i < 7 ? "\r\n" : "");
		put (t, line);
	}
	/* 4 lines on screen (4..7), 4 in scrollback (0..3). */
	CHECK (vterm_scrollback_len (t) == 4, "sb_len %zu, expected 4", vterm_scrollback_len (t));
	CHECK (vterm_scroll_offset (t) == 0, "initial offset %zu", vterm_scroll_offset (t));
	CHECK (vterm_view_cell (t, 0, 5)->cp == '4' && vterm_view_cell (t, 3, 5)->cp == '7',
	       "live screen rows wrong");

	/* Scroll up 2 lines: rows 0..3 show line-2..line-5. */
	vterm_scroll_view (t, -2);
	CHECK (vterm_scroll_offset (t) == 2, "offset %zu, expected 2", vterm_scroll_offset (t));
	CHECK (vterm_view_cell (t, 0, 5)->cp == '2' && vterm_view_cell (t, 1, 5)->cp == '3' &&
	       vterm_view_cell (t, 2, 5)->cp == '4' && vterm_view_cell (t, 3, 5)->cp == '5',
	       "scrolled view rows wrong");
	/* Past the stored length of a scrollback line returns a blank cell. */
	CHECK (vterm_view_cell (t, 0, 9)->cp == ' ', "trailing cell in scrollback not blank");

	/* New output keeps the same scrollback lines pinned in view. */
	put (t, "\r\nline-8\r\nline-9");
	CHECK (vterm_scrollback_len (t) == 6, "sb_len %zu, expected 6", vterm_scrollback_len (t));
	CHECK (vterm_scroll_offset (t) == 4, "pinned offset %zu, expected 4", vterm_scroll_offset (t));
	CHECK (vterm_view_cell (t, 0, 5)->cp == '2' && vterm_view_cell (t, 3, 5)->cp == '5',
	       "viewport drifted on output");

	/* Clamp to top and bottom. */
	vterm_scroll_view (t, -100);
	CHECK (vterm_scroll_offset (t) == 6, "clamped top offset %zu", vterm_scroll_offset (t));
	CHECK (vterm_view_cell (t, 0, 5)->cp == '0', "top row not line-0");
	vterm_scroll_view (t, 100);
	CHECK (vterm_scroll_offset (t) == 0, "clamped bottom offset %zu", vterm_scroll_offset (t));
	CHECK (vterm_view_cell (t, 3, 5)->cp == '9', "bottom row not line-9");

	/* Alternate screen resets offset and ignores viewport scroll. */
	vterm_scroll_view (t, -3);
	CHECK (vterm_scroll_offset (t) == 3, "offset before alt %zu", vterm_scroll_offset (t));
	put (t, "\033[?1049h\033[HALT");
	CHECK (vterm_on_alt (t) && vterm_scroll_offset (t) == 0, "alt screen did not reset offset");
	vterm_scroll_view (t, -2);
	CHECK (vterm_scroll_offset (t) == 0 && vterm_view_cell (t, 0, 0)->cp == 'A',
	       "scrolled while on alt screen");
	put (t, "\033[?1049l");
	CHECK (!vterm_on_alt (t) && vterm_scroll_offset (t) == 0, "after leaving alt screen");

	/* CSI 3 J clears scrollback and resets offset. */
	vterm_scroll_view (t, -2);
	CHECK (vterm_scroll_offset (t) == 2, "offset before CSI 3 J");
	put (t, "\033[3J");
	CHECK (vterm_scrollback_len (t) == 0 && vterm_scroll_offset (t) == 0, "CSI 3 J did not reset offset");

	/* A wide character in scrollback cut in half by narrowing becomes blank. */
	put (t, "\033[H\033[2Jab\xe4\xb8\xad\r\n1\r\n2\r\n3\r\n4");
	vterm_resize (t, 4, 3);
	vterm_scroll_view (t, -1);
	CHECK (vterm_view_cell (t, 0, 0)->cp == 'a' && vterm_view_cell (t, 0, 1)->cp == 'b' &&
	       vterm_view_cell (t, 0, 2)->cp == ' ' && vterm_view_cell (t, 0, 2)->width == 1,
	       "cut wide char in scrollback not blanked");

	/* vterm_scroll_reset returns to live screen. */
	vterm_scroll_reset (t);
	CHECK (vterm_scroll_offset (t) == 0, "vterm_scroll_reset did not reset");
	vterm_free (t);
}

int
main (void)
{
	setlocale (LC_ALL, "C.UTF-8");
	test_synchronized_output ();
	test_kitty_chunks ();
	test_kitty_query ();
	test_kitty_pixels ();
	test_kitty_no_move ();
	test_kitty_placeholders ();
	test_kitty_place_delete ();
	test_iterm ();
	test_erase_scroll ();
	test_many ();
	test_files ();
	test_show_image ();
	test_other ();
	test_scroll_view ();
	sb_free (&replies);
	if (failures > 0) {
		fprintf (stderr, "%d terminal emulator test(s) failed\n", failures);
		return 1;
	}
	printf ("terminal emulator tests passed\n");
	return 0;
}
