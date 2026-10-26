/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2011 NetApp, Inc.
 * Copyright (c) 2025 Alex Fishman <alex@fuse-t.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY NETAPP, INC ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL NETAPP, INC OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include <sys/types.h>
#include <sys/mman.h>
#ifdef BHYVE_SNAPSHOT
#include <sys/socket.h>
#include <sys/stat.h>
#endif
#include <sys/time.h>
#ifdef __APPLE__
#include <sys/qos.h>
#endif
#ifdef BHYVE_SNAPSHOT
#include <sys/un.h>
#endif

// #include <machine/atomic.h>
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uuid/uuid.h>
#ifdef BHYVE_SNAPSHOT
#include <fcntl.h>
#endif
#include <assert.h>
#include <libgen.h>
#include <pthread.h>
#include <unistd.h>
// #include <pthread_np.h>
#include <stdbool.h>
#include <stdint.h>
#include <sysexits.h>
#ifdef BHYVE_SNAPSHOT
#include <ucl.h>
#include <unistd.h>

#include <libxo/xo.h>
#endif

#undef CPU_AND
#undef CPU_CLR
#undef CPU_ISSET
#undef CPU_SET
#undef CPU_ZERO

#include <vmmapi.h>

#include "acpi.h"
#include "bhyverun.h"
#include "bootrom.h"
#include "config.h"
#include "debug.h"
#ifdef BHYVE_GDB
#include "gdb.h"
#endif
#include "mem.h"
#include "mevent.h"
#include "pci_emul.h"
#include "qemu_fwcfg.h"
#ifdef BHYVE_SNAPSHOT
#include "snapshot.h"
#endif
#include "cnc.h"
#include "console.h"
#include "compat.h"
#include "tpm_device.h"
#include "vmexit.h"
#include "vmgenc.h"
#include "virtio_vhost_transport.h"

#define MB (1024UL * 1024)
#define GB (1024UL * MB)

int guest_ncpus;
uint16_t cpu_cores, cpu_sockets, cpu_threads;

int raw_stdio = 0;

#ifdef BHYVE_SNAPSHOT
char *restore_file;
#endif

static const int BSP = 0;

static cpuset_t cpumask;

static void vm_loop(struct vmctx *ctx, struct vcpu *vcpu);

static struct vcpu_info {
	struct vmctx *ctx;
	struct vcpu *vcpu;
	int vcpuid;
} *vcpu_info;

static cpuset_t **vcpumap;

uuid_t vm_uuid;
static const char *bhyve_yaml_config_file;
static bool bhyve_cli_legacy_config_used;

/*
 * XXX This parser is known to have the following issues:
 * 1.  It accepts null key=value tokens ",," as setting "cpus" to an
 *     empty string.
 *
 * The acceptance of a null specification ('-c ""') is by design to match the
 * manual page syntax specification, this results in a topology of 1 vCPU.
 */
int
bhyve_topology_parse(const char *opt)
{
	char *cp, *str, *tofree;

	if (*opt == '\0') {
		set_config_value("sockets", "1");
		set_config_value("cores", "1");
		set_config_value("threads", "1");
		set_config_value("cpus", "1");
		return (0);
	}

	tofree = str = strdup(opt);
	if (str == NULL)
		errx(4, "Failed to allocate memory");

	while ((cp = strsep(&str, ",")) != NULL) {
		if (strncmp(cp, "cpus=", strlen("cpus=")) == 0)
			set_config_value("cpus", cp + strlen("cpus="));
		else if (strncmp(cp, "sockets=", strlen("sockets=")) == 0)
			set_config_value("sockets", cp + strlen("sockets="));
		else if (strncmp(cp, "cores=", strlen("cores=")) == 0)
			set_config_value("cores", cp + strlen("cores="));
		else if (strncmp(cp, "threads=", strlen("threads=")) == 0)
			set_config_value("threads", cp + strlen("threads="));
		else if (strchr(cp, '=') != NULL)
			goto out;
		else
			set_config_value("cpus", cp);
	}
	free(tofree);
	return (0);

out:
	free(tofree);
	return (-1);
}

