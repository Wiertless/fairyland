# Freestanding aarch64 Linux binary; run under qemu-aarch64 on x86 hosts.
CC = clang
CFLAGS = --target=aarch64-linux-gnu -march=armv8.1-a -O2 -g -std=c17 -Wall -Wextra -ffreestanding -fno-stack-protector \
         -fno-builtin -ffixed-x18 -fno-pic
LDFLAGS = --target=aarch64-linux-gnu -nostdlib -static -fuse-ld=lld -Wl,--image-base=0x7f0000000000 -Wl,-z,max-page-size=16384

lxharness: harness.c ../include/lx_abi.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ harness.c

clean:
	rm -f lxharness
.PHONY: clean
