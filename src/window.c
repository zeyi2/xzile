/* Window handling functions

   Copyright (c) 1997-2020 Free Software Foundation, Inc.
   Copyright (c) 2025 Zeyi2 <zeyi2@nekoarch.cc>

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

#include <assert.h>

/* The current window. */
Window *cur_wp = NULL;
/* The first window in list. */
Window *head_wp = NULL;

static unsigned long last_window_id;

Window *
window_find (const char *name)
{
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (strcmp (wp->bp->name, name) == 0)
			return wp;
	return NULL;
}

size_t
window_o (const Window *wp)
{
	/* The current window uses the current buffer point; all other
	   windows have a saved point, except that if a window has just been
	   killed, it needs to use its new buffer's current point. */
	if (wp == cur_wp) {
		assert (wp->bp == cur_bp);
		assert (wp->saved_pt == NULL);
		return buffer_pt (cur_bp);
	}
	if (wp->saved_pt != NULL)
		return wp->saved_pt->o;
	return buffer_pt (wp->bp);
}

bool
window_bottom_visible (const Window *wp)
{
	return wp->all_displayed;
}

/*
 * Set the current window and its buffer as the current buffer.
 */
void
window_set_current (Window *wp)
{
	/* Save buffer's point in a new marker.  */
	marker_free (cur_wp->saved_pt);
	cur_wp->saved_pt = marker_point ();

	cur_wp = wp;
	cur_bp = wp->bp;

	/* Update the buffer point with the window's saved point
	   marker.  */
	if (cur_wp->saved_pt != NULL) {
		buffer_goto_offset (cur_bp, cur_wp->saved_pt->o);
		marker_free (cur_wp->saved_pt);
		cur_wp->saved_pt = NULL;
	}
}

static void
window_delete (Window *wp)
{
	Window *prev;

	if (wp == head_wp)
		prev = head_wp = head_wp->next;
	else
		for (prev = head_wp; prev != NULL; prev = prev->next)
			if (prev->next == wp) {
				prev->next = wp->next;
				break;
			}

	if (prev != NULL && wp == cur_wp)
		window_set_current (prev);

	marker_free (wp->saved_pt);
	marker_free (wp->top);
	winhist_free (wp);
	free (wp->screen_rows);
	free (wp);
}

static void
wm_split (Window *wp, enum SplitKind kind)
{
	/* Anchor `wp->top' before splitting so both halves start at the same line. */
	size_t top_lo, top_row;
	window_top_pos (wp, &top_lo, &top_row);

	/* Copy wp. */
	Window *newwp = xzalloc (sizeof (Window));
	newwp->id = ++last_window_id;
	winhist_copy (newwp, wp);
	newwp->next = wp->next;
	newwp->bp = wp->bp;
	newwp->topdelta = wp->topdelta;
	newwp->top = marker_copy (wp->top);
	newwp->start_column = wp->start_column;
	newwp->fwidth = wp->fwidth;
	newwp->fheight = wp->fheight;
	newwp->ewidth = wp->ewidth;
	newwp->eheight = wp->eheight;
	newwp->all_displayed = wp->all_displayed;
	newwp->lastpointn = wp->lastpointn;
	newwp->lastpointrow = wp->lastpointrow;
	newwp->saved_pt = marker_point ();

	/* Adjust wp. */
	wp->next = newwp;

	WinNode *leaf = find_leaf_for (wp);
	if (leaf != NULL)
		replace_leaf_with_split (leaf, kind, wp, newwp);
}

void
wm_split_raw (Window *wp, enum SplitKind kind, double ratio)
{
	wm_split (wp, kind);
	WinNode *leaf = find_leaf_for (wp);
	if (leaf != NULL && leaf->parent != NULL)
		leaf->parent->ratio = ratio;
}

