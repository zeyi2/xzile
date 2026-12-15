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

### TODO goals

Open `C-x t`. On a task, press `G` to pick a goal or type a new name and
press `C-j`. Empty `C-j` detaches the task. Goals appear between Today and
Backlog. On a goal, `TAB` or `RET` toggles its subtasks, `c` adds a subtask
and `G` renames the whole group. Identical names share a goal. Removing the
last subtask removes the heading.

Progress counts all subtasks, including postponed ones. Day views and Goals
edit the same tasks. Use `xzile-todo goals --full` for the dated breakdown,
`add` or `edit` with `--goal NAME` to assign, and `list --goal NAME` to filter.

Licensed under the GNU GPL (forked from GNU Zile).
