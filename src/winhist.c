/* Per-window buffer history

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

/* Each window remembers the buffers it has shown, like a browser tab:
   previous-buffer goes back, next-buffer forward again, and showing a
   new buffer forgets the way forward. A buffer appears at most once in
   a window's history, at the place it was left. Changes are noticed by
   comparing windows before and after each command, so a command that
   shows a buffer only for a moment (such as a picker preview) leaves
   no trace. */

#include "xzile.h"
#include "tui.h"

#define MAX_PLACES 100

/* Buffers that are only shown in passing are not part of history. */
static bool
buffer_is_internal (const Buffer *bp)
{
	if (bp->magit != NULL)
		return magit_buffer_is_transient (bp);
	if (bp->filename != NULL || bp->dired != NULL || bp->shell != NULL || bp->compilation != NULL)
		return false;
	return bp->temporary && strcmp (bp->name, "*scratch*") != 0;
}

static void
places_remove (WinPlaces *ps, size_t i)
{
	marker_free (ps->v[i].pt);
	memmove (ps->v + i, ps->v + i + 1, (ps->n - i - 1) * sizeof (WinPlace));
	ps->n--;
}

static bool
places_have (const WinPlaces *ps, const Buffer *bp)
{
	for (size_t i = 0; i < ps->n; i++)
		if (ps->v[i].pt->bp == bp)
			return true;
	return false;
}

/* Drop places in killed or internal buffers, and in `bp'. */
static void
places_prune (WinPlaces *ps, const Buffer *bp)
{
	for (size_t i = ps->n; i-- > 0;) {
		const Buffer *it = ps->v[i].pt->bp;
		if (it == NULL || it == bp || buffer_is_internal (it))
			places_remove (ps, i);
	}
}

static void
places_push (WinPlaces *ps, Buffer *bp, size_t o, size_t topdelta)
{
	places_prune (ps, bp);
	if (ps->n == MAX_PLACES)
		places_remove (ps, 0);
	if (ps->n == ps->cap) {
		ps->cap = ps->cap ? ps->cap * 2 : 8;
		ps->v = xrealloc (ps->v, ps->cap * sizeof (WinPlace));
	}
	Marker *m = xzalloc (sizeof (Marker));
	marker_move (m, bp, MIN (o, buffer_length (bp)));
	ps->v[ps->n++] = (WinPlace) { m, topdelta };
}

static void
places_clear (WinPlaces *ps)
{
	while (ps->n > 0)
		places_remove (ps, ps->n - 1);
}

void
winhist_free (Window *wp)
{
	places_clear (&wp->back);
	places_clear (&wp->fwd);
	free (wp->back.v);
	free (wp->fwd.v);
	wp->back.v = wp->fwd.v = NULL;
	wp->back.cap = wp->fwd.cap = 0;
}

void
winhist_copy (Window *to, const Window *from)
{
	for (size_t i = 0; i < from->back.n; i++)
		if (from->back.v[i].pt->bp != NULL)
			places_push (&to->back, from->back.v[i].pt->bp, from->back.v[i].pt->o, from->back.v[i].topdelta);
	for (size_t i = 0; i < from->fwd.n; i++)
		if (from->fwd.v[i].pt->bp != NULL)
			places_push (&to->fwd, from->fwd.v[i].pt->bp, from->fwd.v[i].pt->o, from->fwd.v[i].topdelta);
}

/* Record that `wp' stopped showing `bp' at `o'. */
static void
record (Window *wp, Buffer *bp, size_t o, size_t topdelta)
{
	if (buffer_is_internal (bp))
		return;
	places_push (&wp->back, bp, o, topdelta);
	places_clear (&wp->fwd);
}


/* Noticing buffer changes around commands. */

typedef struct {
	Window *wp;
	unsigned long id;
	Buffer *bp;
	size_t o, topdelta;
} Snapshot;

