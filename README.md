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

### Silent dictation

`make` includes lip reading. On first use the camera machine downloads a
private Python runtime, its libraries and a checksum-verified
[English Auto-AVSR model](https://huggingface.co/eschmechel/auto-avsr-lrs3-vsr-int8-onnx)
(203 MB, **research and non-commercial use only**) in `~/.xzile.d/lipread`.
No system Python or package manager is needed. The camera helper supports
Apple Silicon (macOS 14+) and x86-64 Linux.

Press `C-x l` (lowercase L) in either frontend. When the green inset shows
your mouth, silently mouth a short English sentence. Press `C-x l` again
to insert the prediction, or `C-g` to discard it. At 20 seconds it stops
and inserts automatically. Check the result: similar mouth movements can
produce different words. The model uses no microphone or cloud service.

For SSH, [forward the camera socket](doc/xzile.1#L117) separately from speech
and clipboard. The remote editor receives the preview and text and needs
no model or Python installation.
