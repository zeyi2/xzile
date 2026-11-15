/* Amp mode: amp-new-thread, the mode dial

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

/* M-x amp-new-thread (N in the listing) starts an Amp thread from a
   dialog modelled on the mode dial Amp once had: a row of detents, the
   lowest on the left, lit up to the one chosen, with what it runs
   below. The detents are amp-mode-dial's, each a value for amp --mode.
   Under the dial are the project, where the thread runs (here, or in
   an orb on Amp's servers), the size of the orb, and its first message.

   Here, Amp's TUI runs with --mode in a terminal, in a directory of the
   project: the one the dial was opened in, if `amp projects status'
   matches it to the project, else one that threads of the project were
   started in, as the listing knows; else one is asked for. Amp's TUI
   cannot be given a project or orb size (--project and --orb-size need
   execute mode), so a thread in an orb is started in execute mode, -x
   with -ox, on its first message: Amp prints the thread's URL and
   exits as the agent starts, and the thread is then opened as the
   listing opens threads, with `amp threads continue'.

   The dial reads the keyboard and the mouse itself until it is done,
   as the picker does. What changes is drawn over a few frames: the
   fill sweeps along the dial, lighting and raising the bars over the
   detents it passes, and colours fade from one face to the other. */

#include "amp.h"
#include "../src/tui.h"

#include <ctype.h>
#include <strings.h>
#include <sys/wait.h>

#define KIND 0x4e		/* Of the dial's regions (see TUI_KEY). */
#define KEY(part, i) TUI_KEY (KIND, (uintptr_t) (part) * 64 + (uintptr_t) (i))
#define MAX_OUTPUT (4u << 20)
#define PANEL_WIDTH 72
#define BODY_ROWS 16
#define LABEL_WIDTH 10		/* The names of the fields. */
#define FRAME_MS 16		/* Between frames while something moves. */
#define POLL_MS 80		/* While Amp is waited for, for the spinner. */
#define MAX_STEP_MS 40		/* Of a frame, so that nothing jumps after a pause. */

/* How quickly things move, in ms (see amp_ease). */
#define TAU_FILL 70
#define TAU_LIFT 60
#define TAU_CHIP 60
#define TAU_INFO 90

enum Part { P_BACKDROP, P_PANEL, P_DETENT, P_PROJECT, P_WHERE, P_SIZE, P_MESSAGE };
enum { PROJECT_NAME, PROJECT_PREV, PROJECT_NEXT };
enum Focus { F_DIAL, F_PROJECT, F_WHERE, F_SIZE, F_MESSAGE, F_COUNT };
enum Result { R_CANCEL, R_LOCAL, R_OPEN, R_DETACHED };

typedef struct {
	char *path;		/* namespace/name, for --project; NULL for the
				   directory the dial was opened in alone. */
	char *about;		/* Its description, or NULL. */
	char *dir;		/* Where Amp runs for it here, or NULL. */
} Project;

/* A command whose output is read once it exits. */
typedef struct {
	Process *proc;
	StrBuf out;
	bool done;
	int status;
} Job;

typedef struct NewThread NewThread;

/* A thread being started in an orb. If C-g leaves the dial, it goes on
   alone, and says how it went. */
typedef struct {
	Process *proc;
	StrBuf out;
	NewThread *nt;		/* The dial waiting for it, or NULL. */
	bool done, ok;
	char *id, *error;
	char *title, *project;
} Launch;

struct NewThread {
	AmpDial dial;
	int *xs;		/* The centres of the detents, on the screen. */
	size_t sel;
	double fill;		/* How far the dial is lit, in detents. */
	double *lift;		/* Of each detent: 1 if it is chosen. */
	double info;		/* What is said of it: 0 when it changes. */

	bool orb;
	double orb_t;		/* 0 here, 1 in an orb. */
	int size;
	double chip[AMP_ORB_SIZES];	/* 1 for the size chosen. */
	unsigned warm;		/* The sizes the project has snapshots of. */

	char *dir;		/* Where the dial was opened. */
	Project *projects;
	size_t nprojects, project;
	bool touched;		/* A project was chosen. */
	char *matched;		/* The project amp projects status matched. */
	char *matched_about;
	char *list_error;
	Job list, status, snaps;
	char *snaps_for;	/* The project `snaps' lists. */

	StrBuf msg;
	size_t pos;		/* Of the cursor in `msg'. */
	int msg_x;		/* Where `msg' is drawn from `msg_start'. */
	size_t msg_start;
	enum Focus focus;
	char *notice;
	bool notice_error;
	Launch *launch;
	bool want_cancel, want_pick;
	bool want_start;	/* RET waits for Amp to say what the projects are. */
	int cursor_y, cursor_x;
	bool cursor_on;
	int64_t last;		/* When the last frame was drawn. */

	char *run_dir;		/* For R_LOCAL. */
	char *open_id;		/* For R_OPEN. */
};

/* What lasts from one dial to the next: what Amp listed, and what was
   chosen. */
static char *known_projects;	/* The output of amp projects list. */
static Map *warm_sizes;		/* Snapshot sizes + 1 << AMP_ORB_SIZES, by project. */
static Map *chosen_dirs;	/* Directories asked for, by project. */
static char *last_mode, *last_project;
static int last_orb = -1, last_size = -1;

static void draw (void *data);

static const char *
glyph (const char *unicode, const char *ascii)
{
	return tui_unicode () ? unicode : ascii;
}

static double
clamp01 (double v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

static void
set_notice (NewThread *nt, bool error, const char *msg)
{
	free (nt->notice);
	nt->notice = xstrdup_or_null (msg);
	nt->notice_error = error;
	if (error)
		ding ();
}

/*--------------------------------------------------------------------------
 * Running Amp.
 *--------------------------------------------------------------------------*/

static void
job_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	Job *j = owner;
	if (j->out.len + len <= MAX_OUTPUT)
		sb_addn (&j->out, data, len);
}

static void
job_exit (Process *p, int status, void *owner)
{
	Job *j = owner;
	j->proc = NULL;
	process_free (p);
	j->status = status;
	j->done = true;
}

static void
job_stop (Job *j)
{
	process_free (j->proc);
	j->proc = NULL;
	sb_free (&j->out);
	sb_init (&j->out);
	j->done = false;
}

static bool
job_start (Job *j, const char *const *args, const char *dir)
{
	job_stop (j);
	char *amp = amp_find (false);
	if (amp == NULL)
		return false;
	const char *argv[8] = { amp };
	for (size_t i = 0; args[i] != NULL && i < 6; i++)
		argv[i + 1] = args[i];
	j->proc = process_start (argv, NULL, dir, false, 0, 0, NULL, job_output, job_exit, j);
	if (j->proc != NULL)
		process_set_background (j->proc);
	free (amp);
	return j->proc != NULL;
}

static bool
job_ok (const Job *j)
{
	return WIFEXITED (j->status) && WEXITSTATUS (j->status) == 0;
}

