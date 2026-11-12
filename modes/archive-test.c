/* Tests for reading and checking archive listings (archive_list.c).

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

#include "archive.h"

#define CHECK(cond) check ((cond), #cond, __LINE__)

static void
check (bool ok, const char *what, int line)
{
	if (!ok) {
		printf ("archive test failed at line %d: %s\n", line, what);
		exit (EXIT_FAILURE);
	}
}

static const ArchiveList empty = { NULL, 0, 0, 0, 0, 0, NULL };

static bool
entry_is (const ArchiveList *l, size_t i, char type, const char *name, const char *link, unsigned long long size)
{
	const ArchiveEntry *e = &l->v[i];
	return i < l->n && e->type == type && strcmp (e->name, name) == 0 &&
		(link == NULL ? e->link == NULL : e->link != NULL && strcmp (e->link, link) == 0) && e->size == size;
}

static void
test_types (void)
{
	CHECK (archive_type ("a.tar")->tool == ARCHIVE_TAR && archive_type ("a.tar")->filter == NULL);
	CHECK (strcmp (archive_type ("a.tar.gz")->filter, "-z") == 0);
	CHECK (strcmp (archive_type ("A.TGZ")->filter, "-z") == 0);
	CHECK (strcmp (archive_type ("a.tar.bz2")->filter, "-j") == 0);
	CHECK (strcmp (archive_type ("a.tar.xz")->filter, "-J") == 0);
	CHECK (strcmp (archive_type ("a.tar.zst")->filter, "--zstd") == 0);
	CHECK (archive_type ("Photos.ZIP")->tool == ARCHIVE_ZIP);
	CHECK (archive_type ("a.7z")->tool == ARCHIVE_7Z);
	CHECK (archive_type ("a.rar")->tool == ARCHIVE_7Z);
	CHECK (strcmp (archive_type ("a.b.tar.gz")->suffix, ".tar.gz") == 0);
	CHECK (archive_type ("a.gz") == NULL);
	CHECK (archive_type ("a.zip.txt") == NULL);
	CHECK (archive_type ("zip") == NULL);
	/* Nothing but the suffix is not a name of an archive. */
	CHECK (archive_type (".zip") == NULL);
	CHECK (archive_type ("..zip") != NULL);
}

