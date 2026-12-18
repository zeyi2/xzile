/* Key bindings and extended commands

   Copyright (c) 1997-2021 Free Software Foundation, Inc.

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

#include <assert.h>
#include <ctype.h>

/*--------------------------------------------------------------------------
 * Key binding.
 *--------------------------------------------------------------------------*/

typedef struct {
	Keystroke key;
	Binding *binding;
} BindEntry;

struct Binding {
	LispFunc *func;		/* (Leaf node): the function. */
	BindEntry *map;		/* (Other node): key codes to bindings, sorted by key. */
	size_t n, cap;
	bool has_map;
	LispFunc *default_func;	/* (Keymap root): for otherwise unbound keys. */
	/* Note: the root is always a non-leaf node. */
};

static Binding *root_bindings;

static Binding *
binding_new (void)
{
	Binding *b = xzalloc (sizeof (Binding));
	b->has_map = true;
	return b;
}

static void
binding_free (Binding *b)
{
	for (size_t i = 0; i < b->n; i++)
		binding_free (b->map[i].binding);
	free (b->map);
	free (b);
}

static void
binding_clear_map (Binding *b)
{
	for (size_t i = 0; i < b->n; i++)
		binding_free (b->map[i].binding);
	free (b->map);
	b->map = NULL;
	b->n = b->cap = 0;
	b->has_map = false;
}

