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
	if (project != NULL && *project != '\0') {
		sv_push (args, "--project");
		sv_push (args, project);
	}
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

static int
char_cols (uint32_t cp)
{
	if (cp == '\t')
		return 4;
	int cw = utf8_char_display_width (cp);
	return cw > 0 ? cw : 0;
}

static int
span_cols (const char *s, size_t len, size_t from, size_t to)
{
	int col = 0;
	for (size_t i = from; i < to && i < len;) {
		size_t cl;
		uint32_t cp = utf8_decode (s, len, i, &cl);
		col += char_cols (cp);
		i += cl > 0 ? cl : 1;
	}
	return col;
}

static void
push_msg_line (AmpMsgLine **lines, size_t *n, size_t *cap, size_t start, size_t end, size_t next)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 8;
		*lines = xrealloc (*lines, *cap * sizeof **lines);
	}
	(*lines)[(*n)++] = (AmpMsgLine) { start, end, next };
}

size_t
amp_wrap_message (const char *s, size_t len, size_t pos, int width,
		  AmpMsgLine **out, size_t *cursor_line, int *cursor_col)
{
	if (s == NULL) {
		s = "";
		len = 0;
	}
	pos = MIN (pos, len);
	width = MAX (width, 1);

	AmpMsgLine *lines = NULL;
	size_t n = 0, cap = 0;

	if (len == 0)
		push_msg_line (&lines, &n, &cap, 0, 0, 0);
	else {
		size_t i = 0;
		while (i < len) {
			size_t nl = i;
			while (nl < len && s[nl] != '\n')
				nl++;
			if (i == nl) {
				push_msg_line (&lines, &n, &cap, i, i, nl < len ? nl + 1 : nl);
				i = nl + 1;
				continue;
			}
			while (i < nl) {
				size_t p = i, brk = 0;
				int col = 0;
				while (p < nl) {
					size_t cl;
					uint32_t cp = utf8_decode (s, nl, p, &cl);
					cl = cl > 0 ? cl : 1;
					int cw = char_cols (cp);
					if (col + cw > width && p > i)
						break;
					col += cw;
					p += cl;
					if ((cp == ' ' || cp == '\t') && p < nl)
						brk = p;
				}
				if (p == nl) {
					push_msg_line (&lines, &n, &cap, i, nl, nl < len ? nl + 1 : nl);
					i = nl < len ? nl + 1 : nl;
					break;
				}
				size_t end = brk > i ? brk : p;
				push_msg_line (&lines, &n, &cap, i, end, end);
				i = end;
			}
		}
		if (s[len - 1] == '\n')
			push_msg_line (&lines, &n, &cap, len, len, len);
	}

	size_t cline = n - 1;
	int ccol = 0;
	for (size_t k = 0; k < n; k++) {
		bool soft_wrap = k + 1 < n && lines[k].end == lines[k + 1].start;
		if (pos >= lines[k].start && (soft_wrap ? pos < lines[k].end : pos <= lines[k].end)) {
			cline = k;
			ccol = span_cols (s, len, lines[k].start, pos);
			break;
		}
	}
	if (out != NULL)
		*out = lines;
	else
		free (lines);
	if (cursor_line != NULL)
		*cursor_line = cline;
	if (cursor_col != NULL)
		*cursor_col = ccol;
	return n;
}

size_t
amp_line_offset (const char *s, size_t len, const AmpMsgLine *lines, size_t nlines,
		 size_t line, int target_col)
{
	if (nlines == 0)
		return 0;
	line = MIN (line, nlines - 1);
	size_t start = lines[line].start, end = lines[line].end;
	bool soft_wrap = line + 1 < nlines && end == lines[line + 1].start;
	size_t limit = soft_wrap && end > start ? utf8_prev_char (s, len, end) : end;
	int col = 0;
	size_t i = start;
	while (i < limit) {
		size_t cl;
		uint32_t cp = utf8_decode (s, len, i, &cl);
		cl = cl > 0 ? cl : 1;
		int cw = char_cols (cp);
		if (col + cw > target_col)
			break;
		col += cw;
		i += cl;
	}
	return i;
}

static bool
subseq_match (const char *text, const char *query, uint64_t *bits, int *score)
{
	uint64_t mask = 0;
	int sc = 100;
	size_t ti = 0, prev_ti = (size_t) -2;
	const char *tp = text;
	for (const char *qp = query; *qp != '\0'; qp++) {
		unsigned char qc = (unsigned char) tolower ((unsigned char) *qp);
		if (qc == ' ')
			continue;
		bool found = false;
		while (*tp != '\0') {
			unsigned char tc = (unsigned char) tolower ((unsigned char) *tp);
			bool boundary = tp == text || tp[-1] == '/' || tp[-1] == '-' || tp[-1] == '_' || tp[-1] == '.';
			tp++;
			size_t cur_ti = ti++;
			if (tc == qc) {
				if (cur_ti < 64)
					mask |= (uint64_t) 1 << cur_ti;
				if (cur_ti == 0)
					sc += 40;
				else if (boundary)
					sc += 20;
				if (cur_ti == prev_ti + 1)
					sc += 30;
				prev_ti = cur_ti;
				found = true;
				break;
			}
			sc -= prev_ti != (size_t) -2 ? 3 : 1;
		}
		if (!found)
			return false;
	}
	if (bits != NULL)
		*bits = mask;
	if (score != NULL)
		*score = sc;
	return true;
}

bool
amp_fuzzy_match (const char *text, const char *note, const char *query,
		 uint64_t *bits, int *score)
{
	if (bits != NULL)
		*bits = 0;
	if (score != NULL)
		*score = 0;
	if (query == NULL || *query == '\0')
		return true;
	if (text != NULL && subseq_match (text, query, bits, score)) {
		/* Prefer matches starting right after the namespace slash. */
		const char *slash = strchr (text, '/');
		if (slash != NULL) {
			uint64_t sub_bits = 0;
			int sub_score = 0;
			if (subseq_match (slash + 1, query, &sub_bits, &sub_score)) {
				size_t prefix = (size_t) (slash + 1 - text);
				if (sub_score + 15 >= (score != NULL ? *score : 0)) {
					if (bits != NULL)
						*bits = prefix < 64 ? (sub_bits << prefix) : 0;
					if (score != NULL)
						*score = sub_score + 15;
				}
			}
		}
		return true;
	}
	if (note != NULL && subseq_match (note, query, NULL, NULL)) {
		if (score != NULL)
			*score = 20;
		return true;
	}
	return false;
}
