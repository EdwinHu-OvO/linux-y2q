// SPDX-License-Identifier: GPL-2.0
// Samsung S6SY761 Touchscreen device driver
//
// Copyright (c) 2017 Samsung Electronics Co., Ltd.
// Copyright (c) 2017 Andi Shyti <andi@etezian.org>

#include <linux/unaligned.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>

/* commands */
#define S6SY761_SENSE_ON		0x10
#define S6SY761_SENSE_OFF		0x11
#define S6SY761_TOUCH_FUNCTION		0x30 /* R/W for get/set */
#define S6SY761_FIRMWARE_INTEGRITY	0x21
#define S6SY791_IC_DEVICE_ID		0x22
#define S6SY761_PANEL_INFO		0x23
#define S6SY761_DEVICE_ID		0x52
#define S6SY761_BOOT_STATUS		0x55
#define S6SY761_READ_ONE_EVENT		0x60
#define S6SY761_READ_ALL_EVENT		0x61
#define S6SY761_CLEAR_EVENT_STACK	0x62
#define S6SY791_FW_VERSION		0xa3
#define S6SY791_PARA_VERSION		0xa4
#define S6SY791_IMG_VERSION		0xa5
#define S6SY791_TS_STATUS		0xaf
#define S6SY761_APPLICATION_MODE	0xe4

/* events */
#define S6SY791_EVENT_ERR		0x01
#define S6SY761_EVENT_INFO		0x02
#define S6SY761_EVENT_VENDOR_INFO	0x07

/* info / error status ids */
#define S6SY761_INFO_BOOT_COMPLETE	0x00
#define S6SY791_ERR_EVENT_QUEUE_FULL	0x02

/* firmware status */
#define S6SY761_FW_OK			0x80

/*
 * the functionalities are put as a reference
 * as in the device I am using none of them
 * works therefore not used in this driver yet.
 */
/* touchscreen functionalities */
#define S6SY761_MASK_TOUCH		BIT(0)
#define S6SY761_MASK_HOVER		BIT(1)
#define S6SY761_MASK_COVER		BIT(2)
#define S6SY761_MASK_GLOVE		BIT(3)
#define S6SY761_MASK_STYLUS		BIT(4)
#define S6SY761_MASK_PALM		BIT(5)
#define S6SY761_MASK_WET		BIT(6)
#define S6SY761_MASK_PROXIMITY		BIT(7)

/* boot status (BS) */
#define S6SY761_BS_BOOT_LOADER		0x10
#define S6SY761_BS_APPLICATION		0x20

/* event id */
#define S6SY761_EVENT_ID_COORDINATE	0x00
#define S6SY761_EVENT_ID_STATUS		0x01
#define S6SY791_EVENT_ID_EMPTY		0x03

/* event register masks */
#define S6SY761_MASK_TOUCH_STATE	0xc0 /* byte 0 */
#define S6SY761_MASK_TID		0x3c
#define S6SY761_MASK_EID		0x03
#define S6SY761_MASK_X			0xf0 /* byte 3 */
#define S6SY761_MASK_Y			0x0f
#define S6SY761_MASK_Z			0x3f /* byte 6 */
#define S6SY761_MASK_LEFT_EVENTS	0x3f /* byte 7 */
#define S6SY791_MASK_LEFT_EVENTS	0x1f /* byte 7, bit 5 is max_energy_flag */
#define S6SY761_MASK_TOUCH_TYPE		0xc0 /* MSB in byte 6, LSB in byte 7 */

/* event touch state values */
#define S6SY761_TS_NONE			0x00
#define S6SY761_TS_PRESS		0x01
#define S6SY761_TS_MOVE			0x02
#define S6SY761_TS_RELEASE		0x03

/* application modes */
#define S6SY761_APP_NORMAL		0x0
#define S6SY761_APP_LOW_POWER		0x1
#define S6SY761_APP_TEST		0x2
#define S6SY761_APP_FLASH		0x3
#define S6SY761_APP_SLEEP		0x4

#define S6SY761_EVENT_SIZE		8
#define S6SY791_EVENT_SIZE		16
#define S6SY761_EVENT_COUNT		32
#define S6SY791_EVENT_COUNT		31
#define S6SY761_MAX_EVENT_BUF		(S6SY791_EVENT_SIZE * S6SY761_EVENT_COUNT)
#define S6SY761_DEVID_SIZE		3
#define S6SY791_IC_DEVID_SIZE		5
#define S6SY761_PANEL_ID_SIZE		11
#define S6SY761_TS_STATUS_SIZE		5
#define S6SY791_TS_STATUS_SIZE		4
#define S6SY761_MAX_FINGERS		10
#define S6SY791_I2C_RETRIES		3

