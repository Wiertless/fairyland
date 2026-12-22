# make -j4: parallel recipes (really concurrent: each waits for the others), jobserver with a recursive make, rebuilds
. "$(dirname "$0")/lib.sh"
mkdir sub
cat > Makefile <<'M'
P = 1 2 3 4
all: out sub.done
out: $(P:%=%.o)
	cat $^ > $@
# succeeds only if all four run at once
$(P:%=%.o): %.o:
	touch $*.started; i=0; while [ $$(ls *.started | wc -l) -lt 4 ]; do i=$$((i+1)); [ $$i -lt 100 ] || exit 1; sleep 0.1; done; echo $* > $@
sub.done: out
	$(MAKE) -C sub
	touch $@
M
printf 'all: a b\n\t@cat a b > c\na b:\n\t@echo $@ > $@\n' > sub/Makefile
is build '1 2 3 4 a b' sh -c 'make -j4 > log 2>&1 || { cat log; exit 1; }; cat out sub/c | paste -sd" "'
is jobserver-quiet '0' sh -c 'grep -c "jobserver unavailable" log; true'
is uptodate "make: Nothing to be done for 'all'." make -j4
is rebuild 'cat 1.o 2.o 3.o 4.o > out' sh -c 'sleep 1; touch 3.o; make -s -n | sed -n 1p'
finish
