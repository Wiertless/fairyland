CC ?= cc
CFLAGS ?= -O2 -g -std=c17 -Wall -Wextra -D_DEFAULT_SOURCE $(shell pkg-config --cflags capstone)
LDLIBS = $(shell pkg-config --libs capstone) -lcrypto

lxconv: main.o lxconv.o macho.o
	$(CC) -o $@ $^ $(LDLIBS)
main.o lxconv.o macho.o: lxconv.h macho.h ../../runtime/include/lx_abi.h

test: lxconv
	sh test/run.sh

clean:
	rm -f lxconv *.o
.PHONY: test clean