#define S6SY761_DEV_NAME	"s6sy761"

enum s6sy761_regulators {
	S6SY761_REGULATOR_VDD,
	S6SY761_REGULATOR_AVDD,
};

struct s6sy761_chip_info {
	const char *name;
	u8 event_size;
	u8 max_events;
	u8 left_events_mask;
	u8 max_fingers;
	bool is_s6sy791;
};

static const struct s6sy761_chip_info s6sy761_chip_data = {
	.name = "s6sy761",
	.event_size = S6SY761_EVENT_SIZE,
	.max_events = S6SY761_EVENT_COUNT,
	.left_events_mask = S6SY761_MASK_LEFT_EVENTS,
	.max_fingers = 0,
	.is_s6sy791 = false,
};

static const struct s6sy761_chip_info s6sy791_chip_data = {
	.name = "s6sy791",
	.event_size = S6SY791_EVENT_SIZE,
	.max_events = S6SY791_EVENT_COUNT,
	.left_events_mask = S6SY791_MASK_LEFT_EVENTS,
	.max_fingers = S6SY761_MAX_FINGERS,
	.is_s6sy791 = true,
};

struct s6sy761_data {
	struct i2c_client *client;
	const struct s6sy761_chip_info *chip;
	struct regulator_bulk_data regulators[2];
	struct input_dev *input;
	struct touchscreen_properties prop;

	/* DMA-safe buffers inside kmalloc'd driver state */
	u8 cmd_buf[4];
	u8 rx_buf[32];
	u8 data[S6SY761_MAX_EVENT_BUF];

	u16 devid;
	u8 ic_devid[S6SY791_IC_DEVID_SIZE];
	u8 fw_ver[4];
	u8 para_ver[4];
	u8 img_ver[4];
	u8 boot_status;
	u8 fw_integrity;
	u8 ts_status[S6SY791_TS_STATUS_SIZE];
	u16 max_x;
	u16 max_y;
	u16 display_x;
	u16 display_y;
	u8 tx_channel;
	u8 rx_channel;
	u8 max_slots;
	bool powered;
	bool irq_requested;
	bool sensing;
	atomic64_t irq_count;
	atomic64_t event_count;
};

static int s6sy791_i2c_write(struct s6sy761_data *sdata, u8 reg,
			     const u8 *vals, size_t len)
{
	struct i2c_msg msg;
	int ret, retry;

	if (len + 1 > sizeof(sdata->cmd_buf))
		return -EINVAL;

	sdata->cmd_buf[0] = reg;
	if (len && vals)
		memcpy(&sdata->cmd_buf[1], vals, len);

	msg.addr = sdata->client->addr;
	msg.flags = 0;
	msg.len = len + 1;
	msg.buf = sdata->cmd_buf;

	for (retry = 0; retry < S6SY791_I2C_RETRIES; retry++) {
		ret = i2c_transfer(sdata->client->adapter, &msg, 1);
		if (ret == 1)
			return 0;
		usleep_range(1000, 1500);
	}

	return ret < 0 ? ret : -EIO;
}

static int s6sy791_i2c_read(struct s6sy761_data *sdata, u8 reg,
			    u8 *buf, size_t len)
{
	struct i2c_msg msgs[2];
	u8 *dma_rx = buf;
	int ret, retry;

	if (buf != sdata->data) {
		if (len > sizeof(sdata->rx_buf))
			return -EINVAL;
		dma_rx = sdata->rx_buf;
	}

	sdata->cmd_buf[0] = reg;
	msgs[0].addr = sdata->client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = sdata->cmd_buf;

	msgs[1].addr = sdata->client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = dma_rx;

	for (retry = 0; retry < S6SY791_I2C_RETRIES; retry++) {
		ret = i2c_transfer(sdata->client->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret == ARRAY_SIZE(msgs)) {
			if (dma_rx != buf)
				memcpy(buf, dma_rx, len);
			return 0;
		}
		usleep_range(1000, 1500);
	}

	return ret < 0 ? ret : -EIO;
}

/*
 * We can't simply use i2c_smbus_read_i2c_block_data because we
 * need to read more than 255 bytes
 */
