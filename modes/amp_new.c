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
   Under the dial are the project (chosen from a type-to-filter fuzzy
   dropdown), where the thread runs (here, or in an orb on Amp's
   servers), the size of the orb, and a multi-line message box.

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
#include <limits.h>
#include <strings.h>
#include <sys/wait.h>

#define KIND 0x4e		/* Of the dial's regions (see TUI_KEY). */
#define KEY(part, i) TUI_KEY (KIND, (uintptr_t) (part) * 256 + (uintptr_t) (i))
#define MAX_OUTPUT (4u << 20)
#define LABEL_WIDTH 12		/* The names of the fields. */
#define FRAME_MS 16		/* Between frames while something moves. */
#define POLL_MS 80		/* While Amp is waited for, for the spinner. */
#define MAX_STEP_MS 40		/* Of a frame, so that nothing jumps after a pause. */

/* Synthetic keys pushed when the bottom-border hints are clicked. */
#define KEY_SUBMIT (KBD_META | KBD_RET)
#define KEY_SPEECH (KBD_META | KBD_CTRL | 'd')

/* How quickly things move, in ms (see amp_ease). */
#define TAU_FILL 70
#define TAU_LIFT 60
#define TAU_CHIP 60
#define TAU_INFO 90

enum Part {
	P_BACKDROP,
	P_PANEL,
	P_DETENT,
	P_PROJECT,
	P_PROJ_ITEM,
	P_PROJ_SCROLL,
	P_WHERE,
	P_SIZE,
	P_MESSAGE,
	P_MSG_SCROLL,
};
enum Focus { F_DIAL, F_PROJECT, F_WHERE, F_SIZE, F_MESSAGE, F_COUNT };
enum Result { R_CANCEL, R_LOCAL, R_OPEN, R_DETACHED };

typedef struct {
	char *path;		/* namespace/name, for --project; NULL for
				   no project. */
	char *about;		/* Its description, or NULL. */
	char *dir;		/* Where Amp runs for it here, or NULL. */
	int rank;		/* Priority tier: none, matched, recent, tasks, other. */
	int64_t recent;		/* Recency within its tier. */
} Project;

typedef struct {
	size_t index;		/* In `nt->projects'. */
	uint64_t bits;		/* Matched character positions in the name. */
	int score;
} ProjMatch;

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
	bool proj_picked;	/* Just chosen from the dropdown. */
	char *matched;		/* The project amp projects status matched. */
	char *matched_about;
	char *list_error;
	Job list, status, snaps;
	char *snaps_for;	/* The project `snaps' lists. */

	/* Inline fuzzy project picker dropdown. */
	bool proj_open;
	StrBuf proj_filter;
	size_t proj_fpos;
	ProjMatch *proj_matches;
	size_t proj_nmatch;
	size_t proj_sel;
	size_t proj_scroll;
	size_t proj_vis;
	int proj_fx;

	/* Multi-line message box. */
	StrBuf msg;
	size_t pos;		/* Of the cursor in `msg'. */
	size_t msg_top;		/* First wrapped visual row shown. */
	int msg_x, msg_y;	/* Top-left cell of the inner text area. */
	int msg_w, msg_h;	/* Inner dimensions of the message box. */
	int goal_col;		/* Preferred display column for Up/Down. */
	bool keep_goal;
	bool wheel_scrolled;

	enum Focus focus;
	char *notice;
	bool notice_error;
	Launch *launch;
	bool want_cancel;
	bool want_start;	/* Waiting for Amp to say what the projects are. */
	int cursor_y, cursor_x;
	bool cursor_on;
	int64_t last;		/* When the last frame was drawn. */

	char *run_dir;		/* For R_LOCAL. */
	char *open_id;		/* For R_OPEN. */
};

/* What lasts from one dial to the next: what Amp listed, and what was
   chosen. */
static char *known_projects;	/* The output of amp projects list. */
static Map *matched_dirs;	/* Matched project "path\nabout", by directory. */
static Map *warm_sizes;		/* Snapshot sizes + 1 << AMP_ORB_SIZES, by project. */
static Map *chosen_dirs;	/* Directories asked for, by project. */
static StrVec recent_projects;	/* Projects chosen in amp-new-thread, newest last. */
static char *last_mode, *last_project;
static int last_orb = -1, last_size = -1;

static void draw (void *data);
static void filter_projects (NewThread *nt);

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

static void
remember_recent_project (const char *path)
{
	if (path == NULL || *path == '\0')
		return;
	for (size_t i = 0; i < recent_projects.n; i++)
		if (strcasecmp (recent_projects.v[i], path) == 0) {
			free (recent_projects.v[i]);
			memmove (recent_projects.v + i, recent_projects.v + i + 1,
				 (recent_projects.n - i - 1) * sizeof *recent_projects.v);
			recent_projects.n--;
			break;
		}
	sv_push (&recent_projects, path);
}

static int64_t
recent_choice_rank (const char *path)
{
	if (path == NULL)
		return 0;
	for (size_t i = recent_projects.n; i-- > 0;)
		if (strcasecmp (recent_projects.v[i], path) == 0)
			return (int64_t) (i + 1);
	return 0;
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
	if (l->ok) {
		if (l->project != NULL)
			minibuf_write ("The thread %s has started in an orb for %s; amp-tasks lists it",
				       l->id, l->project);
		else
			minibuf_write ("The thread %s has started in an orb (no project); amp-tasks lists it", l->id);
	} else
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
	return p->path != NULL ? xstrdup (p->path) : xstrdup ("No Project");
}

/* What is shown beside a project in the dropdown list. */
static char *
project_dropdown_note (const Project *p)
{
	if (p->path == NULL)
		return xstrdup ("without an Amp project");
	char *dir = p->dir != NULL ? compact_path (p->dir) : NULL;
	char *note = p->about != NULL && *p->about != '\0' && dir != NULL
		? xasprintf ("%s  ·  %s", p->about, dir)
		: p->about != NULL && *p->about != '\0' ? xstrdup (p->about)
		: dir;
	if (note != dir)
		free (dir);
	return note;
}

static int
compare_projects (const void *a, const void *b)
{
	const Project *p = a, *q = b;
	if (p->rank != q->rank)
		return p->rank > q->rank ? -1 : 1;
	if (p->recent != q->recent)
		return p->recent > q->recent ? -1 : 1;
	if (p->path == NULL || q->path == NULL)
		return p->path == NULL ? -1 : 1;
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

static void
score_project (const NewThread *nt, Project *p)
{
	if (p->path == NULL) {
		p->rank = 4;
		p->recent = 0;
		return;
	}
	if (nt->matched != NULL && strcasecmp (nt->matched, p->path) == 0) {
		p->rank = 3;
		p->recent = 0;
		return;
	}
	int64_t r = recent_choice_rank (p->path);
	if (r > 0) {
		p->rank = 2;
		p->recent = r;
		return;
	}
	int64_t tr = amp_project_recent (p->path);
	if (tr > 0) {
		p->rank = 1;
		p->recent = tr;
		return;
	}
	p->rank = 0;
	p->recent = 0;
}

/* The projects to choose from, from what Amp listed and matched,
   ordered with the matched/default project and recently used projects
   first, then alphabetical. */
static void
build_projects (NewThread *nt)
{
	const Project *was = current (nt);
	char *keep = was != NULL && was->path != NULL ? xstrdup (was->path) : NULL;
	bool kept_dir = was != NULL && was->path == NULL;
	projects_clear (nt);

	Json *list = known_projects != NULL ? amp_parse_output (known_projects, strlen (known_projects), '[', ']') : NULL;
	size_t cap = (list != NULL && list->type == JSON_ARRAY ? list->n : 0) + recent_projects.n + 3;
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
		score_project (nt, p);
		have_matched |= nt->matched != NULL && strcasecmp (nt->matched, path) == 0;
	}
	json_free (list);
	if (nt->matched != NULL && !have_matched) {
		Project *p = &nt->projects[nt->nprojects++];
		p->path = xstrdup (nt->matched);
		p->about = xstrdup_or_null (nt->matched_about);
		p->dir = xstrdup (nt->dir);
		score_project (nt, p);
	}
	for (size_t r = 0; r < recent_projects.n; r++) {
		const char *rpath = recent_projects.v[r];
		bool seen = false;
		for (size_t i = 0; i < nt->nprojects; i++)
			if (nt->projects[i].path != NULL && strcasecmp (nt->projects[i].path, rpath) == 0) {
				seen = true;
				break;
			}
		if (!seen) {
			Project *p = &nt->projects[nt->nprojects++];
			p->path = xstrdup (rpath);
			p->about = NULL;
			p->dir = project_dir (nt, rpath);
			score_project (nt, p);
		}
	}
	/* Running without an Amp project is always a choice. */
	Project *np = &nt->projects[nt->nprojects++];
	np->path = NULL;
	np->about = NULL;
	np->dir = xstrdup (nt->dir);
	score_project (nt, np);
	if (nt->nprojects > 1)
		qsort (nt->projects, nt->nprojects, sizeof *nt->projects, compare_projects);

	const char *want = nt->touched ? keep : nt->matched != NULL ? nt->matched : last_project;
	nt->project = 0;
	for (size_t i = 0; i < nt->nprojects; i++) {
		const char *path = nt->projects[i].path;
		if (want != NULL ? path != NULL && strcasecmp (path, want) == 0 : kept_dir && path == NULL)
			nt->project = i;
	}
	free (keep);
	filter_projects (nt);
}

