/*
 * Starts the Pixel 9 Pro XL's modem.
 *
 * The modem is a computer of its own. It has no program in it: each time it is
 * turned on, the phone sends it one. On Android a closed program called cbd
 * does that, through Google's published driver (cpif). This does the same:
 *
 *   1. tells the driver which board this is, and the phone's own IMEIs, which
 *      the bootloader hands to the kernel,
 *   2. turns the modem on,
 *   3. sends its loader in two pieces, over PCIe,
 *   4. sends the rest of the program, section by section, with this phone's
 *      calibration and the radio settings for this board,
 *   5. waits until the modem says that it runs.
 *
 * Everything is read from the phone's own partitions, and nothing is written.
 *
 *   komodo-modem IMAGES EFS USERDATA PERSIST
 *   komodo-modem --board IMAGES BOARD     which radio settings a board gets
 *
 * What goes over the wire is not documented. It is what cbd sends, and what
 * Denial's driver for the Pixel 6 sends.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PORT "/dev/umts_boot0"
#define CHOSEN "/proc/device-tree/chosen/"

/* Google's modem_prj.h; it is no public header. */
struct cp_image {
	uint64_t binary;
	uint32_t size, m_offset, b_offset, mode, len;
} __attribute__((packed));
struct handover {
	uint32_t version, platform, hwinfo, major, minor, modem_sku, modem_hw;
	uint32_t info[3];
	uint32_t rf_sub, rfid, product, stage, variant, build;
	char imei[2][16];
	char signature[65];
} __attribute__((packed));
_Static_assert(sizeof(struct cp_image) == 28 && sizeof(struct handover) == 161, "layout");
#define POWER_ON _IO('o', 0x19)
#define POWER_OFF _IO('o', 0x20)
#define START_LOADER _IOW('o', 0x22, int)
#define COMPLETE _IO('o', 0x23)
#define LOAD_IMAGE _IOW('o', 0x40, struct cp_image)
#define HANDOVER _IO('o', 0x57)
enum { FIRST_PIECE = 32, SECOND_PIECE = 33 };

/* The first piece of the loader; the second is the rest. */
#define FIRST_SIZE 0xb400
#define CHUNK 0xc000
#define SECTIONS 16

struct section {
	char name[12];
	uint32_t offset, address, size, crc, id;
};
_Static_assert(sizeof(struct section) == 32, "layout");

struct data {
	const uint8_t *bytes;
	size_t size;
};

/* As the bootloader writes it, in this order. */
struct board {
	unsigned int platform, product, stage, major, minor, variant;
	unsigned int modem_sku, modem_hw, rf_sub, hwinfo;
};

struct radio {
	char file[256];
	unsigned int rfid, hwinfo;
};

static int port = -1;

static int __attribute__((format(printf, 1, 2))) fail(const char *format, ...)
{
	va_list list;

	va_start(list, format);
	vfprintf(stderr, format, list);
	va_end(list);
	fputc('\n', stderr);
	return -1;
}

static int open_file(const char *path, struct data *file)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat info;
	void *map;

	if (fd < 0 || fstat(fd, &info))
		return fail("%s: %m", path);
	map = info.st_size ? mmap(NULL, info.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
	close(fd);
	if (map == MAP_FAILED)
		return fail("%s: %s", path, info.st_size ? strerror(errno) : "is empty");
	*file = (struct data){ map, info.st_size };
	return 0;
}

/* A small file or device tree property. Returns its length, 0 if there is none. */
static size_t read_small(const char *path, char *text, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n = fd < 0 ? 0 : read(fd, text, size - 1);

	if (fd >= 0)
		close(fd);
	n = n < 0 ? 0 : n;
	text[n] = 0;
	return n;
}

/* --- which board this is --- */

static int parse_board(const char *text, struct board *b)
{
	unsigned long long ignored;
	int end = 0;

	/* 32 digits, so there has to be nothing more and nothing less. */
	if (sscanf(text, "0x%4x%2x%2x%4x%2x%2x%2x%2x%4x%8x%n", &b->platform, &b->product, &b->stage,
		   &b->major, &b->minor, &b->variant, &b->modem_sku, &b->modem_hw, &b->rf_sub,
		   &b->hwinfo, &end) != 10 || end != 34 || sscanf(text + end, "%1llx", &ignored) == 1)
		return fail("the bootloader's board number is not as expected");
	return 0;
}

static int find_board(struct board *b)
{
	static char text[65536];
	int fd = open("/proc/bootconfig", O_RDONLY | O_CLOEXEC);
	size_t have = 0;
	ssize_t n = 0;
	char *at;

	while (fd >= 0 && have < sizeof(text) - 1 &&
	       (n = read(fd, text + have, sizeof(text) - 1 - have)) > 0)
		have += n;
	if (fd >= 0)
		close(fd);
	at = strstr(text, "androidboot.cdt_hwid");
	at = at ? strstr(at, "0x") : NULL;
	if (!at)
		return fail("the bootloader did not say which board this is");
	return parse_board(at, b);
}

