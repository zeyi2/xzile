/* Pictures in terminal buffers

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

/* The pictures that programs in terminal buffers show (see vterm.c)
   are drawn by xzile-gui itself (termimg_backend, in gui_preview.c):
   termimg_scan gives it the cells of the screen that show each one,
   which it draws over, scaled to the cells of the whole picture, but
   not where something else, such as a menu, is drawn over them.

   In a terminal, they are shown again by the terminal xzile runs in,
   with its own graphics protocol, as terminals in tmux-like programs
   do:

   - Kitty (also Ghostty and WezTerm): each image is sent once, and
     placed under the text of its cells, cut to the part of it in the
     window; a placement is moved, or deleted, when its cells move or
     go. The image is deleted once nothing shows it.
   - iTerm2: an image is part of the text, so it is drawn again
     whenever its cells are, and only when all of it is in the window.

   shell_draw finds the pictures in each window (termimg_scan) and
   draws their cells as blank pictures (term_add_picture); term_refresh
   then shows them (termimg_prepare, termimg_finish), but not where
   something else, such as a menu, is drawn over them. Pictures that
   cannot be shown are drawn as text, "[image N: WxH FORMAT]". */

#include "xzile.h"
#include "screen.h"
#include "../modes/preview.h"

typedef struct {
	int proto;
	VImageCell ic;		/* The image, and the size of the picture. */
	size_t y, x;		/* The screen cell of the top left corner. */
	int row, col;		/* Its cell in the picture. */
	int rows, cols;		/* The cells shown. */
	unsigned id;		/* Among the image's placements, from 1. */
} Placement;

typedef struct {
	Placement *v;
	size_t n, cap;
} Placements;

/* Wanted by the windows drawn last; shown, after the next filter. */
static Placements wanted, next, shown;
static uint32_t *uploaded;	/* Kitty images on the terminal. */
static size_t nuploaded, uploaded_cap;
static bool kitty_sent;

/* The pictures of the window scanned last. */
typedef struct {
	VImageCell ic;
	int oy, ox;		/* Where its top left cell would be. */
	int r0, c0, r1, c1;	/* Its cells in the window, inclusive. */
	bool shown;
} Group;

static Group *groups;
static size_t ngroups, groups_cap;
static const VTerm *groups_vt;

const TermImgBackend *termimg_backend;

static void
push (Placements *ps, const Placement *p)
{
	if (ps->n == ps->cap) {
		ps->cap = MAX (ps->cap * 2, 8);
		ps->v = xrealloc (ps->v, ps->cap * sizeof *ps->v);
	}
	ps->v[ps->n++] = *p;
}

int
termimg_protocol (void)
{
	const TerminalCapabilities *caps = term_get_capabilities ();
	const char *v = get_variable ("terminal-graphics");
	if (caps->gui || str_eq (v, "nil"))
		return TERM_GRAPHICS_NONE;
	if (str_eq (v, "kitty"))
		return TERM_GRAPHICS_KITTY;
	if (str_eq (v, "iterm2"))
		return TERM_GRAPHICS_ITERM2;
	return caps->graphics;
}

static bool
can_show (int proto, const VImageCell *ic)
{
	if (proto == TERM_GRAPHICS_KITTY)
		return ic->format == IMAGE_PNG || ic->raw != 0;
	if (proto == TERM_GRAPHICS_ITERM2)
		return ic->format == IMAGE_PNG || ic->format == IMAGE_JPEG || ic->format == IMAGE_GIF;
	return false;
}

void
termimg_begin_frame (void)
{
	wanted.n = 0;
	if (termimg_backend != NULL)
		termimg_backend->clear ();
}

static Group *
find_group (const VImageCell *ic, int y, int x)
{
	for (size_t i = 0; i < ngroups; i++) {
		Group *g = &groups[i];
		if (g->ic.serial == ic->serial && g->ic.rows == ic->rows && g->ic.cols == ic->cols &&
		    g->oy == y - ic->row && g->ox == x - ic->col)
			return g;
	}
	return NULL;
}

/* Whether all the cells of `g' in the window are its own, as they are
   unless the program wrote over some. */
static bool
whole (const VTerm *vt, const Group *g)
{
	for (int y = g->r0; y <= g->r1; y++)
		for (int x = g->c0; x <= g->c1; x++) {
			VImageCell ic;
			if (!vterm_image_cell (vt, vterm_view_cell (vt, g->oy + y, g->ox + x), &ic) ||
			    ic.serial != g->ic.serial || ic.row != y || ic.col != x)
				return false;
		}
	return true;
}

/* Whether the cell at `y', `x' of the window is the cell of `g' that
   its place in the picture says. */
static bool
own_cell (const VTerm *vt, const Group *g, int y, int x)
{
	VImageCell ic;
	return vterm_image_cell (vt, vterm_view_cell (vt, y, x), &ic) && ic.serial == g->ic.serial &&
		ic.rows == g->ic.rows && ic.cols == g->ic.cols && ic.row == y - g->oy && ic.col == x - g->ox;
}

