/* Minibuffer handling

   Copyright (c) 1997-2020 Free Software Foundation, Inc.

   This file is part of GNU Zile.

   GNU Zile is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 3, or (at your option)
   any later version.

   GNU Zile is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, see <https://www.gnu.org/licenses/>.  */

#include "xzile.h"
#include "tui.h"

#include <ctype.h>

static void
fill_minibuffer_lines (size_t first_row, const char *face_name)
{
	term_apply_face (face_name);
	for (size_t row = first_row; row < term_height (); row++) {
		term_move (row, 0);
		for (size_t i = 0; i < term_width (); i++)
			term_addch (' ');
	}
	term_move (first_row, 0);
}

/* The echo area. A message comes in with an icon for what it is,
   fading in; an error shakes once; after a while it fades back, so that
   what is current stands out. */
enum EchoKind { ECHO_INFO, ECHO_SUCCESS, ECHO_ERROR };

static char *echo_text;
static int64_t echo_at;
static enum EchoKind echo_kind;

#define ECHO_IN_MS 220
#define ECHO_REST_MS 6000
#define ECHO_FADE_MS 900

static enum EchoKind
classify (const char *s, bool error)
{
	static const char *const good[] = {
		"Wrote ", "Saved ", "Copied", "Compilation finished", "Stashed", "Committed", "Pushed",
		"Bookmark ", "Replaced ", "Indented",
	};
	if (error)
		return ECHO_ERROR;
	for (size_t i = 0; i < sizeof good / sizeof good[0]; i++)
		if (strncmp (s, good[i], strlen (good[i])) == 0)
			return ECHO_SUCCESS;
	return ECHO_INFO;
}

static const char *
echo_icon (enum EchoKind kind)
{
	switch (kind) {
	case ECHO_SUCCESS:
		return tui_glyph ("\xef\x80\x8c", "\xe2\x9c\x93", "+");
	case ECHO_ERROR:
		return tui_glyph ("\xef\x81\x97", "\xe2\x9c\x97", "!");
	default:
		return tui_glyph ("\xef\x81\x9a", "\xe2\x80\xa2", "*");
	}
}

static const char *
echo_face (enum EchoKind kind)
{
	return kind == ECHO_ERROR ? FACE_ERROR : kind == ECHO_SUCCESS ? FACE_SUCCESS : FACE_TUI_KEY;
}

/* Some messages are drawn as what they are: an incremental search as a
   search bar, and a question as the question with buttons for its
   answers. The text is as written, and the same words show. */

static int
shake_offset (int64_t age)
{
	static const int shake[] = { 2, 0, 2, 0, 1, 1 };
	if (!motion_on () || age >= 300)
		return 0;
	motion_want (16);
	return shake[MIN ((size_t) (age / 50), sizeof shake / sizeof shake[0] - 1)] - 1;
}

/* A capsule at `x': an icon and a label, in colours from `tone'. */
static int
put_capsule (int y, int x, int w, const char *icon, const char *label, int tone, double strength)
{
	int under = tui_cell_bg (y, x);
	int bg = tui_mix (under, tone, strength);
	int fg = tui_legible (tone, bg, 4.5);
	int n = 0;
	if (tui_nerd ())
		n += tui_put_ink (y, x, w, "\xee\x82\xb6", bg, under, 0);
	else
		n += tui_put_ink (y, x, w, " ", fg, bg, 0);
	if (icon != NULL && *icon) {
		n += tui_put_ink (y, x + n, w - n, icon, fg, bg, 0);
		n += tui_put_ink (y, x + n, w - n, " ", fg, bg, 0);
	}
	n += tui_put_ink (y, x + n, w - n - 1, label, fg, bg, TUI_BOLD);
	if (tui_nerd ())
		n += tui_put_ink (y, x + n, w - n, "\xee\x82\xb4", bg, under, 0);
	else
		n += tui_put_ink (y, x + n, w - n, " ", fg, bg, 0);
	return n;
}

/* Hints, from the right edge `end' leftwards, while they fit after
   `min_x'; returns the column where they start. */
