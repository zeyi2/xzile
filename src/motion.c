/* The motion clock: frames for what moves, and nothing when nothing does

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

/* XZile draws a frame when something happens, and otherwise waits for
   a key without a timeout. What animates asks, as it is drawn, for the
   next frame (motion_want); the frontend's wait for a key is cut short
   then, and the frame hook redraws the screen. A frame that asks for
   nothing more is the last, so an idle editor costs nothing.

   Two kinds of motion: transitions, which run at about 60 frames a
   second for a few hundred milliseconds after an event, and breathing,
   slow pulses of a few accents at about 14 frames a second, which stop
   once no key has been pressed for half a minute. */

#include "xzile.h"
#include "tui.h"

#define FRAME_MS 16
#define BREATH_FRAME_MS 70
#define AWAKE_MS 30000
/* The longest step an animation takes in one frame, so that nothing
   jumps after a pause. */
#define MAX_STEP_MS 40

static int64_t want_at = -1;
static int64_t last_activity;
static void (*frame_hook) (void);

bool
motion_on (void)
{
	return get_variable_bool ("xzile-motion");
}

int64_t
motion_now (void)
{
	return monotonic_ms ();
}

void
motion_want (int ms)
{
	if (!motion_on ())
		return;
	int64_t at = monotonic_ms () + MAX (ms, 0);
	if (want_at < 0 || at < want_at)
		want_at = at;
}

void
motion_poke (void)
{
	last_activity = monotonic_ms ();
}

bool
motion_awake (void)
{
	return motion_on () && monotonic_ms () - last_activity < AWAKE_MS;
}

int
motion_wait_ms (void)
{
	if (want_at < 0)
		return -1;
	int64_t left = want_at - monotonic_ms ();
	return left > 0 ? (int) left : 0;
}

void
motion_set_frame_hook (void (*hook) (void))
{
	frame_hook = hook;
}

void
motion_tick (void)
{
	want_at = -1;
	if (frame_hook != NULL && motion_on ())
		frame_hook ();
}

double
motion_progress (int64_t start, int duration_ms)
{
	if (!motion_on () || duration_ms <= 0)
		return 1;
	int64_t elapsed = monotonic_ms () - start;
	if (elapsed >= duration_ms)
		return 1;
	motion_want (FRAME_MS);
	return elapsed <= 0 ? 0 : (double) elapsed / duration_ms;
}

#define BELL_MS 360

static int64_t bell_at = -1;

void
motion_bell (void)
{
	bell_at = monotonic_ms ();
	motion_poke ();
}

double
motion_bell_level (void)
{
	if (bell_at < 0)
		return 0;
	double p = motion_progress (bell_at, BELL_MS);
	if (p >= 1) {
		bell_at = -1;
		return 0;
	}
	return 1 - tui_ease_out (p);
}

double
tui_ease_out (double t)
{
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	double u = 1 - t;
	return 1 - u * u * u;
}

double
tui_ease_in_out (double t)
{
	t = t < 0 ? 0 : t > 1 ? 1 : t;
	return t < 0.5 ? 4 * t * t * t : 1 - (-2 * t + 2) * (-2 * t + 2) * (-2 * t + 2) / 2;
}

/* A smooth pulse between 0 and 1 over `period_ms', with no maths
   library: a triangle wave, smoothed. Asleep, it rests at `rest'. */
static double
pulse (int64_t now, int period_ms)
{
	double p = (double) (now % period_ms) / period_ms;
	double tri = p < 0.5 ? 2 * p : 2 - 2 * p;
	return tri * tri * (3 - 2 * tri);
}

double
motion_breath (int period_ms, double rest)
{
	if (!motion_awake () || period_ms <= 0)
		return rest;
	motion_want (BREATH_FRAME_MS);
	return pulse (monotonic_ms (), period_ms);
}

double
motion_cycle (int period_ms)
{
	if (!motion_on () || period_ms <= 0)
		return 0;
	motion_want (BREATH_FRAME_MS);
	return (double) (monotonic_ms () % period_ms) / period_ms;
}

double
tui_anim_to (TuiAnim *a, double target, double tau_ms)
{
	int64_t now = monotonic_ms ();
	if (!a->started || !motion_on ()) {
		a->v = target;
		a->at = now;
		a->started = true;
		return a->v;
	}
	double dt = (double) MIN (now - a->at, (int64_t) MAX_STEP_MS);
	a->at = now;
	double k = dt / (tau_ms + dt);
	a->v += (target - a->v) * k;
	double gap = target - a->v;
	if (gap < 0.004 && gap > -0.004)
		a->v = target;
	else
		motion_want (FRAME_MS);
	return a->v;
}

void
tui_anim_set (TuiAnim *a, double v)
{
	a->v = v;
	a->at = monotonic_ms ();
	a->started = true;
}
