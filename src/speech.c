/* Speech input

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

/* speech-input (C-x C-d) records what is said until it is typed again,
   then puts the text where point was when recording began. The work
   is done by the helper `speech-program' (xzile-speech, built by `make
   speech' from speech_helper.c, with whisper.cpp), which reads the
   microphone, tells the levels it hears, and transcribes with the one
   model it knows. Its standard output and error come as one stream:
   lines starting "@xzs " are what it tells (see speech_helper.c), and
   the last other line is kept to explain a failure. The text it tells
   is inserted only once it has exited successfully, so that text
   followed by an error or a crash is never inserted.

   Started in a terminal in char mode, it sends the text to the
   terminal session there then (the program the terminal started, not
   whatever runs in its foreground), as if pasted, without a RET after
   it, if that session still runs there in char mode; otherwise, as
   when the buffer is gone, the text goes to the kill ring instead.

   The model is downloaded once, when the user agrees, by the helper,
   in the background, to ~/.xzile.d/speech. While anything goes on, a
   panel shows it: the waveform of the levels heard, drawn with block
   characters on a terminal and in pixels by xzile-gui. C-g cancels;
   the text of a cancelled recording is never inserted. */

#include "xzile.h"
#include "tui.h"

#include <ctype.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define MODEL_DIR ".xzile.d/speech"
#define MODEL_NAME "ggml-large-v3-turbo.bin"
#define MODEL_ABOUT "whisper large-v3-turbo, 1.6 GB"
#define PROTOCOL "@xzs "
/* The helper's text is at most 32768 bytes on one line. */
#define MAX_LINE (32768 + 256)
#define MAX_NOISE 300
#define MAX_LEVELS 1024
#define SPEECH_KIND 0x53

enum State {
	IDLE,
	DOWNLOADING,
	VERIFYING,
	RECORDING,
	STOPPING,		/* Asked to stop; not yet transcribing. */
	LOADING,		/* Recorded; waiting for the model. */
	TRANSCRIBING,
	PENDING,		/* Transcribed; inserted once no command runs. */
	FAILED,
};

static struct {
	enum State state;
	Process *proc;
	bool download;
	bool started;		/* The helper said it is recording. */
	bool stop_pending;	/* Stop as soon as it is. */
	bool result;		/* Text, nothing heard, or the download done. */
	bool ready, silent;
	int progress;
	long long bytes, total;
	long ms;
	bool lips, tracking, have_frame;
	char setup[80];
	unsigned char frame[LIP_WIDTH * LIP_HEIGHT * 3];
	unsigned char levels[MAX_LEVELS];
	size_t nlevels;
	StrBuf line;
	bool overlong;		/* Skipping the rest of a line too long. */
	char *noise;		/* The last line not for us. */
	char *error;
	char *said;		/* Text told; inserted if the helper exits well. */
	char *pending;		/* Text to insert once no command runs. */
	Marker *anchor;		/* Where it goes, */
	Buffer *term;		/* or the terminal it goes to, */
	unsigned long session;	/* if this program still runs there, */
	SpeechTargetFn target_fn;	/* or a dialog's text field. */
	void *target_data;
	bool use_target;
	char *stop_key;
	unsigned commands;	/* Commands done. */
	unsigned error_after;	/* The error goes once more are done. */
	bool shown;
	bool on_top;		/* The panel stays at the top until the session ends. */
	bool wave_shown;
	SpeechWave wave;
} sp;

static void draw (void *data);

static char *
model_path (void)
{
	char *home = get_home_dir ();
	char *dir = path_join (home, MODEL_DIR);
	char *path = path_join (dir, MODEL_NAME);
	free (home);
	free (dir);
	return path;
}

static void
show (void)
{
	if (sp.shown)
		tui_overlay_pop (draw, NULL);
	tui_overlay_push (draw, NULL);
	sp.shown = true;
}

static void
hide (void)
{
	if (sp.shown) {
		tui_overlay_pop (draw, NULL);
		sp.shown = false;
	}
	sp.wave_shown = false;
}

static void
forget_target (void)
{
	marker_free (sp.anchor);
	sp.anchor = NULL;
	sp.term = NULL;
	sp.session = 0;
	sp.use_target = false;
}

/* End the session: the helper, if it runs, is stopped, and nothing is
   inserted. */
static void
end_session (void)
{
	process_free (sp.proc);
	sp.proc = NULL;
	forget_target ();
	free (sp.said);
	sp.said = NULL;
	free (sp.pending);
	sp.pending = NULL;
	free (sp.error);
	sp.error = NULL;
	free (sp.noise);
	sp.noise = NULL;
	sb_free (&sp.line);
	sb_init (&sp.line);
	sp.state = IDLE;
	if (sp.have_frame)
		memset (sp.frame, 0, sizeof sp.frame);
	sp.have_frame = sp.tracking = false;
	sp.setup[0] = '\0';
	sp.on_top = false;
	hide ();
}