static int
put_hints_right (int y, int min_x, int end, const char *const *pairs, size_t n)
{
	int total = 0, fit = 0;
	for (size_t i = 0; i < n; i++) {
		int hw = tui_keycap_width (pairs[2 * i]) + 1 + tui_width (pairs[2 * i + 1], strlen (pairs[2 * i + 1])) + 2;
		if (end - (total + hw) < min_x)
			break;
		total += hw;
		fit++;
	}
	int x = end - total;
	int muted = tui_face_fg (FACE_TUI_MUTED);
	for (int i = 0; i < fit; i++) {
		x += tui_put_keycap (y, x, end - x, pairs[2 * i], false);
		x += tui_put_ink (y, x, end - x, " ", muted, TUI_NO_COLOR, 0);
		x += tui_put_ink (y, x, end - x, pairs[2 * i + 1], muted, TUI_NO_COLOR, 0);
		x += tui_put_ink (y, x, end - x, "  ", muted, TUI_NO_COLOR, 0);
	}
	return end - total;
}

static bool
draw_search_bar (int y, int w, const char *s, int64_t age)
{
	const char *is = strstr (s, "I-search");
	const char *colon = is != NULL ? strstr (is, ": ") : NULL;
	if (colon == NULL)
		return false;
	/* "N/M " or "N " first, if there are matches to count. */
	char count[32] = "";
	const char *head = s;
	if (isdigit ((unsigned char) *s)) {
		size_t k = strcspn (s, " ");
		if (k < sizeof count && k < (size_t) (is - s)) {
			memcpy (count, s, k);
			count[k] = '\0';
			head = s + k + 1;
		}
	}
	bool failing = strstr (head, "Failing") != NULL && strstr (head, "Failing") < is;
	bool regexp = (strstr (head, "egexp") != NULL && strstr (head, "egexp") < is);
	bool backward = strncmp (is + 8, " backward", 9) == 0;
	const char *pattern = colon + 2;
	const char *err = strstr (pattern, " [");
	char *pat = err != NULL && err[strlen (err) - 1] == ']' ? xstrndup (pattern, (size_t) (err - pattern))
		: xstrdup (pattern);
	if (pat != NULL && (err == NULL || err[strlen (err) - 1] != ']'))
		err = NULL;

	int acc = tui_face_fg (FACE_TUI_KEY), bad = tui_face_fg (FACE_ERROR);
	int x = 1 + (failing ? shake_offset (age) + 1 : 0);
	char label[64];
	snprintf (label, sizeof label, "%sI-search%s", regexp ? "Regexp " : "",
		  backward ? (tui_unicode () ? " \xe2\x86\x91" : " backward") : "");
	TuiIcon icon = tui_icon_named ("search");
	x += put_capsule (y, x, w - x, icon.glyph, label, failing ? bad : acc, failing ? 0.3 : 0.2);
	x += tui_put_ink (y, x, w - x, " ", TUI_NO_COLOR, TUI_NO_COLOR, 0);

	int text = tui_face_fg (FACE_DEFAULT);
	x += tui_put_ink (y, x, w - x, pat, failing ? tui_mix (text, bad, 0.6) : text, TUI_NO_COLOR, TUI_BOLD);
	/* A caret, breathing, where the next character goes. */
	double b = motion_breath (1200, 1);
	x += tui_put_ink (y, x, w - x, tui_unicode () ? "\xe2\x96\x8f" : "_", tui_mix (tui_cell_bg (y, x), acc, 0.35 + 0.65 * b),
			  TUI_NO_COLOR, 0);
	if (failing)
		x += tui_put_ink (y, x, w - x, "  no match", bad, TUI_NO_COLOR, 0);
	if (err != NULL)
		x += tui_put_ink (y, x, w - x, err, tui_face_fg (FACE_TUI_MUTED), TUI_NO_COLOR, 0);
	free (pat);

	static const char *const hints[] = { "RET", "done", "C-r", "back", "C-s", "next" };
	int end = w - 1;
	if (*count) {
		int cw = tui_pill_width (count) + 2;
		if (end - cw > x + 4) {
			int cx = end - cw + 1;
			int under = tui_cell_bg (y, cx);
			int bg = tui_mix (under, acc, 0.16);
			tui_put_pill (y, cx, cw - 1, count, tui_legible (acc, bg, 4.5), bg, TUI_BOLD);
			end -= cw;
		}
	}
	put_hints_right (y, x + 4, end, hints, 3);
	return true;
}