static void
wm_split_rows (Window *wp)
{
	wm_split (wp, SPLIT_ROWS);
	update_windows_geometry (0, 0, term_width (), get_main_window_height ());
	windows_sync_topdelta ();
	if (wp->topdelta >= wp->eheight)
		recenter (wp);
	if (wp->next != NULL && wp->next->topdelta >= wp->next->eheight)
		recenter (wp->next);
}

static void
wm_split_cols (Window *wp)
{
	wm_split (wp, SPLIT_COLS);
	update_windows_geometry (0, 0, term_width (), get_main_window_height ());
	windows_sync_topdelta ();
	if (wp->topdelta >= wp->eheight)
		recenter (wp);
	if (wp->next != NULL && wp->next->topdelta >= wp->next->eheight)
		recenter (wp->next);
}

void
wm_delete (Window *wp)
{
	WinNode *leaf = find_leaf_for (wp);
	if (leaf != NULL)
		remove_leaf_and_promote_sibling (leaf);
	window_delete (wp);
}

/*
 * This function creates the scratch buffer and window when there are
 * no other windows (and possibly no other buffers).
 */
void
create_scratch_window (void)
{
	Buffer *bp = create_scratch_buffer ();
	Window *wp = xzalloc (sizeof (Window));
	wp->id = ++last_window_id;
	cur_wp = head_wp = wp;
	wp->fwidth = wp->ewidth = term_width ();
	/* Save space for minibuffer. */
	wp->fheight = term_height () - 1;
	/* Save space for status line. */
	wp->eheight = wp->fheight - 1;
	wp->bp = cur_bp = bp;
	root_node = leaf_node_new (wp);
}

Window *
popup_window (void)
{
	if (head_wp != NULL && head_wp->next == NULL) {
		/* There is only one window on the screen, so split it. */
		funcall ("split-window");
		return cur_wp->next;
	}

	/* Use the window after the current one, or first window if none. */
	return cur_wp->next != NULL ? cur_wp->next : head_wp;
}

/* A sole window at least this wide is split side by side for a link. */
#define LINK_SPLIT_WIDTH 40

/* The nearest window to the left of `from' beside it, or NULL. */
static Window *
window_left_of (Window *from)
{
	WinNode *f = find_leaf_for (from);
	Window *left = NULL;
	size_t left_edge = 0, left_overlap = 0;
	for (Window *wp = head_wp; wp != NULL && f != NULL; wp = wp->next) {
		WinNode *n = wp != from ? find_leaf_for (wp) : NULL;
		if (n == NULL)
			continue;
		size_t top = MAX (n->y, f->y), bottom = MIN (n->y + n->height, f->y + f->height);
		size_t overlap = bottom > top ? bottom - top : 0, edge = n->x + n->width;
		if (edge <= f->x && overlap > 0 &&
		    (left == NULL || edge > left_edge || (edge == left_edge && overlap > left_overlap))) {
			left = wp;
			left_edge = edge;
			left_overlap = overlap;
		}
	}
	return left;
}

/* The window in which to show a file for a link followed in the
   current window `from': the nearest window to the left of `from',
   else one showing `bp' already (if not NULL), else another window,
   one not showing a terminal if possible. A sole window is split side
   by side if wide enough, `from' becoming the left half and the right
   half showing what `from' did; otherwise as for popup_window. */
Window *
window_for_link (Window *from, const Buffer *bp)
{
	Window *left = window_left_of (from), *other = NULL;
	if (left != NULL)
		return left;
	if (bp != NULL)
		for (Window *wp = head_wp; wp != NULL; wp = wp->next)
			if (wp != from && wp->bp == bp)
				return wp;
	for (Window *wp = find_leaf_for (from) != NULL ? head_wp : NULL; wp != NULL; wp = wp->next)
		if (wp != from && find_leaf_for (wp) != NULL &&
		    (other == NULL || (other->bp->shell != NULL && wp->bp->shell == NULL)))
			other = wp;
	if (other != NULL)
		return other;

	if (from->fwidth >= LINK_SPLIT_WIDTH) {
		wm_split_cols (from);
		return from;
	}
	Window *wp = popup_window ();
	return wp != NULL ? wp : from;
}