static Snapshot *snaps;
static size_t nsnaps, capsnaps;
static bool navigating;

void
winhist_before_command (void)
{
	navigating = false;
	nsnaps = 0;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next) {
		if (nsnaps == capsnaps) {
			capsnaps = capsnaps ? capsnaps * 2 : 8;
			snaps = xrealloc (snaps, capsnaps * sizeof (Snapshot));
		}
		snaps[nsnaps++] = (Snapshot) { wp, wp->id, wp->bp, window_o (wp), wp->topdelta };
	}
}

void
winhist_after_command (void)
{
	if (navigating)
		return;
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		for (size_t i = 0; i < nsnaps; i++) {
			Snapshot *s = &snaps[i];
			if (s->wp == wp && s->id == wp->id && s->bp != wp->bp && buffer_is_live (s->bp))
				record (wp, s->bp, s->o, s->topdelta);
		}
	nsnaps = 0;
}

/* The buffer to show in `wp' instead of `dying', taken from its history,
   or NULL. */
Buffer *
winhist_replacement (Window *wp, const Buffer *dying, size_t *o, size_t *topdelta)
{
	places_prune (&wp->back, dying);
	places_prune (&wp->fwd, dying);
	if (wp->back.n == 0)
		return NULL;
	WinPlace p = wp->back.v[--wp->back.n];
	Buffer *bp = p.pt->bp;
	*o = p.pt->o;
	*topdelta = p.topdelta;
	marker_free (p.pt);
	return bp;
}


/* Moving through history. */

/* A buffer to go back to once the window's history runs out: the most
   recently used one it has not shown. */
static Buffer *
fallback_buffer (const Window *wp, size_t skip)
{
	for (Buffer *bp = head_bp; bp != NULL; bp = bp->next)
		if (bp != wp->bp && !buffer_is_internal (bp) &&
		    !places_have (&wp->back, bp) && !places_have (&wp->fwd, bp) && skip-- == 0)
			return bp;
	return NULL;
}

static void
show_place (Window *wp, Buffer *bp, size_t o, size_t topdelta)
{
	o = MIN (o, buffer_length (bp));
	buffer_switch_to (bp, false);
	buffer_goto_offset (bp, o);
	window_set_top (wp, topdelta == NOPOS ? wp->eheight / 2 : topdelta);
}

/* Go one buffer back (dir < 0) or forward in the current window. */
static bool
step (int dir)
{
	Window *wp = cur_wp;
	WinPlaces *from = dir < 0 ? &wp->back : &wp->fwd, *to = dir < 0 ? &wp->fwd : &wp->back;
	places_prune (from, cur_bp);

	Buffer *bp;
	size_t o, topdelta;
	if (from->n > 0) {
		WinPlace p = from->v[--from->n];
		bp = p.pt->bp;
		o = p.pt->o;
		topdelta = p.topdelta;
		marker_free (p.pt);
	} else if (dir < 0 && (bp = fallback_buffer (wp, 0)) != NULL) {
		o = buffer_pt (bp);
		topdelta = NOPOS;
	} else
		return false;

	if (!buffer_is_internal (cur_bp))
		places_push (to, cur_bp, buffer_pt (cur_bp), wp->topdelta);
	show_place (wp, bp, o, topdelta);
	return true;
}

/* The trail: the window's history drawn as a row of chips, the current
   buffer in the middle, where it was before to the left and where it
   went after to the right, over a track of nodes. LEFT and RIGHT slide
   the whole trail along by one chip. */

#define TRAIL_FALLBACKS 8
#define TRAIL_NAME_COLS 24
#define TRAIL_REACH 32
#define TRAIL_GAP 3

enum { STOP_UNSEEN = -2, STOP_BACK = -1, STOP_NOW = 0, STOP_FWD = 1 };

typedef struct {
	Buffer *bp;
	size_t o;
	int kind;
} Stop;

