// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal static userspace helper for y2q H3-P1 bring-up checks:
 *  - keys [seconds]: monitor /dev/input/event* EV_KEY events
 *  - usbc-ro: read-only dump of known MAX77705 USBC status regs (i2c-0 @ 0x25)
 *  - usbc-ctrl1-read: send opcode 0x05 (CONTROL1_READ) to MAX77705 USBC @ 0x25
 *  - usbc-switch-usb: send opcode 0x06 0x09 (CONTROL1_WRITE = COM_USB) to 0x25
 *
 * Only accesses the documented y2q MAX77705 USBC address (0x25 on i2c-0).
 * Never scans buses or probes unknown addresses.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* Linux UAPI reboot(2) constants (standalone for musl without kernel headers). */
#define Y2Q_REBOOT_MAGIC1	0xfee1deadU
#define Y2Q_REBOOT_MAGIC2	672274793U
#define Y2Q_REBOOT_CMD_RESTART	0x01234567U
#define Y2Q_REBOOT_CMD_RESTART2	0xa1b2c3d4U

/* Linux UAPI ABI definitions (standalone for musl sysroot without kernel headers). */
#define I2C_M_RD		0x0001
#define I2C_RDWR		0x0707

struct i2c_msg {
	uint16_t addr;
	uint16_t flags;
	uint16_t len;
	uint8_t *buf;
};

struct i2c_rdwr_ioctl_data {
	struct i2c_msg *msgs;
	uint32_t nmsgs;
};

#define EV_KEY			0x01
#define KEY_VOLUMEDOWN		114
#define KEY_VOLUMEUP		115
#define KEY_POWER		116
#define EVIOCGNAME(len)		_IOC(_IOC_READ, 'E', 0x06, (len))

struct input_event {
	struct timeval time;
	uint16_t type;
	uint16_t code;
	int32_t value;
};

_Static_assert(sizeof(struct i2c_msg) == 16, "arm64 i2c_msg ABI mismatch");
_Static_assert(sizeof(struct i2c_rdwr_ioctl_data) == 16, "arm64 i2c_rdwr ABI mismatch");
_Static_assert(sizeof(struct input_event) == 24, "arm64 input_event ABI mismatch");

#define MAX77705_USBC_ADDR	0x25
#define OPCODE_WRITE		0x21
#define OPCODE_WRITE_END	0x41
#define OPCODE_READ		0x51
#define CMD_CONTROL1_READ	0x05
#define CMD_CONTROL1_WRITE	0x06
#define COM_USB_AP		0x09

static int i2c_open_usbc(void)
{
	int fd = open("/dev/i2c-0", O_RDWR);

	if (fd < 0) {
		perror("open /dev/i2c-0");
		return -1;
	}
	return fd;
}

