CFLAGS ?= -O2 -g -Wall -Wextra
CPPFLAGS += -I../kmod

all: pvctl m3_test m4_test smp_test rt_test rt_test_static xom_test proc_test sig_test thr_test

pvctl: pvctl.c ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ pvctl.c

m3_test: m3_test.c libpv.c libpv.h test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ m3_test.c libpv.c

m4_test: m4_test.c libpv.c libpv.h test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ m4_test.c libpv.c

smp_test: smp_test.c libpv.c libpv.h test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ smp_test.c libpv.c

rt_test: rt_test.c test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ rt_test.c

rt_test_static: rt_test.c test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -static -no-pie -o $@ rt_test.c

xom_test: xom_test.c test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ xom_test.c

proc_test: proc_test.c test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ proc_test.c

sig_test: sig_test.c test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ sig_test.c

thr_test: thr_test.c test.h ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread -o $@ thr_test.c

clean:
	rm -f pvctl m3_test m4_test smp_test rt_test rt_test_static xom_test proc_test sig_test thr_test

.PHONY: all clean