typedef struct {
	TuiRect bounds;
	int action;		/* Steps a click or the wheel asks for, signed. */
	int64_t opened_at;
	TuiAnim shift;		/* Slide of the whole trail, in columns. */
	int pending_from;	/* Where the new current chip was drawn, or INT_MIN. */
	/* Last frame's chip centres, by offset from the current one. */
	int centres[2 * TRAIL_REACH + 1];
	Buffer *was_current;
	int64_t changed_at;
	int64_t bump_at;
	int bump_dir;
} Trail;

typedef struct {
	int panel, text, acc, border, muted, faint;
	bool colors;
} Ink;

static bool
trail_event (const TuiEvent *ev, void *data)
{
	Trail *t = data;
	if (ev->kind == TUI_PRESS)
		t->action = (int) ev->a;
	else if (ev->kind == TUI_WHEEL)
		t->action = ev->wheel;
	return true;
}

/* The stops, left to right: buffers this window has not shown yet
   (the furthest first), the way back, the current buffer, and the way
   forward. */
static Stop *
trail_stops (Window *wp, size_t *n, size_t *cur)
{
	Buffer *unseen[TRAIL_FALLBACKS];
	size_t nu = 0;
	while (nu < TRAIL_FALLBACKS && (unseen[nu] = fallback_buffer (wp, nu)) != NULL)
		nu++;
	Stop *v = xzalloc ((nu + wp->back.n + 1 + wp->fwd.n) * sizeof (Stop));
	size_t k = 0;
	for (size_t i = nu; i-- > 0;)
		v[k++] = (Stop) { unseen[i], buffer_pt (unseen[i]), STOP_UNSEEN };
	for (size_t i = 0; i < wp->back.n; i++)
		v[k++] = (Stop) { wp->back.v[i].pt->bp, wp->back.v[i].pt->o, STOP_BACK };
	*cur = k;
	v[k++] = (Stop) { cur_bp, buffer_pt (cur_bp), STOP_NOW };
	for (size_t i = wp->fwd.n; i-- > 0;)
		v[k++] = (Stop) { wp->fwd.v[i].pt->bp, wp->fwd.v[i].pt->o, STOP_FWD };
	*n = k;
	return v;
}

/* `name' in at most `cols' columns, cut short with an ellipsis. */
static char *
short_name (const char *name, int cols)
{
	size_t len = strlen (name);
	if (tui_width (name, len) <= cols)
		return xasprintf ("%s", name);
	size_t cut = 0;
	for (size_t i = 1; i <= len; i++)
		if (i == len || (name[i] & 0xc0) != 0x80) {
			if (tui_width (name, i) > cols - 1)
				break;
			cut = i;
		}
	return xasprintf ("%.*s%s", (int) cut, name, tui_unicode () ? "\xe2\x80\xa6" : "~");
}

typedef struct {
	char *name;
	TuiIcon icon;
	int w;
} Chip;

static void
chip_init (Chip *c, const Buffer *bp)
{
	c->name = short_name (bp->name, TRAIL_NAME_COLS);
	c->icon = tui_icon_for_buffer (bp);
	c->w = 2 + tui_width (c->name, strlen (c->name));
	if (*c->icon.glyph)
		c->w += tui_width (c->icon.glyph, strlen (c->icon.glyph)) + 1;
	if (bp->modified)
		c->w += 2;
}

/* Draw a chip: a pill, filled with the accent `now' (0 to 1) of the
   way, for the current buffer; the others fade with their distance. */
