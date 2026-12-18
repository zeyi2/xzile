# Makefile for XZile
#
# Copyright (c) 1997-2020 Free Software Foundation, Inc.
# Copyright (c) 2025-2026 Zeyi2 <zeyi2@nekoarch.cc>
#
# This file is part of XZile.
#
# XZile is free software; you can redistribute it and/or modify it
# under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 3, or (at your option)
# any later version.
#
# XZile is distributed in the hope that it will be useful, but
# WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, see <https://www.gnu.org/licenses/>.

# The terminal build needs only the C library. This Makefile works with any
# POSIX make (GNU make, BSD make).

PACKAGE = xzile
PACKAGE_NAME = XZile
VERSION = 2.7.0
PACKAGE_BUGREPORT = bug-zile@gnu.org

prefix = /usr/local
exec_prefix = $(prefix)
bindir = $(exec_prefix)/bin
datarootdir = $(prefix)/share
docdir = $(datarootdir)/doc/$(PACKAGE)
mandir = $(datarootdir)/man
man1dir = $(mandir)/man1
DESTDIR =

CC = cc
CFLAGS = -O2 -g
# POSIX threads, from the C library.
PTHREAD_FLAGS = -pthread
WARN_CFLAGS = -std=c99 -Wall -Wextra -Wno-unused-parameter
CPPFLAGS =
LDFLAGS =
LIBS =
INSTALL = install
SHELL = /bin/sh

ZILE_CPPFLAGS = -DPACKAGE=\"$(PACKAGE)\" -DPACKAGE_NAME=\"$(PACKAGE_NAME)\" \
	-DVERSION=\"$(VERSION)\" -DPACKAGE_BUGREPORT=\"$(PACKAGE_BUGREPORT)\" \
	-DPATH_DOCDIR=\"$(docdir)\"

ALL_CFLAGS = $(ZILE_CPPFLAGS) $(CPPFLAGS) $(WARN_CFLAGS) $(PTHREAD_FLAGS) $(CFLAGS)

CORE_OBJS = \
	src/basic.o \
	src/bind.o \
	src/bookmark.o \
	src/buffer.o \
	src/clipboard.o \
	src/compile.o \
	src/completion.o \
	src/debug.o \
	src/display.o \
	src/dired.o \
	src/estr.o \
	src/eval.o \
	src/file.o \
	src/funcs.o \
	src/getkey.o \
	src/help.o \
	src/history.o \
	src/icons.o \
	src/keycode.o \
	src/killring.o \
	src/layout.o \
	src/line.o \
	src/lisp.o \
	src/lsp.o \
	src/lsp_json.o \
	src/lsp_worker.o \
	src/macro.o \
	src/magit.o \
	src/main.o \
	src/marker.o \
	src/minibuf.o \
	src/motion.o \
	src/paren.o \
	src/picker.o \
	src/process.o \
	src/redisplay.o \
	src/regex.o \
	src/registers.o \
	src/remote.o \
	src/screen.o \
	src/search.o \
	src/selectors.o \
	src/session.o \
	src/shell.o \
	src/speech.o \
	src/speech_client.o \
	src/splash.o \
	src/state.o \
	src/syntax.o \
	src/term_minibuf.o \
	src/term_redisplay.o \
	src/tui.o \
	src/tui_input.o \
	src/terminal.o \
	src/termimg.o \
	src/theme.o \
	src/undo.o \
	src/utf8.o \
	src/util.o \
	src/variables.o \
	src/vterm.o \
	src/window.o \
	src/winhist.o \
	$(MODE_OBJS)

# The archive, image, PDF, HTML and Markdown modes, in modes/. These
# need only the C library (archives are read and written by tar, unzip
# and zip, or 7z); what draws images and PDFs is in xzile-gui alone.
MODE_OBJS = \
	modes/amp.o \
	modes/amp_dial.o \
	modes/amp_new.o \
	modes/archive.o \
	modes/archive_list.o \
	modes/html.o \
	modes/markdown.o \
	modes/image.o \
	modes/image_probe.o \
	modes/pdf.o \
	modes/preview.o \
	modes/preview_view.o \
	modes/todo.o \
	modes/mail.o

