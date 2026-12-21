/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_hw.c - minimal DRM/RKNPU ioctl wrapper.
 */
#define _GNU_SOURCE
#include "rknn_hw.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef __u32
typedef uint32_t __u32;
#endif

#define RKNN_IOC(dir, type, nr, size)                                   \
	(((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) |           \
	 ((uint32_t)(type) << 8) | (uint32_t)(nr))
#define RKNN_IOWR(type, nr, sz) RKNN_IOC(3, type, nr, sizeof(sz))

/* DRM command base: RKNPU uses DRM_COMMAND_BASE + 0..5 on 'd'. */
#define RKNN_IOCTL_ACTION	RKNN_IOWR('d', 0x40, struct rknpu_action)
#define RKNN_IOCTL_SUBMIT	RKNN_IOWR('d', 0x41, struct rknpu_submit)
#define RKNN_IOCTL_MEM_CREATE	RKNN_IOWR('d', 0x42, struct rknpu_mem_create)
#define RKNN_IOCTL_MEM_MAP	RKNN_IOWR('d', 0x43, struct rknpu_mem_map)
#define RKNN_IOCTL_MEM_DESTROY	RKNN_IOWR('d', 0x44, struct rknpu_mem_destroy)
#define RKNN_IOCTL_MEM_SYNC	RKNN_IOWR('d', 0x45, struct rknpu_mem_sync)

struct rknn_drm_version {
	int32_t version_major;
	int32_t version_minor;
	int32_t version_patchlevel;
	uint32_t pad;
	uint64_t name_len;
	char *name;
	uint64_t date_len;
	char *date;
	uint64_t desc_len;
	char *desc;
};

#define RKNN_IOCTL_DRM_VERSION RKNN_IOWR('d', 0x00, struct rknn_drm_version)

_Static_assert(sizeof(struct rknpu_action) == 8, "action");
_Static_assert(sizeof(struct rknpu_mem_create) == 48, "mem_create");
_Static_assert(sizeof(struct rknpu_mem_map) == 16, "mem_map");
_Static_assert(sizeof(struct rknpu_mem_destroy) == 16, "mem_destroy");
_Static_assert(sizeof(struct rknpu_mem_sync) == 32, "mem_sync");
_Static_assert(sizeof(struct rknpu_task) == 40, "task");
_Static_assert(sizeof(struct rknpu_submit) == 104, "submit");
_Static_assert(sizeof(struct rknn_drm_version) == 64, "drm_version");

static int is_rknpu_node(const char *path)
{
	struct rknn_drm_version v;
	char name[64];
	int fd, ret;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return 0;
	memset(&v, 0, sizeof(v));
	memset(name, 0, sizeof(name));
	v.name = name;
	v.name_len = sizeof(name) - 1;
	ret = ioctl(fd, RKNN_IOCTL_DRM_VERSION, &v);
	close(fd);
	if (ret < 0)
		return 0;
	return strstr(name, "rknpu") != NULL;
}

int rknn_hw_open(const char *dev)
{
	DIR *dir;
	struct dirent *de;
	char path[256];

	if (dev && *dev) {
		int fd = open(dev, O_RDWR | O_CLOEXEC);
		return fd;
	}
	dir = opendir("/dev/dri");
	if (!dir)
		return -1;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "renderD", 7) != 0)
			continue;
		snprintf(path, sizeof(path), "/dev/dri/%s", de->d_name);
		if (is_rknpu_node(path)) {
			int fd = open(path, O_RDWR | O_CLOEXEC);
			closedir(dir);
			return fd;
		}
	}
	closedir(dir);
	return -1;
}

void rknn_hw_close(int fd)
{
	if (fd >= 0)
		close(fd);
}

int rknn_hw_action(int fd, uint32_t action, uint32_t arg, uint32_t *out)
{
	struct rknpu_action a;

	memset(&a, 0, sizeof(a));
	a.flags = action;
	a.value = arg;
	if (ioctl(fd, RKNN_IOCTL_ACTION, &a) < 0)
		return -errno;
	if (out)
		*out = a.value;
	return 0;
}

int rknn_hw_buf_alloc(int fd, struct rknn_hw_buf *b, uint32_t flags,
		      uint64_t size)
{
	struct rknpu_mem_create c;
	struct rknpu_mem_map m;
	int ret;

	memset(b, 0, sizeof(*b));
	memset(&c, 0, sizeof(c));
	c.flags = flags;
	c.size = size;
	c.iommu_domain_id = 0;
	c.core_mask = 0;
	ret = ioctl(fd, RKNN_IOCTL_MEM_CREATE, &c);
	if (ret < 0) {
		fprintf(stderr, "rknn_hw: MEM_CREATE size=%llu flags=0x%x: %s\n",
			(unsigned long long)size, flags, strerror(errno));
		return -errno;
	}
	b->handle = c.handle;
	b->flags = flags;
	b->size = c.size;
	b->obj_addr = c.obj_addr;
	b->dma_addr = c.dma_addr;

	memset(&m, 0, sizeof(m));
	m.handle = c.handle;
	ret = ioctl(fd, RKNN_IOCTL_MEM_MAP, &m);
	if (ret < 0) {
		fprintf(stderr, "rknn_hw: MEM_MAP handle=%u: %s\n",
			c.handle, strerror(errno));
		goto err_destroy;
	}
	b->map = mmap(NULL, size ? size : 4096, PROT_READ | PROT_WRITE,
		      MAP_SHARED, fd, (off_t)m.offset);
	if (b->map == MAP_FAILED) {
		fprintf(stderr, "rknn_hw: mmap size=%llu: %s\n",
			(unsigned long long)size, strerror(errno));
		b->map = NULL;
		goto err_destroy;
	}
	return 0;

err_destroy:
	{
		struct rknpu_mem_destroy d;

		memset(&d, 0, sizeof(d));
		d.handle = c.handle;
		d.obj_addr = c.obj_addr;
		ioctl(fd, RKNN_IOCTL_MEM_DESTROY, &d);
	}
	memset(b, 0, sizeof(*b));
	return -EIO;
}

void rknn_hw_buf_free(int fd, struct rknn_hw_buf *b)
{
	struct rknpu_mem_destroy d;
	int ret;

	if (b->map)
		munmap(b->map, b->size ? b->size : 4096);
	memset(&d, 0, sizeof(d));
	d.handle = b->handle;
	d.obj_addr = b->obj_addr;
	ret = ioctl(fd, RKNN_IOCTL_MEM_DESTROY, &d);
	if (ret < 0)
		fprintf(stderr, "rknn_hw: MEM_DESTROY handle=%u: %s\n",
			b->handle, strerror(errno));
	memset(b, 0, sizeof(*b));
}

int rknn_hw_buf_sync(int fd, struct rknn_hw_buf *b, uint32_t flags,
		     uint64_t offset, uint64_t size)
{
	struct rknpu_mem_sync s;

	memset(&s, 0, sizeof(s));
	s.flags = flags;
	s.obj_addr = b->obj_addr;
	s.offset = offset;
	s.size = size;
	if (ioctl(fd, RKNN_IOCTL_MEM_SYNC, &s) < 0) {
		fprintf(stderr, "rknn_hw: MEM_SYNC handle=%u flags=0x%x: %s\n",
			b->handle, flags, strerror(errno));
		return -errno;
	}
	return 0;
}

int rknn_hw_submit(int fd, const struct rknpu_submit *s)
{
	struct rknpu_submit a = *s;

	if (ioctl(fd, RKNN_IOCTL_SUBMIT, &a) < 0)
		return -errno;
	return 0;
}