/*
 * The modem partition's table of boards. It is JSON with one fixed shape:
 * {configurations: [{platform, product, config_table: [{...}]}]}
 */
static int find_radio(const char *images, const struct board *b, struct radio *radio)
{
	enum { STAGE, MAJOR, MINOR, SKU, SUB, HW, RFID, HWINFO, PLATFORM, PRODUCT, KEYS };
	static const char *const keys[KEYS] = { "stage", "major", "minor", "rf_sku", "rf_sub",
		"modem_hw", "rfid", "hwinfo", "platform", "product" };
	long want[] = { b->stage, b->major, b->minor, b->modem_sku, b->rf_sub, b->modem_hw };
	long value[KEYS] = { 0 };
	char path[512], key[32] = "", name[256] = "";
	struct data table;
	int depth = 0;

	snprintf(path, sizeof(path), "%s/hardware_config.json", images);
	if (open_file(path, &table))
		return -1;
	for (const char *p = (const char *)table.bytes, *end = p + table.size; p < end; p++) {
		if (*p == '{' || *p == '[') {
			depth++;
			if (*p == '{' && depth == 5) {
				for (int i = 0; i < PLATFORM; i++)
					value[i] = -1;
				name[0] = 0;
			}
		} else if (*p == '}' && depth-- == 5) {
			if (value[PLATFORM] != (long)b->platform || value[PRODUCT] != (long)b->product ||
			    memcmp(value, want, sizeof(want)) || !name[0])
				continue;
			/* The path is Android's; only the name matters here. */
			snprintf(radio->file, sizeof(radio->file), "%s",
				 strrchr(name, '/') ? strrchr(name, '/') + 1 : name);
			radio->rfid = value[RFID];
			radio->hwinfo = value[HWINFO];
			munmap((void *)table.bytes, table.size);
			return 0;
		} else if (*p == ']') {
			depth--;
		} else if (*p == '"') {
			const char *close = memchr(p + 1, '"', end - p - 1);
			const char *next = close ? close + 1 : end;
			int length = close ? close - p - 1 : 0;

			while (next < end && isspace((unsigned char)*next))
				next++;
			if (next < end && *next == ':')
				snprintf(key, sizeof(key), "%.*s", length, p + 1);
			else if (!strcmp(key, "config_file"))
				snprintf(name, sizeof(name), "%.*s", length, p + 1);
			p = close ? close : end;
		} else if (isdigit((unsigned char)*p)) {
			char number[16] = "";

			for (int i = 0; i < 15 && p + i < end && isdigit((unsigned char)p[i]); i++)
				number[i] = p[i];
			for (int i = 0; i < KEYS; i++)
				if (!strcmp(key, keys[i]))
					value[i] = strtol(number, NULL, 10);
			p += strlen(number) - 1;
		}
	}
	munmap((void *)table.bytes, table.size);
	return fail("the modem has no radio settings for this board: platform %u product %u stage %u "
		    "version %u.%u sku %u rf %u modem %u", b->platform, b->product, b->stage,
		    b->major, b->minor, b->modem_sku, b->rf_sub, b->modem_hw);
}

static int unpack(const char *path, struct data *out, size_t size)
{
	char *const argv[] = { "gzip", "-dc", NULL };
	posix_spawn_file_actions_t files;
	uint8_t *bytes = malloc(size + 1);
	int in = open(path, O_RDONLY | O_CLOEXEC), pipes[2], status, bad;
	size_t have = 0;
	ssize_t n;
	pid_t child;

	if (in < 0 || !bytes || pipe2(pipes, O_CLOEXEC))
		return fail("%s: %m", path);
	posix_spawn_file_actions_init(&files);
	posix_spawn_file_actions_adddup2(&files, in, 0);
	posix_spawn_file_actions_adddup2(&files, pipes[1], 1);
	bad = posix_spawnp(&child, argv[0], &files, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&files);
	close(in);
	close(pipes[1]);
	if (bad)
		return fail("gzip: %s", strerror(bad));
	while ((n = read(pipes[0], bytes + have, size + 1 - have)) > 0)
		have += n;
	close(pipes[0]);
	if (waitpid(child, &status, 0) != child || status || have != size)
		return fail("%s: %zu bytes and not %zu, or damaged", path, have, size);
	*out = (struct data){ bytes, size };
	return 0;
}

/* --- what the modem has to know about the phone --- */

static int fill_handover(const struct board *b, const struct radio *radio, const char *persist,
			 struct handover *h)
{
	char path[512], text[128];