OBJS = $(CORE_OBJS) src/term.o

# The graphical frontend, xzile-gui, replaces the terminal (term.o) with
# a window drawn using SDL2 and SDL2_ttf, with image and PDF previews.
GUI_MODE_OBJS = modes/gui_preview.o modes/image_decode.o modes/pdf_render.o
GUI_OBJS = $(CORE_OBJS) src/gui.o $(GUI_MODE_OBJS)
PKG_CONFIG = pkg-config
GUI_PKGS = sdl2 SDL2_ttf SDL2_image poppler-glib cairo
GUI_CFLAGS = `$(PKG_CONFIG) --cflags $(GUI_PKGS)`
GUI_LIBS = `$(PKG_CONFIG) --libs $(GUI_PKGS)` -lm

# The HTML preview helper, src/xzile-html-preview, is built by `make gui'
# on Linux with WebKitGTK, and on macOS (Darwin) from Objective-C with
# ARC, against Cocoa and WebKit (WKWebView); `uname -s' chooses.
HTML_PREVIEW_PKG = webkit2gtk-4.1
HTML_PREVIEW_SRC = modes/html_preview.c
HTML_PREVIEW_CFLAGS = $(WARN_CFLAGS) `$(PKG_CONFIG) --cflags $(HTML_PREVIEW_PKG)`
HTML_PREVIEW_LIBS = `$(PKG_CONFIG) --libs $(HTML_PREVIEW_PKG)`
# The macOS helper uses the compiler's own C dialect, not -std=c99,
# which the system headers are written for.
HTML_PREVIEW_MACOS = HTML_PREVIEW_SRC=modes/html_preview_macos.m \
	'HTML_PREVIEW_CFLAGS=-fobjc-arc -Wall -Wextra -Wno-unused-parameter' \
	'HTML_PREVIEW_LIBS=-framework Cocoa -framework WebKit'

# Speech input: the helper xzile-speech, which speech-input runs, is
# built by `make speech' (never by `make' or `make check') from
# src/speech_helper.c, linked statically with a pinned whisper.cpp
# release that src/build-whisper.sh fetches, checks and builds with
# CMake in build/speech. It reads the microphone with AudioQueue on
# macOS, where whisper.cpp uses Metal, and with SDL2 on Linux.
CXX = c++
CMAKE = cmake
WHISPER_VERSION = 1.9.5
WHISPER_SHA256 = ff1a9053feb509ff9d7729703355541ae9690073a6b1c40eb692c962e0dc1720
SPEECH_BUILD = build/speech
WHISPER_SRC = $(SPEECH_BUILD)/whisper.cpp-$(WHISPER_VERSION)
SPEECH_CFLAGS = $(WARN_CFLAGS) `$(PKG_CONFIG) --cflags sdl2`
SPEECH_LIBS = `$(PKG_CONFIG) --libs sdl2` -lm -ldl
SPEECH_MACOS = 'SPEECH_CFLAGS=-Wall -Wextra -Wno-unused-parameter' \
	'SPEECH_LIBS=-framework AudioToolbox -framework CoreFoundation -framework Foundation -framework Metal -framework MetalKit -framework Accelerate'

ESTR_TEST_OBJS = src/estr-test.o src/estr.o src/util.o
LAYOUT_TEST_OBJS = src/layout-test.o src/layout.o src/estr.o src/util.o
TUI_TEST_OBJS = src/tui-test.o src/tui.o src/motion.o src/screen.o src/utf8.o src/util.o
PREVIEW_TEST_OBJS = modes/preview-test.o modes/preview_view.o modes/image_probe.o src/util.o
ARCHIVE_TEST_OBJS = modes/archive-test.o modes/archive_list.o src/util.o
LSP_TEST_OBJS = src/lsp-test.o src/lsp_json.o src/lsp_worker.o src/utf8.o src/util.o
VTERM_TEST_OBJS = src/vterm-test.o src/vterm.o modes/image_probe.o src/utf8.o src/util.o
AMP_TEST_OBJS = modes/amp-test.o modes/amp_dial.o src/utf8.o src/util.o