static void
launch_free (Launch *l)
{
	process_free (l->proc);
	sb_free (&l->out);
	free (l->id);
	free (l->error);
	free (l->title);
	free (l->project);
	free (l);
}

static void
launch_output (Process *p, const char *data, size_t len, void *owner)
{
	(void) p;
	Launch *l = owner;
	if (l->out.len + len <= MAX_OUTPUT)
		sb_addn (&l->out, data, len);
}

static void
launch_exit (Process *p, int status, void *owner)
{
	Launch *l = owner;
	l->proc = NULL;
	process_free (p);
	const char *out = l->out.s != NULL ? l->out.s : "";
	bool exited = WIFEXITED (status) && WEXITSTATUS (status) == 0;
	l->id = amp_thread_in_output (out, l->out.len);
	l->ok = exited && l->id != NULL;
	if (!l->ok) {
		char *why = amp_first_line (out, l->out.len);
		char *how = amp_describe_exit (status);
		l->error = why != NULL && !exited ? xstrdup (why)
			: why != NULL ? xasprintf ("amp printed no thread: %s", why)
			: xasprintf ("amp %s", how);
		free (why);
		free (how);
	}
	l->done = true;
	if (l->nt != NULL)
		return;
	/* No dial waits for it: a thread is not opened from here, between
	   two keys of whatever is being typed. */
	if (l->ok)
		minibuf_write ("The thread %s has started in an orb for %s; amp-tasks lists it", l->id, l->project);
	else
		minibuf_error ("Cannot start the thread in an orb: %s", l->error);
	launch_free (l);
}

/*--------------------------------------------------------------------------
 * Projects.
 *--------------------------------------------------------------------------*/

static void
projects_clear (NewThread *nt)
{
	for (size_t i = 0; i < nt->nprojects; i++) {
		free (nt->projects[i].path);
		free (nt->projects[i].about);
		free (nt->projects[i].dir);
	}
	free (nt->projects);
	nt->projects = NULL;
	nt->nprojects = 0;
}

static Project *
current (NewThread *nt)
{
	return nt->project < nt->nprojects ? &nt->projects[nt->project] : NULL;
}

/* What a project is called on the dial. */
static char *
project_name (const Project *p)
{
	return p->path != NULL ? xstrdup (p->path) : compact_path (p->dir);
}

static int
compare_projects (const void *a, const void *b)
{
	const Project *p = a, *q = b;
	return strcasecmp (p->path, q->path);
}

static char *
json_path (const Json *project)
{
	const char *name = json_string (json_get (project, "name"));
	const char *ns = json_string (json_get (project, "namespace"));
	if (name == NULL || *name == '\0')
		return NULL;
	return ns != NULL && *ns != '\0' ? xasprintf ("%s/%s", ns, name) : xstrdup (name);
}

/* The directory to run Amp in for the project `path' (namespace/name). */
static char *
project_dir (const NewThread *nt, const char *path)
{
	if (nt->matched != NULL && strcasecmp (nt->matched, path) == 0)
		return xstrdup (nt->dir);
	const char *chosen = chosen_dirs != NULL ? map_get (chosen_dirs, path) : NULL;
	if (chosen != NULL && file_is_dir (chosen))
		return xstrdup (chosen);
	const char *slash = strrchr (path, '/');
	return amp_project_dir (slash != NULL ? slash + 1 : path);
}

/* The projects to choose from, from what Amp listed and matched,
   keeping the one chosen if there is one; else choosing the one
   matched, or the one chosen last time. */
static void
build_projects (NewThread *nt)
{
	const Project *was = current (nt);
	char *keep = was != NULL && was->path != NULL ? xstrdup (was->path) : NULL;
	bool kept_dir = was != NULL && was->path == NULL;
	projects_clear (nt);

	Json *list = known_projects != NULL ? amp_parse_output (known_projects, strlen (known_projects), '[', ']') : NULL;
	size_t cap = (list != NULL && list->type == JSON_ARRAY ? list->n : 0) + 2;
	nt->projects = xzalloc (cap * sizeof *nt->projects);
	bool have_matched = false;
	for (size_t i = 0; list != NULL && list->type == JSON_ARRAY && i < list->n; i++) {
		const Json *j = list->items[i];
		char *path = json_path (j);
		if (path == NULL || json_true (json_get (j, "archived"))) {
			free (path);
			continue;
		}
		Project *p = &nt->projects[nt->nprojects++];
		p->path = path;
		p->about = xstrdup_or_null (json_string (json_get (j, "description")));
		p->dir = project_dir (nt, path);
		have_matched |= nt->matched != NULL && strcasecmp (nt->matched, path) == 0;
	}
	json_free (list);
	if (nt->matched != NULL && !have_matched) {
		Project *p = &nt->projects[nt->nprojects++];
		p->path = xstrdup (nt->matched);
		p->about = xstrdup_or_null (nt->matched_about);
		p->dir = xstrdup (nt->dir);
	}
	if (nt->nprojects > 1)
		qsort (nt->projects, nt->nprojects, sizeof *nt->projects, compare_projects);
	if (nt->matched == NULL) {
		/* The directory alone, for a thread here in no project. */
		memmove (nt->projects + 1, nt->projects, nt->nprojects * sizeof *nt->projects);
		nt->projects[0] = (Project) { NULL, NULL, xstrdup (nt->dir) };
		nt->nprojects++;
	}

	const char *want = nt->touched ? keep : nt->matched != NULL ? nt->matched : last_project;
	nt->project = 0;
	for (size_t i = 0; i < nt->nprojects; i++) {
		const char *path = nt->projects[i].path;
		if (want != NULL ? path != NULL && strcasecmp (path, want) == 0 : kept_dir && path == NULL)
			nt->project = i;
	}
	free (keep);
}

/* The sizes of orb the project has warm snapshots of, once known. */
static void
refresh_warm (NewThread *nt)
{
	const Project *p = current (nt);
	uintptr_t w = p != NULL && p->path != NULL && warm_sizes != NULL ? (uintptr_t) map_get (warm_sizes, p->path) : 0;
	nt->warm = (unsigned) (w & ((1u << AMP_ORB_SIZES) - 1));
	if (!nt->orb || p == NULL || p->path == NULL || w != 0 || nt->snaps.proc != NULL || nt->snaps.done)
		return;
	const char *args[] = { "projects", "snapshots", "list", p->path, "--json", NULL };
	free (nt->snaps_for);
	nt->snaps_for = xstrdup (p->path);
	job_start (&nt->snaps, args, nt->dir);
}

