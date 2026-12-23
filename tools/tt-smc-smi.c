// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only
//
// A minimal tt-smi over the SMC messaging protocol (TENSTORRENT_IOCTL_SMC_SUBMIT):
// PING latency and a few telemetry values, as console text.  Every value it
// shows comes from firmware through a message slot, so it doubles as an
// end-to-end test of firmware, driver and protocol header together.
//
// To compile:
//  gcc -Wall -O2 -o tt-smc-smi tt-smc-smi.c
//
// Usage:
//  tt-smc-smi [-d DEV]... [-i MS] [-n COUNT]
//                  Show the devices, refreshing every MS ms (default 1000)
//                  COUNT times (default: until interrupted).  -n 1 prints
//                  once and doesn't clear the screen.
//  tt-smc-smi [-d DEV]... selftest
//                  End-to-end checks.  Telemetry read through messages is
//                  compared with the driver's hwmon values, which come from
//                  firmware's telemetry table by another path.
//
// DEV is a device number or path; the default is every /dev/tenstorrent/N.
// Exit status is 0 on success, 1 on any failure.

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "../ioctl.h"
#include "../smc_msg_proto.h"

#define MAX_DEVS	16
#define MAX_BATCH	16	// the driver's per-fd credit limit
#define WAIT_SLACK_MS	2000	// on top of the opcode's own timeout

struct dev {
	char path[PATH_MAX];
	char hwmon[PATH_MAX];	// "" if not found
	char sysfs[PATH_MAX];	// the device's tenstorrent class dir
	int fd;
	uint64_t cookie;

	// PING round trips in us, over the life of the program.
	unsigned pings;
	double rtt_min, rtt_max, rtt_sum;
};

// One message of a batch, and what came back.
struct call {
	uint16_t opcode;
	uint8_t args[TENSTORRENT_SMC_ARGS_MAX];
	uint16_t arg_len;
	int submit_err;			// -errno from SMC_SUBMIT, 0 if submitted
	bool done;
	struct tenstorrent_smc_completion c;
	double rtt_us;
};

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "tt-smc-smi: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static double now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static const char *op_name(uint16_t opcode)
{
	const struct smc_msg_opcode_info *info = smc_msg_opcode_lookup(opcode);

	return info ? info->name : "?";
}

static uint32_t op_timeout_ms(uint16_t opcode)
{
	const struct smc_msg_opcode_info *info = smc_msg_opcode_lookup(opcode);

	return info ? info->timeout_ms : 1000;
}

static const char *status_name(uint32_t status)
{
	switch (status) {
	case SMC_MSG_STATUS_OK: return "OK";
	case SMC_MSG_STATUS_UNKNOWN_OPCODE: return "UNKNOWN_OPCODE";
	case SMC_MSG_STATUS_BAD_ARGS: return "BAD_ARGS";
	case SMC_MSG_STATUS_BAD_TARGET: return "BAD_TARGET";
	case SMC_MSG_STATUS_BAD_BULK: return "BAD_BULK";
	case SMC_MSG_STATUS_BUSY: return "BUSY";
	case SMC_MSG_STATUS_CHIPLET_TIMEOUT: return "CHIPLET_TIMEOUT";
	case SMC_MSG_STATUS_IO: return "IO";
	default: return status >= SMC_MSG_STATUS_OPCODE_BASE ? "opcode-specific" : "?";
	}
}

static void call_init(struct call *k, uint16_t opcode, const void *args, uint16_t arg_len)
{
	memset(k, 0, sizeof(*k));
	k->opcode = opcode;
	k->arg_len = arg_len;
	if (args)
		memcpy(k->args, args, arg_len);
}

static void read_telem_init(struct call *k, uint16_t tag)
{
	struct smc_msg_READ_TELEM_args a = { .tag = tag };

	call_init(k, SMC_MSG_OP_READ_TELEM, &a, sizeof(a));
}

static void ping_init(struct call *k, uint32_t value)
{
	struct smc_msg_PING_args a = { .value = value };

	call_init(k, SMC_MSG_OP_PING, &a, sizeof(a));
}