DOCS = AUTHORS FAQ LICENSE README.md src/dotzile.sample

all: src/xzile src/xzile-orb-tunnel src/dotzile.sample

src/xzile: $(OBJS)
	$(CC) $(PTHREAD_FLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

# The tunnel to Amp Orbs that amp-orb-tunnel-program names: it needs
# only the C library, and runs the Amp CLI and openssl.
src/xzile-orb-tunnel: src/orb_tunnel.c
	$(CC) $(ZILE_CPPFLAGS) $(CPPFLAGS) $(WARN_CFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ src/orb_tunnel.c $(LIBS)

GUI_RENDER_OBJS = modes/image_decode.o modes/pdf_render.o

$(OBJS) src/gui.o $(GUI_MODE_OBJS) $(GUI_RENDER_OBJS) src/estr-test.o src/layout-test.o src/tui-test.o modes/preview-test.o modes/archive-test.o src/lsp-test.o src/vterm-test.o modes/amp-test.o: src/xzile.h
src/screen.o src/term.o src/gui.o src/tui.o modes/gui_preview.o src/termimg.o: src/screen.h
src/vterm.o src/termimg.o src/vterm-test.o: modes/preview.h
src/tui.o src/splash.o src/dired.o src/basic.o src/magit.o src/motion.o src/icons.o src/term_minibuf.o src/minibuf.o src/search.o src/selectors.o src/term_redisplay.o src/picker.o src/window.o src/winhist.o src/bind.o src/term.o src/gui.o src/tui-test.o src/speech.o src/lsp.o src/tui_input.o modes/amp_new.o: src/tui.h
src/lsp.o src/lsp_json.o src/lsp_worker.o src/lsp-test.o modes/amp.o: src/lsp.h
modes/amp.o modes/amp_dial.o modes/amp_new.o modes/amp-test.o modes/todo.o: modes/amp.h src/lsp.h
modes/todo.o: src/tui.h
modes/mail.o: src/tui.h src/lsp.h
modes/image.o modes/image_probe.o modes/pdf.o modes/preview.o modes/preview_view.o: modes/preview.h
$(GUI_MODE_OBJS) $(GUI_RENDER_OBJS) modes/preview-test.o: modes/preview.h
src/gui.o modes/gui_preview.o: modes/gui_preview.h
modes/gui_preview.o $(GUI_RENDER_OBJS): modes/gui_render.h
modes/archive.o modes/archive_list.o modes/archive-test.o: modes/archive.h

gui: src/xzile-gui
	@case "`uname -s`" in \
	Linux) $(MAKE) src/xzile-html-preview ;; \
	Darwin) $(MAKE) $(HTML_PREVIEW_MACOS) src/xzile-html-preview ;; \
	esac

# Rebuild old GUI objects when the feature flags or libraries change.
src/gui.o $(GUI_MODE_OBJS): Makefile

src/xzile-gui: $(GUI_OBJS)
	$(CC) $(PTHREAD_FLAGS) $(LDFLAGS) -o $@ $(GUI_OBJS) $(GUI_LIBS) $(LIBS)

src/gui.o: src/gui.c
	$(CC) $(ALL_CFLAGS) $(GUI_CFLAGS) -c -o $@ src/gui.c

modes/gui_preview.o: modes/gui_preview.c
	$(CC) $(ALL_CFLAGS) $(GUI_CFLAGS) -c -o $@ modes/gui_preview.c

modes/image_decode.o: modes/image_decode.c
	$(CC) $(ALL_CFLAGS) $(GUI_CFLAGS) -DHAVE_SDL_IMAGE -c -o $@ modes/image_decode.c