/* The first window showing `bp', or NULL. */
Window *
window_showing (const Buffer *bp)
{
	for (Window *wp = head_wp; wp != NULL; wp = wp->next)
		if (wp->bp == bp)
			return wp;
	return NULL;
}

/* Show `bp' in `wp' with point at `o', without selecting the window. */
void
window_show_buffer (Window *wp, Buffer *bp, size_t o)
{
	if (wp == cur_wp) {
		buffer_switch_to (bp, true);
		buffer_goto_offset (bp, o);
		return;
	}
	wp->bp = bp;
	if (wp->saved_pt == NULL)
		wp->saved_pt = xzalloc (sizeof (Marker));
	marker_move (wp->saved_pt, bp, o);
	recenter (wp);
}

static bool
F_split_window (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	/* Windows smaller than 4 lines cannot be split. */
	if (cur_wp->fheight < 4) {
		minibuf_error ("Window height %zu too small (after splitting)", cur_wp->fheight);
		return false;
	}

	wm_split_rows (cur_wp);
	return true;
}

static bool
F_split_window_right (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	/* Windows smaller than 4 columns cannot be split. */
	if (cur_wp->fwidth < 4) {
		minibuf_error ("Window width %zu too small (after splitting)", cur_wp->fwidth);
		return false;
	}

	wm_split_cols (cur_wp);
	return true;
}

static bool
F_delete_window (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (cur_wp == head_wp && cur_wp->next == NULL) {
		minibuf_error ("Attempt to delete sole ordinary window");
		return false;
	}

	wm_delete (cur_wp);
	return true;
}

static bool
resize_current_window (int delta, bool vertical)
{
	update_windows_geometry (0, 0, term_width (), get_main_window_height ());
	if (!resize_window_layout (cur_wp, delta, vertical))
		return false;
	update_windows_geometry (0, 0, term_width (), get_main_window_height ());
	windows_sync_topdelta ();
	return true;
}

static bool
F_enlarge_window (long uniarg, Args *args)
{
	(void) args;
	return resize_current_window ((int) uniarg, true);
}

static bool
F_shrink_window (long uniarg, Args *args)
{
	(void) args;
	return resize_current_window ((int) -uniarg, true);
}

static bool
F_enlarge_window_horizontally (long uniarg, Args *args)
{
	(void) args;
	return resize_current_window ((int) uniarg, false);
}

static bool
F_shrink_window_horizontally (long uniarg, Args *args)
{
	(void) args;
	return resize_current_window ((int) -uniarg, false);
}

static bool
F_delete_other_windows (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	for (Window *wp = head_wp, *nextwp; wp != NULL; wp = nextwp) {
		nextwp = wp->next;
		if (wp != cur_wp)
			wm_delete (wp);
	}
	return true;
}

static bool
F_other_window (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	window_set_current (cur_wp->next != NULL ? cur_wp->next : head_wp);
	return true;
}

/*
 * Mouse commands, for frontends that have a mouse.
 */

/* The window at the last mouse event, or NULL if there is none (as in
   the minibuffer); `y' and `x' are set relative to the window. */
static WinNode *
mouse_leaf (size_t *y, size_t *x)
{
	size_t my, mx;
	if (!term_mouse_position (&my, &mx))
		return NULL;
	WinNode *leaf = layout_leaf_at (my, mx);
	if (leaf != NULL) {
		*y = my - leaf->y;
		*x = mx - leaf->x;
	}
	return leaf;
}

/* Move point to the text shown at row `y', column `x' of the current
   window. Returns whether a character is shown there, rather than the
   gutter or the space after a line or after the buffer. */