static int
compare_proj_matches (const void *a, const void *b)
{
	const ProjMatch *p = a, *q = b;
	if (p->score != q->score)
		return p->score > q->score ? -1 : 1;
	return p->index < q->index ? -1 : p->index > q->index ? 1 : 0;
}

static void
filter_projects (NewThread *nt)
{
	size_t prev_proj = nt->proj_sel < nt->proj_nmatch ? nt->proj_matches[nt->proj_sel].index : nt->project;
	free (nt->proj_matches);
	nt->proj_matches = xzalloc (MAX (nt->nprojects, (size_t) 1) * sizeof *nt->proj_matches);
	nt->proj_nmatch = 0;
	const char *q = nt->proj_filter.s != NULL ? nt->proj_filter.s : "";
	for (size_t i = 0; i < nt->nprojects; i++) {
		const Project *p = &nt->projects[i];
		char *name = project_name (p);
		char *note = project_dropdown_note (p);
		uint64_t bits = 0;
		int score = 0;
		if (amp_fuzzy_match (name, note, q, &bits, &score))
			nt->proj_matches[nt->proj_nmatch++] = (ProjMatch) { i, bits, score };
		free (name);
		free (note);
	}
	if (*q != '\0' && nt->proj_nmatch > 1)
		qsort (nt->proj_matches, nt->proj_nmatch, sizeof *nt->proj_matches, compare_proj_matches);
	nt->proj_sel = 0;
	if (*q == '\0') {
		for (size_t i = 0; i < nt->proj_nmatch; i++)
			if (nt->proj_matches[i].index == prev_proj) {
				nt->proj_sel = i;
				break;
			}
	}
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
			if (matched_dirs == NULL)
				matched_dirs = map_new ();
			free (map_get (matched_dirs, nt->dir));
			map_set (matched_dirs, nt->dir,
				 xasprintf ("%s\n%s", nt->matched, nt->matched_about != NULL ? nt->matched_about : ""));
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
	if (!orb && nt->focus == F_SIZE)
		nt->focus = F_WHERE;
	refresh_warm (nt);
}

static void
set_size (NewThread *nt, int size)
{
	nt->size = MAX (0, MIN (size, AMP_ORB_SIZES - 1));
}

static void
select_project (NewThread *nt, size_t idx)
{
	if (idx >= nt->nprojects)
		return;
	nt->project = idx;
	nt->touched = true;
	nt->proj_picked = true;
	if (nt->projects[idx].path != NULL)
		remember_recent_project (nt->projects[idx].path);
	refresh_warm (nt);
}

static void
cycle_project (NewThread *nt, long by)
{
	if (nt->nprojects == 0)
		return;
	long n = (long) nt->nprojects;
	select_project (nt, (size_t) ((((long) nt->project + by) % n + n) % n));
}

static void
open_project_dropdown (NewThread *nt, const char *initial)
{
	nt->focus = F_PROJECT;
	nt->proj_open = true;
	nt->proj_scroll = 0;
	sb_free (&nt->proj_filter);
	sb_init (&nt->proj_filter);
	if (initial != NULL && *initial != '\0')
		sb_add (&nt->proj_filter, initial);
	nt->proj_fpos = nt->proj_filter.len;
	filter_projects (nt);
	for (size_t i = 0; i < nt->proj_nmatch; i++)
		if (nt->proj_matches[i].index == nt->project) {
			nt->proj_sel = i;
			break;
		}
}

static void
close_project_dropdown (NewThread *nt, bool accept)
{
	if (!nt->proj_open)
		return;
	if (accept && nt->proj_sel < nt->proj_nmatch)
		select_project (nt, nt->proj_matches[nt->proj_sel].index);
	nt->proj_open = false;
	sb_free (&nt->proj_filter);
	sb_init (&nt->proj_filter);
	nt->proj_fpos = 0;
}

/* Whether field `f' can be chosen: Orb size only for an orb, while
   Message can always be focused (typing or dictating in it switches
   to Orb). */
static bool
usable (const NewThread *nt, enum Focus f)
{
	return nt->orb || f != F_SIZE;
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
			nt->proj_picked = false;
			return;
		}
	}
}

/*--------------------------------------------------------------------------
 * The message & project filter editing.
 *--------------------------------------------------------------------------*/

static void
splice_buf (StrBuf *buf, size_t *pos, size_t from, size_t to, const char *s, size_t n)
{
	StrBuf sb;
	sb_init (&sb);
	sb_addn (&sb, buf->s != NULL ? buf->s : "", from);
	sb_addn (&sb, s, n);
	if (buf->s != NULL)
		sb_add (&sb, buf->s + to);
	sb_free (buf);
	*buf = sb;
	*pos = from + n;
}

static void
splice (NewThread *nt, size_t from, size_t to, const char *s, size_t n)
{
	splice_buf (&nt->msg, &nt->pos, from, to, s, n);
	nt->wheel_scrolled = false;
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
	if (!nt->orb)
		set_orb (nt, true);
	nt->focus = F_MESSAGE;
	splice (nt, nt->pos, nt->pos, s, n);
}

/* Callback for speech-input (C-x C-d): insert transcribed text at the
   cursor in the Message box, adding spaces around words as needed. */
static void
speech_insert (const char *text, void *data)
{
	NewThread *nt = data;
	if (text == NULL || *text == '\0')
		return;
	if (!nt->orb)
		set_orb (nt, true);
	nt->focus = F_MESSAGE;
	const char *s = msg_text (nt);
	size_t len = strlen (text);
	const char *before = "", *after = "";
	unsigned char first = (unsigned char) text[0], last = (unsigned char) text[len - 1];
	if (nt->pos > 0 && first < 0x80 && isalnum (first)) {
		unsigned char c = (unsigned char) s[nt->pos - 1];
		if (c < 0x80 && (isalnum (c) || strchr (".,;:!?", c) != NULL))
			before = " ";
	}
	if (nt->pos < nt->msg.len && last < 0x80 && isgraph (last)) {
		unsigned char c = (unsigned char) s[nt->pos];
		if (c < 0x80 && isalnum (c))
			after = " ";
	}
	char *padded = xstrcat3 (before, text, after);
	splice (nt, nt->pos, nt->pos, padded, strlen (padded));
	free (padded);
}

static size_t
prev_word_pos (const char *s, size_t len, size_t pos)
{
	while (pos > 0) {
		size_t prev = utf8_prev_char (s, len, pos);
		size_t cl;
		if (iswordcodepoint (utf8_decode (s, len, prev, &cl)))
			break;
		pos = prev;
	}
	while (pos > 0) {
		size_t prev = utf8_prev_char (s, len, pos);
		size_t cl;
		if (!iswordcodepoint (utf8_decode (s, len, prev, &cl)))
			break;
		pos = prev;
	}
	return pos;
}

