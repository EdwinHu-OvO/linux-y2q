// SPDX-License-Identifier: GPL-2.0-only
/*
 * Maxim MAX77705 USB Type-C / MUIC controller driver (device-path & orientation).
 *
 * Manages the MAX77705 USBC mailbox at I2C 0x25 to route the MUIC USB2 D+/D-
 * analog switch for SDP/CDP attachments and reports Type-C port orientation
 * and role state through the standard USB Type-C class.
 *
 * Does not modify CC firmware, OTP, or charger VBUS boost policy.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/usb/typec.h>

#define MAX77705_USBC_REG_HW_REV		0x00
#define MAX77705_USBC_REG_FW_REV		0x01
#define MAX77705_USBC_REG_UIC_INT		0x02
#define MAX77705_USBC_REG_CC_INT		0x03
#define MAX77705_USBC_REG_PD_INT		0x04
#define MAX77705_USBC_REG_VDM_INT		0x05
#define MAX77705_USBC_REG_STATUS1		0x06
#define MAX77705_USBC_REG_STATUS2		0x07
#define MAX77705_USBC_REG_BC_STATUS		0x08
#define MAX77705_USBC_REG_FW_MINOR		0x09
#define MAX77705_USBC_REG_CC_STATUS0		0x0a
#define MAX77705_USBC_REG_CC_STATUS1		0x0b
#define MAX77705_USBC_REG_PD_STATUS0		0x0c
#define MAX77705_USBC_REG_PD_STATUS1		0x0d
#define MAX77705_USBC_REG_UIC_INT_M		0x0e
#define MAX77705_USBC_REG_CC_INT_M		0x0f
#define MAX77705_USBC_REG_PD_INT_M		0x10
#define MAX77705_USBC_REG_VDM_INT_M		0x11
#define MAX77705_USBC_REG_OPCODE_WRITE		0x21
#define MAX77705_USBC_REG_OPCODE_WRITE_END	0x41
#define MAX77705_USBC_REG_OPCODE_READ		0x51

#define MAX77705_UIC_INT_APCMDRESI		BIT(7)
#define MAX77705_UIC_INT_VBUS_DET		BIT(5)
#define MAX77705_UIC_INT_CHGTYP			BIT(1)

#define MAX77705_CC_INT_PIN_STAT		BIT(3)
#define MAX77705_CC_INT_STAT			BIT(0)

#define MAX77705_BC_STATUS_VBUS_DET		BIT(7)
#define MAX77705_BC_STATUS_CHGTYP_MASK		GENMASK(1, 0)
#define MAX77705_CHGTYP_NONE			0
#define MAX77705_CHGTYP_SDP			1
#define MAX77705_CHGTYP_CDP			2
#define MAX77705_CHGTYP_DCP			3

#define MAX77705_CC0_PIN_MASK			GENMASK(7, 6)
#define MAX77705_CC0_PIN_NONE			0
#define MAX77705_CC0_PIN_CC1			1
#define MAX77705_CC0_PIN_CC2			2
#define MAX77705_CC0_STAT_MASK			GENMASK(2, 0)
#define MAX77705_CC0_STAT_NONE			0
#define MAX77705_CC0_STAT_SINK			1
#define MAX77705_CC0_STAT_SOURCE		2

#define MAX77705_CC1_FAULT_MASK			(GENMASK(7, 6) | BIT(1))

#define MAX77705_OPCODE_MUIC_CTRL1_READ		0x05
#define MAX77705_OPCODE_MUIC_CTRL1_WRITE	0x06
#define MAX77705_MUIC_SWITCH_MASK		0x3f
#define MAX77705_MUIC_COM_OPEN			0x00
#define MAX77705_MUIC_COM_USB_AP		0x09

#define MAX77705_MAILBOX_POLL_RETRIES		100

struct max77705_usbc {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock; /* Serializes mailbox opcodes and IRQ servicing */
	struct typec_port *port;
	struct typec_partner *partner;
	bool attached;
};

static const struct regmap_config max77705_usbc_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x71,
	.cache_type = REGCACHE_NONE,
};

static int max77705_usbc_mailbox(struct max77705_usbc *usbc, u8 opcode,
				 const u8 *arg, u8 *result)
{
	u8 tx[2] = { opcode, arg ? *arg : 0 };
	u8 rx[2] = { 0, 0 };
	unsigned int uic_int;
	int ret, i;

	lockdep_assert_held(&usbc->lock);

	/* Clear any stale read-to-clear APCmdResI bit before issuing opcode. */
	ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT, &uic_int);
	if (ret)
		return ret;

	ret = regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_OPCODE_WRITE,
				tx, arg ? 2 : 1);
	if (ret)
		return ret;

	ret = regmap_write(usbc->regmap, MAX77705_USBC_REG_OPCODE_WRITE_END, 0x00);
	if (ret)
		return ret;

	for (i = 0; i < MAX77705_MAILBOX_POLL_RETRIES; i++) {
		usleep_range(1000, 1500);
		ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT, &uic_int);
		if (ret)
			return ret;
		if (!(uic_int & MAX77705_UIC_INT_APCMDRESI))
			continue;

		ret = regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_OPCODE_READ,
				       rx, sizeof(rx));
		if (ret)
			return ret;

		if (rx[0] == opcode) {
			if (result)
				*result = rx[1];
			return 0;
		}
		dev_warn(usbc->dev, "mailbox opcode 0x%02x got unexpected rsp 0x%02x\n",
			 opcode, rx[0]);
	}

	dev_err(usbc->dev, "mailbox opcode 0x%02x timed out\n", opcode);
	return -ETIMEDOUT;
}