static bool
move_point_to_cell (size_t y, size_t x)
{
	if (shell_char_mode (cur_bp) || preview_showing (cur_bp))
		return false;
	y = MIN (y, cur_wp->eheight > 0 ? cur_wp->eheight - 1 : 0);
	size_t gutter = cur_wp->gutter_width;
	bool on_text;
	/* Mapped as the screen was drawn: a rendered Markdown line shows
	   as source once point gets there. */
	size_t o = window_cell_offset (cur_wp, y, x > gutter ? x - gutter : 0, &on_text);
	if (o == NOPOS) {
		/* After the end of the buffer. */
		buffer_goto_offset (cur_bp, buffer_length (cur_bp));
		cur_bp->goalc = buffer_calculate_goalc (cur_bp, buffer_pt (cur_bp));
		return false;
	}
	buffer_goto_offset (cur_bp, o);
	cur_bp->goalc = buffer_calculate_goalc (cur_bp, o);
	return x >= gutter && on_text;
}

/* A press that followed a link leaves its drag to no window. */
static bool link_followed;

/* Follow the link, if any, at row `y', column `x' of the current
   window, at point if `on_text': a file name in Dired, a thread in the
   Amp task list, or a reference to a place in a file in a terminal or
   a compilation buffer. */
static bool
follow_link (size_t y, size_t x, bool on_text)
{
	if (shell_char_mode (cur_bp))
		return shell_follow_link (cur_wp, y, x);
	if (!on_text)
		return false;
	if (cur_bp->dired != NULL)
		return dired_follow_link (buffer_pt (cur_bp));
	if (cur_bp->amp != NULL)
		return amp_follow_link (buffer_pt (cur_bp));
	if (cur_bp->todo != NULL)
		return todo_follow_link (buffer_pt (cur_bp));
	if (cur_bp->mail != NULL)
		return mail_follow_link (buffer_pt (cur_bp));
	if (cur_bp->shell != NULL || cur_bp->compilation != NULL)
		return follow_reference_at (cur_wp, buffer_pt (cur_bp));
	return false;
}

/* The line shown at row `y' of `wp', at `*lo', and the byte of it at
   column `x', at `*i', as move_point_to_cell finds them for a click;
   false if no character of the line is there. */
static bool
text_at_cell (Window *wp, size_t y, size_t x, size_t *lo, size_t *i)
{
	size_t gutter = wp->gutter_width;
	bool on_text;
	if (x < gutter)
		return false;
	size_t o = window_cell_offset (wp, y, x - gutter, &on_text);
	if (o == NOPOS || !on_text)
		return false;
	*lo = window_screen_row (wp, y)->lo;
	*i = o - *lo;
	return true;
}

/* The column of `wp' at which byte `i' of the line shown at row `y' is
   shown. */
static size_t
column_of (Window *wp, size_t y, size_t i)
{
	return MIN (wp->gutter_width + window_row_column (wp, y, i), wp->ewidth);
}

/* What a click on a link in `wp' to `target' does, as a hint. */
static char *
link_hint (Window *wp, const char *target, enum LinkKind kind)
{
	const char *action;
	if (kind == LINK_DIR)
		action = "Click to list it in this window";
	else if (kind == LINK_FILE_OR_DIR)
		action = "Click to open it, or to list it here if it is a directory";
	else if (kind == LINK_TERMINAL)
		action = "Click to open it in a terminal in another window";
	else if (kind == LINK_FOLD)
		action = "Click to fold or unfold it";
	else if (window_left_of (wp) != NULL)
		action = "Click to open it in the window on the left";
	else if (head_wp->next == NULL && wp->fwidth >= LINK_SPLIT_WIDTH)
		action = "Click to open it on the left, splitting the window";
	else if (head_wp->next == NULL)
		action = "Click to open it in a new window";
	else
		action = "Click to open it in another window";
	return xasprintf ("%s\n%s", target, action);
}