static void
fail (const char *msg)
{
	char *m = xstrdup (msg);
	bool in_target = sp.use_target;
	end_session ();
	sp.error = m;
	sp.state = FAILED;
	/* A command that runs as it fails is not taken to have seen it. */
	sp.error_after = sp.commands + (command_running () && !in_target ? 1 : 0);
	show ();
	ding ();
}

/*--------------------------------------------------------------------------
 * Inserting the text.
 *--------------------------------------------------------------------------*/

/* Spaces between the text and English words or sentences it would
   otherwise run into. */
static char *
with_spaces (Buffer *bp, size_t at, const char *text)
{
	const char *before = "", *after = "";
	unsigned char first = (unsigned char) text[0], last = (unsigned char) text[strlen (text) - 1];
	if (at > 0 && first < 0x80 && isalnum (first)) {
		unsigned char c = (unsigned char) buffer_get_char (bp, at - 1);
		if (c < 0x80 && (isalnum (c) || strchr (".,;:!?", c) != NULL))
			before = " ";
	}
	if (at < buffer_length (bp) && last < 0x80 && isgraph (last)) {
		unsigned char c = (unsigned char) buffer_get_char (bp, at);
		if (c < 0x80 && isalnum (c))
			after = " ";
	}
	return xstrcat3 (before, text, after);
}

/* Put the text in the kill ring instead, saying `why'. */
static void
keep_text (const char *text, const char *why)
{
	estr_free (kill_ring_text);
	kill_ring_text = NULL;
	kill_ring_push (ev_cstr (text));
	minibuf_error ("%s; the text said is in the kill ring", why);
}

/* Paste the text into the terminal, only into the program it was said
   for, and only as text to edit: `speech-program' may be another
   helper than xzile-speech, so control characters, such as a RET or
   an ESC that would end a bracketed paste, become spaces. */
static void
send_text (const char *text)
{
	Buffer *bp = sp.term;
	if (!buffer_is_live (bp))
		keep_text (text, "The terminal for speech input is gone");
	else if (shell_session (bp) != sp.session)
		keep_text (text, "The terminal runs another program now");
	else if (!shell_process_alive (bp))
		keep_text (text, "The program for speech input has exited");
	else if (!shell_char_mode (bp))
		keep_text (text, "The terminal is in line mode");
	else {
		char *s = xstrdup (text);
		for (char *p = s; *p != '\0'; p++)
			if ((unsigned char) *p < ' ' || *p == 0x7f)
				*p = ' ';
		shell_send_paste (bp, s);
		free (s);
	}
}

static void
insert_text (const char *text)
{
	if (sp.use_target) {
		if (sp.target_fn != NULL)
			sp.target_fn (text, sp.target_data);
		else
			keep_text (text, "The dialog for speech input is gone");
		return;
	}
	if (sp.term != NULL) {
		send_text (text);
		return;
	}
	Buffer *bp = sp.anchor != NULL ? sp.anchor->bp : NULL;
	if (bp == NULL || !buffer_is_live (bp) || bp->readonly) {
		keep_text (text, bp == NULL || !buffer_is_live (bp) ? "The buffer for speech input is gone"
			   : "The buffer for speech input is read-only");
		return;
	}

	size_t at = sp.anchor->o;
	Marker *pt = xzalloc (sizeof (Marker));
	marker_move (pt, bp, buffer_pt (bp));
	bool follow = pt->o == at;
	char *s = with_spaces (bp, at, text);
	buffer_goto_offset (bp, at);
	undo_start_sequence_in (bp);
	buffer_insert_estr (bp, ev_cstr (s));
	undo_end_sequence_in (bp);
	if (!follow)
		buffer_goto_offset (bp, pt->o);
	marker_free (pt);
	free (s);
}

/* Insert the text now if no command runs, which may have started an
   undo step of its own; else once it is done. */
static void
deliver (const char *text)
{
	if (command_running () && !sp.use_target) {
		free (sp.pending);
		sp.pending = xstrdup (text);
		return;
	}
	insert_text (text);
	forget_target ();
}

/*--------------------------------------------------------------------------
 * The helper.
 *--------------------------------------------------------------------------*/

static void
push_level (int level)
{
	if (sp.nlevels == MAX_LEVELS) {
		memmove (sp.levels, sp.levels + 1, MAX_LEVELS - 1);
		sp.nlevels--;
	}
	sp.levels[sp.nlevels++] = (unsigned char) MAX (0, MIN (level, 100));
}