// Submit up to MAX_BATCH messages together and collect every completion.
// Each message completes exactly once (the driver enforces its deadline), so
// this returns 0 once all are back, or -ETIMEDOUT if the driver itself stalls.
static int run_batch(struct dev *d, struct call *calls, unsigned n)
{
	uint64_t base = d->cookie;
	double start[MAX_BATCH];
	uint32_t wait_ms = 0;
	unsigned pending = 0;

	if (n > MAX_BATCH)
		die("batch of %u is over the fd's credits", n);
	d->cookie += n;

	for (unsigned i = 0; i < n; i++) {
		struct tenstorrent_smc_submit s;

		memset(&s, 0, sizeof(s));
		s.argsz = sizeof(s);
		s.opcode = calls[i].opcode;
		s.arg_len = calls[i].arg_len;
		s.cookie = base + i;
		memcpy(s.args, calls[i].args, calls[i].arg_len);

		calls[i].done = false;
		start[i] = now_us();
		if (ioctl(d->fd, TENSTORRENT_IOCTL_SMC_SUBMIT, &s) != 0) {
			calls[i].submit_err = -errno;
			continue;
		}
		calls[i].submit_err = 0;
		pending++;
		if (op_timeout_ms(calls[i].opcode) > wait_ms)
			wait_ms = op_timeout_ms(calls[i].opcode);
	}

	while (pending > 0) {
		struct pollfd p = { .fd = d->fd, .events = POLLIN };
		struct tenstorrent_smc_completion c;
		ssize_t r;
		int rc;

		rc = poll(&p, 1, wait_ms + WAIT_SLACK_MS);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc <= 0)
			return -ETIMEDOUT;

		r = read(d->fd, &c, sizeof(c));
		if (r < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (r != sizeof(c))
			die("%s: read() returned %zd: %s", d->path, r, strerror(errno));

		uint64_t i = c.cookie - base;
		if (c.cookie < base || i >= n || calls[i].done || calls[i].submit_err)
			die("%s: completion for unknown cookie %" PRIu64, d->path, c.cookie);

		calls[i].c = c;
		calls[i].done = true;
		calls[i].rtt_us = now_us() - start[i];
		pending--;
	}

	return 0;
}

// The completion was a firmware answer with status OK.
static bool call_ok(const struct call *k)
{
	return k->submit_err == 0 && k->done && k->c.error == 0 && k->c.status == SMC_MSG_STATUS_OK;
}

static const char *call_error(const struct call *k, char *buf, size_t len)
{
	if (k->submit_err)
		snprintf(buf, len, "submit failed: %s", strerror(-k->submit_err));
	else if (!k->done)
		snprintf(buf, len, "no completion");
	else if (k->c.error)
		snprintf(buf, len, "%s", strerror(-k->c.error));
	else
		snprintf(buf, len, "status %u (%s)", k->c.status, status_name(k->c.status));
	return buf;
}

static uint32_t rsp_u32(const struct call *k, size_t offset)
{
	uint32_t v;

	memcpy(&v, k->c.rsp + offset, sizeof(v));
	return v;
}

// ---- devices ----

static void find_sysfs(struct dev *d)
{
	char pattern[PATH_MAX + 32];
	struct stat st;
	glob_t g;

	d->sysfs[0] = d->hwmon[0] = '\0';
	if (fstat(d->fd, &st) != 0)
		return;

	snprintf(d->sysfs, sizeof(d->sysfs), "/sys/dev/char/%u:%u", major(st.st_rdev),
		 minor(st.st_rdev));
	snprintf(pattern, sizeof(pattern), "%s/device/hwmon/hwmon*", d->sysfs);
	if (glob(pattern, 0, NULL, &g) == 0 && g.gl_pathc > 0)
		snprintf(d->hwmon, sizeof(d->hwmon), "%s", g.gl_pathv[0]);
	globfree(&g);
}

