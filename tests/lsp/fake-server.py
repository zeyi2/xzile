#!/usr/bin/env python3
# A fake language server for the tests of the LSP client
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

# Usage: fake-server.py NAME [ARGS...]
#
# Speaks LSP on its standard input and output, as clangd or
# pyright-langserver would (NAME says which), deterministically: what
# it answers is in the JSON file $FAKE_LSP_CONFIG, read again for each
# message so that a test can change it as it goes. Its keys, at the
# top level or under NAME (which wins):
#
#   items        completion items; see expand() for the placeholders
#   incomplete   isIncomplete of completion answers
#   delays       {method: ms or [ms, ...]}: the Nth request of a method
#                waits the Nth delay (the last, after)
#   ignore_cancel  answer cancelled requests anyway, late
#   definition, references   lists of locations
#   rename       "auto", "auto-versioned" (documentChanges, with the
#                versions of the open documents plus "version_offset"),
#                or a WorkspaceEdit
#   rename_files files, not open, that "auto" renames in too
#   crash        a method: exit with code 3, after a line on stderr
#   init_error   a message: initialize fails with it
#   ignore_shutdown  never answer shutdown, nor exit on exit or SIGTERM
#   stall        seconds without reading, once initialized
#   init_stall   seconds without reading, from the start
#   stderr_bytes write this much on stderr at the start
#   fragment     write each message in small pieces, slowly
#   grandchild   start a process that sleeps, as servers start helpers
#   no_rename    do not offer renames
#
# Every message read is logged, one JSON object a line, in
# $FAKE_LSP_LOG, with long strings cut short; and after every change,
# the documents' text is written to $FAKE_LSP_STATE/NAME-PID.json.

import json, os, re, select, signal, subprocess, sys, time

name = sys.argv[1] if len(sys.argv) > 1 else 'fake'
config_path = os.environ.get('FAKE_LSP_CONFIG')
log_path = os.environ.get('FAKE_LSP_LOG')
state_dir = os.environ.get('FAKE_LSP_STATE')
pid = os.getpid()

docs = {}           # uri -> {'version': n, 'text': str}
pending = []        # [due, id, method, message]
counts = {}
root_uri = None
stall_until = 0
shutdown_asked = False

def config():
    try:
        with open(config_path) as f:
            c = json.load(f)
    except Exception:
        c = {}
    own = c.get(name, {})
    c = dict(c)
    c.update(own)
    return c

def short(v):
    if isinstance(v, str):
        return v if len(v) <= 2000 else '<%d chars>' % len(v)
    if isinstance(v, list):
        return [short(x) for x in v[:200]]
    if isinstance(v, dict):
        return {k: short(x) for k, x in v.items()}
    return v

def log(**kw):
    if not log_path:
        return
    kw.update(srv=name, pid=pid, t=time.time())
    with open(log_path, 'a') as f:
        f.write(json.dumps(short(kw)) + '\n')

def dump_state():
    if not state_dir:
        return
    path = os.path.join(state_dir, '%s-%d.json' % (name, pid))
    with open(path + '.tmp', 'w') as f:
        json.dump(docs, f)
    os.rename(path + '.tmp', path)

def send(obj):
    body = json.dumps(obj).encode()
    data = b'Content-Length: %d\r\n\r\n' % len(body) + body
    if config().get('fragment'):
        i = 0
        while i < len(data):
            n = 7 if i < 40 else 4093
            os.write(1, data[i:i + n])
            i += n
            time.sleep(0.002)
    else:
        view = memoryview(data)
        while view:
            n = os.write(1, view)
            view = view[n:]

# Positions: lines end at \r\n, \n or \r; columns are UTF-16 units.
def line_starts(text):
    starts = [0]
    i = 0
    while i < len(text):
        c = text[i]
        if c == '\r' and i + 1 < len(text) and text[i + 1] == '\n':
            i += 2
            starts.append(i)
        elif c in '\r\n':
            i += 1
            starts.append(i)
        else:
            i += 1
    return starts

def line_end(text, start):
    i = start
    while i < len(text) and text[i] not in '\r\n':
        i += 1
    return i

def units(s):
    return len(s.encode('utf-16-le')) // 2

def to_index(text, pos):
    starts = line_starts(text)
    line, col = pos['line'], pos['character']
    if line >= len(starts):
        raise ValueError('line %d past the end' % line)
    i, end, u = starts[line], line_end(text, starts[line]), 0
    while i < end and u < col:
        u += units(text[i])
        i += 1
    if u > col:
        raise ValueError('column %d in a character' % col)
    return i

def to_pos(text, index):
    starts = line_starts(text)
    line = 0
    while line + 1 < len(starts) and starts[line + 1] <= index:
        line += 1
    return {'line': line, 'character': units(text[starts[line]:index])}