static void
test_parse_tar (void)
{
	ArchiveList l = empty;
	CHECK (archive_parse_tar ("drwxr-xr-x 1000/1000         0 2026-11-12 06:04 top/\n"
				  "-rw-r--r-- 1000/1000         1 2026-11-12 06:04 top/we ird -> x\n"
				  "-rw-r--r-- 1000/1000         1 2026-11-12 06:04 top/new\\nline\n"
				  "lrwxrwxrwx 1000/1000         0 2026-11-12 06:04 top/link -> a.txt\n"
				  "-rw-r--r-- 1000/1000         5 2026-11-12 06:04 top/a.txt\n"
				  "-rw-r--r-- 1000/1000      2000 2026-11-12 06:04 top/sub/big file.txt\n"
				  "hrw-r--r-- 1000/1000         0 2026-11-12 06:04 top/hard link to top/a.txt\n"
				  "prw-r--r-- 0/0               0 1970-01-01 00:00 top/fifo\n"
				  "crw-r--r-- 0/0             1,3 1970-01-01 00:00 top/null\n", &l));
	CHECK (l.n == 9);
	CHECK (entry_is (&l, 0, 'd', "top/", NULL, 0));
	/* Only a link's name is split at an arrow. */
	CHECK (entry_is (&l, 1, '-', "top/we ird -> x", NULL, 1));
	CHECK (entry_is (&l, 2, '-', "top/new\\nline", NULL, 1));
	CHECK (entry_is (&l, 3, 'l', "top/link", "a.txt", 0));
	CHECK (entry_is (&l, 5, '-', "top/sub/big file.txt", NULL, 2000));
	CHECK (strcmp (l.v[5].date, "2026-11-12 06:04") == 0 && strcmp (l.v[5].mode, "-rw-r--r--") == 0);
	CHECK (entry_is (&l, 6, 'h', "top/hard", "top/a.txt", 0));
	CHECK (entry_is (&l, 7, '?', "top/fifo", NULL, 0));
	CHECK (entry_is (&l, 8, '?', "top/null", NULL, 0));
	archive_list_free (&l);

	/* BSD tar, as on macOS. */
	CHECK (archive_parse_tar ("drwxr-xr-x  0 1000   1000        0 Nov 12 06:04 top/\n"
				  "-rw-r--r--  0 1000   1000     2000 Nov 12 06:04 top/sub/big file.txt\n"
				  "lrwxrwxrwx  0 1000   1000        0 Nov 12 06:04 top/link -> a.txt\n"
				  "hrw-r--r--  0 0      0           0 Jan  1  1970 top/h link to ../../etc/passwd\n",
				  &l));
	CHECK (l.n == 4);
	CHECK (entry_is (&l, 1, '-', "top/sub/big file.txt", NULL, 2000));
	CHECK (strcmp (l.v[1].date, "Nov 12 06:04") == 0);
	CHECK (entry_is (&l, 2, 'l', "top/link", "a.txt", 0));
	CHECK (entry_is (&l, 3, 'h', "top/h", "../../etc/passwd", 0));
	archive_list_free (&l);

	/* A link whose name or target holds the arrow cannot be split. */
	CHECK (archive_parse_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 a -> b -> c\n", &l));
	CHECK (l.n == 1 && l.v[0].unsafe);
	archive_list_free (&l);

	CHECK (!archive_parse_tar ("tar: This does not look like a tar archive\n", &l));
	archive_list_free (&l);
	CHECK (!archive_parse_tar ("-rw-r--r-- 0/0 many 2026-11-12 06:04 a\n", &l));
	archive_list_free (&l);
}

static void
test_parse_zipinfo (void)
{
	ArchiveList l = empty;
	CHECK (archive_parse_zipinfo ("Archive:  /tmp/w[1].zip\n"
				      "Zip file size: 1566 bytes, number of entries: 5\n"
				      "drwxr-xr-x  3.0 unx        0 bx stor 20261112.060439 top/\n"
				      "-rw-r--r--  3.0 unx        1 tx stor 20261112.060439 top/new^Jline\n"
				      "lrwxrwxrwx  3.0 unx        5 bx stor 20261112.060439 top/link\n"
				      "-rw-r--r--  3.0 unx     2000 tx defN 20261112.060439 top/sub/big file.txt\n"
				      "?rw-------  2.0 unx        5 b- stor 20261112.063056 a\\..\\..\\x.txt\n"
				      "5 files, 2006 bytes uncompressed, 36 bytes compressed:  98.2%\n", &l));
	CHECK (l.n == 5);
	CHECK (entry_is (&l, 0, 'd', "top/", NULL, 0));
	CHECK (strcmp (l.v[0].date, "2026-11-12 06:04") == 0);
	CHECK (entry_is (&l, 1, '-', "top/new^Jline", NULL, 1));
	/* zipinfo does not say where links point. */
	CHECK (entry_is (&l, 2, 'l', "top/link", NULL, 5));
	CHECK (entry_is (&l, 3, '-', "top/sub/big file.txt", NULL, 2000));
	CHECK (entry_is (&l, 4, '-', "a\\..\\..\\x.txt", NULL, 5));
	archive_list_free (&l);

	CHECK (archive_parse_zipinfo ("Archive:  a.zip\nZip file size: 22 bytes, number of entries: 1\n"
				      "-rw-r--r--  3.0 unx        3 tx stor 20261112.060439 a\n1 file, 3 bytes uncompressed\n",
				      &l));
	CHECK (l.n == 1);
	archive_list_free (&l);
	CHECK (!archive_parse_zipinfo ("Archive:  a.zip\nsomething else\n", &l));
	archive_list_free (&l);
}

static void
test_parse_7z (void)
{
	ArchiveList l = empty;
	CHECK (archive_parse_7z ("\n7-Zip 25.01 (x64)\n\nListing archive: t.7z\n\n--\nPath = t.7z\nType = 7z\n\n"
				 "----------\n"
				 "Path = top\nSize = 0\nPacked Size = 0\nModified = 2026-11-12 06:04:39.7585002\n"
				 "Attributes = D drwxr-xr-x\nCRC = \n\n"
				 "Path = top/sub/big file.txt\nSize = 2000\nModified = 2026-11-12 06:04:39.7585002\n"
				 "Attributes = A -rw-r--r--\n\n"
				 "Path = top/l\nSize = 1\nPacked Size = \nModified = 2026-11-12 06:33:23.4249385\n"
				 "Attributes = A lrwxrwxrwx\n\n"
				 "Path = top/w\nFolder = -\nSize = 5\nModified = 2026-11-12 06:04:39\nAttributes = A\n"
				 "Symbolic Link = ../x\n\n"
				 "Path = ../evil\nSize = 4\nAttributes = A\n\n", &l));
	CHECK (l.n == 5);
	CHECK (entry_is (&l, 0, 'd', "top", NULL, 0));
	CHECK (strcmp (l.v[0].date, "2026-11-12 06:04") == 0);
	CHECK (entry_is (&l, 1, '-', "top/sub/big file.txt", NULL, 2000));
	CHECK (entry_is (&l, 2, 'l', "top/l", NULL, 1));
	CHECK (entry_is (&l, 3, 'l', "top/w", "../x", 5));
	CHECK (entry_is (&l, 4, '-', "../evil", NULL, 4));
	archive_list_free (&l);

	/* A line that is not `Key = value' could be part of a name. */
	CHECK (!archive_parse_7z ("----------\nPath = a\n../../b\nSize = 1\n\n", &l));
	archive_list_free (&l);
	CHECK (!archive_parse_7z ("Error: cannot open the file as archive\n", &l));
	archive_list_free (&l);
}

static void
test_names (void)
{
	CHECK (archive_name_safe ("a"));
	CHECK (archive_name_safe ("a/b/c.txt"));
	CHECK (archive_name_safe ("./a/b"));
	CHECK (archive_name_safe ("a..b/...c/.."  "x"));
	CHECK (archive_name_safe ("dir/"));
	CHECK (!archive_name_safe (""));
	CHECK (!archive_name_safe ("/etc/passwd"));
	CHECK (!archive_name_safe (".."));
	CHECK (!archive_name_safe ("../x"));
	CHECK (!archive_name_safe ("a/../../x"));
	CHECK (!archive_name_safe ("a/b/.."));
	CHECK (!archive_name_safe ("a\\..\\..\\x"));
	CHECK (!archive_name_safe ("..\\x"));

	CHECK (archive_link_safe ("a/l", "../x"));
	CHECK (archive_link_safe ("a/b/l", "../../x"));
	CHECK (archive_link_safe ("./a//l", ".."));
	CHECK (archive_link_safe ("l", "x/y/../z"));
	CHECK (archive_link_safe ("l", "."));
	CHECK (archive_link_safe ("l", NULL));
	CHECK (!archive_link_safe ("l", "../x"));
	CHECK (!archive_link_safe ("a/b/l", "../../../x"));
	CHECK (!archive_link_safe ("l", "x/../../y"));
	CHECK (!archive_link_safe ("a/l", "/etc"));
	CHECK (!archive_link_safe ("l", ""));
	CHECK (!archive_link_safe ("", "x"));
}

/* Check the listing `text' of GNU tar. */
static void
check_tar (const char *text, ArchiveList *l)
{
	archive_list_free (l);
	CHECK (archive_parse_tar (text, l));
	archive_check (l);
}

#define LINE(mode, size, name) mode " 0/0 " #size " 2026-11-12 06:04 " name "\n"

static void
test_top (void)
{
	ArchiveList l = empty;
	check_tar (LINE ("drwxr-xr-x", 0, "top/") LINE ("-rw-r--r--", 5, "top/a") LINE ("-rw-r--r--", 7, "top/b/c"),
		   &l);
	CHECK (l.top != NULL && strcmp (l.top, "top") == 0);
	CHECK (l.files == 2 && l.total == 12 && l.unsafe == 0);

	/* The top directory need not be listed, nor its name be bare. */
	check_tar (LINE ("-rw-r--r--", 1, "./top/a") LINE ("-rw-r--r--", 1, "top//b"), &l);
	CHECK (l.top != NULL && strcmp (l.top, "top") == 0);
	check_tar (LINE ("drwxr-xr-x", 0, "./") LINE ("drwxr-xr-x", 0, "./top/") LINE ("-rw-r--r--", 1, "./top/a"),
		   &l);
	CHECK (l.top != NULL && strcmp (l.top, "top") == 0);
	check_tar (LINE ("drwxr-xr-x", 0, "top/"), &l);
	CHECK (l.top != NULL && strcmp (l.top, "top") == 0);

	/* Anything beside it, and there is none. */
	check_tar (LINE ("-rw-r--r--", 1, "top/a") LINE ("-rw-r--r--", 1, "README"), &l);
	CHECK (l.top == NULL);
	check_tar (LINE ("-rw-r--r--", 1, "one/a") LINE ("-rw-r--r--", 1, "two/a"), &l);
	CHECK (l.top == NULL);
	check_tar (LINE ("-rw-r--r--", 1, "top/a") LINE ("-rw-r--r--", 1, "topx/a"), &l);
	CHECK (l.top == NULL);
	check_tar (LINE ("-rw-r--r--", 1, "file.txt"), &l);
	CHECK (l.top == NULL);
	/* A link to a directory is not one. */
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 top -> elsewhere\n", &l);
	CHECK (l.top == NULL);
	check_tar ("", &l);
	CHECK (l.top == NULL && l.n == 0);
	archive_list_free (&l);
}

static void
test_unsafe (void)
{
	ArchiveList l = empty;
	check_tar (LINE ("-rw-r--r--", 1, "ok") LINE ("-rw-r--r--", 1, "../escaped") LINE ("-rw-r--r--", 1, "/abs")
		   LINE ("-rw-r--r--", 1, "a/../../up"), &l);
	CHECK (l.unsafe == 3 && !l.v[0].unsafe && l.v[1].unsafe && l.v[2].unsafe && l.v[3].unsafe);

	/* Links out, and entries written through a link. */
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 lnk -> /etc\n"
		   "lrwxrwxrwx 0/0 0 2026-11-12 06:04 up -> ..\n"
		   "lrwxrwxrwx 0/0 0 2026-11-12 06:04 d/in -> ../x\n", &l);
	CHECK (l.unsafe == 2 && l.v[0].unsafe && l.v[1].unsafe && !l.v[2].unsafe);
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 link -> sub\n" LINE ("-rw-r--r--", 1, "link/x"), &l);
	CHECK (l.unsafe == 1 && l.v[1].unsafe);
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 link -> sub\n" LINE ("-rw-r--r--", 1, "./link//x"), &l);
	CHECK (l.unsafe == 1 && l.v[1].unsafe);

	/* Each link points inside by name, but one goes through another. */
	check_tar (LINE ("drwxr-xr-x", 0, "a/") LINE ("drwxr-xr-x", 0, "a/b/")
		   "lrwxrwxrwx 0/0 0 2026-11-12 06:04 a/b/d -> ..\n"
		   "lrwxrwxrwx 0/0 0 2026-11-12 06:04 a/l -> b/d/../..\n", &l);
	CHECK (l.unsafe == 1 && l.v[3].unsafe);
	/* A link to a link is no worse than the second. */
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 a -> b\n" "lrwxrwxrwx 0/0 0 2026-11-12 06:04 b -> c\n", &l);
	CHECK (l.unsafe == 0);

	/* A link out of the top directory, which alone is extracted. */
	check_tar (LINE ("drwxr-xr-x", 0, "top/") "lrwxrwxrwx 0/0 0 2026-11-12 06:04 top/d -> ..\n", &l);
	CHECK (l.top != NULL && l.unsafe == 1 && l.v[1].unsafe);
	check_tar (LINE ("drwxr-xr-x", 0, "top/") "lrwxrwxrwx 0/0 0 2026-11-12 06:04 top/s/d -> ../a\n", &l);
	CHECK (l.top != NULL && l.unsafe == 0);

	/* Hard links. */
	check_tar ("hrw-r--r-- 0/0 0 2026-11-12 06:04 h link to ../../etc/passwd\n"
		   "hrw-r--r-- 0/0 0 2026-11-12 06:04 i link to /etc/passwd\n"
		   LINE ("-rw-r--r--", 1, "a") "hrw-r--r-- 0/0 0 2026-11-12 06:04 j link to a\n", &l);
	CHECK (l.unsafe == 2 && l.v[0].unsafe && l.v[1].unsafe && !l.v[3].unsafe);
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 l -> /etc\n"
		   "hrw-r--r-- 0/0 0 2026-11-12 06:04 h link to l/passwd\n", &l);
	CHECK (l.v[1].unsafe);

	/* A name both a link and something else, which could be written
	   through the link. */
	check_tar ("lrwxrwxrwx 0/0 0 2026-11-12 06:04 a -> b\n" LINE ("-rw-r--r--", 1, "a"), &l);
	CHECK (l.unsafe == 2);
	check_tar (LINE ("-rw-r--r--", 1, "a") LINE ("-rw-r--r--", 2, "a"), &l);
	CHECK (l.unsafe == 0);

	/* Devices and the like. */
	check_tar (LINE ("prw-r--r--", 0, "fifo") "brw-r--r-- 0/0 8,0 2026-11-12 06:04 disk\n", &l);
	CHECK (l.unsafe == 2);

	/* zip and 7z listings that do not say where a link points: the
	   links are checked once extracted, but what they would let be
	   written through them is not. */
	archive_list_free (&l);
	CHECK (archive_parse_zipinfo ("lrwxrwxrwx  3.0 unx        5 bx stor 20261112.060439 top/link\n"
				      "-rw-r--r--  3.0 unx        1 tx stor 20261112.060439 top/link/x\n", &l));
	archive_check (&l);
	CHECK (l.unsafe == 1 && !l.v[0].unsafe && l.v[1].unsafe);
	archive_list_free (&l);
}