static void
paint_chip (Trail *t, int y, int x, const Stop *s, const Chip *c, long off, size_t index, double now,
	    const Ink *ink)
{
	bool u = tui_unicode ();
	TuiKey key = TUI_KEY (0x57, 128 + index);
	bool hot = tui_hovered (key);
	bool unseen = s->kind == STOP_UNSEEN;
	int dist = (int) (off < 0 ? -off : off);
	double reach = dist == 0 ? 1 : 1 - 0.18 * MIN (dist - 1, 3);
	if (unseen)
		reach *= 0.78;
	int base_bg = tui_mix (ink->panel, ink->text, (unseen ? 0.04 : 0.08) + (hot ? 0.08 : 0));
	int now_bg = tui_mix (ink->panel, ink->acc, 0.85);
	int bg = tui_mix (base_bg, now_bg, now);
	int on_now = tui_legible (ink->panel, now_bg, 4.5);
	int fg = tui_mix (tui_mix (ink->panel, ink->text, reach), on_now, now);
	int icon = c->icon.color != TUI_NO_COLOR ? c->icon.color : ink->text;
	icon = tui_mix (tui_mix (ink->panel, icon, reach), on_now, now);
	unsigned flags = (now > 0.5 ? TUI_BOLD : 0) | (hot ? TUI_UNDERLINE : 0);
	if (!ink->colors && off == 0)
		flags |= TUI_REVERSE | TUI_BOLD;
	bool caps = tui_nerd () && ink->colors;

	int n = tui_put_ink (y, x, c->w, caps ? "\xee\x82\xb6" : " ", caps ? bg : fg, caps ? TUI_NO_COLOR : bg,
			     caps ? 0 : flags & ~TUI_UNDERLINE);
	if (*c->icon.glyph) {
		n += tui_put_ink (y, x + n, c->w - n, c->icon.glyph, icon, bg, flags & ~TUI_UNDERLINE);
		n += tui_put_ink (y, x + n, c->w - n, " ", fg, bg, flags & ~TUI_UNDERLINE);
	}
	n += tui_put_ink (y, x + n, c->w - n - 1, c->name, fg, bg, flags);
	if (s->bp->modified) {
		int dot = tui_mix (tui_mix (ink->panel, tui_face_fg (FACE_WARNING), reach), on_now, now);
		n += tui_put_ink (y, x + n, c->w - n - 1, " ", fg, bg, flags & ~TUI_UNDERLINE);
		n += tui_put_ink (y, x + n, c->w - n - 1, u ? "\xe2\x97\x8f" : "*", dot, bg, flags & ~TUI_UNDERLINE);
	}
	tui_put_ink (y, x + n, c->w - n, caps ? "\xee\x82\xb4" : " ", caps ? bg : fg, caps ? TUI_NO_COLOR : bg,
		     caps ? 0 : flags & ~TUI_UNDERLINE);

	TuiRegionSpec spec = { key, trail_event, t, 0, off, 0, TUI_CURSOR_POINTER, true };
	tui_region ((TuiRect) { x, y, c->w, 1 }, &spec);
}

/* The track under the chips: a node under each, joined by a line in
   the accent up to the current buffer, and faint after it; dotted
   where the buffers have not been shown in this window. */