static void
protocol_line (const char *m)
{
	if (str_has_prefix (m, "state ")) {
		const char *s = m + 6;
		if (str_eq (s, "recording")) {
			sp.started = true;
			sp.state = RECORDING;
			if (sp.stop_pending) {
				kill (process_pid (sp.proc), SIGUSR1);
				sp.state = STOPPING;
			}
		} else if (str_eq (s, "loading"))
			sp.state = LOADING;
		else if (str_eq (s, "transcribing")) {
			sp.state = TRANSCRIBING;
			sp.progress = 0;
		} else if (str_eq (s, "downloading"))
			sp.state = DOWNLOADING;
		else if (str_eq (s, "verifying")) {
			sp.state = VERIFYING;
			sp.progress = 0;
		}
	} else if (sp.lips && str_has_prefix (m, "setup ")) {
		snprintf (sp.setup, sizeof sp.setup, "%s", m + 6);
	} else if (sp.lips && str_has_prefix (m, "frame ")) {
		/* Milliseconds, face tracked (0/1), base64 RGB24, all on one line. */
		char *end;
		long ms = strtol (m + 6, &end, 10);
		if (ms < 0 || ms > 20000 || !(str_has_prefix (end, " 0 ") || str_has_prefix (end, " 1 ")))
			return;
		size_t len;
		unsigned char *frame = base64_decode (end + 3, strlen (end + 3), &len);
		if (frame != NULL && len == sizeof sp.frame) {
			memcpy (sp.frame, frame, len);
			sp.have_frame = true;
			sp.tracking = end[1] == '1';
			sp.ms = ms;
		}
		free (frame);
	} else if (str_eq (m, "ready"))
		sp.ready = true;
	else if (str_has_prefix (m, "level ")) {
		char *end;
		long level = strtol (m + 6, &end, 10);
		sp.ms = strtol (end, NULL, 10);
		push_level ((int) level);
		if (level > 0)
			sp.silent = false;
	} else if (str_eq (m, "silent"))
		sp.silent = true;
	else if (str_eq (m, "limit")) {
		sp.state = STOPPING;
		minibuf_write ("Speech input stopped recording at its limit of 5 minutes");
	} else if (str_has_prefix (m, "progress "))
		sp.progress = (int) MAX (0, MIN (strtol (m + 9, NULL, 10), 100));
	else if (str_has_prefix (m, "bytes ")) {
		char *end;
		sp.bytes = strtoll (m + 6, &end, 10);
		sp.total = strtoll (end, NULL, 10);
	} else if (str_has_prefix (m, "text ") && m[5] != '\0') {
		if (!sp.result && !sp.download) {
			sp.result = true;
			sp.said = xstrdup (m + 5);
		}
	} else if (str_eq (m, "empty") || str_eq (m, "text "))
		sp.result = true;
	else if (str_eq (m, "done"))
		sp.result = true;
	else if (str_has_prefix (m, "error ")) {
		free (sp.error);
		sp.error = xstrdup (m + 6);
	}
}

static void
helper_line (char *line, size_t len)
{
	if (len > 0 && line[len - 1] == '\r')
		line[--len] = '\0';
	if (str_has_prefix (line, PROTOCOL)) {
		protocol_line (line + strlen (PROTOCOL));
		return;
	}
	if (len == 0)
		return;
	/* Such as what curl says when it fails, to explain a failure. */
	free (sp.noise);
	sp.noise = xstrndup (line, MIN (len, MAX_NOISE));
	for (char *p = sp.noise; *p != '\0'; p++)
		if ((unsigned char) *p < ' ' || *p == 0x7f)
			*p = ' ';
}

static void
helper_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	(void) owner;
	for (size_t i = 0; i < len && sp.proc != NULL; i++) {
		if (data[i] != '\n') {
			if (sp.line.len < MAX_LINE)
				sb_addc (&sp.line, data[i]);
			else
				sp.overlong = true;
			continue;
		}
		if (!sp.overlong && sp.line.len > 0)
			helper_line (sp.line.s, sp.line.len);
		sp.overlong = false;
		sb_free (&sp.line);
		sb_init (&sp.line);
	}
}

static char *
describe_exit (int status)
{
	const char *name = get_variable (sp.lips ? "lip-read-program" : "speech-program");
	char *how = WIFEXITED (status) && WEXITSTATUS (status) == 0
		? xasprintf ("%s stopped without a result", name)
		: WIFEXITED (status) ? xasprintf ("%s exited with code %d", name, WEXITSTATUS (status))
		: xasprintf ("%s was killed by signal %d", name, WIFSIGNALED (status) ? WTERMSIG (status) : 0);
	if (sp.noise == NULL)
		return how;
	char *msg = xasprintf ("%s: %s", how, sp.noise);
	free (how);
	return msg;
}

static void
helper_exit (Process *p, int status, void *owner)
{
	(void) owner;
	if (p != sp.proc) {
		process_free (p);
		return;
	}
	process_free (p);
	sp.proc = NULL;
	bool ok = WIFEXITED (status) && WEXITSTATUS (status) == 0;
	if (sp.error != NULL || !sp.result || !ok) {
		char *msg = sp.error != NULL ? xstrdup (sp.error) : describe_exit (status);
		fail (msg);
		free (msg);
		return;
	}
	if (sp.download) {
		end_session ();
		minibuf_write ("The speech model is ready: type %s to speak", sp.stop_key);
		return;
	}
	if (sp.said == NULL) {
		end_session ();
		minibuf_write (sp.lips ? "No words recognized" : "Speech input heard nothing to insert");
		return;
	}
	deliver (sp.said);
	if (sp.pending != NULL) {
		sp.state = PENDING;
		return;
	}
	end_session ();
}

