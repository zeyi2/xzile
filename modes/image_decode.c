/* Decoding images for xzile-gui, with SDL2_image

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

/* The size of an image is read from its header (image_probe.c) before
   it is decoded, from the same open file, and the image is decoded by
   the loader of the format the header is of. An image whose size cannot
   be read is not decoded: a decoder allocates what the header asks, so
   a small file could otherwise take gigabytes. */

#include "preview.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>

#include <SDL.h>
#ifdef HAVE_SDL_IMAGE
#include <SDL_image.h>
#endif

#include "gui_render.h"

/* Larger images are not decoded at all... */
#define MAX_DECODE_PIXELS (128.0 * 1024 * 1024)
/* ...and those larger than this are shown at reduced resolution. */
#define MAX_IMAGE_TEXELS (24.0 * 1024 * 1024)
#define MIN_LEVEL 64

void
image_decoded_free (DecodedImage *img)
{
	for (int i = 0; i < img->nlevels; i++)
		SDL_FreeSurface (img->levels[i]);
	img->nlevels = 0;
}

#ifdef HAVE_SDL_IMAGE

bool
image_decode_supported (void)
{
	return true;
}

void
image_decode_init (void)
{
	/* Now, rather than lazily from two workers at once. */
	IMG_Init (IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_TIF | IMG_INIT_WEBP);
}

void
image_decode_quit (void)
{
	IMG_Quit ();
}