static int s6sy761_read_events(struct s6sy761_data *sdata, u16 n_events)
{
	size_t ev_sz = sdata->chip->event_size;
	struct i2c_msg msgs[2];
	int ret;

	sdata->cmd_buf[0] = S6SY761_READ_ALL_EVENT;
	msgs[0].addr = sdata->client->addr;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = sdata->cmd_buf;

	msgs[1].addr = sdata->client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = n_events * ev_sz;
	msgs[1].buf = sdata->data + ev_sz;

	ret = i2c_transfer(sdata->client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;

	return ret == ARRAY_SIZE(msgs) ? 0 : -EIO;
}

static void s6sy761_release_all_touches(struct s6sy761_data *sdata)
{
	unsigned int slot;

	for (slot = 0; slot < sdata->max_slots; slot++) {
		input_mt_slot(sdata->input, slot);
		input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, false);
		input_report_abs(sdata->input, ABS_MT_PRESSURE, 0);
	}
	input_mt_sync_frame(sdata->input);
	input_sync(sdata->input);
}

static void s6sy761_report_coordinates(struct s6sy761_data *sdata,
				       u8 *event, u8 tid)
{
	u8 major = event[4];
	u8 minor = event[5];
	u8 z = event[6] & S6SY761_MASK_Z;
	u16 x = (event[1] << 4) | ((event[3] & S6SY761_MASK_X) >> 4);
	u16 y = (event[2] << 4) | (event[3] & S6SY761_MASK_Y);

	if (sdata->chip->is_s6sy791 && z == 0)
		z = 1;

	input_mt_slot(sdata->input, tid);

	input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, true);
	touchscreen_report_pos(sdata->input, &sdata->prop, x, y, true);
	input_report_abs(sdata->input, ABS_MT_TOUCH_MAJOR, major);
	input_report_abs(sdata->input, ABS_MT_TOUCH_MINOR, minor);
	input_report_abs(sdata->input, ABS_MT_PRESSURE, z);

	if (!sdata->chip->is_s6sy791)
		input_sync(sdata->input);
}

static void s6sy761_report_release(struct s6sy761_data *sdata,
				   u8 *event, u8 tid)
{
	input_mt_slot(sdata->input, tid);
	if (sdata->chip->is_s6sy791)
		input_report_abs(sdata->input, ABS_MT_PRESSURE, 0);
	input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, false);

	if (!sdata->chip->is_s6sy791)
		input_sync(sdata->input);
}

static void s6sy761_handle_coordinates(struct s6sy761_data *sdata, u8 *event)
{
	u8 tid;
	u8 touch_state;

	if (unlikely(!(event[0] & S6SY761_MASK_TID)))
		return;

	tid = ((event[0] & S6SY761_MASK_TID) >> 2) - 1;
	if (unlikely(tid >= sdata->max_slots))
		return;

	touch_state = (event[0] & S6SY761_MASK_TOUCH_STATE) >> 6;

	switch (touch_state) {

	case S6SY761_TS_NONE:
		break;
	case S6SY761_TS_RELEASE:
		s6sy761_report_release(sdata, event, tid);
		break;
	case S6SY761_TS_PRESS:
	case S6SY761_TS_MOVE:
		s6sy761_report_coordinates(sdata, event, tid);
		break;
	}
}

static void s6sy791_handle_status(struct s6sy761_data *sdata, u8 *event)
{
	u8 stype = (event[0] >> 2) & 0xf;
	u8 status_id = event[1];
	u8 status_data_1 = event[2];
	u8 func_val[2] = { S6SY761_MASK_TOUCH, 0 };

	/* Watchdog or IC reset -> release all touches and re-enable sensing */
	if (stype == S6SY761_EVENT_INFO &&
	    status_id == S6SY761_INFO_BOOT_COMPLETE &&
	    status_data_1 == S6SY761_BS_APPLICATION) {
		dev_warn(&sdata->client->dev,
			 "controller reset detected, re-enabling sensing\n");
		s6sy761_release_all_touches(sdata);
		s6sy791_i2c_write(sdata, S6SY761_TOUCH_FUNCTION, func_val, 2);
		s6sy791_i2c_write(sdata, S6SY761_SENSE_ON, NULL, 0);
	} else if (stype == S6SY791_EVENT_ERR &&
		   status_id == S6SY791_ERR_EVENT_QUEUE_FULL) {
		dev_warn(&sdata->client->dev, "controller event queue full\n");
		s6sy761_release_all_touches(sdata);
	}
}

