/* Icons for files, buffers and what XZile shows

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

/* Each icon is a Nerd Font glyph with a colour of its own, softened
   towards the theme's text so that it sits in any theme. Without a
   Nerd Font, files go without an icon, and the rest get a plain
   Unicode or ASCII mark. */

#include "xzile.h"
#include "tui.h"

typedef struct {
	const char *key;	/* An extension with its dot, or a whole name. */
	const char *glyph;
	int rgb;
} IconDef;

#define RGB(r, g, b) VCOLOR_RGB (r, g, b)

static const IconDef by_name[] = {
	{ "Makefile", "\xee\x9d\xb9", RGB (0x6d, 0x80, 0x86) },
	{ "makefile", "\xee\x9d\xb9", RGB (0x6d, 0x80, 0x86) },
	{ "GNUmakefile", "\xee\x9d\xb9", RGB (0x6d, 0x80, 0x86) },
	{ "Dockerfile", "\xef\x8c\x88", RGB (0x45, 0x8e, 0xe6) },
	{ "README", "\xef\x80\xad", RGB (0xe5, 0xc0, 0x7b) },
	{ "README.md", "\xef\x80\xad", RGB (0xe5, 0xc0, 0x7b) },
	{ "LICENSE", "\xef\x82\xa3", RGB (0xd0, 0xbf, 0x41) },
	{ ".gitignore", "\xee\x9c\x82", RGB (0xf1, 0x50, 0x2f) },
	{ ".xzile", "\xee\x98\xb2", RGB (0xa3, 0x7a, 0xcc) },
	{ "CMakeLists.txt", "\xee\x9e\x94", RGB (0x6d, 0x80, 0x86) },
};

