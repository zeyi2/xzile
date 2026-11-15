/* Amp mode: the detents of the mode dial, orb sizes, and orb commands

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

#include "amp.h"

#include <ctype.h>
#include <strings.h>

const char *const amp_orb_sizes[AMP_ORB_SIZES] = { "tiny", "small", "medium", "large", "xxlarge", "3xlarge" };

/* A copy of the `n' bytes of `s' without the spaces around them. */
static char *
trimmed (const char *s, size_t n)
{
	while (n > 0 && isspace ((unsigned char) *s)) {
		s++;
		n--;
	}
	while (n > 0 && isspace ((unsigned char) s[n - 1]))
		n--;
	return xstrndup (s, n);
}

void
amp_dial_free (AmpDial *dial)
{
	for (size_t i = 0; i < dial->n; i++) {
		free (dial->v[i].label);
		free (dial->v[i].mode);
		free (dial->v[i].about);
	}
	free (dial->v);
	dial->v = NULL;
	dial->n = 0;
}

bool
amp_dial_parse (const char *spec, AmpDial *dial, char **error)
{
	dial->v = NULL;
	dial->n = 0;
	*error = NULL;
	if (spec == NULL)
		spec = "";
	size_t cap = 0;
	for (const char *s = spec; *s != '\0';) {
		size_t n = strcspn (s, ";\n");
		char *entry = trimmed (s, n);
		s += n + (s[n] != '\0');
		if (*entry == '\0') {
			free (entry);
			continue;
		}
		char *eq = strchr (entry, '=');
		char *eq2 = eq != NULL ? strchr (eq + 1, '=') : NULL;
		char *label = trimmed (entry, eq != NULL ? (size_t) (eq - entry) : strlen (entry));
		char *mode = eq == NULL ? xstrdup (label)
			: trimmed (eq + 1, eq2 != NULL ? (size_t) (eq2 - eq - 1) : strlen (eq + 1));
		char *about = eq2 != NULL ? trimmed (eq2 + 1, strlen (eq2 + 1)) : NULL;
		if (*mode == '\0' || *mode == '-') {
			*error = *mode == '\0' ? xasprintf ("detent %zu, \"%s\", has no mode", dial->n + 1, entry)
				: xasprintf ("the mode of detent %zu, \"%s\", starts with -", dial->n + 1, entry);
			free (entry);
			free (label);
			free (mode);
			free (about);
			amp_dial_free (dial);
			return false;
		}
		free (entry);
		if (*label == '\0') {
			free (label);
			label = xstrdup (mode);
		}
		if (about != NULL && *about == '\0') {
			free (about);
			about = NULL;
		}
		if (dial->n == cap) {
			cap = cap * 2 + 4;
			dial->v = xrealloc (dial->v, cap * sizeof *dial->v);
		}
		dial->v[dial->n++] = (AmpDetent) { label, mode, about };
	}
	if (dial->n == 0) {
		*error = xstrdup ("it has no detents");
		return false;
	}
	return true;
}

char *
amp_detent_about (const AmpDetent *d)
{
	if (d->about != NULL)
		return xstrdup (d->about);
	const char *slash = strchr (d->mode, '/');
	if (slash != NULL && slash != d->mode && slash[1] != '\0')
		return xasprintf ("The model %s, from %.*s", slash + 1, (int) (slash - d->mode), d->mode);
	return xstrdup ("An agent mode: its model, system prompt and tools");
}

static int
width_of (const char *s)
{
	int w = 0;
	size_t len = strlen (s);
	for (size_t i = 0; i < len;) {
		size_t n;
		int cw = utf8_char_display_width (utf8_decode (s, len, i, &n));
		w += cw > 0 ? cw : 0;
		i += n > 0 ? n : 1;
	}
	return w;
}

void
amp_dial_centres (const AmpDial *dial, int width, int *xs)
{
	if (dial->n == 0)
		return;
	if (dial->n == 1) {
		xs[0] = width / 2;
		return;
	}
	/* A label `w' wide centred at `c' starts at c - (w - 1) / 2. */
	int first = width_of (dial->v[0].label), last = width_of (dial->v[dial->n - 1].label);
	int lo = MAX (first - 1, 0) / 2, hi = width - 1 - last / 2;
	if (hi < lo)
		hi = lo;
	for (size_t k = 0; k < dial->n; k++)
		xs[k] = lo + (int) (((long) (hi - lo) * (long) k * 2 + (long) (dial->n - 1)) / (2 * (long) (dial->n - 1)));
}

size_t
amp_dial_nearest (const int *xs, size_t n, int x)
{
	size_t best = 0;
	for (size_t k = 1; k < n; k++)
		if (abs (xs[k] - x) < abs (xs[best] - x))
			best = k;
	return best;
}

bool
amp_ease (double *v, double target, double dt, double tau)
{
	if (dt < 0)
		dt = 0;
	/* Near 1 - exp (-dt / tau), without the maths library. */
	double k = tau > 0 ? dt / (tau + dt) : 1;
	*v += (target - *v) * k;
	if (target - *v < 0.004 && *v - target < 0.004)
		*v = target;
	return *v != target;
}

int
amp_orb_size (const char *name)
{
	if (name == NULL)
		return -1;
	if (strncasecmp (name, "a1.", 3) == 0)
		name += 3;
	for (int i = 0; i < AMP_ORB_SIZES; i++)
		if (strcasecmp (name, amp_orb_sizes[i]) == 0)
			return i;
	return -1;
}

char *
amp_thread_in_output (const char *s, size_t len)
{
	static const char marker[] = "/threads/T-";
	size_t mlen = sizeof marker - 1;
	char *id = NULL;
	for (size_t i = 0; i + mlen <= len; i++) {
		if (memcmp (s + i, marker, mlen) != 0)
			continue;
		size_t a = i + mlen - 2, b = a + 2;
		while (b < len && (isalnum ((unsigned char) s[b]) || s[b] == '-'))
			b++;
		if (b > a + 2) {
			free (id);
			id = xstrndup (s + a, b - a);
		}
		i = b - 1;
	}
	return id;
}

void
amp_orb_args (StrVec *args, const char *mode, const char *project, int size, const char *message)
{
	/* The message joined to its option, which it could otherwise be
	   taken for, as when it starts with `-'. */
	char *execute = xasprintf ("--execute=%s", message);
	sv_push (args, execute);
	free (execute);
	sv_push (args, "--orb-execute");
	sv_push (args, "--project");
	sv_push (args, project);
	if (size >= 0 && size < AMP_ORB_SIZES) {
		char *s = xasprintf ("a1.%s", amp_orb_sizes[size]);
		sv_push (args, "--orb-size");
		sv_push (args, s);
		free (s);
	}
	sv_push (args, "--mode");
	sv_push (args, mode);
	sv_push (args, "--no-archive-after-execute");
}