/* "...(y or n) " and the query of query-replace. */
static bool
draw_question (int y, int w, const char *s, int64_t age)
{
	static const char yn[] = "(y or n) ";
	static const char qr[] = " (y, n, !, ., q)? ";
	static const char again[] = "Please answer y or n.  ";
	size_t len = strlen (s);
	bool is_yn = len >= sizeof yn - 1 && strcmp (s + len - (sizeof yn - 1), yn) == 0;
	bool is_qr = !is_yn && len >= sizeof qr - 1 && strcmp (s + len - (sizeof qr - 1), qr) == 0 &&
		strncmp (s, "Query replacing `", 17) == 0;
	if (!is_yn && !is_qr)
		return false;

	int acc = tui_face_fg (FACE_TUI_KEY), text = tui_face_fg (FACE_DEFAULT);
	int muted = tui_face_fg (FACE_TUI_MUTED);
	bool nagged = strncmp (s, again, sizeof again - 1) == 0;
	if (nagged)
		s += sizeof again - 1;
	int x = 1 + (nagged ? shake_offset (age) + 1 : 0);
	double in = tui_ease_out (motion_progress (echo_at, ECHO_IN_MS));
	int bg = tui_cell_bg (y, 0);

	if (is_yn) {
		TuiIcon icon = tui_icon_named ("question");
		int tone = nagged ? tui_face_fg (FACE_ERROR) : acc;
		x += tui_put_ink (y, x, w - x, icon.glyph, tui_mix (bg, tone, in), TUI_NO_COLOR, TUI_BOLD);
		x += tui_put_ink (y, x, w - x, " ", text, TUI_NO_COLOR, 0);
		size_t plen = strlen (s) - (sizeof yn - 1);
		char *prompt = xstrndup (s, plen);
		x += tui_put_ink (y, x, w - x, prompt, tui_mix (bg, text, in), TUI_NO_COLOR, TUI_BOLD);
		free (prompt);
		x += tui_put_ink (y, x, w - x, "(y or n)", tui_mix (bg, muted, in), TUI_NO_COLOR, 0);
		int nw = tui_button_width ("n", "No"), yw = tui_button_width ("y", "Yes");
		int bx = w - 1 - nw - 1 - yw;
		if (bx > x + 2) {
			bx += tui_put_button (y, bx, w - bx, "y", "Yes", 'y', tui_face_fg (FACE_SUCCESS)) + 1;
			tui_put_button (y, bx, w - bx, "n", "No", 'n', tui_face_fg (FACE_ERROR));
		}
		return true;
	}

	/* Query replacing `A' with `B' (y, n, !, ., q)? */
	const char *a = s + 17;
	const char *mid = strstr (a, "' with `");
	if (mid == NULL)
		return false;
	const char *b = mid + 8;
	size_t blen = strlen (b) - (sizeof qr - 1);
	if (blen == 0 || b[blen - 1] != '\'')
		return false;
	char *from = xstrndup (a, (size_t) (mid - a)), *to = xstrndup (b, blen - 1);
	TuiIcon icon = tui_icon_named ("replace");
	x += put_capsule (y, x, w - x, icon.glyph, "Replace", acc, 0.2 * in);
	x += tui_put_ink (y, x, w - x, " ", text, TUI_NO_COLOR, 0);
	x += tui_put_ink (y, x, w - x, from, tui_face_fg (FACE_ERROR), TUI_NO_COLOR, TUI_BOLD);
	x += tui_put_ink (y, x, w - x, tui_unicode () ? " \xe2\x86\x92 " : " -> ", muted, TUI_NO_COLOR, 0);
	x += tui_put_ink (y, x, w - x, to, tui_face_fg (FACE_SUCCESS), TUI_NO_COLOR, TUI_BOLD);
	free (from);
	free (to);
	static const struct {
		const char *k, *label;
		Keystroke key;
	} answers[] = { { "y", "replace", 'y' }, { "n", "skip", 'n' }, { "!", "all", '!' }, { ".", "last", '.' },
			{ "q", "quit", 'q' } };
	int total = 0;
	size_t fit = 0;
	for (; fit < sizeof answers / sizeof answers[0]; fit++) {
		int bw = tui_button_width (answers[fit].k, answers[fit].label) + 1;
		if (w - 1 - (total + bw) < x + 2)
			break;
		total += bw;
	}
	int bx = w - 1 - total + 1;
	for (size_t i = 0; i < fit; i++)
		bx += tui_put_button (y, bx, w - bx, answers[i].k, answers[i].label, answers[i].key,
				      i == 0 ? tui_face_fg (FACE_SUCCESS) : i == 4 ? tui_face_fg (FACE_ERROR) : TUI_NO_COLOR) + 1;
	if (fit == 0)
		tui_put_ink (y, x, w - x, " (y, n, !, ., q)?", muted, TUI_NO_COLOR, 0);
	return true;
}