static const IconDef by_ext[] = {
	{ ".c", "\xee\x98\x9e", RGB (0x59, 0x9e, 0xff) },
	{ ".h", "\xef\x83\xbd", RGB (0xa0, 0x74, 0xc4) },
	{ ".cc", "\xee\x98\x9d", RGB (0xf3, 0x4b, 0x7d) },
	{ ".cpp", "\xee\x98\x9d", RGB (0xf3, 0x4b, 0x7d) },
	{ ".cxx", "\xee\x98\x9d", RGB (0xf3, 0x4b, 0x7d) },
	{ ".hpp", "\xef\x83\xbd", RGB (0xa0, 0x74, 0xc4) },
	{ ".m", "\xee\x98\x9e", RGB (0x59, 0x9e, 0xff) },
	{ ".py", "\xee\x98\x86", RGB (0xff, 0xbc, 0x03) },
	{ ".rs", "\xee\x9e\xa8", RGB (0xde, 0xa5, 0x84) },
	{ ".go", "\xee\x98\xa7", RGB (0x00, 0xad, 0xd8) },
	{ ".js", "\xee\x9d\x8e", RGB (0xcb, 0xcb, 0x41) },
	{ ".mjs", "\xee\x9d\x8e", RGB (0xcb, 0xcb, 0x41) },
	{ ".ts", "\xee\x98\xa8", RGB (0x51, 0x9a, 0xba) },
	{ ".tsx", "\xee\x9e\xba", RGB (0x1d, 0x9b, 0xd1) },
	{ ".jsx", "\xee\x9e\xba", RGB (0x20, 0xc2, 0xe3) },
	{ ".json", "\xee\x98\x8b", RGB (0xcb, 0xcb, 0x41) },
	{ ".md", "\xee\x9c\xbe", RGB (0x8f, 0xa6, 0xc0) },
	{ ".markdown", "\xee\x9c\xbe", RGB (0x8f, 0xa6, 0xc0) },
	{ ".txt", "\xef\x85\x9c", RGB (0x89, 0xe0, 0x51) },
	{ ".org", "\xee\x98\xb3", RGB (0x77, 0xaa, 0x99) },
	{ ".el", "\xee\x98\xb2", RGB (0xa3, 0x7a, 0xcc) },
	{ ".lisp", "\xee\x98\xb2", RGB (0xa3, 0x7a, 0xcc) },
	{ ".scm", "\xee\x98\xb2", RGB (0xa3, 0x7a, 0xcc) },
	{ ".sh", "\xef\x92\x89", RGB (0x4d, 0x5a, 0x5e) },
	{ ".bash", "\xef\x92\x89", RGB (0x89, 0xe0, 0x51) },
	{ ".zsh", "\xef\x92\x89", RGB (0x89, 0xe0, 0x51) },
	{ ".fish", "\xef\x92\x89", RGB (0x89, 0xe0, 0x51) },
	{ ".html", "\xee\x9c\xb6", RGB (0xe4, 0x4d, 0x26) },
	{ ".htm", "\xee\x9c\xb6", RGB (0xe4, 0x4d, 0x26) },
	{ ".css", "\xee\x9d\x89", RGB (0x42, 0xa5, 0xf5) },
	{ ".scss", "\xee\x98\x83", RGB (0xf5, 0x53, 0x85) },
	{ ".java", "\xee\x9c\xb8", RGB (0xcc, 0x3e, 0x44) },
	{ ".kt", "\xee\x98\xb4", RGB (0x7f, 0x52, 0xff) },
	{ ".rb", "\xee\x9e\x91", RGB (0x70, 0x15, 0x16) },
	{ ".lua", "\xee\x98\xa0", RGB (0x51, 0xa0, 0xcf) },
	{ ".vim", "\xee\x98\xab", RGB (0x01, 0x98, 0x33) },
	{ ".toml", "\xee\x9a\xb2", RGB (0x9c, 0x42, 0x21) },
	{ ".yaml", "\xee\x9a\xa8", RGB (0x6d, 0x80, 0x86) },
	{ ".yml", "\xee\x9a\xa8", RGB (0x6d, 0x80, 0x86) },
	{ ".xml", "\xf3\xb0\x97\x80", RGB (0xe3, 0x79, 0x33) },
	{ ".sql", "\xee\x9c\x86", RGB (0xda, 0xd8, 0xd8) },
	{ ".diff", "\xee\x9c\xa8", RGB (0x41, 0x53, 0x5b) },
	{ ".patch", "\xee\x9c\xa8", RGB (0x41, 0x53, 0x5b) },
	{ ".tex", "\xee\x9a\x9b", RGB (0x3d, 0x61, 0x17) },
	{ ".pdf", "\xef\x87\x81", RGB (0xb3, 0x0b, 0x00) },
	{ ".png", "\xef\x87\x85", RGB (0xa0, 0x74, 0xc4) },
	{ ".jpg", "\xef\x87\x85", RGB (0xa0, 0x74, 0xc4) },
	{ ".jpeg", "\xef\x87\x85", RGB (0xa0, 0x74, 0xc4) },
	{ ".gif", "\xef\x87\x85", RGB (0xa0, 0x74, 0xc4) },
	{ ".svg", "\xef\x87\x85", RGB (0xff, 0xb1, 0x3b) },
	{ ".webp", "\xef\x87\x85", RGB (0xa0, 0x74, 0xc4) },
	{ ".zip", "\xef\x87\x86", RGB (0xec, 0xa5, 0x17) },
	{ ".tar", "\xef\x87\x86", RGB (0xec, 0xa5, 0x17) },
	{ ".gz", "\xef\x87\x86", RGB (0xec, 0xa5, 0x17) },
	{ ".xz", "\xef\x87\x86", RGB (0xec, 0xa5, 0x17) },
	{ ".7z", "\xef\x87\x86", RGB (0xec, 0xa5, 0x17) },
	{ ".o", "\xef\x91\xb1", RGB (0x6d, 0x80, 0x86) },
	{ ".log", "\xef\x86\xb8", RGB (0xaf, 0xb4, 0xc6) },
	{ ".lock", "\xef\x80\xa3", RGB (0xbb, 0xbb, 0xbb) },
	{ ".test", "\xef\x92\x99", RGB (0x89, 0xe0, 0x51) },
	{ ".output", "\xef\x85\x9c", RGB (0x89, 0xe0, 0x51) },
};

