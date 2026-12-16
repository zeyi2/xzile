/* Input handling for modal dialogs and interactive filters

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
#include "tui.h"

bool
tui_edit_filter (StrBuf *sb, size_t *pos, Utf8Pending *utf8, Keystroke key)
{
	size_t before = sb->len;
	if (key == (KBD_CTRL | 'y') || key == KBD_BRACKETED_PASTE) {
		utf8->n = 0;
		size_t len;
		char *text = minibuf_take_paste (key, &len);
		if (len > 0)
			sb_splice (sb, pos, *pos, *pos, text, len);
		free (text);
	} else if ((key == KBD_BS && *pos == 0) ||
		   ((key == KBD_DEL || key == (KBD_CTRL | 'd')) && *pos == before) ||
		   key == (KBD_CTRL | 'h') || !tui_edit_field (sb, pos, utf8, key, false))
		ding ();
	return sb->len != before;
}

static bool
dismiss_modal (const TuiEvent *ev, void *data)
{
	TuiModal *modal = data;
	if (ev->kind != TUI_PRESS)
		return false;
	modal->dismissed = true;
	return true;
}

void
tui_modal_render (TuiModal *modal, TuiKey key, int min_width, int max_width, int height,
		  TuiPanel panel, TuiNode *body)
{
	modal->cursor_on = false;
	if (modal->opened_at == 0)
		modal->opened_at = motion_now ();
	/* The backdrop darkens, and the panel rises into place as it fades
	   in. */
	double in = tui_ease_out (motion_progress (modal->opened_at, 220));
	TuiRect full = { 0, 0, (int) term_width (), (int) term_height () };
	TuiRegionSpec back = { .key = key, .handler = dismiss_modal, .data = modal, .opaque = true };
	int under = tui_face_bg (FACE_DEFAULT);
	if (term_get_capabilities ()->has_colors && under != TUI_NO_COLOR) {
		tui_tint (full, under, TUI_NO_COLOR, 0.6 * in);
		tui_tint (full, TUI_NO_COLOR, tui_mix (under, VCOLOR_RGB (0, 0, 0), 0.6), 0.5 * in);
	} else
		tui_dim (full);
	tui_region (full, &back);
	int w = MIN (full.w, MIN (MAX (full.w - 8, min_width), max_width));
	int h = MIN (height, MAX (full.h - 2, 0));
	panel.border = TUI_BORDER_ROUNDED;
	panel.face = FACE_TUI_PANEL;
	panel.border_face = FACE_TUI_BORDER;
	panel.pad_x = 1;
	TuiRegionSpec frame = { .key = key + 1, .opaque = true };
	TuiRect at = { (full.w - w) / 2, (full.h - h) / 2, w, h };
	int rise = (int) ((1 - in) * 2 + 0.5);
	if (at.y + rise + h <= full.h)
		at.y += rise;
	tui_render (tui_clickable (&frame, tui_panel (&panel, body)), at);
	if (in < 1 && under != TUI_NO_COLOR)
		tui_tint (at, under, under, 0.8 * (1 - in));
	/* Resize and subprocess redraws also paint overlays between keystrokes. */
	if (modal->cursor_on)
		term_move ((size_t) modal->cursor_y, (size_t) modal->cursor_x);
	term_set_cursor_visible (modal->cursor_on);
}

Keystroke
tui_modal_key (TuiModal *modal, bool voice)
{
	for (;;) {
		term_redisplay ();
		term_refresh ();
		Keystroke key = getkeystroke (voice && speech_active () ? 80 : GETKEY_DEFAULT);
		if (key == KBD_NOKEY) {
			if (term_input_eof ())
				return KBD_NOKEY;
			continue;
		}
		if (!KBD_IS_MOUSE (key))
			return key;
		tui_dispatch_mouse (key);
		const char *cmd = take_mouse_command ();
		if (voice && cmd != NULL && str_eq (cmd, "speech-input")) {
			speech_after_command ();
			funcall ("speech-input");
		}
		if (modal->dismissed) {
			tui_forget (modal);
			return KBD_NOKEY;
		}
	}
}
