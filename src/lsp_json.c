/* Language Server Protocol client: JSON, positions and URIs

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

/* Pure functions, safe on any thread: they use no editor state. */

#include "xzile.h"
#include "lsp.h"

#include <ctype.h>
#include <strings.h>

#define MAX_DEPTH 128

/*--------------------------------------------------------------------------
 * UTF-8.
 *--------------------------------------------------------------------------*/

/* The length of the well-formed UTF-8 character at byte `i', or 0. */
static size_t
valid_char (const char *s, size_t len, size_t i)
{
	const unsigned char *u = (const unsigned char *) s;
	unsigned char b = u[i];
	if (b < 0x80)
		return 1;
	size_t n;
	uint32_t c, min;
	if (b >= 0xC2 && b <= 0xDF)
		n = 2, c = b & 0x1F, min = 0x80;
	else if (b >= 0xE0 && b <= 0xEF)
		n = 3, c = b & 0x0F, min = 0x800;
	else if (b >= 0xF0 && b <= 0xF4)
		n = 4, c = b & 0x07, min = 0x10000;
	else
		return 0;
	if (i + n > len)
		return 0;
	for (size_t k = 1; k < n; k++) {
		if ((u[i + k] & 0xC0) != 0x80)
			return 0;
		c = (c << 6) | (u[i + k] & 0x3F);
	}
	if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
		return 0;
	return n;
}

size_t
lsp_utf16_len (const char *s, size_t len)
{
	size_t units = 0;
	for (size_t i = 0; i < len;) {
		if ((unsigned char) s[i] < 0x80) {
			units++;
			i++;
			continue;
		}
		size_t n = valid_char (s, len, i);
		units += n == 4 ? 2 : 1;
		i += n > 0 ? n : 1;
	}
	return units;
}

bool
lsp_word_byte (unsigned char c)
{
	return isalnum (c) || c == '_' || c >= 0x80;
}

/*--------------------------------------------------------------------------
 * JSON.
 *--------------------------------------------------------------------------*/

typedef struct {
	const char *s;
	size_t len, i;
	int depth;
	const char *err;
} Parser;

static Json *
new_value (enum JsonType type)
{
	Json *j = xzalloc (sizeof (Json));
	j->type = type;
	return j;
}

void
json_free (Json *j)
{
	if (j == NULL)
		return;
	for (size_t i = 0; i < j->n; i++) {
		json_free (j->items[i]);
		if (j->keys != NULL)
			free (j->keys[i]);
	}
	free (j->items);
	free (j->keys);
	free (j->str);
	free (j);
}

static void
skip_space (Parser *p)
{
	while (p->i < p->len && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' ||
				 p->s[p->i] == '\r'))
		p->i++;
}

static Json *
fail (Parser *p, const char *err)
{
	if (p->err == NULL)
		p->err = err;
	return NULL;
}

