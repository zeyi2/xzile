/* Terminal emulator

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

/* An xterm-compatible screen, as described by TERM=xterm-256color:
   cursor addressing, scrolling regions, insertion and deletion,
   deferred wrapping at the right margin, the alternate screen, 256 and
   24-bit colours, DEC line drawing, bracketed paste, mouse tracking,
   cursor and device reports, and a scrollback of lines scrolled off the main screen.
   Programs can show pictures, with the Kitty graphics protocol or
   iTerm2's inline images, which the frontend shows (termimg.c). */

#include "xzile.h"
#include "../modes/preview.h"

#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <wchar.h>
#include <sys/stat.h>

#define MAX_PARAMS 32
#define MAX_OSC 4096
#define SCROLLBACK_LINES 5000

#define MAX_IMAGE (16 << 20)	/* The bytes of an image, as sent. */
#define MAX_IMAGES (64 << 20)	/* Of all of a terminal's images. */
/* An APC or OSC string with all of an image in base64. */
#define MAX_STRING (MAX_IMAGE / 3 * 4 + 4096)
#define MAX_SIDE 10000		/* Pixels of an image. */
#define NSLOTS 256		/* Pictures in a terminal. */
#define MAX_CELLS 4095		/* Rows or columns of a picture. */
/* What the code point of a cell of a picture holds. */
#define SLOT(cp) ((cp) >> 24)
#define ROW(cp) ((int) ((cp) >> 12 & 0xfff))
#define COL(cp) ((int) ((cp) & 0xfff))

enum ParseState {
	S_GROUND,
	S_ESCAPE,
	S_ESCAPE_INTER,		/* ESC followed by an intermediate, e.g. ESC ( */
	S_CSI,
	S_OSC,
	S_OSC_ESC,
	S_STRING,		/* DCS, SOS, PM: ignored up to ST */
	S_STRING_ESC,
	S_APC,			/* APC, for Kitty graphics */
	S_APC_ESC,
};

typedef struct {
	VCell *cells;
	size_t len;
} ScrollLine;

typedef struct {
	int x, y;
	VAttr attr;
	bool origin, wrap_pending;
	bool graphics;
} SavedCursor;

/* An image the program sent, to show in pictures (see "Pictures"). */
typedef struct VImage {
	struct VImage *next;	/* All terminals' images, newest first. */
	VTerm *owner;
	uint32_t serial;
	uint32_t id, number;	/* Its Kitty i= and I=, or 0. */
	unsigned char *data;
	size_t len;
	enum ImageFormat format;
	int raw;		/* 24 or 32 for pixels, else 0. */
	bool zlib;
	long w, h;
	char label[64];
} VImage;

/* A picture on the screen: which image, over how many cells. */
typedef struct {
	VImage *img;
	int rows, cols;
	bool virtual;
	uint32_t id;
} VSlot;

/* A Kitty graphics command: its keys, 0 if not given. */
typedef struct {
	char a, t, d, o;
	unsigned long q, f, s, v, c, r, i, I, m, C, S, O, U, p;
} KittyCmd;
struct VTerm {
	int rows, cols;
	VCell *main, *alt, *screen;
	bool on_alt;
	int cx, cy;
	bool wrap_pending;
	VAttr attr;
	int top, bot;		/* Scrolling region, inclusive. */
	bool origin, autowrap, insert;
	bool app_cursor, app_keypad, cursor_visible, bracketed_paste;
	/* Synchronized output (mode 2026): the cursor shown is the one
	   when the update began, not where the redraw has moved it. */
	bool synced, sync_visible;
	int sync_cy, sync_cx;
	int mouse_mode;		/* 0, or the DECSET mode: 9, 1000, 1002 or 1003. */
	int mouse_enc;		/* 0 (X10 bytes), or 1005, 1006 or 1015. */
	bool *tabs;
	bool g0_graphics, g1_graphics, shift_out;
	SavedCursor saved_main, saved_alt;
	uint32_t last_char;

	ScrollLine *sb;		/* Scrollback ring. */
	size_t sb_start, sb_len;
	size_t scrolled;	/* Lines ever pushed to the scrollback. */
	size_t view_offset;	/* Lines scrolled back from the live screen. */

	enum ParseState state;
	char inter;
	char private_mark;
	int params[MAX_PARAMS];
	bool param_colon[MAX_PARAMS];	/* The parameter is followed by ':'. */
	int nparams;
	bool param_started;
	char *str;		/* An OSC or APC string. */
	size_t str_len, str_cap;
	bool str_overflow;	/* It was too long, and was cut. */

	/* Pictures. */
	int cell_w, cell_h;	/* In pixels. */
	VSlot slots[NSLOTS];
	size_t image_bytes;
	unsigned nimages;	/* Images ever shown, to number them. */
	uint32_t auto_id;	/* The last Kitty id given out for an I=. */
	bool kitty_more;	/* The data of `kitty' is coming in chunks. */
	bool kitty_overflow;
	KittyCmd kitty;
	StrBuf kitty_data;

	unsigned char utf8[4];
	int utf8_len, utf8_need;

	VTermWriteFn write;
	VTermOscFn osc_fn;
	VTermGraphicsFn graphics_fn;
	void *data;
};
static const VAttr default_attr = { VCOLOR_DEFAULT, VCOLOR_DEFAULT, 0, VCOLOR_DEFAULT };


/* Cells and lines. */

static VCell *
cell (VTerm *t, int y, int x)
{
	return &t->screen[(size_t) y * (size_t) t->cols + (size_t) x];
}

static void
blank_cells (VTerm *t, VCell *c, int n)
{
	/* Erased cells take the current background (back colour erase). */
	for (int i = 0; i < n; i++) {
		c[i].cp = ' ';
		c[i].width = 1;
		c[i].attr.fg = VCOLOR_DEFAULT;
		c[i].attr.bg = t->attr.bg;
		c[i].attr.flags = 0;
	}
}

static void
erase (VTerm *t, int y, int x0, int x1)
{
	if (y < 0 || y >= t->rows)
		return;
	x0 = MAX (x0, 0);
	x1 = MIN (x1, t->cols);
	if (x0 < x1)
		blank_cells (t, cell (t, y, x0), x1 - x0);
	/* Do not leave half a wide character behind. */
	if (x0 > 0 && x0 < t->cols && cell (t, y, x0 - 1)->width == 2)
		blank_cells (t, cell (t, y, x0 - 1), 1);
	if (x1 < t->cols && cell (t, y, x1)->width == 0)
		blank_cells (t, cell (t, y, x1), 1);
}

static void
push_scrollback (VTerm *t, const VCell *line)
{
	size_t len = (size_t) t->cols;
	while (len > 0 && line[len - 1].cp == ' ' && line[len - 1].attr.bg == VCOLOR_DEFAULT &&
	       !(line[len - 1].attr.flags & (VATTR_REVERSE | VATTR_IMAGE)))
		len--;

	ScrollLine *sl;
	if (t->sb_len < SCROLLBACK_LINES)
		sl = &t->sb[(t->sb_start + t->sb_len++) % SCROLLBACK_LINES];
	else {
		sl = &t->sb[t->sb_start];
		t->sb_start = (t->sb_start + 1) % SCROLLBACK_LINES;
		free (sl->cells);
	}
	sl->len = len;
	sl->cells = xmalloc ((len ? len : 1) * sizeof (VCell));
	memcpy (sl->cells, line, len * sizeof (VCell));
	t->scrolled++;
	/* Keep the same scrollback lines in view while scrolled up. */
	if (t->view_offset > 0 && t->view_offset < t->sb_len)
		t->view_offset++;
}

/* Scroll lines [top, bot] up by n. */
static void
scroll_up (VTerm *t, int top, int bot, int n)
{
	if (n <= 0 || top > bot)
		return;
	n = MIN (n, bot - top + 1);
	if (top == 0 && !t->on_alt)
		for (int i = 0; i < n; i++)
			push_scrollback (t, cell (t, i, 0));
	size_t w = (size_t) t->cols;
	memmove (cell (t, top, 0), cell (t, top + n, 0), (size_t) (bot - top + 1 - n) * w * sizeof (VCell));
	for (int y = bot - n + 1; y <= bot; y++)
		blank_cells (t, cell (t, y, 0), t->cols);
}

/* Scroll lines [top, bot] down by n. */
static void
scroll_down (VTerm *t, int top, int bot, int n)
{
	if (n <= 0 || top > bot)
		return;
	n = MIN (n, bot - top + 1);
	size_t w = (size_t) t->cols;
	memmove (cell (t, top + n, 0), cell (t, top, 0), (size_t) (bot - top + 1 - n) * w * sizeof (VCell));
	for (int y = top; y < top + n; y++)
		blank_cells (t, cell (t, y, 0), t->cols);
}


/* Creation and sizing. */

static void
reset_tabs (VTerm *t)
{
	free (t->tabs);
	t->tabs = xzalloc ((size_t) t->cols * sizeof (bool));
	for (int x = 8; x < t->cols; x += 8)
		t->tabs[x] = true;
}

static VCell *
new_screen (VTerm *t)
{
	VCell *s = xmalloc ((size_t) t->rows * (size_t) t->cols * sizeof (VCell));
	VAttr saved = t->attr;
	t->attr = default_attr;
	blank_cells (t, s, t->rows * t->cols);
	t->attr = saved;
	return s;
}

static void
reset (VTerm *t)
{
	t->attr = default_attr;
	t->cx = t->cy = 0;
	t->wrap_pending = false;
	t->top = 0;
	t->bot = t->rows - 1;
	t->origin = t->insert = false;
	t->autowrap = true;
	t->app_cursor = t->app_keypad = false;
	t->cursor_visible = true;
	t->bracketed_paste = false;
	t->synced = false;
	t->mouse_mode = t->mouse_enc = 0;
	t->g0_graphics = t->g1_graphics = t->shift_out = false;
	t->on_alt = false;
	t->screen = t->main;
	t->view_offset = 0;
	t->saved_main.x = t->saved_main.y = 0;
	t->saved_main.attr = default_attr;
	t->saved_alt = t->saved_main;
	reset_tabs (t);
}