static bool
start_helper (const char *helper, const char *what, const char *model, bool lips)
{
	const char *argv[] = { helper, what, model, NULL };
	end_session ();
	sp.lips = lips;
	sp.download = str_eq (what, "download");
	sp.started = sp.stop_pending = sp.result = sp.ready = sp.silent = false;
	sp.progress = 0;
	sp.bytes = sp.total = 0;
	sp.ms = 0;
	sp.nlevels = 0;
	sp.overlong = false;

	Map *keys = map_new ();
	bindings_by_function (keys);
	const char *key = map_get (keys, sp.lips ? "lip-read" : "speech-input");
	free (sp.stop_key);
	sp.stop_key = xstrdup (key != NULL ? key : sp.lips ? "M-x lip-read" : "M-x speech-input");
	map_free (keys, free);

	sp.proc = process_start (argv, NULL, NULL, false, 0, 0, NULL, helper_output, helper_exit, NULL);
	if (sp.proc == NULL) {
		minibuf_error ("Cannot run %s", helper);
		return false;
	}
	if (sp.download)
		sp.state = DOWNLOADING;
	else {
		sp.state = RECORDING;
		if (sp.target_fn != NULL)
			sp.use_target = true;
		else if (shell_char_mode (cur_bp)) {
			sp.term = cur_bp;
			sp.session = shell_session (cur_bp);
		} else
			sp.anchor = marker_point ();
	}
	show ();
	return true;
}

/*--------------------------------------------------------------------------
 * The panel.
 *--------------------------------------------------------------------------*/

static bool
busy (void)
{
	return sp.state == STOPPING || sp.state == LOADING || sp.state == TRANSCRIBING ||
		sp.state == PENDING;
}

static const char *
title (void)
{
	switch (sp.state) {
	case DOWNLOADING: return "Downloading the speech model";
	case VERIFYING: return "Checking the speech model";
	case RECORDING: return sp.lips ? "Lip reading · No audio" : "Listening";
	case STOPPING: return "Stopping";
	case LOADING: return sp.lips ? "Loading Auto-AVSR" : "Loading the speech model";
	case TRANSCRIBING: return "Transcribing";
	case PENDING: return "Transcribed";
	case FAILED: return sp.lips ? "Lip reading failed" : "Speech input failed";
	default: return "";
	}
}

static char *
size_text (long long n)
{
	return n >= 1000000000 ? xasprintf ("%.1f GB", (double) n / 1e9)
		: xasprintf ("%lld MB", n / 1000000);
}

/* Two RGB pixels per cell, with a luminance ramp on plain terminals. */
static void
paint_frame (TuiRect r)
{
	int h = MIN (r.h, r.w * LIP_HEIGHT / (2 * LIP_WIDTH));
	int w = 2 * h * LIP_WIDTH / LIP_HEIGHT;
	bool color = tui_unicode () && term_get_capabilities ()->color_count >= 16;
	for (int y = 0; y < h; y++) {
		term_move (r.y + (r.h - h) / 2 + y, r.x + (r.w - w) / 2);
		for (int x = 0; x < w; x++) {
			int col = x * LIP_WIDTH / w;
			int top = y * LIP_HEIGHT / h, bottom = (2 * y + 1) * LIP_HEIGHT / (2 * h);
			const unsigned char *a = sp.frame + 3 * (top * LIP_WIDTH + col);
			const unsigned char *b = sp.frame + 3 * (bottom * LIP_WIDTH + col);
			if (color) {
				term_set_vattr (&(VAttr) { .fg = VCOLOR_RGB (a[0], a[1], a[2]),
							   .bg = VCOLOR_RGB (b[0], b[1], b[2]) });
				term_addstr ("▀");
			} else
				term_addnstr (" .:-=+*#%@" + (a[0] + 2 * a[1] + a[2]) * 10 / 1024, 1);
		}
	}
	term_attrset (0);
}

