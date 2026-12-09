#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>

#ifndef HFSIOC_RESIZE_VOLUME
#define HFSIOC_RESIZE_VOLUME _IOW('h', 2, uint64_t)
#endif

extern int fsctl(const char *, unsigned long, void *, unsigned int);

int
main(int argc, char **argv)
{
	/* Leave ~12 MiB at the end of 32,212,254,720-byte sda33 untouched for sweetlog. */
	uint64_t newsize = 32199999488ULL;
	if (argc > 1) {
		newsize = strtoull(argv[1], NULL, 0);
	}
	newsize &= ~4095ULL;
	printf("d2s-growhfs: resizing / to %llu bytes (%.2f GiB)...\n",
	    (unsigned long long)newsize, (double)newsize / (1024.0 * 1024.0 * 1024.0));
	int rc = fsctl("/", HFSIOC_RESIZE_VOLUME, &newsize, 0);
	if (rc != 0) {
		int err = errno;
		fprintf(stderr, "d2s-growhfs: fsctl failed rc=%d errno=%d (%s)\n",
		    rc, err, strerror(err));
		return 1;
	}
	printf("d2s-growhfs: success!\n");
	return 0;
}