VTerm *
vterm_new (int rows, int cols, VTermWriteFn write, VTermOscFn osc_fn, VTermGraphicsFn graphics_fn, void *data)
{
	VTerm *t = xzalloc (sizeof (VTerm));
	t->rows = MAX (rows, 1);
	t->cols = MAX (cols, 1);
	t->attr = default_attr;
	t->main = new_screen (t);
	t->alt = new_screen (t);
	t->sb = xzalloc (SCROLLBACK_LINES * sizeof (ScrollLine));
	t->write = write;
	t->osc_fn = osc_fn;
	t->graphics_fn = graphics_fn;
	t->data = data;
	t->cell_w = 8;
	t->cell_h = 16;
	reset (t);
	return t;
}

static void image_free (VImage *img);
static VImage *all_images;

void
vterm_free (VTerm *t)
{
	if (t == NULL)
		return;
	VImage *next;
	for (VImage *img = all_images; img != NULL; img = next) {
		next = img->next;
		if (img->owner == t)
			image_free (img);
	}
	free (t->str);
	sb_free (&t->kitty_data);
	for (size_t i = 0; i < t->sb_len; i++)
		free (t->sb[(t->sb_start + i) % SCROLLBACK_LINES].cells);
	free (t->sb);
	free (t->main);
	free (t->alt);
	free (t->tabs);
	free (t);
}

static VCell *
resized_copy (VTerm *t, VCell *old, int old_rows, int old_cols, int skip)
{
	VCell *s = new_screen (t);
	for (int y = 0; y < t->rows && y + skip < old_rows; y++)
		for (int x = 0; x < t->cols && x < old_cols; x++)
			s[(size_t) y * (size_t) t->cols + (size_t) x] =
				old[(size_t) (y + skip) * (size_t) old_cols + (size_t) x];
	/* Fix a wide character cut in half by the new right margin. */
	for (int y = 0; y < t->rows; y++) {
		VCell *last = &s[(size_t) y * (size_t) t->cols + (size_t) t->cols - 1];
		if (last->width == 2) {
			last->cp = ' ';
			last->width = 1;
		}
	}
	return s;
}

void
vterm_resize (VTerm *t, int rows, int cols)
{
	rows = MAX (rows, 1);
	cols = MAX (cols, 1);
	if (rows == t->rows && cols == t->cols)
		return;

	int old_rows = t->rows, old_cols = t->cols;
	/* Keep the cursor line on the main screen, pushing lines off the top. */
	int skip = 0;
	if (t->cy >= rows)
		skip = t->cy - rows + 1;
	if (!t->on_alt)
		for (int i = 0; i < skip; i++)
			push_scrollback (t, &t->main[(size_t) i * (size_t) old_cols]);

	t->rows = rows;
	t->cols = cols;
	VCell *main = resized_copy (t, t->main, old_rows, old_cols, t->on_alt ? 0 : skip);
	VCell *alt = resized_copy (t, t->alt, old_rows, old_cols, t->on_alt ? skip : 0);
	free (t->main);
	free (t->alt);
	t->main = main;
	t->alt = alt;
	t->screen = t->on_alt ? alt : main;

	t->cy -= skip;
	t->cy = MIN (MAX (t->cy, 0), rows - 1);
	t->cx = MIN (t->cx, cols - 1);
	t->wrap_pending = false;
	t->top = 0;
	t->bot = rows - 1;
	t->synced = false;
	if (t->view_offset > t->sb_len)
		t->view_offset = t->sb_len;
	reset_tabs (t);
}


/* Accessors. */

int
vterm_rows (const VTerm *t)
{
	return t->rows;
}

int
vterm_cols (const VTerm *t)
{
	return t->cols;
}

static const VCell blank_cell = { ' ', 1, { VCOLOR_DEFAULT, VCOLOR_DEFAULT, 0, VCOLOR_DEFAULT }, 0, 0, 0, 0 };

const VCell *
vterm_cell (const VTerm *t, int y, int x)
{
	return &t->screen[(size_t) y * (size_t) t->cols + (size_t) x];
}

const VCell *
vterm_view_cell (const VTerm *t, int y, int x)
{
	if (y < 0 || y >= t->rows || x < 0 || x >= t->cols)
		return &blank_cell;
	size_t off = t->on_alt ? 0 : t->view_offset;
	if (off == 0)
		return &t->screen[(size_t) y * (size_t) t->cols + (size_t) x];
	size_t line = t->sb_len - off + (size_t) y;
	if (line < t->sb_len) {
		const ScrollLine *sl = &t->sb[(t->sb_start + line) % SCROLLBACK_LINES];
		if ((size_t) x >= sl->len)
			return &blank_cell;
		const VCell *c = &sl->cells[x];
		if (c->width == 2 && x + 1 >= t->cols)
			return &blank_cell;
		return c;
	}
	int sy = (int) (line - t->sb_len);
	return &t->screen[(size_t) sy * (size_t) t->cols + (size_t) x];
}

void
vterm_cursor (const VTerm *t, int *y, int *x)
{
	*y = t->synced ? t->sync_cy : t->cy;
	*x = t->synced ? t->sync_cx : t->cx;
}

bool
vterm_cursor_visible (const VTerm *t)
{
	return t->synced ? t->sync_visible : t->cursor_visible;
}

void
vterm_end_sync (VTerm *t)
{
	t->synced = false;
}

bool
vterm_on_alt (const VTerm *t)
{
	return t->on_alt;
}

bool
vterm_app_cursor (const VTerm *t)
{
	return t->app_cursor;
}

bool
vterm_bracketed_paste (const VTerm *t)
{
	return t->bracketed_paste;
}

bool
vterm_mouse_tracking (const VTerm *t)
{
	return t->mouse_mode != 0;
}

size_t
vterm_scrollback_len (const VTerm *t)
{
	return t->sb_len;
}

size_t
vterm_scrolled (const VTerm *t)
{
	return t->scrolled;
}

size_t
vterm_scroll_offset (const VTerm *t)
{
	return t->on_alt ? 0 : t->view_offset;
}

void
vterm_scroll_view (VTerm *t, long delta)
{
	if (t->on_alt || delta == 0)
		return;
	if (delta < 0) {
		size_t up = (size_t) (-(delta + 1)) + 1;
		if (up > t->sb_len - t->view_offset)
			t->view_offset = t->sb_len;
		else
			t->view_offset += up;
	} else {
		size_t down = (size_t) delta;
		if (down >= t->view_offset)
			t->view_offset = 0;
		else
			t->view_offset -= down;
	}
}

void
vterm_scroll_reset (VTerm *t)
{
	t->view_offset = 0;
}

const VCell *
vterm_scrollback_line (const VTerm *t, size_t i, size_t *len)
{
	const ScrollLine *sl = &t->sb[(t->sb_start + i) % SCROLLBACK_LINES];
	*len = sl->len;
	return sl->cells;
}

bool
vterm_set_cell_size (VTerm *t, int w, int h)
{
	if (w <= 0 || h <= 0 || (w == t->cell_w && h == t->cell_h))
		return false;
	t->cell_w = w;
	t->cell_h = h;
	return true;
}

static const VSlot *
cell_slot (const VTerm *t, const VCell *c)
{
	if (!(c->attr.flags & VATTR_PLACEHOLDER))
		return &t->slots[SLOT (c->cp)];
	if (c->attr.fg == VCOLOR_DEFAULT)
		return NULL;
	uint32_t id = ((uint32_t) c->attr.fg & 0xffffff) | (uint32_t) c->image_high << 24;
	uint32_t placement = c->attr.underline == VCOLOR_DEFAULT ? 0 : (uint32_t) c->attr.underline & 0xffffff;
	for (int s = 0; s < NSLOTS; s++) {
		const VSlot *slot = &t->slots[s];
		if (slot->img != NULL && slot->virtual && slot->img->id == id &&
		    (placement == 0 || slot->id == placement) &&
		    c->image_row < slot->rows && c->image_col < slot->cols)
			return slot;
	}
	return NULL;
}

uint32_t
vterm_cell_char (const VTerm *t, const VCell *c)
{
	if (!(c->attr.flags & VATTR_IMAGE))
		return c->cp == 0 ? ' ' : c->cp;
	const VSlot *s = cell_slot (t, c);
	const VImage *img = s != NULL ? s->img : NULL;
	size_t col = c->attr.flags & VATTR_PLACEHOLDER ? c->image_col : (size_t) COL (c->cp);
	int row = c->attr.flags & VATTR_PLACEHOLDER ? c->image_row : ROW (c->cp);
	return img != NULL && row == 0 && col < strlen (img->label) ? (unsigned char) img->label[col] : ' ';
}

bool
vterm_image_cell (const VTerm *t, const VCell *c, VImageCell *ic)
{
	if (!(c->attr.flags & VATTR_IMAGE))
		return false;
	const VSlot *s = cell_slot (t, c);
	if (s == NULL || s->img == NULL)
		return false;
	ic->serial = s->img->serial;
	ic->format = (int) s->img->format;
	ic->raw = s->img->raw;
	ic->zlib = s->img->zlib;
	ic->width = s->img->w;
	ic->height = s->img->h;
	ic->rows = s->rows;
	ic->cols = s->cols;
	ic->row = c->attr.flags & VATTR_PLACEHOLDER ? c->image_row : ROW (c->cp);
	ic->col = c->attr.flags & VATTR_PLACEHOLDER ? c->image_col : COL (c->cp);
	return true;
}

/* Output. */

static void
reply (VTerm *t, const char *s)
{
	if (t->write != NULL)
		t->write (s, strlen (s), t->data);
}