static void
draw_echo (void)
{
	const char *s = echo_text != NULL ? echo_text : "";
	size_t lines = 1, len = strlen (s);
	for (size_t i = 0; i < len; i++)
		if (s[i] == '\n' && i + 1 < len)
			lines++;
	size_t first_row = lines < term_height () ? term_height () - lines : 0;
	fill_minibuffer_lines (first_row, FACE_DEFAULT);
	if (len == 0) {
		term_move (first_row, 0);
		return;
	}

	int64_t age = motion_now () - echo_at;
	if (lines == 1 && (draw_search_bar ((int) first_row, (int) term_width (), s, age) ||
			   draw_question ((int) first_row, (int) term_width (), s, age))) {
		term_move (first_row, 0);
		return;
	}
	double in = tui_ease_out (motion_progress (echo_at, ECHO_IN_MS));
	double rest = 0;
	if (motion_on ()) {
		if (age < ECHO_REST_MS)
			motion_want ((int) (ECHO_REST_MS - age));
		else
			rest = tui_ease_in_out (motion_progress (echo_at + ECHO_REST_MS, ECHO_FADE_MS));
	}

	int bg = tui_face_bg (FACE_DEFAULT);
	int text = tui_face_fg (echo_kind == ECHO_ERROR ? FACE_ERROR : FACE_DEFAULT);
	int muted = tui_face_fg (FACE_TUI_MUTED);
	int tone = tui_face_fg (echo_face (echo_kind));
	int fg = tui_mix (tui_mix (bg, text, in), muted, rest * 0.7);
	int icon = tui_mix (tui_mix (tui_face_fg (FACE_TUI_TITLE), tone, in), muted, rest * 0.5);

	/* A shake, for an error. */
	int x = 1;
	if (echo_kind == ECHO_ERROR && motion_on () && age < 300) {
		static const int shake[] = { 2, 0, 2, 0, 1, 1 };
		x = shake[MIN ((size_t) (age / 50), sizeof shake / sizeof shake[0] - 1)];
		motion_want (16);
	}
	int w = (int) term_width ();
	/* A message too long for the icon and margin keeps all its text. */
	int widest = 0;
	for (size_t i = 0, from = 0; i <= len; i++)
		if (i == len || s[i] == '\n') {
			widest = MAX (widest, tui_width (s + from, i - from));
			from = i + 1;
		}
	int text_x = x + 2;
	if (widest + 4 > w)
		text_x = 0;
	else
		tui_put_ink ((int) first_row, x, w - x, echo_icon (echo_kind), icon, TUI_NO_COLOR, TUI_BOLD);
	unsigned flags = echo_kind == ECHO_ERROR ? TUI_BOLD : 0;
	size_t row = first_row, start = 0;
	for (size_t i = 0; i <= len; i++)
		if (i == len || s[i] == '\n') {
			char *line = xstrndup (s + start, i - start);
			tui_put_ink ((int) row, text_x, w - text_x, line, fg, TUI_NO_COLOR, flags);
			free (line);
			row++;
			start = i + 1;
			if (row >= term_height ())
				break;
		}
	term_move (first_row, 0);
}

void
term_minibuf_write (const char *s)
{
	if (!term_initialized ())
		return;
	enum EchoKind kind = classify (s, minibuf_showing_error ());
	if (echo_text == NULL || strcmp (echo_text, s) != 0 || kind != echo_kind) {
		free (echo_text);
		echo_text = xstrdup (s);
		echo_kind = kind;
		echo_at = motion_now ();
	}
	draw_echo ();
}

/*
 * Return the display-column width of the UTF-8 string `s[0..byte_len)`.
 */
static size_t
display_width_of (const char *s, size_t byte_len)
{
	size_t col = 0, i = 0;
	while (i < byte_len) {
		size_t char_len;
		uint32_t ch = utf8_decode (s, byte_len, i, &char_len);
		if (char_len == 0)
			break;
		int w = utf8_char_display_width (ch);
		col += (size_t) (w > 0 ? w : 1);
		i += char_len;
	}
	return col;
}

/* Normalize text pasted into a single-line prompt: strip trailing CR/LF
   and turn embedded line breaks into single spaces. */
char *
minibuf_sanitize_paste (const char *s, size_t len, size_t *out_len)
{
	while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r'))
		len--;
	StrBuf sb;
	sb_init (&sb);
	for (size_t i = 0; i < len; i++) {
		if (s[i] == '\r') {
			sb_addc (&sb, ' ');
			if (i + 1 < len && s[i + 1] == '\n')
				i++;
		} else if (s[i] == '\n')
			sb_addc (&sb, ' ');
		else if (s[i] != '\0')
			sb_addc (&sb, s[i]);
	}
	if (out_len != NULL)
		*out_len = sb.len;
	return sb_take (&sb);
}