/* Give xzile-gui the runs of cells of each row that show `g'. Cells the
   program wrote over, or another picture covers, are left out. */
static void
place_runs (const VTerm *vt, const Group *g, size_t top, size_t left)
{
	for (int r = g->r0; r <= g->r1; r++) {
		int y = g->oy + r;
		for (int c = g->c0; c <= g->c1;) {
			int x = g->ox + c;
			if (!own_cell (vt, g, y, x)) {
				c++;
				continue;
			}
			int end = c + 1;
			while (end <= g->c1 && own_cell (vt, g, y, g->ox + end))
				end++;
			termimg_backend->place (&g->ic, (long) top + g->oy, (long) left + g->ox, top + (size_t) y,
						left + (size_t) x, left + (size_t) (g->ox + end));
			c = end;
		}
	}
}

void
termimg_scan (const VTerm *vt, size_t top, size_t left, int rows, int cols)
{
	int proto = termimg_protocol ();
	groups_vt = vt;
	ngroups = 0;
	if (proto == TERM_GRAPHICS_NONE && termimg_backend == NULL)
		return;
	for (int y = 0; y < rows; y++)
		for (int x = 0; x < cols; x++) {
			VImageCell ic;
			if (!vterm_image_cell (vt, vterm_view_cell (vt, y, x), &ic))
				continue;
			Group *g = find_group (&ic, y, x);
			if (g == NULL) {
				if (ngroups == groups_cap) {
					groups_cap = MAX (groups_cap * 2, 8);
					groups = xrealloc (groups, groups_cap * sizeof *groups);
				}
				g = &groups[ngroups++];
				*g = (Group) { ic, y - ic.row, x - ic.col, ic.row, ic.col, ic.row, ic.col, false };
			}
			g->r0 = MIN (g->r0, ic.row);
			g->c0 = MIN (g->c0, ic.col);
			g->r1 = MAX (g->r1, ic.row);
			g->c1 = MAX (g->c1, ic.col);
		}

	for (size_t i = 0; i < ngroups; i++) {
		Group *g = &groups[i];
		if (termimg_backend != NULL) {
			g->shown = termimg_backend->can_draw (&g->ic);
			if (g->shown)
				place_runs (vt, g, top, left);
			continue;
		}
		bool all = g->r0 == 0 && g->c0 == 0 && g->r1 == g->ic.rows - 1 && g->c1 == g->ic.cols - 1;
		g->shown = can_show (proto, &g->ic) && (proto == TERM_GRAPHICS_KITTY || all) && whole (vt, g);
		if (!g->shown)
			continue;
		Placement p = { proto, g->ic, top + (size_t) (g->oy + g->r0), left + (size_t) (g->ox + g->c0),
				g->r0, g->c0, g->r1 - g->r0 + 1, g->c1 - g->c0 + 1, 1 };
		for (size_t j = 0; j < wanted.n; j++)
			if (wanted.v[j].ic.serial == p.ic.serial)
				p.id = MAX (p.id, wanted.v[j].id + 1);
		push (&wanted, &p);
	}
}

bool
termimg_shown (const VTerm *vt, int y, int x)
{
	VImageCell ic;
	if (vt != groups_vt || !vterm_image_cell (vt, vterm_view_cell (vt, y, x), &ic))
		return false;
	const Group *g = find_group (&ic, y, x);
	return g != NULL && g->shown;
}

static bool
same (const Placement *a, const Placement *b)
{
	return a->proto == b->proto && a->ic.serial == b->ic.serial && a->id == b->id && a->y == b->y &&
		a->x == b->x && a->row == b->row && a->col == b->col && a->rows == b->rows && a->cols == b->cols &&
		a->ic.rows == b->ic.rows && a->ic.cols == b->ic.cols;
}

static const Placement *
find_same (const Placements *ps, const Placement *p)
{
	for (size_t i = 0; i < ps->n; i++)
		if (same (&ps->v[i], p))
			return &ps->v[i];
	return NULL;
}

/* Whether the screen shows something else over `p'. */
static bool
covered (const Placement *p)
{
	if (p->y + (size_t) p->rows > scr_rows || p->x + (size_t) p->cols > scr_cols)
		return true;
	for (size_t y = p->y; y < p->y + (size_t) p->rows; y++)
		for (size_t x = p->x; x < p->x + (size_t) p->cols; x++)
			if (!(scr_cells[y * scr_cols + x].attr.flags & ATTR_PICTURE))
				return true;
	return false;
}

void
termimg_prepare (bool cleared, void (*invalidate) (size_t y, size_t x, size_t rows, size_t cols))
{
	if (cleared) {
		/* Clearing the screen has deleted Kitty's placements, and
		   the images they showed. */
		shown.n = 0;
		nuploaded = 0;
	}
	next.n = 0;
	for (size_t i = 0; i < wanted.n; i++) {
		const Placement *p = &wanted.v[i];
		size_t len;
		/* iTerm2 would scroll the screen for one on the last line. */
		if (!covered (p) && vterm_image_data (p->ic.serial, &len) != NULL &&
		    !(p->proto == TERM_GRAPHICS_ITERM2 && p->y + (size_t) p->rows >= scr_rows))
			push (&next, p);
	}
	for (size_t i = 0; i < shown.n; i++) {
		const Placement *p = &shown.v[i];
		if (p->proto == TERM_GRAPHICS_ITERM2 && find_same (&next, p) == NULL)
			invalidate (p->y, p->x, (size_t) p->rows, (size_t) p->cols);
	}
}