/* Act on what the commands run for the dial said. */
static void
take_jobs (NewThread *nt)
{
	if (nt->list.done) {
		nt->list.done = false;
		free (nt->list_error);
		nt->list_error = NULL;
		const char *out = nt->list.out.s != NULL ? nt->list.out.s : "";
		Json *j = amp_parse_output (out, nt->list.out.len, '[', ']');
		if (job_ok (&nt->list) && j != NULL && j->type == JSON_ARRAY) {
			free (known_projects);
			known_projects = xstrdup (out);
		} else {
			char *why = amp_first_line (out, nt->list.out.len);
			nt->list_error = why != NULL ? why : xstrdup ("amp projects list failed");
		}
		json_free (j);
		build_projects (nt);
		refresh_warm (nt);
	}
	if (nt->status.done) {
		nt->status.done = false;
		Json *j = amp_parse_output (nt->status.out.s != NULL ? nt->status.out.s : "", nt->status.out.len, '{', '}');
		const Json *p = json_get (j, "project");
		char *path = job_ok (&nt->status) && p != NULL && p->type == JSON_OBJECT ? json_path (p) : NULL;
		if (path != NULL) {
			free (nt->matched);
			nt->matched = path;
			free (nt->matched_about);
			nt->matched_about = xstrdup_or_null (json_string (json_get (p, "description")));
			build_projects (nt);
			refresh_warm (nt);
		}
		json_free (j);
	}
	if (nt->snaps.done) {
		nt->snaps.done = false;
		Json *j = amp_parse_output (nt->snaps.out.s != NULL ? nt->snaps.out.s : "", nt->snaps.out.len, '[', ']');
		uintptr_t w = 1u << AMP_ORB_SIZES;
		for (size_t i = 0; j != NULL && j->type == JSON_ARRAY && i < j->n; i++) {
			int s = amp_orb_size (json_string (json_get (j->items[i], "environmentResource")));
			if (s >= 0)
				w |= 1u << s;
		}
		json_free (j);
		if (job_ok (&nt->snaps) && nt->snaps_for != NULL) {
			if (warm_sizes == NULL)
				warm_sizes = map_new ();
			map_set (warm_sizes, nt->snaps_for, (void *) w);
		}
		refresh_warm (nt);
	}
}

/*--------------------------------------------------------------------------
 * Choosing.
 *--------------------------------------------------------------------------*/

static void
choose (NewThread *nt, size_t k)
{
	if (k >= nt->dial.n || k == nt->sel)
		return;
	nt->sel = k;
	nt->info = 0;
}

static void
turn (NewThread *nt, long by)
{
	long k = (long) nt->sel + by;
	choose (nt, (size_t) MAX (0, MIN (k, (long) nt->dial.n - 1)));
}

static void
set_orb (NewThread *nt, bool orb)
{
	nt->orb = orb;
	if (!orb && (nt->focus == F_SIZE || nt->focus == F_MESSAGE))
		nt->focus = F_WHERE;
	refresh_warm (nt);
}

static void
set_size (NewThread *nt, int size)
{
	nt->size = MAX (0, MIN (size, AMP_ORB_SIZES - 1));
}

static void
cycle_project (NewThread *nt, long by)
{
	if (nt->nprojects == 0)
		return;
	long n = (long) nt->nprojects;
	nt->project = (size_t) ((((long) nt->project + by) % n + n) % n);
	nt->touched = true;
	refresh_warm (nt);
}

/* Whether field `f' can be chosen: the orb's only for an orb. */
static bool
usable (const NewThread *nt, enum Focus f)
{
	return nt->orb || (f != F_SIZE && f != F_MESSAGE);
}

static void
move_focus (NewThread *nt, int by, bool wrap)
{
	int f = (int) nt->focus;
	for (int i = 0; i < F_COUNT; i++) {
		f += by;
		if (f < 0 || f >= F_COUNT) {
			if (!wrap)
				return;
			f = (f + F_COUNT) % F_COUNT;
		}
		if (usable (nt, (enum Focus) f)) {
			nt->focus = (enum Focus) f;
			return;
		}
	}
}

/*--------------------------------------------------------------------------
 * The message.
 *--------------------------------------------------------------------------*/

static void
splice (NewThread *nt, size_t from, size_t to, const char *s, size_t n)
{
	StrBuf sb;
	sb_init (&sb);
	sb_addn (&sb, nt->msg.s != NULL ? nt->msg.s : "", from);
	sb_addn (&sb, s, n);
	if (nt->msg.s != NULL)
		sb_add (&sb, nt->msg.s + to);
	sb_free (&nt->msg);
	nt->msg = sb;
	nt->pos = from + n;
}

static const char *
msg_text (const NewThread *nt)
{
	return nt->msg.s != NULL ? nt->msg.s : "";
}

/* Whether the message has more than spaces. */
static bool
has_message (const NewThread *nt)
{
	for (const char *s = msg_text (nt); *s != '\0'; s++)
		if (!isspace ((unsigned char) *s))
			return true;
	return false;
}

/* Type `s' into the message, choosing an orb for it. */
static void
type_text (NewThread *nt, const char *s, size_t n)
{
	if (!nt->orb) {
		set_notice (nt, true, "A thread here starts in Amp's TUI: type it there, or choose Orb");
		return;
	}
	nt->focus = F_MESSAGE;
	splice (nt, nt->pos, nt->pos, s, n);
}

/* Edit the message with `key'; false if it is not an editing key. */
static bool
edit_message (NewThread *nt, Keystroke key)
{
	size_t len = nt->msg.len;
	const char *s = msg_text (nt);
	switch (key) {
	case KBD_CTRL | 'a':
	case KBD_HOME:
		nt->pos = 0;
		return true;
	case KBD_CTRL | 'e':
	case KBD_END:
		nt->pos = len;
		return true;
	case KBD_CTRL | 'b':
	case KBD_LEFT:
		nt->pos = utf8_prev_char (s, len, nt->pos);
		return true;
	case KBD_CTRL | 'f':
	case KBD_RIGHT:
		nt->pos = utf8_next_char (s, len, nt->pos);
		return true;
	case KBD_BS:
		if (nt->pos == 0)
			ding ();
		else
			splice (nt, utf8_prev_char (s, len, nt->pos), nt->pos, "", 0);
		return true;
	case KBD_CTRL | 'd':
	case KBD_DEL:
		if (nt->pos == len)
			ding ();
		else
			splice (nt, nt->pos, utf8_next_char (s, len, nt->pos), "", 0);
		return true;
	case KBD_CTRL | 'k':
		splice (nt, nt->pos, len, "", 0);
		return true;
	case KBD_CTRL | 'u':
		splice (nt, 0, nt->pos, "", 0);
		return true;
	default:
		return false;
	}
}

/*--------------------------------------------------------------------------
 * The mouse.
 *--------------------------------------------------------------------------*/

static bool
detent_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch != NULL)
		return true;
	if (ev->kind == TUI_WHEEL)
		turn (nt, ev->wheel);
	else if (ev->kind == TUI_PRESS || ev->kind == TUI_DRAG) {
		/* Dragging turns the dial to the detent nearest the pointer. */
		nt->focus = F_DIAL;
		choose (nt, ev->kind == TUI_PRESS ? (size_t) ev->a : amp_dial_nearest (nt->xs, nt->dial.n, ev->rect.x + ev->x));
	}
	return true;
}

