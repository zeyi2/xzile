; C-l clears a failed query, then "alpbuf" selects alpha-buffer. RET with empty
; input returns to the previous buffer.
(switch-to-buffer "alpha-buffer")
(insert "alpha text")
(switch-to-buffer "picker-switch.input")
(execute-kbd-macro "\C-xbnomatch\C-lalpbuf\r\C-xh\M-w\C-xb\r\C-y\r")
(save-buffer)
(save-buffers-kill-emacs)
