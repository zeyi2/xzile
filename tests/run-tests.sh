#!/bin/sh
# Run the XZile test suite
#
# Copyright (c) 2009-2021 Free Software Foundation, Inc.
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

# Usage: run-tests.sh [OPTIONS] [TEST.el|TEST.test...]
#
# Options:
#   -s, --suite SUITE   Run a named suite (repeatable or comma-separated).
#   -j, --jobs N        Parallel workers (1 = serial, auto = up to 8 CPUs).
#   -v, --verbose       Print each test as it finishes.
#       --list-suites   List available test suites and exit.
#   -h, --help          Show this help and exit.
#
# With no suites or files, runs the `all' suite. Each TEST.el copies an
# input file, edits it with the commands in TEST.el, and compares the
# result with TEST.output. The editor must exit successfully and print
# nothing on stderr. A TEST.test is a shell script that runs the editor
# itself, given in $XZILE; it prints why if it fails. Set XZILE to the
# editor to test (default: src/xzile), and JOBS to override -j.
#
# N.B. Tests that use execute-kbd-macro must note that keyboard input
# is only evaluated once the script has finished running.

srcdir=$(cd "$(dirname "$0")/.." && pwd)
editor=${XZILE:-src/xzile}
case $editor in
	/*) ;;
	*) editor=$(pwd)/$editor ;;
esac

TERM=${TERM_FOR_TESTS:-vt100}
export TERM

# M-x shell runs $SHELL.
SHELL=/bin/sh
export SHELL

usage () {
	cat <<'EOF_USAGE'
Usage: run-tests.sh [OPTIONS] [TEST.el|TEST.test...]

Options:
  -s, --suite SUITE   Run named suite(s); repeatable or comma-separated
  -j, --jobs N        Parallel workers (1 = serial, auto = up to 8 CPUs)
  -v, --verbose       Print each test as it finishes
      --list-suites   List available suites and exit
  -h, --help          Show this help and exit

Environment:
  XZILE               Editor binary to test (default: src/xzile)
  JOBS                Default for --jobs (empty or "auto" = auto-detect)
  TERM_FOR_TESTS      TERM value for tests (default: vt100)
EOF_USAGE
}

list_suites () {
	cat <<'EOF_SUITES'
fast          Core Lisp (.el) tests + fast core PTY/feature (.test) scripts
el            Core Lisp (.el) tests + unknown-option handling
pty           Fast core PTY/feature (.test) scripts (excludes heavy modules)
terminal      Terminal emulator PTY tests (terminal-*.test)
lsp           Language Server Protocol integration test (lsp.test)
amp           Amp tasks integration test (amp-tasks.test)
speech-input  Speech input UI/protocol test with fake helper (speech-input.test)
remote        Remote SSH tests (tests/remote/*)
slow          All heavy suites: terminal, lsp, amp, speech-input, remote
all           Full suite: fast + slow (default)
EOF_SUITES
}

detect_jobs () {
	n=
	if command -v nproc >/dev/null 2>&1; then
		n=$(nproc 2>/dev/null)
	elif command -v getconf >/dev/null 2>&1; then
		n=$(getconf _NPROCESSORS_ONLN 2>/dev/null)
	elif command -v sysctl >/dev/null 2>&1; then
		n=$(sysctl -n hw.ncpu 2>/dev/null)
	fi
	case $n in
		''|*[!0-9]*) n=4 ;;
	esac
	[ "$n" -lt 1 ] && n=1
	[ "$n" -gt 8 ] && n=8
	printf '%s\n' "$n"
}

jobs=${JOBS:-}
suites=
verbose=0

while [ $# -gt 0 ]; do
	case $1 in
		-s|--suite)
			[ $# -ge 2 ] || { echo "run-tests.sh: $1 requires an argument" >&2; exit 2; }
			suites=${suites:+$suites,}$2
			shift 2
			;;
		--suite=*)
			suites=${suites:+$suites,}${1#--suite=}
			shift
			;;
		-j|--jobs)
			[ $# -ge 2 ] || { echo "run-tests.sh: $1 requires an argument" >&2; exit 2; }
			jobs=$2
			shift 2
			;;
		--jobs=*)
			jobs=${1#--jobs=}
			shift
			;;
		-v|--verbose)
			verbose=1
			shift
			;;
		--list-suites)
			list_suites
			exit 0
			;;
		-h|--help)
			usage
			exit 0
			;;
		--)
			shift
			break
			;;
		-*)
			echo "run-tests.sh: unknown option: $1" >&2
			usage >&2
			exit 2
			;;
		*)
			break
			;;
	esac
done

case $jobs in
	''|auto) jobs=$(detect_jobs) ;;
	*[!0-9]*)
		echo "run-tests.sh: invalid --jobs value: $jobs" >&2
		exit 2
		;;
	*)
		if [ "$jobs" -lt 1 ]; then
			echo "run-tests.sh: --jobs must be >= 1" >&2
			exit 2
		fi
		;;
esac

tab='	'

run_tmp=$(mktemp -d "${TMPDIR:-/tmp}/xzile-tests.XXXXXX") || exit 1
mkdir -p "$run_tmp/todo" "$run_tmp/taken" "$run_tmp/done" "$run_tmp/fixtures" || {
	rm -rf "$run_tmp"
	exit 1
}

worker_pids=
cleaned=0
cleanup () {
	[ "$cleaned" -eq 1 ] && return
	cleaned=1
	if [ -n "$worker_pids" ]; then
		kill $worker_pids 2>/dev/null
		wait $worker_pids 2>/dev/null
	fi
	for fx in "$run_tmp/fixtures"/*; do
		[ -d "$fx" ] || continue
		sh "$srcdir/tests/remote/sshd-fixture.sh" stop "$fx" >/dev/null 2>&1
	done
	rm -rf "$run_tmp"
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM
trap 'cleanup; exit 129' HUP

task_priority () {
	case $1 in
		*/speech-input.test) echo 01 ;;
		*/lsp.test) echo 02 ;;
		*/amp-orb.test) echo 03 ;;
		*/amp-tasks.test) echo 04 ;;
		*/remote-links.test) echo 05 ;;
		*/remote-shell.el) echo 06 ;;
		*/terminal-scroll.test) echo 10 ;;
		*/terminal-select.test) echo 11 ;;
		*/terminal-image.test) echo 12 ;;
		*/saved-locations.test) echo 14 ;;
		*/minibuf-clipboard.test) echo 15 ;;
		*/shell-prefix.el) echo 16 ;;
		*/remote/*) echo 20 ;;
		*.test) echo 25 ;;
		*/compile-*.el|*/term-*.el) echo 30 ;;
		*) echo 50 ;;
	esac
}