static int
parse_int_value(const char *key, const char *value, int minval, int maxval)
{
	char *cp;
	long lval;

	errno = 0;
	lval = strtol(value, &cp, 0);
	if (errno != 0 || *cp != '\0' || cp == value || lval < minval ||
	    lval > maxval)
		errx(4, "Invalid value for %s: '%s'", key, value);
	return (lval);
}

/*
 * Set the sockets, cores, threads, and guest_cpus variables based on
 * the configured topology.
 *
 * The limits of UINT16_MAX are due to the types passed to
 * vm_set_topology().  vmm.ko may enforce tighter limits.
 */
static void
calc_topology(void)
{
	const char *value;
	bool explicit_cpus;
	uint64_t ncpus;

	value = get_config_value("cpus");
	if (value != NULL) {
		guest_ncpus = parse_int_value("cpus", value, 1, UINT16_MAX);
		explicit_cpus = true;
	} else {
		guest_ncpus = 1;
		explicit_cpus = false;
	}
	value = get_config_value("cores");
	if (value != NULL)
		cpu_cores = parse_int_value("cores", value, 1, UINT16_MAX);
	else
		cpu_cores = 1;
	value = get_config_value("threads");
	if (value != NULL)
		cpu_threads = parse_int_value("threads", value, 1, UINT16_MAX);
	else
		cpu_threads = 1;
	value = get_config_value("sockets");
	if (value != NULL)
		cpu_sockets = parse_int_value("sockets", value, 1, UINT16_MAX);
	else
		cpu_sockets = guest_ncpus;

	/*
	 * Compute sockets * cores * threads avoiding overflow.  The
	 * range check above insures these are 16 bit values.
	 */
	ncpus = (uint64_t)cpu_sockets * cpu_cores * cpu_threads;
	if (ncpus > UINT16_MAX)
		errx(4, "Computed number of vCPUs too high: %ju",
		    (uintmax_t)ncpus);

	if (explicit_cpus) {
		if (guest_ncpus != (int)ncpus)
			errx(4,
			    "Topology (%d sockets, %d cores, %d threads) "
			    "does not match %d vCPUs",
			    cpu_sockets, cpu_cores, cpu_threads, guest_ncpus);
	} else
		guest_ncpus = ncpus;
}

int
bhyve_pincpu_parse(const char *opt)
{
	const char *value;
	char *newval;
	char key[16];
	int vcpu, pcpu;

	if (sscanf(opt, "%d:%d", &vcpu, &pcpu) != 2) {
		fprintf(stderr, "invalid format: %s\n", opt);
		return (-1);
	}

	if (vcpu < 0) {
		fprintf(stderr, "invalid vcpu '%d'\n", vcpu);
		return (-1);
	}

	if (pcpu < 0 || pcpu >= SCORPI_CPU_SETSIZE) {
		fprintf(stderr,
		    "hostcpu '%d' outside valid range from "
		    "0 to %d\n",
		    pcpu, SCORPI_CPU_SETSIZE - 1);
		return (-1);
	}

	snprintf(key, sizeof(key), "vcpu.%d.cpuset", vcpu);
	value = get_config_value(key);

	if (asprintf(&newval, "%s%s%d", value != NULL ? value : "",
		value != NULL ? "," : "", pcpu) == -1) {
		perror("failed to build new cpuset string");
		return (-1);
	}

	set_config_value(key, newval);
	free(newval);
	return (0);
}

static void
parse_cpuset(int vcpu, const char *list, cpuset_t *set)
{
	char *cp;
	const char *token;
	int pcpu, start;

	SCORPI_CPU_ZERO(set);
	start = -1;
	token = list;
	for (;;) {
		pcpu = strtoul(token, &cp, 0);
		if (cp == token)
			errx(4, "invalid cpuset for vcpu %d: '%s'", vcpu, list);
		if (pcpu < 0 || pcpu >= SCORPI_CPU_SETSIZE)
			errx(4, "hostcpu '%d' outside valid range from 0 to %d",
			    pcpu, SCORPI_CPU_SETSIZE - 1);
		switch (*cp) {
		case ',':
		case '\0':
			if (start >= 0) {
				if (start > pcpu)
					errx(4, "Invalid hostcpu range %d-%d",
					    start, pcpu);
				while (start < pcpu) {
					SCORPI_CPU_SET(start, set);
					start++;
				}
				start = -1;
			}
			SCORPI_CPU_SET(pcpu, set);
			break;
		case '-':
			if (start >= 0)
				errx(4, "invalid cpuset for vcpu %d: '%s'",
				    vcpu, list);
			start = pcpu;
			break;
		default:
			errx(4, "invalid cpuset for vcpu %d: '%s'", vcpu, list);
		}
		if (*cp == '\0')
			break;
		token = cp + 1;
	}
}