static void
paint_track (int y, int x0, int x1, const Stop *stops, size_t n, size_t cur, const int *centre,
	     size_t first, size_t last, const Ink *ink)
{
	bool u = tui_unicode ();
	size_t j = first;
	for (int x = x0; x < x1; x++) {
		while (j < last && x >= centre[j + 1 - first])
			j++;
		/* The segment that ends at stop `right'. */
		size_t right = x < centre[0] ? first : j + 1;
		if (right == 0 || right >= n)
			continue;
		const char *g;
		int fg;
		if (stops[right - 1].kind == STOP_UNSEEN) {
			g = u ? "\xe2\x94\x88" : ".";
			fg = ink->faint;
		} else if (right <= cur) {
			g = u ? "\xe2\x94\x81" : "-";
			fg = tui_mix (ink->acc, ink->border, MIN (0.2 * (double) (cur - right), 0.7));
		} else {
			g = u ? "\xe2\x94\x80" : "-";
			fg = ink->border;
		}
		tui_put_ink (y, x, 1, g, fg, TUI_NO_COLOR, 0);
	}
	double breath = motion_breath (2400, 0.5);
	for (size_t i = first; i <= last; i++) {
		int x = centre[i - first];
		if (x < x0 || x >= x1)
			continue;
		const char *g;
		int fg;
		size_t dist = i < cur ? cur - i : i - cur;
		switch (stops[i].kind) {
		case STOP_UNSEEN:
			g = u ? "\xe2\x97\x8c" : "o";
			fg = ink->faint;
			break;
		case STOP_BACK:
			g = u ? "\xe2\x97\x8f" : "*";
			fg = tui_mix (ink->acc, ink->border, MIN (0.2 * (double) (dist - 1), 0.7));
			break;
		case STOP_NOW:
			g = u ? "\xe2\x97\x89" : "@";
			fg = tui_mix (ink->acc, ink->text, 0.55 * breath);
			break;
		default:
			g = u ? "\xe2\x97\x8b" : "o";
			fg = tui_mix (ink->border, ink->text, 0.35);
			break;
		}
		tui_put_ink (y, x, 1, g, fg, TUI_NO_COLOR, stops[i].kind == STOP_NOW ? TUI_BOLD : 0);
	}
}

static void
paint_header (int y, int x0, int x1, const Window *wp, const Ink *ink)
{
	bool u = tui_unicode ();
	TuiIcon icon = tui_icon_named ("history");
	int x = x0;
	if (*icon.glyph) {
		x += tui_put_ink (y, x, x1 - x, icon.glyph, icon.color, TUI_NO_COLOR, 0);
		x += tui_put_ink (y, x, x1 - x, " ", ink->text, TUI_NO_COLOR, 0);
	}
	x += tui_put_ink (y, x, x1 - x, "History", ink->text, TUI_NO_COLOR, TUI_BOLD);
	char *pos = xasprintf ("   %zu / %zu", wp->back.n + 1, wp->back.n + 1 + wp->fwd.n);
	x += tui_put_ink (y, x, x1 - x, pos, ink->muted, TUI_NO_COLOR, 0);
	free (pos);

	const char *left = u ? "\xe2\x86\x90" : "<", *right = u ? "\xe2\x86\x92" : ">";
	struct { const char *cap, *label; } hints[] = { { left, " back" }, { right, " forward" }, { "click", " jump" } };
	int widths[3], total = 0;
	for (int i = 0; i < 3; i++) {
		widths[i] = tui_keycap_width (hints[i].cap) + tui_width (hints[i].label, strlen (hints[i].label));
		total += widths[i] + (i ? 2 : 0);
	}
	int shown = 3;
	while (shown > 0 && x1 - total < x + 3) {
		shown--;
		total -= widths[shown] + (shown ? 2 : 0);
	}
	int hx = x1 - total;
	for (int i = 0; i < shown; i++) {
		if (i)
			hx += 2;
		hx += tui_put_keycap (y, hx, x1 - hx, hints[i].cap, false);
		hx += tui_put_ink (y, hx, x1 - hx, hints[i].label, ink->muted, TUI_NO_COLOR, 0);
	}
}