bool
vterm_mouse (VTerm *t, int button, enum VMouseAction action, int y, int x)
{
	bool wheel = button >= 64;
	if (t->mouse_mode == 0 ||
	    (t->mouse_mode == 9 && (action != VMOUSE_PRESS || wheel)) ||
	    (action == VMOUSE_DRAG && t->mouse_mode < 1002) ||
	    (action == VMOUSE_RELEASE && wheel))
		return false;
	x = MIN (MAX (x, 0), t->cols - 1) + 1;
	y = MIN (MAX (y, 0), t->rows - 1) + 1;
	int cb = button + (action == VMOUSE_DRAG ? 32 : 0);

	char buf[48];
	if (t->mouse_enc == 1006)
		snprintf (buf, sizeof buf, "\033[<%d;%d;%d%c", cb, x, y, action == VMOUSE_RELEASE ? 'm' : 'M');
	else {
		/* The other encodings cannot say which button was released. */
		if (action == VMOUSE_RELEASE)
			cb = 3;
		if (t->mouse_enc == 1015)
			snprintf (buf, sizeof buf, "\033[%d;%d;%dM", cb + 32, x, y);
		else if (t->mouse_enc == 1005) {
			if (x > 2015 || y > 2015)
				return true;
			size_t n = (size_t) snprintf (buf, sizeof buf, "\033[M");
			n += utf8_encode ((uint32_t) cb + 32, buf + n);
			n += utf8_encode ((uint32_t) x + 32, buf + n);
			n += utf8_encode ((uint32_t) y + 32, buf + n);
			buf[n] = '\0';
		} else {
			if (x > 223 || y > 223)
				return true;
			snprintf (buf, sizeof buf, "\033[M%c%c%c", cb + 32, x + 32, y + 32);
		}
	}
	reply (t, buf);
	return true;
}

static void
index_line (VTerm *t)
{
	if (t->cy == t->bot)
		scroll_up (t, t->top, t->bot, 1);
	else if (t->cy < t->rows - 1)
		t->cy++;
}

static void
reverse_index (VTerm *t)
{
	if (t->cy == t->top)
		scroll_down (t, t->top, t->bot, 1);
	else if (t->cy > 0)
		t->cy--;
}

/* DEC special graphics, for line drawing. */
static uint32_t
dec_graphics (uint32_t c)
{
	static const uint16_t map[] = {
		/* ` a b c d e f g h i j k l m n o */
		0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1,
		0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C, 0x23BA,
		/* p q r s t u v w x y z { | } ~ */
		0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C,
		0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
	};
	if (c >= '`' && c <= '~')
		return map[c - '`'];
	return c;
}

/* Indices in Kitty's rowcolumn-diacritics.txt, in protocol order:
   https://sw.kovidgoyal.net/kitty/graphics-protocol/#unicode-placeholders */
static int
image_diacritic (uint32_t c)
{
	static const uint32_t marks[] = {
		0x0305, 0x030D, 0x030E, 0x0310, 0x0312, 0x033D, 0x033E, 0x033F, 0x0346, 0x034A,
		0x034B, 0x034C, 0x0350, 0x0351, 0x0352, 0x0357, 0x035B, 0x0363, 0x0364, 0x0365,
		0x0366, 0x0367, 0x0368, 0x0369, 0x036A, 0x036B, 0x036C, 0x036D, 0x036E, 0x036F,
		0x0483, 0x0484, 0x0485, 0x0486, 0x0487, 0x0592, 0x0593, 0x0594, 0x0595, 0x0597,
		0x0598, 0x0599, 0x059C, 0x059D, 0x059E, 0x059F, 0x05A0, 0x05A1, 0x05A8, 0x05A9,
		0x05AB, 0x05AC, 0x05AF, 0x05C4, 0x0610, 0x0611, 0x0612, 0x0613, 0x0614, 0x0615,
		0x0616, 0x0617, 0x0657, 0x0658, 0x0659, 0x065A, 0x065B, 0x065D, 0x065E, 0x06D6,
		0x06D7, 0x06D8, 0x06D9, 0x06DA, 0x06DB, 0x06DC, 0x06DF, 0x06E0, 0x06E1, 0x06E2,
		0x06E4, 0x06E7, 0x06E8, 0x06EB, 0x06EC, 0x0730, 0x0732, 0x0733, 0x0735, 0x0736,
		0x073A, 0x073D, 0x073F, 0x0740, 0x0741, 0x0743, 0x0745, 0x0747, 0x0749, 0x074A,
		0x07EB, 0x07EC, 0x07ED, 0x07EE, 0x07EF, 0x07F0, 0x07F1, 0x07F3, 0x0816, 0x0817,
		0x0818, 0x0819, 0x081B, 0x081C, 0x081D, 0x081E, 0x081F, 0x0820, 0x0821, 0x0822,
		0x0823, 0x0825, 0x0826, 0x0827, 0x0829, 0x082A, 0x082B, 0x082C, 0x082D, 0x0951,
		0x0953, 0x0954, 0x0F82, 0x0F83, 0x0F86, 0x0F87, 0x135D, 0x135E, 0x135F, 0x17DD,
		0x193A, 0x1A17, 0x1A75, 0x1A76, 0x1A77, 0x1A78, 0x1A79, 0x1A7A, 0x1A7B, 0x1A7C,
		0x1B6B, 0x1B6D, 0x1B6E, 0x1B6F, 0x1B70, 0x1B71, 0x1B72, 0x1B73, 0x1CD0, 0x1CD1,
		0x1CD2, 0x1CDA, 0x1CDB, 0x1CE0, 0x1DC0, 0x1DC1, 0x1DC3, 0x1DC4, 0x1DC5, 0x1DC6,
		0x1DC7, 0x1DC8, 0x1DC9, 0x1DCB, 0x1DCC, 0x1DD1, 0x1DD2, 0x1DD3, 0x1DD4, 0x1DD5,
		0x1DD6, 0x1DD7, 0x1DD8, 0x1DD9, 0x1DDA, 0x1DDB, 0x1DDC, 0x1DDD, 0x1DDE, 0x1DDF,
		0x1DE0, 0x1DE1, 0x1DE2, 0x1DE3, 0x1DE4, 0x1DE5, 0x1DE6, 0x1DFE, 0x20D0, 0x20D1,
		0x20D4, 0x20D5, 0x20D6, 0x20D7, 0x20DB, 0x20DC, 0x20E1, 0x20E7, 0x20E9, 0x20F0,
		0x2CEF, 0x2CF0, 0x2CF1, 0x2DE0, 0x2DE1, 0x2DE2, 0x2DE3, 0x2DE4, 0x2DE5, 0x2DE6,
		0x2DE7, 0x2DE8, 0x2DE9, 0x2DEA, 0x2DEB, 0x2DEC, 0x2DED, 0x2DEE, 0x2DEF, 0x2DF0,
		0x2DF1, 0x2DF2, 0x2DF3, 0x2DF4, 0x2DF5, 0x2DF6, 0x2DF7, 0x2DF8, 0x2DF9, 0x2DFA,
		0x2DFB, 0x2DFC, 0x2DFD, 0x2DFE, 0x2DFF, 0xA66F, 0xA67C, 0xA67D, 0xA6F0, 0xA6F1,
		0xA8E0, 0xA8E1, 0xA8E2, 0xA8E3, 0xA8E4, 0xA8E5, 0xA8E6, 0xA8E7, 0xA8E8, 0xA8E9,
		0xA8EA, 0xA8EB, 0xA8EC, 0xA8ED, 0xA8EE, 0xA8EF, 0xA8F0, 0xA8F1, 0xAAB0, 0xAAB2,
		0xAAB3, 0xAAB7, 0xAAB8, 0xAABE, 0xAABF, 0xAAC1, 0xFE20, 0xFE21, 0xFE22, 0xFE23,
		0xFE24, 0xFE25, 0xFE26, 0x10A0F, 0x10A38, 0x1D185, 0x1D186, 0x1D187, 0x1D188, 0x1D189,
		0x1D1AA, 0x1D1AB, 0x1D1AC, 0x1D1AD, 0x1D242, 0x1D243, 0x1D244,
	};
	for (size_t i = 0; i < sizeof marks / sizeof *marks; i++)
		if (marks[i] == c)
			return (int) i;
	return -1;
}

/* Fill omitted coordinates from the cell to the left, not from the
   previous output character: TUIs redraw arbitrary pieces of a row. */
static void
inherit_placeholder (VTerm *t, int x)
{
	VCell *c = cell (t, t->cy, x);
	if (c->image_marks < 1) c->image_row = 0;
	if (c->image_marks < 2) c->image_col = 0;
	if (c->image_marks < 3) c->image_high = 0;
	if (x == 0)
		return;
	const VCell *left = c - 1;
	if (!(left->attr.flags & VATTR_PLACEHOLDER) || left->attr.fg != c->attr.fg ||
	    left->attr.underline != c->attr.underline)
		return;
	if (c->image_marks == 0)
		c->image_row = left->image_row;
	if (c->image_row != left->image_row)
		return;
	if (c->image_marks < 2)
		c->image_col = MIN (left->image_col + 1, MAX_CELLS);
	if (c->image_marks < 3 && c->image_col == left->image_col + 1)
		c->image_high = left->image_high;
}

