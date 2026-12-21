/*
 * cam_i2c - tiny I2C register access tool for camera bring-up
 *
 * Uses the Linux i2c-dev interface to perform 16-bit register address
 * accesses, which is what the OV8858 (and most OmniVision sensors) use.
 *
 * Usage:
 *   cam_i2c <bus> <7-bit-addr> r <reg16>
 *   cam_i2c <bus> <7-bit-addr> w <reg16> <val8>
 *   cam_i2c <bus> <7-bit-addr> r16 <reg16>
 *   cam_i2c <bus> <7-bit-addr> r4 <reg16>          (four bytes)
 *   cam_i2c <bus> <7-bit-addr> w2 <reg16> <val16>  (one write of two bytes,
 *                                                   what a 16-bit CCI
 *                                                   register write sends)
 */
#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int i2c_xfer(int fd, unsigned int addr, struct i2c_msg *msgs, int n)
{
	struct i2c_rdwr_ioctl_data xfer = {
		.msgs = msgs,
		.nmsgs = n,
	};

	for (int i = 0; i < n; i++)
		msgs[i].addr = addr;

	if (ioctl(fd, I2C_RDWR, &xfer) < 0)
		return -errno;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 5) {
		fprintf(stderr,
			"usage: %s <bus> <addr> r|r16|r4|w|w2|r8|w8 <reg> [val]\n",
			argv[0]);
		return 1;
	}

	int bus = atoi(argv[1]);
	unsigned int addr = strtoul(argv[2], NULL, 0);
	const char *op = argv[3];
	unsigned int reg = strtoul(argv[4], NULL, 0);
	unsigned int val = argc > 5 ? strtoul(argv[5], NULL, 0) : 0;
	char path[32];
	unsigned char wbuf[4], rbuf[4] = {};
	struct i2c_msg msgs[2];
	int fd, ret;
	bool addr8 = !strcmp(op, "r8") || !strcmp(op, "w8");
	bool word = !strcmp(op, "w2");
	int alen = addr8 ? 1 : 2;

	snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
	fd = open(path, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return 1;
	}

	if (addr8) {
		wbuf[0] = reg & 0xff;
		wbuf[1] = val & 0xff;
	} else {
		wbuf[0] = (reg >> 8) & 0xff;
		wbuf[1] = reg & 0xff;
		wbuf[2] = word ? (val >> 8) & 0xff : val & 0xff;
		wbuf[3] = val & 0xff;
	}

	if (!strcmp(op, "w") || !strcmp(op, "w8") || word) {
		msgs[0].addr = addr;
		msgs[0].flags = 0;
		msgs[0].len = alen + (word ? 2 : 1);
		msgs[0].buf = wbuf;
		ret = i2c_xfer(fd, addr, msgs, 1);
		if (ret) {
			fprintf(stderr, "write 0x%04x=0x%02x failed: %s\n",
				reg, val, strerror(-ret));
			close(fd);
			return 1;
		}
		if (word)
			printf("0x%04x <- 0x%04x\n", reg, val);
		else
			printf("0x%04x <- 0x%02x\n", reg, val);
	} else {
		int len = !strcmp(op, "r16") ? 2 : !strcmp(op, "r4") ? 4 : 1;

		msgs[0].addr = addr;
		msgs[0].flags = 0;
		msgs[0].len = alen;
		msgs[0].buf = wbuf;
		msgs[1].addr = addr;
		msgs[1].flags = I2C_M_RD;
		msgs[1].len = len;
		msgs[1].buf = rbuf;
		ret = i2c_xfer(fd, addr, msgs, 2);
		if (ret) {
			fprintf(stderr, "read 0x%04x failed: %s\n", reg,
				strerror(-ret));
			close(fd);
			return 1;
		}
		if (len == 2)
			printf("0x%04x = 0x%02x%02x\n", reg, rbuf[0], rbuf[1]);
		else if (len == 4)
			printf("0x%04x = 0x%02x%02x%02x%02x\n", reg, rbuf[0], rbuf[1],
			       rbuf[2], rbuf[3]);
		else
			printf("0x%04x = 0x%02x\n", reg, rbuf[0]);
	}

	close(fd);
	return 0;
}
