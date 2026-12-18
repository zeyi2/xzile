/* Zile variables

   Copyright (c) 1997-2020 Free Software Foundation, Inc.

   This file is part of GNU Zile.

   GNU Zile is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 3, or (at your option)
   any later version.

   GNU Zile is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, see <https://www.gnu.org/licenses/>.  */

/*
 * name, default_value, local_when_set, docstring
 */

X ("inhibit-splash-screen", "nil", false, "Non-nil inhibits the startup screen.\nIt also inhibits display of the initial message in the `*scratch*' buffer.")
X ("standard-indent", "4", false, "Default number of columns for margin-changing functions to indent.")
X ("tab-width", "8", true, "Distance between tab stops (for display of tab characters), in columns.")
X ("tab-always-indent", "t", false, "Controls the operation of the TAB key.\nIf t, hitting TAB always just indents the current line.\nIf nil, hitting TAB indents the current line if point is at the\nleft margin or in the line's indentation, otherwise it inserts a\n\"real\" TAB character.")
X ("indent-tabs-mode", "t", true, "If non-nil, insert-tab inserts \"real\" tabs; otherwise, it always inserts\nspaces.")
X ("fill-column", "70", true, "Column beyond which automatic line-wrapping should happen.\nAutomatically becomes buffer-local when set in any fashion.")
X ("auto-fill-mode", "nil", false, "If non-nil, Auto Fill Mode is automatically enabled.")
X ("kill-whole-line", "nil", false, "If non-nil, `kill-line' with no arg at beg of line kills the whole line.")
X ("case-fold-search", "t", true, "Non-nil means searches ignore case.")
X ("case-replace", "t", false, "Non-nil means `query-replace' should preserve case in replacements.")
X ("ring-bell", "t", false, "Non-nil means ring the terminal bell on any error.")
X ("highlight-nonselected-windows", "nil", false, "If non-nil, highlight region even in nonselected windows.")
X ("line-number-mode", "nil", true, "If non-nil, display line numbers in the left margin.")
X ("relative-line-number-mode", "nil", true, "If non-nil, display relative line numbers (distance from current line).")
X ("truncate-lines", "nil", true, "Non-nil means do not display continuation lines.\nInstead, give each line of text just one screen line, cut off at the\nright edge of the window and scrolled sideways as point moves along it.\nIf nil, a line wider than the window continues on the screen lines\nbelow (see `word-wrap').\nAutomatically becomes buffer-local when set in any fashion.")
X ("word-wrap", "t", true, "Non-nil means a continued line breaks at a space or tab where it can.\nA word longer than the window is broken anywhere, and so are lines of\nwide (CJK) characters.  If nil, lines break at the window's edge.\nThis has no effect if `truncate-lines' is non-nil.")
X ("line-move-visual", "t", false, "Non-nil means `next-line' and `previous-line' move by screen lines.\nThis matters when long lines are continued (see `truncate-lines'):\npoint keeps its column on the screen as it moves.  If nil, they move\nby lines of text.")
X ("scroll-bar-mode", "t", false, "Non-nil means each window has a scroll bar along its right edge.\nThe thumb shows the part of the buffer in the window; click the track\nto page towards the click, or drag the thumb to scroll.")
X ("xzile-motion", "t", false, "Non-nil means XZile moves: panels rise and fade in, selections glide,\nmessages fade, and a few accents breathe while you work.  Breathing and\nthe startup orb stop after five seconds without input.  If nil, everything\nis drawn at once where it ends.  SSH terminals start with nil unless\nyou explicitly enable motion in your init file.")
X ("nerd-font", "t", false, "Non-nil means the terminal's font has the icons of Nerd Fonts\n(https://www.nerdfonts.com): file and language icons, and the rounded\nends of pills, are drawn with them.  If nil, Unicode symbols are used.\nxzile-gui ignores this.")
X ("key-hint-delay", "600", false, "The milliseconds to wait, after a prefix key such as C-x, before a panel\nshows the keys that may follow it and the commands they run; a click on\none runs it.  If nil, the panel is never shown.")
X ("mouse-highlight", "t", false, "Non-nil means what can be clicked or dragged is highlighted under the\nmouse pointer, and the pointer takes a shape for it.  In a terminal,\nthis asks for reports of every move of the mouse, and sets the pointer\nshape with the OSC 22 escape sequence (ignored by terminals that lack\nit).")
X ("show-paren-mode", "t", false, "Non-nil means highlight the bracket matching the one at point.\nThis is the bracket after point if it opens, or the one before point if\nit closes; an unmatched or mismatched bracket is shown in a warning face.")
X ("select-enable-clipboard", "t", false, "Non-nil means kills and copies also go to the system clipboard, and\nyank takes text copied there by other programs.  Locally this uses\npbcopy and pbpaste (macOS), wl-copy and wl-paste (Wayland), or xclip\nor xsel (X11). Over SSH, XZILE_CLIPBOARD_SOCKET enables copying and\npasting through a forwarded socket. Otherwise SSH copies use OSC 52.")
X ("global-auto-revert-mode", "t", false, "Non-nil means buffers follow their files when these change on disk.\nA buffer without unsaved changes is reverted; a buffer with unsaved\nchanges is left alone, with a warning.  Saving a buffer whose file has\nchanged asks for confirmation regardless.")
X ("make-backup-files", "t", false, "Non-nil means make a backup of a file the first time it is saved.\nThis is done by appending `~' to the file name.")
X ("backup-directory", "nil", false, "The directory for backup files, which must exist.\nIf this variable is nil, the backup is made in the original file's\ndirectory.\nThis value is used only when `make-backup-files' is t.")
X ("remote-timeout", "30", false, "The number of seconds a remote file operation may take before it is\nabandoned.  The operation can also be cancelled with C-g while it runs.")
X ("ssh-config-file", "nil", false, "The OpenSSH client configuration file used for remote files, as with\nssh -F; its Host aliases are offered by M-l in the file picker.  If nil,\nssh's usual configuration is used, and aliases come from ~/.ssh/config.")
X ("gui-font", "nil", false, "The font of the graphical frontend, xzile-gui: a font file, or on\nLinux a fontconfig font name such as \"Fira Code\".  If nil, a good\nmonospace font is chosen from those installed.")
X ("gui-font-size", "14", false, "The font size of the graphical frontend, xzile-gui, in points.")
X ("archive-max-size", "1G", false, "Extracting an archive whose files add up to more than this many bytes\nasks first: a number, or one with K, M, G or T after it (powers of\n1024).  The sizes are those the archive lists, checked again once it is\nextracted.  If nil, any size is extracted without asking.")
X ("archive-max-entries", "10000", false, "Extracting an archive of more entries than this asks first.  If nil,\nany number is extracted without asking.")
X ("preview-binary-files", "t", false, "Non-nil means xzile-gui shows an image or PDF file as a preview when\nit is visited. Previews are included in `make gui'.\nThe preview buffer has no text, and cannot be saved.  If nil, such\nfiles are visited as text.")
X ("html-preview-program", "xzile-html-preview", false, "The program `html-preview' runs to show an HTML file in a window of\nits own, found next to xzile or on PATH; it is built with `make gui',\nusing WebKitGTK on Linux and WKWebView on macOS.  If it cannot be\nfound, or this is nil, Linux opens the file with xdg-open; macOS\nreports an error, and never opens the browser.")
X ("amp-program", "amp", false, "The Amp CLI, which `amp-tasks' runs to list Amp threads and their\nstatus, and to open each in its TUI; a name to find on PATH, or a\nfile name.")
X ("amp-orb-tunnel-program", "xzile-orb-tunnel", false, "The program that joins ssh to the Orb (the Amp sandbox) of an Amp\nthread, as its ProxyCommand, found next to xzile or on PATH.  It is run\nas PROGRAM --amp AMP --wake-timeout SECONDS -- THREAD PORT, and carries the bytes of the\nOrb's port PORT on its standard input and output.  xzile-orb-tunnel,\nbuilt with xzile, goes through the thread's Amp portal, logged in with\n`amp portal login-url' (see amp-program); it needs openssl.")
X ("amp-orb-wake-timeout", "120", false, "The number of seconds XZile waits for a paused Orb of an Amp thread\nto wake, when it connects to it: the tunnel (see amp-orb-tunnel-program)\nasks the Orb's portal to wake it, as opening the portal does, and tries\nagain until it is let in.  0 means not to wake it.  Checks that buffers\nfollow their files with do not wake an Orb.")
X ("amp-orb-user", "user", false, "The user XZile logs in as on the Orb of an Amp thread, unless one is\ngiven with the host: the one Amp runs as there.")
X ("amp-mode-dial", "agy=agy; droid=droid; Fable 5.1=anthropic/claude-fable-5-1; Fable 5.2=anthropic/claude-fable-5-2", false, "The detents of the mode dial of `amp-new-thread', lowest first,\nseparated by semicolons or newlines.  Each is LABEL=MODE, or MODE\nalone, or LABEL=MODE=ABOUT: the label shown under it, what amp --mode\nis given (a mode such as agy, or a model), and a line saying what it\nis.  The first is chosen at first; after that, the last one used.")
X ("amp-orb-size", "medium", false, "The size of orb `amp-new-thread' offers first for a thread run in\nan orb, until another is chosen: tiny, small, medium, large, xxlarge\nor 3xlarge, as amp --orb-size names them after \"a1.\".")
X ("speech-program", "xzile-speech", false, "The program `speech-input' runs to turn speech into text, found next\nto xzile or on PATH; it is built with `make speech', with whisper.cpp.")
X ("lip-read-program", "xzile-lipread", false, "The local camera helper for `lip-read'. First use downloads its dependencies.")
X ("mail-program", "xzile-mail", false, "The IMAP/SMTP/SQLite helper program `mail' runs for XZile Mail,\nfound next to xzile, in scripts/, or on PATH.")
X ("terminal-graphics", "auto", false, "How the terminal xzile runs in draws pictures that programs show in\nterminal buffers (`shell', `term'): `kitty' with the Kitty graphics\nprotocol (Kitty, Ghostty, WezTerm), `iterm2' with iTerm2's inline\nimages, or as text such as \"[image 1: 640x480 PNG]\" if nil.  `auto'\nchooses from the environment (TERM, TERM_PROGRAM, KITTY_WINDOW_ID,\nLC_TERMINAL), and draws text in tmux and screen.  xzile-gui ignores\nthis, and draws pictures itself.")
X ("html-preview-gpu", "t", false, "Non-nil means the HTML preview window may composite on the GPU.\nIf nil, it is drawn by the CPU, which can help with broken graphics\ndrivers.  Linux only: on macOS, WebKit decides how to draw.")
