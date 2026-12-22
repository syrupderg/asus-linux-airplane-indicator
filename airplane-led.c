// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Drive the ASUS airplane-mode light (ITE5570 HID controller).
 * What it shows is set by SHOW in /etc/airplane-led.conf; see usage() below.
 *
 * Radio and lock states are only read, never changed. Num/Caps/Scroll Lock come
 * from sysfs and the Windows key lock from the ASUS firmware, so the keyboard
 * itself is never opened. winlock does open the separate "Asus WMI hotkeys"
 * device, to know when to check. Its key code alone is not enough: pressing Win
 * while locked sends the same one.
 *
 * KDE's airplane mode powers Bluetooth down without rfkill-blocking it, so
 * Bluetooth is judged by whether the adapter is up.
 *
 * The chip ignores the output writes hidraw makes and only obeys a HID-over-I2C
 * SET_REPORT command, so that is sent through i2c-dev. 0 = lit, 1 = off.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/rfkill.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef VERSION
#define VERSION "unknown"
#endif
#ifndef ROOT /* path prefix, for testing against a fake system */
#define ROOT ""
#endif
#ifndef TFD_TIMER_CANCEL_ON_SET
#define TFD_TIMER_CANCEL_ON_SET (1 << 1)
#endif

#define CONFIG "/etc/airplane-led.conf"
#define WMI_DEBUGFS ROOT "/sys/kernel/debug/asus-nb-wmi/"
#define WINLOCK_DEVICE "0x130024"
#define I2C_ADDR 0x3A
#define HCIGETDEVINFO _IOR('H', 211, int)
#define HCI_UP 1u

enum { EXIT_BAD_SETTING = 2 }; /* retrying would not help */

/* The I2C address and inverted value are only confirmed on these boards. */
static const char *const tested_boards[] = { "FA617NSR" };

static const char hid_id[] = "HID_ID=0018:0000048D:00008051";
static const uint8_t descriptor[] = {
	0x05, 0x01, 0x09, 0x0c, 0xa1, 0x01, 0x85, 0x04, 0x15, 0x00, 0x25, 0x01,
	0x09, 0xc6, 0x95, 0x01, 0x75, 0x01, 0x81, 0x06, 0x75, 0x07, 0x81, 0x03,
	0x09, 0xc7, 0x75, 0x01, 0x91, 0x02, 0x75, 0x07, 0x91, 0x03, 0xc0,
};

static void usage(FILE *out)
{
	fputs("Usage: airplane-led [-n] [-c FILE]   run the service\n"
	      "       airplane-led find             look for the light's chip, sending nothing\n"
	      "       airplane-led test             blink the light 3 times\n"
	      "       airplane-led on|off           set the light once\n"
	      "\n"
	      "  -n, --dry-run   print instead of sending\n"
	      "  -c FILE         settings file (default " CONFIG ")\n"
	      "  -V, --version   print the version\n"
	      "\n"
	      "Settings:\n"
	      "  SHOW=airplane             Wi-Fi and mobile data blocked and Bluetooth off\n"
	      "  SHOW=numlock              Num Lock (also capslock, scrolllock)\n"
	      "  SHOW=winlock              Windows key locked with Fn+Win\n"
	      "  SHOW=led:NAME             follow /sys/class/leds/NAME (wildcards allowed)\n"
	      "  SHOW=file:/PATH           lit unless the file is missing, empty, 0 or off\n"
	      "  SHOW=on, SHOW=off         fixed\n"
	      "  INVERT=yes                swap lit and unlit\n"
	      "  FORCE=yes                 run on untested laptops\n", out);
}

static void die(int code, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(code);
}

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
	struct timespec ts = { ms / 1000, ms % 1000 * 1000000 };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static char *trim(char *s)
{
	size_t n;

	while (isspace((unsigned char)*s))
		s++;
	n = strlen(s);
	while (n && isspace((unsigned char)s[n - 1]))
		s[--n] = '\0';
	return s;
}