static int i2c_read_regs(int fd, uint8_t start_reg, uint8_t *buf, uint16_t len)
{
	struct i2c_msg msgs[2] = {
		{
			.addr = MAX77705_USBC_ADDR,
			.flags = 0,
			.len = 1,
			.buf = &start_reg,
		},
		{
			.addr = MAX77705_USBC_ADDR,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	struct i2c_rdwr_ioctl_data data = {
		.msgs = msgs,
		.nmsgs = 2,
	};

	if (ioctl(fd, I2C_RDWR, &data) < 0)
		return -errno;
	return 0;
}

static int i2c_write_regs(int fd, uint8_t start_reg, const uint8_t *vals, uint16_t len)
{
	uint8_t buf[40];
	struct i2c_msg msg;
	struct i2c_rdwr_ioctl_data data;

	if (len + 1 > sizeof(buf))
		return -EMSGSIZE;
	buf[0] = start_reg;
	if (len)
		memcpy(buf + 1, vals, len);
	msg.addr = MAX77705_USBC_ADDR;
	msg.flags = 0;
	msg.len = (uint16_t)(len + 1);
	msg.buf = buf;
	data.msgs = &msg;
	data.nmsgs = 1;
	if (ioctl(fd, I2C_RDWR, &data) < 0)
		return -errno;
	return 0;
}

static int cmd_usbc_ro(void)
{
	uint8_t regs[0x12];
	int fd, rc;

	fd = i2c_open_usbc();
	if (fd < 0)
		return 1;
	rc = i2c_read_regs(fd, 0x00, regs, sizeof(regs));
	close(fd);
	if (rc < 0) {
		fprintf(stderr, "i2c_read_regs(0x25, 0x00..0x11) failed: %s\n",
			strerror(-rc));
		return 1;
	}
	printf("MAX77705_USBC_RO addr=0x25\n");
	printf("  UIC_HW_REV=0x%02x UIC_FW_REV=0x%02x\n", regs[0x00], regs[0x01]);
	printf("  UIC_INT=0x%02x CC_INT=0x%02x PD_INT=0x%02x VDM_INT=0x%02x\n",
	       regs[0x02], regs[0x03], regs[0x04], regs[0x05]);
	printf("  USBC_STATUS1=0x%02x USBC_STATUS2=0x%02x BC_STATUS=0x%02x\n",
	       regs[0x06], regs[0x07], regs[0x08]);
	printf("  CC_STATUS0=0x%02x CC_STATUS1=0x%02x PD_STATUS0=0x%02x PD_STATUS1=0x%02x\n",
	       regs[0x0a], regs[0x0b], regs[0x0c], regs[0x0d]);
	printf("  UIC_INT_M=0x%02x CC_INT_M=0x%02x PD_INT_M=0x%02x VDM_INT_M=0x%02x\n",
	       regs[0x0e], regs[0x0f], regs[0x10], regs[0x11]);
	return 0;
}

static int usbc_opcode_xfer(int fd, const uint8_t *cmd, uint16_t cmd_len,
			    uint8_t *rsp, uint16_t rsp_len)
{
	uint8_t zero = 0x00;
	int rc;

	rc = i2c_write_regs(fd, OPCODE_WRITE, cmd, cmd_len);
	if (rc < 0)
		return rc;
	rc = i2c_write_regs(fd, OPCODE_WRITE_END, &zero, 1);
	if (rc < 0)
		return rc;
	usleep(20000);
	if (rsp && rsp_len)
		return i2c_read_regs(fd, OPCODE_READ, rsp, rsp_len);
	return 0;
}

static int cmd_usbc_ctrl1_read(void)
{
	uint8_t cmd[1] = { CMD_CONTROL1_READ };
	uint8_t rsp[4] = { 0 };
	int fd, rc;

	fd = i2c_open_usbc();
	if (fd < 0)
		return 1;
	rc = usbc_opcode_xfer(fd, cmd, sizeof(cmd), rsp, sizeof(rsp));
	close(fd);
	if (rc < 0) {
		fprintf(stderr, "CONTROL1_READ failed: %s\n", strerror(-rc));
		return 1;
	}
	printf("MAX77705_CONTROL1_READ rsp=%02x %02x %02x %02x (ctrl1=0x%02x)\n",
	       rsp[0], rsp[1], rsp[2], rsp[3], rsp[1]);
	return 0;
}

static int cmd_usbc_switch_usb(void)
{
	uint8_t cmd[2] = { CMD_CONTROL1_WRITE, COM_USB_AP };
	uint8_t rsp[4] = { 0 };
	int fd, rc;

	fd = i2c_open_usbc();
	if (fd < 0)
		return 1;
	rc = usbc_opcode_xfer(fd, cmd, sizeof(cmd), rsp, sizeof(rsp));
	close(fd);
	if (rc < 0) {
		fprintf(stderr, "CONTROL1_WRITE(COM_USB) failed: %s\n", strerror(-rc));
		return 1;
	}
	printf("MAX77705_CONTROL1_WRITE(0x09) rsp=%02x %02x %02x %02x\n",
	       rsp[0], rsp[1], rsp[2], rsp[3]);
	return 0;
}

static const char *key_name(uint16_t code)
{
	switch (code) {
	case KEY_VOLUMEDOWN:
		return "KEY_VOLUMEDOWN";
	case KEY_VOLUMEUP:
		return "KEY_VOLUMEUP";
	case KEY_POWER:
		return "KEY_POWER";
	default:
		return "KEY_OTHER";
	}
}

static double mono_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int cmd_keys(int seconds)
{
	glob_t g;
	struct pollfd fds[16];
	char names[16][64];
	nfds_t count = 0;
	double deadline;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (glob("/dev/input/event*", 0, NULL, &g) != 0) {
		fprintf(stderr, "No /dev/input/event* devices found\n");
		return 1;
	}
	for (size_t i = 0; i < g.gl_pathc && count < 16; i++) {
		int fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK);

		if (fd < 0)
			continue;
		memset(names[count], 0, sizeof(names[count]));
		if (ioctl(fd, EVIOCGNAME(sizeof(names[count]) - 1), names[count]) < 0)
			snprintf(names[count], sizeof(names[count]), "%s", g.gl_pathv[i]);
		printf("INPUT_DEV path=%s name=\"%s\"\n", g.gl_pathv[i], names[count]);
		fds[count].fd = fd;
		fds[count].events = POLLIN;
		count++;
	}
	globfree(&g);
	if (!count) {
		fprintf(stderr, "Could not open any input event device\n");
		return 1;
	}
	if (seconds <= 0)
		goto done;
	printf("KEYS_LISTEN seconds=%d\n", seconds);
	deadline = mono_now() + seconds;
	while (1) {
		double rem = deadline - mono_now();
		int timeout_ms;
		int rc;

		if (rem <= 0)
			break;
		timeout_ms = (int)(rem * 1000.0);
		if (timeout_ms < 1)
			timeout_ms = 1;
		rc = poll(fds, count, timeout_ms);
		if (rc < 0) {
			if (errno == EINTR)
				break;
			perror("poll");
			break;
		}
		if (rc == 0)
			continue;
		for (nfds_t i = 0; i < count; i++) {
			struct input_event ev;

			if (!(fds[i].revents & POLLIN))
				continue;
			while (read(fds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
				if (ev.type == EV_KEY) {
					printf("KEY_EVENT dev=\"%s\" code=%u (%s) value=%d ts=%ld.%06ld\n",
					       names[i], ev.code, key_name(ev.code), ev.value,
					       (long)ev.time.tv_sec, (long)ev.time.tv_usec);
				}
			}
		}
	}
	printf("KEYS_DONE\n");
done:
	for (nfds_t i = 0; i < count; i++)
		close(fds[i].fd);
	return 0;
}

static int cmd_reboot(const char *mode)
{
	long rc;

	sync();
	if (mode && mode[0])
		rc = syscall(SYS_reboot, Y2Q_REBOOT_MAGIC1, Y2Q_REBOOT_MAGIC2,
			     Y2Q_REBOOT_CMD_RESTART2, mode);
	else
		rc = syscall(SYS_reboot, Y2Q_REBOOT_MAGIC1, Y2Q_REBOOT_MAGIC2,
			     Y2Q_REBOOT_CMD_RESTART, NULL);
	if (rc < 0) {
		perror("reboot");
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "Usage: h3-probe keys [seconds] | usbc-ro | usbc-ctrl1-read | usbc-switch-usb | reboot [mode]\n");
		return 2;
	}
	if (strcmp(argv[1], "keys") == 0)
		return cmd_keys(argc >= 3 ? atoi(argv[2]) : 0);
	if (strcmp(argv[1], "usbc-ro") == 0)
		return cmd_usbc_ro();
	if (strcmp(argv[1], "usbc-ctrl1-read") == 0)
		return cmd_usbc_ctrl1_read();
	if (strcmp(argv[1], "usbc-switch-usb") == 0)
		return cmd_usbc_switch_usb();
	if (strcmp(argv[1], "reboot") == 0)
		return cmd_reboot(argc >= 3 ? argv[2] : NULL);
	fprintf(stderr, "Unknown subcommand: %s\n", argv[1]);
	return 2;
}
