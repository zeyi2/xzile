# The LSP client, driven on a pseudo-terminal, with fake servers
#
# Copyright (c) 2026 Zeyi2 <zeyi2@nekoarch.cc>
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

# Usage: drive.py WORK EDITOR FAKE [TEST...]
#
# Run by tests/zile-only/lsp.test. WORK is an empty directory; bin/
# in it gets clangd and pyright-langserver, both fake-server.py, and
# the editor runs with PATH starting there (or without them, to test
# a missing server). What the fakes answer is set in WORK/config.json
# before each step; what they were sent is in WORK/log, and the text
# of their documents in WORK/state. Each test is a function below;
# with TEST names, only those run. Prints what failed.

import fcntl, json, os, pty, re, select, signal, struct, sys, termios, time
import unicodedata

work, editor, fake = sys.argv[1:4]
only = sys.argv[4:]
bindir = work + '/bin'
logf = work + '/log'
state = work + '/state'
config_path = work + '/config.json'
failed = []

for prog in ('clangd', 'pyright-langserver'):
    with open(os.path.join(bindir, prog), 'w') as f:
        f.write('#!/bin/sh\nexec python3 "%s" %s "$@"\n' % (fake, prog))
    os.chmod(os.path.join(bindir, prog), 0o755)
os.makedirs(work + '/nobin', exist_ok=True)
os.makedirs(work + '/home', exist_ok=True)

class Screen:
    def __init__(self, rows, cols):
        self.rows, self.cols = rows, cols
        self.cells = [[' '] * cols for _ in range(rows)]
        self.y = self.x = 0
        self.pending = ''

    def feed(self, text):
        text = self.pending + text
        self.pending = ''
        i = 0
        while i < len(text):
            c = text[i]
            if c == '\x1b':
                m = re.compile(r'\x1b\[([?0-9;:]*)([A-Za-z@])').match(text, i)
                if not m:
                    m2 = re.compile(r'\x1b\][^\x07\x1b]*(\x07|\x1b\\)|\x1b[()][0-9A-Za-z]|\x1b[=>78]').match(text, i)
                    if m2:
                        i = m2.end()
                        continue
                    if len(text) - i < 16:
                        self.pending = text[i:]
                        return
                    i += 1
                    continue
                p, f = m.group(1), m.group(2)
                if f == 'H':
                    a = (p.split(';') + ['1', '1'])[:2] if p else ['1', '1']
                    self.y, self.x = int(a[0] or 1) - 1, int(a[1] or 1) - 1
                elif f == 'J':
                    self.cells = [[' '] * self.cols for _ in range(self.rows)]
                elif f == 'K' and 0 <= self.y < self.rows:
                    for k in range(self.x, self.cols):
                        self.cells[self.y][k] = ' '
                i = m.end()
                continue
            i += 1
            if c == '\r':
                self.x = 0
            elif c == '\n':
                self.y = min(self.y + 1, self.rows - 1)
            elif c >= ' ' and 0 <= self.y < self.rows and 0 <= self.x < self.cols:
                self.cells[self.y][self.x] = c
                self.x += 1
                if unicodedata.east_asian_width(c) in 'WF' and self.x < self.cols:
                    self.cells[self.y][self.x] = ''
                    self.x += 1

    def text(self):
        return '\n'.join(''.join(r).rstrip() for r in self.cells)

    def row_with(self, what):
        for r in self.cells:
            s = ''.join(r)
            if what in s:
                return s
        return None

    def popup_row(self, label):
        """The row of the completion popup with `label', after its icon."""
        for r in self.cells:
            s = ''.join(r)
            if re.search(r'[ wmfc.vCIMpunEksF#rDeKS!oT] %s(\s|$)' % re.escape(label), s):
                return s
        return None

