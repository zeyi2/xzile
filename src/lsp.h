/* Language Server Protocol client: what its parts share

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

/* The client is in three parts. lsp.c runs on the main thread, as the
   rest of the editor does: it follows buffers, runs the commands and
   draws the completion popup. lsp_worker.c runs a thread for each
   server, which owns the server process and its pipes and keeps a copy
   of each document it has open, and a thread that finds servers and
   project roots. lsp_json.c has what both use: JSON, positions and
   URIs, with no state.

   The main thread gives a server's thread jobs (LspJob), owned by the
   job: copies of text, never pointers into buffers. Threads give the
   main thread events (LspEvent), also owning all they hold, and wake
   it through a pipe. Each side holds a lock only to add to or take
   the list of the other; no lock is held while reading, writing or
   waiting. */

#ifndef LSP_H
#define LSP_H

#include <pthread.h>

/* Limits. */
#define LSP_MAX_DOC (8u << 20)		/* Larger buffers are not sent. */
#define LSP_MAX_PENDING (1u << 20)	/* Unsent change text, before a full resend. */
#define LSP_MAX_PENDING_CHANGES 4096
#define LSP_MAX_MESSAGE (64u << 20)	/* Larger messages are skipped. */
#define LSP_MAX_OUTPUT (64u << 20)	/* Unwritten bytes, before giving up. */
#define LSP_MAX_QUEUED (64u << 20)	/* Bytes of jobs a thread has not taken, */
#define LSP_MAX_JOBS 10000		/* and jobs, before giving up. */
#define LSP_MAX_ITEMS 200		/* Completion candidates kept. */
#define LSP_MAX_LOCATIONS 2000
#define LSP_MAX_EDITS 100000		/* Text edits in one rename. */
#define LSP_MAX_FIELD 240		/* Bytes of a label, a detail or a preview. */
#define LSP_DEBOUNCE_MS 30		/* Automatic completion waits this long. */
#define LSP_TIMEOUT_MS 10000		/* For any request. */

/*--------------------------------------------------------------------------
 * JSON (lsp_json.c).
 *--------------------------------------------------------------------------*/

enum JsonType { JSON_NULL, JSON_BOOL, JSON_NUMBER, JSON_STRING, JSON_ARRAY, JSON_OBJECT };

typedef struct Json Json;
struct Json {
	enum JsonType type;
	bool b;
	double num;
	char *str;		/* A string, NUL-terminated; `len' bytes. */
	size_t len;
	Json **items;		/* Array elements or object values; `n' of them. */
	char **keys;		/* Object keys. */
	size_t n;
};

/* Parse `len' bytes; NULL, with a static message in `*err', if they are
   not one JSON value, or are nested too deeply. */
Json *json_parse (const char *s, size_t len, const char **err);
void json_free (Json *j);
/* The member `key' of an object, or NULL. */
Json *json_get (const Json *obj, const char *key);
/* A string's text, or NULL if `j' is not a string. */
const char *json_string (const Json *j);
/* An integral number. */
bool json_long (const Json *j, long *out);
bool json_true (const Json *j);
/* Append `s' as a JSON string. Bytes that are not UTF-8 become U+FFFD,
   which, like such a byte, is one UTF-16 code unit. */
void json_add_string (StrBuf *sb, const char *s, size_t len);

/*--------------------------------------------------------------------------
 * Positions (lsp_json.c). LSP positions are lines and UTF-16 code
   units; lines end at "\n", "\r\n" or "\r".
 *--------------------------------------------------------------------------*/

/* A place known in some text, to start the next search from. */
typedef struct {
	size_t off, line;
} LspLineCache;

/* Keep a cache right when the text is to change at `off' and after:
   move it to a line that starts before. */
