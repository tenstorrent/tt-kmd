// tlbcount: count the TLB windows of a given size user space can allocate.
// Build: cc -O2 -o tlbcount tlbcount.c -I..
// Usage: tlbcount /dev/tenstorrent/N [size_bytes]   (default 2 MiB)
// Allocates until the driver refuses, prints the count and the highest id,
// then exits (closing the fd frees them).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "ioctl.h"

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s /dev/tenstorrent/N [size]\n", argv[0]);
		return 2;
	}
	unsigned long long size = argc > 2 ? strtoull(argv[2], NULL, 0) : 2ULL << 20;
	int fd = open(argv[1], O_RDWR);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}

	int n = 0, max_id = -1, min_id = -1;
	for (;;) {
		struct tenstorrent_allocate_tlb t;
		memset(&t, 0, sizeof(t));
		t.in.size = size;
		if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &t) != 0) {
			printf("%s size %llu: allocated %d (ids %d..%d), stopped with %s\n",
			       argv[1], size, n, min_id, max_id, strerror(errno));
			break;
		}
		if (min_id < 0 || (int)t.out.id < min_id)
			min_id = t.out.id;
		if ((int)t.out.id > max_id)
			max_id = t.out.id;
		n++;
	}
	close(fd);
	return 0;
}