static size_t
next_word_pos (const char *s, size_t len, size_t pos)
{
	while (pos < len) {
		size_t cl;
		if (iswordcodepoint (utf8_decode (s, len, pos, &cl)))
			break;
		pos = utf8_next_char (s, len, pos);
	}
	while (pos < len) {
		size_t cl;
		if (!iswordcodepoint (utf8_decode (s, len, pos, &cl)))
			break;
		pos = utf8_next_char (s, len, pos);
	}
	return pos;
}

/* Edit the multi-line message with `key'; false if it is not an
   editing key (e.g. Up on the first visual line, which moves focus
   up to the previous field). */
static bool
edit_message (NewThread *nt, Keystroke key)
{
	size_t len = nt->msg.len;
	const char *s = msg_text (nt);
	int wrap_w = MAX (nt->msg_w, 20);
	AmpMsgLine *lines = NULL;
	size_t cline = 0;
	int ccol = 0;
	size_t nlines = amp_wrap_message (s, len, nt->pos, wrap_w, &lines, &cline, &ccol);
	if (!nt->keep_goal)
		nt->goal_col = ccol;
	nt->keep_goal = false;

	bool handled = true;
	switch (key) {
	case KBD_RET:
	case KBD_CTRL | 'j':
		type_text (nt, "\n", 1);
		break;
	case KBD_UP:
	case KBD_CTRL | 'p':
		if (cline == 0) {
			handled = false;
			break;
		}
		nt->pos = amp_line_offset (s, len, lines, nlines, cline - 1, nt->goal_col);
		nt->keep_goal = true;
		nt->wheel_scrolled = false;
		break;
	case KBD_DOWN:
	case KBD_CTRL | 'n':
		if (cline + 1 < nlines)
			nt->pos = amp_line_offset (s, len, lines, nlines, cline + 1, nt->goal_col);
		else
			nt->pos = len;
		nt->keep_goal = true;
		nt->wheel_scrolled = false;
		break;
	case KBD_CTRL | 'a':
	case KBD_HOME:
		if (nt->pos != lines[cline].start)
			nt->pos = lines[cline].start;
		else {
			while (nt->pos > 0 && s[nt->pos - 1] != '\n')
				nt->pos--;
		}
		nt->wheel_scrolled = false;
		break;
	case KBD_CTRL | 'e':
	case KBD_END: {
		size_t eol = amp_line_offset (s, len, lines, nlines, cline, INT_MAX);
		if (nt->pos != eol)
			nt->pos = eol;
		else {
			while (nt->pos < len && s[nt->pos] != '\n')
				nt->pos++;
		}
		nt->wheel_scrolled = false;
		break;
	}
	case KBD_META | '<':
		nt->pos = 0;
		nt->wheel_scrolled = false;
		break;
	case KBD_META | '>':
		nt->pos = len;
		nt->wheel_scrolled = false;
		break;
	case KBD_CTRL | 'b':
	case KBD_LEFT:
		nt->pos = utf8_prev_char (s, len, nt->pos);
		nt->wheel_scrolled = false;
		break;
	case KBD_CTRL | 'f':
	case KBD_RIGHT:
		nt->pos = utf8_next_char (s, len, nt->pos);
		nt->wheel_scrolled = false;
		break;
	case KBD_META | 'b':
	case KBD_CTRL | KBD_LEFT:
		nt->pos = prev_word_pos (s, len, nt->pos);
		nt->wheel_scrolled = false;
		break;
	case KBD_META | 'f':
	case KBD_CTRL | KBD_RIGHT:
		nt->pos = next_word_pos (s, len, nt->pos);
		nt->wheel_scrolled = false;
		break;
	case KBD_BS:
		if (nt->pos == 0)
			ding ();
		else
			splice (nt, utf8_prev_char (s, len, nt->pos), nt->pos, "", 0);
		break;
	case KBD_META | KBD_BS:
	case KBD_CTRL | 'w':
		if (nt->pos == 0)
			ding ();
		else
			splice (nt, prev_word_pos (s, len, nt->pos), nt->pos, "", 0);
		break;
	case KBD_CTRL | 'd':
	case KBD_DEL:
		if (nt->pos == len)
			ding ();
		else
			splice (nt, nt->pos, utf8_next_char (s, len, nt->pos), "", 0);
		break;
	case KBD_META | 'd':
		if (nt->pos == len)
			ding ();
		else
			splice (nt, nt->pos, next_word_pos (s, len, nt->pos), "", 0);
		break;
	case KBD_CTRL | 'k': {
		size_t to = nt->pos;
		if (to < len && s[to] == '\n')
			to++;
		else
			while (to < len && s[to] != '\n')
				to++;
		if (to > nt->pos) {
			kill_ring_set (s + nt->pos, to - nt->pos);
			splice (nt, nt->pos, to, "", 0);
		}
		break;
	}
	case KBD_CTRL | 'u': {
		size_t from = nt->pos;
		while (from > 0 && s[from - 1] != '\n')
			from--;
		splice (nt, from, nt->pos, "", 0);
		break;
	}
	default:
		handled = false;
		break;
	}
	free (lines);
	return handled;
}