static void
paint_meta (int y, int x0, int x1, Buffer *bp, const Ink *ink)
{
	const char *sep = tui_unicode () ? "  \xc2\xb7  " : "  |  ";
	char *where = bp->remote != NULL ? xasprintf ("ssh:%s", remote_label (bp->remote))
		: bp->dir != NULL ? compact_path (bp->dir) : NULL;
	char *pos = shell_char_mode (bp) ? xasprintf ("Terminal")
		: preview_showing (bp) ? xasprintf ("Media preview")
		: xasprintf ("Ln %zu", buffer_offset_to_line (bp, buffer_pt (bp)) + 1);
	int x = x0;
	if (where != NULL) {
		TuiIcon folder = tui_icon_named (bp->remote != NULL ? "remote" : "folder");
		if (*folder.glyph) {
			x += tui_put_ink (y, x, x1 - x, folder.glyph, tui_mix (ink->panel, folder.color, 0.8), TUI_NO_COLOR, 0);
			x += tui_put_ink (y, x, x1 - x, " ", ink->muted, TUI_NO_COLOR, 0);
		}
		x += tui_put_ink (y, x, x1 - x, where, ink->muted, TUI_NO_COLOR, 0);
		x += tui_put_ink (y, x, x1 - x, sep, ink->faint, TUI_NO_COLOR, 0);
	}
	x += tui_put_ink (y, x, x1 - x, pos, ink->muted, TUI_NO_COLOR, 0);
	x += tui_put_ink (y, x, x1 - x, sep, ink->faint, TUI_NO_COLOR, 0);
	tui_put_ink (y, x, x1 - x, buffer_mode_name (bp), ink->muted, TUI_NO_COLOR, 0);
	free (where);
	free (pos);
}

static int
round_cols (double v)
{
	return (int) (v < 0 ? v - 0.5 : v + 0.5);
}

