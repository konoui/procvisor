// SPDX-License-Identifier: GPL-2.0
/* pvctl: drive /dev/procvisor.  pvctl on|off|status|cycle N|expect ON ONLINE|testrun N|xomlog */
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
		fprintf(stderr, "usage: pvctl on|off|status|cycle N|expect ON ONLINE|testrun N|xomlog\n");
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
	} else if (!strcmp(argv[1], "testrun") && argc == 3) {
		struct pv_test_run tr = { .count = strtoull(argv[2], NULL, 0) };

		if (ioctl(dev, PV_IOC_TEST_RUN, &tr)) {
			fprintf(stderr, "PV_IOC_TEST_RUN: %s\n", strerror(errno));
			return 1;
		}
		printf("testrun: result=%d pings=%llu rbx=%llu exits=%llu intr=%llu nmi=%llu "
		       "reason=0x%x qual=0x%llx rip=0x%llx insn_err=%u\n",
		       tr.result, (unsigned long long)tr.pings, (unsigned long long)tr.guest_rbx,
		       (unsigned long long)tr.exits, (unsigned long long)tr.ext_intr_exits,
		       (unsigned long long)tr.nmi_exits, tr.exit_reason,
		       (unsigned long long)tr.exit_qual, (unsigned long long)tr.guest_rip,
		       tr.insn_error);
		printf("testrun: %.0f ns per PING round trip\n",
		       tr.pings ? (double)tr.elapsed_ns / tr.pings : 0.0);
		if (tr.result || tr.pings != tr.count || tr.guest_rbx != tr.count)
			return 1;
	} else if (!strcmp(argv[1], "xomlog")) {
		struct pv_xom_rec *r;
		struct pv_xom_log log = { .max = 1 << 15 };
		unsigned int i;

		r = calloc(log.max, sizeof(*r));
		log.recs = (unsigned long)r;
		if (!r || ioctl(dev, PV_IOC_XOM_LOG, &log)) {
			perror("PV_IOC_XOM_LOG");
			return 1;
		}
		for (i = 0; i < log.nr; i++)
			printf("%s %llu %s+0x%llx reads %s+0x%llx\n", r[i].comm, r[i].count,
			       r[i].rip_file[0] ? r[i].rip_file : "anon", r[i].rip,
			       r[i].addr_file[0] ? r[i].addr_file : "anon", r[i].addr);
		if (log.lost)
			printf("lost %llu\n", log.lost);
	} else {
		fprintf(stderr, "bad command\n");
		return 2;
	}
	return 0;
}