class Editor:
    def __init__(self, name, files, rows=24, cols=80, path=None, env=None, cwd=None):
        self.name = name
        self.scr = Screen(rows, cols)
        e = dict(os.environ, HOME=work + '/home', TERM='xterm-256color', LANG='C.UTF-8', LC_ALL='C.UTF-8',
                 PATH=(path or bindir) + ':/usr/bin:/bin', FAKE_LSP_CONFIG=config_path,
                 FAKE_LSP_LOG=logf, FAKE_LSP_STATE=state, XZILE_DEBUG='lsp',
                 XZILE_DEBUG_LOG=work + '/debug.log')
        e.update(env or {})
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(cwd or work)
            os.execve(editor, [editor, '--no-init-file'] + list(files), e)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, cols, 0, 0))
        self.status = None
        self.pump(0.8)

    def pump(self, secs):
        end = time.time() + secs
        while True:
            left = end - time.time()
            if left <= 0:
                return True
            if select.select([self.fd], [], [], left)[0]:
                try:
                    d = os.read(self.fd, 65536)
                except OSError:
                    return False
                if not d:
                    return False
                self.scr.feed(d.decode('utf-8', 'replace'))

    def keys(self, s, secs=0.3):
        os.write(self.fd, s.encode())
        self.pump(secs)

    def shows(self, what):
        return what in self.scr.text()

    def offers(self, label):
        return self.scr.popup_row(label) is not None

    def wait_for(self, what, secs=5):
        end = time.time() + secs
        while time.time() < end:
            if (what(self) if callable(what) else self.shows(what)):
                return True
            self.pump(0.05)
        return what(self) if callable(what) else self.shows(what)

    def check(self, ok, why):
        if not ok:
            failed.append('%s: %s\n--- the screen:\n%s' % (self.name, why, self.scr.text()))
        return ok

    def expect(self, what, why=None, secs=5):
        return self.check(self.wait_for(what, secs), why or 'no %r on the screen' % what)

    def absent(self, what, why=None):
        return self.check(not self.shows(what), why or '%r on the screen' % what)

    def where(self):
        m = re.search(r'Ln (\d+), Col (\d+)', self.scr.text())
        return (int(m.group(1)), int(m.group(2))) if m else None

    def save(self):
        self.keys('\x18\x13', 0.3)

    def quit(self):
        try:
            os.kill(self.pid, signal.SIGTERM)
        except OSError:
            pass
        self.pump(0.3)
        self.reap()

    def reap(self, secs=5):
        end = time.time() + secs
        while time.time() < end:
            try:
                p, st = os.waitpid(self.pid, os.WNOHANG)
            except OSError:
                break
            if p == self.pid:
                self.status = st
                break
            self.pump(0.05)
        else:
            os.kill(self.pid, signal.SIGKILL)
            os.waitpid(self.pid, 0)
            self.check(False, 'the editor did not exit')
        os.close(self.fd)

    def exit(self):
        """C-x C-c, saving nothing; returns how long it took."""
        t = time.time()
        self.keys('\x18\x03', 0.2)
        for _ in range(10):
            if self.shows('Modified buffers exist; exit anyway?'):
                self.keys('yes\r', 0.1)
                break
            if self.shows('Save file'):
                self.keys('!' if False else 'n', 0.1)
                continue
            self.pump(0.1)
        self.reap()
        return time.time() - t

def configure(**kw):
    with open(config_path + '.tmp', 'w') as f:
        json.dump(kw, f)
    os.rename(config_path + '.tmp', config_path)

