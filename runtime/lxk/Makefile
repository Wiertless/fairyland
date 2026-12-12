# lxk builds only for Darwin arm64 (iOS app, macOS test driver). On Linux, `make check` compiles it against the
# xtool Darwin SDK as a syntax/type check; `make` on a Mac builds test/lxkrun.
SRCS = lxk.c fs.c mem.c misc.c xlate.c load.c untar.c thread.c signal.c proc.c tty.c fd.c vm.c process.c kernel.c net.c ../../tools/lxconv/macho.c
CFLAGS = -std=c17 -O2 -g -Wall -Wextra -Wno-unused-parameter -I. -I../include -I../../tools/lxconv
SDKS = $(HOME)/.swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms

test/lxkrun: $(SRCS) test/lxkrun.c lxk.h
	$(CC) $(CFLAGS) -o $@ $(SRCS) test/lxkrun.c -lresolv

check:
	for t in "arm64-apple-ios17.0 iPhoneOS" "arm64-apple-macos14 MacOSX"; do set -- $$t; \
	  clang --target=$$1 -isysroot $(SDKS)/$$2.platform/Developer/SDKs/$$2.sdk $(CFLAGS) -fsyntax-only \
	    $(SRCS) test/lxkrun.c || exit 1; done; echo "lxk: check ok"

test: test/lxkrun
	sh test/run.sh

.PHONY: check test