void lsp_line_cache_edit (const char *s, LspLineCache *c, size_t off);
/* The start of line `line' of `s', or false if it has fewer lines. */
bool lsp_line_start (const char *s, size_t len, size_t line, LspLineCache *c, size_t *out);
/* The line and UTF-16 column of byte `off'. */
void lsp_offset_to_pos (const char *s, size_t len, size_t off, LspLineCache *c, long *line, long *col);
/* The byte at line `line', UTF-16 column `col'. A column past the end
   of the line is its end, as the protocol says; false for a line past
   the end of the text, or a column in the middle of a character. */
bool lsp_pos_to_offset (const char *s, size_t len, long line, long col, LspLineCache *c, size_t *out);
/* UTF-16 code units in `len' bytes of UTF-8; each byte that is not
   part of a character is one. */
size_t lsp_utf16_len (const char *s, size_t len);

/* "file://" URIs, percent-encoded. lsp_uri_to_path returns NULL for
   any other scheme, a host other than localhost, or a bad escape. */
char *lsp_uri_from_path (const char *path);
char *lsp_uri_to_path (const char *uri);

/* Whether byte `c' may be in an identifier, for completion. */
bool lsp_word_byte (unsigned char c);

/* Snippet syntax ($1, ${2:text}, \$) removed from `s', for servers
   that send snippets though told not to. */
char *lsp_snippet_text (const char *s);

/*--------------------------------------------------------------------------
 * Jobs and events.
 *--------------------------------------------------------------------------*/

enum LspJobKind {
	JOB_OPEN,
	JOB_CHANGE,
	JOB_SAVE,
	JOB_CLOSE,
	JOB_COMPLETION,
	JOB_DEFINITION,
	JOB_REFERENCES,
	JOB_RENAME,
	JOB_CANCEL,
	JOB_SHUTDOWN,
};

/* A change: `del' bytes at `off' replaced by `len' bytes of `text'. */
typedef struct {
	size_t off, del, len;
	char *text;
} LspChange;

typedef struct LspJob LspJob;
struct LspJob {
	LspJob *next;
	enum LspJobKind kind;
	unsigned doc;		/* The document's id. */
	char *uri, *path, *language;	/* JOB_OPEN. */
	char *text;		/* JOB_OPEN, or JOB_CHANGE with `full': all the text. */
	size_t len;
	bool full;
	LspChange *changes;	/* JOB_CHANGE. */
	size_t nchanges;
	long version;		/* JOB_OPEN, JOB_CHANGE: the document version. */
	unsigned long edits;	/* The editor's count of the document's changes. */
	size_t offset;		/* Requests: point, in bytes. */
	unsigned long token;	/* Requests, JOB_CANCEL: which request. */
	char *name;		/* JOB_RENAME: the new name; JOB_COMPLETION:
				   the trigger character, or NULL. */
	int delay;		/* JOB_COMPLETION: ms to wait for a newer one. */
};

void lsp_job_free (LspJob *j);

enum LspEventKind {
	EV_DISCOVERED,		/* The server and root for a document. */
	EV_READY,		/* A server has initialized. */
	EV_EXITED,		/* A server's thread is done. */
	EV_COMPLETION,
	EV_LOCATIONS,
	EV_RENAME,
	EV_ERROR,		/* A request failed. */
};

/* Text replacing bytes [start, end) of a document. */
typedef struct {
	size_t start, end;
	char *text;
} LspByteEdit;

typedef struct {
	char *label, *detail, *filter, *sort;
	char *text;		/* What is inserted. */
	int kind;		/* CompletionItemKind, or 0. */
	bool has_range;		/* Replaces [start, end), not the word typed. */
	size_t start, end;
	LspByteEdit *extra;	/* additionalTextEdits. */
	size_t nextra;
} LspItem;

typedef struct {
	char *path, *real;	/* `real' has links resolved, or is NULL. */
	long line, col;		/* UTF-16 column. */
	char *preview;		/* The line, trimmed and cut short. */
} LspLocation;

/* An edit by position, as a WorkspaceEdit has it. */
typedef struct {
	long line, col, end_line, end_col;
	char *text;
} LspRangeEdit;