static SDL_Surface *
stretch (SDL_Surface *src, int w, int h)
{
	SDL_Surface *dst = SDL_CreateRGBSurfaceWithFormat (0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
	if (dst != NULL && SDL_SoftStretchLinear (src, NULL, dst, NULL) != 0) {
		SDL_FreeSurface (dst);
		dst = NULL;
	}
	return dst;
}

static bool
has_alpha (SDL_Surface *s)
{
	for (int y = 0; y < s->h; y++) {
		const Uint32 *p = (const Uint32 *) ((const Uint8 *) s->pixels + (size_t) y * (size_t) s->pitch);
		for (int x = 0; x < s->w; x++)
			if ((p[x] >> 24) != 0xff)
				return true;
	}
	return false;
}

/* Read the image of `rw', which is closed, whose header says it is of
   `format', and if `sized' `w' by `h' pixels, checking its size first. */
static char *
load (SDL_RWops *rw, enum ImageFormat format, bool sized, long w, long h, SDL_Surface **out)
{
	if (rw == NULL)
		return xstrdup (SDL_GetError ());
	char *error = NULL;
	if (format == IMAGE_UNKNOWN)
		error = xstrdup ("not an image format that can be shown");
	else if (!sized)
		error = xasprintf ("the size of this %s image cannot be read from its header",
				   image_format_name (format));
	else if ((double) w * (double) h > MAX_DECODE_PIXELS)
		error = xasprintf ("the image is too large (%ldx%ld)", w, h);
	if (error != NULL) {
		SDL_RWclose (rw);
		return error;
	}

	/* Not IMG_Load: it picks the loader from the content again, and
	   would take a TIFF with "<svg" near its start for an SVG. */
	static SDL_Surface *(*const loaders[]) (SDL_RWops *src) = {
		[IMAGE_PNG] = IMG_LoadPNG_RW, [IMAGE_JPEG] = IMG_LoadJPG_RW, [IMAGE_GIF] = IMG_LoadGIF_RW,
		[IMAGE_WEBP] = IMG_LoadWEBP_RW, [IMAGE_TIFF] = IMG_LoadTIF_RW, [IMAGE_BMP] = IMG_LoadBMP_RW,
		[IMAGE_SVG] = IMG_LoadSVG_RW,
	};
	*out = loaders[format] (rw);
	SDL_RWclose (rw);
	return *out == NULL ? xstrdup (IMG_GetError ()) : NULL;
}

/* Make the levels of `img' from `raw', which is freed. */
static char *
make_levels (SDL_Surface *raw, int max_w, int max_h, DecodedImage *img)
{
	bool maybe_alpha = raw->format->Amask != 0 || SDL_HasColorKey (raw);
	SDL_Surface *s = SDL_ConvertSurfaceFormat (raw, SDL_PIXELFORMAT_ARGB8888, 0);
	SDL_FreeSurface (raw);
	if (s == NULL)
		return xstrdup (SDL_GetError ());
	img->width = s->w;
	img->height = s->h;
	img->alpha = maybe_alpha && has_alpha (s);

	double f = 1, px = (double) s->w * (double) s->h;
	if (max_w > 0 && s->w > max_w)
		f = MIN (f, (double) max_w / s->w);
	if (max_h > 0 && s->h > max_h)
		f = MIN (f, (double) max_h / s->h);
	if (px * f * f > MAX_IMAGE_TEXELS)
		f = sqrt (MAX_IMAGE_TEXELS / px);
	if (f < 1) {
		SDL_Surface *t = stretch (s, MAX (1, (int) (s->w * f)), MAX (1, (int) (s->h * f)));
		SDL_FreeSurface (s);
		if (t == NULL)
			return xasprintf ("cannot reduce the image: %s", SDL_GetError ());
		s = t;
		img->reduced = true;
	}
	img->levels[img->nlevels++] = s;
	while (img->nlevels < IMAGE_MAX_LEVELS && (s->w > MIN_LEVEL || s->h > MIN_LEVEL)) {
		SDL_Surface *t = stretch (s, MAX (1, s->w / 2), MAX (1, s->h / 2));
		if (t == NULL)
			break;
		img->levels[img->nlevels++] = s = t;
	}
	return NULL;
}

char *
image_decode (const char *path, int max_w, int max_h, DecodedImage *img)
{
	memset (img, 0, sizeof *img);
	FILE *fp = fopen (path, "rb");
	if (fp == NULL)
		return xstrdup (strerror (errno));
	enum ImageFormat format;
	long w, h;
	bool sized = image_probe_fd (fileno (fp), &format, &w, &h);
	SDL_Surface *raw = NULL;
	char *error = load (SDL_RWFromFP (fp, SDL_FALSE), format, sized, w, h, &raw);
	fclose (fp);
	return error != NULL ? error : make_levels (raw, max_w, max_h, img);
}


/* Inflating zlib data (RFC 1950 and 1951), for compressed pixels, which
   neither SDL nor SDL_image has a function for. As puff.c in zlib. */

typedef struct {
	const unsigned char *in;
	size_t n, pos;
	unsigned long bits;
	int nbits;
	bool bad;		/* The data ran out. */
	unsigned char *out;
	size_t want, len;	/* Only `want' bytes are kept. */
} Inflate;

typedef struct {
	short count[16];	/* The codes of each length. */
	short symbol[288];	/* The symbols, in the order of their codes. */
} Huffman;

static unsigned
get_bits (Inflate *z, int need)
{
	while (z->nbits < need) {
		if (z->pos >= z->n) {
			z->bad = true;
			return 0;
		}
		z->bits |= (unsigned long) z->in[z->pos++] << z->nbits;
		z->nbits += 8;
	}
	unsigned v = (unsigned) (z->bits & ((1UL << need) - 1));
	z->bits >>= need;
	z->nbits -= need;
	return v;
}

/* The code of the `n' symbols with code lengths `length'; false if
   there are too many codes of some length. */
static bool
huffman (Huffman *h, const unsigned char *length, int n)
{
	memset (h->count, 0, sizeof h->count);
	for (int s = 0; s < n; s++)
		h->count[length[s]]++;
	int left = 1;
	for (int len = 1; len < 16; len++) {
		left = 2 * left - h->count[len];
		if (left < 0)
			return false;
	}
	short offs[16] = { 0 };
	for (int len = 1; len < 15; len++)
		offs[len + 1] = (short) (offs[len] + h->count[len]);
	for (int s = 0; s < n; s++)
		if (length[s] != 0)
			h->symbol[offs[length[s]]++] = (short) s;
	return true;
}

/* The next symbol, or -1. */
static int
decode_symbol (Inflate *z, const Huffman *h)
{
	int code = 0, first = 0, index = 0;
	for (int len = 1; len < 16 && !z->bad; len++) {
		code |= (int) get_bits (z, 1);
		int count = h->count[len];
		if (code - count < first)
			return h->symbol[index + (code - first)];
		index += count;
		first = (first + count) << 1;
		code <<= 1;
	}
	return -1;
}

static bool
inflate_codes (Inflate *z, const Huffman *lit, const Huffman *dist)
{
	static const short lbase[29] = {
		3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
		131, 163, 195, 227, 258,
	};
	static const short lext[29] = {
		0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
	};
	static const unsigned short dbase[30] = {
		1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
		2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
	};
	static const short dext[30] = {
		0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
	};
	while (z->len < z->want) {
		int s = decode_symbol (z, lit);
		if (s < 0)
			return false;
		if (s < 256)
			z->out[z->len++] = (unsigned char) s;
		else if (s == 256)
			return true;
		else if ((s -= 257) >= 29)
			return false;
		else {
			size_t len = (size_t) lbase[s] + get_bits (z, lext[s]);
			int d = decode_symbol (z, dist);
			if (d < 0 || d >= 30)
				return false;
			size_t back = (size_t) dbase[d] + get_bits (z, dext[d]);
			if (z->bad || back > z->len)
				return false;
			for (; len > 0 && z->len < z->want; len--, z->len++)
				z->out[z->len] = z->out[z->len - back];
		}
	}
	return true;
}

static bool
inflate_stored (Inflate *z)
{
	/* To the next byte. */
	z->bits = 0;
	z->nbits = 0;
	if (z->n - z->pos < 4)
		return false;
	const unsigned char *p = z->in + z->pos;
	size_t len = (size_t) p[0] | (size_t) p[1] << 8;
	if (len != (~((size_t) p[2] | (size_t) p[3] << 8) & 0xffff) || z->n - z->pos - 4 < len)
		return false;
	z->pos += 4;
	size_t take = MIN (len, z->want - z->len);
	memcpy (z->out + z->len, z->in + z->pos, take);
	z->len += take;
	z->pos += len;
	return true;
}

static bool
inflate_fixed (Inflate *z)
{
	unsigned char length[288];
	Huffman lit, dist;
	memset (length, 8, 144);
	memset (length + 144, 9, 112);
	memset (length + 256, 7, 24);
	memset (length + 280, 8, 8);
	huffman (&lit, length, 288);
	memset (length, 5, 30);
	huffman (&dist, length, 30);
	return inflate_codes (z, &lit, &dist);
}

static bool
inflate_dynamic (Inflate *z)
{
	static const unsigned char order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
	int nlen = (int) get_bits (z, 5) + 257, ndist = (int) get_bits (z, 5) + 1, ncode = (int) get_bits (z, 4) + 4;
	if (z->bad || nlen > 286 || ndist > 30)
		return false;
	unsigned char length[320] = { 0 };
	for (int i = 0; i < ncode; i++)
		length[order[i]] = (unsigned char) get_bits (z, 3);
	Huffman lencode, lit, dist;
	if (!huffman (&lencode, length, 19))
		return false;
	for (int i = 0; i < nlen + ndist;) {
		int s = decode_symbol (z, &lencode);
		if (s < 0)
			return false;
		if (s < 16) {
			length[i++] = (unsigned char) s;
			continue;
		}
		unsigned char len = 0;
		int rep;
		if (s == 16) {
			if (i == 0)
				return false;
			len = length[i - 1];
			rep = 3 + (int) get_bits (z, 2);
		} else if (s == 17)
			rep = 3 + (int) get_bits (z, 3);
		else
			rep = 11 + (int) get_bits (z, 7);
		if (z->bad || i + rep > nlen + ndist)
			return false;
		while (rep-- > 0)
			length[i++] = len;
	}
	return length[256] != 0 && huffman (&lit, length, nlen) && huffman (&dist, length + nlen, ndist) &&
		inflate_codes (z, &lit, &dist);
}

/* Inflate the zlib stream of `n' bytes at `in' into the `want' bytes
   at `out'; false unless it has that many. */
static bool
inflate_zlib (const unsigned char *in, size_t n, unsigned char *out, size_t want)
{
	if (n < 2 || (in[0] & 0x0f) != 8 || (in[0] >> 4) > 7 || (in[1] & 0x20) || (in[0] << 8 | in[1]) % 31 != 0)
		return false;
	Inflate z = { in, n, 2, 0, 0, false, out, want, 0 };
	for (bool last = false; !last && z.len < want;) {
		last = get_bits (&z, 1) != 0;
		unsigned type = get_bits (&z, 2);
		bool ok = z.bad ? false
			: type == 0 ? inflate_stored (&z)
			: type == 1 ? inflate_fixed (&z)
			: type == 2 ? inflate_dynamic (&z) : false;
		if (!ok)
			return false;
	}
	return z.len == want;
}

/* A surface of the `raw' (24 or 32) bit RGB or RGBA pixels at `data'. */
static char *
load_pixels (const unsigned char *data, size_t len, int raw, bool zlib, long w, long h, SDL_Surface **out)
{
	if ((raw != 24 && raw != 32) || w <= 0 || h <= 0)
		return xstrdup ("not pixels that can be shown");
	if ((double) w * (double) h > MAX_DECODE_PIXELS)
		return xasprintf ("the image is too large (%ldx%ld)", w, h);
	size_t pitch = (size_t) w * (size_t) (raw / 8), size = pitch * (size_t) h;
	unsigned char *pixels = NULL;
	if (zlib) {
		pixels = malloc (size);
		if (pixels == NULL)
			return xstrdup (strerror (ENOMEM));
		if (!inflate_zlib (data, len, pixels, size)) {
			free (pixels);
			return xstrdup ("the compressed pixels are not valid");
		}
		data = pixels;
	} else if (len < size)
		return xstrdup ("there are too few pixels");
	SDL_Surface *s = SDL_CreateRGBSurfaceWithFormatFrom ((void *) data, (int) w, (int) h, raw, (int) pitch,
							      raw == 24 ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32);
	/* A copy, which owns its pixels. */
	*out = s != NULL ? SDL_ConvertSurfaceFormat (s, SDL_PIXELFORMAT_ARGB8888, 0) : NULL;
	SDL_FreeSurface (s);
	free (pixels);
	return *out == NULL ? xstrdup (SDL_GetError ()) : NULL;
}

char *
image_decode_data (const unsigned char *data, size_t len, int raw, bool zlib, long w, long h,
		   int max_w, int max_h, DecodedImage *img)
{
	memset (img, 0, sizeof *img);
	SDL_Surface *s = NULL;
	char *error;
	if (raw != 0)
		error = load_pixels (data, len, raw, zlib, w, h, &s);
	else {
		enum ImageFormat format;
		bool sized = image_probe (data, len, &format, &w, &h);
		error = load (SDL_RWFromConstMem (data, (int) MIN (len, (size_t) INT_MAX)), format, sized, w, h, &s);
	}
	return error != NULL ? error : make_levels (s, max_w, max_h, img);
}

#else

bool
image_decode_supported (void)
{
	return false;
}

void
image_decode_init (void)
{
}

void
image_decode_quit (void)
{
}

char *
image_decode (const char *path, int max_w, int max_h, DecodedImage *img)
{
	(void) path;
	(void) max_w;
	(void) max_h;
	memset (img, 0, sizeof *img);
	return xstrdup ("image support is not built in");
}

char *
image_decode_data (const unsigned char *data, size_t len, int raw, bool zlib, long w, long h,
		   int max_w, int max_h, DecodedImage *img)
{
	(void) data;
	(void) len;
	(void) raw;
	(void) zlib;
	(void) w;
	(void) h;
	return image_decode (NULL, max_w, max_h, img);
}

#endif