static bool
project_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch != NULL)
		return true;
	if (ev->kind == TUI_WHEEL)
		cycle_project (nt, ev->wheel);
	else if (ev->kind == TUI_PRESS) {
		nt->focus = F_PROJECT;
		if (ev->a == PROJECT_NAME)
			nt->want_pick = true;
		else
			cycle_project (nt, ev->a == PROJECT_PREV ? -1 : 1);
	}
	return true;
}

static bool
where_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch == NULL && ev->kind == TUI_PRESS) {
		nt->focus = F_WHERE;
		set_orb (nt, ev->a == 1);
	}
	return true;
}

static bool
size_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch != NULL)
		return true;
	if (ev->kind == TUI_WHEEL)
		set_size (nt, nt->size + ev->wheel);
	else if (ev->kind == TUI_PRESS) {
		set_orb (nt, true);
		nt->focus = F_SIZE;
		set_size (nt, (int) ev->a);
	}
	return true;
}

static bool
message_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch != NULL || ev->kind != TUI_PRESS)
		return true;
	set_orb (nt, true);
	nt->focus = F_MESSAGE;
	/* Point goes to the character clicked. */
	const char *s = msg_text (nt);
	size_t len = nt->msg.len, i = MIN (nt->msg_start, len);
	int col = ev->rect.x + ev->x - nt->msg_x;
	for (int w = 0; i < len;) {
		size_t next = utf8_next_char (s, len, i);
		w += tui_width (s + i, next - i);
		if (w > col)
			break;
		i = next;
	}
	nt->pos = i;
	return true;
}

static bool
backdrop_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (ev->kind == TUI_PRESS)
		nt->want_cancel = true;
	return true;
}

static bool
panel_event (const TuiEvent *ev, void *data)
{
	(void) ev;
	(void) data;
	return true;
}

/*--------------------------------------------------------------------------
 * Drawing.
 *--------------------------------------------------------------------------*/

static void
region (NewThread *nt, TuiRect r, enum Part part, long a, TuiHandler handler)
{
	TuiRegionSpec spec = { KEY (part, a), handler, nt, 0, a, 0, TUI_CURSOR_POINTER, true };
	tui_region (r, &spec);
}

