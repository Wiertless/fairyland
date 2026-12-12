# lxk builds only for Darwin arm64 (iOS app, macOS test driver). On Linux, `make check` compiles it against the
# xtool Darwin SDK as a syntax/type check; `make` on a Mac builds test/lxkrun.
SRCS = lxk.c fs.c mem.c misc.c xlate.c load.c untar.c thread.c signal.c proc.c tty.c fd.c vm.c process.c kernel.c net.c conv.c ../../tools/lxconv/macho.c ../../tools/lxconv/lxconv.c
CAPSTONE ?= ../../spikes/app/Vendor/capstone/include
CFLAGS = -std=c17 -O2 -g -Wall -Wextra -Wno-unused-parameter -I. -I../include -I../../tools/lxconv -I../../tools/lxconv/darwin
SDKS = $(HOME)/.swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms

test/lxkrun: $(SRCS) test/lxkrun.c lxk.h
	$(CC) $(CFLAGS) $$(pkg-config --cflags capstone 2>/dev/null) $$(pkg-config --variable=includedir capstone 2>/dev/null | sed "s/^/-I/") -o $@ $(SRCS) test/lxkrun.c -lresolv $$(pkg-config --libs capstone 2>/dev/null || echo -lcapstone)

check:
	for t in "arm64-apple-ios17.0 iPhoneOS" "arm64-apple-macos14 MacOSX"; do set -- $$t; \
	  clang --target=$$1 -isysroot $(SDKS)/$$2.platform/Developer/SDKs/$$2.sdk $(CFLAGS) -I$(CAPSTONE) -fsyntax-only \
	    $(SRCS) test/lxkrun.c || exit 1; done; echo "lxk: check ok"

test: test/lxkrun
	sh test/run.sh

.PHONY: check test