static int
hex_digit (char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool
hex4 (Parser *p, uint32_t *out)
{
	if (p->i + 4 > p->len)
		return false;
	uint32_t v = 0;
	for (int k = 0; k < 4; k++) {
		int d = hex_digit (p->s[p->i + k]);
		if (d < 0)
			return false;
		v = (v << 4) | (uint32_t) d;
	}
	p->i += 4;
	*out = v;
	return true;
}

static void
add_utf8 (StrBuf *sb, uint32_t c)
{
	char buf[4];
	size_t n = utf8_encode (c, buf);
	sb_addn (sb, buf, n);
}

/* A string, after its opening quote. */
static bool
parse_string_text (Parser *p, StrBuf *sb)
{
	for (;;) {
		size_t start = p->i;
		while (p->i < p->len && p->s[p->i] != '"' && p->s[p->i] != '\\')
			p->i++;
		sb_addn (sb, p->s + start, p->i - start);
		if (p->i >= p->len)
			return false;
		if (p->s[p->i++] == '"')
			return true;
		if (p->i >= p->len)
			return false;
		char e = p->s[p->i++];
		switch (e) {
		case '"': sb_addc (sb, '"'); break;
		case '\\': sb_addc (sb, '\\'); break;
		case '/': sb_addc (sb, '/'); break;
		case 'b': sb_addc (sb, '\b'); break;
		case 'f': sb_addc (sb, '\f'); break;
		case 'n': sb_addc (sb, '\n'); break;
		case 'r': sb_addc (sb, '\r'); break;
		case 't': sb_addc (sb, '\t'); break;
		case 'u': {
			uint32_t c;
			if (!hex4 (p, &c))
				return false;
			if (c >= 0xD800 && c <= 0xDBFF && p->i + 6 <= p->len && p->s[p->i] == '\\' &&
			    p->s[p->i + 1] == 'u') {
				size_t save = p->i;
				uint32_t lo;
				p->i += 2;
				if (hex4 (p, &lo) && lo >= 0xDC00 && lo <= 0xDFFF)
					c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
				else
					p->i = save;
			}
			if (c >= 0xD800 && c <= 0xDFFF)
				c = UTF8_REPLACEMENT;
			add_utf8 (sb, c);
			break;
		}
		default:
			return false;
		}
	}
}

static Json *parse_value (Parser *p);

static Json *
parse_string (Parser *p)
{
	StrBuf sb;
	sb_init (&sb);
	p->i++;
	if (!parse_string_text (p, &sb)) {
		sb_free (&sb);
		return fail (p, "bad string");
	}
	Json *j = new_value (JSON_STRING);
	j->len = sb.len;
	sb_addc (&sb, '\0');
	j->str = sb_take (&sb);
	return j;
}

/* Numbers are read without strtod, which follows the locale. */
static Json *
json_parse_number (Parser *p)
{
	double sign = 1, v = 0;
	size_t start = p->i;
	if (p->s[p->i] == '-') {
		sign = -1;
		p->i++;
	}
	while (p->i < p->len && isdigit ((unsigned char) p->s[p->i]))
		v = v * 10 + (p->s[p->i++] - '0');
	if (p->i < p->len && p->s[p->i] == '.') {
		double scale = 0.1;
		p->i++;
		while (p->i < p->len && isdigit ((unsigned char) p->s[p->i])) {
			v += (p->s[p->i++] - '0') * scale;
			scale /= 10;
		}
	}
	if (p->i < p->len && (p->s[p->i] == 'e' || p->s[p->i] == 'E')) {
		p->i++;
		int esign = 1;
		long e = 0;
		if (p->i < p->len && (p->s[p->i] == '+' || p->s[p->i] == '-'))
			esign = p->s[p->i++] == '-' ? -1 : 1;
		while (p->i < p->len && isdigit ((unsigned char) p->s[p->i])) {
			e = e * 10 + (p->s[p->i++] - '0');
			if (e > 400)
				e = 400;
		}
		for (long k = 0; k < e; k++)
			v = esign > 0 ? v * 10 : v / 10;
	}
	if (p->i == start || (p->i == start + 1 && sign < 0))
		return fail (p, "bad number");
	Json *j = new_value (JSON_NUMBER);
	j->num = sign * v;
	return j;
}

static void
push_member (Json *j, char *key, Json *v, size_t *cap)
{
	if (j->n == *cap) {
		*cap = *cap > 0 ? *cap * 2 : 4;
		j->items = xrealloc (j->items, *cap * sizeof (Json *));
		if (j->type == JSON_OBJECT)
			j->keys = xrealloc (j->keys, *cap * sizeof (char *));
	}
	j->items[j->n] = v;
	if (j->type == JSON_OBJECT)
		j->keys[j->n] = key;
	j->n++;
}

static Json *
parse_container (Parser *p, bool object)
{
	if (++p->depth > MAX_DEPTH)
		return fail (p, "nested too deeply");
	Json *j = new_value (object ? JSON_OBJECT : JSON_ARRAY);
	size_t cap = 0;
	char close = object ? '}' : ']';
	p->i++;
	skip_space (p);
	if (p->i < p->len && p->s[p->i] == close) {
		p->i++;
		p->depth--;
		return j;
	}
	for (;;) {
		char *key = NULL;
		skip_space (p);
		if (object) {
			if (p->i >= p->len || p->s[p->i] != '"')
				goto bad;
			Json *k = parse_string (p);
			if (k == NULL)
				goto bad;
			key = k->str;
			k->str = NULL;
			json_free (k);
			skip_space (p);
			if (p->i >= p->len || p->s[p->i] != ':') {
				free (key);
				goto bad;
			}
			p->i++;
		}
		Json *v = parse_value (p);
		if (v == NULL) {
			free (key);
			goto bad;
		}
		push_member (j, key, v, &cap);
		skip_space (p);
		if (p->i < p->len && p->s[p->i] == ',') {
			p->i++;
			continue;
		}
		if (p->i < p->len && p->s[p->i] == close) {
			p->i++;
			p->depth--;
			return j;
		}
		goto bad;
	}
bad:
	json_free (j);
	return fail (p, object ? "bad object" : "bad array");
}

static bool
literal (Parser *p, const char *word)
{
	size_t n = strlen (word);
	if (p->i + n > p->len || memcmp (p->s + p->i, word, n) != 0)
		return false;
	p->i += n;
	return true;
}

static Json *
parse_value (Parser *p)
{
	skip_space (p);
	if (p->i >= p->len)
		return fail (p, "unexpected end");
	char c = p->s[p->i];
	if (c == '{' || c == '[')
		return parse_container (p, c == '{');
	if (c == '"')
		return parse_string (p);
	if (c == '-' || isdigit ((unsigned char) c))
		return json_parse_number (p);
	if (literal (p, "true")) {
		Json *j = new_value (JSON_BOOL);
		j->b = true;
		return j;
	}
	if (literal (p, "false"))
		return new_value (JSON_BOOL);
	if (literal (p, "null"))
		return new_value (JSON_NULL);
	return fail (p, "unexpected character");
}

Json *
json_parse (const char *s, size_t len, const char **err)
{
	Parser p = { s, len, 0, 0, NULL };
	Json *j = parse_value (&p);
	if (j != NULL) {
		skip_space (&p);
		if (p.i != len) {
			json_free (j);
			j = fail (&p, "trailing text");
		}
	}
	if (err != NULL)
		*err = p.err;
	return j;
}

Json *
json_get (const Json *obj, const char *key)
{
	if (obj == NULL || obj->type != JSON_OBJECT)
		return NULL;
	for (size_t i = 0; i < obj->n; i++)
		if (strcmp (obj->keys[i], key) == 0)
			return obj->items[i];
	return NULL;
}

const char *
json_string (const Json *j)
{
	return j != NULL && j->type == JSON_STRING ? j->str : NULL;
}

bool
json_long (const Json *j, long *out)
{
	if (j == NULL || j->type != JSON_NUMBER || j->num != j->num || j->num < -2147483648.0 ||
	    j->num > 2147483647.0 || (double) (long) j->num != j->num)
		return false;
	*out = (long) j->num;
	return true;
}

bool
json_true (const Json *j)
{
	return j != NULL && j->type == JSON_BOOL && j->b;
}

void
json_add_string (StrBuf *sb, const char *s, size_t len)
{
	sb_addc (sb, '"');
	size_t run = 0;
	for (size_t i = 0; i < len;) {
		unsigned char c = (unsigned char) s[i];
		const char *esc = NULL;
		char ubuf[8];
		size_t n = 1;
		if (c == '"')
			esc = "\\\"";
		else if (c == '\\')
			esc = "\\\\";
		else if (c == '\n')
			esc = "\\n";
		else if (c == '\r')
			esc = "\\r";
		else if (c == '\t')
			esc = "\\t";
		else if (c < 0x20) {
			snprintf (ubuf, sizeof ubuf, "\\u%04x", c);
			esc = ubuf;
		} else if (c >= 0x80) {
			n = valid_char (s, len, i);
			if (n == 0) {
				esc = "\\ufffd";
				n = 1;
			}
		}
		if (esc != NULL) {
			sb_addn (sb, s + i - run, run);
			run = 0;
			sb_add (sb, esc);
		} else
			run += n;
		i += n;
	}
	sb_addn (sb, s + len - run, run);
	sb_addc (sb, '"');
}

/*--------------------------------------------------------------------------
 * Positions.
 *--------------------------------------------------------------------------*/

/* The end of the line break at or after `i' (the start of the next
   line), or `len' if there is none. `*content' is where the line's
   text ends. */
static size_t
next_line (const char *s, size_t len, size_t i, size_t *content)
{
	const char *nl = memchr (s + i, '\n', len - i);
	size_t lim = nl != NULL ? (size_t) (nl - s) : len;
	const char *cr = memchr (s + i, '\r', lim - i);
	if (cr != NULL && (size_t) (cr - s) + 1 != lim) {
		*content = (size_t) (cr - s);
		return *content + 1;
	}
	if (nl == NULL) {
		*content = cr != NULL ? (size_t) (cr - s) : len;
		return cr != NULL ? len : NOPOS;
	}
	*content = cr != NULL ? (size_t) (cr - s) : lim;
	return lim + 1;
}

/* Move the cache back to the start of the previous line. */
static void
cache_back (const char *s, LspLineCache *c)
{
	size_t q = c->off;
	if (q > 0 && s[q - 1] == '\n') {
		q--;
		if (q > 0 && s[q - 1] == '\r')
			q--;
	} else if (q > 0 && s[q - 1] == '\r')
		q--;
	while (q > 0 && s[q - 1] != '\n' && s[q - 1] != '\r')
		q--;
	c->off = q;
	c->line--;
}

void
lsp_line_cache_edit (const char *s, LspLineCache *c, size_t off)
{
	while (c->line > 0 && c->off >= off)
		cache_back (s, c);
}

bool
lsp_line_start (const char *s, size_t len, size_t line, LspLineCache *c, size_t *out)
{
	if (c->off > len) {
		c->off = 0;
		c->line = 0;
	}
	while (c->line > line)
		cache_back (s, c);
	while (c->line < line) {
		size_t content, next = next_line (s, len, c->off, &content);
		if (next == NOPOS)
			return false;
		c->off = next;
		c->line++;
	}
	*out = c->off;
	return true;
}

void
lsp_offset_to_pos (const char *s, size_t len, size_t off, LspLineCache *c, long *line, long *col)
{
	off = MIN (off, len);
	if (c->off > len) {
		c->off = 0;
		c->line = 0;
	}
	while (c->line > 0 && c->off > off)
		cache_back (s, c);
	for (;;) {
		size_t content, next = next_line (s, len, c->off, &content);
		if (next == NOPOS || next > off)
			break;
		c->off = next;
		c->line++;
	}
	*line = (long) c->line;
	*col = (long) lsp_utf16_len (s + c->off, off - c->off);
}

bool
lsp_pos_to_offset (const char *s, size_t len, long line, long col, LspLineCache *c, size_t *out)
{
	if (line < 0 || col < 0)
		return false;
	size_t start;
	if (!lsp_line_start (s, len, (size_t) line, c, &start)) {
		/* The line after the last, at its start: the end. */
		size_t last;
		if (col == 0 && line > 0 && lsp_line_start (s, len, (size_t) line - 1, c, &last)) {
			*out = len;
			return true;
		}
		return false;
	}
	size_t end;
	next_line (s, len, start, &end);
	size_t i = start, units = 0;
	while (units < (size_t) col && i < end) {
		size_t n = (unsigned char) s[i] < 0x80 ? 1 : valid_char (s, len, i);
		size_t u = n == 4 ? 2 : 1;
		if (units + u > (size_t) col)
			return false;
		units += u;
		i += n > 0 ? n : 1;
	}
	*out = i;
	return true;
}

/*--------------------------------------------------------------------------
 * URIs.
 *--------------------------------------------------------------------------*/

char *
lsp_uri_from_path (const char *path)
{
	StrBuf sb;
	sb_init (&sb);
	sb_add (&sb, "file://");
	for (const unsigned char *p = (const unsigned char *) path; *p != '\0'; p++)
		if (isalnum (*p) || strchr ("/-._~", *p) != NULL)
			sb_addc (&sb, (char) *p);
		else
			sb_addf (&sb, "%%%02X", *p);
	return sb_take (&sb);
}

char *
lsp_uri_to_path (const char *uri)
{
	if (uri == NULL || strncasecmp (uri, "file:", 5) != 0)
		return NULL;
	const char *p = uri + 5;
	if (p[0] == '/' && p[1] == '/') {
		p += 2;
		const char *slash = strchr (p, '/');
		if (slash == NULL)
			return NULL;
		size_t host = (size_t) (slash - p);
		if (host != 0 && !(host == 9 && strncasecmp (p, "localhost", 9) == 0))
			return NULL;
		p = slash;
	}
	if (*p != '/')
		return NULL;
	StrBuf sb;
	sb_init (&sb);
	for (; *p != '\0' && *p != '?' && *p != '#'; p++) {
		if (*p != '%') {
			sb_addc (&sb, *p);
			continue;
		}
		int hi = hex_digit (p[1]), lo = hi >= 0 ? hex_digit (p[2]) : -1;
		if (lo < 0 || (hi == 0 && lo == 0)) {
			sb_free (&sb);
			return NULL;
		}
		sb_addc (&sb, (char) (hi * 16 + lo));
		p += 2;
	}
	return sb_take (&sb);
}

/*--------------------------------------------------------------------------
 * Snippets.
 *--------------------------------------------------------------------------*/

/* Text up to an unescaped `stop' (or the end), placeholders replaced
   by their text. */
static void
snippet (const char *s, size_t *i, char stop, StrBuf *out)
{
	while (s[*i] != '\0') {
		char c = s[*i];
		if (stop != '\0' && c == stop)
			return;
		if (c == '\\' && s[*i + 1] != '\0' && strchr ("$}\\,|", s[*i + 1]) != NULL) {
			sb_addc (out, s[*i + 1]);
			*i += 2;
			continue;
		}
		if (c != '$') {
			sb_addc (out, c);
			(*i)++;
			continue;
		}
		(*i)++;
		if (isdigit ((unsigned char) s[*i]) || isalpha ((unsigned char) s[*i]) || s[*i] == '_') {
			while (isalnum ((unsigned char) s[*i]) || s[*i] == '_')
				(*i)++;
			continue;
		}
		if (s[*i] != '{') {
			sb_addc (out, '$');
			continue;
		}
		(*i)++;
		while (isalnum ((unsigned char) s[*i]) || s[*i] == '_')
			(*i)++;
		if (s[*i] == ':') {
			(*i)++;
			snippet (s, i, '}', out);
		} else if (s[*i] == '|') {
			/* A choice: the first. */
			(*i)++;
			StrBuf first;
			sb_init (&first);
			snippet (s, i, ',', &first);
			sb_addn (out, first.s, first.len);
			sb_free (&first);
			while (s[*i] != '\0' && !(s[*i] == '|' && s[*i + 1] == '}'))
				(*i)++;
			if (s[*i] == '|')
				(*i)++;
		}
		while (s[*i] != '\0' && s[*i] != '}')
			(*i)++;
		if (s[*i] == '}')
			(*i)++;
	}
}

char *
lsp_snippet_text (const char *s)
{
	StrBuf out;
	sb_init (&out);
	sb_add (&out, "");
	size_t i = 0;
	snippet (s, &i, '\0', &out);
	return sb_take (&out);
}