static void s6sy761_handle_events(struct s6sy761_data *sdata, u8 n_events)
{
	size_t ev_sz = sdata->chip->event_size;
	bool saw_coord = false;
	int i;

	for (i = 0; i < n_events; i++) {
		u8 *event = &sdata->data[i * ev_sz];
		u8 event_id = event[0] & S6SY761_MASK_EID;

		if (!event[0])
			break;

		switch (event_id) {

		case S6SY761_EVENT_ID_COORDINATE:
			s6sy761_handle_coordinates(sdata, event);
			saw_coord = true;
			break;

		case S6SY761_EVENT_ID_STATUS:
			if (sdata->chip->is_s6sy791)
				s6sy791_handle_status(sdata, event);
			break;

		default:
			break;
		}
	}

	if (sdata->chip->is_s6sy791 && saw_coord) {
		input_mt_sync_frame(sdata->input);
		input_sync(sdata->input);
	}
}

static irqreturn_t s6sy761_irq_handler(int irq, void *dev)
{
	struct s6sy761_data *sdata = dev;
	int ret;
	u8 n_events;

	atomic64_inc(&sdata->irq_count);

	if (sdata->chip->is_s6sy791)
		ret = s6sy791_i2c_read(sdata, S6SY761_READ_ONE_EVENT,
				       sdata->data, sdata->chip->event_size);
	else
		ret = i2c_smbus_read_i2c_block_data(sdata->client,
						    S6SY761_READ_ONE_EVENT,
						    sdata->chip->event_size,
						    sdata->data);
	if (ret < 0) {
		dev_err(&sdata->client->dev, "failed to read events (%d)\n", ret);
		return IRQ_HANDLED;
	}

	if (!sdata->data[0])
		return IRQ_HANDLED;

	if (sdata->chip->is_s6sy791 &&
	    (sdata->data[0] & S6SY761_MASK_EID) == S6SY791_EVENT_ID_EMPTY) {
		s6sy791_i2c_write(sdata, S6SY761_CLEAR_EVENT_STACK, NULL, 0);
		s6sy761_release_all_touches(sdata);
		return IRQ_HANDLED;
	}

	n_events = sdata->data[7] & sdata->chip->left_events_mask;
	if (unlikely(n_events > sdata->chip->max_events - 1)) {
		if (sdata->chip->is_s6sy791) {
			s6sy791_i2c_write(sdata, S6SY761_CLEAR_EVENT_STACK,
					  NULL, 0);
			s6sy761_release_all_touches(sdata);
		}
		return IRQ_HANDLED;
	}

	if (n_events) {
		ret = s6sy761_read_events(sdata, n_events);
		if (ret < 0) {
			dev_err(&sdata->client->dev,
				"failed to read remaining %u events (%d)\n",
				n_events, ret);
			return IRQ_HANDLED;
		}
	}

	atomic64_add(n_events + 1, &sdata->event_count);
	s6sy761_handle_events(sdata, n_events + 1);

	return IRQ_HANDLED;
}

static int s6sy761_input_open(struct input_dev *dev)
{
	struct s6sy761_data *sdata = input_get_drvdata(dev);
	int ret;

	if (sdata->chip->is_s6sy791) {
		s6sy791_i2c_write(sdata, S6SY761_CLEAR_EVENT_STACK, NULL, 0);
		ret = s6sy791_i2c_write(sdata, S6SY761_SENSE_ON, NULL, 0);
	} else {
		ret = i2c_smbus_write_byte(sdata->client, S6SY761_SENSE_ON);
	}

	if (!ret)
		sdata->sensing = true;
	return ret;
}

static void s6sy761_input_close(struct input_dev *dev)
{
	struct s6sy761_data *sdata = input_get_drvdata(dev);
	int ret;

	if (sdata->chip->is_s6sy791) {
		ret = s6sy791_i2c_write(sdata, S6SY761_SENSE_OFF, NULL, 0);
		s6sy791_i2c_write(sdata, S6SY761_CLEAR_EVENT_STACK, NULL, 0);
	} else {
		ret = i2c_smbus_write_byte(sdata->client, S6SY761_SENSE_OFF);
	}

	sdata->sensing = false;
	if (ret)
		dev_err(&sdata->client->dev, "failed to turn off sensing\n");
}

static ssize_t s6sy761_sysfs_devid(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%#x\n", sdata->devid);
}