static void max77705_usbc_update_typec(struct max77705_usbc *usbc, u8 cc0)
{
	enum typec_orientation orientation = TYPEC_ORIENTATION_NONE;
	u8 pin = FIELD_GET(MAX77705_CC0_PIN_MASK, cc0);
	u8 stat = FIELD_GET(MAX77705_CC0_STAT_MASK, cc0);
	bool connected = (stat == MAX77705_CC0_STAT_SINK ||
			  stat == MAX77705_CC0_STAT_SOURCE);

	if (!usbc->port)
		return;

	if (pin == MAX77705_CC0_PIN_CC1)
		orientation = TYPEC_ORIENTATION_NORMAL;
	else if (pin == MAX77705_CC0_PIN_CC2)
		orientation = TYPEC_ORIENTATION_REVERSE;

	typec_set_orientation(usbc->port, orientation);

	if (connected && !usbc->attached) {
		struct typec_partner_desc desc = { };

		typec_set_data_role(usbc->port,
				    stat == MAX77705_CC0_STAT_SOURCE ?
				    TYPEC_HOST : TYPEC_DEVICE);
		typec_set_pwr_role(usbc->port,
				   stat == MAX77705_CC0_STAT_SOURCE ?
				   TYPEC_SOURCE : TYPEC_SINK);
		usbc->partner = typec_register_partner(usbc->port, &desc);
		if (IS_ERR(usbc->partner)) {
			dev_warn(usbc->dev, "failed to register Type-C partner: %ld\n",
				 PTR_ERR(usbc->partner));
			usbc->partner = NULL;
		} else {
			usbc->attached = true;
		}
	} else if (!connected && usbc->attached) {
		typec_unregister_partner(usbc->partner);
		usbc->partner = NULL;
		usbc->attached = false;
	}
}

static int max77705_usbc_sync_state(struct max77705_usbc *usbc, const char *reason,
				    bool force_write)
{
	u8 status[8];
	u8 bc, cc0, cc1;
	u8 chgtyp;
	u8 before = 0xff, after = 0xff, target;
	bool vbus, fault, want_usb;
	int ret;

	lockdep_assert_held(&usbc->lock);

	ret = regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_STATUS1,
			       status, sizeof(status));
	if (ret)
		return ret;

	bc = status[2];
	cc0 = status[4];
	cc1 = status[5];
	vbus = !!(bc & MAX77705_BC_STATUS_VBUS_DET);
	chgtyp = FIELD_GET(MAX77705_BC_STATUS_CHGTYP_MASK, bc);
	fault = !!(cc1 & MAX77705_CC1_FAULT_MASK);

	max77705_usbc_update_typec(usbc, cc0);

	want_usb = !fault && vbus &&
		   (chgtyp == MAX77705_CHGTYP_SDP || chgtyp == MAX77705_CHGTYP_CDP);
	target = want_usb ? MAX77705_MUIC_COM_USB_AP : MAX77705_MUIC_COM_OPEN;

	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_READ, NULL, &before);
	if (ret)
		return ret;
	after = before;

	if (fault) {
		dev_warn(usbc->dev, "%s: CC/SBU fault detected (CC1=0x%02x), keeping USB path open\n",
			 reason, cc1);
	}

	if (force_write || (before & MAX77705_MUIC_SWITCH_MASK) != target) {
		ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_WRITE,
					    &target, NULL);
		if (ret)
			return ret;
		ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_READ,
					    NULL, &after);
		if (ret)
			return ret;
	}

	dev_info(usbc->dev,
		 "%s: U1=0x%02x BC=0x%02x(vbus=%u chgtyp=%u) CC0=0x%02x CC1=0x%02x MUIC_CTRL1 0x%02x->0x%02x (target=0x%02x)\n",
		 reason, status[0], bc, vbus, chgtyp, cc0, cc1, before, after, target);

	return 0;
}

static irqreturn_t max77705_usbc_irq(int irq, void *data)
{
	struct max77705_usbc *usbc = data;
	u8 ints[4];
	int ret;

	mutex_lock(&usbc->lock);
	ret = regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT,
			       ints, sizeof(ints));
	if (ret) {
		dev_err(usbc->dev, "failed to read USBC IRQ regs: %d\n", ret);
		mutex_unlock(&usbc->lock);
		return IRQ_HANDLED;
	}

	dev_dbg(usbc->dev, "irq UIC=0x%02x CC=0x%02x PD=0x%02x VDM=0x%02x\n",
		ints[0], ints[1], ints[2], ints[3]);

	if ((ints[0] & (MAX77705_UIC_INT_VBUS_DET | MAX77705_UIC_INT_CHGTYP)) ||
	    (ints[1] & (MAX77705_CC_INT_PIN_STAT | MAX77705_CC_INT_STAT)))
		max77705_usbc_sync_state(usbc, "irq", false);

	mutex_unlock(&usbc->lock);
	return IRQ_HANDLED;
}