static void
paint_wave (TuiRect r, void *data)
{
	(void) data;
	bool live = sp.state == RECORDING;
	tui_clear (r, NULL);
	if (sp.lips && !sp.have_frame)
		return;
	if (term_get_capabilities ()->gui) {
		/* xzile-gui paints it in pixels over these blank cells. */
		sp.wave = (SpeechWave) { (size_t) r.y, (size_t) r.x, (size_t) r.h, (size_t) r.w,
					 sp.levels, sp.nlevels, live, sp.lips ? sp.frame : NULL };
		sp.wave_shown = r.w > 0 && r.h > 0;
		return;
	}
	if (sp.lips) {
		paint_frame (r);
		return;
	}
	static const char *const blocks[] = { " ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
	static const char *const ascii[] = { " ", ".", ".", "-", "-", "=", "=", "#", "#" };
	const char *const *bars = tui_unicode () ? blocks : ascii;
	int eighths = r.h * 8;
	for (int i = 0; i < r.w; i++) {
		long k = (long) sp.nlevels - r.w + i;
		int v = k >= 0 ? sp.levels[k] : 0;
		int e = 1 + v * (eighths - 1) / 100;
		const char *face = k >= 0 && live ? FACE_TUI_KEY : FACE_TUI_MUTED;
		for (int row = 0; row < r.h; row++) {
			int f = MAX (0, MIN (e - row * 8, 8));
			tui_put (r.y + r.h - 1 - row, r.x + i, 1, bars[f], face, 0);
		}
	}
}

static void
paint_bar (TuiRect r, void *data)
{
	(void) data;
	static const char *const parts[] = { "", "▏", "▎", "▍", "▌", "▋", "▊", "▉" };
	bool u = tui_unicode ();
	int pct = sp.state == DOWNLOADING && sp.total > 0 ? (int) (sp.bytes * 100 / sp.total) : sp.progress;
	pct = MAX (0, MIN (pct, 100));
	char label[8];
	snprintf (label, sizeof label, " %3d%%", pct);
	int w = r.w - (int) strlen (label);
	if (w < 4) {
		tui_put (r.y, r.x, r.w, label + 1, FACE_TUI_KEY, 0);
		return;
	}
	int filled = w * 8 * pct / 100;
	for (int i = 0; i < w; i++) {
		int f = MAX (0, MIN (filled - i * 8, 8));
		if (u)
			tui_put (r.y, r.x + i, 1, f == 8 ? "█" : f > 0 ? parts[f] : "·", f > 0 ? FACE_TUI_KEY : FACE_TUI_MUTED, 0);
		else
			tui_put (r.y, r.x + i, 1, f >= 4 ? "#" : "-", f >= 4 ? FACE_TUI_KEY : FACE_TUI_MUTED, 0);
	}
	tui_put (r.y, r.x + w, (int) strlen (label), label, NULL, 0);
}

static bool
hint_event (const TuiEvent *ev, void *data)
{
	(void) data;
	if (ev->kind == TUI_PRESS)
		run_command_after_click (ev->a == 1 ? (sp.lips ? "lip-read" : "speech-input") : "speech-cancel");
	return true;
}

static bool
panel_event (const TuiEvent *ev, void *data)
{
	(void) data;
	if (ev->kind == TUI_PRESS && sp.state == FAILED)
		run_command_after_click ("speech-cancel");
	return true;
}

/* A key to type or click, and what it does. */
static TuiNode *
hint (int which, const char *keys, const char *label)
{
	TuiKey key = TUI_KEY (SPEECH_KIND, which);
	bool hot = tui_hovered (key);
	TuiSpan spans[] = {
		{ keys, FACE_TUI_KEY, hot ? TUI_UNDERLINE : 0 },
		{ " ", NULL, 0 },
		{ label, hot ? FACE_TUI_TITLE : FACE_TUI_MUTED, 0 },
	};
	TuiRegionSpec spec = { key, hint_event, NULL, 0, which, 0, TUI_CURSOR_POINTER, true };
	return tui_padding (0, 0, 0, 2, tui_clickable (&spec, tui_spans (spans, 3)));
}

static TuiNode *
hints (void)
{
	if (sp.state == RECORDING && (!sp.lips || sp.started))
		return tui_row (hint (1, sp.stop_key, sp.term != NULL ? "send" : "insert"), hint (2, "C-g", "cancel"),
				NULL);
	return hint (2, "C-g", sp.state == FAILED ? "dismiss" : "cancel");
}

static TuiNode *
status_text (void)
{
	char *text;
	TuiNode *n;
	switch (sp.state) {
	case RECORDING:
		if (sp.lips) {
			if (!sp.have_frame) {
				text = xasprintf (" %s", sp.setup[0] ? sp.setup : "Preparing lip reader");
				break;
			}
			return tui_spans ((TuiSpan[]) {
				{ "● ", FACE_ERROR, TUI_BOLD },
				{ sp.tracking ? "Tracking mouth" : "Show one face", sp.tracking ? FACE_TUI_KEY : FACE_WARNING, 0 },
			}, 2);
		}
		if (sp.silent)
			return tui_spans ((TuiSpan[]) {
					{ "● ", FACE_ERROR, TUI_BOLD },
#ifdef __APPLE__
					{ "No sound: allow the microphone in System Settings, Privacy & Security", FACE_WARNING, 0 },
#else
					{ "No sound from the microphone", FACE_WARNING, 0 },
#endif
				}, 2);
		return tui_spans ((TuiSpan[]) {
				{ "● ", FACE_ERROR, TUI_BOLD },
				{ sp.ready ? "Speak now" : "Speak now; the model is loading", FACE_TUI_MUTED, 0 },
			}, 2);
	case DOWNLOADING:
		if (sp.total > 0) {
			char *a = size_text (sp.bytes), *b = size_text (sp.total);
			text = xasprintf (" %s of %s", a, b);
			free (a);
			free (b);
		} else
			text = xstrdup (" Connecting");
		break;
	case VERIFYING: text = xstrdup (" Checking its SHA-256 checksum"); break;
	case STOPPING: text = xstrdup (" Finishing the recording"); break;
	case LOADING: text = xstrdup (" Loading the model, then transcribing"); break;
	case TRANSCRIBING:
		text = sp.progress > 0 ? xasprintf (" Turning speech into text, %d%%", sp.progress)
			: xstrdup (" Turning speech into text");
		break;
	case PENDING:
		text = xasprintf (" %s when the command running is done", sp.term != NULL ? "Sending" : "Inserting");
		break;
	default:
		return tui_text ("", NULL);
	}
	n = tui_row (tui_spinner (FACE_TUI_KEY), tui_text (text, FACE_TUI_MUTED), NULL);
	free (text);
	return n;
}

/* Up to `max' lines of `s', `w' columns wide, broken at spaces where
   there are any (Chinese has none). */
static size_t
wrap (const char *s, int w, char **lines, size_t max)
{
	size_t n = 0, len = strlen (s), start = 0;
	while (start < len && n < max) {
		if (n == max - 1) {
			lines[n++] = xstrdup (s + start);
			break;
		}
		size_t i = start, brk = 0;
		int col = 0;
		while (i < len) {
			size_t cl;
			uint32_t c = utf8_decode (s, len, i, &cl);
			cl = cl ? cl : 1;
			int cw = MAX (utf8_char_display_width (c), 0);
			if (col + cw > w)
				break;
			col += cw;
			i += cl;
			if (c == ' ')
				brk = i;
		}
		size_t end = i >= len || brk == 0 ? i : brk;
		if (end == start)
			end = utf8_next_char (s, len, start);
		lines[n++] = xstrndup (s + start, end - start);
		start = end;
		while (start < len && s[start] == ' ')
			start++;
	}
	return n;
}

static void
draw_compact (int width, int height)
{
	if (height < 2 || width < 8)
		return;
	int y = height - 2;
	TuiNode *row = tui_row (NULL);
	if (sp.state == FAILED)
		tui_add (row, tui_expanded (1, tui_text (sp.error, FACE_ERROR)));
	else {
		char *label = sp.lips ? xstrdup (sp.state == RECORDING ? "● CAM " : title ())
			: sp.state == RECORDING ? xasprintf ("● %ld:%02ld ", sp.ms / 60000, sp.ms / 1000 % 60)
			: sp.state == DOWNLOADING || sp.state == VERIFYING || sp.state == TRANSCRIBING
			? xasprintf ("%d%% ", sp.state == DOWNLOADING && sp.total > 0 ? (int) (sp.bytes * 100 / sp.total)
				     : sp.progress)
			: xstrdup ("");
		if (sp.state != RECORDING)
			tui_add (row, tui_spinner (FACE_TUI_KEY));
		tui_add (row, tui_text (label, sp.state == RECORDING ? FACE_ERROR : FACE_TUI_MUTED));
		free (label);
		if (sp.state == DOWNLOADING || sp.state == VERIFYING)
			tui_add (row, tui_expanded (1, tui_custom (-1, 1, paint_bar, NULL)));
		else if (!sp.lips)
			tui_add (row, tui_expanded (1, tui_custom (-1, 1, paint_wave, NULL)));
	}
	if (width >= 16)
		tui_add (row, hint (2, "C-g", ""));
	TuiRegionSpec spec = { TUI_KEY (SPEECH_KIND, 0), panel_event, NULL, 0, 0, 0, TUI_CURSOR_DEFAULT, true };
	tui_render (tui_clickable (&spec, tui_fill (FACE_TUI_PANEL, tui_padding (0, 1, 0, 1, row))),
		    (TuiRect) { 0, y, width, 1 });
}

static void
draw (void *data)
{
	(void) data;
	sp.wave_shown = false;
	if (sp.state == IDLE)
		return;
	size_t cy, cx;
	term_get_cursor (&cy, &cx);
	int width = (int) term_width (), height = (int) term_height ();

	int pw = MIN (width - 4, 72);
	int rows = height >= 16 ? 2 : 1;
	if (sp.lips && sp.state != FAILED)
		rows = sp.have_frame ? MAX (1, MIN (16, height - 8)) : 1;
	char *lines[3];
	size_t nlines = 0;
	if (sp.state == FAILED && pw >= 30) {
		nlines = wrap (sp.error, pw - 4, lines, height >= 16 ? 3 : 2);
		rows = (int) MAX (nlines, 1);
	}
	int ph = rows + 3;
	if (pw < 30 || height < ph + 3) {
		for (size_t i = 0; i < nlines; i++)
			free (lines[i]);
		draw_compact (width, height);
		term_move (cy, cx);
		return;
	}

	TuiNode *body = tui_column (NULL);
	if (sp.state == FAILED)
		for (size_t i = 0; i < nlines; i++) {
			tui_add (body, tui_text (lines[i], FACE_ERROR));
			free (lines[i]);
		}
	else if (sp.state == DOWNLOADING || sp.state == VERIFYING) {
		tui_add (body, tui_sized (-1, 1, tui_custom (-1, 1, paint_bar, NULL)));
		if (rows > 1)
			tui_add (body, tui_text ("Speech input can be used once it is saved in ~/" MODEL_DIR,
						 FACE_TUI_MUTED));
	} else
		tui_add (body, tui_sized (-1, rows, tui_custom (-1, rows, paint_wave, NULL)));
	tui_add (body, tui_row (tui_expanded (1, status_text ()), hints (), NULL));

	char *badge = sp.state == RECORDING || busy ()
		? xasprintf ("%ld:%02ld%s", sp.ms / 60000, sp.ms / 1000 % 60, sp.lips ? " / 0:20" : "")
		: sp.state == DOWNLOADING || sp.state == VERIFYING ? xstrdup (MODEL_ABOUT)
		: xstrdup ("");
	TuiPanel panel = { TUI_BORDER_ROUNDED, FACE_TUI_PANEL, NULL, title (), badge, NULL, 0, 1, 0 };
	TuiRegionSpec spec = { TUI_KEY (SPEECH_KIND, 0), panel_event, NULL, 0, 0, 0, TUI_CURSOR_DEFAULT, true };

	/* Above the bottom mode line, unless that would hide the cursor,
	   or the minibuffer is read, perhaps with a picker there. Once at
	   the top it stays there: a program in a terminal may move the
	   cursor up and down as it redraws, and the panel would flicker. */
	int py = height - 2 - ph;
	if (term_minibuf_active () || ((int) cy >= py && (int) cy < py + ph))
		sp.on_top = true;
	if (sp.on_top)
		py = height >= ph + 6 ? 1 : 0;
	tui_render (tui_clickable (&spec, tui_panel (&panel, body)), (TuiRect) { (width - pw) / 2, py, pw, ph });
	free (badge);
	term_move (cy, cx);
}

bool
speech_wave (SpeechWave *w)
{
	if (!sp.wave_shown)
		return false;
	*w = sp.wave;
	return true;
}

/*--------------------------------------------------------------------------
 * Commands.
 *--------------------------------------------------------------------------*/

static void
stop_recording (void)
{
	if (sp.started)
		kill (process_pid (sp.proc), SIGUSR1);
	else
		sp.stop_pending = true;
	sp.state = STOPPING;
}

bool
speech_cancel (void)
{
	switch (sp.state) {
	case IDLE:
		return false;
	case FAILED:
		end_session ();
		minibuf_clear ();
		return true;
	case DOWNLOADING:
	case VERIFYING:
		end_session ();
		minibuf_write ("Cancelled the download of the speech model");
		return true;
	default:
		end_session ();
		minibuf_write (sp.lips ? "Cancelled lip reading" : "Cancelled speech input");
		return true;
	}
}

void
speech_set_target (SpeechTargetFn fn, void *data)
{
	sp.target_fn = fn;
	sp.target_data = data;
}

bool
speech_active (void)
{
	return sp.state != IDLE;
}

const char *
speech_key (Keystroke first, Keystroke second)
{
	Keystroke keys[] = { first, second };
	size_t n = second == KBD_NOKEY ? 1 : 2;
	KeyVec kv = { keys, n, n };
	LispFunc *f = get_function_by_keys (&kv);
	if (f != NULL && f == lisp_func_find ("lip-read"))
		return "lip-read";
	return f != NULL && f == lisp_func_find ("speech-input") ? "speech-input" : NULL;
}

void
speech_after_command (void)
{
	sp.commands++;
	if (sp.pending != NULL && !command_running ()) {
		char *text = sp.pending;
		sp.pending = NULL;
		insert_text (text);
		free (text);
		forget_target ();
		if (sp.state == PENDING)
			end_session ();
	}
	if (sp.state == FAILED && sp.commands > sp.error_after)
		end_session ();
}

static bool
dictate (bool lips)
{
	if (sp.state != IDLE && sp.state != FAILED && lips != sp.lips) {
		minibuf_write ("Another dictation is active; C-g cancels it");
		return false;
	}
	switch (sp.state) {
	case RECORDING:
		stop_recording ();
		return true;
	case STOPPING:
	case LOADING:
	case TRANSCRIBING:
	case PENDING:
		minibuf_write ("Speech input is transcribing; C-g cancels it");
		return true;
	case DOWNLOADING:
	case VERIFYING:
		minibuf_write ("The speech model is downloading; C-g cancels it");
		return true;
	case FAILED:
		end_session ();
		break;
	default:
		break;
	}

	if (sp.target_fn != NULL)
		;
	else if (cur_bp->shell != NULL) {
		if (!shell_char_mode (cur_bp)) {
			minibuf_error ("Speech input cannot go into the scrollback; C-x C-k returns to the terminal");
			return false;
		}
		if (!shell_process_alive (cur_bp)) {
			minibuf_error ("Speech input needs a program running in the terminal");
			return false;
		}
	} else if (buffer_warn_if_readonly (cur_bp))
		return false;
	else if (preview_showing (cur_bp)) {
		minibuf_error ("Speech input cannot go into this buffer");
		return false;
	}
	/* A forwarded socket is authoritative, even if SSH has gone away.
	   Never open the wrong camera or microphone. */
	const char *socket = getenv (lips ? "XZILE_LIPREAD_SOCKET" : "XZILE_SPEECH_SOCKET");
	if (socket != NULL && *socket != '\0') {
		char *self = process_self_path ();
		if (self == NULL) {
			minibuf_error ("Cannot locate the speech client");
			return false;
		}
		bool ok = start_helper (self, lips ? "--lipread-connect" : "--speech-connect", socket, lips);
		free (self);
		return ok;
	}
	if (lips) {
		if (getenv ("SSH_CONNECTION") != NULL || getenv ("SSH_TTY") != NULL) {
			minibuf_error ("Forward XZILE_LIPREAD_SOCKET to use the camera over SSH");
			return false;
		}
		char *helper = process_find_helper ("lip-read-program");
		if (helper == NULL) {
			minibuf_error ("Cannot find lip-read-program; run make install-lipread");
			return false;
		}
		bool ok = start_helper (helper, "record", NULL, true);
		free (helper);
		return ok;
	}
	char *helper = process_find_helper ("speech-program");
	if (helper == NULL) {
		const char *name = get_variable ("speech-program");
		if (name == NULL || *name == '\0' || str_eq (name, "nil"))
			minibuf_error ("speech-program is nil; set it to xzile-speech");
		else
			minibuf_error ("No %s next to the editor or on PATH; build it with `make speech'", name);
		return false;
	}

	char *model = model_path ();
	bool ok;
	if (file_is_regular (model))
		ok = start_helper (helper, "record", model, false);
	else {
		int ans = minibuf_read_y_or_n ("Download the speech model (1.6 GB) to ~/%s? ", MODEL_DIR);
		if (ans == 0)
			minibuf_write ("Speech input needs the model; it was not downloaded");
		ok = ans == 1 && start_helper (helper, "download", model, false);
		if (ok)
			minibuf_write ("Downloading the speech model; you can go on editing");
	}
	free (model);
	free (helper);
	return ok;
}

static bool
F_lip_read (long uniarg, Args *args)
{
	return dictate (true);
}

static bool
F_speech_input (long uniarg, Args *args)
{
	return dictate (false);
}

static bool
F_speech_cancel (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	if (!speech_cancel ()) {
		minibuf_error ("No speech input to cancel");
		return false;
	}
	return true;
}

void
speech_init (void)
{
	sb_init (&sp.line);
	lisp_func_new ("lip-read", F_lip_read, true,
		       "Read silently mouthed English with the local camera, without audio.\n"
		       "First use downloads the runtime and English model on the camera host.\n"
		       "Watch the mouth inset, then type the same\n"
		       "key again to insert as for `speech-input', or C-g to discard.\n"
		       "Recording stops and transcribes automatically after 20 seconds.");
	lisp_func_new ("speech-input", F_speech_input, true,
		       "Start recording speech, to insert as text; typed again, stop and\n"
		       "insert what was said where point was when recording started, in the\n"
		       "buffer it started in, as one change to undo. C-g cancels.\n"
		       "Started in a terminal in char mode, send the text to that terminal\n"
		       "session, as if pasted (not as editor text, so it is not undone with\n"
		       "undo), and nothing after it: type RET yourself. Programs started in\n"
		       "the session, such as an editor run from the shell, are not tracked.\n"
		       "If the session has ended or been restarted, or the terminal is in\n"
		       "line mode or gone, nothing is sent and the text is put in the kill ring.\n"
		       "Chinese, English and a mix of them are understood.\n"
		       "With XZILE_SPEECH_SOCKET set, use that speech service instead of\n"
		       "the local microphone. Otherwise run `speech-program' (xzile-speech),\n"
		       "with the speech model in ~/.xzile.d/speech, which the first use offers\n"
		       "to download (" MODEL_ABOUT ").");
	lisp_func_new ("speech-cancel", F_speech_cancel, true,
		       "Cancel speech input, inserting nothing, or the download of its model.");
}