static ssize_t s6sy761_sysfs_ic_info(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	return sysfs_emit(buf,
		"chip=%s\n"
		"devid=0x%04x\n"
		"ic_device_id=%02x%02x%02x%02x%02x\n"
		"fw_version=%02x.%02x.%02x.%02x\n"
		"para_version=%02x.%02x.%02x.%02x\n"
		"img_version=%02x.%02x.%02x.%02x\n"
		"boot_status=0x%02x\n"
		"fw_integrity=0x%02x\n"
		"ts_status=%02x%02x%02x%02x\n"
		"max_coords=%ux%u\n"
		"display_coords=%ux%u\n"
		"channels=%ux%u\n"
		"max_slots=%u\n"
		"sensing=%u\n"
		"irq_count=%lld\n"
		"event_count=%lld\n",
		sdata->chip->name,
		sdata->devid,
		sdata->ic_devid[0], sdata->ic_devid[1], sdata->ic_devid[2],
		sdata->ic_devid[3], sdata->ic_devid[4],
		sdata->fw_ver[0], sdata->fw_ver[1], sdata->fw_ver[2], sdata->fw_ver[3],
		sdata->para_ver[0], sdata->para_ver[1], sdata->para_ver[2], sdata->para_ver[3],
		sdata->img_ver[0], sdata->img_ver[1], sdata->img_ver[2], sdata->img_ver[3],
		sdata->boot_status,
		sdata->fw_integrity,
		sdata->ts_status[0], sdata->ts_status[1], sdata->ts_status[2], sdata->ts_status[3],
		sdata->max_x, sdata->max_y,
		sdata->display_x, sdata->display_y,
		sdata->tx_channel, sdata->rx_channel,
		sdata->max_slots,
		sdata->sensing ? 1 : 0,
		(long long)atomic64_read(&sdata->irq_count),
		(long long)atomic64_read(&sdata->event_count));
}

static DEVICE_ATTR(devid, 0444, s6sy761_sysfs_devid, NULL);
static DEVICE_ATTR(ic_info, 0444, s6sy761_sysfs_ic_info, NULL);

static struct attribute *s6sy761_sysfs_attrs[] = {
	&dev_attr_devid.attr,
	&dev_attr_ic_info.attr,
	NULL
};
ATTRIBUTE_GROUPS(s6sy761_sysfs);

static int s6sy791_power_enable(struct s6sy761_data *sdata)
{
	int ret;

	ret = regulator_enable(sdata->regulators[S6SY761_REGULATOR_VDD].consumer);
	if (ret)
		return ret;

	usleep_range(1000, 2000);

	ret = regulator_enable(sdata->regulators[S6SY761_REGULATOR_AVDD].consumer);
	if (ret) {
		regulator_disable(sdata->regulators[S6SY761_REGULATOR_VDD].consumer);
		return ret;
	}

	sdata->powered = true;
	return 0;
}

static void s6sy791_power_disable(struct s6sy761_data *sdata)
{
	if (!sdata->powered)
		return;
	regulator_disable(sdata->regulators[S6SY761_REGULATOR_AVDD].consumer);
	usleep_range(4000, 5000);
	regulator_disable(sdata->regulators[S6SY761_REGULATOR_VDD].consumer);
	sdata->powered = false;
}

static int s6sy791_wait_boot_complete(struct s6sy761_data *sdata)
{
	int retry, ret;
	u8 event;

	for (retry = 0; retry < 20; retry++) {
		ret = s6sy791_i2c_read(sdata, S6SY761_READ_ONE_EVENT,
				       sdata->data, S6SY791_EVENT_SIZE);
		if (!ret) {
			event = (sdata->data[0] >> 2) & 0xf;
			if ((event == S6SY761_EVENT_INFO ||
			     event == S6SY761_EVENT_VENDOR_INFO) &&
			    sdata->data[1] == S6SY761_INFO_BOOT_COMPLETE)
				return 0;
		}
		msleep(20);
	}

	return -ETIMEDOUT;
}

