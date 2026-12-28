# pv-run: freestanding, static, at a fixed address (see pv-run.lds).
CFLAGS ?= -O2 -g -Wall -Wextra
RT_CFLAGS := -std=gnu11 -ffreestanding -fno-pic -fno-pie -mcmodel=large -fno-stack-protector \
	-fcf-protection=none -fno-asynchronous-unwind-tables -fno-strict-aliasing \
	-mgeneral-regs-only -mno-red-zone
OBJS := start.o main.o load.o shuffle.o
HDRS := rt.h ../kmod/pv_ioctl.h

pv-run: $(OBJS) pv-run.lds
	$(CC) -static -nostdlib -no-pie -Wl,--build-id=none -Wl,-z,noexecstack \
		-Wl,-T,pv-run.lds -o $@ $(OBJS)

%.o: %.c $(HDRS)
	$(CC) -I../kmod $(CFLAGS) $(RT_CFLAGS) -c -o $@ $<
%.o: %.S ../kmod/pv_loop.h
	$(CC) -I../kmod -c -o $@ $<

clean:
	rm -f pv-run $(OBJS)

.PHONY: clean
