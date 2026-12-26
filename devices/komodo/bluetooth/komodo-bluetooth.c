/*
 * Starts the Pixel 9 Pro XL's Bluetooth chip and hands it to Linux.
 *
 * On Android a closed program does this. The chip is a Broadcom on a serial
 * port; Google's nitrous driver switches its power, as an rfkill switch. After
 * power on the chip only knows its built-in loader, so each time this:
 *
 *   1. turns the power off and on,
 *   2. raises the serial speed and sends the firmware, record by record,
 *   3. gives the chip the phone's own Bluetooth address and lets it sleep,
 *   4. passes everything on between the chip and the kernel's hci0.
 *
 * It stays in the middle because of the sleep: the chip only listens while its
 * "wake" wire is up, and Linux does not know that wire. So before anything goes
 * to the chip this raises it, and drops it after a quiet moment. The chip wakes
 * the phone by itself, over a wire that the nitrous driver watches.
 *
 * It then watches the switch: when airplane mode turns the power off it lets
 * hci0 go, and starts over when the power comes back. The commands are those
 * of Google's configuration for this phone. The firmware lives in the chip's
 * memory only; nothing permanent is written.
 *
 *   komodo-bluetooth PORT FIRMWARE [ADDRESS_FILE]
 */
#define _GNU_SOURCE
#include <asm/termbits.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/rfkill.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SWITCH "nitrous_bluetooth"
#define FAST 4000000
#define SLOW 115200
#define QUIET_MS 200
#define PROC "/proc/bluetooth/sleep/"
/* linux/tty.h and the kernel's hci_uart.h; neither is a public header. */
#define N_HCI 15
#define HCIUARTSETPROTO _IOW('U', 200, int)
#define HCI_UART_H4 0

enum { RESET = 0x0c03, SET_ADDRESS = 0xfc01, SET_SPEED = 0xfc18,
       SET_SLEEP = 0xfc27, START_DOWNLOAD = 0xfc2e, LAUNCH = 0xfc4e };

static int port = -1;		/* the chip */
static int near = -1, far = -1;	/* a pseudo terminal: ours, and the kernel's end */
static int wake = -1;		/* the chip's wake wire, or -1 if it never sleeps */
static volatile sig_atomic_t ending;

static void end(int signal)
{
	ending = signal;
}

static int fail(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, errno ? strerror(errno) : "no answer");
	return -1;
}

static void wait_ms(int ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000L };

	while (nanosleep(&t, &t) && errno == EINTR)
		;
}

static int set_port(unsigned int speed)
{
	struct termios2 t;

	if (ioctl(port, TCGETS2, &t))
		return fail("serial port");
	t.c_iflag = t.c_oflag = t.c_lflag = 0;
	t.c_cflag = CS8 | CREAD | CLOCAL | CRTSCTS | BOTHER;
	t.c_ispeed = t.c_ospeed = speed;
	memset(t.c_cc, 0, sizeof(t.c_cc));
	t.c_cc[VMIN] = 1;
	/* Everything sent goes out at the old speed first. */
	return ioctl(port, TCSETSW2, &t) ? fail("serial port speed") : 0;
}

static int read_all(uint8_t *data, int size, int ms)
{
	struct pollfd p = { .fd = port, .events = POLLIN };

	while (size) {
		int n = poll(&p, 1, ms);

		if (n <= 0 || (n = read(port, data, size)) <= 0) {
			if (!n)
				errno = 0;
			return -1;
		}
		data += n, size -= n;
	}
	return 0;
}

/* Sends one command and waits until the chip says that it is done. */
static int command(uint16_t code, const void *data, uint8_t size, int ms)
{
	uint8_t out[4 + 255] = { 1, code, code >> 8, size }, in[3 + 255];
	char name[32];
	int sent = 0;

	snprintf(name, sizeof(name), "command %04x", code);
	memcpy(out + 4, data, size);
	while (sent < 4 + size) {
		int n = write(port, out + sent, 4 + size - sent);

		if (n < 0)
			return fail(name);
		sent += n;
	}
	/* An event: 4, its kind, its size. Kind 14 is "command complete". */
	for (;;) {
		if (read_all(in, 3, ms) || read_all(in + 3, in[2], ms))
			return fail(name);
		if (in[0] != 4) {
			errno = EPROTO;
			return fail(name);
		}
		if (in[1] == 14 && in[2] >= 4 && (in[4] | in[5] << 8) == code)
			break;
	}
	if (in[6]) {
		fprintf(stderr, "%s: the chip refused it (%02x)\n", name, in[6]);
		return -1;
	}
	return 0;
}

static int speed_up(void)
{
	const uint8_t speed[6] = { 0, 0, FAST & 255, FAST >> 8 & 255, FAST >> 16 & 255, FAST >> 24 };

	return command(SET_SPEED, speed, sizeof(speed), 1000) || set_port(FAST) ? -1 : 0;
}