static void
put_char (VTerm *t, uint32_t c)
{
	if ((t->shift_out ? t->g1_graphics : t->g0_graphics) && c < 0x80)
		c = dec_graphics (c);

	int previous = t->wrap_pending ? t->cx : t->cx - 1;
	if (previous >= 0 && (cell (t, t->cy, previous)->attr.flags & VATTR_PLACEHOLDER)) {
		int mark = image_diacritic (c);
		if (mark >= 0) {
			VCell *p = cell (t, t->cy, previous);
			if (p->image_marks == 0) p->image_row = (uint16_t) mark;
			else if (p->image_marks == 1) p->image_col = (uint16_t) mark;
			else if (p->image_marks == 2) p->image_high = (uint8_t) mark;
			if (p->image_marks < 3) p->image_marks++;
			inherit_placeholder (t, previous);
			return;
		}
	}
	int w = wcwidth ((wchar_t) c);
	if (w < 0)
		w = 1;
	if (w == 0) {
		/* Combining characters are not kept. */
		return;
	}
	if (w > 2)
		w = 2;

	if (t->wrap_pending && t->autowrap) {
		t->cx = 0;
		index_line (t);
	}
	t->wrap_pending = false;

	if (w == 2 && t->cx == t->cols - 1) {
		if (t->autowrap) {
			blank_cells (t, cell (t, t->cy, t->cx), 1);
			t->cx = 0;
			index_line (t);
		} else
			w = 1;
	}
	if (w == 2 && t->cols < 2)
		w = 1;

	if (t->insert) {
		int n = t->cols - t->cx - w;
		if (n > 0)
			memmove (cell (t, t->cy, t->cx + w), cell (t, t->cy, t->cx), (size_t) n * sizeof (VCell));
	}

	/* Overwriting half of a wide character clears the other half. */
	VCell *c0 = cell (t, t->cy, t->cx);
	if (c0->width == 0 && t->cx > 0)
		blank_cells (t, c0 - 1, 1);
	if (c0[w - 1].width == 2 && t->cx + w < t->cols)
		blank_cells (t, &c0[w], 1);

	c0->cp = c;
	c0->width = (uint8_t) w;
	c0->attr = t->attr;
	if (c == 0x10eeee) {
		c0->attr.flags |= VATTR_IMAGE | VATTR_PLACEHOLDER;
		c0->image_marks = 0;
		inherit_placeholder (t, t->cx);
	}
	if (w == 2) {
		c0[1].cp = 0;
		c0[1].width = 0;
		c0[1].attr = t->attr;
	}
	t->last_char = c;

	if (t->cx + w >= t->cols) {
		t->cx = t->cols - 1;
		t->wrap_pending = t->autowrap;
	} else
		t->cx += w;
}

static void
move_to (VTerm *t, int y, int x)
{
	int top = t->origin ? t->top : 0, bot = t->origin ? t->bot : t->rows - 1;
	t->cy = MIN (MAX (y + top, top), bot);
	t->cx = MIN (MAX (x, 0), t->cols - 1);
	t->wrap_pending = false;
}

static void
save_cursor (VTerm *t)
{
	SavedCursor *s = t->on_alt ? &t->saved_alt : &t->saved_main;
	s->x = t->cx;
	s->y = t->cy;
	s->attr = t->attr;
	s->origin = t->origin;
	s->wrap_pending = t->wrap_pending;
	s->graphics = t->g0_graphics;
}

static void
restore_cursor (VTerm *t)
{
	SavedCursor *s = t->on_alt ? &t->saved_alt : &t->saved_main;
	t->cx = MIN (s->x, t->cols - 1);
	t->cy = MIN (s->y, t->rows - 1);
	t->attr = s->attr;
	t->origin = s->origin;
	t->wrap_pending = s->wrap_pending;
	t->g0_graphics = s->graphics;
}

static void
set_alt_screen (VTerm *t, bool on, bool clear)
{
	if (on == t->on_alt)
		return;
	t->on_alt = on;
	t->screen = on ? t->alt : t->main;
	t->view_offset = 0;
	if (on && clear) {
		VAttr saved = t->attr;
		t->attr = default_attr;
		blank_cells (t, t->alt, t->rows * t->cols);
		t->attr = saved;
	}
	t->wrap_pending = false;
}

static int
param (VTerm *t, int i, int def)
{
	return i < t->nparams && t->params[i] > 0 ? t->params[i] : def;
}

static int
param0 (VTerm *t, int i)
{
	return i < t->nparams ? t->params[i] : 0;
}

static void
set_mode (VTerm *t, bool on)
{
	for (int i = 0; i < MAX (t->nparams, 1); i++) {
		int m = param0 (t, i);
		if (t->private_mark == '?')
			switch (m) {
			case 1: t->app_cursor = on; break;
			case 6: t->origin = on; move_to (t, 0, 0); break;
			case 7: t->autowrap = on; if (!on) t->wrap_pending = false; break;
			case 25: t->cursor_visible = on; break;
			case 47:
			case 1047: set_alt_screen (t, on, on); break;
			case 1048: if (on) save_cursor (t); else restore_cursor (t); break;
			case 1049:
				if (on) {
					save_cursor (t);
					set_alt_screen (t, true, true);
				} else {
					set_alt_screen (t, false, false);
					restore_cursor (t);
				}
				break;
			case 2004: t->bracketed_paste = on; break;
			case 2026:
				if (on && !t->synced) {
					t->sync_cy = t->cy;
					t->sync_cx = t->cx;
					t->sync_visible = t->cursor_visible;
				}
				t->synced = on;
				break;
			case 9:
			case 1000:
			case 1002:
			case 1003: t->mouse_mode = on ? m : 0; break;
			case 1005:
			case 1006:
			case 1015:
				if (on)
					t->mouse_enc = m;
				else if (t->mouse_enc == m)
					t->mouse_enc = 0;
				break;
			default: break;
			}
		else if (t->private_mark == 0 && m == 4)
			t->insert = on;
	}
}

/* Parse an extended colour (38/48) starting at parameter `*i'. */
static int32_t
extended_color (VTerm *t, int *i)
{
	int k = *i + 1;
	if (k >= t->nparams)
		return VCOLOR_DEFAULT - 1;
	if (t->params[k] == 5 && k + 1 < t->nparams) {
		*i = k + 1;
		return MIN (MAX (t->params[k + 1], 0), 255);
	}
	if (t->params[k] == 2) {
		/* 38;2;r;g;b, or 38:2:cs:r:g:b with a colour space. */
		int first = k + 1;
		if (t->param_colon[k] && first + 3 < t->nparams && t->param_colon[first + 2])
			first++;
		if (first + 2 < t->nparams) {
			*i = first + 2;
			int r = MIN (MAX (t->params[first], 0), 255);
			int g = MIN (MAX (t->params[first + 1], 0), 255);
			int b = MIN (MAX (t->params[first + 2], 0), 255);
			return VCOLOR_RGB (r, g, b);
		}
	}
	*i = t->nparams;
	return VCOLOR_DEFAULT - 1;
}

static void
sgr (VTerm *t)
{
	if (t->nparams == 0) {
		t->attr = default_attr;
		return;
	}
	for (int i = 0; i < t->nparams; i++) {
		int p = t->params[i];
		int32_t c;
		switch (p) {
		case 0: t->attr = default_attr; break;
		case 1: t->attr.flags |= VATTR_BOLD; break;
		case 2: t->attr.flags |= VATTR_DIM; break;
		case 3: t->attr.flags |= VATTR_ITALIC; break;
		case 4:
			/* 4:0 turns underlining off. */
			if (t->param_colon[i] && i + 1 < t->nparams) {
				if (t->params[++i] == 0)
					t->attr.flags &= (uint16_t) ~VATTR_UNDERLINE;
				else
					t->attr.flags |= VATTR_UNDERLINE;
			} else
				t->attr.flags |= VATTR_UNDERLINE;
			break;
		case 7: t->attr.flags |= VATTR_REVERSE; break;
		case 8: t->attr.flags |= VATTR_INVISIBLE; break;
		case 9: t->attr.flags |= VATTR_STRIKE; break;
		case 21: t->attr.flags |= VATTR_UNDERLINE; break;
		case 22: t->attr.flags &= (uint16_t) ~(VATTR_BOLD | VATTR_DIM); break;
		case 23: t->attr.flags &= (uint16_t) ~VATTR_ITALIC; break;
		case 24: t->attr.flags &= (uint16_t) ~VATTR_UNDERLINE; break;
		case 27: t->attr.flags &= (uint16_t) ~VATTR_REVERSE; break;
		case 28: t->attr.flags &= (uint16_t) ~VATTR_INVISIBLE; break;
		case 29: t->attr.flags &= (uint16_t) ~VATTR_STRIKE; break;
		case 38:
			if ((c = extended_color (t, &i)) >= VCOLOR_DEFAULT)
				t->attr.fg = c;
			break;
		case 39: t->attr.fg = VCOLOR_DEFAULT; break;
		case 48:
			if ((c = extended_color (t, &i)) >= VCOLOR_DEFAULT)
				t->attr.bg = c;
			break;
		case 49: t->attr.bg = VCOLOR_DEFAULT; break;
		case 58:
			if ((c = extended_color (t, &i)) >= VCOLOR_DEFAULT)
				t->attr.underline = c;
			break;
		case 59: t->attr.underline = VCOLOR_DEFAULT; break;
		default:
			if (p >= 30 && p <= 37)
				t->attr.fg = p - 30;
			else if (p >= 40 && p <= 47)
				t->attr.bg = p - 40;
			else if (p >= 90 && p <= 97)
				t->attr.fg = p - 90 + 8;
			else if (p >= 100 && p <= 107)
				t->attr.bg = p - 100 + 8;
			/* 5, 6 (blink) and others are ignored. */
			break;
		}
	}
}