/* Read a small file into buf. Returns its length, or -1. */
static ssize_t read_raw(const char *path, void *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	size_t len = 0;
	ssize_t n = 0;

	if (fd < 0)
		return -1;
	while (len < size && (n = read(fd, (char *)buf + len, size - len)) > 0)
		len += (size_t)n;
	close(fd);
	return n < 0 ? -1 : (ssize_t)len;
}

/* As read_raw, but as trimmed text; empty if unreadable. */
static char *read_text(const char *path, char *buf, size_t size)
{
	ssize_t n = read_raw(path, buf, size - 1);

	buf[n < 0 ? 0 : n] = '\0';
	return trim(buf);
}

/* ---- The light ---------------------------------------------------------- */

/* Find the i2c bus number holding exactly the expected chip, or -1. */
static int find_bus(void)
{
	static const char client[] = "/i2c-ITE5570:00/";
	glob_t g;
	int bus = -1;

	if (glob(ROOT "/sys/class/hidraw/hidraw*/device", 0, NULL, &g))
		return -1;
	for (size_t i = 0; i < g.gl_pathc && bus < 0; i++) {
		char path[PATH_MAX], real[PATH_MAX], text[1024];
		uint8_t desc[sizeof(descriptor) + 1];
		char *end, *start;

		snprintf(path, sizeof(path), "%s/uevent", g.gl_pathv[i]);
		if (!strstr(read_text(path, text, sizeof(text)), hid_id))
			continue;
		snprintf(path, sizeof(path), "%s/report_descriptor", g.gl_pathv[i]);
		if (read_raw(path, desc, sizeof(desc)) != sizeof(descriptor) ||
		    memcmp(desc, descriptor, sizeof(descriptor)))
			continue;
		if (!realpath(g.gl_pathv[i], real) || !(end = strstr(real, client)))
			continue;
		*end = '\0';
		start = strrchr(real, '/');
		if (start && sscanf(start, "/i2c-%d", &bus) != 1)
			bus = -1;
	}
	globfree(&g);
	return bus;
}

/* Make sure /dev/i2c-N exists, loading i2c-dev if needed. */
static bool bus_ready(int bus)
{
	char path[PATH_MAX];
	pid_t pid;

	snprintf(path, sizeof(path), ROOT "/dev/i2c-%d", bus);
	if (!access(path, F_OK))
		return true;
	pid = fork();
	if (!pid) {
		execlp("modprobe", "modprobe", "i2c-dev", (char *)NULL);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
	sleep_ms(500);
	return !access(path, F_OK);
}

static int set_light(int bus, bool lit, bool dry)
{
	/* command register 5; output report 4, opcode SET_REPORT; data register 6;
	 * length 4 (including itself); report id 4; value */
	uint8_t data[] = { 5, 0, 0x24, 3, 6, 0, 4, 0, 4, lit ? 0 : 1 };
	struct i2c_msg msg = { .addr = I2C_ADDR, .len = sizeof(data), .buf = data };
	struct i2c_rdwr_ioctl_data xfer = { .msgs = &msg, .nmsgs = 1 };
	char path[PATH_MAX];
	int fd, ret = -1;

	if (dry) {
		printf("light %s (dry run:", lit ? "on" : "off");
		for (size_t i = 0; i < sizeof(data); i++)
			printf(" %02x", data[i]);
		puts(")");
		return 0;
	}
	snprintf(path, sizeof(path), ROOT "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return -1;
	}
	for (int i = 0; i < 3 && ret < 0; i++) {
		if (i)
			sleep_ms(200);
		ret = ioctl(fd, I2C_RDWR, &xfer);
	}
	if (ret < 0)
		fprintf(stderr, "Sending to the light failed: %s\n", strerror(errno));
	else
		printf("light %s\n", lit ? "on" : "off");
	close(fd);
	return ret < 0 ? -1 : 0;
}

/* ---- What the light can show -------------------------------------------- */

struct source {
	int (*lit)(struct source *); /* 1 lit, 0 unlit, -1 error */
	int fd;                      /* wakes the main loop, or -1 */
	int timeout;                 /* ms until the next check, or -1 */
	const char *arg;
	int64_t check_at;
	glob_t leds;
	bool have_leds, fixed;
	struct { uint32_t idx; bool blocked; } radios[32];
	size_t nradios;
};

static bool bluetooth_on(void)
{
	DIR *dir = opendir(ROOT "/sys/class/bluetooth");
	struct dirent *e;
	bool on = false;
	int fd = -1;

	if (!dir)
		return false;
	while (!on && (e = readdir(dir))) {
		/* struct hci_dev_info: u16 dev_id first, u32 flags at offset 16 */
		_Alignas(4) uint8_t info[128] = { 0 };
		unsigned int id;
		uint32_t flags;
		uint16_t id16;
		char extra;

		if (sscanf(e->d_name, "hci%u%c", &id, &extra) != 1)
			continue; /* connections are named hci0:1 */
		if (fd < 0)
			fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, 1 /* BTPROTO_HCI */);
		id16 = (uint16_t)id;
		memcpy(info, &id16, sizeof(id16));
		if (fd < 0 || ioctl(fd, HCIGETDEVINFO, info)) {
			if (errno != ENODEV)
				on = true; /* unknown: do not claim airplane mode */
			continue;
		}
		memcpy(&flags, info + 16, sizeof(flags));
		on = flags & HCI_UP;
	}
	if (fd >= 0)
		close(fd);
	closedir(dir);
	return on;
}

