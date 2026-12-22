# Guile (its JIT off: GUILE_JIT_THRESHOLD=-1) and R
. "$(dirname "$0")/lib2.sh"
export GUILE_JIT_THRESHOLD=-1 GUILE_AUTO_COMPILE=0
cat > t.scm <<'M'
(use-modules (ice-9 threads) (ice-9 popen) (ice-9 rdelim))
;; fork first: guile warns once it has threads
(let ((pid (primitive-fork)))
  (if (= pid 0) (primitive-exit 6)
      (begin (display (status:exit-val (cdr (waitpid pid)))) (newline))))
(display (apply + (par-map (lambda (x) (* x x)) (iota 100)))) (newline)
(let ((p (open-input-pipe "echo pipe"))) (display (read-line p)) (newline) (close-pipe p))
(display (expt 2 100)) (newline)
M
is guile '6
328350
pipe
1267650600228229401496703205376' guile -s t.scm
is guile-compile 'compiled 3' sh -c 'echo "(define (main) (display \"compiled \") (display (+ 1 2))) (main)" > c.scm && guild compile -o c.go c.scm >/dev/null 2>&1 && guile -c "(load-compiled \"$PWD/c.go\")"'
cat > t.R <<'M'
x <- c(2, 4, 4, 4, 5, 5, 7, 9)
cat(mean(x), sd(x) > 2, "\n")
m <- matrix(c(2, 1, 1, 3), 2); cat(round(solve(m, c(3, 5)), 4), "\n")
library(parallel)
cat(unlist(mclapply(1:4, function(i) i * i, mc.cores = 2)), "\n")
cat(system("echo sys", intern = TRUE), "\n")
png("p.png"); plot(1:10); invisible(dev.off()); cat(file.exists("p.png"), "\n")
M
is r '5 TRUE 
0.8 1.4 
1 4 9 16 
sys 
TRUE ' Rscript t.R
finish
