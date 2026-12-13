CFLAGS ?= -O2 -g -Wall -Wextra
CPPFLAGS += -I../kmod

all: pvctl m3_test m4_test smp_test

pvctl: pvctl.c ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ pvctl.c

m3_test: m3_test.c libpv.c libpv.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ m3_test.c libpv.c

m4_test: m4_test.c libpv.c libpv.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ m4_test.c libpv.c

smp_test: smp_test.c libpv.c libpv.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ smp_test.c libpv.c

clean:
	rm -f pvctl m3_test m4_test smp_test

.PHONY: all clean