modes/pdf_render.o: modes/pdf_render.c
	$(CC) $(ALL_CFLAGS) $(GUI_CFLAGS) -DHAVE_POPPLER -c -o $@ modes/pdf_render.c

src/xzile-html-preview: $(HTML_PREVIEW_SRC) Makefile
	$(CC) $(ZILE_CPPFLAGS) $(CPPFLAGS) $(HTML_PREVIEW_CFLAGS) $(CFLAGS) \
		$(LDFLAGS) -o $@ $(HTML_PREVIEW_SRC) $(HTML_PREVIEW_LIBS) $(LIBS)

# Optional, per-user setup. The LRS3 weights are for non-commercial research.
LIP_DIR = $(HOME)/.xzile.d/lipread
lipread:
	uv venv --allow-existing --python 3.12 "$(LIP_DIR)/env"
	uv pip install --python "$(LIP_DIR)/env/bin/python" mediapipe==0.10.32 opencv-contrib-python==4.13.0.92 onnxruntime==1.24.3
	"$(LIP_DIR)/env/bin/python" -I scripts/lipread.py setup
	$(INSTALL) -m 644 scripts/lipread.py "$(LIP_DIR)/lipread.py"

speech:
	@case "`uname -s`" in \
	Darwin) $(MAKE) $(SPEECH_MACOS) src/xzile-speech ;; \
	*) $(MAKE) src/xzile-speech ;; \
	esac

$(SPEECH_BUILD)/whisper-libs: src/build-whisper.sh
	CMAKE="$(CMAKE)" CC="$(CC)" CXX="$(CXX)" sh src/build-whisper.sh $(SPEECH_BUILD) $(WHISPER_VERSION) $(WHISPER_SHA256)

src/main.o src/speech_client.o: src/speech_client.h
src/xzile-speech: src/speech_helper.c src/speech_client.h src/speech_client.o $(SPEECH_BUILD)/whisper-libs
	$(CC) $(ZILE_CPPFLAGS) -DWHISPER_CPP_VERSION=\"$(WHISPER_VERSION)\" -I$(WHISPER_SRC)/include \
		-I$(WHISPER_SRC)/ggml/include $(CPPFLAGS) $(SPEECH_CFLAGS) $(PTHREAD_FLAGS) $(CFLAGS) \
		-c -o src/speech_helper.o src/speech_helper.c
	$(CXX) $(PTHREAD_FLAGS) $(LDFLAGS) -o $@ src/speech_helper.o src/speech_client.o `cat $(SPEECH_BUILD)/whisper-libs` \
		$(SPEECH_LIBS) $(LIBS)

src/variables.o src/mkdotzile: src/tbl_vars.h

.SUFFIXES: .c .o
.c.o:
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

src/mkdotzile: src/mkdotzile.c
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ src/mkdotzile.c

src/dotzile.sample: src/mkdotzile
	src/mkdotzile > $@