static void
build_vcpumaps(void)
{
	char key[16];
	const char *value;
	int vcpu;

	vcpumap = calloc(guest_ncpus, sizeof(*vcpumap));
	for (vcpu = 0; vcpu < guest_ncpus; vcpu++) {
		snprintf(key, sizeof(key), "vcpu.%d.cpuset", vcpu);
		value = get_config_value(key);
		if (value == NULL)
			continue;
		vcpumap[vcpu] = malloc(sizeof(cpuset_t));
		if (vcpumap[vcpu] == NULL)
			err(4, "Failed to allocate cpuset for vcpu %d", vcpu);
		parse_cpuset(vcpu, value, vcpumap[vcpu]);
	}
}

void *
paddr_guest2host(struct vmctx *ctx, uintptr_t gaddr, size_t len)
{
	return (vm_map_gpa(ctx, gaddr, len));
}

#ifdef BHYVE_SNAPSHOT
uintptr_t
paddr_host2guest(struct vmctx *ctx, void *addr)
{
	return (vm_rev_map_gpa(ctx, addr));
}
#endif

int
msix_supported(void)
{
	return (msi_supported() && get_config_bool_default("virtio_msix", true));
}

int
msi_supported(void)
{
	return (bhyve_msi_supported());
}

struct vcpu *
fbsdrun_vcpu(int vcpuid)
{
	return (vcpu_info[vcpuid].vcpu);
}

static void *
fbsdrun_start_thread(void *param)
{
	char tname[MAXCOMLEN + 1];
	struct vcpu_info *vi = param;
	int error;

	snprintf(tname, sizeof(tname), "vcpu %d", vi->vcpuid);
	compat_set_thread_name(pthread_self(), tname);

#ifdef __APPLE__
	error = pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
	if (error != 0) {
		EPRINTLN("vcpu %d: failed to set thread QoS: %s",
		    vi->vcpuid, strerror(error));
	}
#endif

	if (vcpumap[vi->vcpuid] != NULL) {
		error = compat_set_thread_affinity(pthread_self(), vi->vcpuid,
		    vcpumap[vi->vcpuid]);
		assert(error == 0);
	}

#ifdef BHYVE_SNAPSHOT
	checkpoint_cpu_add(vi->vcpuid);
#endif
#ifdef BHYVE_GDB
	gdb_cpu_add(vi->vcpu);
#endif

	if (vm_vcpu_init(vi->vcpu)) {
		err(4, "failed to init vcpu");
	}

	vm_loop(vi->ctx, vi->vcpu);

	vm_vcpu_deinit(vi->vcpu);

	return (NULL);
}

void
fbsdrun_addcpu(int vcpuid)
{
	struct vcpu_info *vi;
	pthread_t thr;
	int error;

	vi = &vcpu_info[vcpuid];

	error = vm_activate_cpu(vi->vcpu);
	if (error != 0)
		err(EX_OSERR, "could not activate CPU %d", vi->vcpuid);

	SCORPI_CPU_SET_ATOMIC(vcpuid, &cpumask);

	error = vm_suspend_cpu(vi->vcpu);
	assert(error == 0);

	error = pthread_create(&thr, NULL, fbsdrun_start_thread, vi);

	assert(error == 0);
}