WORD = re.compile(r'[A-Za-z0-9_]')

def word_at(text, index):
    s = index
    while s > 0 and WORD.match(text[s - 1]):
        s -= 1
    e = index
    while e < len(text) and WORD.match(text[e]):
        e += 1
    return s, e

def expand(v, ctx):
    """Placeholders: {prefix} (the word before point), {req} (which
    request this is), {root_uri}, {doc_uri}; {"$range": "word"} (the
    word before point), "word_full" (all the word), "start" (0:0), and
    {"$range": [l, c, l, c]}."""
    if isinstance(v, str):
        for k in ('prefix', 'req', 'root_uri', 'doc_uri'):
            v = v.replace('{%s}' % k, str(ctx.get(k, '')))
        return v
    if isinstance(v, list):
        return [expand(x, ctx) for x in v]
    if isinstance(v, dict):
        if '$range' in v:
            r = v['$range']
            if r == 'word':
                return {'start': ctx['word_start'], 'end': ctx['pos']}
            if r == 'word_full':
                return {'start': ctx['word_start'], 'end': ctx['word_end']}
            if r == 'start':
                return {'start': {'line': 0, 'character': 0}, 'end': {'line': 0, 'character': 0}}
            return {'start': {'line': r[0], 'character': r[1]}, 'end': {'line': r[2], 'character': r[3]}}
        return {k: expand(x, ctx) for k, x in v.items()}
    return v

def context_of(params, req):
    uri = params['textDocument']['uri']
    text = docs[uri]['text']
    i = to_index(text, params['position'])
    s, e = word_at(text, i)
    return {'prefix': text[s:i], 'req': req, 'root_uri': root_uri or '', 'doc_uri': uri,
            'pos': params['position'], 'word_start': to_pos(text, s), 'word_end': to_pos(text, e),
            'word': text[s:e]}

def uri_path(uri):
    from urllib.parse import unquote
    return unquote(uri[len('file://'):])

def path_uri(path):
    from urllib.parse import quote
    return 'file://' + quote(path)

def rename(params, c):
    ctx = context_of(params, 0)
    word, new = ctx['word'], params['newName']
    if not word:
        return None
    spec = c.get('rename')
    if not isinstance(spec, str):
        return expand(spec, ctx)
    texts = {u: d['text'] for u, d in docs.items()}
    for p in c.get('rename_files', []):
        u = path_uri(p)
        if u not in texts:
            with open(p, newline='') as f:
                texts[u] = f.read()
    pat = re.compile(r'(?<![A-Za-z0-9_])%s(?![A-Za-z0-9_])' % re.escape(word))
    edits = {}
    for u, t in texts.items():
        es = [{'range': {'start': to_pos(t, m.start()), 'end': to_pos(t, m.end())}, 'newText': new}
              for m in pat.finditer(t)]
        if es:
            edits[u] = es
    if spec == 'auto':
        return {'changes': edits}
    off = c.get('version_offset', 0)
    return {'documentChanges': [
        {'textDocument': {'uri': u, 'version': docs[u]['version'] + off if u in docs else None}, 'edits': es}
        for u, es in edits.items()]}

def respond(mid, method, params):
    c = config()
    if method == 'textDocument/completion':
        ctx = context_of(params, counts.get(method, 0))
        items = expand(c.get('items', []), ctx)
        n = c.get('many_items', 0)
        items += [{'label': '%s_many_%05d' % (ctx['prefix'], k), 'kind': 6,
                   'detail': 'x' * c.get('many_detail', 10)} for k in range(n)]
        return {'isIncomplete': bool(c.get('incomplete')), 'items': items}
    if method == 'textDocument/definition':
        return expand(c.get('definition', []), context_of(params, 0))
    if method == 'textDocument/references':
        return expand(c.get('references', []), context_of(params, 0))
    if method == 'textDocument/rename':
        return rename(params, c)
    return None

def delay_of(method, c):
    d = c.get('delays', {}).get(method, 0)
    if isinstance(d, list):
        k = counts.get(method, 1) - 1
        d = d[min(k, len(d) - 1)] if d else 0
    return d / 1000.0