static void
test_limits (void)
{
	unsigned long long n;
	CHECK (archive_parse_size ("10000", &n) && n == 10000);
	CHECK (archive_parse_size ("512K", &n) && n == 512ULL << 10);
	CHECK (archive_parse_size ("1G", &n) && n == 1ULL << 30);
	CHECK (archive_parse_size ("1g", &n) && n == 1ULL << 30);
	CHECK (archive_parse_size ("2T", &n) && n == 2ULL << 40);
	CHECK (archive_parse_size ("0", &n) && n == 0);
	CHECK (!archive_parse_size ("", &n));
	CHECK (!archive_parse_size ("G", &n));
	CHECK (!archive_parse_size ("1GB", &n));
	CHECK (!archive_parse_size ("1.5G", &n));
	CHECK (!archive_parse_size ("-1", &n));
	CHECK (!archive_parse_size ("99999999999999999999", &n));
	CHECK (!archive_parse_size ("16777216T", &n));

	/* What a bomb lists is what is compared with the limits: its size,
	   which cannot overflow, and its entries. */
	ArchiveList l = empty;
	CHECK (archive_parse_zipinfo ("?rw-------  4.5 unx 10000000000000000000 b- defN 19800101.000000 zeros.bin\n"
				      "?rw-------  4.5 unx 10000000000000000000 b- defN 19800101.000000 more.bin\n"
				      "drwxr-xr-x  3.0 unx        0 bx stor 20261112.060439 d/\n", &l));
	archive_check (&l);
	CHECK (l.n == 3 && l.files == 2 && l.total == ULLONG_MAX && l.unsafe == 0);
	archive_list_free (&l);
	check_tar (LINE ("-rw-r--r--", 1153433600, "zeros.bin") LINE ("-rw-r--r--", 1024, "small"), &l);
	CHECK (l.total == 1153434624ULL && l.files == 2);
	CHECK (archive_parse_size ("1G", &n) && l.total > n);
	archive_list_free (&l);
}

int
main (void)
{
	test_types ();
	test_parse_tar ();
	test_parse_zipinfo ();
	test_parse_7z ();
	test_names ();
	test_top ();
	test_unsafe ();
	test_limits ();
	printf ("archive tests passed\n");
	return EXIT_SUCCESS;
}