char *
minibuf_take_paste (Keystroke key, size_t *len)
{
	if (key == KBD_BRACKETED_PASTE) {
		char *text = term_take_pending_paste ();
		char *s = minibuf_sanitize_paste (text, text ? strlen (text) : 0, len);
		free (text);
		return s;
	}
	kill_ring_take_clipboard ();
	char *s = minibuf_sanitize_paste (kill_ring_text ? kill_ring_text->text : NULL,
					 kill_ring_text ? kill_ring_text->len : 0, len);
	if (*len == 0)
		ding ();
	return s;
}

static int64_t read_started;

/* The icon for a prompt, by what it asks for. */
static const char *
prompt_icon (const char *prompt)
{
	const char *what = "spark";
	if (strstr (prompt, "replace") != NULL || strstr (prompt, "Replace") != NULL)
		what = "replace";
	else if (strstr (prompt, "earch") != NULL)
		what = "search";
	else if (strstr (prompt, "ile") != NULL || strstr (prompt, "irectory") != NULL)
		what = "folder";
	else if (strstr (prompt, "uffer") != NULL)
		what = "buffer";
	else if (strstr (prompt, "ommand") != NULL || strstr (prompt, "hell") != NULL)
		what = "shell";
	else if (strstr (prompt, "?") != NULL)
		what = "question";
	else if (strstr (prompt, "ine") != NULL || strstr (prompt, "umber") != NULL)
		what = "key";
	return tui_icon_named (what).glyph;
}

/* Draw the prompt as a capsule, fading in as the prompt opens, at the
   start of the last line; returns the columns it took, with the space
   after it. */
static size_t
draw_prompt_capsule (const char *prompt)
{
	int y = (int) term_height () - 1, w = (int) term_width ();
	double in = tui_ease_out (motion_progress (read_started, 200));
	int under = tui_cell_bg (y, 0);
	int tone = tui_face_fg (FACE_MINIBUFFER_PROMPT);
	int bg = tui_mix (under, tone, 0.18 * in);
	int fg = tui_mix (under, tui_legible (tone, bg, 4.5), 0.3 + 0.7 * in);
	char *label = xstrdup (prompt);
	size_t len = strlen (label);
	while (len > 0 && label[len - 1] == ' ')
		label[--len] = '\0';
	int n = 0;
	const char *icon = prompt_icon (prompt);
	if (tui_nerd ())
		n += tui_put_ink (y, 0, w, "\xee\x82\xb6", bg, under, 0);
	else
		n += tui_put_ink (y, 0, w, " ", fg, bg, 0);
	if (*icon) {
		n += tui_put_ink (y, n, w - n, icon, fg, bg, 0);
		n += tui_put_ink (y, n, w - n, " ", fg, bg, 0);
	}
	n += tui_put_ink (y, n, w - n, label, fg, bg, TUI_BOLD);
	if (tui_nerd ())
		n += tui_put_ink (y, n, w - n, "\xee\x82\xb4", bg, under, 0);
	else
		n += tui_put_ink (y, n, w - n, " ", fg, bg, 0);
	free (label);
	term_move ((size_t) y, (size_t) n);
	term_apply_face (FACE_DEFAULT);
	term_addstr (" ");
	return (size_t) n + 1;
}