static int airplane_lit(struct source *s)
{
	struct rfkill_event ev;
	bool blocked;
	ssize_t n;

	while ((n = read(s->fd, &ev, RFKILL_EVENT_SIZE_V1)) == RFKILL_EVENT_SIZE_V1) {
		size_t i = 0;

		if (ev.type != RFKILL_TYPE_WLAN && ev.type != RFKILL_TYPE_WWAN)
			continue;
		while (i < s->nradios && s->radios[i].idx != ev.idx)
			i++;
		if (ev.op == RFKILL_OP_DEL) {
			if (i < s->nradios)
				s->radios[i] = s->radios[--s->nradios];
			continue;
		}
		if (i == sizeof(s->radios) / sizeof(s->radios[0]))
			continue;
		if (i == s->nradios)
			s->nradios++;
		s->radios[i].idx = ev.idx;
		s->radios[i].blocked = ev.soft || ev.hard;
	}
	if (n >= 0 || errno != EAGAIN) {
		fprintf(stderr, "Reading /dev/rfkill failed\n");
		return -1;
	}
	blocked = s->nradios > 0;
	for (size_t i = 0; i < s->nradios; i++)
		blocked = blocked && s->radios[i].blocked;
	/* Bluetooth power changes send no rfkill event, so check it each second, but
	 * only while Wi-Fi is blocked. Otherwise sleep until something happens. */
	s->timeout = blocked ? 1000 : -1;
	return blocked && !bluetooth_on();
}

/* Lit when any matching LED is. sysfs sends no change events, so poll it. */
static int led_lit(struct source *s)
{
	int64_t now = now_ms();
	char text[64];

	if (now >= s->check_at) { /* keyboards come and go */
		char pattern[PATH_MAX];

		if (s->have_leds)
			globfree(&s->leds);
		snprintf(pattern, sizeof(pattern), ROOT "/sys/class/leds/%s/brightness", s->arg);
		s->have_leds = !glob(pattern, 0, NULL, &s->leds);
		s->check_at = now + 2000;
	}
	for (size_t i = 0; s->have_leds && i < s->leds.gl_pathc; i++) {
		char *v = read_text(s->leds.gl_pathv[i], text, sizeof(text));

		if (*v && strcmp(v, "0"))
			return 1;
	}
	return 0;
}