void
fbsdrun_deletecpu(int vcpu)
{
	static pthread_mutex_t resetcpu_mtx = PTHREAD_MUTEX_INITIALIZER;
	static pthread_cond_t resetcpu_cond = PTHREAD_COND_INITIALIZER;

	pthread_mutex_lock(&resetcpu_mtx);
	if (!SCORPI_CPU_ISSET(vcpu, &cpumask)) {
		EPRINTLN("Attempting to delete unknown cpu %d", vcpu);
		exit(4);
	}

	SCORPI_CPU_CLR(vcpu, &cpumask);

	if (vcpu != BSP) {
		pthread_cond_signal(&resetcpu_cond);
		pthread_mutex_unlock(&resetcpu_mtx);
		pthread_exit(NULL);
		/* NOTREACHED */
	}

	while (!SCORPI_CPU_EMPTY(&cpumask)) {
		pthread_cond_wait(&resetcpu_cond, &resetcpu_mtx);
	}
	pthread_mutex_unlock(&resetcpu_mtx);
}

int
fbsdrun_suspendcpu(int vcpuid)
{
	return (vm_suspend_cpu(vcpu_info[vcpuid].vcpu));
}

int
bhyve_reset_devices(struct vmctx *ctx)
{
	(void)ctx;

	pci_reset_devices();
	return (0);
}

static void
vm_wait_for_vcpu_active(struct vmctx *ctx, struct vcpu *vcpu)
{
	cpuset_t active_cpus;

	vm_active_cpus(ctx, &active_cpus);
	while (!SCORPI_CPU_ISSET(vcpu_id(vcpu), &active_cpus)) {
#if defined(__APPLE__) && defined(__aarch64__)
		/* Parked APs must service reset without reentering the old guest. */
		if (vm_cpu_has_pending_suspend(vcpu))
			return;
#endif
		usleep(100);
		vm_active_cpus(ctx, &active_cpus);
	}
}

static void
vm_loop(struct vmctx *ctx, struct vcpu *vcpu)
{
	struct vm_exit vme;
	struct vm_run vmrun;
	int error, rc;
	enum vm_exitcode exitcode;
	cpuset_t dmask;

	vmrun.vm_exit = &vme;
	vmrun.cpuset = &dmask;
	vmrun.cpusetsize = sizeof(dmask);

	while (1) {
		vm_wait_for_vcpu_active(ctx, vcpu);

		error = vm_run(vcpu, &vmrun);
		if (error != 0)
			break;

		exitcode = vme.exitcode;
		if (exitcode >= VM_EXITCODE_MAX ||
		    vmexit_handlers[exitcode] == NULL) {
			warnx("vm_loop: unexpected exitcode 0x%x", exitcode);
			exit(4);
		}

		rc = (*vmexit_handlers[exitcode])(ctx, vcpu, &vmrun);

		switch (rc) {
		case VMEXIT_CONTINUE:
			break;
		case VMEXIT_QUIT:
			return;
		case VMEXIT_ABORT:
			abort();
		default:
			exit(4);
		}
	}
	EPRINTLN("vm_run error %d, errno %d", error, errno);
	exit(4);
}

static bool
create_all_vcpu_threads_at_boot(void)
{
#if defined(__aarch64__)
	return (true);
#elif defined(__x86_64__)
	return (bootrom_boot());
#else
	return (false);
#endif
}

static bool
resume_all_vcpus_at_boot(struct vmctx *ctx)
{
#if defined(__aarch64__)
	return (vm_uses_in_kernel_psci(ctx));
#elif defined(__x86_64__)
	return (bootrom_boot());
#else
	return (false);
#endif
}

void
bhyve_set_yaml_config_file(const char *path)
{
	bhyve_yaml_config_file = path;
}

const char *
bhyve_get_yaml_config_file(void)
{
	return (bhyve_yaml_config_file);
}

void
bhyve_note_legacy_config_used(void)
{
	bhyve_cli_legacy_config_used = true;
}

bool
bhyve_legacy_config_used(void)
{
	return (bhyve_cli_legacy_config_used);
}

static int
num_vcpus_allowed(struct vmctx *ctx, struct vcpu *vcpu)
{
	uint16_t sockets, cores, threads, maxcpus;
	int tmp, error;

	/*
	 * The guest is allowed to spinup more than one processor only if the
	 * UNRESTRICTED_GUEST capability is available.
	 */
	error = vm_get_capability(vcpu, VM_CAP_UNRESTRICTED_GUEST, &tmp);
	if (error != 0)
		return (1);

	error = vm_get_topology(ctx, &sockets, &cores, &threads, &maxcpus);
	if (error == 0)
		return (maxcpus);
	else
		return (1);
}