bool
link_at (size_t y, size_t x, ScreenLink *link)
{
	/* Not while a command has the current buffer in another window. */
	if (term_minibuf_active () || cur_wp == NULL || cur_wp->bp != cur_bp)
		return false;
	WinNode *leaf = layout_leaf_at (y, x);
	if (leaf == NULL)
		return false;
	Window *wp = leaf->wp;
	Buffer *bp = wp->bp;
	size_t wy = y - leaf->y, wx = x - leaf->x, x0, x1, lo, i;
	if (wy >= wp->eheight || wx >= wp->ewidth)
		return false;

	char *target;
	enum LinkKind kind = LINK_FILE;
	LinkSpan span;
	if (shell_char_mode (bp)) {
		if (!shell_link_at (wp, wy, wx, &x0, &x1, &target))
			return false;
	} else {
		if (preview_showing (bp) || !text_at_cell (wp, wy, wx, &lo, &i))
			return false;
		if (bp->dired != NULL) {
			if (!dired_link_at (bp, lo, i, &span, &target, &kind))
				return false;
		} else if (bp->amp != NULL) {
			if (!amp_link_at (bp, lo, i, &span, &target, &kind))
				return false;
		} else if (bp->todo != NULL) {
			if (!todo_link_at (bp, lo, i, &span, &target, &kind))
				return false;
		} else if (bp->mail != NULL) {
			if (!mail_link_at (bp, lo, i, &span, &target, &kind))
				return false;
		} else if ((bp->shell == NULL && bp->compilation == NULL) || !references_followable (bp) ||
			   !reference_line_link_at (bp, lo, i, &span, &target))
			return false;
		x0 = column_of (wp, wy, span.start);
		x1 = column_of (wp, wy, span.end);
	}
	link->y = y;
	link->x0 = leaf->x + x0;
	link->x1 = leaf->x + MAX (x1, x0 + 1);
	if (kind == LINK_ACTION)
		link->hint = target;
	else {
		link->hint = link_hint (wp, target, kind);
		free (target);
	}
	return true;
}

static bool
F_mouse_set_point (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	link_followed = false;
	size_t y, x;
	WinNode *leaf = mouse_leaf (&y, &x);
	if (leaf == NULL)
		return false;
	if (leaf->wp != cur_wp)
		window_set_current (leaf->wp);
	cur_bp->mark_active = false;
	if (y < cur_wp->eheight) {
		if (shell_char_mode (cur_bp))
			shell_select_start (cur_wp, y, x);
		bool on_text = move_point_to_cell (y, x);
		link_followed = x < cur_wp->ewidth && follow_link (y, x, on_text);
	}
	return true;
}

static int drag_direction;
static int64_t drag_start, drag_next;
static int drag_remainder;

/* Accumulate fractional rows so the speed ramps from 1x to 2x over
   1.5 seconds instead of doubling at a single threshold. */
long
selection_step (int64_t elapsed_ms, int *remainder)
{
	if (elapsed_ms <= 500 || cur_wp->eheight < 8) {
		*remainder = 0;
		return 1;
	}
	*remainder += MIN (elapsed_ms - 500, 1500);
	if (*remainder < 1500)
		return 1;
	*remainder -= 1500;
	return 2;
}

/* A stationary pointer produces no motion events. Keep point on the
   same edge as the viewport advances by visual rows. */
int
window_drag_delay (void)
{
	if (!drag_direction)
		return -1;
	if (!cur_bp->mark_active || !cur_wp->eheight ||
	    (drag_direction < 0 ? window_top_visible (cur_wp) : window_bottom_visible (cur_wp))) {
		drag_direction = 0;
		return -1;
	}
	int64_t now = monotonic_ms ();
	if (now >= drag_next) {
		long rows = drag_direction * selection_step (now - drag_start, &drag_remainder);
		bool moved_all = window_move_rows (cur_wp, rows);
		window_set_top (cur_wp, drag_direction < 0 ? 0 : cur_wp->eheight - 1);
		if (!moved_all) {
			drag_direction = 0;
			return -1;
		}
		drag_next = now + 40;
	}
	return (int) (drag_next - now);
}