static void
draw_read (const char *prompt, const char *val, size_t prompt_len, const char *match,
	   size_t pointo, bool mark_active, size_t mark)
{
	size_t width = term_width ();
	size_t val_len = strlen (val);

	fill_minibuffer_lines (term_height () - 1, FACE_DEFAULT);
	if (tui_unicode () && prompt_len + 24 < width)
		prompt_len = draw_prompt_capsule (prompt);
	else {
		term_apply_face (FACE_MINIBUFFER_PROMPT);
		term_addstr (prompt);
		term_apply_face (FACE_DEFAULT);
	}

	/* cursor_col: display columns from start of val to the point. */
	size_t cursor_col = display_width_of (val, pointo);
	size_t avail = width > prompt_len ? width - prompt_len : 1;

	size_t margin = 1;
	size_t n = 0;		/* byte offset of the first visible character */
	size_t n_col = 0;	/* display column corresponding to n */

	if (prompt_len + cursor_col + 1 >= width) {
		margin++;
		term_addstr ("$");
		if (avail > 1)
			avail -= 1;
		size_t target = avail * 2 / 3;
		size_t bi = 0, dcol = 0;
		while (bi < val_len && cursor_col - dcol > target) {
			size_t char_len;
			uint32_t ch = utf8_decode (val, val_len, bi, &char_len);
			if (char_len == 0)
				break;
			dcol += (size_t) utf8_char_display_width (ch);
			bi += char_len;
		}
		n = bi;
		n_col = dcol;
	}

	if (mark_active && mark != pointo) {
		size_t r0 = MIN (mark, pointo), r1 = MAX (mark, pointo);
		size_t s0 = MAX (n, r0), s1 = MAX (n, r1);
		if (s0 > n)
			term_addnstr (val + n, s0 - n);
		if (s1 > s0) {
			term_apply_face (FACE_REGION);
			term_addnstr (val + s0, s1 - s0);
			term_apply_face (FACE_DEFAULT);
		}
		term_addstr (val + s1);
	} else
		term_addstr (val + n);
	term_addstr (match);

	/* Determine whether a right-overflow marker is needed. */
	size_t total_width = display_width_of (val, val_len);
	if (total_width - n_col + margin >= avail + 1) {
		term_move (term_height () - 1, width - 1);
		term_addstr ("$");
	}

	/* Place the cursor: prompt + margin + display columns from n to point. */
	term_set_cursor_visible (true);
	term_move (term_height () - 1, prompt_len + margin - 1 + (cursor_col - n_col));

	term_refresh ();
}

static void
maybe_close_popup (Completion *cp)
{
	Window *wp;
	Window *old_wp = cur_wp;
	if (cp != NULL && (cp->flags & COMPLETION_POPPEDUP) &&
	    (wp = window_find ("*Completions*")) != NULL) {
		window_set_current (wp);
		if (cp->flags & COMPLETION_CLOSE)
			funcall ("delete-window");
		else if (cp->old_bp != NULL && buffer_is_live (cp->old_bp)) {
			buffer_switch_to (cp->old_bp, true);
			if (cp->old_pt != NULL && cp->old_pt->bp == cp->old_bp)
				buffer_goto_offset (cp->old_bp, cp->old_pt->o);
		}
		window_set_current (old_wp);
		term_redisplay ();
	}
}

/* Per-session UTF-8 accumulator: feed one byte, return a complete
   character once one is available. */
typedef struct {
	unsigned char bytes[4];
	size_t n;
} Utf8Accum;

static bool
utf8_feed (Utf8Accum *acc, unsigned char b, char *out, size_t *out_len)
{
	if (acc->n == 0) {
		int need = utf8_seq_len (b);
		if (need <= 1) {
			out[0] = (char) b;
			*out_len = 1;
			return true;
		}
		acc->bytes[0] = b;
		acc->n = 1;
		return false;
	}

	if ((b & 0xC0) == 0x80) {
		acc->bytes[acc->n++] = b;
		size_t need = (size_t) utf8_seq_len (acc->bytes[0]);
		if (acc->n == need) {
			size_t char_len;
			uint32_t cp = utf8_decode ((const char *) acc->bytes, need, 0, &char_len);
			acc->n = 0;
			if (cp == UTF8_REPLACEMENT && char_len != need)
				return false; /* invalid sequence: discard */
			memcpy (out, acc->bytes, need);
			*out_len = need;
			return true;
		}
		return false;
	}

	/* Unexpected non-continuation byte: reset and retry. */
	acc->n = 0;
	return utf8_feed (acc, b, out, out_len);
}

typedef struct {
	char *a;		/* The text being edited; NULL when cancelled. */
	size_t pos;		/* Byte offset of the point in `a'. */
	bool mark_active;
	size_t mark;		/* Byte offset of the mark in `a'. */
	Completion *cp;
	int thistab, lasttab;
	Utf8Accum accum;
} ReadState;

static void
set_text (ReadState *st, char *s)
{
	free (st->a);
	st->a = s;
	st->mark_active = false;
}

static void
splice (ReadState *st, size_t from, size_t to, const char *ins, size_t ins_len)
{
	size_t len = strlen (st->a);
	char *s = xmalloc (len - (to - from) + ins_len + 1);
	memcpy (s, st->a, from);
	memcpy (s + from, ins, ins_len);
	memcpy (s + from + ins_len, st->a + to, len - to + 1);
	set_text (st, s);
}

