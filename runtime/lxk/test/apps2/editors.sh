# nano and emacs-nox: on a terminal, batch elisp with subprocesses, the daemon and emacsclient
. "$(dirname "$0")/lib2.sh"
nano_tty() {
  term n "nano -I n.txt" && see n 'GNU nano' && key n 'from nano' && key n C-o && key n Enter && see n 'Wrote' && key n C-x && ended n && cat n.txt
}
is nano 'from nano' nano_tty
cat > t.el <<'M'
;; -*- lexical-binding: t -*-
(princ (* 6 7))
(princ (concat " " (string-trim (shell-command-to-string "echo sub-ok"))))
(let* ((b (generate-new-buffer "o"))
       (p (start-process "p" b "sh" "-c" "sleep 0.2; echo async-ok")))
  (set-process-sentinel p #'ignore)
  (while (process-live-p p) (accept-process-output p 1))
  (accept-process-output nil 0.1)
  (princ (concat " " (with-current-buffer b (string-trim (buffer-string))))))
(let* ((got "")
       (s (make-network-process :name "s" :server t :host "127.0.0.1" :service t
                                :filter (lambda (c d) (process-send-string c (upcase d)))))
       (c (make-network-process :name "c" :host "127.0.0.1" :service (process-contact s :service)
                                :filter (lambda (_ d) (setq got (concat got d))))))
  (process-send-string c "net")
  (let ((n 0)) (while (and (string= got "") (< n 100)) (accept-process-output nil 0.1) (setq n (1+ n))))
  (princ (concat " " got)))
M
is emacs-batch '42 sub-ok async-ok NET' emacs -Q --batch -l "$D/t.el"
emacs_tty() {
  term e "emacs -nw -Q e.txt" && see e 'e.txt' 60 && key e 'typed in emacs' && key e C-x C-s && see e 'Wrote' &&
  key e C-x C-c && ended e && cat e.txt
}
is emacs-tty 'typed in emacs' emacs_tty
mkdir -m 700 srvd
cleanups="timeout 10 emacsclient -s $D/srvd/s -e '(kill-emacs)' >/dev/null 2>&1"
emacs_daemon() {
  timeout 90 emacs -Q --daemon="$D/srvd/s" >daemon.log 2>&1 </dev/null || { cat daemon.log; return 1; }
  timeout 20 emacsclient -s "$D/srvd/s" -e '(+ 40 2)' && timeout 20 emacsclient -s "$D/srvd/s" -e '(kill-emacs)' >/dev/null
}
is emacs-daemon '42' emacs_daemon
finish