static const char *const FILE_GLYPH = "\xef\x85\x9b";
static const char *const DIR_GLYPH = "\xef\x81\xbb";

/* `rgb' softened a little towards the theme's text. */
static int
soften (int rgb)
{
	return tui_mix (rgb, tui_face_fg (FACE_DEFAULT), 0.22);
}

TuiIcon
tui_icon_for_name (const char *name, bool directory)
{
	TuiIcon icon = { "", TUI_NO_COLOR };
	if (!tui_nerd ()) {
		if (directory)
			icon.glyph = tui_unicode () ? "\xe2\x96\xb8" : "";
		icon.color = tui_face_fg (FACE_TUI_KEY);
		return icon;
	}
	if (directory) {
		icon.glyph = DIR_GLYPH;
		icon.color = soften (RGB (0x7d, 0xa7, 0xe8));
		return icon;
	}
	const char *base = strrchr (name, '/');
	base = base != NULL ? base + 1 : name;
	for (size_t i = 0; i < sizeof by_name / sizeof by_name[0]; i++)
		if (strcmp (base, by_name[i].key) == 0)
			return (TuiIcon) { by_name[i].glyph, soften (by_name[i].rgb) };
	const char *dot = strrchr (base, '.');
	if (dot != NULL)
		for (size_t i = 0; i < sizeof by_ext / sizeof by_ext[0]; i++)
			if (strcasecmp (dot, by_ext[i].key) == 0)
				return (TuiIcon) { by_ext[i].glyph, soften (by_ext[i].rgb) };
	return (TuiIcon) { FILE_GLYPH, tui_face_fg (FACE_TUI_MUTED) };
}