src/estr-test: $(ESTR_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(ESTR_TEST_OBJS) $(LIBS)

src/layout-test: $(LAYOUT_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(LAYOUT_TEST_OBJS) $(LIBS)

src/tui-test: $(TUI_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(TUI_TEST_OBJS) $(LIBS)

modes/preview-test: $(PREVIEW_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(PREVIEW_TEST_OBJS) $(LIBS)

modes/archive-test: $(ARCHIVE_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(ARCHIVE_TEST_OBJS) $(LIBS)

src/lsp-test: $(LSP_TEST_OBJS)
	$(CC) $(PTHREAD_FLAGS) $(LDFLAGS) -o $@ $(LSP_TEST_OBJS) $(LIBS)

src/vterm-test: $(VTERM_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(VTERM_TEST_OBJS) $(LIBS)

modes/amp-test: $(AMP_TEST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $(AMP_TEST_OBJS) $(LIBS)

UNIT_TESTS = src/estr-test src/layout-test src/tui-test modes/preview-test \
	modes/archive-test src/lsp-test src/vterm-test modes/amp-test
# Parallel jobs for tests/run-tests.sh (empty = auto, 1 = serial).
TEST_JOBS =
# Extra flags for tests/run-tests.sh (e.g. TEST_FLAGS=-v).
TEST_FLAGS =

# Fast C unit tests (~0.6s).
check-unit: $(UNIT_TESTS)
	src/estr-test
	src/layout-test
	src/tui-test
	modes/preview-test
	modes/archive-test
	src/lsp-test
	src/vterm-test
	modes/amp-test

# Core Lisp (.el) tests (~8s in parallel).
check-el: src/xzile
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite el $(TEST_FLAGS)

# Fast core PTY and feature shell tests (~8.5s in parallel).
check-pty: src/xzile
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite pty $(TEST_FLAGS)

# Fast suite for everyday core changes: C unit tests + core .el + core PTY (~9s).
check-fast: check-unit src/xzile
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite fast $(TEST_FLAGS)

# Heavy / module-specific suites (excluded from check-fast, included in check).
check-terminal: src/xzile src/vterm-test
	src/vterm-test
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite terminal $(TEST_FLAGS)

check-lsp: src/xzile src/lsp-test
	src/lsp-test
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite lsp $(TEST_FLAGS)

check-amp: src/xzile modes/amp-test
	modes/amp-test
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite amp $(TEST_FLAGS)

# Speech input UI/protocol tests with a fake helper (no whisper.cpp build needed).
check-speech-input: src/xzile
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite speech-input $(TEST_FLAGS)

check-remote: src/xzile src/xzile-orb-tunnel
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite remote $(TEST_FLAGS)

# All heavy suites (terminal, lsp, amp, speech-input, remote) in parallel.
check-slow: src/xzile src/xzile-orb-tunnel
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh --suite slow $(TEST_FLAGS)

# Full terminal test suite: C unit tests + fast + slow suites (in parallel).
check: check-unit src/xzile src/xzile-orb-tunnel
	XZILE=src/xzile JOBS="$(TEST_JOBS)" sh tests/run-tests.sh $(TEST_FLAGS)

# Real speech recognition with xzile-speech and the downloaded model
# (which it does not download), on whisper.cpp's sample recording.
# For the editor's speech-input UI tests with a fake helper, see check-speech-input.
check-speech: speech
	XZILE_SPEECH=src/xzile-speech WHISPER_SAMPLES=$(WHISPER_SRC)/samples sh tests/speech/real-inference.sh

# Keyboard, input method, mouse and drawing tests of xzile-gui, with SDL events
# injected by LD_PRELOAD (Linux) and SDL's dummy video driver. They need
# the GUI libraries, so `make check' does not run them.
check-gui: src/xzile-gui
	CC="$(CC)" PKG_CONFIG="$(PKG_CONFIG)" XZILE_GUI=src/xzile-gui sh tests/gui/run-tests.sh

install: all speech install-lipread
	$(INSTALL) -d $(DESTDIR)$(bindir) $(DESTDIR)$(docdir) $(DESTDIR)$(man1dir)
	$(INSTALL) -m 755 src/xzile $(DESTDIR)$(bindir)/$(PACKAGE)
	$(INSTALL) -m 755 scripts/xzile-todo $(DESTDIR)$(bindir)/$(PACKAGE)-todo
	$(INSTALL) -m 755 scripts/xzile-mail $(DESTDIR)$(bindir)/$(PACKAGE)-mail
	$(INSTALL) -m 755 src/xzile-orb-tunnel $(DESTDIR)$(bindir)/$(PACKAGE)-orb-tunnel
	$(INSTALL) -m 755 src/xzile-speech $(DESTDIR)$(bindir)/$(PACKAGE)-speech
	$(INSTALL) -m 644 $(DOCS) $(DESTDIR)$(docdir)
	$(INSTALL) -m 644 doc/xzile.1 $(DESTDIR)$(man1dir)/$(PACKAGE).1

install-gui: gui install-lipread
	$(INSTALL) -d $(DESTDIR)$(bindir) $(DESTDIR)$(datarootdir)/applications
	$(INSTALL) -m 755 src/xzile-gui $(DESTDIR)$(bindir)/$(PACKAGE)-gui
	$(INSTALL) -m 644 xzile.desktop $(DESTDIR)$(datarootdir)/applications/$(PACKAGE).desktop
	@case "`uname -s`" in Linux|Darwin) \
		$(INSTALL) -m 755 src/xzile-html-preview $(DESTDIR)$(bindir)/$(PACKAGE)-html-preview ;; \
	esac

# Install only the launcher. Each camera user runs `make lipread' separately.
install-lipread:
	$(INSTALL) -d $(DESTDIR)$(bindir)
	$(INSTALL) -m 755 src/xzile-lipread $(DESTDIR)$(bindir)/$(PACKAGE)-lipread

install-speech: speech
	$(INSTALL) -d $(DESTDIR)$(bindir)
	$(INSTALL) -m 755 src/xzile-speech $(DESTDIR)$(bindir)/$(PACKAGE)-speech

# A macOS application bundle for xzile-gui, using the SDL2 libraries
# it was built against. The HTML preview helper goes beside it, where
# html-preview looks first; so do the Orb tunnel helper and the speech
# helper, if `make speech' has built it (`make speech app').
app: gui src/xzile-orb-tunnel
	rm -rf XZile.app
	mkdir -p XZile.app/Contents/MacOS XZile.app/Contents/Resources
	cp src/xzile-gui XZile.app/Contents/MacOS/$(PACKAGE)-gui
	cp src/xzile-html-preview XZile.app/Contents/MacOS/$(PACKAGE)-html-preview
	cp src/xzile-orb-tunnel XZile.app/Contents/MacOS/$(PACKAGE)-orb-tunnel
	cp src/xzile-lipread XZile.app/Contents/MacOS/$(PACKAGE)-lipread
	if [ -f src/xzile-speech ]; then cp src/xzile-speech XZile.app/Contents/MacOS/$(PACKAGE)-speech; fi
	cp pic/XZile.icns XZile.app/Contents/Resources/XZile.icns
	sed 's/@VERSION@/$(VERSION)/g' Info.plist.in > XZile.app/Contents/Info.plist

uninstall:
	rm -f $(DESTDIR)$(bindir)/$(PACKAGE) $(DESTDIR)$(man1dir)/$(PACKAGE).1
	rm -f $(DESTDIR)$(bindir)/$(PACKAGE)-gui $(DESTDIR)$(datarootdir)/applications/$(PACKAGE).desktop
	rm -f $(DESTDIR)$(bindir)/$(PACKAGE)-html-preview $(DESTDIR)$(bindir)/$(PACKAGE)-speech
	rm -f $(DESTDIR)$(bindir)/$(PACKAGE)-orb-tunnel
	rm -f $(DESTDIR)$(bindir)/$(PACKAGE)-lipread
	rm -rf $(DESTDIR)$(docdir)

clean:
	rm -f src/*.o src/xzile src/xzile-gui src/xzile-html-preview src/xzile-speech src/xzile-orb-tunnel
	rm -f src/estr-test src/layout-test src/tui-test src/lsp-test src/vterm-test
	rm -f modes/*.o modes/preview-test modes/archive-test modes/amp-test
	rm -f src/mkdotzile src/dotzile.sample
	rm -rf XZile.app

# whisper.cpp, as fetched and built by `make speech'.
clean-speech:
	rm -rf $(SPEECH_BUILD)

.PHONY: all gui speech lipread install-lipread check check-unit check-el check-pty check-fast \
	check-terminal check-lsp check-amp check-speech-input check-remote \
	check-slow check-gui check-speech install install-gui install-speech \
	app uninstall clean clean-speech