static void
draw_trail (void *data)
{
	Trail *t = data;
	Window *wp = cur_wp;
	places_prune (&wp->back, cur_bp);
	places_prune (&wp->fwd, cur_bp);
	bool u = tui_unicode ();
	Ink ink;
	ink.colors = term_get_capabilities ()->has_colors;
	ink.panel = tui_face_bg (FACE_TUI_PANEL);
	ink.text = tui_face_fg (FACE_TUI_PANEL);
	ink.acc = tui_legible (tui_face_fg (FACE_TUI_KEY), ink.panel, 3);
	ink.border = tui_face_fg (FACE_TUI_BORDER);
	ink.muted = tui_face_fg (FACE_TUI_MUTED);
	ink.faint = tui_mix (ink.panel, ink.muted, 0.6);

	int w = (int) term_width (), h = (int) term_height ();
	bool compact = w < 64 || h < 16;
	int rows = compact ? 1 : 5;
	size_t cy, cx;
	term_get_cursor (&cy, &cx);
	bool top = !compact && (int) cy >= h - rows - 2;
	int y = compact ? h - 1 : top ? 0 : h - rows - 2;
	t->bounds = (TuiRect) { 0, y, w, rows };
	TuiRegionSpec background = { TUI_KEY (0x57, 0), trail_event, t, 0, 0, 0, TUI_CURSOR_DEFAULT, true };
	tui_region (t->bounds, &background);

	/* A lip of the panel's colour over what is under it. */
	bool lip = !compact && u && ink.colors;
	int lip_y = top ? y + rows - 1 : y;
	TuiRect body = compact ? t->bounds : (TuiRect) { 0, top ? y : y + 1, w, rows - 1 };
	if (lip) {
		for (int x = 0; x < w; x++)
			tui_put_ink (lip_y, x, 1, top ? "\xe2\x96\x94" : "\xe2\x96\x81", ink.panel, TUI_NO_COLOR, 0);
	} else
		body = t->bounds;
	tui_clear (body, FACE_TUI_PANEL);

	int x0 = compact ? 1 : 2, x1 = w - x0;
	int chip_y = compact ? y : body.y + (body.h == rows ? 2 : 1);
	if (!compact) {
		int hy = body.y + (body.h == rows ? 1 : 0);
		paint_header (hy, x0, x1, wp, &ink);
		paint_meta (hy + 3, x0, x1, cur_bp, &ink);
	}

	size_t n, cur;
	Stop *stops = trail_stops (wp, &n, &cur);
	Chip *chips = xzalloc (n * sizeof (Chip));
	int *xs = xzalloc (n * sizeof (int));
	for (size_t i = 0; i < n; i++)
		chip_init (&chips[i], stops[i].bp);

	/* The current chip in the middle, the trail sliding in from where
	   it was before the last step. */
	int home = (x0 + x1) / 2 - chips[cur].w / 2;
	if (t->pending_from != INT_MIN) {
		tui_anim_set (&t->shift, t->pending_from - (home + chips[cur].w / 2));
		t->pending_from = INT_MIN;
	}
	int shift = round_cols (tui_anim_to (&t->shift, 0, 45));
	xs[cur] = home + shift;
	for (size_t i = cur; i-- > 0;)
		xs[i] = xs[i + 1] - TRAIL_GAP - chips[i].w;
	for (size_t i = cur + 1; i < n; i++)
		xs[i] = xs[i - 1] + chips[i - 1].w + TRAIL_GAP;

	/* What fits, leaving room for a count of what does not. */
	int lo = x0, hi = x1;
	size_t first = 0, last = n - 1;
	for (int pass = 0; pass < 2; pass++) {
		first = cur;
		while (first > 0 && xs[first - 1] >= lo)
			first--;
		last = cur;
		while (last + 1 < n && xs[last + 1] + chips[last + 1].w <= hi)
			last++;
		char more[32];
		lo = x0 + (first > 0 ? snprintf (more, sizeof more, "+%zu  ", first) + 2 : 0);
		hi = x1 - (last + 1 < n ? snprintf (more, sizeof more, "  +%zu", n - 1 - last) + 2 : 0);
	}

	double now = tui_ease_out (motion_progress (t->changed_at, 200));
	double bump = motion_progress (t->bump_at, 220);
	int bump_dx = bump < 1 && (int) (bump * 4) % 2 == 0 ? t->bump_dir : 0;
	int *centre = xzalloc ((last - first + 1) * sizeof (int));
	for (int i = 0; i < 2 * TRAIL_REACH + 1; i++)
		t->centres[i] = INT_MIN;
	for (size_t i = first; i <= last; i++) {
		int x = xs[i] + (i == cur ? bump_dx : 0);
		centre[i - first] = x + chips[i].w / 2;
		long off = (long) i - (long) cur;
		if (off >= -TRAIL_REACH && off <= TRAIL_REACH)
			t->centres[off + TRAIL_REACH] = centre[i - first];
		double fill = stops[i].bp == cur_bp ? now : stops[i].bp == t->was_current ? 1 - now : 0;
		paint_chip (t, chip_y, x, &stops[i], &chips[i], off, i, fill, &ink);
		if (i < last && xs[i] + chips[i].w + 1 < x1)
			tui_put_ink (chip_y, xs[i] + chips[i].w + 1, 1, u ? "\xc2\xb7" : ".", ink.faint, TUI_NO_COLOR, 0);
	}
	if (!compact)
		paint_track (chip_y + 1, x0, x1, stops, n, cur, centre, first, last, &ink);

	/* Fade the ends into the panel. */
	for (int x = x0; x < x1; x++) {
		int edge = MIN (x - lo, hi - 1 - x);
		if (edge < 8)
			tui_tint ((TuiRect) { x, chip_y, 1, compact ? 1 : 2 }, ink.panel, ink.panel,
				  0.85 * (8 - MAX (edge, 0)) / 8.0);
	}
	char more[32];
	if (first > 0) {
		snprintf (more, sizeof more, "%s +%zu", u ? "\xe2\x80\xb9" : "<", first);
		tui_put_ink (chip_y, x0, lo - x0, more, ink.muted, TUI_NO_COLOR, 0);
	}
	if (last + 1 < n) {
		snprintf (more, sizeof more, "+%zu %s", n - 1 - last, u ? "\xe2\x80\xba" : ">");
		int mw = tui_width (more, strlen (more));
		tui_put_ink (chip_y, x1 - mw, mw, more, ink.muted, TUI_NO_COLOR, 0);
	}

	double open = tui_ease_out (motion_progress (t->opened_at, 180));
	if (open < 1) {
		int under = tui_face_bg (FACE_DEFAULT);
		tui_tint (t->bounds, under, under, 1 - open);
	}

	for (size_t i = 0; i < n; i++)
		free (chips[i].name);
	free (chips);
	free (xs);
	free (centre);
	free (stops);
	term_move (cy, cx);
}