static void
some_match (ReadState *st)
{
	Completion *cp = st->cp;
	StrBuf bs;
	sb_init (&bs);
	if (cp->flags & COMPLETION_FILENAME)
		sb_add (&bs, cp->path);
	sb_addn (&bs, cp->match, cp->matchsize);
	if (!str_has_prefix (st->a, bs.s))
		st->thistab = -1;
	set_text (st, sb_take (&bs));
	st->pos = strlen (st->a);
}

static void
do_got_tab (ReadState *st)
{
	Completion *cp = st->cp;
	if (cp == NULL) {
		ding ();
		return;
	}

	if (st->lasttab != -1 && st->lasttab != COMPLETION_NOTMATCHED
	    && (cp->flags & COMPLETION_POPPEDUP)) {
		completion_scroll_up ();
		st->thistab = st->lasttab;
	} else {
		st->thistab = (int) completion_try (cp, st->a, true);

		switch (st->thistab) {
		case COMPLETION_MATCHED:
			maybe_close_popup (cp);
			cp->flags &= ~COMPLETION_POPPEDUP;
			some_match (st);
			break;
		case COMPLETION_MATCHEDNONUNIQUE:
		case COMPLETION_NONUNIQUE:
			some_match (st);
			break;
		case COMPLETION_NOTMATCHED:
			ding ();
			break;
		default:
			break;
		}
	}
}

/* Insert a raw byte `c` (0x20–0xFF) at the point, accumulating
   multi-byte UTF-8 sequences before splicing them in. */
static void
other_key (ReadState *st, Keystroke c)
{
	if (c > 0xFF) {
		ding ();
		return;
	}

	char ch[4];
	size_t ch_len;
	if (!utf8_feed (&st->accum, (unsigned char) c, ch, &ch_len))
		return; /* still accumulating continuation bytes */

	splice (st, st->pos, st->pos, ch, ch_len);
	st->pos += ch_len;
}

static int reading = 0;

/* The prompt being read, drawn again for a frame. */
static struct LiveRead {
	const char *prompt;
	size_t prompt_len;
	const char *match;
	ReadState *st;
} live;

void
term_minibuf_repaint (void)
{
	if (!term_initialized ())
		return;
	if (live.st != NULL && live.st->a != NULL) {
		draw_read (live.prompt, live.st->a, live.prompt_len, live.match, live.st->pos,
			   live.st->mark_active, live.st->mark);
		return;
	}
	/* A picker draws its own input, as an overlay. */
	if (reading == 0 && echo_text != NULL)
		draw_echo ();
}

/* Is the minibuffer being read? */
bool
term_minibuf_active (void)
{
	return reading > 0;
}

void
term_minibuf_enter (void)
{
	reading++;
}

void
term_minibuf_leave (void)
{
	reading--;
}