static int max77705_usbc_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct max77705_usbc *usbc;
	struct typec_capability cap = { };
	u8 masks[4] = { 0xff, 0xff, 0xff, 0xff };
	u8 ints[4];
	unsigned int hw_rev, fw_rev, fw_minor;
	int ret;

	usbc = devm_kzalloc(dev, sizeof(*usbc), GFP_KERNEL);
	if (!usbc)
		return -ENOMEM;

	usbc->dev = dev;
	mutex_init(&usbc->lock);
	i2c_set_clientdata(i2c, usbc);

	usbc->regmap = devm_regmap_init_i2c(i2c, &max77705_usbc_regmap_config);
	if (IS_ERR(usbc->regmap))
		return dev_err_probe(dev, PTR_ERR(usbc->regmap), "failed to init regmap\n");

	ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_HW_REV, &hw_rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read HW rev\n");
	ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_FW_REV, &fw_rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read FW rev\n");
	ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_FW_MINOR, &fw_minor);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read FW minor\n");

	if (fw_rev == 0x00 || fw_rev == 0xff)
		return dev_err_probe(dev, -ENODEV, "invalid USBC FW rev 0x%02x\n", fw_rev);

	dev_info(dev, "MAX77705 USBC HW=0x%02x FW=%02x.%02x PID=%u\n",
		 hw_rev, fw_rev, fw_minor & 0x07, fw_minor >> 3);

	cap.type = TYPEC_PORT_SNK;
	cap.data = TYPEC_PORT_UFP;
	cap.revision = 0x0120;
	cap.pd_revision = 0x0300;
	cap.orientation_aware = true;
	cap.fwnode = dev_fwnode(dev);

	usbc->port = typec_register_port(dev, &cap);
	if (IS_ERR(usbc->port))
		return dev_err_probe(dev, PTR_ERR(usbc->port),
				     "failed to register Type-C port\n");

	/* Mask all USBC interrupts and clear stale pending bits before IRQ setup. */
	mutex_lock(&usbc->lock);
	regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M,
			  masks, sizeof(masks));
	regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT,
			 ints, sizeof(ints));

	/* Always write target MUIC path at boot rather than trusting inherited route. */
	ret = max77705_usbc_sync_state(usbc, "boot", true);
	mutex_unlock(&usbc->lock);
	if (ret) {
		dev_err(dev, "initial USBC sync failed: %d\n", ret);
		goto err_unreg;
	}

	if (i2c->irq > 0) {
		ret = devm_request_threaded_irq(dev, i2c->irq, NULL,
						max77705_usbc_irq,
						IRQF_ONESHOT, dev_name(dev), usbc);
		if (ret) {
			dev_err(dev, "failed to request IRQ %d: %d\n", i2c->irq, ret);
			goto err_unreg;
		}

		/* Unmask only VBUS/ChgTyp and CC attach/orientation events. */
		masks[0] = ~(MAX77705_UIC_INT_VBUS_DET | MAX77705_UIC_INT_CHGTYP);
		masks[1] = ~(MAX77705_CC_INT_PIN_STAT | MAX77705_CC_INT_STAT);
		masks[2] = 0xff;
		masks[3] = 0xff;
		mutex_lock(&usbc->lock);
		regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M,
				  masks, sizeof(masks));
		mutex_unlock(&usbc->lock);
	}

	return 0;

err_unreg:
	if (usbc->partner)
		typec_unregister_partner(usbc->partner);
	typec_unregister_port(usbc->port);
	return ret;
}

static void max77705_usbc_remove(struct i2c_client *i2c)
{
	struct max77705_usbc *usbc = i2c_get_clientdata(i2c);
	u8 masks[4] = { 0xff, 0xff, 0xff, 0xff };

	mutex_lock(&usbc->lock);
	regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M,
			  masks, sizeof(masks));
	mutex_unlock(&usbc->lock);

	if (usbc->partner)
		typec_unregister_partner(usbc->partner);
	typec_unregister_port(usbc->port);
}

static const struct of_device_id max77705_usbc_of_match[] = {
	{ .compatible = "maxim,max77705-usbc" },
	{ }
};
MODULE_DEVICE_TABLE(of, max77705_usbc_of_match);

static struct i2c_driver max77705_usbc_driver = {
	.driver = {
		.name = "max77705-usbc",
		.of_match_table = max77705_usbc_of_match,
	},
	.probe = max77705_usbc_probe,
	.remove = max77705_usbc_remove,
};
module_i2c_driver(max77705_usbc_driver);

MODULE_DESCRIPTION("Maxim MAX77705 USB Type-C / MUIC driver");
MODULE_LICENSE("GPL");
