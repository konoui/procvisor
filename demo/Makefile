# A program that pv-run --shuffle accepts. NR_FILLERS: functions that are only
# there to make guessing hopeless.
NR_FILLERS ?= 1024
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -ffreestanding -fPIE -fvisibility=hidden \
	-ffunction-sections -falign-functions=16 -fno-jump-tables \
	-fno-reorder-blocks-and-partition -fno-stack-protector -fcf-protection=none \
	-fno-asynchronous-unwind-tables -mgeneral-regs-only -fno-tree-loop-distribute-patterns
LDFLAGS := -static-pie -nostdlib -Wl,--emit-relocs -Wl,--no-relax -Wl,-z,separate-code \
	-Wl,-z,noexecstack -Wl,--build-id=none

target: target.c fillers.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ target.c

fillers.h: Makefile
	awk 'BEGIN { for (i = 0; i < $(NR_FILLERS); i++) { \
		printf "NOINLINE long filler_%d(long x) { ", i; \
		for (j = 0; j <= i % 7; j++) printf "x = x * %d + (x >> %d); ", 2 * i + 3, j + 1; \
		print "return x; }" } }' > $@

clean:
	rm -f target fillers.h

.PHONY: clean