def handle(msg):
    global root_uri, stall_until, shutdown_asked
    method, mid, params = msg.get('method'), msg.get('id'), msg.get('params')
    c = config()
    if method is None:
        log(event='reply', id=mid, result=msg.get('result'), error=msg.get('error'))
        return
    log(event='recv', method=method, id=mid, params=params)
    if method == c.get('crash'):
        sys.stderr.write('fake: crashing on purpose in %s\n' % method)
        sys.stderr.flush()
        os._exit(3)
    if method == 'initialize':
        root_uri = params.get('rootUri')
        if c.get('init_error'):
            send({'jsonrpc': '2.0', 'id': mid, 'error': {'code': -32603, 'message': c['init_error']}})
            return
        caps = {'textDocumentSync': {'openClose': True, 'change': c.get('sync', 2), 'save': True},
                'completionProvider': {'triggerCharacters': ['.', '>', ':']},
                'definitionProvider': True, 'referencesProvider': True}
        if not c.get('no_rename'):
            caps['renameProvider'] = True
        send({'jsonrpc': '2.0', 'id': mid, 'result': {'capabilities': caps, 'serverInfo': {'name': name}}})
        return
    if method == 'initialized':
        if c.get('stall'):
            stall_until = time.time() + c['stall']
            log(event='stall', secs=c['stall'])
        send({'jsonrpc': '2.0', 'method': 'window/logMessage', 'params': {'type': 3, 'message': 'hello'}})
        send({'jsonrpc': '2.0', 'id': 'cfg-1', 'method': 'workspace/configuration',
              'params': {'items': [{'section': name}]}})
        return
    if method == 'textDocument/didOpen':
        td = params['textDocument']
        docs[td['uri']] = {'version': td['version'], 'text': td['text']}
        dump_state()
        return
    if method == 'textDocument/didChange':
        uri = params['textDocument']['uri']
        d = docs[uri]
        for ch in params['contentChanges']:
            if 'range' in ch:
                t = d['text']
                s, e = to_index(t, ch['range']['start']), to_index(t, ch['range']['end'])
                d['text'] = t[:s] + ch['text'] + t[e:]
            else:
                d['text'] = ch['text']
        d['version'] = params['textDocument']['version']
        dump_state()
        return
    if method == 'textDocument/didClose':
        docs.pop(params['textDocument']['uri'], None)
        dump_state()
        return
    if method == '$/cancelRequest':
        cid = params['id']
        for p in pending:
            if p[1] == cid and not c.get('ignore_cancel'):
                pending.remove(p)
                send({'jsonrpc': '2.0', 'id': cid, 'error': {'code': -32800, 'message': 'cancelled'}})
                break
        return
    if method == 'shutdown':
        shutdown_asked = True
        if not c.get('ignore_shutdown'):
            send({'jsonrpc': '2.0', 'id': mid, 'result': None})
        return
    if method == 'exit':
        if not c.get('ignore_shutdown'):
            sys.exit(0 if shutdown_asked else 1)
        return
    if mid is None:
        return
    counts[method] = counts.get(method, 0) + 1
    pending.append([time.time() + delay_of(method, c), mid, method, params])

def answer_due():
    now = time.time()
    for p in sorted(pending, key=lambda p: p[0]):
        if p[0] > now:
            break
        pending.remove(p)
        try:
            result = respond(p[1], p[2], p[3])
            send({'jsonrpc': '2.0', 'id': p[1], 'result': result})
        except Exception as e:
            send({'jsonrpc': '2.0', 'id': p[1], 'error': {'code': -32603, 'message': 'fake: %s' % e}})

def main():
    global stall_until
    c = config()
    if c.get('init_stall'):
        stall_until = time.time() + c['init_stall']
        log(event='init_stall', secs=c['init_stall'])
    if c.get('ignore_shutdown'):
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    log(event='start', argv=sys.argv, cwd=os.getcwd())
    if c.get('grandchild'):
        child = subprocess.Popen(['sleep', '60'])
        log(event='grandchild', child=child.pid)
    if c.get('stderr_bytes'):
        line = b'fake: noise on stderr ' + b'.' * 100 + b'\n'
        n = 0
        while n < c['stderr_bytes']:
            os.write(2, line)
            n += len(line)
    buf = b''
    while True:
        now = time.time()
        timeout = 0.5
        if pending:
            timeout = max(0, min(timeout, min(p[0] for p in pending) - now))
        stalled = now < stall_until
        if stalled:
            timeout = min(timeout, stall_until - now)
        r = select.select([] if stalled else [0], [], [], timeout)[0]
        if r:
            # All there is to read, so that cancellations are seen
            # before what they cancel is answered.
            data = os.read(0, 65536)
            if not data:
                log(event='eof')
                return
            buf += data
            while select.select([0], [], [], 0)[0]:
                data = os.read(0, 65536)
                if not data:
                    break
                buf += data
            while time.time() >= stall_until:
                h = buf.find(b'\r\n\r\n')
                if h < 0:
                    break
                m = re.search(rb'Content-Length: *(\d+)', buf[:h], re.I)
                n = int(m.group(1))
                if len(buf) < h + 4 + n:
                    break
                body = buf[h + 4:h + 4 + n]
                buf = buf[h + 4 + n:]
                handle(json.loads(body))
        answer_due()

main()