static struct vmctx *
do_open(const char *vmname)
{
	struct vmctx *ctx;
	int error;
	bool romboot;

	romboot = bootrom_boot();

	/*
	 * If we don't have a boot ROM, the guest context must have been
	 * initialized by bhyveload(8) or equivalent.
	 */
	ctx = vm_openf(vmname, romboot ? VMMAPI_OPEN_REINIT : 0);
	if (ctx == NULL) {
		if (errno != ENOENT)
			err(4, "vm_openf");
		if (!romboot)
			errx(4, "no bootrom was configured");
		ctx = vm_openf(vmname, VMMAPI_OPEN_CREATE);
		if (ctx == NULL)
			err(4, "vm_openf");
	}

	error = vm_set_topology(ctx, cpu_sockets, cpu_cores, cpu_threads, 0);
	if (error)
		errx(EX_OSERR, "vm_set_topology");
	return (ctx);
}

static bool
bhyve_config_option_is_efi_key(const char *key, size_t key_len)
{
	return ((key_len == strlen("boot-order") &&
	    strncmp(key, "boot-order", key_len) == 0) ||
	    (key_len == strlen("boot-timeout") &&
	    strncmp(key, "boot-timeout", key_len) == 0) ||
	    (key_len == strlen("secure-boot") &&
	    strncmp(key, "secure-boot", key_len) == 0) ||
	    (key_len == strlen("boot-file") &&
	    strncmp(key, "boot-file", key_len) == 0));
}

static bool
bhyve_validate_efi_config_option(const char *key, size_t key_len,
    const char *value)
{
	const char *cp;

	if (key_len == strlen("boot-order") &&
	    strncmp(key, "boot-order", key_len) == 0) {
		if (value[0] == ':' || value[strlen(value) - 1] == ':')
			return (false);
		for (cp = value; *cp != '\0'; cp++) {
			if (*cp == ':' && cp[1] == ':')
				return (false);
		}
		return (true);
	}

	if (key_len == strlen("boot-timeout") &&
	    strncmp(key, "boot-timeout", key_len) == 0) {
		for (cp = value; *cp != '\0'; cp++) {
			if (*cp < '0' || *cp > '9')
				return (false);
		}
		return (true);
	}

	if (key_len == strlen("boot-file") &&
	    strncmp(key, "boot-file", key_len) == 0) {
		return (value[0] == '\\' || value[0] == '/');
	}

	return (key_len == strlen("secure-boot") &&
	    strncmp(key, "secure-boot", key_len) == 0 &&
	    (strcmp(value, "on") == 0 || strcmp(value, "off") == 0));
}

static bool
bhyve_parse_config_token(const char *option)
{
	const char *value;
	char *path;
	size_t key_len;

	value = strchr(option, '=');
	if (value == NULL || value[1] == '\0')
		return (false);
	key_len = (size_t)(value - option);
	if (key_len == 0)
		return (false);

	if (bhyve_config_option_is_efi_key(option, key_len)) {
		if (!bhyve_validate_efi_config_option(option, key_len,
		    value + 1))
			return (false);
		path = calloc(strlen("scorpi.") + key_len + 1, 1);
		if (path == NULL)
			err(4, "Failed to allocate memory");
		snprintf(path, strlen("scorpi.") + key_len + 1, "scorpi.%.*s",
		    (int)key_len, option);
	} else {
		path = strndup(option, key_len);
		if (path == NULL)
			err(4, "Failed to allocate memory");
	}

	set_config_value(path, value + 1);
	free(path);
	return (true);
}

bool
bhyve_parse_config_option(const char *option)
{
	char *params, *tok, *work;

	if (strchr(option, ',') == NULL)
		return (bhyve_parse_config_token(option));

	work = params = strdup(option);
	if (params == NULL)
		err(4, "Failed to allocate memory");
	while ((tok = strsep(&work, ",")) != NULL) {
		if (!bhyve_parse_config_token(tok)) {
			free(params);
			return (false);
		}
	}
	free(params);
	return (true);
}