static int s6sy791_power_on(struct s6sy761_data *sdata)
{
	u8 boot_status = 0;
	u8 fw_integrity = 0;
	u8 func_val[2] = { S6SY761_MASK_TOUCH, 0 };
	int ret;

	ret = s6sy791_power_enable(sdata);
	if (ret)
		return ret;

	msleep(20);

	/*
	 * On boot-on regulators (e.g. Samsung S2DOS05 LDO2/LDO3), the IC may
	 * already be running in application mode with its boot event drained.
	 * Check BOOT_STATUS and FW_INTEGRITY first; power-cycle only if needed.
	 */
	ret = s6sy791_i2c_read(sdata, S6SY761_BOOT_STATUS, &boot_status, 1);
	if (ret || boot_status != S6SY761_BS_APPLICATION) {
		dev_info(&sdata->client->dev,
			 "controller not yet ready (ret=%d bs=0x%02x), power-cycling\n",
			 ret, boot_status);
		s6sy791_power_disable(sdata);
		msleep(30);
		ret = s6sy791_power_enable(sdata);
		if (ret)
			return ret;
		msleep(100);

		ret = s6sy791_wait_boot_complete(sdata);
		if (ret)
			dev_warn(&sdata->client->dev,
				 "boot complete event timeout (%d), checking status\n",
				 ret);

		ret = s6sy791_i2c_read(sdata, S6SY761_BOOT_STATUS,
				       &boot_status, 1);
		if (ret)
			return ret;
	}

	sdata->boot_status = boot_status;
	if (boot_status != S6SY761_BS_APPLICATION) {
		dev_err(&sdata->client->dev,
			"unexpected boot status 0x%02x (expected 0x20)\n",
			boot_status);
		return -ENODEV;
	}

	ret = s6sy791_i2c_read(sdata, S6SY761_FIRMWARE_INTEGRITY,
			       &fw_integrity, 1);
	if (ret)
		return ret;
	sdata->fw_integrity = fw_integrity;
	if (!(fw_integrity & S6SY761_FW_OK)) {
		dev_err(&sdata->client->dev,
			"invalid firmware integrity 0x%02x\n", fw_integrity);
		return -ENODEV;
	}

	/* Read-modify-write touch function bits, enabling basic touch only */
	if (!s6sy791_i2c_read(sdata, S6SY761_TOUCH_FUNCTION, sdata->data, 2)) {
		func_val[0] = sdata->data[0] | S6SY761_MASK_TOUCH;
		func_val[1] = sdata->data[1];
	}
	ret = s6sy791_i2c_write(sdata, S6SY761_TOUCH_FUNCTION, func_val, 2);
	if (ret)
		return ret;

	/* Drain any stale boot/pending events before IRQ is armed */
	s6sy791_i2c_write(sdata, S6SY761_CLEAR_EVENT_STACK, NULL, 0);

	return 0;
}

static int s6sy761_power_on(struct s6sy761_data *sdata)
{
	u8 buffer[S6SY761_EVENT_SIZE];
	u8 event;
	int ret;

	if (sdata->chip->is_s6sy791)
		return s6sy791_power_on(sdata);

	ret = regulator_bulk_enable(ARRAY_SIZE(sdata->regulators),
				    sdata->regulators);
	if (ret)
		return ret;
	sdata->powered = true;

	msleep(140);

	/* double check whether the touch is functional */
	ret = i2c_smbus_read_i2c_block_data(sdata->client,
					    S6SY761_READ_ONE_EVENT,
					    S6SY761_EVENT_SIZE,
					    buffer);
	if (ret < 0)
		return ret;

	event = (buffer[0] >> 2) & 0xf;

	if ((event != S6SY761_EVENT_INFO &&
	     event != S6SY761_EVENT_VENDOR_INFO) ||
	    buffer[1] != S6SY761_INFO_BOOT_COMPLETE) {
		return -ENODEV;
	}

	ret = i2c_smbus_read_byte_data(sdata->client, S6SY761_BOOT_STATUS);
	if (ret < 0)
		return ret;

	sdata->boot_status = ret;

	/* for some reasons the device might be stuck in the bootloader */
	if (ret != S6SY761_BS_APPLICATION)
		return -ENODEV;

	/* enable touch functionality */
	ret = i2c_smbus_write_word_data(sdata->client,
					S6SY761_TOUCH_FUNCTION,
					S6SY761_MASK_TOUCH);
	if (ret)
		return ret;

	return 0;
}