static bool
handle_project_dropdown_key (NewThread *nt, Keystroke key, Utf8Pending *utf8)
{
	const char *s = nt->proj_filter.s != NULL ? nt->proj_filter.s : "";
	size_t len = nt->proj_filter.len;
	size_t step = MAX (nt->proj_vis, (size_t) 1);
	switch (key) {
	case KBD_ESCAPE:
	case KBD_CANCEL:
		close_project_dropdown (nt, false);
		return true;
	case KBD_RET:
		if (nt->proj_nmatch == 0)
			ding ();
		else
			close_project_dropdown (nt, true);
		return true;
	case KBD_TAB:
		close_project_dropdown (nt, nt->proj_nmatch > 0);
		move_focus (nt, 1, true);
		return true;
	case KBD_UP:
	case KBD_CTRL | 'p':
		if (nt->proj_sel > 0)
			nt->proj_sel--;
		else if (nt->proj_nmatch > 0)
			nt->proj_sel = nt->proj_nmatch - 1;
		return true;
	case KBD_DOWN:
	case KBD_CTRL | 'n':
		if (nt->proj_sel + 1 < nt->proj_nmatch)
			nt->proj_sel++;
		else
			nt->proj_sel = 0;
		return true;
	case KBD_PGUP:
	case KBD_META | 'v':
		nt->proj_sel = nt->proj_sel > step ? nt->proj_sel - step : 0;
		return true;
	case KBD_PGDN:
	case KBD_CTRL | 'v':
		if (nt->proj_nmatch > 0)
			nt->proj_sel = MIN (nt->proj_sel + step, nt->proj_nmatch - 1);
		return true;
	case KBD_CTRL | 'a':
	case KBD_HOME:
		nt->proj_fpos = 0;
		return true;
	case KBD_CTRL | 'e':
	case KBD_END:
		nt->proj_fpos = len;
		return true;
	case KBD_CTRL | 'b':
	case KBD_LEFT:
		nt->proj_fpos = utf8_prev_char (s, len, nt->proj_fpos);
		return true;
	case KBD_CTRL | 'f':
	case KBD_RIGHT:
		nt->proj_fpos = utf8_next_char (s, len, nt->proj_fpos);
		return true;
	case KBD_BS:
		if (nt->proj_fpos > 0) {
			splice_buf (&nt->proj_filter, &nt->proj_fpos, utf8_prev_char (s, len, nt->proj_fpos),
				    nt->proj_fpos, "", 0);
			filter_projects (nt);
		} else
			ding ();
		return true;
	case KBD_META | KBD_BS:
	case KBD_CTRL | 'w':
		if (nt->proj_fpos > 0) {
			splice_buf (&nt->proj_filter, &nt->proj_fpos, prev_word_pos (s, len, nt->proj_fpos),
				    nt->proj_fpos, "", 0);
			filter_projects (nt);
		} else
			ding ();
		return true;
	case KBD_CTRL | 'd':
	case KBD_DEL:
		if (nt->proj_fpos < len) {
			splice_buf (&nt->proj_filter, &nt->proj_fpos, nt->proj_fpos,
				    utf8_next_char (s, len, nt->proj_fpos), "", 0);
			filter_projects (nt);
		} else
			ding ();
		return true;
	case KBD_CTRL | 'k':
		splice_buf (&nt->proj_filter, &nt->proj_fpos, nt->proj_fpos, len, "", 0);
		filter_projects (nt);
		return true;
	case KBD_CTRL | 'u':
		splice_buf (&nt->proj_filter, &nt->proj_fpos, 0, nt->proj_fpos, "", 0);
		filter_projects (nt);
		return true;
	case KBD_CTRL | 'y':
		utf8->n = 0;
		kill_ring_take_clipboard ();
		if (kill_ring_text != NULL && kill_ring_text->len > 0) {
			size_t ins_len;
			char *ins = minibuf_sanitize_paste (kill_ring_text->text, kill_ring_text->len, &ins_len);
			if (ins_len > 0) {
				splice_buf (&nt->proj_filter, &nt->proj_fpos, nt->proj_fpos, nt->proj_fpos, ins, ins_len);
				filter_projects (nt);
			} else
				ding ();
			free (ins);
		} else
			ding ();
		return true;
	case KBD_BRACKETED_PASTE: {
		utf8->n = 0;
		char *text = term_take_pending_paste ();
		if (text != NULL && text[0] != '\0') {
			size_t ins_len;
			char *ins = minibuf_sanitize_paste (text, strlen (text), &ins_len);
			if (ins_len > 0) {
				splice_buf (&nt->proj_filter, &nt->proj_fpos, nt->proj_fpos, nt->proj_fpos, ins, ins_len);
				filter_projects (nt);
			}
			free (ins);
		}
		free (text);
		return true;
	}
	default:
		if (key <= 0xff && key >= 0x20 && key != 0x7f) {
			char ch[4];
			size_t n;
			if (utf8_pending_feed (utf8, (unsigned char) key, ch, &n)) {
				splice_buf (&nt->proj_filter, &nt->proj_fpos, nt->proj_fpos, nt->proj_fpos, ch, n);
				filter_projects (nt);
			}
			return true;
		}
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
		close_project_dropdown (nt, false);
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
	if (ev->kind == TUI_WHEEL) {
		if (!nt->proj_open)
			cycle_project (nt, ev->wheel);
	} else if (ev->kind == TUI_PRESS) {
		nt->focus = F_PROJECT;
		if (!nt->proj_open)
			open_project_dropdown (nt, NULL);
		else {
			/* Click on the arrow closes; click on the filter places the cursor. */
			if (ev->x >= ev->rect.w - 3)
				close_project_dropdown (nt, false);
			else {
				const char *s = nt->proj_filter.s != NULL ? nt->proj_filter.s : "";
				size_t len = nt->proj_filter.len, i = 0;
				int col = ev->rect.x + ev->x - nt->proj_fx;
				for (int w = 0; i < len;) {
					size_t next = utf8_next_char (s, len, i);
					w += tui_width (s + i, next - i);
					if (w > col)
						break;
					i = next;
				}
				nt->proj_fpos = i;
			}
		}
	}
	return true;
}

static bool
proj_item_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch != NULL || !nt->proj_open)
		return true;
	if (ev->kind == TUI_WHEEL) {
		long max_sc = nt->proj_nmatch > nt->proj_vis ? (long) (nt->proj_nmatch - nt->proj_vis) : 0;
		long sc = MAX (0, MIN ((long) nt->proj_scroll + ev->wheel, max_sc));
		nt->proj_scroll = (size_t) sc;
		if (nt->proj_sel < nt->proj_scroll)
			nt->proj_sel = nt->proj_scroll;
		else if (nt->proj_vis > 0 && nt->proj_sel >= nt->proj_scroll + nt->proj_vis)
			nt->proj_sel = nt->proj_scroll + nt->proj_vis - 1;
	} else if (ev->kind == TUI_PRESS) {
		size_t m = (size_t) ev->a;
		if (m < nt->proj_nmatch) {
			nt->proj_sel = m;
			close_project_dropdown (nt, true);
		}
	}
	return true;
}

static void
proj_scroll_to (double top, void *data, long a, long b)
{
	(void) a;
	(void) b;
	NewThread *nt = data;
	long max_sc = nt->proj_nmatch > nt->proj_vis ? (long) (nt->proj_nmatch - nt->proj_vis) : 0;
	long pos = (long) (top + 0.5);
	nt->proj_scroll = (size_t) MAX (0, MIN (pos, max_sc));
	if (nt->proj_sel < nt->proj_scroll)
		nt->proj_sel = nt->proj_scroll;
	else if (nt->proj_vis > 0 && nt->proj_sel >= nt->proj_scroll + nt->proj_vis)
		nt->proj_sel = nt->proj_scroll + nt->proj_vis - 1;
}

static bool
where_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (nt->launch == NULL && ev->kind == TUI_PRESS) {
		close_project_dropdown (nt, false);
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
		close_project_dropdown (nt, false);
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
	if (nt->launch != NULL)
		return true;
	if (ev->kind == TUI_WHEEL) {
		AmpMsgLine *lines = NULL;
		size_t nlines = amp_wrap_message (msg_text (nt), nt->msg.len, nt->pos, MAX (nt->msg_w, 1),
						  &lines, NULL, NULL);
		free (lines);
		long max_top = nlines > (size_t) nt->msg_h ? (long) nlines - nt->msg_h : 0;
		nt->msg_top = (size_t) MAX (0, MIN ((long) nt->msg_top + ev->wheel, max_top));
		nt->wheel_scrolled = true;
		return true;
	}
	if (ev->kind != TUI_PRESS)
		return true;
	close_project_dropdown (nt, false);
	set_orb (nt, true);
	nt->focus = F_MESSAGE;
	/* Place the cursor at the wrapped visual row and column clicked. */
	const char *s = msg_text (nt);
	AmpMsgLine *lines = NULL;
	size_t nlines = amp_wrap_message (s, nt->msg.len, nt->pos, MAX (nt->msg_w, 1), &lines, NULL, NULL);
	int rel_y = ev->rect.y + ev->y - nt->msg_y;
	int rel_x = MAX (ev->rect.x + ev->x - nt->msg_x, 0);
	size_t clicked_line = nt->msg_top + (size_t) MAX (0, MIN (rel_y, MAX (nt->msg_h - 1, 0)));
	nt->pos = amp_line_offset (s, nt->msg.len, lines, nlines, clicked_line, rel_x);
	nt->goal_col = rel_x;
	nt->wheel_scrolled = false;
	free (lines);
	return true;
}

static void
msg_scroll_to (double top, void *data, long a, long b)
{
	(void) a;
	(void) b;
	NewThread *nt = data;
	AmpMsgLine *lines = NULL;
	size_t nlines = amp_wrap_message (msg_text (nt), nt->msg.len, nt->pos, MAX (nt->msg_w, 1),
					  &lines, NULL, NULL);
	free (lines);
	long max_top = nlines > (size_t) nt->msg_h ? (long) nlines - nt->msg_h : 0;
	long pos = (long) (top + 0.5);
	nt->msg_top = (size_t) MAX (0, MIN (pos, max_top));
	nt->wheel_scrolled = true;
}

static bool
backdrop_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (ev->kind == TUI_PRESS) {
		if (nt->proj_open)
			close_project_dropdown (nt, false);
		else
			nt->want_cancel = true;
	}
	return true;
}