void
window_stop_drag (void)
{
	drag_direction = 0;
}

static bool
F_mouse_drag_region (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (link_followed)
		return true;
	size_t y, x;
	if (!term_mouse_position (&y, &x))
		return false;
	/* The drag stays in the window where it started. */
	WinNode *leaf = find_leaf_for (cur_wp);
	y = y > leaf->y ? y - leaf->y : 0;
	x = x > leaf->x ? x - leaf->x : 0;
	if (shell_char_mode (cur_bp)) {
		shell_select_extend (cur_wp, y, x);
		return true;
	}
	if (!cur_bp->mark_active) {
		set_mark ();
		cur_bp->mark_active = true;
	}
	move_point_to_cell (y, x);
	int direction = 0;
	if (cur_wp->eheight && !preview_showing (cur_bp)) {
		if (y == 0)
			direction = -1;
		else if (y >= cur_wp->eheight - 1)
			direction = 1;
	}
	if (direction != drag_direction) {
		drag_direction = direction;
		drag_start = monotonic_ms ();
		drag_remainder = 0;
		drag_next = drag_start + 100;
	}
	return true;
}

/* Scroll the window under the mouse by `n' lines. */
static bool
mwheel_scroll (long n)
{
	size_t y, x;
	WinNode *leaf = mouse_leaf (&y, &x);
	window_scroll (leaf != NULL ? leaf->wp : cur_wp, n);
	return true;
}

static bool
F_mwheel_scroll_up (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return mwheel_scroll (term_wheel_lines ());
}

static bool
F_mwheel_scroll_down (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	return mwheel_scroll (-term_wheel_lines ());
}

void
window_init (void)
{
	lisp_func_new ("mouse-set-point", F_mouse_set_point, true,
		       "Move point to the position clicked on with the mouse,\n"
		       "selecting the window clicked in.\n"
		       "A click on a link follows it: on a file name in Dired, or on a\n"
		       "FILE:LINE[:COL] reference in a terminal or *compilation*, which\n"
		       "is visited in the window to the left (see `shell').");

	lisp_func_new ("mouse-drag-region", F_mouse_drag_region, true,
		       "Set the region to the text the mouse is dragged over.\n"
		       "In a terminal, select the text on the screen instead (see `shell').");

	lisp_func_new ("mwheel-scroll-up", F_mwheel_scroll_up, true,
		       "Scroll the window under the mouse forward a few lines.");

	lisp_func_new ("mwheel-scroll-down", F_mwheel_scroll_down, true,
		       "Scroll the window under the mouse backward a few lines.");

	lisp_func_new ("split-window", F_split_window, true,
		       "Split current window into two windows, one above the other.\n"
		       "Both windows display the same buffer now current.");

	lisp_func_new ("split-window-right", F_split_window_right, true,
		       "Split current window into two windows, side by side.\n"
		       "Both windows display the same buffer now current.");

	lisp_func_new ("delete-window", F_delete_window, true,
		       "Remove the current window from the screen.");

	lisp_func_new ("enlarge-window", F_enlarge_window, true,
		       "Make current window one line bigger.");

	lisp_func_new ("shrink-window", F_shrink_window, true,
		       "Make current window one line smaller.");

	lisp_func_new ("enlarge-window-horizontally", F_enlarge_window_horizontally, true,
		       "Make current window one column wider.");

	lisp_func_new ("shrink-window-horizontally", F_shrink_window_horizontally, true,
		       "Make current window one column narrower.");

	lisp_func_new ("delete-other-windows", F_delete_other_windows, true,
		       "Make the selected window fill the screen.");

	lisp_func_new ("other-window", F_other_window, true,
		       "Select the first different window on the screen.\n"
		       "All windows are arranged in a cyclic order.\n"
		       "This command selects the window one step away in that order.");
}