	*h = (struct handover){
		.version = 1, .platform = b->platform, .hwinfo = radio->hwinfo,
		.major = b->major, .minor = b->minor, .modem_sku = b->modem_sku,
		.modem_hw = b->modem_hw, .rf_sub = b->rf_sub, .rfid = radio->rfid,
		.product = b->product, .stage = b->stage, .variant = b->variant,
	};
	for (int i = 0; i < 2; i++) {
		snprintf(path, sizeof(path), CHOSEN "config/imei%d", i + 1);
		if (read_small(path, text, sizeof(text)) >= 15)
			memcpy(h->imei[i], text, 15);
	}
	if (read_small(CHOSEN "config/modem_flag", text, sizeof(text)))
		h->info[2] = strtoul(text, NULL, 16);
	/* Without these the modem stops soon after it has started. */
	if (!h->imei[0][0])
		return fail("the bootloader did not hand over the IMEI");
	snprintf(path, sizeof(path), "%s/modem/cpsha", persist);
	if (read_small(path, h->signature, sizeof(h->signature)) != 64)
		return fail("%s: not there, or not 64 bytes", path);
	return 0;
}

/* --- the loader --- */

static int send_piece(const uint8_t *bytes, uint32_t size, int which)
{
	struct cp_image image = { (uintptr_t)bytes, size, 0, 0, 0, size };

	if (ioctl(port, LOAD_IMAGE, &image))
		return fail("the driver did not take piece %d of the loader: %m", which - FIRST_PIECE + 1);
	if (ioctl(port, START_LOADER, &which))
		return fail("the modem did not start piece %d of the loader: %m", which - FIRST_PIECE + 1);
	return 0;
}

/* Sends a request and checks the answer, one word. */
static int ask(const void *request, size_t size, uint32_t expected, int seconds)
{
	struct pollfd wait = { .fd = port, .events = POLLIN };
	uint32_t answer = 0;
	ssize_t n;

	n = write(port, request, size);
	if (n != (ssize_t)size)
		return fail("sending to the modem: %s", n < 0 ? strerror(errno) : "cut short");
	n = poll(&wait, 1, seconds * 1000);
	if (n <= 0 || !(wait.revents & POLLIN))
		return fail("the modem %s", n > 0 ? "stopped" : "does not answer");
	n = read(port, &answer, sizeof(answer));
	if (n != sizeof(answer) || answer != expected)
		return fail("the modem answered %#x and not %#x", answer, expected);
	return 0;
}

static int ask_word(uint32_t request, uint32_t expected, int seconds)
{
	return ask(&request, sizeof(request), expected, seconds);
}

static int send_section(const char *name, uint32_t stage, struct data d, const uint32_t *crc)
{
	static struct {
		uint16_t command, length;
		uint32_t total, offset;
		uint8_t bytes[CHUNK];
	} frame;
	uint32_t s = stage << 4;

	/* The loader may need a moment before its first answer. */
	if (ask_word(0xa100 | s, 0xc100 | s, stage == 1 ? 10 : 3))
		return fail("%s: no start", name);
	for (size_t at = 0; at < d.size; at += CHUNK) {
		uint32_t n = d.size - at < CHUNK ? d.size - at : CHUNK;

		frame.command = 0xa10b | s;
		frame.length = n + 8;
		frame.total = d.size;
		frame.offset = at;
		memcpy(frame.bytes, d.bytes + at, n);
		if (ask(&frame, 12 + n, 0xc10b | s, 3))
			return fail("%s: stopped at %zu of %zu bytes", name, at, d.size);
	}
	if (crc) {
		uint32_t request[2] = { 0xa301 | s, *crc };

		if (ask(request, sizeof(request), 0xc300 | s, 3))
			return fail("%s: checksum refused", name);
	}
	if (ask_word(0xa10d | s, 0xc10d | s, 3))
		return fail("%s: no end", name);
	return 0;
}

/* --- all of it --- */

struct plan {
	const struct section *table;
	struct data loader;
	struct data parts[SECTIONS];	/* by place in the table, which is the stage */
	unsigned int count;
};