static bool
panel_event (const TuiEvent *ev, void *data)
{
	NewThread *nt = data;
	if (ev->kind == TUI_PRESS && nt->proj_open)
		close_project_dropdown (nt, false);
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
	int inset = r.w >= 72 ? 3 : 1;
	amp_dial_centres (&nt->dial, MAX (r.w - 2 * inset, 1), nt->xs);
	for (size_t k = 0; k < n; k++)
		nt->xs[k] += r.x + inset;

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

	if (nt->list.proc != NULL || nt->status.proc != NULL) {
		static const char *frames[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
		static const char *ascii[] = { "|", "/", "-", "\\" };
		int64_t t = monotonic_ms () / 80;
		tui_put (y, end - 1, 1, tui_unicode () ? frames[t % 10] : ascii[t % 4], FACE_AMP_DIAL, 0);
		end -= 2;
	}

	bool focused = nt->focus == F_PROJECT;
	bool hot = tui_hovered (KEY (P_PROJECT, 0));
	const char *bface = focused || nt->proj_open || hot ? FACE_AMP_DIAL : FACE_TUI_BORDER;

	if (nt->proj_open) {
		int box_w = MAX (end - x, 10);
		tui_put (y, x, 1, "[", bface, 0);
		int fx = x + 1 + tui_put (y, x + 1, box_w - 4, glyph (" ❯ ", " > "), FACE_AMP_DIAL, 0);
		nt->proj_fx = fx;
		int avail = MAX (x + box_w - 3 - fx, 1);
		const char *fs = nt->proj_filter.s != NULL ? nt->proj_filter.s : "";
		if (nt->proj_filter.len == 0) {
			tui_put (y, fx, avail, "type to filter projects…", FACE_TUI_MUTED, 0);
			nt->cursor_x = fx;
		} else {
			tui_put (y, fx, avail, fs, FACE_TUI_TITLE, 0);
			nt->cursor_x = fx + MIN (tui_width (fs, nt->proj_fpos), avail);
		}
		nt->cursor_y = y;
		tui_put (y, x + box_w - 3, 2, glyph (" ▴", " ^"), FACE_AMP_DIAL, 0);
		tui_put (y, x + box_w - 1, 1, "]", bface, 0);
		region (nt, (TuiRect) { x, y, box_w, 1 }, P_PROJECT, 0, project_event);
		return;
	}

	char *name = project_name (p);
	int max_nw = MAX (end - x - 8, 8);
	int nw = MIN (tui_width (name, strlen (name)), max_nw);
	tui_put (y, x, 2, "[ ", bface, 0);
	tui_put (y, x + 2, nw, name, FACE_TUI_TITLE, hot ? TUI_UNDERLINE : 0);
	int ax = x + 2 + nw;
	tui_put (y, ax, 3, glyph (" ▾ ", " v "), FACE_AMP_DIAL, 0);
	tui_put (y, ax + 3, 1, "]", bface, 0);
	region (nt, (TuiRect) { x, y, end - x, 1 }, P_PROJECT, 0, project_event);
	free (name);

	/* What it means here, or in an orb. */
	char *note = NULL;
	const char *face = FACE_TUI_MUTED;
	if (nt->orb && p->path == NULL)
		note = xstrdup ("orb without an Amp project");
	else if (nt->orb && p->about != NULL && *p->about != '\0')
		note = xstrdup (p->about);
	else if (p->path == NULL) {
		if (p->dir != NULL) {
			char *cdir = compact_path (p->dir);
			note = xasprintf ("this directory  ·  %s", cdir);
			free (cdir);
		} else
			note = xstrdup ("without an Amp project");
	} else if (p->about != NULL && *p->about != '\0' && p->dir != NULL) {
		char *cdir = compact_path (p->dir);
		note = xasprintf ("%s  ·  %s", p->about, cdir);
		free (cdir);
	} else if (p->dir != NULL)
		note = compact_path (p->dir);
	else if (p->about != NULL && *p->about != '\0')
		note = xstrdup (p->about);
	else
		note = xstrdup ("no local checkout known: RET asks for one");

	int nx = ax + 6;
	if (note != NULL && nx < end)
		tui_put (y, nx, end - nx, note, face, 0);
	free (note);
}

/* Paint a string with fuzzy-matched character positions highlighted in
   FACE_PICKER_MATCH. */
static int
paint_matched_text (int y, int x, int max_w, const char *s, uint64_t bits, const char *base_face)
{
	int col = 0;
	size_t len = strlen (s), ci = 0;
	for (size_t i = 0; i < len && col < max_w;) {
		size_t cl;
		uint32_t cp = utf8_decode (s, len, i, &cl);
		cl = cl > 0 ? cl : 1;
		int cw = MAX (utf8_char_display_width (cp), 0);
		if (col + cw > max_w)
			break;
		char buf[8];
		memcpy (buf, s + i, cl);
		buf[cl] = '\0';
		bool matched = ci < 64 && (bits & ((uint64_t) 1 << ci)) != 0;
		tui_put (y, x + col, cw, buf, matched ? FACE_PICKER_MATCH : base_face, matched ? TUI_BOLD : 0);
		col += cw;
		i += cl;
		ci++;
	}
	return col;
}

static void
paint_project_dropdown (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, w = r.w - LABEL_WIDTH;
	int avail_h = r.y + r.h - y;
	if (w < 16 || avail_h < 3)
		return;
	size_t max_rows = (size_t) MIN (MAX (avail_h - 2, 1), 9);
	size_t rows = nt->proj_nmatch > 0 ? MIN (nt->proj_nmatch, max_rows) : 1;
	int h = (int) rows + 2;
	nt->proj_vis = rows;

	if (nt->proj_nmatch > 0) {
		if (nt->proj_sel >= nt->proj_nmatch)
			nt->proj_sel = nt->proj_nmatch - 1;
		if (nt->proj_sel < nt->proj_scroll)
			nt->proj_scroll = nt->proj_sel;
		else if (nt->proj_sel >= nt->proj_scroll + rows)
			nt->proj_scroll = nt->proj_sel - rows + 1;
		size_t max_sc = nt->proj_nmatch > rows ? nt->proj_nmatch - rows : 0;
		if (nt->proj_scroll > max_sc)
			nt->proj_scroll = max_sc;
	} else
		nt->proj_scroll = 0;

	TuiRect box = { x, y, w, h };
	tui_clear (box, FACE_TUI_PANEL);

	bool u = tui_unicode ();
	const char *hz = u ? "─" : "-", *vt = u ? "│" : "|";
	const char *tl = u ? "╭" : "+", *tr = u ? "╮" : "+", *bl = u ? "╰" : "+", *br = u ? "╯" : "+";
	for (int i = 1; i < w - 1; i++) {
		tui_put (y, x + i, 1, hz, FACE_AMP_DIAL, 0);
		tui_put (y + h - 1, x + i, 1, hz, FACE_AMP_DIAL, 0);
	}
	for (int j = 1; j < h - 1; j++) {
		tui_put (y + j, x, 1, vt, FACE_AMP_DIAL, 0);
		tui_put (y + j, x + w - 1, 1, vt, FACE_AMP_DIAL, 0);
	}
	tui_put (y, x, 1, tl, FACE_AMP_DIAL, 0);
	tui_put (y, x + w - 1, 1, tr, FACE_AMP_DIAL, 0);
	tui_put (y + h - 1, x, 1, bl, FACE_AMP_DIAL, 0);
	tui_put (y + h - 1, x + w - 1, 1, br, FACE_AMP_DIAL, 0);

	/* Count badge on the bottom-right of the dropdown border. */
	if (nt->proj_nmatch > 0 && w >= 24) {
		char count[32];
		snprintf (count, sizeof count, " %zu/%zu ", nt->proj_sel + 1, nt->proj_nmatch);
		int cw = (int) strlen (count);
		tui_put (y + h - 1, x + w - 2 - cw, cw, count, FACE_TUI_MUTED, 0);
	}

	if (nt->proj_nmatch == 0) {
		const char *empty = nt->list.proc != NULL ? "  Loading projects from Amp…" : "  No matching projects";
		tui_put (y + 1, x + 1, w - 2, empty, FACE_TUI_MUTED, 0);
		region (nt, box, P_PROJ_ITEM, -1, proj_item_event);
		return;
	}

	for (size_t row = 0; row < rows; row++) {
		size_t m = nt->proj_scroll + row;
		if (m >= nt->proj_nmatch)
			break;
		const ProjMatch *pm = &nt->proj_matches[m];
		const Project *p = &nt->projects[pm->index];
		int ry = y + 1 + (int) row;
		int rx = x + 1, rw = w - 2;
		bool sel = m == nt->proj_sel;
		bool hot = tui_hovered (KEY (P_PROJ_ITEM, m));
		const char *row_face = sel ? FACE_PICKER_SELECTION : hot ? FACE_TUI_HOVER : FACE_TUI_PANEL;
		tui_clear ((TuiRect) { rx, ry, rw, 1 }, row_face);

		/* Current/matched badge or selection indicator. */
		bool is_cur = pm->index == nt->project;
		tui_put (ry, rx, 2, sel ? glyph ("▸ ", "> ") : is_cur ? glyph ("• ", "* ") : "  ",
			 sel || is_cur ? FACE_AMP_DIAL : FACE_TUI_MUTED, 0);

		char *name = project_name (p);
		char *note = project_dropdown_note (p);
		int name_max = MAX (rw - 4, 8);
		int nw = paint_matched_text (ry, rx + 2, name_max, name, pm->bits,
					     sel ? FACE_TUI_TITLE : NULL);
		int nx = rx + 2 + MAX (nw + 2, MIN (22, rw / 3));
		if (note != NULL && nx < rx + rw - 1)
			tui_put (ry, nx, rx + rw - 1 - nx, note, FACE_PICKER_ANNOTATION, 0);
		free (name);
		free (note);
		region (nt, (TuiRect) { rx, ry, rw, 1 }, P_PROJ_ITEM, (long) m, proj_item_event);
	}

	if (nt->proj_nmatch > rows) {
		TuiScroll sc = { (long) nt->proj_nmatch, (long) rows, (long) nt->proj_scroll };
		tui_paint_scrollbar (y + 1, x + w - 1, (int) rows, &sc, KEY (P_PROJ_SCROLL, 0),
				     proj_scroll_to, nt, 0, 0);
	}
}

static void
paint_where (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, end = r.x + r.w;
	int gap = end - x >= 24 ? 2 : 1;
	paint_field_name (nt, r, y, F_WHERE, "Run in");
	x += paint_chip (nt, y, x, end, "Local", 1 - nt->orb_t, false, false, P_WHERE, 0, where_event) + gap;
	paint_chip (nt, y, x, end, "Orb", nt->orb_t, false, false, P_WHERE, 1, where_event);
}

static void
paint_sizes (NewThread *nt, TuiRect r, int y)
{
	int x = r.x + LABEL_WIDTH, end = r.x + r.w;
	paint_field_name (nt, r, y, F_SIZE, "Orb size");
	/* Spaces between the chips, and the marks of warm snapshots, if
	   there is room. */
	int need = 0, marks = 0;
	for (int i = 0; i < AMP_ORB_SIZES; i++) {
		need += (int) strlen (amp_orb_sizes[i]) + 2;
		marks += nt->orb && (nt->warm & (1u << i)) ? 1 : 0;
	}
	int gap = x + need + marks + 2 * (AMP_ORB_SIZES - 1) <= end ? 2
		: x + need + marks + (AMP_ORB_SIZES - 1) <= end ? 1 : 0;
	bool show_warm = x + need + gap * (AMP_ORB_SIZES - 1) + marks <= end;
	for (int i = 0; i < AMP_ORB_SIZES; i++) {
		bool warm = show_warm && nt->orb && (nt->warm & (1u << i));
		x += paint_chip (nt, y, x, end, amp_orb_sizes[i], nt->chip[i] * nt->orb_t, !nt->orb, warm, P_SIZE, i,
				 size_event) + gap;
	}
}

static void
paint_message (NewThread *nt, TuiRect r, int y, int box_h)
{
	int box_x = r.x + LABEL_WIDTH, box_w = r.w - LABEL_WIDTH;
	box_h = MAX (box_h, 3);
	paint_field_name (nt, r, y + 1, F_MESSAGE, "Message");
	if (box_w < 8)
		return;

	bool focused = nt->focus == F_MESSAGE && !nt->proj_open;
	bool hot = tui_hovered (KEY (P_MESSAGE, 0));
	unsigned dim = !nt->orb && !focused && nt->msg.len == 0 ? TUI_DIM : 0;
	const char *bface = focused ? FACE_AMP_DIAL : hot ? FACE_TUI_TITLE : FACE_TUI_BORDER;

	bool u = tui_unicode ();
	const char *hz = u ? "─" : "-", *vt = u ? "│" : "|";
	const char *tl = u ? "╭" : "+", *tr = u ? "╮" : "+", *bl = u ? "╰" : "+", *br = u ? "╯" : "+";
	for (int i = 1; i < box_w - 1; i++) {
		tui_put (y, box_x + i, 1, hz, bface, dim);
		tui_put (y + box_h - 1, box_x + i, 1, hz, bface, dim);
	}
	for (int j = 1; j < box_h - 1; j++) {
		tui_put (y + j, box_x, 1, vt, bface, dim);
		tui_put (y + j, box_x + box_w - 1, 1, vt, bface, dim);
	}
	tui_put (y, box_x, 1, tl, bface, dim);
	tui_put (y, box_x + box_w - 1, 1, tr, bface, dim);
	tui_put (y + box_h - 1, box_x, 1, bl, bface, dim);
	tui_put (y + box_h - 1, box_x + box_w - 1, 1, br, bface, dim);

	int ix = box_x + 2, iy = y + 1;
	int iw = MAX (box_w - 4, 1), ih = MAX (box_h - 2, 1);
	nt->msg_x = ix;
	nt->msg_y = iy;
	nt->msg_w = iw;
	nt->msg_h = ih;
	region (nt, (TuiRect) { box_x, y, box_w, box_h }, P_MESSAGE, 0, message_event);

	const char *s = msg_text (nt);
	if (nt->msg.len == 0) {
		nt->msg_top = 0;
		nt->cursor_y = iy;
		nt->cursor_x = ix;
		const char *ph = nt->orb || focused
			? "What the agent is to do first (RET newline, C-c C-c start, C-x C-d voice)"
			: "Click or press TAB to type a message for an orb, or start in Amp's TUI";
		tui_put (iy, ix, iw, ph, FACE_TUI_MUTED, dim);
		return;
	}

	AmpMsgLine *lines = NULL;
	size_t cline = 0;
	int ccol = 0;
	size_t nlines = amp_wrap_message (s, nt->msg.len, nt->pos, iw, &lines, &cline, &ccol);

	if (!nt->wheel_scrolled) {
		if (cline < nt->msg_top)
			nt->msg_top = cline;
		else if (cline >= nt->msg_top + (size_t) ih)
			nt->msg_top = cline - (size_t) ih + 1;
	}
	size_t max_top = nlines > (size_t) ih ? nlines - (size_t) ih : 0;
	if (nt->msg_top > max_top)
		nt->msg_top = max_top;

	for (int row = 0; row < ih; row++) {
		size_t k = nt->msg_top + (size_t) row;
		if (k >= nlines)
			break;
		size_t start = lines[k].start, end = lines[k].end;
		char *line_str = xstrndup (s + start, end - start);
		for (char *p = line_str; *p != '\0'; p++)
			if (*p == '\t')
				*p = ' ';
		tui_put (iy + row, ix, iw, line_str, NULL, 0);
		free (line_str);
	}

	if (nlines > (size_t) ih) {
		TuiScroll sc = { (long) nlines, (long) ih, (long) nt->msg_top };
		tui_paint_scrollbar (iy, box_x + box_w - 1, ih, &sc, KEY (P_MSG_SCROLL, 0),
				     msg_scroll_to, nt, 0, 0);
	}

	if (cline >= nt->msg_top && cline < nt->msg_top + (size_t) ih) {
		nt->cursor_y = iy + (int) (cline - nt->msg_top);
		nt->cursor_x = ix + MIN (ccol, MAX (iw - 1, 0));
	} else {
		nt->cursor_y = iy;
		nt->cursor_x = ix;
	}
	free (lines);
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
	const char *msg = has_message (nt) ? "'…'" : "MESSAGE";
	if (p != NULL && p->path != NULL)
		return xasprintf ("amp -x %s -ox --project %s --orb-size a1.%s --mode %s", msg, p->path,
				  amp_orb_sizes[nt->size], d->mode);
	return xasprintf ("amp -x %s -ox --orb-size a1.%s --mode %s", msg, amp_orb_sizes[nt->size], d->mode);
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
			char *s = nt->launch->project != NULL
				? xasprintf ("Starting it in an orb for %s; C-g lets it go on alone", nt->launch->project)
				: xstrdup ("Starting it in an orb (no project); C-g lets it go on alone");
			tui_put (y, x, end - x, s, FACE_TUI_MUTED, 0);
			free (s);
		} else if (nt->want_start) {
			x += tui_put (y, x, end - x, tui_unicode () ? frames[t % 10] : ascii[t % 4], FACE_AMP_DIAL, 0) + 1;
			tui_put (y, x, end - x, "Starting once Amp has said which project this is...", FACE_TUI_MUTED, 0);
		} else if (nt->orb && nt->warm != 0) {
			x += tui_put (y, x, end - x, glyph ("•", "*"), FACE_SUCCESS, 0) + 1;
			tui_put (y, x, end - x, "a warm snapshot: an orb of this size starts sooner", FACE_TUI_MUTED, 0);
		} else if (nt->list_error != NULL && nt->nprojects <= (size_t) (1 + (nt->matched != NULL))) {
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
	bool spacious = r.h >= 24;
	bool extra_spacious = r.h >= 28;
	int bot = r.y + r.h;
	int cy = r.y;

	nt->cursor_on = false;

	if (cy + 3 <= bot)
		paint_dial (nt, r, cy + 1);
	if (nt->focus == F_DIAL && nt->launch == NULL && !nt->proj_open && cy + 2 < bot)
		tui_put (cy + 2, r.x - 2, 1, glyph ("▌", ">"), FACE_AMP_DIAL, 0);
	cy += 5;

	if (cy < bot) {
		tui_put (cy, r.x, LABEL_WIDTH, "Agent", FACE_TUI_MUTED, 0);
		tui_put_blend (cy, r.x + LABEL_WIDTH, r.w - LABEL_WIDTH, d->label, FACE_TUI_MUTED, FACE_TUI_TITLE,
			       nt->info, TUI_BOLD);
	}
	cy++;
	if (cy < bot) {
		tui_put (cy, r.x, LABEL_WIDTH, "Mode", FACE_TUI_MUTED, 0);
		char *mode = xasprintf ("--mode %s", d->mode);
		tui_put (cy, r.x + LABEL_WIDTH, r.w - LABEL_WIDTH, mode, NULL, 0);
		free (mode);
	}
	cy++;
	if (cy < bot) {
		char *about = amp_detent_about (d);
		tui_put (cy, r.x + LABEL_WIDTH, r.w - LABEL_WIDTH, about, FACE_TUI_MUTED, 0);
		free (about);
	}
	cy++;

	if (spacious)
		cy++;
	if (cy < bot)
		for (int x = r.x; x < r.x + r.w; x++)
			tui_put (cy, x, 1, glyph ("─", "-"), FACE_TUI_BORDER, 0);
	cy++;
	if (spacious)
		cy++;

	int y_proj = cy;
	if (y_proj < bot)
		paint_project (nt, r, y_proj);
	cy += extra_spacious ? 2 : 1;

	if (cy < bot)
		paint_where (nt, r, cy);
	cy += extra_spacious ? 2 : 1;

	if (cy < bot)
		paint_sizes (nt, r, cy);
	cy += spacious ? 2 : 1;

	/* Reserve footer rows for the command preview and status line. */
	int footer_rows = spacious ? 4 : 3;
	int msg_h = MAX (bot - footer_rows - cy, 4);
	if (cy + msg_h > bot)
		msg_h = MAX (bot - cy, 1);
	if (cy < bot && msg_h >= 3) {
		paint_message (nt, r, cy, msg_h);
		if (nt->focus == F_MESSAGE && !nt->proj_open && nt->launch == NULL)
			nt->cursor_on = true;
	}
	cy += msg_h;
	if (spacious && cy + 3 <= bot)
		cy++;

	if (cy < bot) {
		/* On a second line if it is too long, broken at a space. */
		char *cmd = command_line (nt);
		int x = r.x + tui_put (cy, r.x, r.w, "$ ", FACE_TUI_BORDER, 0), avail = r.x + r.w - x;
		size_t len = strlen (cmd), cut = len;
		if (tui_width (cmd, len) > avail && cy + 2 < bot) {
			for (size_t i = 0; i < len && tui_width (cmd, i) <= avail; i++)
				if (cmd[i] == ' ')
					cut = i;
		}
		tui_put (cy, x, cut < len ? tui_width (cmd, cut) : avail, cmd, FACE_TUI_MUTED, 0);
		if (cut < len && cy + 1 < bot)
			tui_put (cy + 1, x + 2, avail - 2, cmd + cut + 1, FACE_TUI_MUTED, 0);
		free (cmd);
	}
	if (bot - 1 >= cy)
		paint_status (nt, r, bot - 1);

	/* Draw the project dropdown last so it floats above the controls below. */
	if (nt->proj_open && y_proj + 1 < bot) {
		paint_project_dropdown (nt, r, y_proj + 1);
		if (nt->launch == NULL)
			nt->cursor_on = true;
	}
}

static void
draw (void *data)
{
	NewThread *nt = data;
	int width = (int) term_width (), height = (int) term_height ();
	int dim_h = MAX (height - 1, 0);
	tui_dim ((TuiRect) { 0, 0, width, dim_h });
	region (nt, (TuiRect) { 0, 0, width, dim_h }, P_BACKDROP, 0, backdrop_event);

	int pw = width >= 100 ? MIN (MAX (width * 4 / 5, 86), 112)
		: width >= 80 ? width - 4
		: MAX (width - 2, MIN (width, 40));
	int ph = height >= 26 ? MIN (height - 4, 34) : MIN (height, 22);
	int pad_x = pw >= 84 ? 3 : 2;

	TuiHint hints[6];
	size_t nhints = 0;
	const char *cancel_label = nt->launch != NULL ? "leave" : "cancel";
	if (nt->proj_open) {
		hints[nhints++] = (TuiHint) { glyph ("↑↓", "up/down"), "select", KBD_DOWN };
		hints[nhints++] = (TuiHint) { "RET", "choose", KBD_RET };
		hints[nhints++] = (TuiHint) { "ESC", "close", KBD_ESCAPE };
	} else if (nt->focus == F_MESSAGE) {
		hints[nhints++] = (TuiHint) { "RET", "newline", KBD_RET };
		hints[nhints++] = (TuiHint) { "C-c C-c", "start", KEY_SUBMIT };
		hints[nhints++] = (TuiHint) { "C-x C-d", "voice", KEY_SPEECH };
		hints[nhints++] = (TuiHint) { "TAB", "field", KBD_TAB };
		hints[nhints++] = (TuiHint) { "C-g", cancel_label, KBD_CANCEL };
	} else if (nt->focus == F_PROJECT) {
		hints[nhints++] = (TuiHint) { "SPC", "projects", ' ' };
		hints[nhints++] = (TuiHint) { glyph ("↑↓", "up/down"), "field", KBD_DOWN };
		hints[nhints++] = (TuiHint) { "C-c C-c", "start", KEY_SUBMIT };
		hints[nhints++] = (TuiHint) { "C-x C-d", "voice", KEY_SPEECH };
		hints[nhints++] = (TuiHint) { "C-g", cancel_label, KBD_CANCEL };
	} else {
		hints[nhints++] = (TuiHint) { glyph ("←→", "<->"), nt->focus == F_DIAL ? "turn" : "choose", KBD_RIGHT };
		hints[nhints++] = (TuiHint) { glyph ("↑↓", "up/down"), "field", KBD_DOWN };
		hints[nhints++] = (TuiHint) { "RET", "start", KBD_RET };
		hints[nhints++] = (TuiHint) { "C-c C-c", "start", KEY_SUBMIT };
		hints[nhints++] = (TuiHint) { "C-x C-d", "voice", KEY_SPEECH };
		hints[nhints++] = (TuiHint) { "C-g", cancel_label, KBD_CANCEL };
	}

	char *badge = nt->orb ? xasprintf ("%s%s", glyph ("Orb · ", "Orb, "), amp_orb_sizes[nt->size]) : xstrdup ("Local");
	TuiPanel panel = { TUI_BORDER_ROUNDED, FACE_TUI_PANEL, NULL, "New Amp thread", badge, hints, nhints, pad_x, 0 };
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
		if (p->dir == NULL && p->path != NULL) {
			if (chosen_dirs == NULL)
				chosen_dirs = map_new ();
			free (map_get (chosen_dirs, p->path));
			map_set (chosen_dirs, p->path, xstrdup (dir));
		}
		nt->run_dir = dir;
		*result = R_LOCAL;
		return true;
	}
	if (!has_message (nt)) {
		nt->focus = F_MESSAGE;
		set_notice (nt, true, "A thread in an orb starts on its first message: type it, then press C-c C-c");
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
	/* Without --project, the Amp CLI checks Git remotes in its working
	   directory; hide Git when No Project is chosen. */
	const char *no_git_env[] = { "GIT_DIR=/dev/null", NULL };
	l->proc = process_start (argv, NULL, p->dir != NULL ? p->dir : nt->dir, false, 0, 0,
				 p->path == NULL ? no_git_env : NULL, launch_output, launch_exit, l);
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
	l->project = xstrdup_or_null (p->path);
	StrBuf title;
	sb_init (&title);
	for (const char *s = msg_text (nt); *s != '\0' && *s != '\n'; s++)
		sb_addc (&title, *s);
	l->title = sb_take (&title);
	nt->launch = l;
	set_notice (nt, false, NULL);
	return false;
}

static bool
submit_thread (NewThread *nt, enum Result *result)
{
	close_project_dropdown (nt, true);
	if (nt->list.proc != NULL || nt->status.proc != NULL) {
		nt->want_start = true;
		return false;
	}
	return start (nt, result);
}

static void
trigger_speech (NewThread *nt)
{
	if (!speech_active ()) {
		close_project_dropdown (nt, false);
		set_orb (nt, true);
		nt->focus = F_MESSAGE;
	}
	funcall ("speech-input");
	nt->last = monotonic_ms ();
}

static bool
is_speech_key (Keystroke k1, Keystroke k2, size_t n)
{
	Keystroke v[2] = { k1, k2 };
	KeyVec kv = { v, n, n };
	LispFunc *f = get_function_by_keys (&kv);
	return f != NULL && f == lisp_func_find ("speech-input");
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
	speech_set_target (speech_insert, nt);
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

		bool waiting = nt->launch != NULL || nt->list.proc != NULL || nt->status.proc != NULL || speech_active ();
		Keystroke key = getkeystroke (moving ? FRAME_MS : waiting ? POLL_MS : GETKEY_DEFAULT);
		take_jobs (nt);
		if (nt->want_start && nt->list.proc == NULL && nt->status.proc == NULL) {
			nt->want_start = false;
			if (start (nt, &result))
				goto done;
		}
		if (key == KBD_NOKEY)
			continue;

		if (KBD_IS_MOUSE (key)) {
			tui_dispatch_mouse (key);
			const char *mcmd = take_mouse_command ();
			if (mcmd != NULL) {
				if (str_eq (mcmd, "speech-input"))
					trigger_speech (nt);
				else
					funcall (mcmd);
			}
			continue;
		}

		if (key == KBD_CANCEL) {
			if (speech_cancel ())
				continue;
			if (nt->proj_open) {
				close_project_dropdown (nt, false);
				continue;
			}
			nt->want_cancel = true;
		} else if (key == KBD_ESCAPE) {
			if (nt->proj_open) {
				close_project_dropdown (nt, false);
				continue;
			}
			nt->want_cancel = true;
		} else if (nt->launch != NULL) {
			ding ();
		} else if (key == KEY_SPEECH || is_speech_key (key, 0, 1)) {
			speech_after_command ();
			trigger_speech (nt);
			continue;
		} else if (key == (KBD_CTRL | 'x')) {
			speech_after_command ();
			minibuf_write ("C-x-");
			Keystroke k2 = getkey (GETKEY_DEFAULT);
			minibuf_clear ();
			nt->last = monotonic_ms ();
			if (k2 == (KBD_CTRL | 'd') || is_speech_key (key, k2, 2))
				trigger_speech (nt);
			else if (k2 == (KBD_CTRL | 's')) {
				if (submit_thread (nt, &result))
					goto done;
			} else if (k2 == KBD_CANCEL)
				speech_cancel ();
			else
				ding ();
			continue;
		} else if (key == (KBD_CTRL | 'c')) {
			speech_after_command ();
			minibuf_write ("C-c-");
			Keystroke k2 = getkey (GETKEY_DEFAULT);
			minibuf_clear ();
			nt->last = monotonic_ms ();
			if (k2 == (KBD_CTRL | 'c')) {
				if (submit_thread (nt, &result))
					goto done;
			} else if (k2 == KBD_CANCEL)
				speech_cancel ();
			else
				ding ();
			continue;
		} else if (key == KEY_SUBMIT) {
			speech_after_command ();
			if (submit_thread (nt, &result))
				goto done;
		} else if (nt->proj_open) {
			speech_after_command ();
			if (!handle_project_dropdown_key (nt, key, &utf8))
				ding ();
		} else {
			speech_after_command ();
			nt->want_start = false;
			if (key != KBD_RET)
				set_notice (nt, false, NULL);
			bool on_message = nt->focus == F_MESSAGE;
			if (on_message && edit_message (nt, key))
				continue;
			switch (key) {
			case KBD_RET:
				if (nt->focus == F_PROJECT && !nt->proj_picked) {
					open_project_dropdown (nt, NULL);
					break;
				}
				if (submit_thread (nt, &result))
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
				kill_ring_take_clipboard ();
				if (kill_ring_text != NULL && kill_ring_text->len > 0)
					type_text (nt, kill_ring_text->text, kill_ring_text->len);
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
						open_project_dropdown (nt, NULL);
					else if (nt->focus == F_WHERE)
						set_orb (nt, !nt->orb);
					else if (nt->focus == F_SIZE)
						set_size (nt, (nt->size + 1) % AMP_ORB_SIZES);
					else
						choose (nt, (nt->sel + 1) % nt->dial.n);
				} else if (!on_message && nt->focus != F_PROJECT && key >= '1' && key <= '9' &&
					   (size_t) (key - '1') < nt->dial.n)
					choose (nt, (size_t) (key - '1'));
				else if (key <= 0xff && key >= 0x20 && key != 0x7f) {
					char ch[5];
					size_t n;
					if (utf8_pending_feed (&utf8, (unsigned char) key, ch, &n)) {
						ch[n] = '\0';
						if (nt->focus == F_PROJECT)
							open_project_dropdown (nt, ch);
						else
							type_text (nt, ch, n);
					}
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
	}
done:
	speech_set_target (NULL, NULL);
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
	free (nt->proj_matches);
	sb_free (&nt->proj_filter);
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
		if (p->path != NULL)
			remember_recent_project (p->path);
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
	sb_init (&nt->proj_filter);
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

	const char *cached = matched_dirs != NULL ? map_get (matched_dirs, nt->dir) : NULL;
	if (cached != NULL) {
		const char *nl = strchr (cached, '\n');
		nt->matched = nl != NULL ? xstrndup (cached, (size_t) (nl - cached)) : xstrdup (cached);
		nt->matched_about = nl != NULL && nl[1] != '\0' ? xstrdup (nl + 1) : NULL;
	}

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
		if (ok) {
			const Project *p = current (nt);
			if (p != NULL && p->path != NULL)
				minibuf_write ("Started %s in an orb for %s", nt->open_id, p->path);
			else
				minibuf_write ("Started %s in an orb (no project)", nt->open_id);
		}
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
		       "first message, each clicked, or chosen with TAB or up and down.\n"
		       "Click the project or press SPC, RET, or type to filter and choose a\n"
		       "project from a fuzzy dropdown list. In the multi-line message box,\n"
		       "RET inserts a newline, C-x C-d (`speech-input') dictates into the\n"
		       "message at the cursor, and C-c C-c (or M-RET) starts the thread.\n"
		       "On other fields, RET also starts the thread; C-g cancels.\n"
		       "A thread run here opens Amp's TUI with --mode in a terminal, in a\n"
		       "directory of the project: the one this command is run in if `amp\n"
		       "projects status' matches it, else one its threads were started in,\n"
		       "else one asked for. A thread in an orb needs its first message: it is\n"
		       "started with amp -x MESSAGE -ox [--project PROJECT] --orb-size --mode,\n"
		       "and then opened as `amp-tasks' opens threads. The orb's size is\n"
		       "`amp-orb-size' at first, and `•' marks the sizes the project has warm\n"
		       "snapshots of. The program run is `amp-program'.");
}