static int s6sy761_hw_init(struct s6sy761_data *sdata,
			   unsigned int *max_x, unsigned int *max_y)
{
	u8 *buffer = sdata->data;
	int ret;

	ret = s6sy761_power_on(sdata);
	if (ret)
		return ret;

	if (sdata->chip->is_s6sy791) {
		ret = s6sy791_i2c_read(sdata, S6SY761_DEVICE_ID,
				       buffer, S6SY761_DEVID_SIZE);
		if (ret)
			return ret;
		sdata->devid = get_unaligned_be16(buffer + 1);

		/* Non-fatal telemetry reads for engineering diagnostics */
		if (!s6sy791_i2c_read(sdata, S6SY791_IC_DEVICE_ID,
				      buffer, S6SY791_IC_DEVID_SIZE))
			memcpy(sdata->ic_devid, buffer, S6SY791_IC_DEVID_SIZE);
		if (!s6sy791_i2c_read(sdata, S6SY791_FW_VERSION, buffer, 4))
			memcpy(sdata->fw_ver, buffer, 4);
		if (!s6sy791_i2c_read(sdata, S6SY791_PARA_VERSION, buffer, 4))
			memcpy(sdata->para_ver, buffer, 4);
		if (!s6sy791_i2c_read(sdata, S6SY791_IMG_VERSION, buffer, 4))
			memcpy(sdata->img_ver, buffer, 4);
		if (!s6sy791_i2c_read(sdata, S6SY791_TS_STATUS,
				      buffer, S6SY791_TS_STATUS_SIZE))
			memcpy(sdata->ts_status, buffer, S6SY791_TS_STATUS_SIZE);

		ret = s6sy791_i2c_read(sdata, S6SY761_PANEL_INFO,
				       buffer, S6SY761_PANEL_ID_SIZE);
		if (ret)
			return ret;

		*max_x = get_unaligned_be16(buffer);
		*max_y = get_unaligned_be16(buffer + 2);
		if (*max_x > 0)
			(*max_x)--;
		if (*max_y > 0)
			(*max_y)--;
		sdata->max_x = *max_x;
		sdata->max_y = *max_y;
		sdata->display_x = get_unaligned_be16(buffer + 4);
		sdata->display_y = get_unaligned_be16(buffer + 6);
		sdata->tx_channel = max_t(u8, buffer[8], 1);
		sdata->rx_channel = max_t(u8, buffer[9], 1);

		/* Keep sensing off until userspace opens the input device */
		s6sy791_i2c_write(sdata, S6SY761_SENSE_OFF, NULL, 0);
		s6sy791_i2c_write(sdata, S6SY761_CLEAR_EVENT_STACK, NULL, 0);

		dev_info(&sdata->client->dev,
			 "Samsung %s ready: devid=0x%04x ic=%*phN fw=%*phN max=%ux%u ch=%ux%u\n",
			 sdata->chip->name, sdata->devid,
			 S6SY791_IC_DEVID_SIZE, sdata->ic_devid,
			 4, sdata->fw_ver, *max_x, *max_y,
			 sdata->tx_channel, sdata->rx_channel);
		return 0;
	}

	ret = i2c_smbus_read_i2c_block_data(sdata->client,
					    S6SY761_DEVICE_ID,
					    S6SY761_DEVID_SIZE,
					    buffer);
	if (ret < 0)
		return ret;

	sdata->devid = get_unaligned_be16(buffer + 1);

	ret = i2c_smbus_read_i2c_block_data(sdata->client,
					    S6SY761_PANEL_INFO,
					    S6SY761_PANEL_ID_SIZE,
					    buffer);
	if (ret < 0)
		return ret;

	*max_x = get_unaligned_be16(buffer);
	*max_y = get_unaligned_be16(buffer + 2);
	sdata->max_x = *max_x;
	sdata->max_y = *max_y;

	/* if no tx channels defined, at least keep one */
	sdata->tx_channel = max_t(u8, buffer[8], 1);

	ret = i2c_smbus_read_byte_data(sdata->client,
				       S6SY761_FIRMWARE_INTEGRITY);
	if (ret < 0)
		return ret;
	sdata->fw_integrity = ret;
	if (ret != S6SY761_FW_OK)
		return -ENODEV;

	return 0;
}

static void s6sy761_power_off(void *data)
{
	struct s6sy761_data *sdata = data;

	if (sdata->irq_requested)
		disable_irq(sdata->client->irq);
	if (!sdata->powered)
		return;
	if (sdata->chip->is_s6sy791)
		s6sy791_power_disable(sdata);
	else {
		regulator_bulk_disable(ARRAY_SIZE(sdata->regulators),
				       sdata->regulators);
		sdata->powered = false;
	}
}