static int file_lit(struct source *s)
{
	char text[64], *v = read_text(s->arg, text, sizeof(text));

	return *v && strcmp(v, "0") && strcasecmp(v, "off");
}

static int fixed_lit(struct source *s)
{
	return s->fixed;
}

/* Ask the firmware (WMI DSTS) whether the Windows key is locked. */
static int winlock_query(void)
{
	int fd = open(WMI_DEBUGFS "dev_id", O_WRONLY | O_CLOEXEC | O_TRUNC);
	char text[128], *eq;
	unsigned long value;
	ssize_t n;

	if (fd < 0) {
		fprintf(stderr, WMI_DEBUGFS "dev_id: %s\n", strerror(errno));
		return -1;
	}
	n = write(fd, WINLOCK_DEVICE, strlen(WINLOCK_DEVICE));
	close(fd);
	eq = n < 0 ? NULL : strrchr(read_text(WMI_DEBUGFS "dsts", text, sizeof(text)), '=');
	value = eq ? strtoul(eq + 1, NULL, 0) : 0;
	if (!(value & 0x10000)) {
		fprintf(stderr, "This firmware does not report the Windows key lock\n");
		return -1;
	}
	return !(value & 1); /* 1 = Windows key enabled */
}

static int open_hotkeys(void)
{
	glob_t g;
	int fd = -1;

	if (glob(ROOT "/sys/class/input/event*", 0, NULL, &g))
		return -1;
	for (size_t i = 0; i < g.gl_pathc && fd < 0; i++) {
		char path[PATH_MAX], name[128];

		snprintf(path, sizeof(path), "%s/device/name", g.gl_pathv[i]);
		if (strcmp(read_text(path, name, sizeof(name)), "Asus WMI hotkeys"))
			continue;
		snprintf(path, sizeof(path), ROOT "/dev/input/%s", strrchr(g.gl_pathv[i], '/') + 1);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	}
	globfree(&g);
	return fd;
}

static int winlock_lit(struct source *s)
{
	int64_t now = now_ms();
	char events[1536];

	if (s->fd < 0)
		s->fd = open_hotkeys(); /* may appear late, or again after going away */
	while (s->fd >= 0) {
		ssize_t n = read(s->fd, events, sizeof(events));

		if (n > 0) {
			s->check_at = now + 300; /* the state may lag behind the key press */
			continue;
		}
		if (!n || (errno != EAGAIN && errno != EINTR)) {
			close(s->fd); /* device gone; the regular check still works */
			s->fd = -1;
		}
		break;
	}
	/* Also check regularly: the first key press after boot can arrive without an
	 * event, which the driver then only delivers along with the next one. */
	s->timeout = now < s->check_at ? 300 : 500;
	return winlock_query();
}

