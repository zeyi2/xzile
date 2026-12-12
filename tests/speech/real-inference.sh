#!/bin/sh
# Real speech recognition with xzile-speech and its model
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

# Run by `make check-speech', with XZILE_SPEECH set to the helper and
# WHISPER_SAMPLES to whisper.cpp's samples directory. It needs the
# model, which it does not download: speech-input does, or
#   src/xzile-speech download ~/.xzile.d/speech/ggml-large-v3-turbo.bin
# MODEL names another copy. SPEECH_WAV and SPEECH_EXPECT add a test
# of your own: a WAV file, and words its text must contain, such as
#   SPEECH_WAV=zh.wav SPEECH_EXPECT=星期三 make check-speech
# The helper transcribes whisper.cpp's recording of John F. Kennedy as
# a file, and as if it were the microphone (XZILE_SPEECH_FILE); it must
# hear nothing at all in silence, and keep a short phrase that whisper
# also makes up from silence, "Thank you", when it is said: spoken by
# say(1) on macOS, else by ffmpeg's flite or espeak, if there. Prints
# what it does, and why it fails.

set -u

helper=${XZILE_SPEECH:-src/xzile-speech}
samples=${WHISPER_SAMPLES:-build/speech/whisper.cpp-1.9.5/samples}
model=${MODEL:-$HOME/.xzile.d/speech/ggml-large-v3-turbo.bin}
fails=0

fail () {
	echo "FAIL: $*"
	fails=$((fails + 1))
}

if [ ! -x "$helper" ]; then
	echo "FAIL: no $helper; build it with \`make speech'"
	exit 1
fi
if [ ! -f "$model" ]; then
	echo "FAIL: no model at $model; download it with"
	echo "  $helper download $model"
	exit 1
fi
"$helper" --version || fail "$helper --version"