static int make_plan(const char *images, const char *efs, const char *userdata,
		     const struct radio *radio, struct plan *plan)
{
	const struct { const char *section, *folder, *file; } own[] = {
		{ "NV_NORM", efs, "nv_normal.bin" },
		{ "NV_PROT", efs, "nv_protected.bin" },
		{ "REPLAY", userdata, "replay_region.bin" },
	};
	const struct section *t;
	struct data program;
	char path[600];

	snprintf(path, sizeof(path), "%s/modem.bin", images);
	if (open_file(path, &program))
		return -1;
	t = plan->table = (const void *)program.bytes;
	if (program.size < SECTIONS * sizeof(*t) || strncmp(t->name, "TOC", 12) ||
	    t->id < 3 || t->id >= SECTIONS || t->size > program.size)
		return fail("%s: no table that I know", path);
	/*
	 * The table counts its sections, but for one: with REPLAY's number the
	 * same as the one before, there is one more.
	 */
	plan->count = t->id;
	for (unsigned int i = 1; i <= t->id; i++)
		if (!strncmp(t[i].name, "REPLAY", 12) && t[i].id == t[i - 1].id)
			plan->count = t->id + 1;
	for (unsigned int i = 1; i < plan->count; i++) {
		struct data *part = &plan->parts[i];
		char name[13] = "";

		memcpy(name, t[i].name, 12);
		if (t[i].offset) {
			if (t[i].offset > program.size || t[i].size > program.size - t[i].offset || !t[i].size)
				return fail("%s: %s is not inside", path, name);
			*part = (struct data){ program.bytes + t[i].offset, t[i].size };
			continue;
		}
		if (!strcmp(name, "RF_CFG")) {
			snprintf(path, sizeof(path), "%s/%s.gz", images, radio->file);
			if (unpack(path, part, t[i].size))
				return -1;
			continue;
		}
		for (size_t j = 0; j < sizeof(own) / sizeof(*own); j++) {
			if (strcmp(name, own[j].section))
				continue;
			snprintf(path, sizeof(path), "%s/%s", own[j].folder, own[j].file);
			/* What happened before a crash. Android starts with zeros. */
			if (!strcmp(name, "REPLAY") && access(path, F_OK)) {
				*part = (struct data){ calloc(1, t[i].size), t[i].size };
				if (!part->bytes)
					return fail("no memory");
			} else if (open_file(path, part)) {
				return -1;
			}
			if (part->size != t[i].size)
				return fail("%s: %zu bytes and not %u", path, part->size, t[i].size);
		}
		if (!part->bytes)
			return fail("%s: I do not know where %s comes from", path, name);
	}
	if (strncmp(t[1].name, "BOOT", 12) || plan->parts[1].size <= FIRST_SIZE)
		return fail("%s: no loader that I know", path);
	plan->loader = plan->parts[1];
	return 0;
}

static int start(const struct plan *plan, struct handover *handover)
{
	const struct section *t = plan->table;
	struct data table = { (const uint8_t *)t, t->size };

	if (ioctl(port, HANDOVER, handover))
		return fail("handing over the board: %m");
	if (ioctl(port, POWER_ON))
		return fail("turning the modem on: %m");
	if (send_piece(plan->loader.bytes, FIRST_SIZE, FIRST_PIECE) ||
	    send_piece(plan->loader.bytes + FIRST_SIZE, plan->loader.size - FIRST_SIZE, SECOND_PIECE))
		return -1;
	/* The table goes where the loader was. */
	if (send_section("TOC", 1, table, NULL))
		return -1;
	for (unsigned int i = 2; i < plan->count; i++) {
		char name[13] = "";

		memcpy(name, t[i].name, 12);
		if (send_section(name, i, plan->parts[i], strcmp(name, "MAIN") ? NULL : &t[i].crc))
			return -1;
		printf("%s: %zu bytes\n", name, plan->parts[i].size);
		fflush(stdout);
	}
	if (ask_word(0xa400, 0xc400, 3))
		return fail("the modem did not accept the program");
	if (ioctl(port, COMPLETE))
		return fail("the modem has its program but did not come online: %m");
	return 0;
}

int main(int argc, char **argv)
{
	struct handover handover;
	struct plan plan = { 0 };
	struct radio radio;
	struct board board;
	int bad;

	if (argc == 4 && !strcmp(argv[1], "--board")) {
		if (parse_board(argv[3], &board) || find_radio(argv[2], &board, &radio))
			return 1;
		printf("%s %u %u\n", radio.file, radio.rfid, radio.hwinfo);
		return 0;
	}
	if (argc != 5) {
		fail("usage: komodo-modem IMAGES EFS USERDATA PERSIST");
		return 2;
	}
	/* Everything has to be there before the modem is touched. */
	if (find_board(&board) || find_radio(argv[1], &board, &radio) ||
	    make_plan(argv[1], argv[2], argv[3], &radio, &plan) ||
	    fill_handover(&board, &radio, argv[4], &handover))
		return 1;
	port = open(PORT, O_RDWR | O_CLOEXEC);
	if (port < 0) {
		fail(PORT ": %m");
		return 1;
	}
	bad = start(&plan, &handover);
	explicit_bzero(&handover, sizeof(handover));
	if (bad)
		ioctl(port, POWER_OFF);
	else
		puts("the modem is online");
	return bad ? 1 : 0;
}