static void dev_open(struct dev *d, const char *arg)
{
	char *end;

	memset(d, 0, sizeof(*d));
	strtol(arg, &end, 10);
	if (*arg && !*end)
		snprintf(d->path, sizeof(d->path), "/dev/tenstorrent/%s", arg);
	else
		snprintf(d->path, sizeof(d->path), "%s", arg);

	d->fd = open(d->path, O_RDWR | O_CLOEXEC);
	if (d->fd < 0)
		die("open %s: %s", d->path, strerror(errno));
	d->cookie = 1;
	d->rtt_min = INFINITY;
	find_sysfs(d);
}

static unsigned all_devices(struct dev *devs)
{
	unsigned n = 0;
	glob_t g;

	if (glob("/dev/tenstorrent/[0-9]*", 0, NULL, &g) != 0)
		die("no devices in /dev/tenstorrent");
	for (size_t i = 0; i < g.gl_pathc && n < MAX_DEVS; i++)
		dev_open(&devs[n++], g.gl_pathv[i]);
	globfree(&g);
	return n;
}

// Read an integer from a sysfs file, or return false.
static bool read_sysfs_long(const char *dir, const char *name, long *v)
{
	char path[PATH_MAX + 64];
	FILE *f;
	bool ok;

	if (!dir[0])
		return false;
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "r");
	if (!f)
		return false;
	ok = fscanf(f, "%ld", v) == 1;
	fclose(f);
	return ok;
}

// ---- telemetry ----

enum fmt {
	FMT_TEMP_16_16,	// signed 16.16 fixed point, degrees C
	FMT_MV,		// millivolts, shown as volts
	FMT_U16,	// low 16 bits, with a unit
	FMT_RPM,	// 0xFFFFFFFF if fan control is off
	FMT_PERCENT,	// 0xFFFFFFFF if fan control is off
	FMT_U32,
};

struct telem_item {
	uint16_t tag;
	const char *label;
	enum fmt fmt;
	const char *unit;
};

// Tag numbers from tt-system-firmware's telemetry.h.
#define TAG_VCORE		6
#define TAG_VCORE_POWER		7
#define TAG_TDC			8
#define TAG_ASIC_TEMPERATURE	11
#define TAG_AICLK		14
#define TAG_AXICLK		15
#define TAG_ARCCLK		16
#define TAG_FLASH_BUNDLE_VERSION 28
#define TAG_FAN_SPEED		31
#define TAG_TIMER_HEARTBEAT	32
#define TAG_FAN_RPM		41
#define TAG_INPUT_POWER		54

static const struct telem_item telem_items[] = {
	{ TAG_ASIC_TEMPERATURE,	"ASIC temp",	FMT_TEMP_16_16,	"C" },
	{ TAG_VCORE,		"Vcore",	FMT_MV,		"V" },
	{ TAG_VCORE_POWER,	"Power",	FMT_U16,	"W" },
	{ TAG_INPUT_POWER,	"Input power",	FMT_U16,	"W" },
	{ TAG_TDC,		"Current",	FMT_U16,	"A" },
	{ TAG_AICLK,		"AICLK",	FMT_U16,	"MHz" },
	{ TAG_AXICLK,		"AXICLK",	FMT_U16,	"MHz" },
	{ TAG_ARCCLK,		"ARCCLK",	FMT_U16,	"MHz" },
	{ TAG_FAN_RPM,		"Fan",		FMT_RPM,	"RPM" },
	{ TAG_FAN_SPEED,	"Fan speed",	FMT_PERCENT,	"%" },
	{ TAG_TIMER_HEARTBEAT,	"Heartbeat",	FMT_U32,	"" },
};
#define NUM_TELEM (sizeof(telem_items) / sizeof(telem_items[0]))

static double temp_c(uint32_t raw)
{
	return (int32_t)raw / 65536.0;
}

static void format_value(const struct telem_item *t, uint32_t raw, char *buf, size_t len)
{
	switch (t->fmt) {
	case FMT_TEMP_16_16:
		snprintf(buf, len, "%.1f %s", temp_c(raw), t->unit);
		break;
	case FMT_MV:
		snprintf(buf, len, "%.3f %s", raw / 1000.0, t->unit);
		break;
	case FMT_U16:
		snprintf(buf, len, "%u %s", raw & 0xFFFF, t->unit);
		break;
	case FMT_RPM:
	case FMT_PERCENT:
		if (raw == 0xFFFFFFFF)
			snprintf(buf, len, "fan control off");
		else
			snprintf(buf, len, "%u %s", raw, t->unit);
		break;
	case FMT_U32:
		snprintf(buf, len, "%u", raw);
		break;
	}
}

