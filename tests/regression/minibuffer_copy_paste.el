; Copy/cut/yank in plain minibuffer, picker, and isearch.
(switch-to-buffer "pickbuf")
(insert "FOUND")
(switch-to-buffer "minibuffer_copy_paste.input")
(execute-kbd-macro "\M-xquery-replace\ralpha\M-w\C-a\C-y\C-@\C-e\C-w\rONE two THREE\C-a\C-k\C-k\C-y\C-a\C-f\C-f\C-f\C-k\ry\C-e\C-y\C-xbxxpickbufyy\C-a\C-@\C-f\C-f\C-w\C-e\C-@\C-b\C-b\C-w\M-w\r\C-xb\r\M->(\C-y)\r\M-<\C-sneed\M-w\C-g\C-s\C-yle\r!\C-x\C-s\C-x\C-c")
