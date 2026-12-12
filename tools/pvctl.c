// SPDX-License-Identifier: GPL-2.0
/* pvctl: drive /dev/procvisor.  pvctl on|off|status|cycle N|expect ON ONLINE */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "pv_ioctl.h"

static int dev;

static void status(struct pv_status *st)
{
	if (ioctl(dev, PV_IOC_STATUS, st)) {
		perror("PV_IOC_STATUS");
		exit(1);
	}
}

static void print_status(void)
{
	struct pv_status st;

	status(&st);
	printf("enabled=%u vmx_on=%u/%u\n", st.enabled, st.vmx_on_cpus, st.online_cpus);
}

static void do_ioctl(unsigned long cmd, const char *name)
{
	if (ioctl(dev, cmd)) {
		fprintf(stderr, "%s: %s\n", name, strerror(errno));
		exit(1);
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: pvctl on|off|status|cycle N|expect ON ONLINE\n");
		return 2;
	}

	dev = open("/dev/procvisor", O_RDWR);
	if (dev < 0) {
		perror("/dev/procvisor");
		return 1;
	}

	if (!strcmp(argv[1], "on")) {
		do_ioctl(PV_IOC_VMX_ENABLE, "PV_IOC_VMX_ENABLE");
		print_status();
	} else if (!strcmp(argv[1], "off")) {
		do_ioctl(PV_IOC_VMX_DISABLE, "PV_IOC_VMX_DISABLE");
		print_status();
	} else if (!strcmp(argv[1], "status")) {
		print_status();
	} else if (!strcmp(argv[1], "cycle") && argc == 3) {
		long i, n = strtol(argv[2], NULL, 0);
		struct pv_status st;

		for (i = 0; i < n; i++) {
			do_ioctl(PV_IOC_VMX_ENABLE, "PV_IOC_VMX_ENABLE");
			status(&st);
			if (!st.enabled || st.vmx_on_cpus != st.online_cpus) {
				fprintf(stderr, "cycle %ld: after on: enabled=%u vmx_on=%u/%u\n",
					i, st.enabled, st.vmx_on_cpus, st.online_cpus);
				return 1;
			}
			do_ioctl(PV_IOC_VMX_DISABLE, "PV_IOC_VMX_DISABLE");
			status(&st);
			if (st.enabled || st.vmx_on_cpus) {
				fprintf(stderr, "cycle %ld: after off: enabled=%u vmx_on=%u\n",
					i, st.enabled, st.vmx_on_cpus);
				return 1;
			}
		}
		printf("cycle %ld: ok\n", n);
	} else if (!strcmp(argv[1], "expect") && argc == 4) {
		struct pv_status st;
		unsigned long on = strtoul(argv[2], NULL, 0), online = strtoul(argv[3], NULL, 0);

		status(&st);
		printf("enabled=%u vmx_on=%u/%u (expect %lu/%lu)\n",
		       st.enabled, st.vmx_on_cpus, st.online_cpus, on, online);
		if (st.vmx_on_cpus != on || st.online_cpus != online)
			return 1;
	} else {
		fprintf(stderr, "bad command\n");
		return 2;
	}
	return 0;
}