char *
term_minibuf_read (const char *prompt, const char *val, long pos, Completion *cp, History *hp)
{
	reading++;
	if (hp != NULL)
		history_prepare (hp);

	ReadState st;
	st.a = xstrdup (val);
	st.mark_active = false;
	st.mark = 0;
	st.cp = cp;
	st.thistab = 0;
	st.lasttab = -1;
	st.accum.n = 0;
	char *saved = NULL;
	Keystroke c = 0;

	size_t prompt_len = display_width_of (prompt, strlen (prompt));
	struct LiveRead outer = live;
	int64_t outer_started = read_started;
	read_started = motion_now ();
	live.prompt = prompt;
	live.prompt_len = prompt_len;
	live.st = &st;
	st.pos = pos == LONG_MAX || pos < 0 ? strlen (st.a) : MIN ((size_t) pos, strlen (st.a));

	do {
		const char *s;
		switch (st.lasttab) {
		case COMPLETION_MATCHEDNONUNIQUE:
			s = " [Complete, but not unique]";
			break;
		case COMPLETION_NOTMATCHED:
			s = " [No match]";
			break;
		case COMPLETION_MATCHED:
			s = " [Sole completion]";
			break;
		default:
			s = "";
			break;
		}
		live.match = s;
		draw_read (prompt, st.a, prompt_len, s, st.pos, st.mark_active, st.mark);

		st.thistab = -1;
		size_t len = strlen (st.a);

		switch (c = getkeystroke (GETKEY_DEFAULT)) {
		case KBD_NOKEY:
		case KBD_RET:
			break;
		case KBD_CTRL | 'z':
			funcall ("suspend-emacs");
			break;
		case KBD_CANCEL:
			break;
		case KBD_CTRL | '@':
			st.mark = st.pos;
			st.mark_active = true;
			break;
		case KBD_CTRL | 'a':
		case KBD_HOME:
			st.pos = 0;
			break;
		case KBD_CTRL | 'e':
		case KBD_END:
			st.pos = len;
			break;
		case KBD_CTRL | 'b':
		case KBD_LEFT:
			if (st.pos > 0)
				st.pos = utf8_prev_char (st.a, len, st.pos);
			else
				ding ();
			break;
		case KBD_CTRL | 'f':
		case KBD_RIGHT:
			if (st.pos < len)
				st.pos = utf8_next_char (st.a, len, st.pos);
			else
				ding ();
			break;
		case KBD_META | 'w': {
			size_t from = st.mark_active ? MIN (st.pos, st.mark) : 0;
			size_t to = st.mark_active ? MAX (st.pos, st.mark) : len;
			if (to > from)
				kill_ring_set (st.a + from, to - from);
			else
				ding ();
			st.mark_active = false;
			break;
		}
		case KBD_CTRL | 'w':
			if (st.mark_active) {
				size_t from = MIN (st.pos, st.mark);
				size_t to = MAX (st.pos, st.mark);
				if (to > from) {
					kill_ring_set (st.a + from, to - from);
					splice (&st, from, to, "", 0);
					st.pos = from;
				} else
					ding ();
				st.mark_active = false;
			} else
				ding ();
			break;
		case KBD_CTRL | 'k':
			if (st.pos < len) {
				kill_ring_set (st.a + st.pos, len - st.pos);
				st.a[st.pos] = '\0';
			} else
				ding ();
			st.mark_active = false;
			break;
		case KBD_CTRL | 'y':
		case KBD_BRACKETED_PASTE: {
			st.accum.n = 0;
			size_t ins_len;
			char *text = minibuf_take_paste (c, &ins_len);
			if (ins_len > 0) {
				splice (&st, st.pos, st.pos, text, ins_len);
				st.pos += ins_len;
			}
			free (text);
			st.mark_active = false;
			break;
		}
		case KBD_BS:
			if (st.pos > 0) {
				size_t new_pos = utf8_prev_char (st.a, len, st.pos);
				splice (&st, new_pos, st.pos, "", 0);
				st.pos = new_pos;
			} else
				ding ();
			break;
		case KBD_CTRL | 'd':
		case KBD_DEL:
			if (st.pos < len)
				splice (&st, st.pos, utf8_next_char (st.a, len, st.pos), "", 0);
			else
				ding ();
			break;
		case KBD_META | 'v':
		case KBD_PGUP:
			if (cp == NULL) {
				ding ();
				break;
			}
			if (cp->flags & COMPLETION_POPPEDUP) {
				completion_scroll_down ();
				st.thistab = st.lasttab;
			}
			break;
		case KBD_CTRL | 'v':
		case KBD_PGDN:
			if (cp == NULL) {
				ding ();
				break;
			}
			if (cp->flags & COMPLETION_POPPEDUP) {
				completion_scroll_up ();
				st.thistab = st.lasttab;
			}
			break;
		case KBD_UP:
		case KBD_META | 'p':
			if (hp != NULL) {
				const char *elem = history_previous_element (hp);
				if (elem != NULL) {
					if (saved == NULL)
						saved = xstrdup (st.a);
					set_text (&st, xstrdup (elem));
					st.pos = strlen (st.a);
				}
			}
			break;
		case KBD_DOWN:
		case KBD_META | 'n':
			if (hp != NULL) {
				const char *elem = history_next_element (hp);
				if (elem != NULL)
					set_text (&st, xstrdup (elem));
				else if (saved != NULL) {
					set_text (&st, saved);
					saved = NULL;
				}
				st.pos = strlen (st.a);
			}
			break;
		case KBD_TAB:
			do_got_tab (&st);
			break;
		case ' ':
			if (cp != NULL) {
				do_got_tab (&st);
				break;
			}
			other_key (&st, c);
			break;
		default:
			other_key (&st, c);
			break;
		}

		st.lasttab = st.thistab;
	} while (c != KBD_RET && c != KBD_CANCEL);

	free (saved);
	if (c == KBD_CANCEL) {
		free (st.a);
		st.a = NULL;
	}

	live = outer;
	read_started = outer_started;
	reading--;
	minibuf_clear ();
	maybe_close_popup (cp);
	return st.a;
}