void
bhyve_parse_simple_config_file(const char *path)
{
	FILE *fp;
	char *line, *cp;
	size_t linecap;
	unsigned int lineno;

	fp = fopen(path, "r");
	if (fp == NULL)
		err(4, "Failed to open configuration file %s", path);
	line = NULL;
	linecap = 0;
	lineno = 1;
	for (lineno = 1; getline(&line, &linecap, fp) > 0; lineno++) {
		if (*line == '#' || *line == '\n')
			continue;
		cp = strchr(line, '\n');
		if (cp != NULL)
			*cp = '\0';
		if (!bhyve_parse_config_option(line))
			errx(4, "%s line %u: invalid config option '%s'", path,
			    lineno, line);
	}
	free(line);
	fclose(fp);
}

#ifdef BHYVE_GDB
void
bhyve_parse_gdb_options(const char *opt)
{
	const char *sport;
	char *colon;

	if (opt[0] == 'w') {
		set_config_bool("gdb.wait", true);
		opt++;
	}

	colon = strrchr(opt, ':');
	if (colon == NULL) {
		sport = opt;
	} else {
		*colon = '\0';
		colon++;
		sport = colon;
		set_config_value("gdb.address", opt);
	}

	set_config_value("gdb.port", sport);
}
#endif

int
bhyve_run_configured_vm(void)
{
	int error;
	int max_vcpus, memflags;
	struct vcpu *bsp;
	struct vmctx *ctx;
	size_t memsize;
	const char *value, *vmname;
#ifdef BHYVE_SNAPSHOT
	struct restore_state rstate;
#endif

#ifdef BHYVE_SNAPSHOT
	if (restore_file != NULL) {
		error = load_restore_file(restore_file, &rstate);
		if (error) {
			fprintf(stderr,
			    "Failed to read checkpoint info from "
			    "file: '%s'.\n",
			    restore_file);
			return (1);
		}
		vmname = lookup_vmname(&rstate);
		if (vmname != NULL)
			set_config_value("name", vmname);
	}
#endif

	vmname = get_config_value("name");
	if (vmname == NULL)
		return (EX_USAGE);

	error = bhyve_config_defaults();
	if (error != 0)
		return (error);

	if (get_config_bool_default("config.dump", false)) {
		dump_config();
		return (1);
	}

	value = get_config_value("uuid");
	if (value != NULL) {
		if (uuid_parse(value, vm_uuid) != 0) {
			warnx("invalid UUID '%s'", value);
			return (EX_USAGE);
		}
	} else {
		uuid_generate(vm_uuid);
	}

	calc_topology();
	build_vcpumaps();

	value = get_config_value("memory.size");
	error = vm_parse_memsize(value, &memsize);
	if (error) {
		fprintf(stderr, "invalid memsize '%s'\n", value);
		return (EX_USAGE);
	}

	ctx = do_open(vmname);

#ifdef BHYVE_SNAPSHOT
	if (restore_file != NULL) {
		guest_ncpus = lookup_guest_ncpus(&rstate);
		memflags = lookup_memflags(&rstate);
		memsize = lookup_memsize(&rstate);
	}

	if (guest_ncpus < 1) {
		fprintf(stderr, "Invalid guest vCPUs (%d)\n", guest_ncpus);
		return (1);
	}
#endif

	bsp = vm_vcpu_open(ctx, BSP);
	max_vcpus = num_vcpus_allowed(ctx, bsp);
	if (guest_ncpus > max_vcpus) {
		fprintf(stderr, "%d vCPUs requested but only %d available\n",
		    guest_ncpus, max_vcpus);
		return (4);
	}

	bhyve_init_vcpu(bsp);

	/* Allocate per-VCPU resources. */
	vcpu_info = calloc(guest_ncpus, sizeof(*vcpu_info));
	for (int vcpuid = 0; vcpuid < guest_ncpus; vcpuid++) {
		vcpu_info[vcpuid].ctx = ctx;
		vcpu_info[vcpuid].vcpuid = vcpuid;
		if (vcpuid == BSP)
			vcpu_info[vcpuid].vcpu = bsp;
		else
			vcpu_info[vcpuid].vcpu = vm_vcpu_open(ctx, vcpuid);
	}

	memflags = 0;
	if (get_config_bool_default("memory.wired", false))
		memflags |= VM_MEM_F_WIRED;
	if (get_config_bool_default("memory.guest_in_core", false))
		memflags |= VM_MEM_F_INCORE;
	vm_set_memflags(ctx, memflags);
	error = vm_setup_memory(ctx, memsize, VM_MMAP_ALL);
	if (error) {
		fprintf(stderr, "Unable to setup memory (%d)\n", error);
		return (4);
	}

	init_mem(guest_ncpus);
	init_bootrom(ctx);

	/*
	 * Exit if a device emulation finds an error in its initialization
	 */
	if (init_pci(ctx) != 0) {
		EPRINTLN("Device emulation initialization error: %s",
		    strerror(errno));
		return (4);
	}

	if (init_tpm(ctx) != 0) {
		EPRINTLN("Failed to init TPM device");
		return (4);
	}

	if (bhyve_init_platform(ctx, bsp) != 0)
		return (4);

	/*
	 * Initialize after PCI, to allow a bootrom file to reserve the high
	 * region.
	 */
	if (get_config_bool("acpi_tables"))
		vmgenc_init(ctx);

	// acpi_build(ctx, guest_ncpus);

#ifdef BHYVE_GDB
	init_gdb(ctx);
#endif

	if (bhyve_init_platform_late(ctx, bsp) != 0)
		return (4);

	/*
	 * Add all vCPUs.
	 */
	if (create_all_vcpu_threads_at_boot()) {
		for (int vcpuid = 0; vcpuid < guest_ncpus; vcpuid++)
			bhyve_start_vcpu(vcpu_info[vcpuid].vcpu, vcpuid == BSP);
	} else {
		bhyve_start_vcpu(vcpu_info[0].vcpu, true);
	}

#ifdef BHYVE_SNAPSHOT
	if (restore_file != NULL) {
		FPRINTLN(stdout, "Pausing pci devs...");
		if (vm_pause_devices() != 0) {
			EPRINTLN("Failed to pause PCI device state.");
			return (1);
		}

		FPRINTLN(stdout, "Restoring vm mem...");
		if (restore_vm_mem(ctx, &rstate) != 0) {
			EPRINTLN("Failed to restore VM memory.");
			return (1);
		}

		FPRINTLN(stdout, "Restoring pci devs...");
		if (vm_restore_devices(&rstate) != 0) {
			EPRINTLN("Failed to restore PCI device state.");
			return (1);
		}

		FPRINTLN(stdout, "Restoring kernel structs...");
		if (vm_restore_kern_structs(ctx, &rstate) != 0) {
			EPRINTLN("Failed to restore kernel structs.");
			return (1);
		}

		FPRINTLN(stdout, "Resuming pci devs...");
		if (vm_resume_devices() != 0) {
			EPRINTLN("Failed to resume PCI device state.");
			return (1);
		}
	}
#endif

	/*
	 * Change the proc title to include the VM name.
	 */
	// setproctitle("%s", vmname);

#ifdef BHYVE_SNAPSHOT
	/*
	 * checkpointing thread for communication with bhyvectl
	 */
	if (init_checkpoint_thread(ctx) != 0)
		return (EX_OSERR);
#endif

	console_init();
	cnc_start_srv();
	if (virtio_vhost_transport_connect_configured_backends() != 0) {
		EPRINTLN("Failed to connect configured virtio vhost backends");
		return (4);
	}
	if (virtio_vhost_transport_wait_configured_backends_registered() != 0) {
		EPRINTLN("Failed to register configured virtio vhost backends");
		return (4);
	}

#ifdef BHYVE_SNAPSHOT
	if (restore_file != NULL) {
		destroy_restore_state(&rstate);
		if (vm_restore_time(ctx) < 0) {
			EPRINTLN("Unable to restore time");
			return (EX_OSERR);
		}

		for (int vcpuid = 0; vcpuid < guest_ncpus; vcpuid++)
			vm_resume_cpu(vcpu_info[vcpuid].vcpu);
	} else
#endif
		if (resume_all_vcpus_at_boot(ctx))
			vm_resume_all_cpus(ctx);
		else
			vm_resume_cpu(bsp);

	/*
	 * Head off to the main event dispatch loop
	 */
	mevent_dispatch();

	return (4);
}
