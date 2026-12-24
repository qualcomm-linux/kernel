// SPDX-License-Identifier: GPL-2.0-only
/* Query firmware capabilities through the upstream FastRPC UAPI. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <misc/fastrpc.h>

/* Firmware attribute indices from FastRPC's enum remote_dsp_attributes. */
#define UNSIGNED_PD_SUPPORT 1
#define ARCH_VER 6

static int read_capability(int fd, unsigned int attribute, const char *name)
{
	struct fastrpc_ioctl_capability cap = { .attribute_id = attribute };

	if (ioctl(fd, FASTRPC_IOCTL_GET_DSP_INFO, &cap)) {
		if (errno == ENOTTY || errno == EOPNOTSUPP) {
			printf("%s=unknown\n", name);
			return 0;
		}
		fprintf(stderr, "%s query: %s\n", name, strerror(errno));
		return 1;
	}
	printf("%s=0x%x\n", name, cap.capability);
	return 0;
}

int main(int argc, char **argv)
{
	struct stat st;
	int fd, ret;

	if (argc != 2) {
		fprintf(stderr, "Usage: %s /dev/fastrpc-DOMAIN\n", argv[0]);
		return 1;
	}
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (fstat(fd, &st) || !S_ISCHR(st.st_mode)) {
		fprintf(stderr, "%s is not a character device\n", argv[1]);
		close(fd);
		return 1;
	}
	ret = read_capability(fd, ARCH_VER, "arch");
	ret |= read_capability(fd, UNSIGNED_PD_SUPPORT, "unsigned");
	close(fd);
	return ret;
}