static void
csi_dispatch (VTerm *t, char f)
{
	char buf[64];
	int n;

	if (t->inter != 0) {
		if (t->inter == '!' && f == 'p')	/* DECSTR: soft reset */
			reset (t);
		else if (t->inter == '$' && f == 'p' && t->private_mark == '?' && param0 (t, 0) == 2026) {
			/* DECRQM, for the one mode programs ask about before using it. */
			reply (t, t->synced ? "\033[?2026;1$y" : "\033[?2026;2$y");
		}
		/* DECSCUSR (SP q) and others are ignored. */
		return;
	}
	if (t->private_mark != 0 && t->private_mark != '?' && f != 'c')
		return;

	switch (f) {
	case '@':		/* ICH */
		n = MIN (param (t, 0, 1), t->cols - t->cx);
		memmove (cell (t, t->cy, t->cx + n), cell (t, t->cy, t->cx),
			 (size_t) (t->cols - t->cx - n) * sizeof (VCell));
		blank_cells (t, cell (t, t->cy, t->cx), n);
		t->wrap_pending = false;
		break;
	case 'A':		/* CUU */
		t->cy = MAX (t->cy - param (t, 0, 1), t->cy >= t->top ? t->top : 0);
		t->wrap_pending = false;
		break;
	case 'B':		/* CUD */
	case 'e':		/* VPR */
		t->cy = MIN (t->cy + param (t, 0, 1), t->cy <= t->bot ? t->bot : t->rows - 1);
		t->wrap_pending = false;
		break;
	case 'C':		/* CUF */
	case 'a':		/* HPR */
		t->cx = MIN (t->cx + param (t, 0, 1), t->cols - 1);
		t->wrap_pending = false;
		break;
	case 'D':		/* CUB */
		t->cx = MAX (t->cx - param (t, 0, 1), 0);
		t->wrap_pending = false;
		break;
	case 'E':		/* CNL */
		t->cy = MIN (t->cy + param (t, 0, 1), t->bot);
		t->cx = 0;
		t->wrap_pending = false;
		break;
	case 'F':		/* CPL */
		t->cy = MAX (t->cy - param (t, 0, 1), t->top);
		t->cx = 0;
		t->wrap_pending = false;
		break;
	case 'G':		/* CHA */
	case '`':		/* HPA */
		t->cx = MIN (param (t, 0, 1) - 1, t->cols - 1);
		t->wrap_pending = false;
		break;
	case 'H':		/* CUP */
	case 'f':		/* HVP */
		move_to (t, param (t, 0, 1) - 1, param (t, 1, 1) - 1);
		break;
	case 'I':		/* CHT */
		for (n = param (t, 0, 1); n > 0; n--) {
			do
				t->cx++;
			while (t->cx < t->cols - 1 && !t->tabs[t->cx]);
			t->cx = MIN (t->cx, t->cols - 1);
		}
		t->wrap_pending = false;
		break;
	case 'J':		/* ED */
		switch (param0 (t, 0)) {
		case 0:
			erase (t, t->cy, t->cx, t->cols);
			for (int y = t->cy + 1; y < t->rows; y++)
				erase (t, y, 0, t->cols);
			break;
		case 1:
			for (int y = 0; y < t->cy; y++)
				erase (t, y, 0, t->cols);
			erase (t, t->cy, 0, t->cx + 1);
			break;
		case 2:
			for (int y = 0; y < t->rows; y++)
				erase (t, y, 0, t->cols);
			break;
		case 3:
			for (size_t i = 0; i < t->sb_len; i++)
				free (t->sb[(t->sb_start + i) % SCROLLBACK_LINES].cells);
			t->sb_start = t->sb_len = 0;
			t->view_offset = 0;
			break;
		}
		t->wrap_pending = false;
		break;
	case 'K':		/* EL */
		switch (param0 (t, 0)) {
		case 0: erase (t, t->cy, t->cx, t->cols); break;
		case 1: erase (t, t->cy, 0, t->cx + 1); break;
		case 2: erase (t, t->cy, 0, t->cols); break;
		}
		t->wrap_pending = false;
		break;
	case 'L':		/* IL */
		if (t->cy >= t->top && t->cy <= t->bot) {
			scroll_down (t, t->cy, t->bot, param (t, 0, 1));
			t->cx = 0;
		}
		t->wrap_pending = false;
		break;
	case 'M':		/* DL */
		if (t->cy >= t->top && t->cy <= t->bot) {
			/* Deleted lines do not go to the scrollback. */
			bool alt = t->on_alt;
			t->on_alt = true;
			scroll_up (t, t->cy, t->bot, param (t, 0, 1));
			t->on_alt = alt;
			t->cx = 0;
		}
		t->wrap_pending = false;
		break;
	case 'P':		/* DCH */
		n = MIN (param (t, 0, 1), t->cols - t->cx);
		memmove (cell (t, t->cy, t->cx), cell (t, t->cy, t->cx + n),
			 (size_t) (t->cols - t->cx - n) * sizeof (VCell));
		blank_cells (t, cell (t, t->cy, t->cols - n), n);
		t->wrap_pending = false;
		break;
	case 'S':		/* SU */
		if (t->private_mark == 0)
			scroll_up (t, t->top, t->bot, param (t, 0, 1));
		break;
	case 'T':		/* SD */
		if (t->private_mark == 0 && t->nparams <= 1)
			scroll_down (t, t->top, t->bot, param (t, 0, 1));
		break;
	case 'X':		/* ECH */
		erase (t, t->cy, t->cx, t->cx + param (t, 0, 1));
		t->wrap_pending = false;
		break;
	case 'Z':		/* CBT */
		for (n = param (t, 0, 1); n > 0 && t->cx > 0; n--)
			do
				t->cx--;
			while (t->cx > 0 && !t->tabs[t->cx]);
		t->wrap_pending = false;
		break;
	case 'b':		/* REP */
		if (t->last_char != 0)
			for (n = MIN (param (t, 0, 1), 65535); n > 0; n--)
				put_char (t, t->last_char);
		break;
	case 'c':		/* DA */
		if (t->private_mark == '>')
			reply (t, "\033[>0;276;0c");
		else if (t->private_mark == 0)
			reply (t, "\033[?62;22c");
		break;
	case 'd':		/* VPA */
		move_to (t, param (t, 0, 1) - 1, t->cx);
		break;
	case 'g':		/* TBC */
		if (param0 (t, 0) == 0)
			t->tabs[t->cx] = false;
		else if (param0 (t, 0) == 3)
			memset (t->tabs, 0, (size_t) t->cols * sizeof (bool));
		break;
	case 'h':
		set_mode (t, true);
		break;
	case 'l':
		set_mode (t, false);
		break;
	case 'm':
		if (t->private_mark == 0)
			sgr (t);
		break;
	case 'n':		/* DSR */
		if (param0 (t, 0) == 5)
			reply (t, "\033[0n");
		else if (param0 (t, 0) == 6) {
			snprintf (buf, sizeof buf, "\033[%s%d;%dR", t->private_mark == '?' ? "?" : "",
				  t->cy - (t->origin ? t->top : 0) + 1, t->cx + 1);
			reply (t, buf);
		}
		break;
	case 'r':		/* DECSTBM */
		if (t->private_mark == 0) {
			int top = param (t, 0, 1) - 1, bot = param (t, 1, t->rows) - 1;
			bot = MIN (bot, t->rows - 1);
			if (top < bot) {
				t->top = top;
				t->bot = bot;
				move_to (t, 0, 0);
			}
		}
		break;
	case 's':		/* SCOSC */
		if (t->private_mark == 0)
			save_cursor (t);
		break;
	case 'u':		/* SCORC */
		if (t->private_mark == 0)
			restore_cursor (t);
		break;
	case 't':		/* Window operations */
		if (param0 (t, 0) == 18) {
			snprintf (buf, sizeof buf, "\033[8;%d;%dt", t->rows, t->cols);
			reply (t, buf);
		} else if (param0 (t, 0) == 14) {	/* The text area in pixels */
			snprintf (buf, sizeof buf, "\033[4;%d;%dt", t->rows * t->cell_h, t->cols * t->cell_w);
			reply (t, buf);
		} else if (param0 (t, 0) == 16) {	/* A cell in pixels */
			snprintf (buf, sizeof buf, "\033[6;%d;%dt", t->cell_h, t->cell_w);
			reply (t, buf);
		}
		break;
	default:
		break;
	}
}

static void
esc_dispatch (VTerm *t, char f)
{
	if (t->inter == '(' || t->inter == ')') {
		bool graphics = f == '0';
		if (t->inter == '(')
			t->g0_graphics = graphics;
		else
			t->g1_graphics = graphics;
		return;
	}
	if (t->inter != 0)
		return;	/* ESC # 8 and the like */

	switch (f) {
	case '7': save_cursor (t); break;
	case '8': restore_cursor (t); break;
	case 'D': index_line (t); t->wrap_pending = false; break;
	case 'E': t->cx = 0; index_line (t); t->wrap_pending = false; break;
	case 'H': t->tabs[t->cx] = true; break;
	case 'M': reverse_index (t); t->wrap_pending = false; break;
	case 'c':
		reset (t);
		for (int y = 0; y < t->rows; y++)
			erase (t, y, 0, t->cols);
		break;
	case '=': t->app_keypad = true; break;
	case '>': t->app_keypad = false; break;
	default: break;
	}
}

/* Pictures.

   A picture is a slot, which says what image it shows over how many
   cells, and VATTR_IMAGE cells whose code points say which slot and
   which of its cells they are. The cells move, scroll into the
   scrollback and are erased like any others; the slots and images
   that no cell shows any more are freed when more are needed (see
   collect), but for images with a Kitty id, which can be placed again
   until they are deleted. When there are too many, the oldest images
   are taken off the screen and out of the scrollback.

   Kitty U=1 slots are virtual: uploading them does not touch the screen
   or cursor. Unicode placeholders resolve these slots by image and
   placement id, with coordinates from their diacritics. They remain
   ordinary text for scrolling and erasure; graphics deletion does not
   erase the placeholder characters. */

static uint32_t last_serial;

const unsigned char *
vterm_image_data (uint32_t serial, size_t *len)
{
	for (VImage *img = all_images; img != NULL; img = img->next)
		if (img->serial == serial) {
			*len = img->len;
			return img->data;
		}
	return NULL;
}

static void
image_free (VImage *img)
{
	for (VImage **pp = &all_images; *pp != NULL; pp = &(*pp)->next)
		if (*pp == img) {
			*pp = img->next;
			break;
		}
	img->owner->image_bytes -= img->len;
	free (img->data);
	free (img);
}

static void
mark_slots (const VCell *c, size_t n, bool *used)
{
	for (size_t i = 0; i < n; i++)
		if ((c[i].attr.flags & VATTR_IMAGE) && !(c[i].attr.flags & VATTR_PLACEHOLDER))
			used[SLOT (c[i].cp)] = true;
}

static bool
image_placed (const VTerm *t, const VImage *img)
{
	for (int s = 0; s < NSLOTS; s++)
		if (t->slots[s].img == img)
			return true;
	return false;
}

