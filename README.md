# XZile

Please don't use this.

The whole thing only exists as a personal fork of [GNU Zile](https://www.gnu.org/s/zile/) that I heavily vibe-coded to fit my own very specific workflow. It is constantly changing: features get bolted on, rewritten, or ripped out on a whim, behavior shifts without warning, and things break whenever I feel like experimenting.

Despite starting from Zile, it has drifted into a strange pile of personal hacks and opinions that will make very little sense to anyone else. There are no releases, no stability guarantees, and no plans to support anyone else's setup.

This is not an editor for other people. Just use real Emacs, Vim, VSCode, or literally anything else.

---

If you ignored the warning anyway:

```bash
make        # terminal editor
make gui    # (buggy) SDL2 graphical frontend
```

## Checking changes

Run `make check-fast` for core edits, `make check` for all terminal suites,
and `make check-gui` for the SDL frontend. To run one integration test after
building, use `sh tests/run-tests.sh tests/todo.test`.

Run `uv run scripts/hotspots.py HEAD` from the repository root to compare
HEAD with local changes, including new source files. Omit HEAD for just the
working tree. The script counts physical lines, sums Lizard's cyclomatic
complexity for C, Objective-C and Python functions, and ranks repeated runs
of eight lines after trimming indentation and skipping blank lines, C block
comments starting on their own line, `//` lines and includes. Overlapping
runs count separately, so `repeats` is a search hint, not lines saved.
Tests contribute only file and line counts. Expected outputs and fixtures
are excluded. The editor build does not need uv or Lizard.

Licensed under the GNU GPL (forked from GNU Zile).