work=$(mktemp -d "${TMPDIR:-/tmp}/xzile-speech-real.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT

# What the helper said, on lines of its protocol only.
said () {
	sed -n 's/^@xzs //p' "$1"
}

# The words of the text, lowercase and without punctuation.
words () {
	said "$1" | sed -n 's/^text //p' | tr 'A-Z' 'a-z' | tr -d '.,;:!?'
}

jfk=$samples/jfk.wav
want="ask not what your country can do for you"

echo "Transcribing $jfk"
start=$(date +%s)
"$helper" transcribe "$model" "$jfk" > "$work/file.out" 2>&1
status=$?
echo "  $(($(date +%s) - start)) s: $(said "$work/file.out" | grep '^text ')"
[ $status -eq 0 ] || fail "transcribe exited with $status: $(tail -n 3 "$work/file.out")"
said "$work/file.out" | grep -q '^state transcribing$' || fail "transcribe did not say it was transcribing"
words "$work/file.out" | grep -q "$want" || fail "transcribe did not hear \"$want\""

echo "Recording $jfk as if from the microphone"
XZILE_SPEECH_FILE=$jfk "$helper" record "$model" > "$work/record.out" 2>&1
status=$?
[ $status -eq 0 ] || fail "record exited with $status: $(tail -n 3 "$work/record.out")"
levels=$(said "$work/record.out" | grep -c '^level ')
kinds=$(said "$work/record.out" | sed -n 's/^level \([0-9]*\) .*/\1/p' | sort -u | grep -c '')
echo "  $levels levels, $kinds different: $(said "$work/record.out" | grep '^text ')"
[ "$levels" -ge 150 ] || fail "only $levels levels in 11 seconds of recording"
[ "$kinds" -ge 10 ] || fail "only $kinds different levels: the waveform would be flat"
said "$work/record.out" | grep -q '^ready$' || fail "record did not say the model was ready"
words "$work/record.out" | grep -q "$want" || fail "record did not hear \"$want\""

# Three seconds of 16 kHz 16-bit mono silence.
silence=$work/silence.wav
{ printf 'RIFF\044\167\001\000WAVEfmt \020\000\000\000\001\000\001\000\200\076\000\000'
  printf '\000\175\000\000\002\000\020\000data\000\167\001\000'
  head -c 96000 /dev/zero; } > "$silence"
echo "Recording silence"
XZILE_SPEECH_FILE=$silence "$helper" record "$model" > "$work/silence.out" 2>&1
status=$?
echo "  $(said "$work/silence.out" | grep -v '^level \|^progress ' | tr '\n' ' ')"
[ $status -eq 0 ] || fail "record of silence exited with $status"
said "$work/silence.out" | grep -q '^empty$' || fail "silence was not taken for nothing said"
said "$work/silence.out" | grep -q '^silent$' || fail "an all-zero microphone was not reported"
said "$work/silence.out" | grep -q '^text ' && fail "text from silence: $(said "$work/silence.out" | grep '^text ')"

if command -v python3 >/dev/null 2>&1; then
	echo "Sharing the microphone, cancelling and recording again"
	XZILE_SPEECH_FILE=$silence python3 - "$helper" "$model" <<'PY' || fail 'shared speech service'
import os, socket, subprocess, sys, tempfile, time

def connect():
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(30)
    s.connect(path)
    return s

with tempfile.TemporaryDirectory(dir='/tmp') as home:
    path = home + '/.xzile.d/speech/service.sock'
    os.makedirs(os.path.dirname(path), mode=0o700)
    server = subprocess.Popen([sys.argv[1], 'serve', sys.argv[2]], env=dict(os.environ, HOME=home))
    try:
        deadline = time.monotonic() + 5
        while not os.path.exists(path):
            assert server.poll() is None and time.monotonic() < deadline
            time.sleep(.01)
        with connect() as owner:
            assert owner.recv(1) == b'?'
            owner.sendall(b'R')
            with owner.makefile('rb') as stream:
                assert stream.readline() == b'@xzs state recording\n'
                with connect() as other:
                    with other.makefile('rb') as reply:
                        assert reply.read() == b'@xzs error Speech service busy\n\1'
                assert stream.readline().startswith(b'@xzs level ')
        # Closing the owner cancels it; allow one level tick to notice.
        time.sleep(.2)
        with connect() as owner:
            assert owner.recv(1) == b'?'
            owner.sendall(b'R')
            with owner.makefile('rb') as stream:
                assert stream.readline() == b'@xzs state recording\n'
                owner.sendall(b'S')
                assert stream.read().endswith(b'@xzs empty\n\0')
    finally:
        server.terminate()
        server.wait()
PY
fi

# A legitimate short phrase, a second long.
short=$work/thanks.wav
if [ "$(uname -s)" = Darwin ] && command -v say >/dev/null 2>&1; then
	say -o "$short" --file-format=WAVE --data-format=LEI16@16000 "Thank you." 2>/dev/null
elif command -v ffmpeg >/dev/null 2>&1 &&
	ffmpeg -hide_banner -loglevel error -y -f lavfi -i 'flite=text=Thank you.' \
		-ar 16000 -ac 1 -c:a pcm_s16le "$short" 2>/dev/null; then
	:
elif command -v espeak-ng >/dev/null 2>&1; then
	espeak-ng -w "$short" "Thank you." 2>/dev/null
elif command -v espeak >/dev/null 2>&1; then
	espeak -w "$short" "Thank you." 2>/dev/null
fi
if [ -s "$short" ]; then
	echo "Recording a short \"Thank you.\""
	XZILE_SPEECH_FILE=$short "$helper" record "$model" > "$work/short.out" 2>&1
	status=$?
	echo "  $(said "$work/short.out" | grep '^text \|^empty\|^error ')"
	[ $status -eq 0 ] || fail "record of \"Thank you.\" exited with $status"
	words "$work/short.out" | grep -q "thank you" || fail "\"Thank you.\" was not kept"
else
	echo "SKIP: a short phrase: no say, ffmpeg with flite, or espeak to speak it"
fi

if [ -n "${SPEECH_WAV:-}" ]; then
	echo "Transcribing $SPEECH_WAV"
	"$helper" transcribe "$model" "$SPEECH_WAV" > "$work/own.out" 2>&1
	echo "  $(said "$work/own.out" | grep '^text \|^empty\|^error ')"
	said "$work/own.out" | grep '^text ' | grep -q -- "${SPEECH_EXPECT:-}" ||
		fail "$SPEECH_WAV: no \"${SPEECH_EXPECT:-}\" in the text"
fi

if [ $fails -gt 0 ]; then
	echo "$fails failed"
	exit 1
fi
echo "speech recognition tests passed"