raw_list=$run_tmp/raw.list
: > "$raw_list"

add_task () {
	path=$1
	kind=$2
	prio=$(task_priority "$path")
	printf '%s%s%s%s%s\n' "$prio" "$tab" "$kind" "$tab" "$path" >> "$raw_list"
}

add_local () {
	for t in "$@"; do
		[ -e "$t" ] || continue
		add_task "$t" L
	done
}

add_remote () {
	for t in "$@"; do
		[ -e "$t" ] || continue
		add_task "$t" R
	done
}

add_suite () {
	case $1 in
		el)
			add_local "$srcdir"/tests/*.el \
				"$srcdir"/tests/interactive/*.el \
				"$srcdir"/tests/regression/*.el \
				"$srcdir"/tests/zile-only/*.el \
				"$srcdir"/tests/zile-only/interactive/*.el \
				"$srcdir"/tests/zile-only/fixed-screen/*.el
			add_task "@unknown-option" L
			;;
		pty)
			add_local "$srcdir"/tests/*.test
			for t in "$srcdir"/tests/zile-only/*.test; do
				[ -e "$t" ] || continue
				case $t in
					*/terminal-*.test|*/lsp.test|*/amp-tasks.test|*/speech-input.test)
						continue
						;;
				esac
				add_task "$t" L
			done
			;;
		fast)
			add_suite el
			add_suite pty
			;;
		terminal)
			add_local "$srcdir"/tests/zile-only/terminal-*.test
			;;
		lsp)
			add_local "$srcdir"/tests/zile-only/lsp.test
			;;
		amp)
			add_local "$srcdir"/tests/zile-only/amp-tasks.test
			;;
		speech-input)
			add_local "$srcdir"/tests/zile-only/speech-input.test
			;;
		remote)
			add_remote "$srcdir"/tests/remote/*.el "$srcdir"/tests/remote/*.test
			;;
		slow)
			add_suite terminal
			add_suite lsp
			add_suite amp
			add_suite speech-input
			add_suite remote
			;;
		all)
			add_suite fast
			add_suite slow
			;;
		*)
			echo "run-tests.sh: unknown suite: $1 (see --list-suites)" >&2
			exit 2
			;;
	esac
}

if [ -n "$suites" ]; then
	old_ifs=$IFS
	IFS=,
	for s in $suites; do
		[ -n "$s" ] || continue
		add_suite "$s"
	done
	IFS=$old_ifs
fi

if [ $# -gt 0 ]; then
	for arg in "$@"; do
		case $arg in
			@unknown-option)
				add_task "@unknown-option" L
				continue
				;;
			/*)
				abs=$arg
				;;
			*)
				if [ -e "$arg" ]; then
					dir=$(cd "$(dirname "$arg")" && pwd)
					abs=$dir/$(basename "$arg")
				else
					abs=$(pwd)/$arg
				fi
				;;
		esac
		if [ ! -e "$abs" ]; then
			echo "FAIL: missing test file: $arg"
			exit 1
		fi
		case $abs in
			*/remote/*) add_task "$abs" R ;;
			*) add_task "$abs" L ;;
		esac
	done
elif [ -z "$suites" ]; then
	add_suite all
fi

tasks_list=$run_tmp/tasks.list
LC_ALL=C sort -t "$tab" -k1,1n -k3,3 "$raw_list" | \
	awk -F "$tab" '!seen[$3]++ { print }' > "$tasks_list"

task_name () {
	case $1 in
		@unknown-option) echo "unknown option handling" ;;
		*.el)
			base=${1%.el}
			echo "${base#"$srcdir"/tests/}"
			;;
		*)
			echo "${1#"$srcdir"/tests/}"
			;;
	esac
}

run_el_test () {
	test=${1%.el}
	name=${test#"$srcdir"/tests/}
	edit_file=$test.input
	input_file=$test.orig-input
	[ -e "$input_file" ] || input_file=$srcdir/tests/test.input

	cp "$input_file" "$edit_file" && chmod 644 "$edit_file" || return 1
	case $1 in
		*/fixed-screen/*)
			errors=$(COLUMNS=80 LINES=24 "$editor" --no-init-file "$edit_file" \
				${init_file:+--load "$init_file"} --load "$test.el" \
				</dev/null 2>&1 >/dev/null)
			status=$?
			;;
		*)
			errors=$("$editor" --no-init-file "$edit_file" \
				${init_file:+--load "$init_file"} --load "$test.el" \
				</dev/null 2>&1 >/dev/null)
			status=$?
			;;
	esac
	if [ $status -ne 0 ]; then
		echo "FAIL: $name: exit status $status"
		[ -n "$errors" ] && printf '%s\n' "$errors"
		return 1
	fi
	if [ -n "$errors" ]; then
		echo "FAIL: $name: output on stderr:"
		printf '%s\n' "$errors"
		return 1
	fi
	if ! diff -u "$test.output" "$edit_file"; then
		echo "FAIL: $name: wrong output"
		return 1
	fi
	if [ -f "$test.expect-log" ]; then
		while IFS= read -r line; do
			if ! grep -F -q -- "$line" "$XZILE_DEBUG_LOG"; then
				echo "FAIL: $name: debug log lacks: $line"
				return 1
			fi
		done < "$test.expect-log"
	fi
	rm -f "$edit_file" "$edit_file~"
	return 0
}

run_local_task () {
	t=$1
	case $t in
		@unknown-option)
			# An unknown option is reported in the minibuffer, not on stderr.
			errors=$("$editor" --unknown-flag --load "$srcdir/tests/quit.el" </dev/null 2>&1 >/dev/null)
			if [ $? -eq 0 ] && [ -z "$errors" ]; then
				return 0
			fi
			echo "FAIL: unknown option handling"
			[ -n "$errors" ] && printf '%s\n' "$errors"
			return 1
			;;
		*.test)
			errors=$(XZILE=$editor sh "$t" 2>&1)
			if [ $? -eq 0 ]; then
				return 0
			fi
			echo "FAIL: ${t#"$srcdir"/tests/}:"
			printf '%s\n' "$errors"
			return 1
			;;
		*)
			run_el_test "$t"
			return $?
			;;
	esac
}

start_fixture () {
	fx=$1
	mkdir -m 700 "$fx" || return 1
	reason=$(sh "$srcdir/tests/remote/sshd-fixture.sh" start "$fx" 2>&1)
	status=$?
	if [ $status -ne 0 ]; then
		sh "$srcdir/tests/remote/sshd-fixture.sh" stop "$fx" >/dev/null 2>&1
		printf '%s\n' "$reason"
		return $status
	fi
	printf '(setq ssh-config-file "%s/ssh_config")\n' "$fx" > "$fx/init.el"
	return 0
}

run_remote_task () {
	t=$1
	fx=$2
	rm -f "$fx/debug.log"
	case $t in
		*.test)
			errors=$(XZILE=$editor XZ_FIXTURE=$fx XZ_REMOTE_HOME=$fx/home \
				XZILE_DEBUG=remote XZILE_DEBUG_LOG=$fx/debug.log \
				sh "$t" 2>&1)
			if [ $? -eq 0 ]; then
				return 0
			fi
			echo "FAIL: ${t#"$srcdir"/tests/}:"
			printf '%s\n' "$errors"
			return 1
			;;
		*)
			(
				init_file=$fx/init.el
				XZ_REMOTE_HOME=$fx/home
				XZILE_DEBUG=remote
				XZILE_DEBUG_LOG=$fx/debug.log
				export XZ_REMOTE_HOME XZILE_DEBUG XZILE_DEBUG_LOG
				run_el_test "$t"
			)
			return $?
			;;
	esac
}

pass=0
fail=0

has_remote=0
if awk -F "$tab" '$2 == "R" { found = 1; exit } END { exit !found }' "$tasks_list"; then
	has_remote=1
fi

primary_fixture=
if [ "$has_remote" -eq 1 ]; then
	fx1=$run_tmp/fixtures/w1
	reason=$(start_fixture "$fx1")
	status=$?
	if [ $status -ne 0 ]; then
		if [ $status -eq 77 ]; then
			echo "SKIP: remote tests: $reason"
		else
			echo "FAIL: remote tests: SSH server: $reason"
			fail=$((fail + 1))
		fi
		awk -F "$tab" '$2 != "R" { print }' "$tasks_list" > "$tasks_list.local"
		mv "$tasks_list.local" "$tasks_list"
		has_remote=0
	else
		primary_fixture=$fx1
	fi
fi

total=$(wc -l < "$tasks_list" | tr -d ' ')

if [ "$total" -eq 0 ]; then
	echo "$pass passed, $fail failed"
	[ "$fail" -eq 0 ]
	exit $?
fi

if [ "$jobs" -le 1 ] || [ "$total" -le 1 ]; then
	while IFS="$tab" read -r _prio kind path; do
		[ -n "$path" ] || continue
		if [ "$kind" = R ]; then
			if run_remote_task "$path" "$primary_fixture"; then
				pass=$((pass + 1))
				[ "$verbose" -eq 1 ] && echo "PASS: $(task_name "$path")"
			else
				fail=$((fail + 1))
			fi
		else
			if run_local_task "$path"; then
				pass=$((pass + 1))
				[ "$verbose" -eq 1 ] && echo "PASS: $(task_name "$path")"
			else
				fail=$((fail + 1))
			fi
		fi
	done < "$tasks_list"
else
	idx=0
	while IFS="$tab" read -r _prio kind path; do
		[ -n "$path" ] || continue
		idx=$((idx + 1))
		id=$(printf '%04d' "$idx")
		printf '%s%s%s\n' "$kind" "$tab" "$path" > "$run_tmp/todo/$id"
	done < "$tasks_list"

	workers=$jobs
	[ "$workers" -gt "$total" ] && workers=$total

	run_worker () {
		wid=$1
		wfx=$2
		w_cleaned=0
		cleanup_worker () {
			[ "$w_cleaned" -eq 1 ] && return
			w_cleaned=1
			if [ -n "$wfx" ] && [ -d "$wfx" ]; then
				sh "$srcdir/tests/remote/sshd-fixture.sh" stop "$wfx" >/dev/null 2>&1
			fi
		}
		trap cleanup_worker EXIT INT TERM HUP

		while :; do
			claimed=0
			for f in "$run_tmp/todo"/*; do
				case $f in
					*"/*") break ;;
				esac
				id=${f##*/}
				if mv "$f" "$run_tmp/taken/$id" 2>/dev/null; then
					claimed=1
					IFS="$tab" read -r kind path < "$run_tmp/taken/$id"
					out=$run_tmp/done/$id.out
					st=$run_tmp/done/$id.status
					if [ "$kind" = R ]; then
						if [ -z "$wfx" ]; then
							wfx=$run_tmp/fixtures/w$wid
							if ! reason=$(start_fixture "$wfx"); then
								printf 'FAIL: %s: SSH server: %s\n' "$(task_name "$path")" "$reason" > "$out"
								echo FAIL > "$st"
								wfx=
								continue
							fi
						fi
						if run_remote_task "$path" "$wfx" > "$out" 2>&1; then
							echo PASS > "$st"
							[ "$verbose" -eq 1 ] && echo "PASS: $(task_name "$path")"
						else
							echo FAIL > "$st"
							[ "$verbose" -eq 1 ] && echo "FAIL: $(task_name "$path")"
						fi
					else
						if run_local_task "$path" > "$out" 2>&1; then
							echo PASS > "$st"
							[ "$verbose" -eq 1 ] && echo "PASS: $(task_name "$path")"
						else
							echo FAIL > "$st"
							[ "$verbose" -eq 1 ] && echo "FAIL: $(task_name "$path")"
						fi
					fi
				fi
			done
			[ "$claimed" -eq 0 ] && break
		done
	}

	w=1
	while [ "$w" -le "$workers" ]; do
		init_fx=
		[ "$w" -eq 1 ] && init_fx=$primary_fixture
		run_worker "$w" "$init_fx" &
		worker_pids="$worker_pids $!"
		w=$((w + 1))
	done

	wait $worker_pids
	worker_pids=

	i=1
	while [ "$i" -le "$total" ]; do
		id=$(printf '%04d' "$i")
		status=$(cat "$run_tmp/done/$id.status" 2>/dev/null || echo FAIL)
		if [ "$status" = PASS ]; then
			pass=$((pass + 1))
		else
			fail=$((fail + 1))
			if [ -s "$run_tmp/done/$id.out" ]; then
				cat "$run_tmp/done/$id.out"
			else
				echo "FAIL: test #$id produced no status"
			fi
		fi
		i=$((i + 1))
	done
fi

echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