static bool
is_uploaded (uint32_t serial)
{
	for (size_t i = 0; i < nuploaded; i++)
		if (uploaded[i] == serial)
			return true;
	return false;
}

static void
upload (StrBuf *sb, const Placement *p, const unsigned char *data, size_t len)
{
	enum { CHUNK = 4096 };
	StrBuf b64;
	sb_init (&b64);
	sb_add_base64 (&b64, data, len);
	for (size_t i = 0; i == 0 || i < b64.len; i += CHUNK) {
		int more = i + CHUNK < b64.len;
		if (i == 0 && p->ic.raw != 0)
			sb_addf (sb, "\033_Ga=t,i=%lu,f=%d,s=%ld,v=%ld%s,q=2,m=%d;", (unsigned long) p->ic.serial, p->ic.raw,
				 p->ic.width, p->ic.height, p->ic.zlib ? ",o=z" : "", more);
		else if (i == 0)
			sb_addf (sb, "\033_Ga=t,i=%lu,f=100,q=2,m=%d;", (unsigned long) p->ic.serial, more);
		else
			sb_addf (sb, "\033_Gm=%d,q=2;", more);
		if (b64.len > 0)
			sb_addn (sb, b64.s + i, MIN ((size_t) CHUNK, b64.len - i));
		sb_add (sb, "\033\\");
	}
	sb_free (&b64);
	if (nuploaded == uploaded_cap) {
		uploaded_cap = MAX (uploaded_cap * 2, 8);
		uploaded = xrealloc (uploaded, uploaded_cap * sizeof *uploaded);
	}
	uploaded[nuploaded++] = p->ic.serial;
	kitty_sent = true;
}

static void
show (StrBuf *sb, const Placement *p)
{
	size_t len;
	const unsigned char *data = vterm_image_data (p->ic.serial, &len);
	if (p->proto == TERM_GRAPHICS_KITTY) {
		if (!is_uploaded (p->ic.serial))
			upload (sb, p, data, len);
		/* The part of the image in the cells shown. */
		long x = p->col * p->ic.width / p->ic.cols, y = p->row * p->ic.height / p->ic.rows;
		long w = (p->col + p->cols) * p->ic.width / p->ic.cols - x;
		long h = (p->row + p->rows) * p->ic.height / p->ic.rows - y;
		/* Under the text, and under cells that have a background. */
		sb_addf (sb, "\033[%zu;%zuH\033_Ga=p,i=%lu,p=%u,x=%ld,y=%ld,w=%ld,h=%ld,c=%d,r=%d,C=1,q=2,z=-1073741825\033\\",
			 p->y + 1, p->x + 1, (unsigned long) p->ic.serial, p->id, x, y, MAX (w, 1), MAX (h, 1),
			 p->cols, p->rows);
	} else {
		sb_addf (sb, "\033[%zu;%zuH\033]1337;File=inline=1;size=%zu;width=%d;height=%d;preserveAspectRatio=0:",
			 p->y + 1, p->x + 1, len, p->cols, p->rows);
		sb_add_base64 (sb, data, len);
		sb_add (sb, "\a");
	}
}

void
termimg_finish (StrBuf *sb)
{
	for (size_t i = 0; i < shown.n; i++) {
		const Placement *p = &shown.v[i];
		bool kept = false;
		for (size_t j = 0; j < next.n && !kept; j++)
			kept = next.v[j].proto == p->proto && next.v[j].ic.serial == p->ic.serial && next.v[j].id == p->id;
		/* One that is kept is moved by placing it again. */
		if (p->proto == TERM_GRAPHICS_KITTY && !kept)
			sb_addf (sb, "\033_Ga=d,d=i,i=%lu,p=%u,q=2\033\\", (unsigned long) p->ic.serial, p->id);
	}
	for (size_t i = 0; i < next.n; i++)
		if (find_same (&shown, &next.v[i]) == NULL)
			show (sb, &next.v[i]);
	for (size_t i = 0; i < nuploaded;) {
		bool used = false;
		for (size_t j = 0; j < next.n && !used; j++)
			used = next.v[j].proto == TERM_GRAPHICS_KITTY && next.v[j].ic.serial == uploaded[i];
		if (used)
			i++;
		else {
			sb_addf (sb, "\033_Ga=d,d=I,i=%lu,q=2\033\\", (unsigned long) uploaded[i]);
			uploaded[i] = uploaded[--nuploaded];
		}
	}
	Placements t = shown;
	shown = next;
	next = t;
}

bool
termimg_kitty_used (void)
{
	return kitty_sent;
}
