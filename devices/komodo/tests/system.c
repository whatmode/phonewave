// Stands in for systemd in the startup test: it runs as the installed system's
// first program, checks what the early userspace left and powers off.
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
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
	result("units from it are in place", !access("/run/systemd/system/komodo-test.service", R_OK));
	fd = open("/sys/module/firmware_class/parameters/path", O_RDONLY);
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	result("firmware is looked up there", strstr(text, name.release) != NULL);
	fd = open("/proc/sys/kernel/modprobe", O_RDONLY);
	memset(text, 0, sizeof(text));
	if (read(fd, text, sizeof(text) - 1) < 0)
		text[0] = 0;
	result("the kernel finds modprobe", !strcmp(text, "/sbin/modprobe\n"));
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