/* "AA:BB:CC:DD:EE:FF" or without colons, as the bootloader passes it. */
static int read_address(const char *file, uint8_t address[6])
{
	char text[32] = "", *p = text;
	int fd = open(file, O_RDONLY | O_CLOEXEC), all = 0;

	if (fd < 0 || read(fd, text, sizeof(text) - 1) < 12) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	close(fd);
	for (int i = 5; i >= 0; i--, p += 2) {	/* the chip wants it backwards */
		if (*p == ':')
			p++;
		if (sscanf(p, "%2hhx", &address[i]) != 1)
			return -1;
		all |= address[i];
	}
	return all ? 0 : -1;
}

static int load(const uint8_t *firmware, long size)
{
	int records = 0;

	if (command(START_DOWNLOAD, NULL, 0, 1000))
		return -1;
	wait_ms(50);
	for (long at = 0; at < size; records++) {
		const uint8_t *r = firmware + at;

		if (command(r[0] | r[1] << 8, r + 3, r[2], 2000))
			return -1;
		at += 3 + r[2];
	}
	/* The new firmware starts, at the first speed again. */
	wait_ms(250);
	return records;
}

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	int bad = fd < 0 || write(fd, text, 1) != 1;

	if (bad)
		fail(path);
	if (fd >= 0)
		close(fd);
	return bad ? -1 : 0;
}

/* Gives the kernel one end of a pseudo terminal, where hci0 appears. */
static int join(void)
{
	int unlock = 0, number, discipline = N_HCI;
	struct termios2 t;
	char path[32];

	near = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (near < 0 || ioctl(near, TIOCSPTLCK, &unlock) || ioctl(near, TIOCGPTN, &number))
		return -1;
	snprintf(path, sizeof(path), "/dev/pts/%d", number);
	far = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (far < 0 || ioctl(far, TCGETS2, &t))
		return -1;
	t.c_iflag = t.c_oflag = t.c_lflag = 0;	/* bytes, not text */
	return ioctl(far, TCSETS2, &t) || ioctl(far, TIOCSETD, &discipline) ||
	       ioctl(far, HCIUARTSETPROTO, HCI_UART_H4) ? -1 : 0;
}

static int copy(int from, int to)
{
	uint8_t data[4096];
	ssize_t n = read(from, data, sizeof(data)), sent = 0, m;

	while (sent < n) {
		m = write(to, data + sent, n - sent);
		if (m < 0)
			return -1;
		sent += m;
	}
	return n > 0 ? 0 : -1;
}

/* Passes bytes on until the power goes off or somebody ends the program. */
static int pass_on(int events, uint32_t number)
{
	struct pollfd p[3] = { { .fd = near, .events = POLLIN }, { .fd = port, .events = POLLIN },
			       { .fd = events, .events = POLLIN } };
	int awake = 0;

	while (!ending) {
		int n = poll(p, 3, awake ? QUIET_MS : 10000);

		if (n < 0)
			continue;	/* a signal */
		if (!n && !awake)
			continue;
		if (!n) {
			/* The last byte has to be out before the wire drops. */
			ioctl(port, TCSBRK, 1);
			if (write(wake, "0", 1) != 1)
				return fail("the chip's wake wire");
			awake = 0;
			continue;
		}
		if (p[2].revents) {
			struct rfkill_event e;
			ssize_t size = read(events, &e, sizeof(e));

			if (size < (ssize_t)RFKILL_EVENT_SIZE_V1)
				return fail("/dev/rfkill");
			if (e.idx == number && (e.op == RFKILL_OP_DEL || e.soft || e.hard))
				return 0;
		}
		if (p[0].revents) {
			if (wake >= 0 && !awake) {
				if (write(wake, "1", 1) != 1)
					return fail("the chip's wake wire");
				awake = 1;
			}
			if (copy(near, port))
				return fail("to the chip");
		}
		if (p[1].revents && copy(port, near))
			return fail("from the chip");
	}
	return 0;
}

static int start(const char *path, const uint8_t *firmware, long size, const char *address_file)
{
	uint8_t address[6];
	/* Google's values: sleep by the wire, which is up to wake, in both ways. */
	const uint8_t sleep_mode[12] = { 1, 1, 1, 1, 1, 1, 1 };
	int records;

	port = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (port < 0)
		return fail(path);
	if (set_port(SLOW))
		return -1;
	ioctl(port, TCFLSH, TCIOFLUSH);
	if (command(RESET, NULL, 0, 1000) || speed_up())
		return -1;
	records = load(firmware, size);
	if (records < 0 || set_port(SLOW))
		return -1;
	ioctl(port, TCFLSH, TCIOFLUSH);
	if (command(RESET, NULL, 0, 1000) || speed_up())
		return -1;
	if (!address_file || read_address(address_file, address))
		fprintf(stderr, "the phone's Bluetooth address is not known; the chip keeps its own\n");
	else if (command(SET_ADDRESS, address, 6, 1000))
		return -1;
	if (command(SET_SLEEP, sleep_mode, sizeof(sleep_mode), 1000) || put(PROC "lpm", "1") ||
	    (wake = open(PROC "btwrite", O_WRONLY | O_CLOEXEC)) < 0) {
		fprintf(stderr, "the chip will not sleep\n");
		put(PROC "lpm", "0");
	}
	if (join())
		return fail("handing over to the kernel");
	printf("firmware loaded, %d records; Bluetooth is ready\n", records);
	return 0;
}

