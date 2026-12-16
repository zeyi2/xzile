/* The startup screen: a dotted orb to play with, and a welcome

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

/* A sphere is drawn in dots, one to a cell, from the faintest (".")
   to the fullest ("●"): lit from the upper left, with a pattern on it
   that turns slowly. It answers the mouse. A click blooms where it
   lands and sends a ring across the surface; clicks in quick
   succession charge it, so that it swells, until it bursts into
   specks that fly out over the window, and grows back from a seed.

   The welcome beside it is the buffer's text. The orb turns only
   while XZile is awake (see motion.c), so an idle splash costs
   nothing. */

#include "xzile.h"
#include "screen.h"
#include "tui.h"

#define SPLASH_NAME "*" PACKAGE_NAME "*"
#define FRAME_MS 60
#define CLICK_MS 700
#define BURST_CHARGE 7.0
#define BURST_MS 1200
#define REGROW_MS 2400
#define SPECKS 220

enum { MUTED, KEY, TITLE };

typedef struct {
	const char *text;
	int style;
} Seg;

/* The welcome, a line to a NULL-ended row of segments. */
static const Seg welcome[][6] = {
	{ { "Welcome to " PACKAGE_NAME, TITLE }, { NULL, 0 } },
	{ { "C-x C-f", KEY }, { " to open a file \xc2\xb7 ", MUTED }, { "M-x", KEY }, { " for commands", MUTED },
	  { NULL, 0 } },
	{ { NULL, 0 } },
	{ { PACKAGE_NAME " " VERSION " \xc2\xb7 free software, with no warranty", MUTED }, { NULL, 0 } },
};
#define NLINES ((int) (sizeof welcome / sizeof welcome[0]))

static Buffer *splash_bp;

/* The orb's state, between frames. */
static struct {
	double spin;		/* Seconds of turning. */
	int64_t spun_at;
	double charge;
	int64_t charged_at;
	int64_t click_at;
	double click_x, click_y;	/* On the unit disc. */
	int64_t burst_at;	/* -1 if not bursting or growing back. */
	unsigned seed;
	TuiAnim swell;
	/* Where it was last drawn, for clicks. */
	double cx, cy, rx, ry;
} orb = { 0, -1, 0, 0, -1, 0, 0, -1, 1, { 0, 0, false }, 0, 0, 0, 0 };

void
splash_fill (Buffer *bp)
{
	for (int i = 0; i < NLINES; i++) {
		for (const Seg *s = welcome[i]; s->text != NULL; s++)
			bprintf ("%s", s->text);
		bprintf ("\n");
	}
	splash_bp = bp;
	motion_poke ();
}

bool
splash_showing (const Window *wp)
{
	return wp != NULL && splash_bp != NULL && wp->bp == splash_bp && buffer_is_live (splash_bp)
		&& strcmp (splash_bp->name, SPLASH_NAME) == 0;
}

/*--------------------------------------------------------------------------
 * Maths, with no maths library.
 *--------------------------------------------------------------------------*/

#define SINES 1024
static float sines[SINES + 1];
static bool sines_ready;

static void
fill_sines (void)
{
	const double pi = 3.14159265358979;
	for (int i = 0; i <= SINES; i++) {
		double x = 2 * pi * i / SINES - pi, term = x, sum = x;
		for (int n = 1; n < 12; n++) {
			term *= -x * x / ((2 * n) * (2 * n + 1));
			sum += term;
		}
		/* sin (x + pi) = -sin (x). */
		sines[(i + SINES / 2) % SINES] = (float) sum;
	}
	sines[SINES] = sines[0];
	sines_ready = true;
}

static double
wave (double x)
{
	double u = x * (SINES / 6.283185307179586);
	long k = (long) u;
	if (u < k)
		k--;
	double frac = u - k;
	int i = (int) (k & (SINES - 1));
	return sines[i] + (sines[i + 1] - sines[i]) * frac;
}