static size_t
binding_lower_bound (const Binding *b, Keystroke key)
{
	size_t lo = 0, hi = b->n;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (b->map[mid].key < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static Binding *
binding_get (const Binding *b, Keystroke key)
{
	size_t i = binding_lower_bound (b, key);
	return i < b->n && b->map[i].key == key ? b->map[i].binding : NULL;
}

static void
binding_put (Binding *b, Keystroke key, Binding *child)
{
	size_t i = binding_lower_bound (b, key);
	if (b->n == b->cap) {
		b->cap = b->cap ? b->cap * 2 : 8;
		b->map = xrealloc (b->map, b->cap * sizeof (BindEntry));
	}
	memmove (b->map + i + 1, b->map + i, (b->n - i) * sizeof (BindEntry));
	b->map[i].key = key;
	b->map[i].binding = child;
	b->n++;
	b->has_map = true;
}

static Binding *
binding_find (Binding *b, const Keystroke *keys, size_t n)
{
	if (n == 0)
		/* No more keys: either we found a binding, or we're part-way
		 * through a prefix. */
		return b;
	Binding *p = binding_get (b, keys[0]);
	return p == NULL ? NULL : binding_find (p, keys + 1, n - 1);
}

static void
binding_bind (Binding *b, const Keystroke *keys, size_t n, LispFunc *func)
{
	/* If we are on the last keystroke, insert the function. */
	if (n == 0) {
		binding_clear_map (b); /* Erase any previous suffixes. */
		b->func = func;
		return;
	}

	Binding *branch = binding_get (b, keys[0]);

	/* If this is part of a new prefix, add a new branch. */
	if (branch == NULL) {
		branch = binding_new ();
		binding_put (b, keys[0], branch);
	} else {
		/* Erase any previous binding the current key might have had. */
		branch->func = NULL;
		branch->has_map = true;
	}

	/* We have more keystrokes: recurse. */
	binding_bind (branch, keys + 1, n - 1, func);
}

enum Lookup { LOOKUP_UNDEFINED, LOOKUP_FUNCTION, LOOKUP_PREFIX };

/* Look up a key sequence in the current buffer's keymap, then in the
   global one; a local prefix shadows a global binding. */
static enum Lookup
lookup_in (Binding *map, const KeyVec *keys, LispFunc **f)
{
	Binding *p = map != NULL ? binding_find (map, keys->v, keys->n) : NULL;
	if (p == NULL)
		return LOOKUP_UNDEFINED;
	if (p->func != NULL) {
		*f = p->func;
		return LOOKUP_FUNCTION;
	}
	return p->has_map && p->n > 0 ? LOOKUP_PREFIX : LOOKUP_UNDEFINED;
}

static enum Lookup
lookup_keys (const KeyVec *keys, LispFunc **f)
{
	*f = NULL;
	Binding *local_map = cur_bp != NULL ? cur_bp->keymap : NULL;
	enum Lookup local = lookup_in (local_map, keys, f);
	if (local != LOOKUP_UNDEFINED)
		return local;
	/* A local default takes every single key it does not bind, except
	   mouse events. */
	if (local_map != NULL && local_map->default_func != NULL && keys->n == 1 &&
	    !KBD_IS_MOUSE (keys->v[0])) {
		*f = local_map->default_func;
		return LOOKUP_FUNCTION;
	}
	return lookup_in (root_bindings, keys, f);
}

Keystroke
binding_completion (const char *a)
{
	StrBuf b;
	sb_init (&b);

	if (lastflag & FLAG_SET_UNIARG) {
		long arg = last_uniarg < 0 ? -last_uniarg : last_uniarg;
		do {
			char *s = xasprintf ("%c %s", (int) (arg % 10 + '0'), b.s);
			sb_free (&b);
			sb_init (&b);
			sb_add (&b, s);
			free (s);
			arg /= 10;
		} while (arg != 0);

		if (last_uniarg < 0) {
			char *s = xstrcat3 ("- ", b.s, "");
			sb_free (&b);
			sb_init (&b);
			sb_add (&b, s);
			free (s);
		}
	}

	bool cu = (lastflag & (FLAG_SET_UNIARG | FLAG_UNIARG_EMPTY)) ==
		(FLAG_SET_UNIARG | FLAG_UNIARG_EMPTY);
	minibuf_write ("%s%s%s-", cu ? "C-u " : "", b.s, a);
	sb_free (&b);
	Keystroke key = getkey (GETKEY_DEFAULT);
	minibuf_clear ();

	return key;
}

/* Key hints: when no key follows a prefix such as C-x for a moment, a
   panel shows the keys that may, and what they do. */

#define HINT_NAME_COLS 30

typedef struct {
	Keystroke key;
	char *keys;
	const char *name;	/* The command, or NULL for a prefix. */
	size_t more;		/* For a prefix: the keys after it. */
} KeyHint;

typedef struct {
	const char *prefix;
	KeyHint *v;
	size_t n;
	int64_t opened_at;
	TuiRect bounds;
	Keystroke picked;
} HintPanel;

static void
hints_add (HintPanel *p, size_t *cap, const Binding *node)
{
	if (node == NULL || !node->has_map)
		return;
	for (size_t i = 0; i < node->n; i++) {
		Keystroke key = node->map[i].key;
		const Binding *b = node->map[i].binding;
		if (KBD_IS_MOUSE (key) || (b->func == NULL && b->n == 0))
			continue;
		bool seen = false;
		for (size_t j = 0; j < p->n && !seen; j++)
			seen = p->v[j].key == key;
		if (seen)
			continue;
		if (p->n == *cap) {
			*cap = *cap ? *cap * 2 : 32;
			p->v = xrealloc (p->v, *cap * sizeof (KeyHint));
		}
		p->v[p->n++] = (KeyHint) { key, chordtodesc (key), b->func != NULL ? b->func->name : NULL, b->n };
	}
}

/* Draw `name' in at most `w' columns, cut short with an ellipsis. */
static int
put_fitted (int y, int x, int w, const char *name, int fg, unsigned flags)
{
	size_t len = strlen (name);
	if (w <= 0)
		return 0;
	if (tui_width (name, len) <= w)
		return tui_put_ink (y, x, w, name, fg, TUI_NO_COLOR, flags);
	size_t cut = 0;
	for (size_t i = 1; i < len; i++)
		if ((name[i] & 0xc0) != 0x80) {
			if (tui_width (name, i) > w - 1)
				break;
			cut = i;
		}
	char *s = xasprintf ("%.*s%s", (int) cut, name, tui_unicode () ? "\xe2\x80\xa6" : "~");
	int n = tui_put_ink (y, x, w, s, fg, TUI_NO_COLOR, flags);
	free (s);
	return n;
}

/* Plain keys first, then those with modifiers; each by name. */
static int
hint_cmp (const void *a, const void *b)
{
	const KeyHint *x = a, *y = b;
	bool mx = (x->key & (KBD_CTRL | KBD_META)) != 0, my = (y->key & (KBD_CTRL | KBD_META)) != 0;
	if (mx != my)
		return mx ? 1 : -1;
	size_t lx = strlen (x->keys), ly = strlen (y->keys);
	if (lx != ly)
		return lx < ly ? -1 : 1;
	return strcmp (x->keys, y->keys);
}

static bool
hint_event (const TuiEvent *ev, void *data)
{
	HintPanel *p = data;
	if (ev->kind == TUI_PRESS && ev->b)
		p->picked = (Keystroke) ev->a;
	return true;
}

static int
hint_width (const KeyHint *h, int cap)
{
	char more[32];
	const char *name = h->name;
	if (name == NULL) {
		snprintf (more, sizeof more, "+%zu more", h->more);
		name = more;
	}
	return tui_keycap_width (h->keys) + 1 + MIN (tui_width (name, strlen (name)), cap);
}

static void
draw_hints (void *data)
{
	HintPanel *p = data;
	int w = (int) term_width (), h = (int) term_height ();
	p->bounds = (TuiRect) { 0, 0, 0, 0 };
	if (w < 30 || h < 10 || p->n == 0)
		return;
	size_t cy, cx;
	term_get_cursor (&cy, &cx);
	bool u = tui_unicode ();
	bool colors = term_get_capabilities ()->has_colors;
	int panel = tui_face_bg (FACE_TUI_PANEL);
	int text = tui_face_fg (FACE_TUI_PANEL);
	int muted = tui_face_fg (FACE_TUI_MUTED);
	int acc = tui_legible (tui_face_fg (FACE_TUI_KEY), panel, 3);

	/* The fewest rows for every key to fit, with each column as wide as
	   its widest; names are cut shorter, down to a point, if need be. */
	int gap = 3, inner = w - 4;
	int max_rows = MAX (2, MIN (h / 2 - 3, 12));
	int *colw = xzalloc ((p->n + 1) * sizeof (int));
	int rows = max_rows, cols = 1, cap = 14;
	bool fits = false;
	for (int c = HINT_NAME_COLS; c >= 14 && !fits; c -= 2)
		for (int r = 1; r <= max_rows && !fits; r++) {
			int nc = (int) ((p->n + (size_t) r - 1) / (size_t) r), total = -gap;
			for (int k = 0; k < nc; k++) {
				int cw = 0;
				for (size_t i = (size_t) k * (size_t) r; i < p->n && i < (size_t) (k + 1) * (size_t) r; i++)
					cw = MAX (cw, hint_width (&p->v[i], c));
				total += cw + gap;
			}
			if (total <= inner) {
				fits = true;
				rows = r;
				cols = nc;
				cap = c;
			}
		}
	if (!fits) {
		/* As many columns as fit, and a count of the rest. */
		cols = 0;
		for (int total = -gap; (size_t) cols * (size_t) rows < p->n; cols++) {
			int cw = 0;
			for (size_t i = (size_t) cols * (size_t) rows; i < p->n && i < (size_t) (cols + 1) * (size_t) rows; i++)
				cw = MAX (cw, hint_width (&p->v[i], cap));
			if (total + cw + gap > inner && cols > 0)
				break;
			total += cw + gap;
		}
	}
	for (int k = 0; k < cols; k++)
		for (size_t i = (size_t) k * (size_t) rows; i < p->n && i < (size_t) (k + 1) * (size_t) rows; i++)
			colw[k] = MIN (MAX (colw[k], hint_width (&p->v[i], cap)), inner);
	size_t slots = (size_t) rows * (size_t) cols;
	bool overflow = p->n > slots;

	bool lip = u && colors;
	int height = rows + 2 + (lip ? 1 : 0);
	int y = h - 2 - height;
	if (y < 0) {
		free (colw);
		return;
	}
	p->bounds = (TuiRect) { 0, y, w, height };
	TuiRegionSpec background = { TUI_KEY (0x6b, 0), hint_event, p, 0, 0, 0, TUI_CURSOR_DEFAULT, true };
	tui_region (p->bounds, &background);
	TuiRect body = p->bounds;
	if (lip) {
		for (int x = 0; x < w; x++)
			tui_put_ink (y, x, 1, "\xe2\x96\x81", panel, TUI_NO_COLOR, 0);
		body.y++;
		body.h--;
	}
	tui_clear (body, FACE_TUI_PANEL);

	/* The header: the prefix, breathing, and how many keys follow it. */
	int hy = body.y, x = 2;
	TuiIcon icon = tui_icon_named ("key");
	if (*icon.glyph) {
		x += tui_put_ink (hy, x, w - x, icon.glyph, icon.color, TUI_NO_COLOR, 0);
		x += tui_put_ink (hy, x, w - x, " ", text, TUI_NO_COLOR, 0);
	}
	x += tui_put_keycap (hy, x, w - x, p->prefix, motion_breath (2400, 0) > 0.5);
	char *count = xasprintf ("  %zu key%s", p->n, p->n == 1 ? "" : "s");
	x += tui_put_ink (hy, x, w - x, u ? "  \xe2\x80\xa6" : "  ...", acc, TUI_NO_COLOR, TUI_BOLD);
	x += tui_put_ink (hy, x, w - x, count, muted, TUI_NO_COLOR, 0);
	free (count);
	const char *tip = "type a key, or click one";
	int tw = tui_width (tip, strlen (tip));
	if (w - 2 - tw > x + 4)
		tui_put_ink (hy, w - 2 - tw, tw, tip, tui_mix (panel, muted, 0.75), TUI_NO_COLOR, 0);

	/* The keys, down the columns. */
	for (size_t i = 0; i < slots && i < p->n; i++) {
		int col = (int) (i / (size_t) rows), row = (int) (i % (size_t) rows);
		int ix = 2, iy = body.y + 1 + row;
		for (int k = 0; k < col; k++)
			ix += colw[k] + gap;
		int cw = colw[col];
		if (overflow && i == slots - 1) {
			char more[48];
			snprintf (more, sizeof more, "%s %zu more", u ? "\xe2\x80\xa6" : "...", p->n - slots + 1);
			tui_put_ink (iy, ix, cw, more, muted, TUI_NO_COLOR, 0);
			break;
		}
		const KeyHint *k = &p->v[i];
		TuiKey key = TUI_KEY (0x6b, 1 + i);
		bool hot = tui_hovered (key);
		int n = tui_put_keycap (iy, ix, cw, k->keys, hot);
		n += tui_put_ink (iy, ix + n, cw - n, " ", text, TUI_NO_COLOR, 0);
		if (k->name != NULL)
			n += put_fitted (iy, ix + n, cw - n, k->name, text, hot ? TUI_UNDERLINE : 0);
		else {
			char more[32];
			snprintf (more, sizeof more, "+%zu more", k->more);
			n += tui_put_ink (iy, ix + n, cw - n, more, acc, TUI_NO_COLOR, TUI_BOLD | (hot ? TUI_UNDERLINE : 0));
		}
		TuiRegionSpec spec = { key, hint_event, p, 0, (long) k->key, 1, TUI_CURSOR_POINTER, true };
		tui_region ((TuiRect) { ix, iy, n, 1 }, &spec);
	}

	free (colw);
	double open = tui_ease_out (motion_progress (p->opened_at, 160));
	if (open < 1) {
		int under = tui_face_bg (FACE_DEFAULT);
		tui_tint (p->bounds, under, under, 1 - open);
	}
	term_move (cy, cx);
}

/* The delay before key hints show, in ms, or -1 for never. */
static int
hint_delay (void)
{
	const char *v = get_variable ("key-hint-delay");
	long ms;
	if (v == NULL || strcmp (v, "nil") == 0 || !parse_long (v, &ms) || ms < 0)
		return -1;
	return (int) MIN (ms, 60000L);
}

/* Read the key after the prefix `keys', shown as `desc'; after a
   moment with no key, show what may follow. */
static Keystroke
read_after_prefix (const KeyVec *keys, const char *desc)
{
	int delay = keys != NULL && !term_input_eof () ? hint_delay () : -1;
	if (delay < 0)
		return binding_completion (desc);

	minibuf_write ("%s-", desc);
	Keystroke key = getkey (delay);
	if (key != KBD_NOKEY) {
		minibuf_clear ();
		return key;
	}

	HintPanel p = { .prefix = desc, .opened_at = motion_now (), .picked = KBD_NOKEY };
	size_t cap = 0;
	Binding *local = cur_bp != NULL && cur_bp->keymap != NULL ? binding_find (cur_bp->keymap, keys->v, keys->n) : NULL;
	hints_add (&p, &cap, local);
	hints_add (&p, &cap, binding_find (root_bindings, keys->v, keys->n));
	qsort (p.v, p.n, sizeof (KeyHint), hint_cmp);

	tui_overlay_push (draw_hints, &p);
	for (;;) {
		key = getkey (GETKEY_DEFAULT);
		size_t y, x;
		if (KBD_IS_MOUSE (key) && p.bounds.h > 0 && term_mouse_position (&y, &x) &&
		    (tui_captured () || (y >= (size_t) p.bounds.y && y < (size_t) (p.bounds.y + p.bounds.h)))) {
			p.picked = KBD_NOKEY;
			tui_dispatch_mouse (key);
			if (p.picked != KBD_NOKEY) {
				key = p.picked;
				break;
			}
			continue;
		}
		break;
	}
	tui_overlay_pop (draw_hints, &p);
	tui_forget (&p);
	minibuf_clear ();
	for (size_t i = 0; i < p.n; i++)
		free (p.v[i].keys);
	free (p.v);
	return key;
}
/* Get a key sequence from the keyboard; the sequence returned
   has at most the last stroke unbound. */
void
get_key_sequence (KeyVec *keys)
{
	keys->v = NULL;
	keys->n = keys->cap = 0;

	/* Follow files changed on disk while waiting for a command. */
	clipboard_flush ();
	Keystroke key;
	for (bool all = false;; all = true) {
		if (buffers_check_disk (all) && (thisflag & FLAG_NEED_RESYNC))
			window_resync (cur_wp);
		lsp_idle ();
		int delay;
		do {
			delay = window_drag_delay ();
			key = getkey (delay >= 0 ? delay : term_input_eof () ? GETKEY_DEFAULT : 1000);
		} while (key == KBD_NOKEY && delay >= 0);
		if (key != KBD_NOKEY)
			break;
	}
	if (key != KBD_DRAG_MOUSE_1)
		window_stop_drag ();
	kv_push (keys, key);
	LispFunc *f;
	while (lookup_keys (keys, &f) == LOOKUP_PREFIX) {
		char *desc = keyvectodesc (keys);
		kv_push (keys, read_after_prefix (keys, desc));
		free (desc);
	}
}

LispFunc *
get_function_by_keys (const KeyVec *keys)
{
	/* Detect Meta-digit */
	bool local_default = cur_bp != NULL && cur_bp->keymap != NULL && cur_bp->keymap->default_func != NULL;
	if (keys->n == 1 && !local_default) {
		Keystroke key = keys->v[0];
		if ((key & KBD_META) &&
		    (isdigit ((int) (key & 0xff)) || (key & 0xff) == '-'))
			return lisp_func_find ("universal-argument");
	}

	/* See if we've got a valid key sequence */
	LispFunc *f;
	return lookup_keys (keys, &f) == LOOKUP_FUNCTION ? f : NULL;
}

Binding *
keymap_new (void)
{
	return binding_new ();
}

void
keymap_set_default (Binding *map, const char *func_name)
{
	map->default_func = lisp_func_find (func_name);
	assert (map->default_func != NULL);
}

void
keymap_bind (Binding *map, const char *keystr, const char *func_name)
{
	KeyVec keys;
	LispFunc *f = lisp_func_find (func_name);
	assert (f != NULL);
	if (keystrtovec (keystr, &keys)) {
		binding_bind (map, keys.v, keys.n, f);
		kv_free (&keys);
	}
}

static bool
self_insert_command (void)
{
	bool ret = true;
	/* Mask out ~KBD_CTRL to allow control sequences to be themselves. */
	Keystroke key = lastkey () & ~KBD_CTRL;
	cur_bp->mark_active = false;
	if (key <= 0xff) {
		if (isspace ((int) key) && cur_bp->autofill)
			ret = fill_break_line () >= 0;
		buffer_insert_char (cur_bp, (char) key);
	} else {
		ding ();
		ret = false;
	}

	return ret;
}

static bool
bracketed_paste_command (void)
{
	char *text = term_take_pending_paste ();
	if (text == NULL || text[0] == '\0') {
		free (text);
		return true;
	}
	if (shell_char_mode (cur_bp)) {
		shell_send_paste (cur_bp, text);
		free (text);
		return true;
	}

	bool ok = false;
	if (!buffer_warn_if_readonly (cur_bp)) {
		cur_bp->mark_active = false;
		const char *eol = eol_lf;
		if (strstr (text, "\r\n") != NULL)
			eol = eol_crlf;
		else if (strchr (text, '\r') != NULL)
			eol = eol_cr;
		ok = buffer_insert_estr (cur_bp, ev_of (text, strlen (text), eol));
		if (ok && cur_wp != NULL && cur_wp->bp == cur_bp &&
		    cur_wp->topdelta >= cur_wp->eheight &&
		    !preview_showing (cur_bp)) {
			window_resync (cur_wp);
			if (cur_wp->topdelta >= cur_wp->eheight)
				recenter (cur_wp);
		}
	}
	free (text);
	return ok;
}

static LispFunc *last_command_fn;
static LispFunc *this_command_fn;

LispFunc *
last_command (void)
{
	return last_command_fn;
}

void
set_this_command (LispFunc *cmd)
{
	this_command_fn = cmd;
}

/* How many commands are running, one inside another. */
static int command_depth;

bool
command_running (void)
{
	return command_depth > 0;
}

bool
call_command (LispFunc *f, long uniarg, Args *args)
{
	thisflag = lastflag & FLAG_DEFINING_MACRO;
	undo_start_sequence ();

	/* Reset last_uniarg before function call, so recursion (e.g. in
	   macros) works. */
	if (!(thisflag & FLAG_SET_UNIARG))
		last_uniarg = 1;

	unsigned long win_id_before = cur_wp != NULL ? cur_wp->id : 0;
	Buffer *bp_before = cur_bp;
	size_t pt_before = cur_bp != NULL ? buffer_pt (cur_bp) : 0;
	size_t changes_before = cur_bp != NULL ? cur_bp->changes : 0;

	/* Execute the command. */
	this_command_fn = f;
	command_depth++;
	bool ok = f->func (uniarg, args);
	command_depth--;
	last_command_fn = this_command_fn;

	/* Only add keystrokes if we were already in macro defining mode
	   before the function call, to cope with start-kbd-macro. */
	if (lastflag & thisflag & FLAG_DEFINING_MACRO)
		add_cmd_to_macro ();

	undo_end_sequence ();
	lastflag = thisflag;

	if (command_depth == 0) {
		/* If a window was resized smaller than its topdelta, its top
		   stayed anchored and point may be off screen; bring point
		   back into view as soon as a command moves or edits there. */
		if (cur_wp != NULL && cur_wp->id == win_id_before &&
		    cur_bp != NULL && cur_bp == bp_before && cur_wp->bp == cur_bp &&
		    cur_wp->topdelta >= cur_wp->eheight &&
		    !shell_char_mode (cur_bp) && !preview_showing (cur_bp) &&
		    (buffer_pt (cur_bp) != pt_before || cur_bp->changes != changes_before)) {
			window_resync (cur_wp);
			if (cur_wp->topdelta >= cur_wp->eheight)
				recenter (cur_wp);
		}
		speech_after_command ();
		lsp_after_command ();
		session_after_command ();
	}
	return ok;
}

/* A command a click on the screen asks for, to run as if by a key. */
static const char *mouse_command;

void
run_command_after_click (const char *name)
{
	mouse_command = name;
}

const char *
take_mouse_command (void)
{
	const char *name = mouse_command;
	mouse_command = NULL;
	return name;
}

/* Terminals report repeats as individual keys, without a key-up event.
   Only accelerate live input; macros and prefix counts must stay exact. */
static long
selection_repeat (const LispFunc *f, const KeyVec *keys)
{
	static int64_t start, previous;
	static int remainder;
	static Keystroke key;
	if (!cur_bp->mark_active || keys->n != 1 || command_depth ||
	    (lastflag & FLAG_DEFINING_MACRO) ||
	    (!str_eq (f->name, "next-line") && !str_eq (f->name, "previous-line"))) {
		key = KBD_NOKEY;
		return last_uniarg;
	}
	int64_t now = monotonic_ms ();
	if (key != keys->v[0] || last_command () != f || now - previous > 120)
		start = now;
	key = keys->v[0];
	previous = now;
	return selection_step (now - start, &remainder);
}

void
get_and_run_command (void)
{
	KeyVec keys;
	get_key_sequence (&keys);
	if (keys.n == 1 && keys.v[0] == KBD_BRACKETED_PASTE) {
		thisflag = lastflag & FLAG_DEFINING_MACRO;
		undo_start_sequence ();
		if (!(thisflag & FLAG_SET_UNIARG))
			last_uniarg = 1;
		bracketed_paste_command ();
		undo_end_sequence ();
		lastflag = thisflag;
		kv_free (&keys);
		return;
	}

	/* Mouse events on a control drawn by the toolkit, such as a scroll
	   bar, go to it. */
	LispFunc *f = NULL;
	mouse_command = NULL;
	if (keys.n == 1 && KBD_IS_MOUSE (keys.v[0]) && tui_dispatch_mouse (keys.v[0])) {
		if (mouse_command == NULL || (f = lisp_func_find (mouse_command)) == NULL) {
			kv_free (&keys);
			return;
		}
		goto run;
	}

	/* Mouse events for a terminal program go straight to it; others
	   that have no command, such as releases, are ignored. */
	if (keys.n == 1 && KBD_IS_MOUSE (keys.v[0]) && shell_mouse (keys.v[0])) {
		kv_free (&keys);
		return;
	}

	/* The completion popup takes the keys that move in it. */
	if (keys.n == 1)
		f = lsp_popup_command (keys.v[0]);
	if (f == NULL)
		f = get_function_by_keys (&keys);
	if (f == NULL && keys.n == 1 && KBD_IS_MOUSE (keys.v[0])) {
		kv_free (&keys);
		return;
	}

run:
	minibuf_clear ();
	if (f != NULL) {
		winhist_before_command ();
		if (lastflag & FLAG_SET_UNIARG)
			call_command (f, last_uniarg, NULL);
		else {
			Args *args = args_new ();
			call_command (f, selection_repeat (f, &keys), args);
			args_free (args);
		}
		winhist_after_command ();
	} else {
		char *desc = keyvectodesc (&keys);
		minibuf_error ("%s is undefined", desc);
		free (desc);
	}
	kv_free (&keys);
}

static const struct {
	const char *keys;
	const char *func;
} default_bindings[] = {
	{ "\\M-m", "back-to-indentation" },
	{ "\\LEFT", "backward-char" },
	{ "\\C-b", "backward-char" },
	{ "\\BACKSPACE", "backward-delete-char" },
	{ "\\M-\\BACKSPACE", "backward-kill-word" },
	{ "\\M-{", "backward-paragraph" },
	{ "\\C-\\UP", "backward-paragraph" },
	{ "\\C-\\M-b", "backward-sexp" },
	{ "\\M-b", "backward-word" },
	{ "\\M-<", "beginning-of-buffer" },
	{ "\\HOME", "beginning-of-line" },
	{ "\\C-a", "beginning-of-line" },
	{ "\\C-xrl", "bookmark-bmenu-list" },
	{ "\\C-xrb", "bookmark-jump" },
	{ "\\C-xrm", "bookmark-set" },
	{ "\\C-xe", "call-last-kbd-macro" },
	{ "\\M-c", "capitalize-word" },
	{ "\\M-w", "copy-region-as-kill" },
	{ "\\C-xrs", "copy-to-register" },
	{ "\\C-xrx", "copy-to-register" },
	{ "\\C-x\\C-o", "delete-blank-lines" },
	{ "\\DELETE", "delete-char" },
	{ "\\C-d", "delete-char" },
	{ "\\M-\\\\", "delete-horizontal-space" },
	{ "\\C-x1", "delete-other-windows" },
	{ "\\C-x0", "delete-window" },
	{ "\\C-xd", "dired" },
	{ "\\C-xg", "magit-status" },
	{ "\\C-xm", "mail" },
	{ "\\C-xt", "todo" },
	{ "\\C-x\\M-g", "magit-dispatch" },
	{ "\\C-x\\C-j", "dired-jump" },
	{ "\\C-x`", "next-error" },
	{ "\\M-gn", "next-error" },
	{ "\\M-g\\M-n", "next-error" },
	{ "\\M-gp", "previous-error" },
	{ "\\M-g\\M-p", "previous-error" },
	{ "\\C-hb", "describe-bindings" },
	{ "\\F1b", "describe-bindings" },
	{ "\\C-hf", "describe-function" },
	{ "\\F1f", "describe-function" },
	{ "\\C-hk", "describe-key" },
	{ "\\F1k", "describe-key" },
	{ "\\C-hv", "describe-variable" },
	{ "\\F1v", "describe-variable" },
	{ "\\C-x\\C-l", "downcase-region" },
	{ "\\M-\\TAB", "lsp-complete" },
	{ "\\M-.", "lsp-find-definition" },
	{ "\\M-?", "lsp-find-references" },
	{ "\\M-,", "lsp-pop-back" },
	{ "\\F2", "lsp-rename" },
	{ "\\M-l", "downcase-word" },
	{ "\\C-x,", "duplicate-line" },
	{ "\\C-x)", "end-kbd-macro" },
	{ "\\M->", "end-of-buffer" },
	{ "\\END", "end-of-line" },
	{ "\\C-e", "end-of-line" },
	{ "\\C-x^", "enlarge-window" },
	{ "\\C-x}", "enlarge-window-horizontally" },
	{ "\\C-x\\C-x", "exchange-point-and-mark" },
	{ "\\M-x", "execute-extended-command" },
	{ "\\M-q", "fill-paragraph" },
	{ "\\C-x\\C-v", "find-alternate-file" },
	{ "\\C-x\\C-f", "find-file" },
	{ "\\C-x\\C-r", "find-file-read-only" },
	{ "\\RIGHT", "forward-char" },
	{ "\\C-f", "forward-char" },
	{ "\\M-}", "forward-paragraph" },
	{ "\\C-\\DOWN", "forward-paragraph" },
	{ "\\C-\\M-f", "forward-sexp" },
	{ "\\M-f", "forward-word" },
	{ "\\M-gg", "goto-line" },
	{ "\\M-g\\M-g", "goto-line" },
	{ "\\TAB", "indent-for-tab-command" },
	{ "\\C-xi", "insert-file" },
	{ "\\C-xri", "insert-register" },
	{ "\\C-xrg", "insert-register" },
	{ "\\C-r", "isearch-backward" },
	{ "\\C-\\M-r", "isearch-backward-regexp" },
	{ "\\C-s", "isearch-forward" },
	{ "\\C-\\M-s", "isearch-forward-regexp" },
	{ "\\M-\\SPC", "just-one-space" },
	{ "\\C-g", "keyboard-quit" },
	{ "\\C-xk", "kill-buffer" },
	{ "\\C-k", "kill-line" },
	{ "\\C-w", "kill-region" },
	{ "\\C-\\M-k", "kill-sexp" },
	{ "\\M-d", "kill-word" },
	{ "\\C-x\\C-b", "list-buffers" },
	{ "\\M-h", "mark-paragraph" },
	{ "\\C-\\M-@", "mark-sexp" },
	{ "\\C-xh", "mark-whole-buffer" },
	{ "\\M-@", "mark-word" },
	{ "\\M-\\DOWN", "move-text-down" },
	{ "\\M-\\UP", "move-text-up" },
	{ "\\RET", "newline" },
	{ "\\C-j", "newline-and-indent" },
	{ "\\C-x\\RIGHT", "next-buffer" },
	{ "\\DOWN", "next-line" },
	{ "\\C-n", "next-line" },
	{ "\\C-o", "open-line" },
	{ "\\C-xo", "other-window" },
	{ "\\C-x\\LEFT", "previous-buffer" },
	{ "\\UP", "previous-line" },
	{ "\\C-p", "previous-line" },
	{ "\\M-%", "query-replace" },
	{ "\\C-q", "quoted-insert" },
	{ "\\C-l", "recenter" },
	{ "\\C-x\\C-s", "save-buffer" },
	{ "\\C-x\\C-c", "save-buffers-kill-emacs" },
	{ "\\C-xs", "save-some-buffers" },
	{ "\\PRIOR", "scroll-down" },
	{ "\\M-v", "scroll-down" },
	{ "\\NEXT", "scroll-up" },
	{ "\\MOUSE1", "mouse-set-point" },
	{ "\\DRAGMOUSE1", "mouse-drag-region" },
	{ "\\WHEELUP", "mwheel-scroll-down" },
	{ "\\WHEELDOWN", "mwheel-scroll-up" },
	{ "\\C-v", "scroll-up" },
	{ "\\C-xf", "set-fill-column" },
	{ "\\C-@", "set-mark-command" },
	{ "\\M-!", "shell-command" },
	{ "\\M-|", "shell-command-on-region" },
	{ "\\C-x{", "shrink-window-horizontally" },
	{ "\\C-x\\C-d", "speech-input" },
	{ "\\C-xl", "lip-read" },
	{ "\\C-x2", "split-window" },
	{ "\\C-x3", "split-window-right" },
	{ "\\C-x(", "start-kbd-macro" },
	{ "\\C-x\\C-z", "suspend-emacs" },
	{ "\\C-z", "suspend-emacs" },
	{ "\\C-xb", "switch-to-buffer" },
	{ "\\M-i", "tab-to-tab-stop" },
	{ "\\C-x\\C-q", "toggle-read-only" },
	{ "\\C-t", "transpose-chars" },
	{ "\\C-x\\C-t", "transpose-lines" },
	{ "\\C-\\M-t", "transpose-sexps" },
	{ "\\M-t", "transpose-words" },
	{ "\\C-xu", "undo" },
	{ "\\C-_", "undo" },
	{ "\\C-u", "universal-argument" },
	{ "\\C-x\\C-u", "upcase-region" },
	{ "\\M-u", "upcase-word" },
	{ "\\C-hw", "where-is" },
	{ "\\F1w", "where-is" },
	{ "\\C-x\\C-w", "write-file" },
	{ "\\C-y", "yank" },
};

void
init_default_bindings (void)
{
	root_bindings = binding_new ();

	/* Bind all printing keys to self_insert_command */
	LispFunc *self_insert = lisp_func_find ("self-insert-command");
	for (Keystroke i = 0; i <= 0xff; i++)
		if ((i >= 0x20 && i < 0x7f) || i >= 0x80)
			binding_bind (root_bindings, &i, 1, self_insert);

	for (size_t i = 0; i < sizeof default_bindings / sizeof default_bindings[0]; i++) {
		KeyVec keys;
		LispFunc *f = lisp_func_find (default_bindings[i].func);
		assert (f != NULL);
		if (keystrtovec (default_bindings[i].keys, &keys)) {
			binding_bind (root_bindings, keys.v, keys.n, f);
			kv_free (&keys);
		}
	}
}

typedef void (*BindingsProcessor) (const char *key, Binding *p, void *data);

static void
walk_bindings_tree (Binding *tree, StrVec *keys, BindingsProcessor process, void *data)
{
	for (size_t i = 0; i < tree->n; i++) {
		Binding *p = tree->map[i].binding;
		char *desc = chordtodesc (tree->map[i].key);
		sv_push (keys, desc);
		free (desc);
		if (p->func != NULL) {
			StrBuf sb;
			sb_init (&sb);
			for (size_t k = 0; k < keys->n; k++) {
				if (k > 0)
					sb_addc (&sb, ' ');
				sb_add (&sb, keys->v[k]);
			}
			process (sb.s, p, data);
			sb_free (&sb);
		} else
			walk_bindings_tree (p, keys, process, data);
		free (keys->v[--keys->n]);
	}
}

static void
walk_bindings (BindingsProcessor process, void *data)
{
	StrVec keys = { NULL, 0, 0 };
	walk_bindings_tree (root_bindings, &keys, process, data);
	sv_clear (&keys);
}

static void
first_binding_process (const char *key, Binding *p, void *data)
{
	Map *m = data;
	char *old = map_get (m, p->func->name);
	if (old == NULL || strlen (key) < strlen (old)) {
		free (old);
		map_set (m, p->func->name, xstrdup (key));
	}
}

/* Map each bound function's name to its shortest key (owned strings). */
void
bindings_by_function (Map *out)
{
	walk_bindings (first_binding_process, out);
}

static bool
F_global_set_key (long uniarg, Args *args)
{
	(void) uniarg;
	KeyVec keys;
	char *keystr = xstrdup_or_null (args_poll (args));
	if (keystr != NULL) {
		if (!keystrtovec (keystr, &keys)) {
			minibuf_error ("Key sequence %s is invalid", keystr);
			free (keystr);
			return false;
		}
	} else {
		minibuf_write ("Set key globally: ");
		get_key_sequence (&keys);
		keystr = keyvectodesc (&keys);
	}

	bool ok = false;
	char *name = xstrdup_or_null (args_poll (args));
	if (name == NULL)
		name = minibuf_read_function_name ("Set key %s to command: ", keystr);
	if (name != NULL) {
		LispFunc *func = lisp_func_find (name);
		if (func == NULL) /* Possible if called non-interactively */
			minibuf_error ("No such function `%s'", name);
		else {
			binding_bind (root_bindings, keys.v, keys.n, func);
			ok = true;
		}
	}
	free (name);
	free (keystr);
	kv_free (&keys);
	return ok;
}

static bool
F_self_insert_command (long uniarg, Args *args)
{
	(void) args;
	return execute_with_uniarg (uniarg, self_insert_command, NULL);
}

typedef struct {
	LispFunc *f;
	StrBuf sb;
} WhereIsData;

static void
where_is_process (const char *key, Binding *p, void *data)
{
	WhereIsData *d = data;
	if (p->func == d->f) {
		if (d->sb.len > 0)
			sb_add (&d->sb, ", ");
		sb_add (&d->sb, key);
	}
}

static bool
F_where_is (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	char *name = minibuf_read_function_name ("Where is command: ");
	bool ok = false;

	if (name != NULL) {
		LispFunc *f = lisp_func_find (name);
		if (f != NULL) {
			WhereIsData d;
			d.f = f;
			sb_init (&d.sb);
			walk_bindings (where_is_process, &d);

			if (d.sb.len == 0)
				minibuf_write ("%s is not on any key", name);
			else
				minibuf_write ("%s is on %s", name, d.sb.s);
			sb_free (&d.sb);
			ok = true;
		}
	}
	free (name);
	return ok;
}

static void
describe_bindings_process (const char *key, Binding *p, void *data)
{
	(void) data;
	bprintf ("%-15s %s\n", key, p->func->name);
}

static void
write_bindings_list (void *data)
{
	(void) data;
	bprintf ("Key translations:\n");
	bprintf ("%-15s %s\n", "key", "binding");
	bprintf ("%-15s %s\n", "---", "-------");
	walk_bindings (describe_bindings_process, NULL);
}

static bool
F_describe_bindings (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	write_temp_buffer ("*Help*", true, write_bindings_list, NULL);
	return true;
}

void
bind_init (void)
{
	lisp_func_new ("global-set-key", F_global_set_key, true,
		       "Bind a command to a key sequence.\n"
		       "Read key sequence and function name, and bind the function to the key\n"
		       "sequence.");

	lisp_func_new ("self-insert-command", F_self_insert_command, true,
		       "Insert the character you type.\n"
		       "Whichever character you type to run this command is inserted.");

	lisp_func_new ("where-is", F_where_is, true,
		       "Print message listing key sequences that invoke the command DEFINITION.\n"
		       "Argument is a command name.");

	lisp_func_new ("describe-bindings", F_describe_bindings, true,
		       "Show a list of all defined keys, and their definitions.");
}