static void stop(void)
{
	int plain = 0;

	if (far >= 0) {
		ioctl(far, TIOCSETD, &plain);	/* hci0 goes away */
		close(far);
	}
	if (near >= 0)
		close(near);
	if (wake >= 0)
		close(wake);
	if (port >= 0)
		close(port);
	port = near = far = wake = -1;
}

/* The number of the chip's power switch among the phone's. */
static int find_switch(void)
{
	char path[64], name[64];

	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/sys/class/rfkill/rfkill%d/name", i);
		FILE *f = fopen(path, "r");

		if (!f)
			continue;
		if (!fgets(name, sizeof(name), f))
			name[0] = 0;
		fclose(f);
		if (!strncmp(name, SWITCH, strlen(SWITCH)))
			return i;
	}
	return -1;
}

static int is_on(int number)
{
	char path[64], c = '0';

	snprintf(path, sizeof(path), "/sys/class/rfkill/rfkill%d/soft", number);
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		if (read(fd, &c, 1) != 1)
			c = '0';
		close(fd);
	}
	return c == '0';
}

static int set_power(int number, int on)
{
	char path[64];

	snprintf(path, sizeof(path), "/sys/class/rfkill/rfkill%d/soft", number);
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	int bad = fd < 0 || write(fd, on ? "0" : "1", 1) != 1;

	if (bad)
		fail(path);
	if (fd >= 0)
		close(fd);
	return bad ? -1 : 0;
}

/* Waits until the switch is on, or off, by the kernel's word. */
static int wait_for(int events, uint32_t number, int on)
{
	struct rfkill_event e;

	while (!ending) {
		struct pollfd p = { .fd = events, .events = POLLIN };

		if (poll(&p, 1, 1000) <= 0)
			continue;
		ssize_t n = read(events, &e, sizeof(e));

		if (n < (ssize_t)RFKILL_EVENT_SIZE_V1)
			return fail("/dev/rfkill");
		if (e.idx != number)
			continue;
		if (e.op == RFKILL_OP_DEL) {
			errno = ENODEV;
			return fail("the power switch");
		}
		if ((!e.soft && !e.hard) == on)
			return 0;
	}
	return 0;
}

static uint8_t *read_firmware(const char *path, long *size)
{
	FILE *f = fopen(path, "rb");
	uint8_t *data = NULL;
	long at = 0, last = 0;

	if (!f || fseek(f, 0, SEEK_END) || (*size = ftell(f)) <= 0) {
		fail(path);
		return NULL;
	}
	rewind(f);
	data = malloc(*size);
	if (!data || fread(data, 1, *size, f) != (size_t)*size) {
		fail(path);
		return NULL;
	}
	fclose(f);
	/* Whole records, and the last one starts the firmware. */
	while (at + 3 <= *size)
		last = at, at += 3 + data[at + 2];
	if (at != *size || (data[last] | data[last + 1] << 8) != LAUNCH) {
		fprintf(stderr, "%s is damaged\n", path);
		return NULL;
	}
	return data;
}

int main(int argc, char **argv)
{
	uint8_t *firmware;
	long size;
	int number = -1, events;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 3) {
		fprintf(stderr, "usage: komodo-bluetooth PORT FIRMWARE [ADDRESS_FILE]\n");
		return 2;
	}
	firmware = read_firmware(argv[2], &size);
	if (!firmware)
		return 1;
	for (int i = 0; i < 300 && number < 0; i++) {
		number = find_switch();
		if (number < 0)
			wait_ms(100);
	}
	if (number < 0) {
		fprintf(stderr, "no power switch %s: is the nitrous driver loaded?\n", SWITCH);
		return 1;
	}

	signal(SIGTERM, end);
	signal(SIGINT, end);

	for (int tries = 0; !ending;) {
		if (set_power(number, 0) || set_power(number, 1))
			return 1;
		wait_ms(100);
		int bad = start(argv[1], firmware, size, argc > 3 ? argv[3] : NULL);

		/* Somebody may have turned the power off in the middle. */
		if (bad && !ending && is_on(number)) {
			stop();
			if (++tries < 3)
				continue;
			set_power(number, 0);
			fprintf(stderr, "Bluetooth did not start, and is off\n");
			return 1;
		}
		tries = 0;
		/* A new view of the switch starts with how it is now. */
		events = open("/dev/rfkill", O_RDONLY | O_CLOEXEC);
		if (events < 0)
			return fail("/dev/rfkill"), 1;
		bad = bad ? wait_for(events, number, 0) : pass_on(events, number);
		stop();
		if (bad) {
			set_power(number, 0);
			return 1;
		}
		if (!ending)
			printf("the power is off\n");
		if (wait_for(events, number, 1))
			return 1;
		close(events);
	}
	stop();
	set_power(number, 0);
	return 0;
}