/* Free the slots no cell shows, and the images no slot shows that
   cannot be placed again, but for `keep'. */
static void
collect (VTerm *t, const VImage *keep)
{
	bool used[NSLOTS] = { false };
	size_t n = (size_t) t->rows * (size_t) t->cols;
	mark_slots (t->main, n, used);
	mark_slots (t->alt, n, used);
	for (size_t i = 0; i < t->sb_len; i++) {
		const ScrollLine *sl = &t->sb[(t->sb_start + i) % SCROLLBACK_LINES];
		mark_slots (sl->cells, sl->len, used);
	}
	for (int s = 0; s < NSLOTS; s++)
		if (!used[s] && !t->slots[s].virtual)
			t->slots[s].img = NULL;
	VImage *next;
	for (VImage *img = all_images; img != NULL; img = next) {
		next = img->next;
		if (img->owner == t && img != keep && img->id == 0 && !image_placed (t, img))
			image_free (img);
	}
}

/* Blank the cells of pictures of `img', or of any image if NULL. */
static void
unshow (const VTerm *t, VCell *c, size_t n, const VImage *img)
{
	for (size_t i = 0; i < n; i++)
		if ((c[i].attr.flags & VATTR_IMAGE) && !(c[i].attr.flags & VATTR_PLACEHOLDER) &&
		    (img == NULL || t->slots[SLOT (c[i].cp)].img == img)) {
			c[i].cp = ' ';
			c[i].width = 1;
			c[i].attr = default_attr;
		}
}

/* Take `img' off the screens and out of the scrollback, and free it. */
static void
evict (VTerm *t, VImage *img)
{
	size_t n = (size_t) t->rows * (size_t) t->cols;
	unshow (t, t->main, n, img);
	unshow (t, t->alt, n, img);
	for (size_t i = 0; i < t->sb_len; i++) {
		ScrollLine *sl = &t->sb[(t->sb_start + i) % SCROLLBACK_LINES];
		unshow (t, sl->cells, sl->len, img);
	}
	for (int s = 0; s < NSLOTS; s++)
		if (t->slots[s].img == img)
			t->slots[s].img = NULL;
	image_free (img);
}

static VImage *
oldest_image (const VTerm *t, const VImage *keep)
{
	VImage *old = NULL;
	for (VImage *img = all_images; img != NULL; img = img->next)
		if (img->owner == t && img != keep)
			old = img;
	return old;
}

/* Keep `data', of `len' bytes, as a new image of `t'. */
static VImage *
add_image (VTerm *t, unsigned char *data, size_t len, enum ImageFormat format, int raw, bool zlib, long w, long h)
{
	VImage *img = xzalloc (sizeof *img);
	img->owner = t;
	if (++last_serial == 0)
		last_serial = 1;
	img->serial = last_serial;
	img->data = data;
	img->len = len;
	img->format = format;
	img->raw = raw;
	img->zlib = zlib;
	img->w = w;
	img->h = h;
	snprintf (img->label, sizeof img->label, "[image %u: %ldx%ld %s]", ++t->nimages, w, h,
		  raw == 24 ? "RGB" : raw == 32 ? "RGBA" : image_format_name (format));
	img->next = all_images;
	all_images = img;
	t->image_bytes += len;
	collect (t, img);
	VImage *old;
	while (t->image_bytes > MAX_IMAGES && (old = oldest_image (t, img)) != NULL)
		evict (t, old);
	return img;
}

/* A new slot for `img' over `rows' by `cols' cells, or -1. */
static int
new_slot (VTerm *t, VImage *img, int rows, int cols)
{
	for (int pass = 0;; pass++) {
		for (int s = 0; s < NSLOTS; s++)
			if (t->slots[s].img == NULL) {
				t->slots[s] = (VSlot) { img, rows, cols, false, 0 };
				return s;
			}
		VImage *old;
		if (pass == 0)
			collect (t, img);
		else if ((old = oldest_image (t, img)) != NULL)
			evict (t, old);
		else
			return -1;
	}
}

/* The cells needed for `px' pixels, at `cell' to a cell. */
static int
cells_for (double px, int cell)
{
	double n = px / cell;
	long c = (long) MIN (n, MAX_CELLS);
	if (c < n)
		c++;
	return (int) MIN (MAX (c, 1), MAX_CELLS);
}

/* The cells a `w' by `h' image covers, when given `*cols' or `*rows'
   or neither (0): what is not given keeps its shape. */
static void
fit_cells (const VTerm *t, long w, long h, int *cols, int *rows)
{
	if (*cols <= 0 && *rows <= 0) {
		*cols = cells_for ((double) w, t->cell_w);
		*rows = cells_for ((double) h, t->cell_h);
	} else if (*rows <= 0)
		*rows = cells_for ((double) *cols * t->cell_w * h / w, t->cell_h);
	else if (*cols <= 0)
		*cols = cells_for ((double) *rows * t->cell_h * w / h, t->cell_w);
	*cols = MIN (*cols, MAX_CELLS);
	*rows = MIN (*rows, MAX_CELLS);
}

/* Put the cells of `slot' at the cursor. With `move', lines scroll up
   to make room, and the cursor goes after its last row, as in Kitty;
   otherwise what is below the screen is cut off. */
static void
place_cells (VTerm *t, int slot, bool move)
{
	const VSlot *s = &t->slots[slot];
	int x0 = t->cx, y = t->cy;
	t->wrap_pending = false;
	for (int r = 0; r < s->rows; r++) {
		if (r > 0 && move) {
			index_line (t);
			y = t->cy;
		} else if (r > 0 && ++y >= t->rows)
			break;
		int x1 = MIN (x0 + s->cols, t->cols);
		erase (t, y, x0, x1);
		for (int x = x0; x < x1; x++) {
			VCell *c = cell (t, y, x);
			c->cp = (uint32_t) slot << 24 | (uint32_t) r << 12 | (uint32_t) (x - x0);
			c->attr = default_attr;
			c->attr.flags = VATTR_IMAGE;
		}
	}
	if (move) {
		t->cx = x0 + s->cols;
		if (t->cx >= t->cols) {
			t->cx = 0;
			index_line (t);
		}
	}
}

const char *
vterm_show_image (VTerm *t, const unsigned char *data, size_t len)
{
	enum ImageFormat format;
	long w, h;
	if (len > MAX_IMAGE)
		return "the image is too large";
	if (!image_probe (data, len, &format, &w, &h))
		return "not an image of a known format";
	if (w > MAX_SIDE || h > MAX_SIDE)
		return "the image is too large";
	if (t->rows < 2)
		return "the terminal is too small";

	int cols = 0, rows = 0;
	fit_cells (t, w, h, &cols, &rows);
	if (cols > t->cols || rows > t->rows - 1) {
		double scale = MIN ((double) t->cols * t->cell_w / w, (double) (t->rows - 1) * t->cell_h / h);
		cols = MIN (cells_for (w * scale, t->cell_w), t->cols);
		rows = MIN (cells_for (h * scale, t->cell_h), t->rows - 1);
	}
	unsigned char *copy = xmalloc (len);
	memcpy (copy, data, len);
	VImage *img = add_image (t, copy, len, format, 0, false, w, h);
	int slot = new_slot (t, img, rows, cols);
	if (slot < 0)
		return "too many pictures";

	/* Make room above the cursor's line, moving it down if need be,
	   so that the program can go on writing where it was. */
	if (t->cy < rows) {
		scroll_down (t, t->cy, t->rows - 1, rows - t->cy);
		t->cy = rows;
	}
	scroll_up (t, 0, t->cy - 1, rows);
	int cy = t->cy, cx = t->cx;
	bool wrap = t->wrap_pending;
	t->cy -= rows;
	t->cx = 0;
	place_cells (t, slot, false);
	t->cy = cy;
	t->cx = cx;
	t->wrap_pending = wrap;
	return NULL;
}


/* The Kitty graphics protocol, as APC G keys ; data ST. */

static void
kitty_parse (const char *s, const char *end, KittyCmd *k)
{
	memset (k, 0, sizeof *k);
	while (s < end) {
		const char *comma = memchr (s, ',', (size_t) (end - s));
		if (comma == NULL)
			comma = end;
		if (comma - s >= 3 && s[1] == '=') {
			char c = s[2];
			unsigned long n = strtoul (s + 2, NULL, 10);
			switch (s[0]) {
			case 'a': k->a = c; break;
			case 't': k->t = c; break;
			case 'd': k->d = c; break;
			case 'o': k->o = c; break;
			case 'q': k->q = n; break;
			case 'f': k->f = n; break;
			case 's': k->s = n; break;
			case 'v': k->v = n; break;
			case 'c': k->c = n; break;
			case 'r': k->r = n; break;
			case 'i': k->i = n; break;
			case 'I': k->I = n; break;
			case 'm': k->m = n; break;
			case 'C': k->C = n; break;
			case 'S': k->S = n; break;
			case 'O': k->O = n; break;
			case 'U': k->U = n; break;
			case 'p': k->p = n; break;
			default: break;
			}
		}
		s = comma + 1;
	}
}

/* Answer a command, if it gave an id or number and does not ask for
   quiet; `msg' is "OK", or an error such as "ENOENT:no such image". */
static void
kitty_reply (VTerm *t, const KittyCmd *k, uint32_t id, const char *msg)
{
	bool ok = strcmp (msg, "OK") == 0;
	if ((id == 0 && k->I == 0) || k->q >= 2 || (ok && k->q == 1))
		return;
	StrBuf sb;
	sb_init (&sb);
	sb_add (&sb, "\033_G");
	if (id != 0)
		sb_addf (&sb, "i=%lu", (unsigned long) id);
	if (k->I != 0)
		sb_addf (&sb, "%sI=%lu", id != 0 ? "," : "", k->I);
	if (k->p != 0)
		sb_addf (&sb, ",p=%lu", k->p);
	sb_addf (&sb, ";%s\033\\", msg);
	reply (t, sb.s);
	sb_free (&sb);
}

