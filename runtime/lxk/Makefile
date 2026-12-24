# lxk builds only for Darwin arm64 (iOS app, macOS test driver). On Linux, `make check` compiles it against the
# xtool Darwin SDK as a syntax/type check; `make` on a Mac builds test/lxkrun.
SRCS = lxk.c gl.c fs.c perm.c mem.c misc.c extra.c extra2.c xlate.c load.c untar.c thread.c exec.c signal.c proc.c tty.c fd.c vm.c process.c kernel.c net.c conv.c drm.c sysfs.c sysfs_block.c sysfs_power.c input.c netlink.c netif.c snd.c procsys.c events.c mount.c jit.c jitemu.c sysv.c locks.c ptrace.c seccomp.c rlimit.c xattr.c metal.m ../../tools/lxconv/macho.c ../../tools/lxconv/lxconv.c
CAPSTONE ?= ../../spikes/app/Vendor/capstone/include
EXTRA ?=
# (-DLX_LOCKCHECK: lxk.h)
CFLAGS = $(EXTRA) -std=c17 -O2 -g -Wall -Wextra -Wno-unused-parameter -I. -I../include -I../../tools/lxconv -I../../tools/lxconv/darwin
SDKS = $(HOME)/.swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms

test/lxkrun: $(SRCS) test/lxkrun.c test/sndsink.h lxk.h jitemu.h
	b=$$(brew --prefix 2>/dev/null || echo /usr/local); rm -rf test/obj; mkdir -p test/obj; \
	printf '%s\n' $(SRCS) test/lxkrun.c | \
	  xargs -P 4 -n 1 sh -c '$(CC) $(CFLAGS) -I'$$b'/include -fobjc-arc -c -o test/obj/$$(basename $$0).o $$0' && \
	$(CC) -L$$b/lib -o $@ test/obj/*.o -lresolv -lcapstone -framework Metal -framework Foundation

check:
	for t in "arm64-apple-ios17.0 iPhoneOS" "arm64-apple-macos14 MacOSX"; do set -- $$t; \
	  clang --target=$$1 -isysroot $(SDKS)/$$2.platform/Developer/SDKs/$$2.sdk $(CFLAGS) -fobjc-arc -I$(CAPSTONE) -fsyntax-only \
	    $(SRCS) test/lxkrun.c || exit 1; done; echo "lxk: check ok"

test: test/lxkrun
	sh test/run.sh

.PHONY: check test