typedef struct {
	char *path, *real;
	long version;		/* -1 if the server gave none. */
	LspRangeEdit *edits;
	size_t nedits;
} LspFileEdit;

typedef struct LspServer LspServer;

typedef struct LspEvent LspEvent;
struct LspEvent {
	LspEvent *next;
	enum LspEventKind kind;
	LspServer *srv;
	unsigned doc;
	unsigned long token, edits;
	size_t offset;
	enum LspJobKind request;	/* EV_ERROR: what failed. */
	char *message;		/* EV_ERROR; EV_EXITED, if it was not asked to. */
	char *exe, *root, *real;	/* EV_DISCOVERED; `exe' NULL if none. */
	char *triggers;		/* EV_READY: completion trigger characters. */
	LspItem *items;		/* EV_COMPLETION. */
	size_t nitems;
	bool incomplete;
	LspLocation *locs;	/* EV_LOCATIONS. */
	size_t nlocs;
	LspFileEdit *files;	/* EV_RENAME. */
	size_t nfiles;
};

LspEvent *lsp_event_new (enum LspEventKind kind, LspServer *srv);
void lsp_event_free (LspEvent *ev);
/* Give an event to the main thread. Thread-safe. */
void lsp_post_event (LspEvent *ev);

/*--------------------------------------------------------------------------
 * Servers (lsp_worker.c).
 *--------------------------------------------------------------------------*/

struct LspServer {
	/* Set before the thread starts; then only read. */
	char *exe;		/* The program, found on PATH. */
	char *name;		/* As the user knows it, e.g. "clangd". */
	char *root;		/* The project root, or NULL for single files. */
	const char *const *args;	/* Arguments after the program. */
	char *key;		/* Program and root. */
	long timeout_ms;	/* For each request. */

	pthread_t thread;
	int wake[2];		/* Written to give the thread jobs. */
	pthread_mutex_t lock;	/* For what follows, to `pid'. */
	LspJob *jobs, **jobs_tail;
	size_t queued, njobs;	/* Bytes and count of `jobs'. */
	unsigned long batch;	/* Counts the times the thread took them. */
	pid_t pid;		/* The server process, or 0. */

	/* The main thread's own. */
	LspServer *next;
	bool ready;
	bool dying;		/* Asked to shut down. */
	bool exited;
	char *triggers;
};

/* Start the thread of `srv', which starts the server. */
bool lsp_server_start (LspServer *srv);
/* A change posted, while it may not have been taken yet. */
typedef struct {
	LspJob *job;
	unsigned long batch;
} LspJobRef;

/* Give it a job, which it then owns. `last', if not NULL, is the
   document's: a change with all the text takes the place of the change
   in `*last', if the thread has not taken that yet; otherwise a change
   is remembered there, and any other job forgets it. Requests may be
   posted without `last': those between a change and the text that
   replaces it are stale, and their answers dropped. False, with the
   job freed, if the thread has not taken LSP_MAX_JOBS jobs, or if the
   job would take the bytes not taken past LSP_MAX_QUEUED (even when it
   replaces a change), as when the thread is stuck: changes cannot be
   dropped, so the caller is then to stop the server. A shutdown, a
   close or a cancel is always taken. */
bool lsp_server_post (LspServer *srv, LspJob *job, LspJobRef *last);
/* Whether the thread has much text it has not taken: changes are then
   better sent as all the text, which replaces what is waiting. */
bool lsp_server_behind (LspServer *srv);
/* Take the jobs posted, for the thread. */
LspJob *lsp_server_take (LspServer *srv);
/* The server process, to kill when the editor exits. */
pid_t lsp_server_pid (LspServer *srv);

/* Find the program `program' on `path_env', the project root of `path'
   (a directory holding .git, a directory or a file) and where `path'
   really is, on another thread; the answer is an EV_DISCOVERED for
   `doc'. */
void lsp_discover (unsigned doc, const char *path, const char *program, const char *path_env);

#endif