/* Read the image in the file `path', which the program named. A
   temporary file is deleted once read, as the protocol says. */
static unsigned char *
read_image_file (VTerm *t, const char *path, bool temporary, const KittyCmd *k, size_t *len, const char **err)
{
	const char *tmp = getenv ("TMPDIR");
	bool in_tmp = str_has_prefix (path, "/tmp/") || str_has_prefix (path, "/var/tmp/") ||
		(tmp != NULL && tmp[0] == '/' && str_has_prefix (path, tmp));
	if (path[0] != '/' || str_has_prefix (path, "/proc/") || str_has_prefix (path, "/sys/") ||
	    str_has_prefix (path, "/dev/") ||
	    (temporary && (!in_tmp || strstr (path, "tty-graphics-protocol") == NULL)) ||
	    t->graphics_fn == NULL || !t->graphics_fn (path, t->data)) {
		*err = "EPERM:the file may not be read";
		return NULL;
	}
	int fd = open (path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat (fd, &st) != 0 || !S_ISREG (st.st_mode)) {
		if (fd >= 0)
			close (fd);
		*err = "ENOENT:cannot read the file";
		return NULL;
	}
	off_t size = st.st_size > (off_t) k->O ? st.st_size - (off_t) k->O : 0;
	if (k->S > 0 && (off_t) k->S < size)
		size = (off_t) k->S;
	unsigned char *data = NULL;
	if (size > MAX_IMAGE)
		*err = "EFBIG:the image is too large";
	else {
		data = xmalloc ((size_t) size + 1);
		for (*len = 0; *len < (size_t) size;) {
			ssize_t n = pread (fd, data + *len, (size_t) size - *len, (off_t) (k->O + *len));
			if (n <= 0)
				break;
			*len += (size_t) n;
		}
	}
	close (fd);
	if (temporary)
		unlink (path);
	return data;
}

/* The data of a transmission, to free; or NULL, with `*err' set. */
static unsigned char *
kitty_load (VTerm *t, const KittyCmd *k, const char *b64, size_t n, size_t *len, const char **err)
{
	if (k->t == 's') {
		*err = "ENOTSUP:shared memory is not supported";
		return NULL;
	}
	if (k->t != 'd' && k->t != 'f' && k->t != 't') {
		*err = "EINVAL:unknown transmission medium";
		return NULL;
	}
	unsigned char *data = base64_decode (b64, n, len);
	if (data == NULL) {
		*err = "EINVAL:bad base64 data";
		return NULL;
	}
	if (k->t == 'd')
		return data;
	char *path = xstrndup ((const char *) data, *len);
	free (data);
	data = read_image_file (t, path, k->t == 't', k, len, err);
	free (path);
	return data;
}

/* Check the image transmitted; its format and size go to `*format',
   `*w' and `*h'. Returns NULL, or an error. */
static const char *
kitty_check (const KittyCmd *k, const unsigned char *data, size_t len, enum ImageFormat *format, long *w, long *h)
{
	*format = IMAGE_UNKNOWN;
	if (len > MAX_IMAGE)
		return "EFBIG:the image is too large";
	if (k->f == 100) {
		if (k->o == 'z')
			return "ENOTSUP:compressed PNG is not supported";
		if (!image_probe (data, len, format, w, h) || *format != IMAGE_PNG)
			return "EBADPNG:not a PNG image";
	} else if (k->f == 24 || k->f == 32) {
		if (k->s == 0 || k->v == 0)
			return "EINVAL:the width and height are needed";
		if (k->s > MAX_SIDE || k->v > MAX_SIDE)
			return "EINVAL:the image is too large";
		*w = (long) k->s;
		*h = (long) k->v;
		if (k->o != 'z' && len < k->s * k->v * (k->f / 8))
			return "ENODATA:insufficient image data";
	} else
		return "EINVAL:unknown format";
	if (*w > MAX_SIDE || *h > MAX_SIDE)
		return "EINVAL:the image is too large";
	return NULL;
}

/* The newest image of `t' with Kitty id `id', or if 0 number `number'. */
static VImage *
kitty_find (const VTerm *t, unsigned long id, unsigned long number)
{
	for (VImage *img = all_images; img != NULL; img = img->next)
		if (img->owner == t && (id != 0 ? img->id == id : number != 0 && img->number == number))
			return img;
	return NULL;
}

static const char *
kitty_place (VTerm *t, const KittyCmd *k, VImage *img)
{
	int cols = (int) MIN (k->c, MAX_CELLS), rows = (int) MIN (k->r, MAX_CELLS);
	fit_cells (t, img->w, img->h, &cols, &rows);
	if (k->U == 1)
		for (int s = 0; s < NSLOTS; s++)
			if (t->slots[s].img == img && t->slots[s].virtual && t->slots[s].id == k->p) {
				t->slots[s].rows = rows;
				t->slots[s].cols = cols;
				return NULL;
			}
	int slot = new_slot (t, img, rows, cols);
	if (slot < 0)
		return "ENOSPC:too many pictures";
	t->slots[slot].virtual = k->U == 1;
	t->slots[slot].id = (uint32_t) k->p;
	if (!t->slots[slot].virtual)
		place_cells (t, slot, k->C != 1);
	return NULL;
}

/* Delete pictures from the screen, as `d' says; in capitals, the
   images go too, once nothing shows them. */
static void
kitty_delete (VTerm *t, const KittyCmd *k)
{
	char d = k->d != 0 ? k->d : 'a';
	VImage *img = NULL;
	const VCell *c = cell (t, t->cy, t->cx);
	switch (tolower ((unsigned char) d)) {
	case 'a':
		break;
	case 'i':
		img = kitty_find (t, k->i, 0);
		break;
	case 'n':
		img = kitty_find (t, 0, k->I);
		break;
	case 'c':
		if ((c->attr.flags & VATTR_IMAGE) && !(c->attr.flags & VATTR_PLACEHOLDER))
			img = t->slots[SLOT (c->cp)].img;
		break;
	default:
		return;
	}
	if (img == NULL && tolower ((unsigned char) d) != 'a')
		return;
	unshow (t, t->screen, (size_t) t->rows * (size_t) t->cols, img);
	if (img != NULL && (tolower ((unsigned char) d) == 'i' || tolower ((unsigned char) d) == 'n'))
		for (int s = 0; s < NSLOTS; s++)
			if (t->slots[s].img == img && t->slots[s].virtual && (k->p == 0 || t->slots[s].id == k->p))
				t->slots[s].img = NULL;
	if (isupper ((unsigned char) d))
		for (VImage *i = all_images; i != NULL; i = i->next)
			if (i->owner == t && (img == NULL || i == img)) {
				bool virtual = false;
				for (int s = 0; s < NSLOTS; s++)
					if (t->slots[s].img == i && t->slots[s].virtual)
						virtual = true;
				if (!virtual)
					i->id = i->number = 0;
			}
	collect (t, NULL);
}

static void
kitty_run (VTerm *t, const KittyCmd *k, const char *b64, size_t n, bool overflow)
{
	uint32_t id = (uint32_t) k->i;
	const char *err = NULL;
	VImage *img;
	switch (k->a) {
	case 'q':
	case 't':
	case 'T': {
		size_t len = 0;
		unsigned char *data = NULL;
		enum ImageFormat format;
		long w = 0, h = 0;
		if (overflow)
			err = "EFBIG:the image is too large";
		else
			data = kitty_load (t, k, b64, n, &len, &err);
		if (err == NULL)
			err = kitty_check (k, data, len, &format, &w, &h);
		if (err != NULL || k->a == 'q') {
			free (data);
			break;
		}
		img = add_image (t, data, len, format, k->f == 100 ? 0 : (int) k->f, k->o == 'z', w, h);
		if (id == 0 && k->I != 0)
			id = ++t->auto_id | 0x80000000u;
		if (id != 0) {
			VImage *old = kitty_find (t, id, 0);
			if (old != NULL && old != img) {
				old->id = 0;
				for (int s = 0; s < NSLOTS; s++)
					if (t->slots[s].img == old && t->slots[s].virtual)
						t->slots[s].img = NULL;
				collect (t, img);
			}
			img->id = id;
			img->number = (uint32_t) k->I;
		}
		if (k->a == 'T')
			err = kitty_place (t, k, img);
		break;
	}
	case 'p':
		img = kitty_find (t, k->i, k->I);
		if (img == NULL)
			err = "ENOENT:no such image";
		else {
			id = img->id;
			err = kitty_place (t, k, img);
		}
		break;
	case 'd':
		kitty_delete (t, k);
		return;
	default:		/* Animation frames are not shown. */
		return;
	}
	kitty_reply (t, k, id, err != NULL ? err : "OK");
}

static void
apc_dispatch (VTerm *t)
{
	if (t->str_len == 0 || t->str[0] != 'G')
		return;
	t->str[t->str_len] = '\0';
	const char *s = t->str + 1, *end = t->str + t->str_len;
	const char *semi = memchr (s, ';', (size_t) (end - s));
	const char *data = semi != NULL ? semi + 1 : end;
	size_t n = (size_t) (end - data);
	KittyCmd k;
	kitty_parse (s, semi != NULL ? semi : end, &k);

	if (t->kitty_more) {
		/* The next chunk of the data of t->kitty. */
		if (t->str_overflow || t->kitty_data.len + n > MAX_STRING)
			t->kitty_overflow = true;
		else
			sb_addn (&t->kitty_data, data, n);
		if ((t->kitty_more = k.m == 1))
			return;
		kitty_run (t, &t->kitty, t->kitty_data.s != NULL ? t->kitty_data.s : "", t->kitty_data.len,
			   t->kitty_overflow);
		sb_free (&t->kitty_data);
		return;
	}

	if (k.a == 0)
		k.a = 't';
	if (k.t == 0)
		k.t = 'd';
	if (k.f == 0)
		k.f = 32;
	if (k.m == 1 && strchr ("tTqf", k.a) != NULL) {
		t->kitty = k;
		t->kitty_more = true;
		t->kitty_overflow = t->str_overflow;
		sb_free (&t->kitty_data);
		sb_addn (&t->kitty_data, data, n);
		return;
	}
	kitty_run (t, &k, data, n, t->str_overflow);
}