static void source_init(struct source *s, const char *show)
{
	*s = (struct source){ .fd = -1, .timeout = -1 };
	if (!strcmp(show, "airplane")) {
		s->lit = airplane_lit;
		s->fd = open(ROOT "/dev/rfkill", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (s->fd < 0)
			die(EXIT_BAD_SETTING, "SHOW=airplane is not available: /dev/rfkill: %s",
			    strerror(errno));
	} else if (!strcmp(show, "numlock") || !strcmp(show, "capslock") ||
		   !strcmp(show, "scrolllock")) {
		s->lit = led_lit;
		s->timeout = 100;
		s->arg = show[0] == 'n' ? "*::numlock" :
			 show[0] == 'c' ? "*::capslock" : "*::scrolllock";
	} else if (!strcmp(show, "winlock")) {
		s->lit = winlock_lit;
		/* At boot, the ASUS driver may still be loading. */
		for (int i = 0; i < 30 && access(WMI_DEBUGFS "dev_id", F_OK) &&
				errno == ENOENT; i++)
			sleep_ms(1000);
		if (winlock_query() < 0)
			die(EXIT_BAD_SETTING, "SHOW=winlock is not available");
	} else if (!strcmp(show, "on") || !strcmp(show, "off")) {
		s->lit = fixed_lit;
		s->fixed = !strcmp(show, "on");
	} else if (!strncmp(show, "led:", 4) && show[4] && !strchr(show, '/')) {
		s->lit = led_lit;
		s->timeout = 100;
		s->arg = show + 4;
	} else if (!strncmp(show, "file:/", 6)) {
		s->lit = file_lit;
		s->timeout = 250;
		s->arg = show + 5;
	} else {
		die(EXIT_BAD_SETTING, "Unknown setting SHOW=%s", show);
	}
}

/* ---- Service ------------------------------------------------------------ */

struct config {
	char show[512];
	bool invert, force;
};

static bool is_yes(const char *v)
{
	return !strcasecmp(v, "yes") || !strcasecmp(v, "true") ||
	       !strcasecmp(v, "on") || !strcmp(v, "1");
}

/* KEY=VALUE lines, # comments, optional quotes. A missing file means defaults. */
static void read_config(const char *path, bool required, struct config *c)
{
	FILE *f = fopen(path, "re");
	char line[1024];

	*c = (struct config){ .show = "airplane" };
	if (!f) {
		if (required || errno != ENOENT)
			die(EXIT_BAD_SETTING, "%s: %s", path, strerror(errno));
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		char *key = trim(line), *value = strchr(key, '=');
		size_t n;

		if (*key == '#' || !value)
			continue;
		*value++ = '\0';
		key = trim(key);
		value = trim(value);
		n = strlen(value);
		if (n > 1 && (*value == '"' || *value == '\'') && value[n - 1] == *value) {
			value[n - 1] = '\0';
			value++;
		}
		if (!strcmp(key, "SHOW") && *value) {
			if (strlen(value) >= sizeof(c->show))
				die(EXIT_BAD_SETTING, "%s: SHOW is too long", path);
			strcpy(c->show, value);
		} else if (!strcmp(key, "INVERT")) {
			c->invert = is_yes(value);
		} else if (!strcmp(key, "FORCE")) {
			c->force = is_yes(value);
		}
	}
	fclose(f);
}

static const char *board_name(void)
{
	static char buf[128];
	char *name = read_text(ROOT "/sys/class/dmi/id/board_name", buf, sizeof(buf));

	return *name ? name : "unknown";
}

static bool board_tested(void)
{
	for (size_t i = 0; i < sizeof(tested_boards) / sizeof(tested_boards[0]); i++)
		if (!strcmp(board_name(), tested_boards[i]))
			return true;
	return false;
}

/* A timer that never expires but wakes us when the clock jumps, as on resume. */
static void arm_timer(int fd)
{
	struct itimerspec never = { .it_value.tv_sec = INT32_MAX };

	if (sizeof(time_t) > 4)
		never.it_value.tv_sec = (time_t)((int64_t)1 << 33);
	/* ECANCELED only reports that the clock was set; the timer is armed anyway. */
	if (timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &never, NULL) &&
	    errno != ECANCELED)
		die(1, "timerfd_settime: %s", strerror(errno));
}

