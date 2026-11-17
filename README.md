
# XZile

<p align="center">
  <img src="pic/peace.jpg" alt="XZile" />
</p>

<p align="center"><em>The soul is the witness.</em></p>

XZile is a fork of [GNU Zile](https://www.gnu.org/s/zile/) with additional features. It remains a small, fast, lightweight Emacs clone for the terminal.

The file **README** in this directory contains the original GNU Zile readme.

---

## Build and install

XZile is written in C99 against POSIX.1-2008, and its only dependency is the
C library: it needs no curses, GLib or other libraries, and no configure step.
It builds on macOS and Linux with any C compiler and POSIX `make`:

```bash
make
make check
make install
```

`make install` honours the usual `prefix` and `DESTDIR` variables, e.g.
`make prefix=$HOME/.local install`; `CC` and `CFLAGS` can be overridden
the same way.

The installed binary is **xzile**, and the user init file is **~/.xzile**
(see `man xzile` and the installed `dotzile.sample` for details).

---

## Graphical version

`xzile-gui` is the same editor in its own window, for Linux and macOS:
anti-aliased fonts, truecolor themes, a modern status bar, mouse
support and the system clipboard. It is also plain C, and needs SDL2
(2.0.18 or later), SDL2_ttf, SDL2_image, poppler-glib and cairo.
Linux also needs WebKitGTK for HTML previews; macOS uses the system's
WebKit:

```bash
# Debian/Ubuntu: sudo apt install pkg-config libsdl2-dev libsdl2-ttf-dev libsdl2-image-dev libpoppler-glib-dev libcairo2-dev libwebkit2gtk-4.1-dev
# Fedora:        sudo dnf install pkgconf-pkg-config SDL2-devel SDL2_ttf-devel SDL2_image-devel poppler-glib-devel cairo-devel webkit2gtk4.1-devel
# macOS:         brew install sdl2 sdl2_ttf sdl2_image poppler cairo pkg-config
make gui            # builds the GUI with all previews, and the HTML preview helper
make install-gui    # installs the GUI, its HTML preview helper and desktop entry
make app            # macOS: builds XZile.app (with the helper), to drag to Applications
make check-gui      # Linux: tests the GUI's keyboard, input method and mouse handling
```

What the window adds to the terminal editor:

- Themes `xzile-dark` (the default) and `xzile-light`; switch with
  `M-x load-theme`. The `cursor` face sets the cursor colour.
- Click to move point and select a window, drag to select, and scroll
  the window under the pointer with the wheel or a touchpad, in the
  direction the system scrolls ("natural" scrolling included). On a
  Mac's trackpad the text scrolls a line at a time, rather than three
  a notch, so it follows the fingers; a mostly sideways swipe does
  not scroll it.
- Click a `FILE:LINE[:COL]` reference in a terminal or `*compilation*`
  to visit that place in the window on the left (a sole window is
  split side by side for it), or a name in Dired to visit that file
  there or list that directory in place. This works in `xzile` too.
  References are underlined in the `link` face; under the pointer, a
  reference or name is shown in the `link-hover` face with a tooltip
  (the `tooltip` face) naming the file, the place and what a click
  does. No links are shown while a program in the terminal reads the
  mouse.
- Drag over a terminal in char mode to select text on its screen, in
  the `region` face: the release copies it to the kill ring and the
  clipboard, and `M-w` (⌘C) copies it again. This works in `xzile`
  too, unless the program in the terminal reads the mouse.
- Drag a status bar, or the border between side-by-side windows, to
  resize them.
- Kills and yanks use the system clipboard; middle-click pastes.
- Command (macOS) or Super shortcuts: ⌘C copy, ⌘X cut, ⌘V paste,
  ⌘Z undo, ⌘S save, ⌘O open, ⌘F search, ⌘A select all, ⌘W close
  window, ⌘Q quit, and ⌘= ⌘- ⌘0 (or Ctrl or ⌘ and the wheel, or a
  pinch) to zoom, a font size a notch. Whether the wheel zooms is
  settled when it starts turning, so pressing or letting go of Ctrl
  or ⌘ while it turns, or while a touchpad's scroll coasts, stops it
  rather than switching between scrolling and zooming. A pinch on a
  Mac's trackpad is the one macOS recognises, so a two-finger scroll
  never zooms; on a touch screen two fingers zoom once they have
  spread or closed more than they moved together. The wheel does
  nothing during a pinch. SDL2 does not report a Linux touchpad's
  pinch, so use Ctrl and two fingers there.
- Option/Alt is Meta, as in a terminal.

The font is the best monospace font installed (JetBrains Mono, Fira
Code, SF Mono, Menlo, DejaVu Sans Mono, ...). Choose another in
`~/.xzile`:

```lisp
(setq gui-font "Fira Code")   ; a family, or a font file
(setq gui-font-size 15)
```

### Image, PDF and HTML previews

`make gui` includes image, PDF and HTML previews. The terminal `xzile`
still needs only the C library. The modes live in
`modes/`: `image.c`, `pdf.c` and `html.c`, with what images and PDFs
share in `preview.c`, and decoding in `image_decode.c` and
`pdf_render.c`.

Visiting a PNG, JPEG, GIF, WebP, TIFF, BMP or PDF file shows it as a
preview, in a buffer that has no text and cannot be saved, so that the
file cannot be overwritten by mistake. Set `preview-binary-files` to
nil to visit such files as text. `M-x image-mode` and `M-x pdf-mode`
show the visited file as a preview; `C-c C-c` switches a text file,
such as an SVG, between its preview and its text. In a preview:

- `+` `-` zoom, `0` resets, `1` shows actual size, `W` `H` `P` fit
  the width, height or page; Ctrl and the wheel, or a pinch, zoom at
  the pointer.
- The arrows (or `C-f` `C-b` `C-n` `C-p`), the wheel and dragging move
  around. Shift and the wheel move sideways.
- In a PDF, `n` `p` (PageDown, PageUp) turn pages, `SPC` and `DEL`
  scroll a screen at a time onto the next or previous page, `M-<` `M->`
  go to the first and last page and `M-g g` to any.
- `g` reloads, `i` describes the preview, `q` quits. A preview also
  reloads when its file changes on disk.

Images and PDF pages are decoded on the CPU, in two background
threads, so that the editor keeps responding while a large file
loads. The results become textures, which the renderer scales and
moves when you zoom and pan, without decoding again. The renderer is
SDL's GPU-accelerated one when the system provides it, otherwise its
software renderer; `i` says which. PDF pages are rendered only when
shown or about to be (one page either side), at the size shown.
The texture cache has a soft limit of 256 MiB: beyond it, textures not
on screen are freed, least recently shown first. Textures on screen are
kept, so with several large images or pages visible at once the total
can go past the limit, by up to about 128 MiB per image and 48 MiB per
PDF page shown. Very large images are shown at reduced resolution or,
beyond 128 megapixels, not at all. A PDF page that fails to render
shows why in its window and is not tried again until you reload. The size is
read from the file's header before anything is decoded; an image whose
header does not give it (a TIFF without its dimensions, an SVG sized
in percent) is not shown, nor is a format other than those above.

HTML files are edited as text in `html-mode`. `C-c C-v`
(`html-preview`) shows the file rendered by a browser engine, in a
window of its own, the helper `xzile-html-preview`: WebKitGTK on
Linux, and a native Cocoa window with WKWebView on macOS. It runs
pages with JavaScript, loads images, styles and scripts relative to
the file, and reloads when the file is saved (also when an editor
saves by renaming a new file over it). `C-c C-v` again reloads it and
brings it forward, `C-c C-k` closes it, and it closes with its buffer
or the editor. `make gui` builds the helper and `make install-gui`
installs it alongside the editor; `make app` puts it in
`XZile.app/Contents/MacOS`, beside `xzile-gui`. The editor looks for
`html-preview-program` next to itself first, then on `PATH`.

In the window, F5 or Ctrl+R (Linux), Command-R (macOS) reload;
Ctrl or Command with `+` `-` `0` zoom; Alt+Left and Alt+Right, or
Command-`[` and Command-`]`, go back and forward; Alt+Home or
Command-Shift-H return to the file; Ctrl+W or Command-W close it. On
macOS, links and new windows open in the preview window itself, and
links to other kinds of address (`mailto:`, ...) are refused: the
helper never hands anything to the browser. There, pages can read
only files in the HTML file's directory and below it.

Without the helper, `html-preview` on Linux opens the file with
`xdg-open`; on macOS it reports that the helper is missing and how to
build it. Set `html-preview-gpu` to nil if the Linux helper draws
badly with your graphics driver; it then draws on the CPU. The
variable has no effect on macOS.

### Markdown

Files ending in `.md`, `.markdown` or `.mdown` (in any case, local or
remote) are visited in `markdown-mode` (`M-x markdown-mode` selects it
in any buffer), in `xzile` and the window alike. The buffer stays the
Markdown source: what is saved, searched, killed and undone is the
text as typed. Only the drawing changes. The line point is on, and
every line of a highlighted region, is drawn as source; the other lines
are drawn rendered, with their markup hidden:

- ATX (`#`) and setext headings in the `markdown-header-face-1` to `-6`
  faces; `**strong**`, `*emphasis*`, `_emphasis_` and `~~strike~~`
  (by CommonMark's delimiter rules), `` `code spans` ``, `[links](url)`
  and `<autolinks>` (the link text alone), and backslash escapes.
- Block quotes, bullet and ordered lists, task boxes `[ ]` and `[x]`,
  thematic breaks across the window, fenced (backticks or tildes, of
  any length) and indented code blocks, and pipe tables. Where the
  locale can show them, bullets, quote bars, task boxes, table borders
  and rules are drawn as `•` `│` `☐` `☑` `─`.

A click, or a drag, on a rendered line puts point on the character
under the pointer, as the line was drawn, even though the line is then
drawn as source; so does a click past hidden markup or wide (CJK)
characters. Moving point, a search or a region shows the source of the
lines it reaches. Lines are not wrapped: a long line scrolls sideways
as in other buffers. The faces (`markdown-bold-face`,
`markdown-inline-code-face`, `markdown-link-face`,
`markdown-markup-face`, `markdown-table-face` and the rest) are
defined in every theme, the same in both frontends, and can be changed
with `set-face-attribute`, for instance
`(set-face-attribute "markdown-bold-face" :fg "#ffcc66")`.

| Key | Command | |
|-----|---------|-|
| `C-c C-v` | `markdown-toggle-source` | show all of the buffer as highlighted source, or rendered again |
| `C-c C-a` | `markdown-table-align` | align the table point is in |
| `C-c C-s b` | `markdown-insert-bold` | wrap the region in `**`, or unwrap it |
| `C-c C-s i` | `markdown-insert-italic` | wrap the region in `*`, or unwrap it |
| `C-c C-s c` | `markdown-insert-code` | make the region a code span, or plain again |
| `C-c C-x C-x` | `markdown-toggle-task` | check or uncheck the task box on point's line |

With no region, the wrapping commands insert an empty pair with point
inside. `C-c C-a` works on a pipe table: a header row, a delimiter row
such as `|:--|:-:|--:|`, and the rows after it, with or without outer
pipes. It pads every cell to its column's width, aligned as the
delimiter row says (keeping its colons), counts CJK and other wide
characters as two columns whatever the locale, treats `\|` and pipes in
code spans as text, gives short rows empty cells, and keeps any cells
beyond the header's. Point stays at the same place in the same cell.
The change is a single undo; on a table aligned already it changes
nothing. It refuses read-only buffers, tables in code blocks, and lines
with pipes that are not a table.

The rendering is a scoped subset of CommonMark and GitHub's tables,
parsed a line at a time (with what the lines before need to say, such
as an open code fence, cached as for syntax highlighting). Not
recognised, and so shown as source: images (drawn in the link face),
reference links and footnotes, HTML, entities, hard line breaks, and
emphasis or code spans that span lines. Lazy continuation lines of
quotes are drawn as paragraphs. Rendered table cells keep the
width they have in the source, so a table is drawn aligned once
`C-c C-a` has aligned its text. Nothing is rendered in a browser and
there is no separate preview buffer.

### Archives

Visiting a `.tar`, `.tar.gz` or `.tgz`, `.tar.bz2`, `.tar.xz`,
`.tar.zst` or `.zip` file (and `.7z` or `.rar` where `7z` is
installed) lists it in a read-only buffer in Archive mode, in `xzile`
and the window alike: each entry's mode, size, date and name, after a
line with the number of files, their total size and where `Z` would
extract them. The listing comes from the system's `tar`, `unzip -Z` or
`7z`, run without a shell. If the tool is not installed, the file is
visited as it is; so is one the tool cannot read, with its error.

| Key | Command | |
|-----|---------|-|
| `Z` | `archive-extract` | extract the archive beside it |
| `g` | `archive-revert` | list it again |
| `n` `p` | `next-line`, `previous-line` | move |
| `q` | `quit-window` | bury the buffer |

In Dired, `Z` extracts the archives marked or at point, and `c`
(`archive-compress`) makes an archive of the files marked or at point,
asking for its name, `NAME.tar.gz` by default. The suffix says what
kind: `.zip`, `.tar`, `.tar.gz`, `.tgz`, `.tar.bz2`, `.tar.xz`,
`.tar.zst` or `.7z`. Elsewhere, `M-x archive-compress` asks for the
file first. An archive is written beside its name and renamed into
place once complete; replacing an existing file is asked about first.
Links are stored as links, and names such as `-n` or `a*` are given
to the tools as names, not options or patterns.

Extracting is careful of what an archive may hold:

- An archive whose entries are all in one directory is extracted as
  that directory; any other, into a new directory named after the
  archive (`notes.tar.gz` into `notes/`). Nothing is overwritten: when
  the name is taken, `-2`, `-3`... is added to it.
- An archive is refused whole if its listing has an absolute name, a
  `..`, a link pointing outside (or out of the one directory), an
  entry that would be written through a link, a hard link to
  something outside, or a device or FIFO. The listing marks these `!`.
- An archive whose listed sizes add up to more than `archive-max-size`
  (`1G`), or of more entries than `archive-max-entries` (10000), is
  extracted only if you answer `yes`. Set either to nil for no limit.
- It is extracted into a private directory beside the archive, checked
  again before it is renamed into place: links must point inside,
  through no other link, files may not be hard links to files outside,
  and they may not add up to more than was listed. If anything is
  wrong, nothing is left. Owners are not restored, modes follow your
  umask, and variables that change what the tools do (`TAR_OPTIONS`,
  `UNZIP`, `ZIPOPT` and the like) are cleared for them.

Single members cannot be viewed or extracted, nor archives changed in
place, and remote archives are visited as files. zip and 7z listings
do not say where links point, so those links are checked once
extracted. A `.rar` needs a 7-Zip that reads RAR, and cannot be made.

### Amp tasks

`M-x amp-tasks` lists your [Amp](https://ampcode.com) threads in a
read-only buffer, `*Amp Tasks*`, laid out as the sidebar of the Amp
app: Puck conversations first under a Puck section, then under a
Spaces line, a space for each project, by name, with its count of
threads, and in it the project's threads, newest first, each with its
live status, age and title. It is a workbench for many threads at
once: open each in its Amp TUI beside the list, and come back to the
list to see which are working.

```
  Amp tasks: 55 threads, 1 working, 1 idle, 1 Puck (live)
  RET opens, TAB folds, a archives, A archived, P Puck, q quits

  ▾ Puck ────────────────────────────────────────────────────────────── 1
    idle     12m  Weekly triage & cross-repo notes                      1
  Spaces ───────────────────────────────────────────────────────────── 4
  ▸ CTIT ───────────────────────────────────────────────────────────── 8
  ▾ llvm-project ──────────────────────────────────────────────────── 31
    offline  4h   P extension miscompilation hunt                      2
    offline  6h   RISC-V frame sizing                                  3
>   idle     6h   Review RV32 P widening shift fix for regressions     4
    unknown  2d   GlobalISel memset expansion                          5
  ▾ xzile ──────────────────────────────────────────────────────────── 2
    working  17m  XZile Amp tasks mode                                 6
    offline  2h   Exile Amp Mode features                              7
  ▸ No project ─────────────────────────────────────────────────────── 1
```

| Key | Command | |
|-----|---------|-|
| `RET` `o` | `amp-tasks-open` | open the thread in its TUI in another window, and select it; on a space, fold or unfold it |
| `C-o` | `amp-tasks-display` | open the thread, staying in the list |
| `1` ... `9` | `amp-tasks-open-number` | open the thread numbered so at the right |
| `P` | `amp-tasks-puck` | open the newest Puck thread in its TUI, or start Puck with `amp -m puck` |
| `TAB` `SPC` `c` | `amp-tasks-toggle` | fold or unfold a parent thread's children; on a leaf, fold its space; on a space, toggle it; on the Spaces line, toggle all spaces |
| `a` | `amp-tasks-archive` | archive the thread at point (or of the current Amp terminal buffer), or unarchive it if archived |
| `u` | `amp-tasks-unarchive` | unarchive the thread at point (or of the current Amp terminal buffer) |
| `A` | `amp-tasks-archived` | toggle showing archived threads in the list |
| `n` `p` | `amp-tasks-next`, `amp-tasks-previous` | move to the next or previous thread or space |
| `/` | `amp-tasks-filter` | show one space (RET picks the one at point), or all |
| `g` | `amp-tasks-refresh` | list the threads again |
| `+` | `amp-tasks-more` | list 100 older threads |
| `w` | `amp-tasks-copy-id` | copy the thread's ID |
| `f` | `amp-tasks-find-file` | list the thread's working directory in Dired, in its Orb if it runs in one |
| `v` | `amp-tasks-magit` | show the Git status of the thread's working directory, in its Orb if it runs in one |
| `N` | `amp-new-thread` | open the New thread dialog (mode dial, fuzzy project picker, Local/Orb, multi-line message box; `RET` inserts a newline in Message, `C-c C-c` or `M-RET` starts the thread, `C-x C-d` dictates into Message) |
| `m` | `amp-mode-dial` | choose the default Amp mode on the rotary dial |
| `q` | `quit-window` | bury the buffer |

The first nine threads shown are numbered at the right edge, and the
numbers follow what is shown as spaces are folded. A folded space
(`▸`) shows only its line; the spaces folded stay so as the list
changes and when it is listed again. In a window too narrow for a
title, the title is cut short with `…` so that the number stays in
sight; the list is laid out again as its window's width changes. The
threads with no known project are under `No project`, last. Children
are indented beneath their parent, with siblings newest first. `TAB`
on a parent (or clicking its arrow) folds its descendants without
folding the project; this state survives refreshes. A child whose
parent is not loaded, or is hidden by the archive filter, stays visible
at the top level.

A click on a title opens the thread too. The thread opens in a terminal
buffer, `*amp: TITLE*`, running `amp threads continue ID` on a
pseudo-terminal (on a pipe Amp would run in execute mode), in the
directory the thread was started in if it is on this machine; `P`
opens the newest Puck thread, or starts `amp -m puck` in `*amp: Puck*`.
Each thread has one such terminal: opening it again, from the list or
with `M-x amp-tasks`, goes back to it while Amp runs there, and starts
Amp again in the same buffer once it has exited. `>` marks the threads
whose terminal is running. The terminal is shown in a window showing
another thread already, else in another window; a sole window is
split, side by side if it is 140 columns wide or more. `C-x o` comes
back to the list.

`a` (`amp-tasks-archive`) archives the thread at point with `amp
threads archive`, or unarchives an archived thread with `amp threads
archive --unarchive` (`u`, `amp-tasks-unarchive`, always unarchives);
both also work from inside a thread's terminal buffer. `A`
(`amp-tasks-archived`) toggles showing archived threads, listing them
with `amp threads list --json --include-archived` and marking them
`archived`.

Everything comes from the Amp CLI's JSON output, `amp-program`
(`amp`): the threads from `amp threads list --json`, a hundred at a
time, and their status and project names from one `amp top
--stream-jsonl`, started with the list and kept running while it
lives, whose snapshots are merged into it by thread ID as they come.
Point stays on its thread as the list changes, or goes to its space if
the space is folded. A thread `amp top` does not report is shown as
`unknown`. Project IDs from `amp threads export ID` are resolved with
`amp projects list --json`; direct children come from `amp threads
search parent:ID --json`. These read-only requests run sequentially
in the background, so the initial list fills in progressively. They
are cached while the buffer lives; `g` fetches them again. The header
shows when details are loading or a request failed. A shared working
directory never implies a shared project (orbs commonly use the same
path). If `amp top` stops, the header says why, and `g`
starts it again.

The list does not yet show the Amp app's per-thread summary line.

`amp top --stream-jsonl` is experimental: a line that is not a
snapshot is ignored.

#### Threads in an Orb

A thread started in an Orb (an Amp sandbox) works on files there, not
here. `f` and `v` on such a thread open its working directory in the
Orb, in Dired or Magit, with nothing to set up: XZile asks `amp
threads export ID` where the thread runs (once a session), and reaches
the Orb as an `ssh:` host named by the thread ID, `ssh:T-…:/dir`. Its
files are opened, edited and saved there directly, and Magit's status,
diff, stage, unstage and commit run git there, as for any remote file.

The connection goes through the thread's Amp portal with your Amp
login, as the Amp app's does: ssh runs `xzile-orb-tunnel`
(`amp-orb-tunnel-program`, built with XZile) as its ProxyCommand, which
gets a single-use login with `amp portal login-url`, opens a WebSocket
to the portal of the Orb's port 8081, which the Orb joins to its ssh
server, and carries ssh over it. It needs OpenSSL (not macOS's LibreSSL): Homebrew's `openssl@3` is used if installed, else `openssl` on PATH. ssh logs in
as `amp-orb-user` (`user`), with no key or password, as the Orb allows;
the Orb's host key is not checked, since it changes with each Orb and
the portal's TLS stands for it. If the login fails, the message says
what the tunnel was told.

An Orb pauses a few minutes after Amp and you stop using it, and its
portal then refuses the WebSocket. The tunnel wakes it, as opening the
portal in a browser does: it waits the 5 seconds the portal ignores
page loads for after a refused WebSocket, asks for the portal's page,
and tries the WebSocket again, more slowly each time, until it is let
in. The echo area says `Orb T-…: the Orb is paused; waking it...`
meanwhile (`C-g` cancels), and the connection waits up to
`amp-orb-wake-timeout` (120) seconds for it beyond `remote-timeout`,
then fails saying that the Orb did not wake. The checks that buffers
follow their files with never wake an Orb: a paused Orb's files do
not change, and the checks would keep it awake, and billed, while the
buffers are open. They start again with the next command that wakes
it.

While `global-auto-revert-mode` is on, the files of an Orb open in
buffers are checked every two seconds, in one ssh command, so you see
what Amp changes: a buffer with no unsaved changes follows its file;
one with unsaved changes is kept, and a message says once that the file
changed. Saving it then asks before replacing Amp's version, as for any
remote file that changed since it was read.

Threads on this machine are unchanged: `f` and `v` open their directory
here, if it is here.

### Speech input

`C-x C-d` (`speech-input`) turns speech into text, in `xzile` and the
window alike: type it, speak, and type it again. What was said is
inserted where point was when you started, in the buffer you started
in, as one change that `C-x u` undoes. `C-g` (or `M-x speech-cancel`)
cancels, and nothing is inserted. Chinese, English and a mix of the
two are understood; other languages are not tried, as a short phrase
is easily taken for another language.

While you speak, a panel above the bottom status line shows the
microphone's level as a moving waveform: block characters in the
terminal, smooth bars in the window. It then shows whether the model
is still loading or the speech is being transcribed. You can go on
editing all the while; the text still goes to its place. If that
buffer has been killed or made read-only, nothing is inserted and the
text is put in the kill ring instead. A recording stops by itself
after 5 minutes. A recording too quiet to hold speech inserts nothing,
nor does audio that whisper itself takes for no speech; any text it
does recognise is kept, however short. The text is inserted only once
the helper has finished successfully: if it fails or crashes, nothing
is. On a narrow or short screen the panel becomes one line.

In a terminal buffer (`M-x shell`, `M-x term`) in char mode, the text
is sent to the terminal's input, as if you had pasted it: in a
bracketed paste if the program reading it (the shell, or a full-screen
program such as an editor) asked for one. It is input to the terminal,
not a change to the buffer, so `C-x u` does not undo it. Nothing is
sent after it, not even a newline: check the text and press `RET`
yourself. Control characters in it are sent as spaces. It goes to the
same terminal session (the program the terminal was started with)
even if you switch to another buffer meanwhile, and the buffer you are
in stays current. Programs started inside that session are not
tracked: if an editor run from the shell exits meanwhile, the text
goes to whatever then reads the terminal, such as the shell. If the
session has ended, or a new one has been started in its buffer, or
the terminal has been switched to line mode or killed, nothing is
sent and the text is put in the kill ring. The scrollback of a terminal in line mode is
read-only, so `C-x C-d` refuses it. While the panel is shown, `C-g`
cancels speech input rather than going to the program; otherwise
`C-g` goes to the program as usual.

Recognition is done on your machine by whisper.cpp, with one model,
whisper large-v3-turbo (1.6 GB, multilingual). On an Apple Silicon Mac
it runs on the GPU with Metal; elsewhere on the CPU, which is much
slower. The work is done by the helper `xzile-speech`, so the editor
itself still needs only the C library:

```bash
make speech            # fetches and builds whisper.cpp, then src/xzile-speech
make install-speech    # installs it beside xzile
make speech app        # macOS: XZile.app with the helper inside it
make check-speech      # real recognition tests, once the model is downloaded
make clean-speech      # removes the whisper.cpp build in build/speech
```

`make speech` needs CMake, a C++ compiler and curl, and on Linux
SDL2's headers (`libsdl2-dev`), which it reads the microphone with. On
macOS it uses AudioQueue and Metal, which come with the system: no
Homebrew or Python is needed to build or run it. It downloads the
pinned whisper.cpp release (checked against its SHA-256) into
`build/speech`, which git ignores, and links it into the helper
statically. `make` and `make check` never download anything.

The first `speech-input` asks before downloading the model to
`~/.xzile.d/speech/ggml-large-v3-turbo.bin`. The download runs in the
background while you edit (`C-g` cancels it); it is pinned to a commit
of the model's repository on Hugging Face, saved under a temporary
name, and kept only once its size and SHA-256 checksum are right. The
editor looks for `speech-program` (`xzile-speech`) next to itself, then
on `PATH`. To get the model by hand, run
`xzile-speech download ~/.xzile.d/speech/ggml-large-v3-turbo.bin`.

On macOS the first recording makes the system ask whether the terminal
(or XZile.app) may use the microphone. If it was refused, the panel
says that it hears no sound: allow it in System Settings, Privacy &
Security, Microphone, and start again.

The helper can be tried without the editor or a microphone:
`xzile-speech transcribe MODEL FILE.wav` transcribes a WAV file, and
with `XZILE_SPEECH_FILE=FILE.wav` set, `speech-input` (and
`xzile-speech record MODEL`) plays that file as if it were the
microphone, in real time, stopping at its end.

### Language servers

C, C++, Objective-C and Python files get completion, definitions,
references and renames from a language server: `clangd` for `.c`,
`.h`, `.cc`, `.cpp`, `.cxx`, `.hpp`, `.m`, `.mm` and the like, and
`pyright-langserver --stdio` for `.py` and `.pyi`. Install them
yourself (for example `apt install clangd` and `npm install -g
pyright`); XZile never installs anything. There is nothing to
configure. Remote files are not sent to a server.

- Completion pops up by itself as you type a word, or a character
  the server names as a trigger (such as `.`, `->` or `::` for
  clangd). The popup shows a letter for the kind of each candidate on
  the left (`f` function, `v` variable, `.` field, `S` struct, `k`
  keyword, `M` module...) and its detail, such as a type, on the
  right. Typing goes on as usual and narrows the list: candidates
  that start with what you typed come first, then those that contain
  its letters in order, ignoring case. `Down` and `Up` (or `M-n` and
  `M-p`) move, `PageDown` and `PageUp` move by a page, `TAB` inserts
  the one selected, and `RET` inserts it once you have moved the
  selection (before that, `RET` is a newline). `C-g` closes the popup
  for this word. In the window, and in a terminal with the mouse, a
  click inserts a candidate and the wheel scrolls. `M-TAB`
  (`lsp-complete`, also `ESC TAB`, as some desktops take `M-TAB`)
  asks for completions at point and says when there are none.
- `M-.` (`lsp-find-definition`) goes to the definition of the name at
  point; with several, you choose one in a picker. `M-?`
  (`lsp-find-references`) lists the references in a picker, as
  `file:line:column: text`, and goes to the one chosen. `M-,`
  (`lsp-pop-back`) goes back to where you were, for up to 64 jumps.
- `F2` (`lsp-rename`) asks for a new name for the name at point and
  renames it in every file the server says it is used in, visiting
  the files not visited yet. The buffers changed are left unsaved:
  nothing is written to disk until you save them. In each buffer the
  rename is one change, which `C-x u` undoes.
- `M-x lsp-restart` stops the server of the current buffer and starts
  it again, and `M-x lsp-describe` lists the servers running, their
  project roots, and the state of each buffer.

The server for a file is found on `PATH` when the file is visited.
Its project root is the closest directory above the file holding
`.git`, as a directory or, for a linked work tree or a submodule, as
a file. A file in no repository is opened on its own, with no root.
There is one server for each program and root: a project with C and
Python files runs both servers, and two repositories run two of
each. If the program is not on `PATH`, visiting and typing say
nothing; a command such as `M-.` then says
`clangd, the language server for C, C++ and Objective-C, is not on
PATH`, and each command looks again, so a server installed meanwhile
is found. If a server crashes, that is said once, with the last line
it wrote to its standard error; the next command starts it again.

Nothing waits for a server. Each one runs in a thread of its own,
which starts it, writes to it and reads its answers; the editor gives
it copies of the text and takes its answers between keys. Only the
latest request of each kind is answered: completion waits 30 ms for
more typing. Once a list has come, typing filters it, and the server
is asked again only if it said the list was incomplete, or when you
delete a character. An answer that comes after the buffer or
point has changed is dropped (definitions, references and renames say
so). An answer that comes while you are in the minibuffer or a picker
waits until you leave it. A request not answered in 10 seconds is
given up; for definitions, references and renames, that is said.
When you exit, servers are asked to shut down, and killed, with any
process they started, after 1.5 seconds.

Limits:

- A buffer over 8 MB is not sent, so it has no server (commands say
  it is too large). Otherwise its whole text is sent once, when it is
  opened, and after that only what changed, collected over each
  command, unless more than 1 MB of changed text or 4096 changes pile
  up unsent, when the whole text is sent once instead.
- While a server starts, its thread keeps a copy of each buffer's
  text, with the changes made, and opens the buffers in the server,
  with the text they have then, once it is ready; a definition,
  references or a rename asked for meanwhile waits for it (only the
  latest). While a server has more than 1 MB it has not read yet,
  changes are made in that copy, and the whole text is sent once it
  has caught up, so a server that reads slowly gets one text, not
  every change. With 64 MB not read, the server is given up, saying
  it stopped reading.
- Should a server's thread itself fall behind, with more than 1 MB of
  changes it has not taken, the editor sends the whole text instead,
  which takes the place of the text waiting. Changes are never
  dropped: with 64 MB or 10000 jobs waiting, the server is stopped,
  saying it fell too far behind, and the next command starts it
  again.
- The popup keeps the first 200 candidates and shows 10 rows at a
  time. Labels and details are cut at 48 and 40 columns.
- XZile tells servers it does not take snippets; if one sends a
  snippet anyway, its placeholders are inserted as plain text.
  Completions that replace a range (`textEdit`, the insert range of an
  `insertReplaceEdit`) and add imports or other text elsewhere
  (`additionalTextEdits`) are applied as one change; one whose edits
  overlap is not inserted.
- Positions are counted in UTF-16 code units, as the protocol says;
  lines may end in LF, CRLF or CR.
- A rename is checked whole before any buffer changes, and refused,
  with nothing changed, if it would create, rename or delete files,
  if its edits overlap or fall outside a file, if a buffer it
  changes is read-only, has changed since the rename was asked for,
  has a file that changed on disk since it was visited or saved, or
  is not the version the server renamed, or if a file is over 8 MB or
  cannot be read.
- References and definitions keep the first 2000 locations.

With `XZILE_DEBUG=lsp` (and `XZILE_DEBUG_LOG=FILE`), the messages
exchanged with servers (cut short) and what they write to their
standard error are logged.
### Remote files over SSH

`C-x C-f` and `C-x d` can open files and directories on other
machines. The file picker's prompt names the location
(`Find file: [Local] ~/src/` or `Find file: [ssh:host] ~/`), and
`M-l` (shown with the other keys, as space allows) chooses another:
Local, a machine used in this session or saved from an earlier one, a
`Host` alias from `~/.ssh/config` (or `ssh-config-file`), or *New SSH
connection...*, which asks for the host, user and port. You can also
type `[user@]host[:port]`. The path is then edited and completed as
usual on that machine, starting where you were last in this dialog,
or else in the directory you last browsed there. `M-l` or `C-g` in the
location list returns to the file name as it was. From a remote
buffer, `C-x C-f` and `C-x d` start on its machine; nothing else
changes machine, so local buffers stay local. The mode line and the
buffer list show remote buffers as `ssh:host`.

Connections that worked, and the directory last browsed on each
machine, are saved in `~/.xzile.d/locations` as soon as a connection
succeeds or a remote file or directory is opened; the local directory
is saved when a file or directory is opened through this picker. A
failed connection is not saved. The file holds only host, user, port
and directory (at most 32 connections), never passwords, keys or
sockets. `~/.xzile.d` is created with mode 700, and is not used if it
is a symbolic link, someone else's, or writable by others; the file
has mode 600. Each save holds an `fcntl` lock on
`~/.xzile.d/locations.lock`, reads the file again, changes the one
location and renames a new file over the old, so sessions sharing it
keep each other's changes and never see a partial file. A save that
fails (or waits more than 2 seconds for another session's lock)
leaves the file as it was, does not undo what you opened, and shows
`Warning: locations not saved: ...` once, until a save works again.
The first line is `xzile-locations 1`; then one record per line, most
recent first, with tab-separated fields:

    local   DIR
    ssh     HOST    USER    PORT    DIR

`USER`, `PORT` and `DIR` are empty when not known; `\\`, `\t`, `\n` and
`\r` stand for a backslash, tab, newline and carriage return. Records
that do not parse are ignored (and dropped on the next save); a file
of another version, or one that cannot be read, is left alone (saves
then fail, with the warning). With `-q` (`--no-init-file`) the file
is neither read nor written.

Remote buffers support visiting, creating, saving and reverting text
files, and Dired for browsing (`RET`, `o`, `v`, `^`, `g`, marks).
Saving writes only if the file is unchanged since it was read or
saved, otherwise it asks; the buffer stays modified unless the remote
side confirms what it wrote. Dired's `R` `C` `D` `x` `M` `+`, and
compile, `cd`, `write-file` and previews are refused in remote
buffers rather than run locally, and a remote failure never falls
back to a local file or program.

Magit works on a repository on a remote machine: `C-x g`
(`magit-status`) in a remote buffer (a file, a Dired listing or a
terminal there) finds the repository containing its directory on that
machine, and every git command for it, including staging hunks and
committing (the patch or message goes to git's standard input), runs
there, in the repository, through the shared connection. A repository
is known by its machine and its top directory, so the same path here
and on another machine (or on two machines) gives separate status,
log, diff and `$` process buffers, shown as `ssh:host:dir` in the
buffer list; a change in one refreshes only that repository's
buffers. `RET` visits files and directories there as remote buffers,
and commit messages are edited in a local buffer that commits to that
repository. Called from Lisp with a directory, `(magit-status DIR)`
looks for the repository on the current buffer's machine: a relative
DIR is relative to the buffer's directory there, and `~` is that
machine's home. A refresh runs its git commands there one after the
other, not in parallel, as each waits for ssh; `C-g` cancels a
command and `remote-timeout` bounds it, as for shell commands, and a
refresh that does not finish leaves the buffer as it was. Push, pull
and fetch run there in the background, without `remote-timeout`. The
remote machine needs `git` (and `env`) in the `PATH` of
non-interactive ssh sessions. Visited remote files are not reverted
when git changes them; revert them with `M-x revert-buffer`.

Shells and shell commands started from a remote buffer (a file, a
Dired listing or a terminal there) run on its machine, in its
directory there. `M-!` (`shell-command`) and `M-|`
(`shell-command-on-region`) run the command with `sh`, with the
region as standard input, and show or insert its output and errors as
for a local command. `C-g` cancels them and `remote-timeout` bounds
them: XZile stops waiting, and tries to stop the command on the remote
machine by sending SIGTERM to its process group there. This is best
effort. It needs `ps` on the remote machine to find the group, and a
working connection to send the signal; a command can also ignore
SIGTERM, or leave the group (as a daemon does), and go on running. A
command that cannot be run in the directory or does not finish
(cancelled, timed out, killed, or the connection lost) inserts nothing
and leaves the region as it was.

`M-x shell` runs the remote user's `$SHELL` as a login shell, and
`M-x term` a program (by default that shell), on a remote
pseudo-terminal (`ssh -tt`, through the shared connection): keys,
`C-c`, `C-d` and window size changes reach the remote program, and
`remote-timeout` does not limit the session. Remote shells have
buffers of their own, named after the machine (`*shell ssh:host*`,
`*shell ssh:host*<2>`, ..., `*terminal ssh:host*`): in a remote
buffer, `M-x shell`, `C-u M-x shell` and `C-u N M-x shell` find or
start shells on that machine only, and in a local buffer local ones.
A remote terminal buffer keeps its machine and directory (shown as
`ssh:host:dir` in the buffer list) without visiting a file, so
`C-x C-f`, `C-x d` and shell commands started there use that machine.
Its directory follows the shell's OSC 7 reports (`file://HOST/PATH`)
as a remote path, when HOST is that machine: empty, `localhost`, the
host name it was reached with, or its `uname -n`. Names are compared
ignoring case, and a short name also matches that name with a domain
(`host` and `host.example`, but not `host.example` and
`host.example.other`). Reports for other hosts, such as those of a
shell that ran `ssh` itself, are ignored.

A click on a `FILE:LINE[:COL]` reference in a remote terminal visits
the file on that machine, relative to the terminal's directory there.
A terminal whose last OSC 7 named another host (which never changes
its directory, local or remote), or a local one with
`ssh` (or `mosh`, `telnet`, ...) in the foreground, refuses such
clicks with a message rather than open a local file of the same name.

XZile runs the system `ssh` with `BatchMode=yes`: it never asks for a
password or passphrase, and host keys are checked as your ssh
configuration says (an unknown host must first be accepted by running
`ssh host` in a terminal). Use keys, `ssh-agent` or `~/.ssh/config`.
One connection per machine is shared through a private control socket.
Each operation can be cancelled with `C-g`, and is abandoned after
`remote-timeout` seconds (30). The remote machine needs a POSIX shell
with `cat`, `cksum`, `ls` and `mktemp`.

### Pictures in terminals

Programs in a terminal buffer (`M-x shell`, `M-x term`) can show
pictures with the Kitty graphics protocol (`kitten icat`, and tools
that use it) or iTerm2's inline images (`imgcat`). The terminal in
the buffer answers Kitty's queries for the protocol, and tells
programs the size of its cells in pixels (in the window size, and to
`CSI 14 t` and `CSI 16 t`), so that they size pictures to fit. XZile
keeps each picture in the cells it covers:

- xzile-gui draws pictures itself, scaled to fill their cells: PNG,
  JPEG, GIF, WebP, TIFF, BMP and SVG, and Kitty's RGB and RGBA pixels,
  compressed or not; also when only part of a picture is in the window.
  Menus and other windows' text cover them as they cover text.
- In a terminal, XZile has the terminal it runs in draw them. Kitty,
  Ghostty and WezTerm (found from `KITTY_WINDOW_ID`, `TERM` or
  `TERM_PROGRAM`) are sent the Kitty protocol, and show PNG and raw
  pixels, also when only part of a picture is in the window. iTerm2
  (`TERM_PROGRAM=iTerm.app` or `LC_TERMINAL=iTerm2`) is sent inline
  images, and shows PNG, JPEG and GIF when all of the picture is in
  the window.
- Elsewhere, including under tmux and screen, in line mode, and for
  an image xzile-gui cannot decode, a picture is text such as
  `[image 1: 640x480 PNG]`, cut to the cells it covers.

In a terminal, set `terminal-graphics` to `kitty`, `iterm2` or `nil`
to choose instead of `auto`; xzile-gui ignores it. Tools that only
look at the environment for a terminal they know, as some versions of
`chafa` do, need to be told the protocol (`chafa -f kitty`).

Pictures scroll into the scrollback and are erased like text; each is
limited to 16 MiB, and a terminal buffer keeps 64 MiB of them, dropping
the oldest. Data is only accepted as sent in the escape sequences or,
for the Kitty protocol, from local regular files; shared memory is
refused, so `kitten icat` sends the data itself. `M-x
shell-show-image` shows an image file in the current terminal buffer,
above the cursor.

### Bookmarks

A bookmark names a place to come back to: a file, or a directory in
Dired, local or remote, with the position of point there.

- `C-x r m` (`bookmark-set`) sets one at point. The name defaults
  to the file's (or directory's) name; setting a name again replaces
  it. Buffers that do not visit a file or directory, and previews,
  are refused.
- `C-x r b` (`bookmark-jump`) chooses one and goes there. A point
  past the end of the text, or inside a character, is moved back.
- `C-x r l` (`list-bookmarks` or `bookmark-bmenu-list`) shows
  `*Bookmark List*`: `RET` goes to the bookmark on the line, `n` and
  `p` move, `d` flags it for deletion and `u` unflags it, `x`
  deletes those flagged, `r` renames, `g` rereads the file and `q`
  quits.
- `M-x bookmark-delete`, `bookmark-rename` and `bookmark-save` do
  the same by name; `bookmark-save` retries a save that failed.

Bookmarks are saved in `~/.xzile.d/bookmarks` as soon as they are
set, renamed or deleted, in the same way as locations above (private
directory, mode 600, lock, read again and renamed over). The first
line is `xzile-bookmarks 1`, then one record per line, sorted by
name, with the same escapes:

    file|dir    NAME    local|ssh:[USER@]HOST[:PORT]    PATH    POINT

A save that fails is reported, and the change kept for the session
until a later save works. A file of another version, or one that
cannot be read, is not loaded and is left alone. With `-q`
(`--no-init-file`) the file is neither read nor written, but
bookmarks work within the session.
Points are byte offsets: a bookmark does not follow its text when the
file is edited elsewhere. Jumping to a remote bookmark connects to its
machine as `C-x C-f` does.

---

## Reporting bugs

For **XZile-specific** bugs and feature requests, please open an issue or pull request at the project repository (or send an email to zeyi2@nekoarch.cc if you wish). If the issue is with upstream GNU Zile, use the [GNU Zile tracker](https://savannah.gnu.org/projects/zile/) or <bug-zile@gnu.org> as described in **README**.

---

## License and credits

Same license as GNU Zile. See **COPYING**.

Zile was written by Sandro Sigala, David A. Capello, and Reuben Thomas. The Lisp interpreter is based on code by Scott Lawrence. XZile was extended by Zeyi2 as a side project.
