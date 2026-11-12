/* Archives: what the system's tools list, and what is safe to extract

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

/* For the files of modes/ only: the editor sees the hooks in xzile.h.

   archive_list.c  archive types, the listings of tar, unzip -Z and 7z,
                   and the checks made on a listing before extracting
   archive.c       the listing buffer, extracting and creating */

#ifndef MODES_ARCHIVE_H
#define MODES_ARCHIVE_H

#include "../src/xzile.h"

/* The program that reads and writes a kind of archive: tar (GNU or
   BSD), unzip and zip, or 7-Zip. */
enum ArchiveTool { ARCHIVE_TAR, ARCHIVE_ZIP, ARCHIVE_7Z };

typedef struct {
	const char *suffix;	/* In lower case, with its dot. */
	enum ArchiveTool tool;
	const char *filter;	/* tar's option to compress so, or NULL. */
} ArchiveType;

/* The type of the archive called `name' (a file name, without its
   directory), from its suffix in any case; NULL if it is not one. */
const ArchiveType *archive_type (const char *name);

typedef struct {
	/* '-' a file, 'd' a directory, 'l' a symbolic link, 'h' a hard
	   link, '?' anything else (a device, a FIFO...). */
	char type;
	char *mode;		/* As listed, such as "-rw-r--r--". */
	char *date;
	char *name;		/* As listed: tools escape odd characters. */
	char *link;		/* What a link points to, if listed, or NULL. */
	unsigned long long size;
	bool unsafe;		/* Set by archive_check. */
} ArchiveEntry;

typedef struct {
	ArchiveEntry *v;
	size_t n, cap;
	/* Set by archive_check: */
	size_t files;		/* Entries that are not directories. */
	unsigned long long total;	/* The size of all, uncompressed. */
	size_t unsafe;
	char *top;		/* The one directory holding all else, or NULL. */
} ArchiveList;

/* Add to `l' the entries in what `tar -tvP --numeric-owner' (GNU or
   BSD tar), `unzip -Z -s -T' or `7z l -slt' printed; false if a line
   is not understood. */
bool archive_parse_tar (const char *text, ArchiveList *l);
bool archive_parse_zipinfo (const char *text, ArchiveList *l);
bool archive_parse_7z (const char *text, ArchiveList *l);

/* Whether an entry called `name' is extracted inside the directory it
   is extracted to: it is relative, and has no `..' between its slashes
   (or backslashes, which unzip takes as slashes in some archives). */
bool archive_name_safe (const char *name);
/* Whether the symbolic link `name' to `target' points inside the
   archive, as far as the names say. */
bool archive_link_safe (const char *name, const char *target);
/* Whether the symbolic link `name' to `target' goes through a link on
   the way, which archive_link_safe cannot see through: whether a
   directory it names, as far as the names say, is one for `is_link'
   (given such a directory, from the top of the archive, and `data'). */
bool archive_link_through (const char *name, const char *target,
			   bool (*is_link) (const char *path, void *data), void *data);

/* Mark the unsafe entries, those whose names are not safe, links that
   point out (of the top directory, if there is one, which is what is
   extracted), entries that would be written through a link, and devices
   and the like; count them, and the files and their size; and find the
   top directory. */
void archive_check (ArchiveList *l);
void archive_list_free (ArchiveList *l);

/* A size or count such as "1000", "512K" or "1G" (powers of 1024). */
bool archive_parse_size (const char *s, unsigned long long *n);

#endif