TuiIcon
tui_icon_named (const char *what)
{
	static const struct {
		const char *what, *nerd, *uni, *ascii;
		int rgb;
	} named[] = {
		{ "dired", "\xef\x81\xbc", "\xe2\x96\xb8", ">", RGB (0x7d, 0xa7, 0xe8) },
		{ "git", "\xee\x9c\xa5", "\xe2\x8e\x87", "*", RGB (0xf1, 0x50, 0x2f) },
		{ "shell", "\xef\x84\xa0", "\xe2\x9d\xaf", "$", RGB (0x89, 0xe0, 0x51) },
		{ "compile", "\xef\x82\xad", "\xe2\x9a\x99", "#", RGB (0xe5, 0xc0, 0x7b) },
		{ "help", "\xef\x81\x99", "?", "?", RGB (0x7d, 0xa7, 0xe8) },
		{ "bookmark", "\xef\x80\xae", "\xe2\x9a\x91", "@", RGB (0xe5, 0xc0, 0x7b) },
		{ "scratch", "\xef\x81\x84", "\xe2\x9c\x8e", "~", RGB (0xa3, 0x7a, 0xcc) },
		{ "messages", "\xef\x82\x86", "\xe2\x89\xa1", "=", RGB (0x8f, 0xa6, 0xc0) },
		{ "mail", "\xef\x83\xa0", "\xe2\x9c\x89", "@", RGB (0x7d, 0xa7, 0xe8) },
		{ "todo", "\xef\x82\xae", "\xe2\x98\x90", "o", RGB (0x89, 0xe0, 0x51) },
		{ "amp", "\xef\x83\xa7", "\xe2\x9c\xa6", "*", RGB (0xff, 0x8a, 0x4c) },
		{ "archive", "\xef\x87\x86", "\xe2\x96\xa4", "#", RGB (0xec, 0xa5, 0x17) },
		{ "image", "\xef\x87\x85", "\xe2\x96\xa3", "#", RGB (0xa0, 0x74, 0xc4) },
		{ "remote", "\xef\x83\x82", "\xe2\x98\x81", "@", RGB (0x7d, 0xa7, 0xe8) },
		{ "lock", "\xef\x80\xa3", "\xe2\x8a\x98", "%", RGB (0xe5, 0xc0, 0x7b) },
		{ "command", "\xef\x84\xb5", "\xe2\x9d\xaf", ">", RGB (0xff, 0x8a, 0x4c) },
		{ "search", "\xef\x80\x82", "\xe2\x8c\x95", "/", RGB (0x7d, 0xa7, 0xe8) },
		{ "history", "\xef\x87\x9a", "\xe2\x86\xba", "<", RGB (0x8f, 0xa6, 0xc0) },
		{ "buffer", "\xef\x83\x85", "\xe2\x96\xa2", "#", RGB (0x8f, 0xa6, 0xc0) },
		{ "key", "\xef\x84\x9c", "\xe2\x8c\xa8", "#", RGB (0x8f, 0xa6, 0xc0) },
		{ "question", "\xef\x84\xa8", "?", "?", RGB (0xe5, 0xc0, 0x7b) },
		{ "replace", "\xef\x81\x80", "\xe2\x87\x84", "~", RGB (0x7d, 0xa7, 0xe8) },
		{ "spark", "\xef\x83\x90", "\xe2\x9c\xa6", "*", RGB (0xe5, 0xc0, 0x7b) },
		{ "calendar", "\xef\x81\xb3", "\xe2\x97\xb7", "@", RGB (0x8f, 0xa6, 0xc0) },
		{ "folder", "\xef\x81\xbb", "\xe2\x96\xb8", ">", RGB (0x7d, 0xa7, 0xe8) },
		{ "recent", "\xef\x80\x97", "\xe2\x97\xb7", "*", RGB (0x8f, 0xa6, 0xc0) },
		{ "bell", "\xef\x83\xb3", "\xe2\x97\x8f", "!", RGB (0xe5, 0xc0, 0x7b) },
		{ "file", "\xef\x85\x9b", "\xe2\x96\xab", "-", RGB (0x8f, 0xa6, 0xc0) },
	};
	for (size_t i = 0; i < sizeof named / sizeof named[0]; i++)
		if (strcmp (named[i].what, what) == 0) {
			int c = tui_face_fg (FACE_TUI_KEY);
			if (tui_nerd ())
				c = soften (named[i].rgb);
			return (TuiIcon) { tui_glyph (named[i].nerd, named[i].uni, named[i].ascii), c };
		}
	return (TuiIcon) { "", TUI_NO_COLOR };
}

TuiIcon
tui_icon_for_buffer (const Buffer *bp)
{
	if (bp->dired != NULL)
		return tui_icon_named ("dired");
	if (bp->magit != NULL)
		return tui_icon_named ("git");
	if (bp->shell != NULL)
		return tui_icon_named ("shell");
	if (bp->compilation != NULL)
		return tui_icon_named ("compile");
	if (bp->mail != NULL)
		return tui_icon_named ("mail");
	if (bp->todo != NULL)
		return tui_icon_named ("todo");
	if (bp->amp != NULL)
		return tui_icon_named ("amp");
	if (bp->archive != NULL)
		return tui_icon_named ("archive");
	if (bp->remote != NULL && bp->remote_path == NULL)
		return tui_icon_named ("remote");
	const char *name = bp->filename != NULL ? bp->filename : bp->remote_path;
	if (name != NULL)
		return tui_icon_for_name (name, false);
	if (strcmp (bp->name, "*scratch*") == 0)
		return tui_icon_named ("scratch");
	if (strcmp (bp->name, "*Messages*") == 0)
		return tui_icon_named ("messages");
	if (strncmp (bp->name, "*Help", 5) == 0)
		return tui_icon_named ("help");
	if (strstr (bp->name, "Bookmark") != NULL)
		return tui_icon_named ("bookmark");
	return tui_icon_named ("buffer");
}