/* Take `steps' steps (signed), as far as history goes; the trail
   slides from where the chip arrived at was. */
static void
trail_move (Trail *t, int steps)
{
	int dir = steps < 0 ? -1 : 1, want = steps < 0 ? -steps : steps, moved = 0;
	Buffer *was = cur_bp;
	while (moved < want && step (dir))
		moved++;
	if (moved > 0) {
		int off = dir * moved;
		t->pending_from = off <= TRAIL_REACH ? t->centres[off + TRAIL_REACH] : INT_MIN;
		t->was_current = was;
		t->changed_at = motion_now ();
	}
	if (moved < want) {
		ding ();
		t->bump_at = motion_now ();
		t->bump_dir = dir;
	}
}

/* Move through history, then keep moving with bare LEFT and RIGHT
   until another key is pressed. */
static bool
navigate (long n, int dir)
{
	navigating = true;
	if (n < 0) {
		n = -n;
		dir = -dir;
	}
	bool moved = false;
	while (n-- > 0 && step (dir))
		moved = true;
	if (!moved) {
		minibuf_error (dir < 0 ? "No previous buffer in this window" : "No next buffer in this window");
		return false;
	}

	Trail trail = { .pending_from = INT_MIN, .opened_at = motion_now () };
	for (int i = 0; i < 2 * TRAIL_REACH + 1; i++)
		trail.centres[i] = INT_MIN;
	tui_overlay_push (draw_trail, &trail);
	for (;;) {
		Keystroke key = getkey (GETKEY_DEFAULT);
		size_t y, x;
		if (KBD_IS_MOUSE (key) && term_mouse_position (&y, &x) &&
		    (tui_captured () || (y >= (size_t) trail.bounds.y && y < (size_t) (trail.bounds.y + trail.bounds.h)))) {
			trail.action = 0;
			if (!tui_dispatch_mouse (key) || key == KBD_UP_MOUSE_1 || key == KBD_DRAG_MOUSE_1)
				continue;
			if (trail.action != 0)
				trail_move (&trail, trail.action);
			continue;
		}
		if (key == KBD_LEFT || key == KBD_RIGHT) {
			trail_move (&trail, key == KBD_LEFT ? -1 : 1);
			continue;
		}
		if (key != KBD_NOKEY)
			ungetkey (key);
		break;
	}
	tui_overlay_pop (draw_trail, &trail);
	tui_forget (&trail);
	/* A queued click can dispatch before getkey triggers another frame. */
	if (trail.bounds.h)
		term_redisplay ();
	buffer_make_recent (cur_bp);
	return true;
}
static bool
F_previous_buffer (long uniarg, Args *args)
{
	(void) args;
	return navigate (uniarg, -1);
}

static bool
F_next_buffer (long uniarg, Args *args)
{
	(void) args;
	return navigate (uniarg, 1);
}

void
winhist_init (void)
{
	lisp_func_new ("previous-buffer", F_previous_buffer, true,
		       "Go back to the buffer this window showed before, where it was left.\n"
		       "Once the window's history runs out, go to buffers it has not shown,\n"
		       "most recently used first. Afterwards a trail of the window's buffers\n"
		       "shows at the bottom of the screen, and LEFT and RIGHT keep moving back\n"
		       "and forward along it. Click a buffer in the trail to jump straight\n"
		       "there, or scroll over it to step.");

	lisp_func_new ("next-buffer", F_next_buffer, true,
		       "Go forward again to the buffer `previous-buffer' left in this window.\n"
		       "Afterwards LEFT and RIGHT keep moving along the trail of the window's\n"
		       "buffers, and clicking a buffer in it jumps there.");
}
