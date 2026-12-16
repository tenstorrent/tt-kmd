// nocpeek: read (or write) one 32-bit word at a NOC endpoint through the
// driver's NOC_READ/NOC_WRITE ioctls.
//   nocpeek <dev> <x> <y> <addr> [value]
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include "ioctl.h"
int main(int argc, char **argv)
{
	struct tenstorrent_noc_io io = { .argsz = sizeof(io), .width = 4 };
	int fd, r;
	if (argc < 5) { fprintf(stderr, "usage: nocpeek <dev> <x> <y> <addr> [value]\n"); return 2; }
	fd = open(argv[1], O_RDWR);
	if (fd < 0) { perror("open"); return 2; }
	io.x = strtoul(argv[2], 0, 0); io.y = strtoul(argv[3], 0, 0); io.addr = strtoull(argv[4], 0, 0);
	if (argc > 5) {
		io.value = strtoull(argv[5], 0, 0);
		r = ioctl(fd, TENSTORRENT_IOCTL_NOC_WRITE, &io);
		printf("write (%u,%u) 0x%llx = 0x%llx -> %s\n", io.x, io.y, (unsigned long long)io.addr, (unsigned long long)io.value, r ? strerror(errno) : "ok");
	} else {
		r = ioctl(fd, TENSTORRENT_IOCTL_NOC_READ, &io);
		printf("read (%u,%u) 0x%llx -> %s 0x%llx\n", io.x, io.y, (unsigned long long)io.addr, r ? strerror(errno) : "ok", (unsigned long long)io.value);
	}
	return r ? 1 : 0;
}