static int run(struct source *s, int bus, bool invert, bool dry)
{
	int timer = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
	int64_t resend_at = -1;
	int shown = -1, status = 0, stop;
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigprocmask(SIG_BLOCK, &set, NULL);
	stop = signalfd(-1, &set, SFD_CLOEXEC);
	if (timer < 0 || stop < 0)
		die(1, "timerfd/signalfd: %s", strerror(errno));
	arm_timer(timer);

	for (;;) {
		struct pollfd fds[3];
		int want = s->lit(s), timeout;
		uint64_t ticks;

		if (want < 0) {
			status = 1;
			break;
		}
		want = !!want != invert;
		if (want != shown) {
			if (set_light(bus, want, dry)) {
				status = 1;
				break;
			}
			shown = want;
		}
		timeout = s->timeout;
		if (resend_at >= 0) {
			int64_t left = resend_at - now_ms();

			left = left < 0 ? 0 : left;
			if (timeout < 0 || left < timeout)
				timeout = (int)left;
		}
		fds[0] = (struct pollfd){ .fd = stop, .events = POLLIN };
		fds[1] = (struct pollfd){ .fd = timer, .events = POLLIN };
		fds[2] = (struct pollfd){ .fd = s->fd, .events = POLLIN }; /* -1 is ignored */
		if (poll(fds, 3, timeout) < 0 && errno != EINTR) {
			status = 1;
			break;
		}
		if (fds[0].revents)
			break;
		if (fds[1].revents) {
			if (read(timer, &ticks, sizeof(ticks)) < 0 &&
			    errno != ECANCELED && errno != EAGAIN) {
				status = 1;
				break;
			}
			arm_timer(timer);
			/* The chip may forget its state in sleep: resend now and once it
			 * has settled. */
			shown = -1;
			resend_at = now_ms() + 3000;
		} else if (resend_at >= 0 && now_ms() >= resend_at) {
			shown = -1;
			resend_at = -1;
		}
	}
	if (s->have_leds)
		globfree(&s->leds);
	if (set_light(bus, false, dry))
		status = 1;
	return status;
}

static int command(const char *name)
{
	int bus = find_bus();

	if (bus < 0)
		die(1, "Airplane light controller not found; nothing was sent.");
	printf("Controller found on i2c bus %d, board %s%s\n", bus, board_name(),
	       board_tested() ? "" : " (untested)");
	if (!strcmp(name, "find"))
		return 0;
	if (!bus_ready(bus))
		die(1, "/dev/i2c-%d is missing; is the i2c-dev module available?", bus);
	if (strcmp(name, "test"))
		return set_light(bus, !strcmp(name, "on"), false) ? 1 : 0;
	for (int i = 0; i < 3; i++) {
		if (set_light(bus, true, false))
			return 1;
		sleep_ms(2000);
		if (set_light(bus, false, false))
			return 1;
		sleep_ms(1000);
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *config_path = NULL, *cmd = NULL;
	struct config config;
	struct source source;
	bool dry = false;
	int bus = -1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (!strcmp(a, "-n") || !strcmp(a, "--dry-run")) {
			dry = true;
		} else if (!strcmp(a, "-c") && i + 1 < argc) {
			config_path = argv[++i];
		} else if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
			puts("airplane-led " VERSION);
			return 0;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage(stdout);
			return 0;
		} else if (!cmd && (!strcmp(a, "find") || !strcmp(a, "test") ||
				    !strcmp(a, "on") || !strcmp(a, "off"))) {
			cmd = a;
		} else {
			usage(stderr);
			return EXIT_BAD_SETTING;
		}
	}
	if (cmd) {
		if (dry || config_path) {
			usage(stderr);
			return EXIT_BAD_SETTING;
		}
		return command(cmd);
	}

	read_config(config_path ? config_path : ROOT CONFIG, config_path != NULL, &config);
	if (!board_tested() && !config.force) {
		/* Exit cleanly so service managers do not retry. */
		printf("Untested laptop (%s); nothing was sent. "
		       "Set FORCE=yes in " CONFIG " to try anyway.\n", board_name());
		return 0;
	}
	source_init(&source, config.show);
	for (int i = 0; i < 30 && (bus = find_bus()) < 0; i++)
		sleep_ms(1000); /* may still be starting up */
	if (bus < 0)
		die(1, "Airplane light controller not found; nothing was sent.");
	if (!dry && !bus_ready(bus))
		die(1, "/dev/i2c-%d is missing; is the i2c-dev module available?", bus);
	printf("Controller on i2c bus %d, showing %s\n", bus, config.show);
	return run(&source, bus, config.invert, dry);
}