/* iTerm2 inline images, as OSC 1337 ; File = ARGS : data ST. */

/* The cells for an iTerm2 width or height: N (cells), Npx, N% (of
   `screen' cells), or 0 for auto. */
static int
iterm_cells (const char *v, int cell, int screen)
{
	char *end;
	double n = strtod (v, &end);
	if (end == v || !(n > 0))
		return 0;
	if (strcmp (end, "px") == 0)
		return cells_for (n, cell);
	if (strcmp (end, "%") == 0)
		return cells_for (screen * n / 100, 1);
	return cells_for (n, 1);
}

static void
iterm_file (VTerm *t, char *args)
{
	char *colon = strchr (args, ':');
	if (colon == NULL || t->str_overflow)
		return;
	*colon = '\0';
	bool show = false, keep_shape = true;
	const char *width = "", *height = "";
	for (char *a = args, *next; a != NULL; a = next) {
		if ((next = strchr (a, ';')) != NULL)
			*next++ = '\0';
		if (str_has_prefix (a, "inline="))
			show = strcmp (a + 7, "1") == 0;
		else if (str_has_prefix (a, "width="))
			width = a + 6;
		else if (str_has_prefix (a, "height="))
			height = a + 7;
		else if (str_has_prefix (a, "preserveAspectRatio="))
			keep_shape = strcmp (a + 20, "0") != 0;
	}
	if (!show)		/* A file to download: not done. */
		return;
	size_t len;
	unsigned char *data = base64_decode (colon + 1, strlen (colon + 1), &len);
	enum ImageFormat format;
	long w, h;
	if (data == NULL || len > MAX_IMAGE || !image_probe (data, len, &format, &w, &h) ||
	    w > MAX_SIDE || h > MAX_SIDE) {
		free (data);
		return;
	}
	int cols = iterm_cells (width, t->cell_w, t->cols), rows = iterm_cells (height, t->cell_h, t->rows);
	if (keep_shape && cols > 0 && rows > 0) {
		/* The image fits in the box. */
		double scale = MIN ((double) cols * t->cell_w / w, (double) rows * t->cell_h / h);
		cols = cells_for (w * scale, t->cell_w);
		rows = cells_for (h * scale, t->cell_h);
	}
	VImage *img = add_image (t, data, len, format, 0, false, w, h);
	fit_cells (t, w, h, &cols, &rows);
	int slot = new_slot (t, img, rows, cols);
	if (slot >= 0)
		place_cells (t, slot, true);
}

/* The end of an OSC or APC string: let go of a long one's memory. */
static void
str_done (VTerm *t)
{
	if (t->str_cap > 4 * MAX_OSC) {
		free (t->str);
		t->str = NULL;
		t->str_cap = 0;
	}
	t->str_len = 0;
}

static void
str_add (VTerm *t, unsigned char c)
{
	/* Only pictures need long strings. */
	size_t max = t->state == S_APC || (t->str_len >= 5 && memcmp (t->str, "1337;", 5) == 0) ? MAX_STRING : MAX_OSC;
	if (t->str_len + 1 >= max) {
		t->str_overflow = true;
		return;
	}
	if (t->str_len + 2 > t->str_cap) {
		t->str_cap = MAX (t->str_cap * 2, 256);
		t->str = xrealloc (t->str, t->str_cap);
	}
	t->str[t->str_len++] = (char) c;
}

static void
osc_dispatch (VTerm *t)
{
	if (t->str == NULL)
		return;
	t->str[t->str_len] = '\0';
	char *semi = strchr (t->str, ';');
	if (semi == NULL)
		return;
	*semi = '\0';
	long n;
	if (!parse_long (t->str, &n))
		return;
	if (n == 1337 && str_has_prefix (semi + 1, "File="))
		iterm_file (t, semi + 6);
	else if (t->osc_fn != NULL)
		t->osc_fn ((int) n, semi + 1, t->data);
}
static void
start_sequence (VTerm *t, enum ParseState state)
{
	t->state = state;
	t->inter = 0;
	t->private_mark = 0;
	t->nparams = 0;
	t->param_started = false;
	t->str_len = 0;
	t->str_overflow = false;
	memset (t->param_colon, 0, sizeof t->param_colon);
}

static void
control (VTerm *t, unsigned char c)
{
	switch (c) {
	case '\a':
		break;
	case '\b':
		if (t->cx > 0)
			t->cx--;
		t->wrap_pending = false;
		break;
	case '\t':
		while (t->cx < t->cols - 1 && !t->tabs[++t->cx])
			;
		t->wrap_pending = false;
		break;
	case '\n':
	case '\v':
	case '\f':
		index_line (t);
		t->wrap_pending = false;
		break;
	case '\r':
		t->cx = 0;
		t->wrap_pending = false;
		break;
	case 016:		/* SO */
		t->shift_out = true;
		break;
	case 017:		/* SI */
		t->shift_out = false;
		break;
	default:
		break;
	}
}

static void
feed_byte (VTerm *t, unsigned char c)
{
	/* Strings run to BEL or ST, and swallow everything else. */
	switch (t->state) {
	case S_OSC:
		if (c == '\a') {
			t->state = S_GROUND;
			osc_dispatch (t);
			str_done (t);
		} else if (c == 033)
			t->state = S_OSC_ESC;
		else
			str_add (t, c);
		return;
	case S_OSC_ESC:
		if (c == '\\') {
			t->state = S_GROUND;
			osc_dispatch (t);
			str_done (t);
		} else {
			start_sequence (t, S_ESCAPE);
			feed_byte (t, c);
		}
		return;
	case S_STRING:
		if (c == 033)
			t->state = S_STRING_ESC;
		else if (c == '\a')
			t->state = S_GROUND;
		return;
	case S_STRING_ESC:
		t->state = c == '\\' ? S_GROUND : S_STRING;
		return;
	case S_APC:
		if (c == 033)
			t->state = S_APC_ESC;
		else if (c == '\a') {
			t->state = S_GROUND;
			apc_dispatch (t);
			str_done (t);
		} else
			str_add (t, c);
		return;
	case S_APC_ESC:
		if (c == '\\') {
			t->state = S_GROUND;
			apc_dispatch (t);
			str_done (t);
		} else {
			start_sequence (t, S_ESCAPE);
			feed_byte (t, c);
		}
		return;
	default:
		break;
	}

	if (c == 033) {
		t->utf8_len = 0;
		start_sequence (t, S_ESCAPE);
		return;
	}
	if (c == 030 || c == 032) {	/* CAN, SUB: abort the sequence */
		t->state = S_GROUND;
		return;
	}
	if (c < 0x20 || c == 0x7f) {
		if (c != 0x7f)
			control (t, c);
		return;
	}

	switch (t->state) {
	case S_GROUND:
		if (c < 0x80) {
			t->utf8_len = 0;
			put_char (t, c);
		} else if (t->utf8_len == 0) {
			int need = utf8_seq_len (c);
			if (need <= 1)
				put_char (t, UTF8_REPLACEMENT);
			else {
				t->utf8[0] = c;
				t->utf8_len = 1;
				t->utf8_need = need;
			}
		} else if ((c & 0xC0) == 0x80) {
			t->utf8[t->utf8_len++] = c;
			if (t->utf8_len == t->utf8_need) {
				size_t len;
				uint32_t cp = utf8_decode ((const char *) t->utf8, (size_t) t->utf8_len, 0, &len);
				t->utf8_len = 0;
				put_char (t, cp);
			}
		} else {
			t->utf8_len = 0;
			put_char (t, UTF8_REPLACEMENT);
			feed_byte (t, c);
		}
		break;
	case S_ESCAPE:
		if (c >= 0x20 && c <= 0x2f) {
			t->inter = (char) c;
			t->state = S_ESCAPE_INTER;
		} else if (c == '[')
			start_sequence (t, S_CSI);
		else if (c == ']')
			start_sequence (t, S_OSC);
		else if (c == '_')
			start_sequence (t, S_APC);
		else if (c == 'P' || c == 'X' || c == '^')
			t->state = S_STRING;
		else {
			esc_dispatch (t, (char) c);
			t->state = S_GROUND;
		}
		break;
	case S_ESCAPE_INTER:
		if (c >= 0x20 && c <= 0x2f)
			break;
		esc_dispatch (t, (char) c);
		t->state = S_GROUND;
		break;
	case S_CSI:
		if (c >= '0' && c <= '9') {
			if (t->nparams == 0)
				t->nparams = 1;
			if (t->nparams <= MAX_PARAMS) {
				int *p = &t->params[t->nparams - 1];
				if (!t->param_started)
					*p = 0;
				*p = *p > 100000 ? *p : *p * 10 + (c - '0');
			}
			t->param_started = true;
		} else if (c == ';' || c == ':') {
			if (t->nparams == 0) {
				t->nparams = 1;
				t->params[0] = 0;
			}
			if (c == ':' && t->nparams <= MAX_PARAMS)
				t->param_colon[t->nparams - 1] = true;
			if (t->nparams < MAX_PARAMS) {
				t->params[t->nparams++] = 0;
			}
			t->param_started = false;
		} else if (c >= '<' && c <= '?') {
			t->private_mark = (char) c;
		} else if (c >= 0x20 && c <= 0x2f) {
			t->inter = (char) c;
		} else if (c >= 0x40 && c <= 0x7e) {
			if (t->nparams > MAX_PARAMS)
				t->nparams = MAX_PARAMS;
			csi_dispatch (t, (char) c);
			t->state = S_GROUND;
		} else
			t->state = S_GROUND;
		break;
	default:
		t->state = S_GROUND;
		break;
	}
}

void
vterm_write (VTerm *t, const char *s, size_t len)
{
	for (size_t i = 0; i < len; i++)
		feed_byte (t, (unsigned char) s[i]);
}