static double
root (double v)
{
	if (v <= 0)
		return 0;
	double r = v > 1 ? v : 1;
	for (int i = 0; i < 7; i++)
		r = 0.5 * (r + v / r);
	return r;
}

/* e^-x, for x >= 0. */
static double
fade (double x)
{
	return 1 / (1 + x + x * x / 2 + x * x * x / 6);
}

static double
clamp01 (double v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

/* A number from 0 to 1, fixed by `n' and `seed'. */
static double
seeded_unit (unsigned n, unsigned seed)
{
	uint32_t h = n * 2654435761u ^ seed * 2246822519u;
	h ^= h >> 15;
	h *= 2246822519u;
	h ^= h >> 13;
	h *= 3266489917u;
	h ^= h >> 16;
	return (h & 0xffffff) / (double) 0x1000000;
}

/*--------------------------------------------------------------------------
 * The orb.
 *--------------------------------------------------------------------------*/

static double
charge_now (int64_t now)
{
	double c = orb.charge - (double) (now - orb.charged_at) / 1000 * 1.0;
	return c > 0 ? c : 0;
}

static bool
orb_event (const TuiEvent *ev, void *data)
{
	(void) data;
	if (ev->kind != TUI_PRESS)
		return ev->kind != TUI_WHEEL;
	double dx = (ev->rect.x + ev->x + 0.5 - orb.cx) / orb.rx, dy = (ev->rect.y + ev->y + 0.5 - orb.cy) / orb.ry;
	/* The splash takes every press, so that a miss does not move point
	   in the buffer underneath. */
	if (orb.burst_at >= 0 || dx * dx + dy * dy > 1.1)
		return true;
	int64_t now = motion_now ();
	orb.charge = charge_now (now) + 1;
	orb.charged_at = now;
	orb.click_at = now;
	orb.click_x = dx;
	orb.click_y = dy;
	if (orb.charge >= BURST_CHARGE) {
		orb.burst_at = now;
		orb.charge = 0;
		orb.seed++;
	}
	motion_poke ();
	motion_want (0);
	return true;
}

typedef struct {
	int fg[5];
	bool colors, uni;
	const char *dots[5];
} Ink;

static void
put_dot (int y, int x, const Ink *ink, double b)
{
	int level = b < 0.12 ? 0 : b < 0.26 ? 1 : b < 0.42 ? 2 : b < 0.64 ? 3 : 4;
	tui_put_ink (y, x, 1, ink->dots[level], ink->fg[level], TUI_NO_COLOR, level == 4 ? TUI_BOLD : 0);
}

/* The orb, `scale' of its size, centred on `cx', `cy', `r' rows in
   radius (twice as many columns, as cells are tall), in `clip'. */
static void
paint_orb (double cx, double cy, double r, double scale, double t, int64_t now, TuiRect clip, const Ink *ink)
{
	double rx = 2 * r * scale, ry = r * scale;
	orb.cx = cx;
	orb.cy = cy;
	orb.rx = rx;
	orb.ry = ry;
	if (ry < 0.5)
		return;
	double click = orb.click_at >= 0 ? motion_progress (orb.click_at, CLICK_MS) : 1;
	double ca = wave (t * 0.35 + 1.5707963), sa = wave (t * 0.35);
	for (int y = (int) (cy - ry) - 1; y <= (int) (cy + ry) + 1; y++) {
		if (y < clip.y || y >= clip.y + clip.h)
			continue;
		for (int x = (int) (cx - rx) - 1; x <= (int) (cx + rx) + 1; x++) {
			if (x < clip.x || x >= clip.x + clip.w)
				continue;
			double nx = (x + 0.5 - cx) / rx, ny = (y + 0.5 - cy) / ry;
			double d2 = nx * nx + ny * ny;
			if (d2 > 1)
				continue;
			double nz = root (1 - d2);
			/* Light from the upper left, towards the viewer. */
			double light = -0.45 * nx - 0.55 * ny + 0.7 * nz;
			light = light > 0 ? light : 0;
			/* The pattern, on the turning sphere. */
			double px = nx * ca + nz * sa, pz = nz * ca - nx * sa;
			double bands = wave (ny * 7 + wave (px * 3 + t * 0.2) * 1.2);
			double blobs = wave (px * 4.5 + pz * 2) * wave (pz * 3.7 - ny * 2.5);
			double tex = clamp01 (0.5 + 0.35 * bands + 0.3 * blobs);
			double b = light * (0.3 + 0.8 * tex);
			if (click < 1) {
				double ex = nx - orb.click_x, ey = ny - orb.click_y;
				double dc = root (ex * ex + ey * ey);
				double left = 1 - click;
				double ring = dc - click * 1.8;
				b += left * (0.9 * fade (dc * dc * 30) + 0.7 * fade (ring * ring * 120) + 0.25);
			}
			put_dot (y, x, ink, clamp01 (b));
		}
	}
}

/* The specks of a burst, `p' (0 to 1) of the way through. */
static void
paint_burst (double cx, double cy, double r, double p, TuiRect clip, const Ink *ink)
{
	double travel = tui_ease_out (p);
	for (unsigned i = 0; i < SPECKS; i++) {
		double a = seeded_unit (i * 3, orb.seed) * 6.283185307179586;
		double from = root (seeded_unit (i * 3 + 1, orb.seed));
		double speed = 0.6 + 2.6 * seeded_unit (i * 3 + 2, orb.seed);
		double dist = from + speed * travel * 2.2;
		double x = cx + wave (a + 1.5707963) * dist * 2 * r, y = cy + wave (a) * dist * r;
		int ix = (int) x, iy = (int) y;
		if (x < 0 || y < 0 || ix < clip.x || ix >= clip.x + clip.w || iy < clip.y || iy >= clip.y + clip.h)
			continue;
		double life = 1 - p * (0.6 + 0.4 * seeded_unit (i * 7 + 5, orb.seed));
		put_dot (iy, ix, ink, clamp01 (life * life * (0.5 + 0.5 * seeded_unit (i * 5 + 3, orb.seed))));
	}
}

/* Seconds of turning; the orb stands still while XZile sleeps. */
static double
spin_clock (int64_t now)
{
	if (!motion_awake ()) {
		orb.spun_at = -1;
		return orb.spin;
	}
	if (orb.spun_at >= 0)
		orb.spin += (double) MIN (now - orb.spun_at, (int64_t) 100) / 1000;
	orb.spun_at = now;
	motion_want (FRAME_MS);
	return orb.spin;
}

static int
line_width (int i)
{
	int w = 0;
	for (const Seg *s = welcome[i]; s->text != NULL; s++)
		w += tui_width (s->text, strlen (s->text));
	return w;
}

static void
paint_welcome (int y, int x, int w, bool centred)
{
	for (int i = 0; i < NLINES; i++) {
		int lx = centred ? x + (w - MIN (line_width (i), w)) / 2 : x, n = 0;
		for (const Seg *s = welcome[i]; s->text != NULL && n < w; s++) {
			const char *face = s->style == TITLE ? FACE_SUCCESS : s->style == KEY ? FACE_TUI_TITLE : FACE_TUI_MUTED;
			n += tui_put (y + i, lx + n, w - (lx - x) - n, s->text, face, s->style != MUTED ? TUI_BOLD : 0);
		}
	}
}

bool
splash_draw (Window *wp, size_t topline, size_t leftcol)
{
	if (!splash_showing (wp))
		return false;
	if (!sines_ready)
		fill_sines ();
	int x0 = (int) leftcol, y0 = (int) topline;
	int w = MIN ((int) (wp->ewidth + wp->scroll_bar_width), (int) scr_cols - x0);
	int h = MIN ((int) wp->eheight, (int) scr_rows - y0);
	if (w <= 0 || h <= 0)
		return true;
	TuiRect area = { x0, y0, w, h };
	tui_clear (area, FACE_DEFAULT);

	Ink ink;
	ink.colors = term_get_capabilities ()->has_colors;
	ink.uni = tui_unicode ();
	static const char *const uni_dots[5] = { ".", "\xc2\xb7", ":", "\xe2\x80\xa2", "\xe2\x97\x8f" };
	static const char *const ascii_dots[5] = { ".", ".", ":", "o", "@" };
	int green = tui_face_fg (FACE_SUCCESS);
	if (green == TUI_NO_COLOR)
		green = tui_face_fg (FACE_TUI_KEY);
	int bg = tui_face_bg (FACE_DEFAULT);
	static const double tone[5] = { 0.22, 0.36, 0.52, 0.78, 1 };
	for (int i = 0; i < 5; i++) {
		ink.dots[i] = ink.uni ? uni_dots[i] : ascii_dots[i];
		ink.fg[i] = ink.colors && green != TUI_NO_COLOR ? tui_mix (bg, green, tone[i]) : TUI_NO_COLOR;
	}

	/* The orb beside the welcome if there is room, else above it. */
	int tw = 0;
	for (int i = 0; i < NLINES; i++)
		tw = MAX (tw, line_width (i));
	int gap = 6;
	double r = MIN (h * 0.4, 10.0);
	bool side = w >= 4 * r + 2 + gap + tw;
	if (!side) {
		r = MIN ((h - NLINES - 2) / 2.3, MIN (10.0, (w - 2) / 4.0));
		if (r < 2.5)
			r = 0;
	}
	double cx, cy;
	int tx, ty;
	if (side) {
		int total = (int) (4 * r) + gap + tw;
		int left = x0 + (w - total) / 2;
		cx = left + 2 * r;
		cy = y0 + h / 2.0;
		tx = left + (int) (4 * r) + gap;
		ty = y0 + (h - NLINES) / 2;
	} else {
		int block = (int) (2 * r) + (r > 0 ? 2 : 0) + NLINES;
		int top = y0 + MAX ((h - block) / 2, 0);
		cx = x0 + w / 2.0;
		cy = top + r;
		tx = x0;
		ty = top + (int) (2 * r) + (r > 0 ? 2 : 0);
	}

	int64_t now = motion_now ();
	double t = spin_clock (now);
	bool bursting = false;
	double scale = tui_anim_to (&orb.swell, 1 + 0.05 * charge_now (now), 90);
	if (charge_now (now) > 0)
		motion_want (FRAME_MS);
	if (orb.burst_at >= 0) {
		double p = motion_progress (orb.burst_at, BURST_MS);
		if (p < 1) {
			bursting = true;
			scale = 0;
			orb.cx = cx;
			orb.cy = cy;
		} else {
			double g = motion_progress (orb.burst_at + BURST_MS, REGROW_MS);
			scale = 0.1 + 0.9 * tui_ease_out (g);
			if (g >= 1)
				orb.burst_at = -1;
			tui_anim_set (&orb.swell, 1);
		}
	}

	if (r > 0 && !bursting)
		paint_orb (cx, cy, r, scale, t, now, area, &ink);
	paint_welcome (ty, tx, side ? x0 + w - tx : w, !side);
	if (r > 0 && bursting)
		paint_burst (cx, cy, r, motion_progress (orb.burst_at, BURST_MS), area, &ink);

	TuiRegionSpec spec = { TUI_KEY (0x5a, 0), orb_event, NULL, 0, 0, 0, TUI_CURSOR_DEFAULT, true };
	tui_region (area, &spec);
	if (r > 0 && !bursting) {
		double rx = 2 * r * scale, ry = r * scale;
		TuiRect box = { (int) (cx - rx), (int) (cy - ry), (int) (2 * rx) + 1, (int) (2 * ry) + 1 };
		spec.key = TUI_KEY (0x5a, 1);
		spec.cursor = TUI_CURSOR_POINTER;
		tui_region (box, &spec);
	}
	return true;
}