static int s6sy761_probe(struct i2c_client *client)
{
	struct s6sy761_data *sdata;
	unsigned int max_x, max_y;
	int err;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C |
						I2C_FUNC_SMBUS_BYTE_DATA |
						I2C_FUNC_SMBUS_I2C_BLOCK))
		return -ENODEV;

	sdata = devm_kzalloc(&client->dev, sizeof(*sdata), GFP_KERNEL);
	if (!sdata)
		return -ENOMEM;

	i2c_set_clientdata(client, sdata);
	sdata->client = client;
	sdata->chip = device_get_match_data(&client->dev);
	if (!sdata->chip)
		sdata->chip = &s6sy761_chip_data;

	sdata->regulators[S6SY761_REGULATOR_VDD].supply = "vdd";
	sdata->regulators[S6SY761_REGULATOR_AVDD].supply = "avdd";
	err = devm_regulator_bulk_get(&client->dev,
				      ARRAY_SIZE(sdata->regulators),
				      sdata->regulators);
	if (err)
		return err;

	err = devm_add_action_or_reset(&client->dev, s6sy761_power_off, sdata);
	if (err)
		return err;

	err = s6sy761_hw_init(sdata, &max_x, &max_y);
	if (err)
		return err;

	sdata->input = devm_input_allocate_device(&client->dev);
	if (!sdata->input)
		return -ENOMEM;

	sdata->input->name = sdata->chip->name;
	sdata->input->id.bustype = BUS_I2C;
	sdata->input->open = s6sy761_input_open;
	sdata->input->close = s6sy761_input_close;

	input_set_abs_params(sdata->input, ABS_MT_POSITION_X, 0, max_x, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_POSITION_Y, 0, max_y, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_PRESSURE, 0,
			     sdata->chip->is_s6sy791 ? 63 : 255, 0, 0);

	touchscreen_parse_properties(sdata->input, true, &sdata->prop);

	if (!input_abs_get_max(sdata->input, ABS_MT_POSITION_X) ||
	    !input_abs_get_max(sdata->input, ABS_MT_POSITION_Y)) {
		dev_warn(&client->dev, "the axis have not been set\n");
	}

	sdata->max_slots = sdata->chip->max_fingers ?
			   sdata->chip->max_fingers : sdata->tx_channel;

	err = input_mt_init_slots(sdata->input, sdata->max_slots,
				  INPUT_MT_DIRECT);
	if (err)
		return err;

	input_set_drvdata(sdata->input, sdata);

	err = input_register_device(sdata->input);
	if (err)
		return err;

	err = devm_request_threaded_irq(&client->dev, client->irq, NULL,
					s6sy761_irq_handler,
					IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					"s6sy761_irq", sdata);
	if (err)
		return err;
	sdata->irq_requested = true;

	pm_runtime_enable(&client->dev);

	return 0;
}

static void s6sy761_remove(struct i2c_client *client)
{
	pm_runtime_disable(&client->dev);
}

static int s6sy761_runtime_suspend(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);
	u8 mode = S6SY761_APP_SLEEP;

	if (sdata->chip->is_s6sy791)
		return s6sy791_i2c_write(sdata, S6SY761_APPLICATION_MODE, &mode, 1);

	return i2c_smbus_write_byte_data(sdata->client,
				S6SY761_APPLICATION_MODE, S6SY761_APP_SLEEP);
}

static int s6sy761_runtime_resume(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);
	u8 mode = S6SY761_APP_NORMAL;

	if (sdata->chip->is_s6sy791)
		return s6sy791_i2c_write(sdata, S6SY761_APPLICATION_MODE, &mode, 1);

	return i2c_smbus_write_byte_data(sdata->client,
				S6SY761_APPLICATION_MODE, S6SY761_APP_NORMAL);
}

static int s6sy761_suspend(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	s6sy761_power_off(sdata);

	return 0;
}

static int s6sy761_resume(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);
	int err;

	err = s6sy761_power_on(sdata);
	if (err)
		return err;

	enable_irq(sdata->client->irq);

	guard(mutex)(&sdata->input->mutex);

	if (!input_device_enabled(sdata->input))
		return 0;

	if (sdata->chip->is_s6sy791)
		err = s6sy791_i2c_write(sdata, S6SY761_SENSE_ON, NULL, 0);
	else
		err = i2c_smbus_write_byte(sdata->client, S6SY761_SENSE_ON);

	return err;
}

static const struct dev_pm_ops s6sy761_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(s6sy761_suspend, s6sy761_resume)
	RUNTIME_PM_OPS(s6sy761_runtime_suspend, s6sy761_runtime_resume, NULL)
};

#ifdef CONFIG_OF
static const struct of_device_id s6sy761_of_match[] = {
	{ .compatible = "samsung,s6sy761", .data = &s6sy761_chip_data },
	{ .compatible = "samsung,s6sy791", .data = &s6sy791_chip_data },
	{ },
};
MODULE_DEVICE_TABLE(of, s6sy761_of_match);
#endif

static const struct i2c_device_id s6sy761_id[] = {
	{ .name = "s6sy761" },
	{ .name = "s6sy791" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s6sy761_id);

static struct i2c_driver s6sy761_driver = {
	.driver = {
		.name = S6SY761_DEV_NAME,
		.dev_groups = s6sy761_sysfs_groups,
		.of_match_table = of_match_ptr(s6sy761_of_match),
		.pm = pm_ptr(&s6sy761_pm_ops),
	},
	.probe = s6sy761_probe,
	.remove = s6sy761_remove,
	.id_table = s6sy761_id,
};

module_i2c_driver(s6sy761_driver);

MODULE_AUTHOR("Andi Shyti <andi.shyti@samsung.com>");
MODULE_DESCRIPTION("Samsung S6SY761 Touch Screen");
MODULE_LICENSE("GPL v2");