def write(path, text, newline=None):
    path = os.path.join(work, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', newline='') as f:
        f.write(text)
    return path

def read(path):
    with open(os.path.join(work, path), newline='') as f:
        return f.read()

def uri(path):
    from urllib.parse import quote
    return 'file://' + quote(os.path.realpath(os.path.join(work, path)))

def log():
    out = []
    if os.path.exists(logf):
        with open(logf) as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    pass
    return out

def sent(method, srv=None):
    return [e for e in log() if e.get('method') == method and (srv is None or e['srv'] == srv)]

def server_text(path, srv='clangd'):
    """The text of `path' as the latest server `srv' has it."""
    starts = [e for e in log() if e.get('event') == 'start' and e['srv'] == srv]
    if not starts:
        return None
    f = os.path.join(state, '%s-%d.json' % (srv, starts[-1]['pid']))
    if not os.path.exists(f):
        return None
    with open(f) as fh:
        d = json.load(fh)
    return d.get(uri(path), {}).get('text')

def alive(pid):
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    try:
        with open('/proc/%d/stat' % pid) as f:
            return f.read().split(') ')[1][0] != 'Z'
    except OSError:
        return True

def reset():
    for f in os.listdir(work):
        if f in ('bin', 'nobin', 'home'):
            continue
        p = os.path.join(work, f)
        if os.path.isdir(p):
            import shutil
            shutil.rmtree(p)
        else:
            os.remove(p)
    os.makedirs(state)
    os.makedirs(work + '/proj/.git')
    configure()

ITEMS = [{'label': 'foobar', 'kind': 3, 'detail': 'int foobar (void)'},
         {'label': 'food', 'kind': 6, 'detail': 'double'},
         {'label': 'xyz', 'kind': 6, 'detail': 'never shown'}]

A_C = 'int foobar (void);\n\nint main (void)\n{\n  return 0;\n}\n'

def a_c(line2):
    return A_C.replace('\n\n', '\n' + line2 + '\n', 1)

def start(name, files=('proj/a.c',), **kw):
    ed = Editor(name, files, **kw)
    ed.wait_for(lambda e: sent('textDocument/didOpen'), 5)
    return ed

def test_completion_popup():
    reset()
    write('proj/a.c', A_C)
    configure(items=ITEMS)
    ed = start('popup')
    ed.keys('\x0efo', 0.2)                       # C-n fo, on the empty line
    if not ed.expect(lambda e: e.offers('foobar'), 'no popup as "fo" was typed'):
        ed.quit()
        return
    row = ed.scr.popup_row('foobar')
    ed.check(re.search(r'(^|\s)f foobar +int foobar \(void\)', row) is not None,
             'not icon, label, then detail: %r' % row)
    row2 = ed.scr.popup_row('food')
    ed.check(re.search(r'(^|\s)v food +double', row2) is not None, 'second row %r' % row2)
    ed.check(row2.index('double') + 6 == row.index('(void)') + 6, 'details are not aligned right')
    ed.absent('xyz', 'a candidate that does not match was shown')
    # Typing goes on as usual, and filters.
    ed.keys('od', 0.4)
    ed.expect(lambda e: not e.offers('foobar') and e.offers('food'), 'typing "od" did not filter')
    ed.keys('\x7f\x7f', 0.4)                      # Deleting widens it again.
    ed.expect(lambda e: e.offers('foobar'), 'deleting did not widen the popup')
    # M-n then RET takes the second.
    ed.keys('\x1bn', 0.2)
    ed.keys('\r', 0.3)
    ed.check(not ed.offers('food'), 'the popup stayed after RET')
    ed.save()
    ed.check(read('proj/a.c') == a_c('food'), 'after M-n RET: %r' % read('proj/a.c'))
    # One undo takes the completion back.
    ed.keys('\x1f', 0.3)                         # C-_
    ed.save()
    ed.check(read('proj/a.c') == a_c('fo'), 'undo left %r' % read('proj/a.c'))
    ed.check(server_text('proj/a.c') == a_c('fo'), 'the server has %r' % server_text('proj/a.c'))
    # RET with nothing chosen is a newline; TAB takes the first.
    ed.keys('\x7f\x7ffo', 0.6)
    ed.expect(lambda e: e.offers('foobar'))
    ed.keys('\r', 0.3)
    ed.check(not ed.offers('foobar'), 'the popup stayed after RET')
    ed.keys('fo', 0.6)
    ed.expect(lambda e: e.offers('foobar'))
    ed.keys('\t', 0.3)
    ed.save()
    ed.check(read('proj/a.c') == a_c('fo\nfoobar'), 'RET, then TAB: %r' % read('proj/a.c'))
    # C-g closes it, and it stays closed for the word; space ends it.
    ed.keys(' fo', 0.6)
    ed.expect(lambda e: e.offers('foobar'))
    ed.keys('\x07', 0.3)
    ed.check(not ed.offers('foobar'), 'C-g did not close the popup')
    ed.absent('Quit', 'C-g said Quit as well')
    ed.keys('o', 0.6)
    ed.check(not ed.offers('food'), 'the popup came back for the word dismissed')
    ed.keys(' fo', 0.6)
    ed.expect(lambda e: e.offers('foobar'), 'no popup for the next word')
    ed.keys(' ', 0.4)
    ed.check(not ed.offers('foobar'), 'a space did not close the popup')
    # M-p wraps to the last.
    ed.keys('fo', 0.6)
    ed.expect(lambda e: e.offers('foobar'))
    ed.keys('\x1bp', 0.2)
    ed.keys('\t', 0.3)
    ed.save()
    ed.check(read('proj/a.c') == a_c('fo\nfoobar foo fo food'), 'M-p TAB: %r' % read('proj/a.c'))
    ed.check(server_text('proj/a.c') == read('proj/a.c'), 'the server has %r' % server_text('proj/a.c'))
    ed.quit()

def test_edits():
    reset()
    write('proj/a.c', 'int x;\nal_tail\nwi\nsn\nov\n')
    configure(items=[
        {'label': 'alpha', 'kind': 3,
         'textEdit': {'insert': {'$range': 'word'}, 'replace': {'$range': 'word_full'}, 'newText': 'alpha'}},
        {'label': 'with_include', 'kind': 3, 'textEdit': {'range': {'$range': 'word'}, 'newText': 'with_include'},
         'additionalTextEdits': [{'range': {'$range': 'start'}, 'newText': '#include <x.h>\n'}]},
        {'label': 'snip', 'kind': 15, 'insertTextFormat': 2, 'insertText': 'snip(${1:arg}, $2)$0'},
        {'label': 'overlap', 'kind': 3, 'textEdit': {'range': {'$range': 'word'}, 'newText': 'overlap'},
         'additionalTextEdits': [{'range': {'$range': [5, 0, 5, 1]}, 'newText': 'X'}]}])
    ed = start('edits')
    # Within a word: the insert range of an insertReplaceEdit.
    ed.keys('\x0e\x06\x06', 0.1)                  # C-n C-f C-f: after "al"
    ed.keys('\x1b\t', 0.6)                        # M-TAB
    ed.expect(lambda e: e.offers('alpha'), 'no popup for M-TAB')
    ed.keys('\t', 0.3)
    # additionalTextEdits, above point.
    ed.keys('\x0e\x05', 0.1)                      # C-n C-e: after "wi"
    ed.keys('\x1b\t', 0.6)
    ed.expect(lambda e: e.offers('with_include'))
    ed.keys('\t', 0.3)
    ed.check(ed.where() == (4, 13), 'point after with_include is %r' % (ed.where(),))
    # A snippet comes as plain text.
    ed.keys('\x0e\x05\x1b\t', 0.6)
    ed.expect(lambda e: e.offers('snip'))
    ed.keys('\t', 0.3)
    ed.save()
    want = '#include <x.h>\nint x;\nalpha_tail\nwith_include\nsnip(arg, )\nov\n'
    ed.check(read('proj/a.c') == want, 'after the edits: %r' % read('proj/a.c'))
    # Edits that overlap are refused, and nothing changes.
    ed.keys('\x0e\x05\x1b\t', 0.6)
    ed.expect(lambda e: e.offers('overlap'))
    ed.keys('\t', 0.4)
    ed.expect('not inserted')
    ed.save()
    ed.check(read('proj/a.c') == want, 'overlapping edits changed %r' % read('proj/a.c'))
    caps = sent('initialize')[0]['params']['capabilities']['textDocument']['completion']['completionItem']
    ed.check(caps['snippetSupport'] is False, 'snippets advertised')
    ed.check(caps['insertReplaceSupport'] is True, 'no insertReplaceSupport')
    ed.check(server_text('proj/a.c') == want, 'the server has %r' % server_text('proj/a.c'))
    ed.quit()

def test_utf16_crlf():
    reset()
    text = 'int a;\r\n/* \u00e9\U0001F600 */ ab\r\nint z;\r\n'
    write('proj/u.c', text)
    configure(items=[{'label': 'abc_done', 'kind': 6,
                      'textEdit': {'range': {'$range': 'word'}, 'newText': 'abc_done'}}])
    ed = start('utf16', files=('proj/u.c',))
    ed.keys('\x0e\x05', 0.2)                      # C-n C-e
    ed.keys('c', 0.6)
    ed.expect(lambda e: e.offers('abc_done'))
    ch = sent('textDocument/didChange')
    ed.check(ch and ch[-1]['params']['contentChanges'][0]['range']['start'] == {'line': 1, 'character': 12},
             'the change is not at UTF-16 column 12: %r' % (ch[-1] if ch else None))
    co = sent('textDocument/completion')
    ed.check(co and co[-1]['params']['position'] == {'line': 1, 'character': 13},
             'completion asked at %r' % (co[-1]['params']['position'] if co else None))
    ed.keys('\t', 0.3)
    ed.keys('\x0e\x01x', 0.3)                     # A change on the next line.
    ed.save()
    want = 'int a;\r\n/* \u00e9\U0001F600 */ abc_done\r\nxint z;\r\n'
    ed.check(read('proj/u.c') == want, 'saved %r' % read('proj/u.c'))
    ed.wait_for(lambda e: server_text('proj/u.c') == want, 2)
    ed.check(server_text('proj/u.c') == want, 'the server has %r' % server_text('proj/u.c'))
    ed.check(sent('textDocument/didSave'), 'no didSave')
    ed.quit()

def test_latest_wins():
    reset()
    write('proj/a.c', A_C)
    # The first answer comes last, though cancelled.
    configure(items=[{'label': '{prefix}_r{req}', 'kind': 6}], ignore_cancel=True,
              delays={'textDocument/completion': [900, 50]})
    ed = start('latest wins')
    ed.keys('\x1b>q', 0.15)
    ed.keys('w', 0.5)
    ed.expect(lambda e: e.offers('qw_r2'), 'the second answer was not shown')
    ed.pump(1.2)
    ed.absent('q_r1', 'the first answer, late, was shown')
    ed.check(ed.offers('qw_r2'), 'the late first answer replaced the second')
    cancels = [e['params']['id'] for e in sent('$/cancelRequest')]
    first = sent('textDocument/completion')[0]['id']
    ed.check(first in cancels, 'the first request was not cancelled: %r' % cancels)
    ed.keys('\x07', 0.2)
    # Debounced: typing fast asks once or twice, not for each key.
    n = len(sent('textDocument/completion'))
    configure(items=[{'label': '{prefix}_r{req}', 'kind': 6}])
    ed.keys(' abcdefgh', 0.8)
    asked = len(sent('textDocument/completion')) - n
    ed.check(1 <= asked <= 3, '%d requests for 8 keys typed at once' % asked)
    ed.expect('abcdefgh_r', 'no answer for the last word')
    ed.quit()

def test_definition():
    reset()
    write('proj/a.c', A_C + 'int use = foobar ();\n')
    b = write('proj/b.c', '/* b */\n\nint foobar (void)\n{\n  return 1;\n}\n')
    configure(definition=[{'uri': uri('proj/b.c'), 'range': {'$range': [2, 4, 2, 10]}}])
    ed = start('definition')
    ed.keys('\x1b>\x10\x01' + '\x06' * 12, 0.2)   # On "foobar" in the last line.
    here = ed.where()
    ed.keys('\x1b.', 0.5)
    ed.expect('Definition found')
    ed.expect('b.c')
    ed.check(ed.where() == (3, 5), 'M-. went to %r' % (ed.where(),))
    ed.keys('\x1b,', 0.4)
    ed.check(ed.where() == here, 'M-, went back to %r, not %r' % (ed.where(), here))
    # Several: chosen in a picker, with the lines shown.
    configure(definition=[{'uri': uri('proj/b.c'), 'range': {'$range': [2, 4, 2, 10]}},
                          {'uri': uri('proj/a.c'), 'range': {'$range': [0, 4, 0, 10]}}])
    ed.keys('\x1b.', 0.6)
    ed.expect('Definitions (2)')
    ed.expect('b.c:3:5: int foobar (void)')
    ed.expect('a.c:1:5: int foobar (void);')
    ed.keys('\x0e\r', 0.4)                        # C-n RET: the second.
    ed.check(ed.where() == (1, 5), 'the second definition is at %r' % (ed.where(),))
    ed.keys('\x1b,', 0.3)
    ed.check(ed.where() == here, 'M-, went back to %r' % (ed.where(),))
    # An answer for a point moved since is dropped.
    configure(definition=[{'uri': uri('proj/b.c'), 'range': {'$range': [2, 4, 2, 10]}}],
              delays={'textDocument/definition': 1500})
    # Each key below is typed once the server has the request, well
    # before it answers.
    n = len(sent('textDocument/definition'))
    ed.keys('\x1b.', 0)
    ed.wait_for(lambda e: len(sent('textDocument/definition')) > n, 3)
    ed.keys('\x02', 0)                            # C-b
    ed.expect('the answer was not used', secs=6)
    ed.check(ed.where() == (here[0], here[1] - 1), 'a stale answer moved point to %r' % (ed.where(),))
    # Nor does it jump while the minibuffer is read; it does after.
    n = len(sent('textDocument/definition'))
    ed.keys('\x06\x1b.', 0)
    ed.wait_for(lambda e: len(sent('textDocument/definition')) > n, 3)
    ed.keys('\x1bx', 2.0)
    ed.check(ed.where() == here and ed.shows('M-x'), 'jumped while M-x was read: %r' % (ed.where(),))
    ed.keys('\x07', 0.5)
    ed.expect(lambda e: e.where() == (3, 5), 'no jump once M-x was quit: %r' % (ed.where(),))
    ed.quit()

def test_references():
    reset()
    write('proj/a.c', A_C)
    write('proj/b.c', 'int x = foobar ();\nint y = foobar ();\n')
    configure(references=[{'uri': uri('proj/b.c'), 'range': {'$range': [1, 8, 1, 14]}},
                          {'uri': uri('proj/a.c'), 'range': {'$range': [0, 4, 0, 10]}},
                          {'uri': uri('proj/b.c'), 'range': {'$range': [0, 8, 0, 14]}}])
    ed = start('references')
    ed.keys('\x06\x06\x06\x06\x06', 0.1)
    ed.keys('\x1b?', 0.6)
    ed.expect('References (3)')
    ed.expect('a.c:1:5: int foobar (void);')
    ed.expect('b.c:1:9: int x = foobar ();')
    ed.expect('b.c:2:9: int y = foobar ();')
    ed.keys('\x0e\x0e\r', 0.4)
    ed.check(ed.where() == (2, 9), 'the third reference is at %r' % (ed.where(),))
    ed.expect('b.c')
    ed.keys('\x1b,', 0.3)
    ed.check(ed.where() == (1, 6), 'M-, went to %r' % (ed.where(),))
    configure(references=[])
    ed.keys('\x1b?', 0.6)
    ed.expect('No references found')
    ed.quit()

def rename_files():
    write('proj/a.c', 'int counter;\nint f (void) { return counter + 1; }\n')
    write('proj/b.c', 'extern int counter;\nvoid g (void) { counter = 2; }\n')

RENAMED_A = 'int total;\nint f (void) { return total + 1; }\n'
RENAMED_B = 'extern int total;\nvoid g (void) { total = 2; }\n'

def rename(ed, name='total'):
    ed.keys('\x1bxlsp-rename\r', 0.4)
    ed.expect("Rename `counter' to:")
    ed.keys('\x01\x0b' + name + '\r', 0.8)

def test_rename():
    reset()
    rename_files()
    configure(rename='auto-versioned', rename_files=[os.path.join(work, 'proj/b.c')])
    ed = start('rename')
    ed.keys('\x06\x06\x06\x06\x06', 0.1)
    rename(ed)
    ed.expect("Renamed `counter' to `total': 4 changes in 2 files, not saved yet")
    ed.check(read('proj/b.c').startswith('extern int counter'), 'b.c was written to disk')
    ed.save()
    ed.keys('\x18bb.c\r', 0.3)
    ed.save()
    ed.check(read('proj/a.c') == RENAMED_A, 'a.c is %r' % read('proj/a.c'))
    ed.check(read('proj/b.c') == RENAMED_B, 'b.c is %r' % read('proj/b.c'))
    # Each file's undo takes it back.
    ed.keys('\x1f', 0.2)
    ed.save()
    ed.check(read('proj/b.c').startswith('extern int counter;\nvoid g (void) { counter'),
             'undo in b.c left %r' % read('proj/b.c'))
    ed.quit()

def refused(name, why, setup=None, **cfg):
    reset()
    rename_files()
    configure(**cfg)
    ed = start('rename: ' + name, files=('proj/a.c', 'proj/b.c'))
    ed.keys('\x18ba.c\r', 0.3)
    ed.keys('\x06\x06\x06\x06\x06', 0.1)
    if setup:
        setup(ed)
    rename(ed)
    ed.expect('Rename refused', 'no refusal')
    ed.expect(why)
    # Nothing changed, in either buffer.
    ed.keys('\x18\x13', 0.2)
    ed.expect('No changes need to be saved', 'a.c was changed')
    ed.keys('\x18bb.c\r\x18\x13', 0.3)
    ed.expect('No changes need to be saved', 'b.c was changed')
    ed.quit()

def test_rename_refused():
    b = os.path.join(work, 'proj/b.c')
    refused('version', 'it is for another version of', rename='auto-versioned', version_offset=3)
    refused('resource', 'it would create, rename or delete files',
            rename={'documentChanges': [
                {'textDocument': {'uri': uri('proj/a.c'), 'version': None},
                 'edits': [{'range': {'$range': [0, 4, 0, 11]}, 'newText': 'total'}]},
                {'kind': 'rename', 'oldUri': uri('proj/b.c'), 'newUri': uri('proj/c.c')}]})
    refused('overlap', 'overlap', rename={'changes': {
        uri('proj/a.c'): [{'range': {'$range': [0, 4, 0, 11]}, 'newText': 'total'}],
        uri('proj/b.c'): [{'range': {'$range': [0, 11, 0, 18]}, 'newText': 'total'},
                          {'range': {'$range': [0, 15, 0, 16]}, 'newText': 'x'}]}})
    refused('outside', 'is not in b.c', rename={'changes': {
        uri('proj/a.c'): [{'range': {'$range': [0, 4, 0, 11]}, 'newText': 'total'}],
        uri('proj/b.c'): [{'range': {'$range': [9, 0, 9, 1]}, 'newText': 'x'}]}})
    refused('read-only', 'b.c is read-only', rename='auto',
            setup=lambda ed: ed.keys('\x18bb.c\r\x18\x11\x18ba.c\r', 0.3))

def test_rename_changed_meanwhile():
    reset()
    rename_files()
    configure(rename='auto', delays={'textDocument/rename': 1500})
    ed = start('rename: changed meanwhile', files=('proj/a.c', 'proj/b.c'))
    ed.keys('\x18ba.c\r\x06\x06\x06\x06\x06', 0.2)
    ed.keys('\x1bxlsp-rename\r', 0.4)
    ed.expect("Rename `counter' to:")
    # The change is made once the server has the request, well before
    # it answers.
    ed.keys('\x01\x0btotal\r', 0)
    ed.wait_for(lambda e: sent('textDocument/rename'), 5)
    ed.keys('\x1b>x', 0.2)
    ed.expect('a.c changed since the rename was asked for', secs=6)
    ed.save()
    ed.check(read('proj/a.c') == 'int counter;\nint f (void) { return counter + 1; }\nx\n',
             'a.c is %r' % read('proj/a.c'))
    ed.keys('\x18bb.c\r\x18\x13', 0.3)
    ed.expect('No changes need to be saved', 'b.c was changed')
    ed.quit()

def test_rename_disk_conflict():
    reset()
    rename_files()
    configure(rename='auto')
    ed = start('rename: changed on disk', files=('proj/a.c', 'proj/b.c'))
    # b.c has unsaved changes, and its file is changed by another program.
    ed.keys('\x18bb.c\r\x1b>\r', 0.3)
    elsewhere = 'extern int counter;\n/* changed elsewhere */\n'
    write('proj/b.c', elsewhere)
    ed.keys('\x18ba.c\r\x1b<\x06\x06\x06\x06\x06', 0.3)
    rename(ed)
    ed.expect('Rename refused, nothing changed: b.c changed on disk')
    ed.keys('\x18\x13', 0.2)
    ed.expect('No changes need to be saved', 'a.c was changed')
    ed.check(read('proj/b.c') == elsewhere, 'b.c on disk is %r' % read('proj/b.c'))
    ed.quit()

def test_rename_unreadable():
    c = os.path.join(work, 'proj/c.c')
    def unreadable(ed):
        write('proj/c.c', 'int counter;\n')
        os.chmod(c, 0)
    refused('unreadable', 'cannot read ' + c, setup=unreadable, rename={'changes': {
        uri('proj/a.c'): [{'range': {'$range': [0, 4, 0, 11]}, 'newText': 'total'}],
        uri('proj/c.c'): [{'range': {'$range': [0, 4, 0, 11]}, 'newText': 'total'}]}})
    os.chmod(c, 0o644)

def test_rename_read_error():
    # A file that may be read, by its permissions, but whose reading
    # fails (with EIO).
    if not os.path.isfile('/proc/self/mem'):
        return
    refused('read error', 'cannot read /proc/self/mem', rename={'changes': {
        uri('proj/a.c'): [{'range': {'$range': [0, 4, 0, 11]}, 'newText': 'total'}],
        'file:///proc/self/mem': [{'range': {'$range': [0, 0, 0, 0]}, 'newText': 'x'}]}})

def test_servers():
    reset()
    write('proj/a.c', A_C)
    write('proj/c.py', 'import os\n')
    write('sub/s.c', 'int s;\n')
    write('sub/.git', 'gitdir: ../proj/.git/worktrees/sub\n')
    write('lone/x.h', 'int x;\n')
    ed = Editor('servers', ['proj/a.c', 'proj/c.py', 'sub/s.c', 'lone/x.h'])
    ed.wait_for(lambda e: len(sent('textDocument/didOpen')) >= 4, 6)
    inits = {(e['srv'], e['params']['rootUri']) for e in sent('initialize')}
    want = {('clangd', uri('proj')), ('pyright-langserver', uri('proj')), ('clangd', uri('sub')),
            ('clangd', None)}
    ed.check(inits == want, 'servers started: %r' % inits)
    starts = [e for e in log() if e.get('event') == 'start']
    py = [e for e in starts if e['srv'] == 'pyright-langserver']
    ed.check(py and py[0]['argv'][2:] == ['--stdio'], 'pyright-langserver run as %r' % (py[0]['argv'] if py else None))
    langs = {e['params']['textDocument']['languageId'] for e in sent('textDocument/didOpen')}
    ed.check(langs == {'c', 'python'}, 'languages %r' % langs)
    ed.keys('\x1bxlsp-describe\r', 0.5)
    ed.expect('root: ' + os.path.realpath(work + '/sub'))
    ed.expect('(single files)')
    pids = [e['pid'] for e in starts]
    t = ed.exit()
    ed.check(t < 2.5, 'exiting took %.1f s' % t)
    ed.check(len(sent('shutdown')) == 4 and len(sent('exit')) == 4, 'not all servers were shut down')
    ed.check(not any(alive(p) for p in pids), 'servers left running')

def test_missing():
    reset()
    write('proj/c.py', 'import os\n')
    ed = Editor('missing', ['proj/c.py'], path=work + '/nobin')
    ed.keys('imp', 1.0)
    ed.absent('not on PATH', 'a missing server was reported unasked')
    ed.keys('\x1b.', 0.8)
    ed.expect('pyright-langserver, the language server for Python, is not on PATH')
    ed.keys('\x06', 0.4)
    ed.keys('a', 0.8)
    ed.absent('not on PATH', 'reported again unasked')
    ed.quit()

def test_crash():
    reset()
    write('proj/a.c', A_C)
    configure(crash='textDocument/definition', definition=[{'uri': '{doc_uri}', 'range': {'$range': [2, 4, 2, 8]}}])
    ed = start('crash')
    first = [e['pid'] for e in log() if e.get('event') == 'start']
    ed.keys('\x1b.', 1.0)
    ed.expect('clangd exited before it answered: exited with code 3: fake: crashing on purpose')
    configure(definition=[{'uri': '{doc_uri}', 'range': {'$range': [2, 4, 2, 8]}}])
    ed.keys('\x1b.', 1.5)                         # Started again when asked.
    ed.expect('Definition found', secs=5)
    ed.check(ed.where() == (3, 5), 'went to %r' % (ed.where(),))
    starts = [e['pid'] for e in log() if e.get('event') == 'start']
    ed.check(len(starts) == 2 and not alive(first[0]), 'servers: %r' % starts)
    # M-! still works, and has its own exit status, with the server running.
    ed.keys('\x1b!echo shell-ok; exit 3\r', 0.8)
    ed.expect('shell-ok')
    ed.keys('\x1bxlsp-restart\r', 1.5)
    ed.expect('Restarting clangd')
    ed.wait_for(lambda e: len([x for x in log() if x.get('event') == 'start']) == 3, 4)
    starts = [e['pid'] for e in log() if e.get('event') == 'start']
    ed.check(len(starts) == 3 and not alive(starts[1]), 'after lsp-restart: %r' % starts)
    ed.quit()

def test_init_error():
    reset()
    write('proj/a.c', A_C)
    configure(init_error='no compilation database')
    ed = Editor('init error', ['proj/a.c'])
    ed.keys('\x1b.', 1.5)
    ed.expect('failed to start: no compilation database')
    ed.quit()

def test_stuck_server():
    reset()
    write('proj/a.c', A_C)
    configure(ignore_shutdown=True, grandchild=True)
    ed = start('stuck server')
    ev = [e for e in log() if e.get('event') in ('start', 'grandchild')]
    t = ed.exit()
    ed.check(t < 3.5, 'exiting took %.1f s' % t)
    pids = [e.get('pid') if e['event'] == 'start' else e['child'] for e in ev]
    time.sleep(0.3)
    ed.check(len(pids) == 2 and not any(alive(p) for p in pids), 'left running: %r' % pids)

def test_backpressure():
    reset()
    big = ''.join('int v%06d = %d; /* padding padding padding */\n' % (i, i) for i in range(60000))
    write('proj/big.c', big)
    configure(stall=4, fragment=True, stderr_bytes=1 << 20,
              items=[{'label': 'zz_done', 'kind': 6}], many_items=3000, many_detail=150)
    ed = Editor('backpressure', ['proj/big.c'])
    ed.wait_for(lambda e: any(x.get('event') == 'stall' for x in log()), 6)
    ed.check(any(x.get('event') == 'stall' for x in log()), 'the server did not stall')
    # Keys are answered at once while the server reads nothing.
    slow = 0
    for c in 'hello':
        t = time.time()
        os.write(ed.fd, c.encode())
        ed.wait_for(lambda e: e.scr.row_with('hello'[:'hello'.index(c) + 1]) is not None, 2)
        slow = max(slow, time.time() - t)
    ed.check(slow < 0.5, 'a key took %.2f s while the server was stuck' % slow)
    ed.keys('\x1b>zz', 0.2)
    ed.expect('zz_done', 'no completion once the server read again', secs=12)
    ed.expect('zz_many_00000')
    ed.keys('\x07', 0.2)
    ed.save()
    # Saving may add a final newline, which the server is sent too.
    want = read('proj/big.c')
    ed.check(want.rstrip('\n') == 'hello' + big + 'zz', 'big.c was saved as another text')
    ed.wait_for(lambda e: server_text('proj/big.c') == want, 10)
    got = server_text('proj/big.c')
    if got != want:
        n = next((i for i, (a, b) in enumerate(zip(got or '', want)) if a != b), min(len(got or ''), len(want)))
        ed.check(False, 'the server has another text: %s chars, not %d, from %d: %r' %
                 (None if got is None else len(got), len(want), n, (got or '')[n:n + 40]))
    ed.quit()

# About 2 MB of C.
BIG = ''.join('int w%06d = %d; /* filler filler filler filler filler */\n' % (i, i) for i in range(35000))

def peak_memory(pid):
    with open('/proc/%d/status' % pid) as f:
        for line in f:
            if line.startswith('VmHWM:'):
                return int(line.split()[1]) * 1024
    return 0

def yank_and_undo(ed, times):
    """With BIG copied and point at the start, yank it and undo that,
    `times' times: 6 MB of changes each. The longest a key took to be
    shown, in seconds."""
    slow = 0
    for _ in range(times):
        for key, done in (('\x19', lambda e: (e.where() or (1, 0))[0] > 1),
                          ('\x1f', lambda e: (e.where() or (0, 0))[0] == 1)):
            t = time.time()
            os.write(ed.fd, key.encode())
            ed.wait_for(done, 5)
            slow = max(slow, time.time() - t)
    return slow

def test_init_stall_edits():
    reset()
    write('proj/big.c', BIG)
    write('proj/big.txt', BIG)
    # The same edits with no server: what the editor itself keeps, as
    # undo history.
    ed = Editor('edits with no server', ['proj/big.txt'])
    ed.keys('\x1b<\x18h\x1bw', 0.5)
    before = peak_memory(ed.pid)
    yank_and_undo(ed, 25)
    plain = peak_memory(ed.pid) - before
    ed.quit()
    configure(init_stall=10)
    ed = Editor('edits while starting', ['proj/big.c'])
    ed.wait_for(lambda e: any(x.get('event') == 'init_stall' for x in log()), 5)
    ed.keys('\x1b<\x18h\x1bw', 0.5)
    before = peak_memory(ed.pid)
    slow = yank_and_undo(ed, 25)
    ed.check(slow < 0.5, 'a key took %.2f s while the server was starting' % slow)
    # A definition asked for meanwhile is replaced by the references.
    ed.keys('\x1b.', 0.2)
    ed.keys('\x1b?', 0.2)
    ed.check(not sent('initialize'), 'the server read before its stall was over')
    grew = peak_memory(ed.pid) - before
    if os.environ.get('LSP_TEST_VERBOSE'):
        print('init_stall_edits: slowest key %.3f s, memory grew %.1f MB, %.1f MB with no server' %
              (slow, grew / 1048576, plain / 1048576), file=sys.stderr)
    ed.check(grew - plain < (24 << 20), 'memory grew by %d MB while the server started, %d MB with no server' %
             (grew >> 20, plain >> 20))
    ed.wait_for(lambda e: sent('textDocument/references'), 15)
    ed.check(server_text('proj/big.c') == BIG, 'the server has another text')
    opens, changes = sent('textDocument/didOpen'), sent('textDocument/didChange')
    ed.check(len(opens) == 1 and not changes, '%d opens and %d changes sent' % (len(opens), len(changes)))
    ed.check(not sent('textDocument/definition'), 'the replaced definition request was sent')
    ed.check(sent('textDocument/references'), 'no references request')
    t = ed.exit()
    ed.check(t < 2.5, 'exiting took %.1f s' % t)

def test_stall_edits():
    reset()
    write('proj/big.c', BIG)
    configure(stall=8)
    ed = Editor('edits while the server reads nothing', ['proj/big.c'])
    ed.wait_for(lambda e: any(x.get('event') == 'stall' for x in log()), 6)
    ed.keys('\x1b<\x18h\x1bw', 0.5)
    slow = yank_and_undo(ed, 25)
    ed.check(slow < 0.5, 'a key took %.2f s while the server read nothing' % slow)
    ed.check(any(x.get('event') == 'stall' for x in log()) and not sent('textDocument/didOpen'),
             'the server read before its stall was over')
    ed.wait_for(lambda e: server_text('proj/big.c') == BIG, 20)
    ed.check(server_text('proj/big.c') == BIG, 'the server has another text')
    changes = sent('textDocument/didChange')
    if os.environ.get('LSP_TEST_VERBOSE'):
        print('stall_edits: slowest key %.3f s, %d changes sent' % (slow, len(changes)), file=sys.stderr)
    ed.check(len(changes) <= 2, '%d changes sent, not merged' % len(changes))
    ed.absent('stopped reading', 'the server was given up')
    ed.quit()

def test_large_file():
    reset()
    write('proj/huge.c', ('/* ' + 'x' * 96 + ' */\n') * 90000)
    ed = Editor('large file', ['proj/huge.c'])
    ed.keys('\x1b.', 1.5)
    ed.expect('is too large for clangd (over 8 MB)')
    ed.check(not sent('textDocument/didOpen'), 'a large file was sent')
    ed.quit()

tests = [(n[5:], f) for n, f in list(globals().items()) if n.startswith('test_')]
for n, f in tests:
    if only and n not in only:
        continue
    t = time.time()
    try:
        f()
    except Exception as e:
        import traceback
        failed.append('%s: %s' % (n, traceback.format_exc()))
    if os.environ.get('LSP_TEST_VERBOSE'):
        print('%s: %.1f s' % (n, time.time() - t), file=sys.stderr)

print('\n\n'.join(failed))
sys.exit(1 if failed else 0)
