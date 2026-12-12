CFLAGS ?= -O2 -Wall -Wextra
CPPFLAGS += -I../kmod

all: pvctl

pvctl: pvctl.c ../kmod/pv_ioctl.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ pvctl.c

clean:
	rm -f pvctl

.PHONY: all clean