static void format_version(uint32_t v, char *buf, size_t len)
{
	snprintf(buf, len, "%u.%u.%u.%u", v >> 24, (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

// ---- display ----

static int show_device(struct dev *d)
{
	struct call calls[1 + NUM_TELEM];
	struct smc_msg_GET_INFO_rsp info;
	char buf[128], ver[32];
	struct call ping;
	int failures = 0;

	// PING alone, so its round trip isn't shared with other messages.
	ping_init(&ping, (uint32_t)d->cookie);
	if (run_batch(d, &ping, 1) != 0)
		die("%s: driver never completed PING", d->path);

	call_init(&calls[0], SMC_MSG_OP_GET_INFO, NULL, 0);
	for (unsigned i = 0; i < NUM_TELEM; i++)
		read_telem_init(&calls[1 + i], telem_items[i].tag);
	if (run_batch(d, calls, 1 + NUM_TELEM) != 0)
		die("%s: driver never completed a message", d->path);

	if (call_ok(&calls[0])) {
		memcpy(&info, calls[0].c.rsp, sizeof(info));
		format_version(info.fw_version, ver, sizeof(ver));
		printf("%s  firmware %s  protocol %u.%u  slots %u  epoch %08x  up %u.%u s\n",
		       d->path, ver, info.proto_version >> 16, info.proto_version & 0xFFFF,
		       info.num_slots, info.fw_epoch, info.uptime_ms / 1000,
		       (info.uptime_ms / 100) % 10);
	} else {
		printf("%s  GET_INFO: %s\n", d->path, call_error(&calls[0], buf, sizeof(buf)));
		failures++;
	}

	if (call_ok(&ping)) {
		d->pings++;
		d->rtt_sum += ping.rtt_us;
		if (ping.rtt_us < d->rtt_min)
			d->rtt_min = ping.rtt_us;
		if (ping.rtt_us > d->rtt_max)
			d->rtt_max = ping.rtt_us;
		printf("  %-12s %.0f us round trip, %u us in firmware"
		       "   (min %.0f / avg %.0f / max %.0f us over %u)\n",
		       "Ping", ping.rtt_us, ping.c.fw_elapsed_us, d->rtt_min, d->rtt_sum / d->pings,
		       d->rtt_max, d->pings);
	} else {
		printf("  %-12s %s\n", "Ping", call_error(&ping, buf, sizeof(buf)));
		failures++;
	}

	for (unsigned i = 0; i < NUM_TELEM; i++) {
		const struct call *k = &calls[1 + i];

		if (call_ok(k)) {
			format_value(&telem_items[i], rsp_u32(k, 0), buf, sizeof(buf));
		} else if (k->done && !k->c.error && k->c.status == SMC_MSG_READ_TELEM_STATUS_NO_TAG) {
			snprintf(buf, sizeof(buf), "not published");
		} else {
			call_error(k, buf, sizeof(buf));
			failures++;
		}
		printf("  %-12s %s\n", telem_items[i].label, buf);
	}

	return failures;
}

static int monitor(struct dev *devs, unsigned ndevs, long interval_ms, long count)
{
	bool clear = isatty(STDOUT_FILENO) && count != 1;
	int failures = 0;

	for (long iter = 0; count <= 0 || iter < count; iter++) {
		char when[64];
		time_t t;

		if (iter > 0)
			usleep(interval_ms * 1000);

		t = time(NULL);
		strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&t));
		if (clear)
			printf("\033[H\033[2J");
		printf("tt-smc-smi  %s  (SMC messaging, %u device%s)\n\n", when, ndevs,
		       ndevs == 1 ? "" : "s");

		for (unsigned i = 0; i < ndevs; i++) {
			failures += show_device(&devs[i]);
			printf("\n");
		}
		fflush(stdout);
	}

	return failures ? 1 : 0;
}

// ---- selftest ----

static int checks, check_failures;

static bool check(bool ok, const char *fmt, ...)
{
	va_list ap;

	checks++;
	if (!ok)
		check_failures++;
	printf("  %s  ", ok ? "PASS" : "FAIL");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	return ok;
}

static bool read_one_telem(struct dev *d, uint16_t tag, uint32_t *value, struct call *out)
{
	struct call k;

	read_telem_init(&k, tag);
	if (run_batch(d, &k, 1) != 0)
		die("%s: driver never completed READ_TELEM", d->path);
	if (out)
		*out = k;
	if (!call_ok(&k))
		return false;
	*value = rsp_u32(&k, 0);
	return true;
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y;
}

// Compare a message reading with hwmon readings taken just before and after
// it: the value may move between reads, so accept anything within tol of
// the range they span.  Retries a few times for values that move a lot.
static void check_against_hwmon(struct dev *d, const char *what, uint16_t tag, const char *attr,
				double (*from_msg)(uint32_t), double hwmon_scale, double tol,
				const char *unit)
{
	double msg = 0, lo = 0, hi = 0;
	bool ok = false;
	long h1, h2;
	uint32_t raw;

	if (!read_sysfs_long(d->hwmon, attr, &h1)) {
		printf("  SKIP  %s: no hwmon %s\n", what, attr);
		return;
	}

	for (int attempt = 0; attempt < 5 && !ok; attempt++) {
		if (!read_sysfs_long(d->hwmon, attr, &h1) || !read_one_telem(d, tag, &raw, NULL) ||
		    !read_sysfs_long(d->hwmon, attr, &h2))
			break;
		msg = from_msg(raw);
		lo = (h1 < h2 ? h1 : h2) * hwmon_scale;
		hi = (h1 < h2 ? h2 : h1) * hwmon_scale;
		ok = msg >= lo - tol && msg <= hi + tol;
	}

	check(ok, "%s via READ_TELEM %.3f %s, via hwmon %.3f..%.3f %s", what, msg, unit, lo, hi,
	      unit);
}

static double conv_temp(uint32_t raw) { return temp_c(raw); }
static double conv_u16(uint32_t raw) { return raw & 0xFFFF; }
static double conv_raw(uint32_t raw) { return raw; }

static void selftest_device(struct dev *d)
{
	struct smc_msg_GET_INFO_rsp info = { 0 };
	struct call k, batch[MAX_BATCH];
	char buf[128], ver[32];
	uint32_t v, hb1, hb2;
	double rtts[200];
	unsigned bad = 0;
	int rc;

	printf("%s\n", d->path);

	// GET_INFO describes a protocol this tool understands.
	call_init(&k, SMC_MSG_OP_GET_INFO, NULL, 0);
	rc = run_batch(d, &k, 1);
	if (rc == 0 && k.submit_err == -ENODEV) {
		check(false, "SMC_SUBMIT refused with ENODEV: firmware has no SMC message mailbox");
		return;
	}
	if (check(rc == 0 && call_ok(&k) && k.c.rsp_len == sizeof(info), "GET_INFO: %s",
		  call_ok(&k) ? "OK" : call_error(&k, buf, sizeof(buf))))
		memcpy(&info, k.c.rsp, sizeof(info));
	format_version(info.fw_version, ver, sizeof(ver));
	check(info.proto_version >> 16 == SMC_MSG_PROTO_VERSION_MAJOR,
	      "protocol %u.%u, tool built for %u.%u", info.proto_version >> 16,
	      info.proto_version & 0xFFFF, SMC_MSG_PROTO_VERSION_MAJOR, SMC_MSG_PROTO_VERSION_MINOR);
	check(info.num_slots > 0 && (info.num_slots & (info.num_slots - 1)) == 0,
	      "%u slots (a power of two)", info.num_slots);
	check(info.fw_epoch != 0, "firmware epoch %08x", info.fw_epoch);
	check(info.chiplets_ready & 1, "chiplets ready %#x includes this SMC", info.chiplets_ready);

	// PING, one at a time: every answer echoes value + 1 and the same epoch.
	for (unsigned i = 0; i < 200; i++) {
		ping_init(&k, 0x1000 + i);
		run_batch(d, &k, 1);
		rtts[i] = k.rtt_us;
		if (!call_ok(&k) || rsp_u32(&k, 0) != 0x1001 + i || rsp_u32(&k, 4) != info.fw_epoch)
			bad++;
	}
	qsort(rtts, 200, sizeof(rtts[0]), cmp_double);
	check(bad == 0, "200 PINGs: %u wrong; round trip min %.0f / median %.0f / p99 %.0f us",
	      bad, rtts[0], rtts[100], rtts[197]);

	// Telemetry the display shows: published and plausible.  Read before
	// check(): argument evaluation order would otherwise print stale values.
	bool got;

	v = 0;
	got = read_one_telem(d, TAG_FLASH_BUNDLE_VERSION, &v, NULL);
	check(got && v == info.fw_version, "flash bundle version %s matches GET_INFO", ver);
	v = 0;
	got = read_one_telem(d, TAG_ASIC_TEMPERATURE, &v, NULL);
	check(got && temp_c(v) > 0 && temp_c(v) < 110, "ASIC temperature %.1f C is plausible",
	      temp_c(v));
	v = 0;
	got = read_one_telem(d, TAG_VCORE, &v, NULL);
	check(got && v >= 500 && v <= 1000, "Vcore %u mV is plausible", v);
	v = 0;
	got = read_one_telem(d, TAG_AICLK, &v, NULL);
	check(got && (v & 0xFFFF) >= 200 && (v & 0xFFFF) <= 2000, "AICLK %u MHz is plausible",
	      v & 0xFFFF);

	// Telemetry is live: the heartbeat moves.
	hb1 = hb2 = 0;
	read_one_telem(d, TAG_TIMER_HEARTBEAT, &hb1, NULL);
	usleep(1200 * 1000);
	read_one_telem(d, TAG_TIMER_HEARTBEAT, &hb2, NULL);
	check(hb2 != hb1, "heartbeat moved from %u to %u in 1.2 s", hb1, hb2);

	// Same values as the driver's hwmon, which reads firmware's telemetry table directly.
	check_against_hwmon(d, "ASIC temperature", TAG_ASIC_TEMPERATURE, "temp1_input", conv_temp,
			    0.001, 3.0, "C");
	check_against_hwmon(d, "Vcore", TAG_VCORE, "in0_input", conv_raw, 1, 25, "mV");
	check_against_hwmon(d, "Current", TAG_TDC, "curr1_input", conv_u16, 0.001, 3, "A");
	check_against_hwmon(d, "Power", TAG_VCORE_POWER, "power1_input", conv_u16, 1e-6, 3, "W");
	if (d->sysfs[0]) {
		long aiclk;
		char dir[PATH_MAX + 16];

		snprintf(dir, sizeof(dir), "%s", d->sysfs);
		if (read_sysfs_long(dir, "tt_aiclk", &aiclk)) {
			read_one_telem(d, TAG_AICLK, &v, NULL);
			check((long)(v & 0xFFFF) == aiclk || labs((long)(v & 0xFFFF) - aiclk) <= 100,
			      "AICLK via READ_TELEM %u MHz, via sysfs %ld MHz", v & 0xFFFF, aiclk);
		}
	}

	// A full batch of mixed messages: every one comes back once, matched by cookie.
	for (unsigned i = 0; i < MAX_BATCH; i++) {
		if (i % 2)
			ping_init(&batch[i], 0x2000 + i);
		else
			read_telem_init(&batch[i], telem_items[(i / 2) % NUM_TELEM].tag);
	}
	rc = run_batch(d, batch, MAX_BATCH);
	bad = 0;
	for (unsigned i = 0; i < MAX_BATCH; i++) {
		const struct call *b = &batch[i];
		bool no_tag = b->done && !b->c.error && b->c.status == SMC_MSG_READ_TELEM_STATUS_NO_TAG;

		if (!(call_ok(b) || (b->opcode == SMC_MSG_OP_READ_TELEM && no_tag)) ||
		    b->c.opcode != b->opcode ||
		    (b->opcode == SMC_MSG_OP_PING && rsp_u32(b, 0) != 0x2001 + i))
			bad++;
	}
	check(rc == 0 && bad == 0, "%u messages in flight at once: %u wrong", MAX_BATCH, bad);

	// Errors are reported, not guessed at.
	read_one_telem(d, 0xFFFF, &v, &k);
	check(k.done && !k.c.error && k.c.status == SMC_MSG_READ_TELEM_STATUS_NO_TAG,
	      "unpublished tag: %s", k.done && !k.c.error && k.c.status == 256 ? "NO_TAG" :
	      call_error(&k, buf, sizeof(buf)));

	struct smc_msg_READ_TELEM_args reserved = { .tag = TAG_VCORE, .reserved = 1 };
	call_init(&k, SMC_MSG_OP_READ_TELEM, &reserved, sizeof(reserved));
	run_batch(d, &k, 1);
	check(k.done && !k.c.error && k.c.status == SMC_MSG_STATUS_BAD_ARGS,
	      "nonzero reserved field: %s", call_error(&k, buf, sizeof(buf)));

	call_init(&k, SMC_MSG_OP_READ_TELEM, &reserved, 2);
	run_batch(d, &k, 1);
	check(k.done && !k.c.error && k.c.status == SMC_MSG_STATUS_BAD_ARGS,
	      "short arguments: %s", call_error(&k, buf, sizeof(buf)));

	call_init(&k, 0x7777, NULL, 0);
	run_batch(d, &k, 1);
	check(k.submit_err == -EOPNOTSUPP, "opcode not in the table: %s",
	      call_error(&k, buf, sizeof(buf)));

	call_init(&k, SMC_MSG_OP_TELEM_START, NULL, 0);
	run_batch(d, &k, 1);
	check(k.submit_err == -EPERM, "kernel-only %s from user space: %s",
	      op_name(SMC_MSG_OP_TELEM_START), call_error(&k, buf, sizeof(buf)));

	// Same firmware throughout: no restart while we tested.
	call_init(&k, SMC_MSG_OP_GET_INFO, NULL, 0);
	run_batch(d, &k, 1);
	check(call_ok(&k) && rsp_u32(&k, offsetof(struct smc_msg_GET_INFO_rsp, fw_epoch)) ==
				     info.fw_epoch &&
		      rsp_u32(&k, offsetof(struct smc_msg_GET_INFO_rsp, uptime_ms)) > info.uptime_ms,
	      "epoch unchanged and uptime advanced");
}

static int selftest(struct dev *devs, unsigned ndevs)
{
	for (unsigned i = 0; i < ndevs; i++)
		selftest_device(&devs[i]);

	printf("\n%d of %d checks passed\n", checks - check_failures, checks);
	return check_failures ? 1 : 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: tt-smc-smi [-d DEV]... [-i MS] [-n COUNT]\n"
		"       tt-smc-smi [-d DEV]... selftest\n");
	exit(1);
}

int main(int argc, char **argv)
{
	struct dev devs[MAX_DEVS];
	unsigned ndevs = 0;
	long interval_ms = 1000, count = 0;
	int opt;

	while ((opt = getopt(argc, argv, "d:i:n:h")) != -1) {
		switch (opt) {
		case 'd':
			if (ndevs == MAX_DEVS)
				die("too many devices");
			dev_open(&devs[ndevs++], optarg);
			break;
		case 'i':
			interval_ms = strtol(optarg, NULL, 0);
			if (interval_ms <= 0)
				usage();
			break;
		case 'n':
			count = strtol(optarg, NULL, 0);
			if (count <= 0)
				usage();
			break;
		default:
			usage();
		}
	}

	if (ndevs == 0)
		ndevs = all_devices(devs);

	if (optind < argc) {
		if (strcmp(argv[optind], "selftest") != 0 || optind + 1 != argc)
			usage();
		return selftest(devs, ndevs);
	}

	return monitor(devs, ndevs, interval_ms, count);
}