/* The three rows of the dial from row `y': bars, detents and labels. */
static void
paint_dial (NewThread *nt, TuiRect r, int y)
{
	static const char *const bars[] = { "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
	static const char *const ascii_bars[] = { "_", "_", ".", ".", ":", ":", "|", "|" };
	size_t n = nt->dial.n;
	amp_dial_centres (&nt->dial, r.w - 2, nt->xs);
	for (size_t k = 0; k < n; k++)
		nt->xs[k] += r.x + 1;

	/* Each detent can be clicked from midway to the next. */
	for (size_t k = 0; k < n; k++) {
		int a = k == 0 ? r.x : (nt->xs[k - 1] + nt->xs[k]) / 2 + 1;
		int b = k + 1 == n ? r.x + r.w : (nt->xs[k] + nt->xs[k + 1]) / 2 + 1;
		region (nt, (TuiRect) { a, y, b - a, 3 }, P_DETENT, (long) k, detent_event);
	}

	/* The track, lit up to the fill, which fades in over a cell. */
	for (size_t k = 1; k < n; k++) {
		int x0 = nt->xs[k - 1], x1 = nt->xs[k];
		for (int x = x0 + 1; x < x1; x++) {
			double at = (double) (k - 1) + (double) (x - x0) / (x1 - x0);
			double t = clamp01 ((nt->fill - at) * (x1 - x0) + 0.5);
			tui_put_blend (y + 1, x, 1, t >= 0.5 ? glyph ("━", "=") : glyph ("─", "-"), FACE_TUI_MUTED,
				       FACE_AMP_DIAL, t, 0);
		}
	}

	for (size_t k = 0; k < n; k++) {
		double lit = clamp01 (nt->fill - (double) k + 1);
		/* The bars rise in steps from the lowest detent, as they are lit. */
		int full = n == 1 ? 8 : 2 + (int) ((6 * k + (n - 1) / 2) / (n - 1));
		int h = 1 + (int) ((full - 1) * lit + 0.5);
		const char *bar = tui_unicode () ? bars[h - 1] : ascii_bars[h - 1];
		tui_put_blend (y, nt->xs[k], 1, bar, FACE_TUI_MUTED, FACE_AMP_DIAL, lit, 0);
		tui_put_blend (y + 1, nt->xs[k], 1, lit >= 0.5 ? glyph ("●", "*") : glyph ("○", "o"), FACE_TUI_MUTED,
			       FACE_AMP_DIAL, lit, 0);

		const char *label = nt->dial.v[k].label;
		int w = tui_width (label, strlen (label));
		int x = MAX (nt->xs[k] - (w - 1) / 2, r.x);
		const char *from = tui_hovered (KEY (P_DETENT, k)) ? FACE_TUI_TITLE : FACE_TUI_MUTED;
		tui_put_blend (y + 2, x, r.x + r.w - x, label, from, FACE_AMP_DIAL, nt->lift[k], 0);
	}
}

/* A chip to click, [like this], lit `on' of the way; its width. */
static int
paint_chip (NewThread *nt, int y, int x, int end, const char *label, double on, bool off, bool warm,
	    enum Part part, long a, TuiHandler handler)
{
	int lw = tui_width (label, strlen (label)), w = lw + 2 + (warm ? 1 : 0);
	if (x + w > end)
		return 0;
	unsigned dim = off ? TUI_DIM : 0;
	bool hot = !off && tui_hovered (KEY (part, a));
	tui_put_blend (y, x, 1, "[", FACE_TUI_BORDER, FACE_AMP_DIAL, on, dim);
	tui_put_blend (y, x + 1, lw, label, hot ? FACE_TUI_TITLE : FACE_TUI_MUTED, FACE_AMP_DIAL, on, dim);
	if (warm)
		tui_put (y, x + 1 + lw, 1, glyph ("•", "*"), FACE_SUCCESS, dim);
	tui_put_blend (y, x + w - 1, 1, "]", FACE_TUI_BORDER, FACE_AMP_DIAL, on, dim);
	region (nt, (TuiRect) { x, y, w, 1 }, part, a, handler);
	return w;
}

static void
paint_field_name (NewThread *nt, TuiRect r, int y, enum Focus f, const char *name)
{
	bool on = nt->focus == f;
	if (on && nt->launch == NULL)
		tui_put (y, r.x - 2, 1, glyph ("▌", ">"), FACE_AMP_DIAL, 0);
	tui_put (y, r.x, LABEL_WIDTH, name, on ? FACE_TUI_TITLE : FACE_TUI_MUTED, usable (nt, f) ? 0 : TUI_DIM);
}

static void
paint_project (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, end = r.x + r.w;
	paint_field_name (nt, r, y, F_PROJECT, "Project");
	const Project *p = current (nt);
	if (p == NULL)
		return;
	char *name = project_name (p);
	bool hot = tui_hovered (KEY (P_PROJECT, PROJECT_NAME));
	tui_put (y, x, 1, glyph ("‹", "<"), tui_hovered (KEY (P_PROJECT, PROJECT_PREV)) ? FACE_AMP_DIAL : FACE_TUI_MUTED, 0);
	region (nt, (TuiRect) { x, y, 2, 1 }, P_PROJECT, PROJECT_PREV, project_event);
	int nw = tui_put (y, x + 2, MAX (end - x - 6, 1), name, FACE_TUI_TITLE, hot ? TUI_UNDERLINE : 0);
	region (nt, (TuiRect) { x + 2, y, nw, 1 }, P_PROJECT, PROJECT_NAME, project_event);
	int ax = x + 2 + nw + 1;
	tui_put (y, ax, 1, glyph ("›", ">"), tui_hovered (KEY (P_PROJECT, PROJECT_NEXT)) ? FACE_AMP_DIAL : FACE_TUI_MUTED, 0);
	region (nt, (TuiRect) { ax - 1, y, 2, 1 }, P_PROJECT, PROJECT_NEXT, project_event);
	free (name);

	/* What it means here, or in an orb. */
	char *note = NULL;
	const char *face = FACE_TUI_MUTED;
	if (nt->orb && p->path == NULL) {
		note = xasprintf ("not an Amp project: %s or %s chooses one", glyph ("‹", "<"), glyph ("›", ">"));
		face = FACE_WARNING;
	} else if (nt->orb)
		note = xstrdup_or_null (p->about);
	else if (p->path == NULL)
		note = xstrdup ("in no Amp project");
	else if (p->dir != NULL)
		note = compact_path (p->dir);
	else
		note = xstrdup ("no checkout known: RET asks for one");
	int nx = ax + 3;
	if (nt->list.proc != NULL || nt->status.proc != NULL) {
		static const char *frames[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
		static const char *ascii[] = { "|", "/", "-", "\\" };
		int64_t t = monotonic_ms () / 80;
		tui_put (y, end - 1, 1, tui_unicode () ? frames[t % 10] : ascii[t % 4], FACE_AMP_DIAL, 0);
		end -= 2;
	}
	if (note != NULL && nx < end)
		tui_put (y, nx, end - nx, note, face, 0);
	free (note);
}

static void
paint_where (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, end = r.x + r.w;
	paint_field_name (nt, r, y, F_WHERE, "Run in");
	x += paint_chip (nt, y, x, end, "Local", 1 - nt->orb_t, false, false, P_WHERE, 0, where_event) + 1;
	paint_chip (nt, y, x, end, "Orb", nt->orb_t, false, false, P_WHERE, 1, where_event);
}

static void
paint_sizes (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, end = r.x + r.w;
	paint_field_name (nt, r, y, F_SIZE, "Orb size");
	/* A space between the chips, and the marks of warm snapshots, if
	   there is room. */
	int need = 0, marks = 0;
	for (int i = 0; i < AMP_ORB_SIZES; i++) {
		need += (int) strlen (amp_orb_sizes[i]) + 3;
		marks += nt->orb && (nt->warm & (1u << i)) ? 1 : 0;
	}
	int gap = x + need + marks <= end ? 1 : 0;
	bool show_warm = x + need - (1 - gap) * AMP_ORB_SIZES + marks <= end;
	for (int i = 0; i < AMP_ORB_SIZES; i++) {
		bool warm = show_warm && nt->orb && (nt->warm & (1u << i));
		x += paint_chip (nt, y, x, end, amp_orb_sizes[i], nt->chip[i] * nt->orb_t, !nt->orb, warm, P_SIZE, i,
				 size_event) + gap;
	}
}

static void
paint_message (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, end = r.x + r.w;
	paint_field_name (nt, r, y, F_MESSAGE, "Message");
	region (nt, (TuiRect) { x, y, end - x, 1 }, P_MESSAGE, 0, message_event);
	x += tui_put (y, x, end - x, glyph ("❯ ", "> "), FACE_AMP_DIAL, nt->orb ? 0 : TUI_DIM);
	nt->msg_x = x;
	nt->cursor_y = y;
	nt->cursor_x = x;
	const char *s = msg_text (nt);
	if (nt->msg.len == 0) {
		nt->msg_start = 0;
		tui_put (y, x, end - x, nt->orb ? "what the agent is to do first" : "typed in Amp's TUI once it opens",
			 FACE_TUI_MUTED, nt->orb ? 0 : TUI_DIM);
		return;
	}
	/* Scrolled to keep the cursor in sight. */
	int avail = MAX (end - x - 1, 1);
	size_t start = MIN (nt->msg_start, nt->pos);
	while (tui_width (s + start, nt->pos - start) >= avail && start < nt->pos)
		start = utf8_next_char (s, nt->msg.len, start);
	nt->msg_start = start;
	tui_put (y, x, avail, s + start, NULL, nt->orb ? 0 : TUI_DIM);
	nt->cursor_x = x + tui_width (s + start, nt->pos - start);
}

/* The command that will be run, as a shell would show it. */
static char *
command_line (NewThread *nt)
{
	const AmpDetent *d = &nt->dial.v[nt->sel];
	const Project *p = current (nt);
	if (!nt->orb) {
		char *dir = p != NULL && p->dir != NULL ? compact_path (p->dir) : xstrdup ("a directory asked for");
		char *s = xasprintf ("amp --mode %s, in %s", d->mode, dir);
		free (dir);
		return s;
	}
	return xasprintf ("amp -x %s -ox --project %s --orb-size a1.%s --mode %s", has_message (nt) ? "'…'" : "MESSAGE",
			  p != NULL && p->path != NULL ? p->path : "PROJECT", amp_orb_sizes[nt->size], d->mode);
}

static void
paint_status (NewThread *nt, TuiRect r, int y)
{
	int x = r.x, end = r.x + r.w;
	if (nt->launch != NULL || nt->want_start || nt->notice == NULL) {
		static const char *frames[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
		static const char *ascii[] = { "|", "/", "-", "\\" };
		int64_t t = monotonic_ms () / 80;
		if (nt->launch != NULL) {
			x += tui_put (y, x, end - x, tui_unicode () ? frames[t % 10] : ascii[t % 4], FACE_AMP_DIAL, 0) + 1;
			char *s = xasprintf ("Starting it in an orb for %s; C-g lets it go on alone", nt->launch->project);
			tui_put (y, x, end - x, s, FACE_TUI_MUTED, 0);
			free (s);
		} else if (nt->want_start) {
			x += tui_put (y, x, end - x, tui_unicode () ? frames[t % 10] : ascii[t % 4], FACE_AMP_DIAL, 0) + 1;
			tui_put (y, x, end - x, "Starting once Amp has said which project this is...", FACE_TUI_MUTED, 0);
		} else if (nt->orb && nt->warm != 0) {
			x += tui_put (y, x, end - x, glyph ("•", "*"), FACE_SUCCESS, 0) + 1;
			tui_put (y, x, end - x, "a warm snapshot: an orb of this size starts sooner", FACE_TUI_MUTED, 0);
		} else if (nt->list_error != NULL && nt->nprojects <= 1) {
			char *s = xasprintf ("Cannot list Amp's projects: %s", nt->list_error);
			tui_put (y, x, end - x, s, FACE_WARNING, 0);
			free (s);
		}
		return;
	}
	tui_put (y, x, end - x, nt->notice, nt->notice_error ? FACE_ERROR : FACE_TUI_MUTED, 0);
}

static void
paint_body (TuiRect r, void *data)
{
	NewThread *nt = data;
	const AmpDetent *d = &nt->dial.v[nt->sel];
	int y = r.y;
#define ROW(n) (y + (n) < r.y + r.h)
	if (ROW (3))
		paint_dial (nt, r, y + 1);
	if (nt->focus == F_DIAL && nt->launch == NULL && ROW (2))
		tui_put (y + 2, r.x - 2, 1, glyph ("▌", ">"), FACE_AMP_DIAL, 0);
	if (ROW (5)) {
		int x = r.x + tui_put (y + 5, r.x, r.w, "Agent: ", FACE_TUI_MUTED, 0);
		tui_put_blend (y + 5, x, r.x + r.w - x, d->label, FACE_TUI_MUTED, FACE_TUI_TITLE, nt->info, 0);
	}
	if (ROW (6)) {
		int x = r.x + tui_put (y + 6, r.x, r.w, "Mode:  ", FACE_TUI_MUTED, 0);
		char *mode = xasprintf ("--mode %s", d->mode);
		tui_put (y + 6, x, r.x + r.w - x, mode, NULL, 0);
		free (mode);
	}
	if (ROW (7)) {
		char *about = amp_detent_about (d);
		tui_put (y + 7, r.x, r.w, about, FACE_TUI_MUTED, 0);
		free (about);
	}
	if (ROW (8))
		for (int x = r.x; x < r.x + r.w; x++)
			tui_put (y + 8, x, 1, glyph ("─", "-"), FACE_TUI_BORDER, 0);
	if (ROW (9))
		paint_project (nt, r, y + 9);
	if (ROW (10))
		paint_where (nt, r, y + 10);
	if (ROW (11))
		paint_sizes (nt, r, y + 11);
	nt->cursor_on = false;
	if (ROW (12)) {
		paint_message (nt, r, y + 12);
		nt->cursor_on = nt->focus == F_MESSAGE && nt->orb && nt->launch == NULL;
	}
	if (ROW (13)) {
		/* On a second line if it is too long, broken at a space. */
		char *cmd = command_line (nt);
		int x = r.x + tui_put (y + 13, r.x, r.w, "$ ", FACE_TUI_BORDER, 0), avail = r.x + r.w - x;
		size_t len = strlen (cmd), cut = len;
		if (tui_width (cmd, len) > avail && ROW (14)) {
			for (size_t i = 0; i < len && tui_width (cmd, i) <= avail; i++)
				if (cmd[i] == ' ')
					cut = i;
		}
		tui_put (y + 13, x, cut < len ? tui_width (cmd, cut) : avail, cmd, FACE_TUI_MUTED, 0);
		if (cut < len)
			tui_put (y + 14, x + 2, avail - 2, cmd + cut + 1, FACE_TUI_MUTED, 0);
		free (cmd);
	}
	if (ROW (15))
		paint_status (nt, r, y + 15);
#undef ROW
}

static void
draw (void *data)
{
	NewThread *nt = data;
	int width = (int) term_width (), height = (int) term_height ();
	tui_dim ((TuiRect) { 0, 0, width, height });
	region (nt, (TuiRect) { 0, 0, width, height }, P_BACKDROP, 0, backdrop_event);

	int pw = MIN (width, PANEL_WIDTH), ph = MIN (height, BODY_ROWS + 2);
	TuiHint hints[] = {
		{ glyph ("←→", "<->"), "turn", KBD_RIGHT },
		{ glyph ("↑↓", "up/down"), "field", KBD_DOWN },
		{ "RET", "start", KBD_RET },
		{ "C-g", nt->launch != NULL ? "leave" : "cancel", KBD_CANCEL },
	};
	char *badge = nt->orb ? xasprintf ("%s%s", glyph ("Orb · ", "Orb, "), amp_orb_sizes[nt->size]) : xstrdup ("Local");
	TuiPanel panel = { TUI_BORDER_ROUNDED, FACE_TUI_PANEL, NULL, "New Amp thread", badge, hints,
			   sizeof hints / sizeof hints[0], 2, 0 };
	TuiRegionSpec spec = { KEY (P_PANEL, 0), panel_event, nt, 0, 0, 0, TUI_CURSOR_DEFAULT, true };
	int py = MAX ((height - ph) / 2 - 1, 0);
	tui_render (tui_clickable (&spec, tui_panel (&panel, tui_custom (-1, -1, paint_body, nt))),
		    (TuiRect) { (width - pw) / 2, py, pw, ph });
	free (badge);
	term_set_cursor_visible (nt->cursor_on);
	if (nt->cursor_on)
		term_move ((size_t) nt->cursor_y, (size_t) MIN (MAX (nt->cursor_x, 0), width - 1));
}

/* Move what moves on by the time since the last frame; whether
   anything is still moving. */
static bool
step (NewThread *nt)
{
	int64_t now = monotonic_ms ();
	double dt = (double) MIN (now - nt->last, (int64_t) MAX_STEP_MS);
	nt->last = now;
	bool moving = amp_ease (&nt->fill, (double) nt->sel, dt, TAU_FILL);
	for (size_t k = 0; k < nt->dial.n; k++)
		moving |= amp_ease (&nt->lift[k], k == nt->sel, dt, TAU_LIFT);
	moving |= amp_ease (&nt->orb_t, nt->orb, dt, TAU_CHIP);
	for (int i = 0; i < AMP_ORB_SIZES; i++)
		moving |= amp_ease (&nt->chip[i], i == nt->size, dt, TAU_CHIP);
	moving |= amp_ease (&nt->info, 1, dt, TAU_INFO);
	return moving;
}

/*--------------------------------------------------------------------------
 * Starting.
 *--------------------------------------------------------------------------*/

/* Ask for a directory to run Amp in for `p'; NULL if none is given. */
static char *
ask_dir (NewThread *nt, const Project *p)
{
	char *prompt = xasprintf ("Directory of %s: ", p->path);
	char *initial = xstrcat3 (nt->dir, str_has_suffix (nt->dir, "/") ? "" : "/", "");
	tui_overlay_pop (draw, nt);
	char *dir = picker_read_file (prompt, initial, NULL, false);
	tui_overlay_push (draw, nt);
	free (prompt);
	free (initial);
	if (dir != NULL && !file_is_dir (dir)) {
		char *msg = xasprintf ("%s is not a directory", dir);
		set_notice (nt, true, msg);
		free (msg);
		free (dir);
		return NULL;
	}
	return dir;
}

/* Start the thread, or say why not; whether the dial is done. */
static bool
start (NewThread *nt, enum Result *result)
{
	const Project *p = current (nt);
	const AmpDetent *d = &nt->dial.v[nt->sel];
	if (p == NULL)
		return false;
	if (!nt->orb) {
		char *dir = p->dir != NULL ? xstrdup (p->dir) : ask_dir (nt, p);
		if (dir == NULL)
			return false;
		if (p->dir == NULL) {
			if (chosen_dirs == NULL)
				chosen_dirs = map_new ();
			free (map_get (chosen_dirs, p->path));
			map_set (chosen_dirs, p->path, xstrdup (dir));
		}
		nt->run_dir = dir;
		*result = R_LOCAL;
		return true;
	}
	if (p->path == NULL) {
		nt->focus = F_PROJECT;
		set_notice (nt, true, "An orb runs an Amp project: choose one (← and →, or click it)");
		return false;
	}
	if (!has_message (nt)) {
		nt->focus = F_MESSAGE;
		set_notice (nt, true, "A thread in an orb starts on its first message: type it");
		return false;
	}
	char *amp = amp_find (true);
	if (amp == NULL)
		return false;
	StrVec args = { NULL, 0, 0 };
	sv_push (&args, amp);
	amp_orb_args (&args, d->mode, p->path, nt->size, msg_text (nt));
	const char **argv = xmalloc ((args.n + 1) * sizeof *argv);
	for (size_t i = 0; i < args.n; i++)
		argv[i] = args.v[i];
	argv[args.n] = NULL;
	Launch *l = xzalloc (sizeof *l);
	sb_init (&l->out);
	l->proc = process_start (argv, NULL, p->dir != NULL ? p->dir : nt->dir, false, 0, 0, NULL, launch_output,
				 launch_exit, l);
	free (argv);
	sv_clear (&args);
	free (args.v);
	free (amp);
	if (l->proc == NULL) {
		launch_free (l);
		set_notice (nt, true, "Cannot run amp");
		return false;
	}
	process_set_background (l->proc);
	l->nt = nt;
	l->project = xstrdup (p->path);
	StrBuf title;
	sb_init (&title);
	for (const char *s = msg_text (nt); *s != '\0' && *s != '\n'; s++)
		sb_addc (&title, *s);
	l->title = sb_take (&title);
	nt->launch = l;
	set_notice (nt, false, NULL);
	return false;
}

/*--------------------------------------------------------------------------
 * The loop.
 *--------------------------------------------------------------------------*/

static enum Result
run (NewThread *nt)
{
	enum Result result = R_CANCEL;
	Utf8Pending utf8 = { { 0 }, 0, 0 };
	tui_overlay_push (draw, nt);
	nt->last = monotonic_ms ();
	for (;;) {
		bool moving = step (nt);
		term_redisplay ();
		term_refresh ();

		Launch *l = nt->launch;
		if (l != NULL && l->done) {
			nt->launch = NULL;
			if (l->ok) {
				nt->open_id = xstrdup (l->id);
				free (nt->notice);
				nt->notice = xstrdup (l->title);
				launch_free (l);
				result = R_OPEN;
				break;
			}
			char *msg = xasprintf ("Cannot start the thread in an orb: %s", l->error);
			set_notice (nt, true, msg);
			free (msg);
			launch_free (l);
			continue;
		}

		bool waiting = nt->launch != NULL || nt->list.proc != NULL || nt->status.proc != NULL;
		Keystroke key = getkeystroke (moving ? FRAME_MS : waiting ? POLL_MS : GETKEY_DEFAULT);
		take_jobs (nt);
		if (nt->want_start && nt->list.proc == NULL && nt->status.proc == NULL) {
			nt->want_start = false;
			if (start (nt, &result))
				goto done;
		}
		if (key == KBD_NOKEY)
			continue;

		if (KBD_IS_MOUSE (key))
			tui_dispatch_mouse (key);
		else if (key == KBD_CANCEL || key == KBD_ESCAPE)
			nt->want_cancel = true;
		else if (nt->launch != NULL)
			ding ();
		else {
			nt->want_start = false;
			if (key != KBD_RET)
				set_notice (nt, false, NULL);
			bool on_message = nt->focus == F_MESSAGE;
			if (on_message && edit_message (nt, key))
				continue;
			switch (key) {
			case KBD_RET:
				/* Until then, the project may not be the one it will be. */
				if (nt->list.proc != NULL || nt->status.proc != NULL)
					nt->want_start = true;
				else if (start (nt, &result))
					goto done;
				break;
			case KBD_TAB:
				move_focus (nt, 1, true);
				break;
			case KBD_UP:
			case KBD_CTRL | 'p':
				move_focus (nt, -1, false);
				break;
			case KBD_DOWN:
			case KBD_CTRL | 'n':
				move_focus (nt, 1, false);
				break;
			case KBD_LEFT:
			case KBD_RIGHT:
			case KBD_CTRL | 'b':
			case KBD_CTRL | 'f': {
				int by = key == KBD_LEFT || key == (KBD_CTRL | 'b') ? -1 : 1;
				if (nt->focus == F_PROJECT)
					cycle_project (nt, by);
				else if (nt->focus == F_WHERE)
					set_orb (nt, by > 0);
				else if (nt->focus == F_SIZE)
					set_size (nt, nt->size + by);
				else
					turn (nt, by);
				break;
			}
			case KBD_HOME:
			case KBD_END:
				if (nt->focus == F_SIZE)
					set_size (nt, key == KBD_HOME ? 0 : AMP_ORB_SIZES - 1);
				else if (nt->focus == F_DIAL)
					choose (nt, key == KBD_HOME ? 0 : nt->dial.n - 1);
				break;
			case KBD_CTRL | 'y':
				if (kill_ring_text != NULL)
					type_text (nt, kill_ring_text->text, strlen (kill_ring_text->text));
				else
					ding ();
				break;
			case KBD_BRACKETED_PASTE: {
				char *s = term_take_pending_paste ();
				if (s != NULL)
					type_text (nt, s, strlen (s));
				free (s);
				break;
			}
			default:
				if (key == ' ' && !on_message) {
					/* Space chooses what is focused. */
					if (nt->focus == F_PROJECT)
						nt->want_pick = true;
					else if (nt->focus == F_WHERE)
						set_orb (nt, !nt->orb);
					else if (nt->focus == F_SIZE)
						set_size (nt, (nt->size + 1) % AMP_ORB_SIZES);
					else
						choose (nt, (nt->sel + 1) % nt->dial.n);
				} else if (!on_message && key >= '1' && key <= '9' && (size_t) (key - '1') < nt->dial.n)
					choose (nt, (size_t) (key - '1'));
				else if (key <= 0xff && key >= 0x20 && key != 0x7f) {
					char ch[4];
					size_t n;
					if (utf8_pending_feed (&utf8, (unsigned char) key, ch, &n))
						type_text (nt, ch, n);
				} else
					ding ();
				break;
			}
		}

		if (nt->want_cancel) {
			if (nt->launch != NULL) {
				nt->launch->nt = NULL;
				nt->launch = NULL;
				result = R_DETACHED;
			}
			break;
		}
		if (nt->want_pick) {
			nt->want_pick = false;
			const Project *p = current (nt);
			if (p == NULL)
				continue;
			PickerSpec spec;
			memset (&spec, 0, sizeof spec);
			spec.prompt = "Project: ";
			spec.require_match = true;
			spec.preselect = true;
			spec.default_item = (int) nt->project;
			Picker *pk = picker_new (&spec);
			for (size_t i = 0; i < nt->nprojects; i++) {
				const Project *q = &nt->projects[i];
				char *name = project_name (q);
				char *dir = q->dir != NULL ? compact_path (q->dir) : NULL;
				char *note = q->path == NULL ? xstrdup ("this directory, in no Amp project")
					: dir != NULL && q->about != NULL ? xasprintf ("%s  %s", q->about, dir)
					: xstrdup_or_null (dir != NULL ? dir : q->about);
				picker_add (pk, name, note, 0, (void *) (uintptr_t) i);
				free (name);
				free (dir);
				free (note);
			}
			tui_overlay_pop (draw, nt);
			PickerChoice choice;
			picker_run (pk, &choice);
			tui_overlay_push (draw, nt);
			if (choice.kind == PICK_ITEM) {
				nt->project = (size_t) (uintptr_t) picker_item (pk, choice.item)->data;
				nt->touched = true;
				refresh_warm (nt);
			}
			free (choice.input);
			picker_free (pk);
			nt->last = monotonic_ms ();
		}
	}
done:
	tui_overlay_pop (draw, nt);
	tui_forget (nt);
	return result;
}

static void
new_thread_free (NewThread *nt)
{
	job_stop (&nt->list);
	job_stop (&nt->status);
	job_stop (&nt->snaps);
	sb_free (&nt->list.out);
	sb_free (&nt->status.out);
	sb_free (&nt->snaps.out);
	projects_clear (nt);
	amp_dial_free (&nt->dial);
	free (nt->xs);
	free (nt->lift);
	free (nt->dir);
	free (nt->matched);
	free (nt->matched_about);
	free (nt->list_error);
	free (nt->snaps_for);
	sb_free (&nt->msg);
	free (nt->notice);
	free (nt->run_dir);
	free (nt->open_id);
	free (nt);
}

/* Remember what was chosen, for the next dial. */
static void
remember_choices (NewThread *nt)
{
	free (last_mode);
	last_mode = xstrdup (nt->dial.v[nt->sel].label);
	const Project *p = current (nt);
	if (nt->touched && p != NULL) {
		free (last_project);
		last_project = xstrdup_or_null (p->path);
	}
	last_orb = nt->orb;
	last_size = nt->size;
}

static bool
F_amp_new_thread (long uniarg, Args *args)
{
	(void) uniarg;
	(void) args;
	char *amp = amp_find (true);
	if (amp == NULL)
		return false;
	free (amp);
	NewThread *nt = xzalloc (sizeof *nt);
	char *error;
	if (!amp_dial_parse (get_variable ("amp-mode-dial"), &nt->dial, &error)) {
		minibuf_error ("amp-mode-dial: %s", error);
		free (error);
		free (nt);
		return false;
	}
	sb_init (&nt->list.out);
	sb_init (&nt->status.out);
	sb_init (&nt->snaps.out);
	sb_init (&nt->msg);
	nt->xs = xzalloc (nt->dial.n * sizeof *nt->xs);
	nt->lift = xzalloc (nt->dial.n * sizeof *nt->lift);
	for (size_t k = 0; last_mode != NULL && k < nt->dial.n; k++)
		if (strcmp (nt->dial.v[k].label, last_mode) == 0)
			nt->sel = k;
	nt->fill = (double) nt->sel;
	nt->lift[nt->sel] = 1;
	nt->info = 1;
	int size = last_size >= 0 ? last_size : amp_orb_size (get_variable ("amp-orb-size"));
	nt->size = size >= 0 ? size : 2;
	nt->chip[nt->size] = 1;
	nt->orb = last_orb == 1;
	nt->orb_t = nt->orb;
	nt->focus = F_DIAL;
	nt->dir = cur_bp->dir != NULL && cur_bp->remote == NULL && file_is_dir (cur_bp->dir) ? xstrdup (cur_bp->dir)
		: get_home_dir ();

	build_projects (nt);
	refresh_warm (nt);
	const char *list[] = { "projects", "list", "--json", NULL };
	const char *status[] = { "projects", "status", "--json", NULL };
	job_start (&nt->list, list, nt->dir);
	job_start (&nt->status, status, nt->dir);

	enum Result result = run (nt);
	remember_choices (nt);
	bool ok = true;
	if (result == R_LOCAL) {
		const AmpDetent *d = &nt->dial.v[nt->sel];
		const char *targs[] = { "--mode", d->mode, NULL };
		char *name = xasprintf ("*amp: new %s thread*", d->label);
		ok = amp_start_terminal (targs, name, nt->run_dir);
		free (name);
	} else if (result == R_OPEN) {
		amp_tasks_relist ();
		ok = amp_open_thread (nt->open_id, nt->notice != NULL ? nt->notice : "", true);
		if (ok)
			minibuf_write ("Started %s in an orb for %s", nt->open_id, current (nt)->path);
	} else if (result == R_DETACHED)
		minibuf_write ("The thread is starting in an orb; you will be told when it has started");
	else
		minibuf_clear ();
	new_thread_free (nt);
	return ok;
}

void
amp_new_init (void)
{
	lisp_func_new ("amp-new-thread", F_amp_new_thread, true,
		       "Start an Amp thread, choosing its agent mode on a dial.\n"
		       "The detents of the dial, lowest on the left, are those of\n"
		       "`amp-mode-dial', each a mode for amp --mode. Click a detent or drag\n"
		       "along the dial, or turn it with the arrow keys (or 1 to 9); under it\n"
		       "are the project, where the thread runs, the size of the orb and the\n"
		       "first message, each clicked, or chosen with up and down and then left\n"
		       "and right (SPC picks the project from a list). RET starts the thread,\n"
		       "C-g cancels.\n"
		       "A thread run here opens Amp's TUI with --mode in a terminal, in a\n"
		       "directory of the project: the one this command is run in if `amp\n"
		       "projects status' matches it, else one its threads were started in,\n"
		       "else one asked for. A thread in an orb needs its first message: it is\n"
		       "started with amp -x MESSAGE -ox --project --orb-size --mode, and then\n"
		       "opened as `amp-tasks' opens threads. The orb's size is `amp-orb-size'\n"
		       "at first, and `•' marks the sizes the project has warm snapshots of.\n"
		       "The program run is `amp-program'.");
}
