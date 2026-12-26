// Stands in for systemd in the startup test: it runs as the installed system's
// first program, checks what the early userspace left and powers off.
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/utsname.h>
#include <unistd.h>

static int failed;

static void result(const char *what, int ok)
{
	printf("startup-test: %s %s\n", ok ? "PASS" : "FAIL", what);
	failed += !ok;
}

// Tries to change the first byte of every disk and partition, by writing and
// through memory. Returns how many let it, leaving out userdata.
static int writable(int *tried)
{
	DIR *blocks = opendir("/sys/class/block");
	struct dirent *entry;
	int count = 0;

	while (blocks && (entry = readdir(blocks))) {
		char path[300], text[1024] = "";
		int fd, ok;

		if (strncmp(entry->d_name, "sd", 2))
			continue;
		snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", entry->d_name);
		fd = open(path, O_RDONLY);
		if (read(fd, text, sizeof(text) - 1) < 0)
			text[0] = 0;
		close(fd);
		snprintf(path, sizeof(path), "/dev/%s", entry->d_name);
		if (strstr(text, "PARTNAME=userdata\n"))
			continue;
		++*tried;
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		ok = write(fd, "x", 1) == 1;
		char *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (map != MAP_FAILED) {
			*map ^= 1;
			msync(map, 4096, MS_SYNC);
			munmap(map, 4096);
			ok = 1;
		}
		fsync(fd);
		close(fd);
		if (ok)
			printf("startup-test: %s can be written\n", entry->d_name);
		count += ok;
	}
	return count;
}

int main(void)
{
	char path[512], text[512] = "";
	struct utsname name;
	struct statfs fs = { 0 };
	int kmsg = open("/dev/kmsg", O_WRONLY), fd;

	dup2(kmsg, 1);
	setvbuf(stdout, NULL, _IOLBF, 0);
	uname(&name);
	result("the system took over as the first program", getpid() == 1);
	statfs("/usr/lib/modules", &fs);
	result("drivers folder is the EROFS image", fs.f_type == 0xe0f5e1e2);
	snprintf(path, sizeof(path), "/usr/lib/modules/%s/phone.conf", name.release);
	result("it belongs to this kernel", !access(path, R_OK));
	snprintf(path, sizeof(path), "/usr/lib/modules/%s/systemd", name.release);
	if (!access(path, F_OK))
		result("units from it are in place",
		       !access("/run/systemd/system/multi-user.target.wants/komodo-bluetooth.service", R_OK));
	fd = open("/sys/module/firmware_class/parameters/path", O_RDONLY);
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	result("firmware is looked up there", strstr(text, name.release) != NULL);
	fd = open("/proc/sys/kernel/modprobe", O_RDONLY);
	memset(text, 0, sizeof(text));
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	result("the kernel finds modprobe", !strcmp(text, "/sbin/modprobe\n"));
	int tried = 0, open_ones = writable(&tried);
	printf("startup-test: tried to write to %d disks and partitions\n", tried);
	result("only userdata can be written", tried > 1 && !open_ones);
	int ok = !mount("none", "/", NULL, MS_REMOUNT, NULL) &&
		(fd = open("/written", O_CREAT | O_WRONLY, 0600)) >= 0 && write(fd, "x", 1) == 1 && !fsync(fd);
	if (!ok)
		printf("startup-test: userdata: %s\n", strerror(errno));
	result("the system can write to userdata", ok);
	snprintf(path, sizeof(path), "/usr/lib/modules/%s/snd-soc-cs35l41.ko", name.release);
	result("the speaker amplifier driver is not there", access(path, F_OK));
	fd = open("/proc/modules", O_RDONLY);
	int lines = 0, n;
	while ((n = read(fd, text, sizeof(text))) > 0)
		for (int i = 0; i < n; i++)
			lines += text[i] == '\n';
	printf("startup-test: %d drivers are loaded\n", lines);
	printf("startup-test: end, %d failed\n", failed);
	sleep(1);
	reboot(RB_POWER_OFF);
	return 0;
}
