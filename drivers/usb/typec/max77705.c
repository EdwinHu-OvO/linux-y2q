// SPDX-License-Identifier: GPL-2.0-only
/*
 * Maxim MAX77705 USB Type-C / MUIC controller driver.
 *
 * Manages the MAX77705 USBC mailbox at I2C 0x25 for:
 *  - Type-C DRP detection and Source/Sink policy arming (without FW/OTP updates)
 *  - MUIC USB2 D+/D- analog switch routing (Device SDP/CDP and Host/OTG paths)
 *  - Standard Linux Type-C port/partner reporting and orientation switching
 *  - USB role switching (Host / Device / None) including PD DR_SWAP (DFP while Sink)
 *  - Consumer control of an external/charger OTG 5V VBUS regulator with fault gating
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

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

#define MAX77705_PD_INT_PS_RDY			BIT(6)
#define MAX77705_PD_INT_DATAROLE		BIT(5)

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
#define MAX77705_CC0_ISTAT_MASK			GENMASK(5, 4)
#define MAX77705_CC0_ISTAT_500MA		1
#define MAX77705_CC0_ISTAT_1_5A			2
#define MAX77705_CC0_ISTAT_3_0A			3
#define MAX77705_CC0_STAT_MASK			GENMASK(2, 0)
#define MAX77705_CC0_STAT_NONE			0
#define MAX77705_CC0_STAT_SINK			1
#define MAX77705_CC0_STAT_SOURCE		2

#define MAX77705_CC1_FAULT_MASK			(GENMASK(7, 6) | BIT(1))

#define MAX77705_PD1_DATAROLE			BIT(7)
#define MAX77705_PD1_PSRDY			BIT(4)

#define MAX77705_OPCODE_MUIC_CTRL1_READ		0x05
#define MAX77705_OPCODE_MUIC_CTRL1_WRITE	0x06
#define MAX77705_OPCODE_CC_CTRL1_READ		0x0b
#define MAX77705_OPCODE_CC_CTRL1_WRITE		0x0c
#define MAX77705_OPCODE_SET_AUTO_VBUS		0x54
#define MAX77705_OPCODE_SET_SOURCE_POLICY	0x55
#define MAX77705_OPCODE_SET_SINK_ONLY		0x5e

#define MAX77705_CC_CTRL1_DRP_BITS		(BIT(4) | BIT(3) | BIT(0))
#define MAX77705_SOURCE_POLICY_OFF		0x00
#define MAX77705_SOURCE_POLICY_SRCCAP_ONLY	0x01

#define MAX77705_MUIC_SWITCH_MASK		0x3f
#define MAX77705_MUIC_COM_OPEN			0x3f
#define MAX77705_MUIC_COM_USB_AP		0x09

#define MAX77705_MAILBOX_POLL_RETRIES		100

struct max77705_usbc {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock; /* Serializes mailbox opcodes, VBUS, role and IRQs */
	struct fwnode_handle *connector;
	struct typec_port *port;
	struct typec_partner *partner;
	struct usb_role_switch *role_sw;
	struct regulator *vbus;
	struct notifier_block vbus_nb;
	struct work_struct ocp_work;
	enum usb_role current_role;
	enum typec_orientation orientation;
	bool attached;
	bool vbus_enabled;
	bool vbus_fault;
	bool pd_datarole_seen;
	bool last_vbus_det;
	bool cc_ctrl1_saved;
	bool source_policy_owned;
	u8 saved_cc_ctrl1;
	u8 pending_uic_int;
};

static const struct regmap_config max77705_usbc_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x71,
	.cache_type = REGCACHE_NONE,
};

static const char *max77705_role_name(enum usb_role role)
{
	switch (role) {
	case USB_ROLE_HOST:
		return "host";
	case USB_ROLE_DEVICE:
		return "device";
	default:
		return "none";
	}
}

static int max77705_usbc_read_uic_int(struct max77705_usbc *usbc, unsigned int *val)
{
	int ret;

	lockdep_assert_held(&usbc->lock);

	ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT, val);
	if (!ret)
		usbc->pending_uic_int |= (*val & ~MAX77705_UIC_INT_APCMDRESI);

	return ret;
}

static int max77705_usbc_mailbox(struct max77705_usbc *usbc, u8 opcode,
				 const u8 *arg, u8 *result)
{
	u8 tx[2] = { opcode, arg ? *arg : 0 };
	u8 rx[2] = { 0, 0 };
	unsigned int uic_int;
	int ret, i;

	lockdep_assert_held(&usbc->lock);

	/* Clear any stale read-to-clear APCmdResI bit while preserving other UIC bits. */
	ret = max77705_usbc_read_uic_int(usbc, &uic_int);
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
		ret = max77705_usbc_read_uic_int(usbc, &uic_int);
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

static int max77705_usbc_set_vbus_locked(struct max77705_usbc *usbc, bool enable)
{
	int ret;

	lockdep_assert_held(&usbc->lock);

	if (!usbc->vbus)
		return 0;

	if (enable == usbc->vbus_enabled)
		return 0;

	if (enable) {
		ret = regulator_enable(usbc->vbus);
		if (ret) {
			dev_warn(usbc->dev, "failed to enable OTG VBUS boost: %d\n", ret);
			return ret;
		}
		usbc->vbus_enabled = true;
	} else {
		ret = regulator_disable(usbc->vbus);
		if (ret)
			dev_warn(usbc->dev, "failed to disable OTG VBUS boost: %d\n", ret);
		usbc->vbus_enabled = false;
	}

	return 0;
}

static int max77705_usbc_set_role_locked(struct max77705_usbc *usbc, enum usb_role role)
{
	int ret;

	lockdep_assert_held(&usbc->lock);

	if (!usbc->role_sw || role == usbc->current_role)
		return 0;

	ret = usb_role_switch_set_role(usbc->role_sw, role);
	if (ret) {
		dev_err(usbc->dev, "failed to set USB role %s: %d\n",
			max77705_role_name(role), ret);
		return ret;
	}

	usbc->current_role = role;
	return 0;
}

static int max77705_usbc_arm_drp_locked(struct max77705_usbc *usbc)
{
	u8 val, cc_ctrl1 = 0, actual = 0, src_rsp = 0xff;
	int ret;

	lockdep_assert_held(&usbc->lock);

	/* AP owns VBUS boost policy; disable autonomous VBUS control. */
	val = 0x00;
	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_SET_AUTO_VBUS, &val, NULL);
	if (ret)
		return ret;

	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_CC_CTRL1_READ, NULL, &cc_ctrl1);
	if (ret)
		return ret;

	if (!usbc->cc_ctrl1_saved) {
		usbc->saved_cc_ctrl1 = cc_ctrl1;
		usbc->cc_ctrl1_saved = true;
	}

	val = cc_ctrl1 | MAX77705_CC_CTRL1_DRP_BITS;
	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_CC_CTRL1_WRITE, &val, NULL);
	if (ret)
		return ret;

	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_CC_CTRL1_READ, NULL, &actual);
	if (ret)
		return ret;
	if ((actual & 0x7f) != (val & 0x7f)) {
		dev_err(usbc->dev, "CC_CTRL1 verify failed: wrote 0x%02x read 0x%02x\n",
			val, actual);
		return -EIO;
	}

	/* Release XBL's Sink-only CC policy. */
	val = 0x00;
	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_SET_SINK_ONLY, &val, NULL);
	if (ret)
		return ret;

	/* Enable Source-capabilities policy (SRCCAP only; keep VDM disabled). */
	val = MAX77705_SOURCE_POLICY_SRCCAP_ONLY;
	usbc->source_policy_owned = true;
	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_SET_SOURCE_POLICY, &val, &src_rsp);
	if (ret)
		return ret;

	dev_info(usbc->dev,
		 "DRP armed: CC_CTRL1 0x%02x->0x%02x, sink_only=0, src_policy=0x%02x (rsp=0x%02x)\n",
		 cc_ctrl1, actual, val, src_rsp);
	return 0;
}

static void max77705_usbc_disarm_drp_locked(struct max77705_usbc *usbc)
{
	u8 val;

	lockdep_assert_held(&usbc->lock);

	if (usbc->source_policy_owned) {
		val = MAX77705_SOURCE_POLICY_OFF;
		if (!max77705_usbc_mailbox(usbc, MAX77705_OPCODE_SET_SOURCE_POLICY,
					   &val, NULL))
			usbc->source_policy_owned = false;
	}

	if (usbc->cc_ctrl1_saved) {
		val = usbc->saved_cc_ctrl1;
		if (!max77705_usbc_mailbox(usbc, MAX77705_OPCODE_CC_CTRL1_WRITE,
					   &val, NULL))
			usbc->cc_ctrl1_saved = false;
	}
}

static enum typec_pwr_opmode max77705_usbc_pwr_opmode(u8 cc0, bool pd_psrdy)
{
	if (pd_psrdy)
		return TYPEC_PWR_MODE_PD;

	switch (FIELD_GET(MAX77705_CC0_ISTAT_MASK, cc0)) {
	case MAX77705_CC0_ISTAT_1_5A:
		return TYPEC_PWR_MODE_1_5A;
	case MAX77705_CC0_ISTAT_3_0A:
		return TYPEC_PWR_MODE_3_0A;
	default:
		return TYPEC_PWR_MODE_USB;
	}
}

static void max77705_usbc_update_typec(struct max77705_usbc *usbc, u8 cc0,
				       enum usb_role usb_role, bool pd_psrdy)
{
	enum typec_orientation orientation = TYPEC_ORIENTATION_NONE;
	enum typec_role pwr_role;
	enum typec_data_role data_role;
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

	if (orientation != usbc->orientation) {
		typec_set_orientation(usbc->port, orientation);
		usbc->orientation = orientation;
	}

	if (connected) {
		pwr_role = (stat == MAX77705_CC0_STAT_SOURCE) ? TYPEC_SOURCE : TYPEC_SINK;
		data_role = (usb_role == USB_ROLE_HOST) ? TYPEC_HOST : TYPEC_DEVICE;

		typec_set_pwr_role(usbc->port, pwr_role);
		typec_set_data_role(usbc->port, data_role);
		typec_set_pwr_opmode(usbc->port, max77705_usbc_pwr_opmode(cc0, pd_psrdy));

		if (!usbc->attached) {
			struct typec_partner_desc desc = {
				.usb_pd = pd_psrdy,
			};

			usbc->partner = typec_register_partner(usbc->port, &desc);
			if (IS_ERR(usbc->partner)) {
				dev_warn(usbc->dev, "failed to register Type-C partner: %ld\n",
					 PTR_ERR(usbc->partner));
				usbc->partner = NULL;
			} else {
				usbc->attached = true;
			}
		} else if (usbc->partner && pd_psrdy) {
			typec_partner_set_pd_revision(usbc->partner, 0x0300);
		}
	} else if (usbc->attached) {
		typec_unregister_partner(usbc->partner);
		usbc->partner = NULL;
		usbc->attached = false;
		typec_set_pwr_opmode(usbc->port, TYPEC_PWR_MODE_USB);
		typec_set_pwr_role(usbc->port, TYPEC_SINK);
		typec_set_data_role(usbc->port, TYPEC_DEVICE);
	}
}

static int max77705_usbc_sync_state(struct max77705_usbc *usbc, const char *reason,
				    bool force_write)
{
	u8 status[8];
	u8 bc, cc0, cc1, pd0, pd1;
	u8 chgtyp, cc_stat;
	u8 before = 0xff, after = 0xff, target;
	enum usb_role target_role = USB_ROLE_NONE;
	bool vbus_det, fault, pd_dfp, pd_psrdy;
	bool want_vbus = false, want_muic_usb = false;
	bool vbus_rising, role_changed;
	int ret;

	lockdep_assert_held(&usbc->lock);

	ret = regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_STATUS1,
			       status, sizeof(status));
	if (ret)
		return ret;

	bc = status[2];
	cc0 = status[4];
	cc1 = status[5];
	pd0 = status[6];
	pd1 = status[7];

	vbus_det = !!(bc & MAX77705_BC_STATUS_VBUS_DET);
	chgtyp = FIELD_GET(MAX77705_BC_STATUS_CHGTYP_MASK, bc);
	cc_stat = FIELD_GET(MAX77705_CC0_STAT_MASK, cc0);
	fault = !!(cc1 & MAX77705_CC1_FAULT_MASK);
	pd_dfp = !!(pd1 & MAX77705_PD1_DATAROLE);
	pd_psrdy = !!(pd1 & MAX77705_PD1_PSRDY);

	if (cc_stat == MAX77705_CC0_STAT_NONE) {
		usbc->vbus_fault = false;
		usbc->pd_datarole_seen = false;
	}

	/*
	 * Separate power role from data role:
	 * - CC Source without fault -> source 5V OTG VBUS + Host data role.
	 * - CC Sink + PD DR_SWAP to DFP -> keep OTG VBUS OFF (charge safely)
	 *   while switching USB data role to Host (e.g. PD-powered docks).
	 * - CC Sink + UFP + SDP/CDP -> keep OTG VBUS OFF + Device data role.
	 */
	if (fault || usbc->vbus_fault || cc_stat == MAX77705_CC0_STAT_NONE) {
		want_vbus = false;
		target_role = USB_ROLE_NONE;
		want_muic_usb = false;
	} else if (cc_stat == MAX77705_CC0_STAT_SOURCE) {
		want_vbus = true;
		target_role = USB_ROLE_HOST;
		want_muic_usb = true;
	} else if (cc_stat == MAX77705_CC0_STAT_SINK) {
		want_vbus = false;
		if (usbc->role_sw && pd_dfp && (pd_psrdy || usbc->pd_datarole_seen)) {
			target_role = USB_ROLE_HOST;
			want_muic_usb = true;
		} else if (vbus_det &&
			   (chgtyp == MAX77705_CHGTYP_SDP ||
			    chgtyp == MAX77705_CHGTYP_CDP)) {
			target_role = USB_ROLE_DEVICE;
			want_muic_usb = true;
		} else {
			target_role = USB_ROLE_NONE;
			want_muic_usb = false;
		}
	}

	/* Safety first: disable OTG VBUS immediately if no longer Sourcing. */
	if (!want_vbus)
		max77705_usbc_set_vbus_locked(usbc, false);
	else {
		ret = max77705_usbc_set_vbus_locked(usbc, true);
		if (ret && usbc->vbus) {
			/* Refused boost (e.g. external input active): do not route Host. */
			target_role = USB_ROLE_NONE;
			want_muic_usb = false;
		}
	}

	if (fault)
		dev_warn(usbc->dev, "%s: CC/SBU fault (CC1=0x%02x), isolating USB path\n",
			 reason, cc1);

	/* Update Type-C orientation before switching USB data role/xHCI. */
	max77705_usbc_update_typec(usbc, cc0, target_role, pd_psrdy);

	vbus_rising = !usbc->last_vbus_det && vbus_det;
	role_changed = (target_role != usbc->current_role);
	usbc->last_vbus_det = vbus_det;

	target = want_muic_usb ? MAX77705_MUIC_COM_USB_AP : MAX77705_MUIC_COM_OPEN;

	/* On detach/fault, disconnect MUIC and controller before returning. */
	if (target_role == USB_ROLE_NONE)
		max77705_usbc_set_role_locked(usbc, USB_ROLE_NONE);

	ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_READ, NULL, &before);
	if (ret)
		return ret;
	after = before;

	/*
	 * MAX77705 CC firmware can reset MUIC_CTRL1 during OTG attach and as
	 * VBUS rises; force-verify COM_USB_AP on role changes and VBUS rise.
	 */
	if (force_write || role_changed ||
	    (want_muic_usb && target_role == USB_ROLE_HOST && vbus_rising) ||
	    (before & MAX77705_MUIC_SWITCH_MASK) != target) {
		ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_WRITE,
					    &target, NULL);
		if (ret)
			return ret;
		ret = max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_READ,
					    NULL, &after);
		if (ret)
			return ret;
	}

	if (target_role != USB_ROLE_NONE)
		max77705_usbc_set_role_locked(usbc, target_role);

	dev_info(usbc->dev,
		 "%s: BC=0x%02x(vbus=%u chg=%u) CC0=0x%02x CC1=0x%02x PD=%02x/%02x role=%s vbus_en=%u MUIC 0x%02x->0x%02x\n",
		 reason, bc, vbus_det, chgtyp, cc0, cc1, pd0, pd1,
		 max77705_role_name(usbc->current_role), usbc->vbus_enabled,
		 before, after);

	return 0;
}

static void max77705_usbc_ocp_work(struct work_struct *work)
{
	struct max77705_usbc *usbc = container_of(work, struct max77705_usbc, ocp_work);

	mutex_lock(&usbc->lock);
	dev_err(usbc->dev, "OTG VBUS overcurrent event; isolating Host until detach\n");
	usbc->vbus_fault = true;
	max77705_usbc_sync_state(usbc, "ocp", true);
	mutex_unlock(&usbc->lock);
}

static int max77705_usbc_vbus_notify(struct notifier_block *nb,
				     unsigned long event, void *data)
{
	struct max77705_usbc *usbc = container_of(nb, struct max77705_usbc, vbus_nb);

	if (event & REGULATOR_EVENT_OVER_CURRENT)
		schedule_work(&usbc->ocp_work);

	return NOTIFY_OK;
}

static irqreturn_t max77705_usbc_irq(int irq, void *data)
{
	struct max77705_usbc *usbc = data;
	u8 ints[4];
	u8 uic_bits;
	bool need_sync;
	int ret, pass;

	mutex_lock(&usbc->lock);
	for (pass = 0; pass < 2; pass++) {
		if (pass == 0) {
			ret = regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT,
					       ints, sizeof(ints));
			if (ret) {
				dev_err(usbc->dev, "failed to read USBC IRQ regs: %d\n", ret);
				break;
			}
			uic_bits = ints[0] | usbc->pending_uic_int;
			usbc->pending_uic_int = 0;

			dev_dbg(usbc->dev, "irq UIC=0x%02x CC=0x%02x PD=0x%02x VDM=0x%02x\n",
				uic_bits, ints[1], ints[2], ints[3]);

			if (ints[2] & MAX77705_PD_INT_DATAROLE)
				usbc->pd_datarole_seen = true;

			need_sync = !!(uic_bits & (MAX77705_UIC_INT_VBUS_DET |
						   MAX77705_UIC_INT_CHGTYP)) ||
				    !!(ints[1] & (MAX77705_CC_INT_PIN_STAT |
						  MAX77705_CC_INT_STAT)) ||
				    !!(ints[2] & (MAX77705_PD_INT_DATAROLE |
						  MAX77705_PD_INT_PS_RDY));
			if (!need_sync)
				break;
			max77705_usbc_sync_state(usbc, "irq", false);
		} else {
			/* Re-sync once if UIC_INT edges arrived during mailbox polling. */
			uic_bits = usbc->pending_uic_int;
			usbc->pending_uic_int = 0;
			if (!(uic_bits & (MAX77705_UIC_INT_VBUS_DET |
					  MAX77705_UIC_INT_CHGTYP)))
				break;
			max77705_usbc_sync_state(usbc, "irq-pending", false);
		}
	}
	mutex_unlock(&usbc->lock);
	return IRQ_HANDLED;
}

static void max77705_usbc_teardown(struct max77705_usbc *usbc)
{
	u8 masks[4] = { 0xff, 0xff, 0xff, 0xff };
	u8 open_sw = MAX77705_MUIC_COM_OPEN;

	cancel_work_sync(&usbc->ocp_work);

	mutex_lock(&usbc->lock);
	regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M,
			  masks, sizeof(masks));
	max77705_usbc_set_vbus_locked(usbc, false);
	max77705_usbc_set_role_locked(usbc, USB_ROLE_NONE);
	max77705_usbc_mailbox(usbc, MAX77705_OPCODE_MUIC_CTRL1_WRITE, &open_sw, NULL);
	max77705_usbc_disarm_drp_locked(usbc);
	mutex_unlock(&usbc->lock);
}

static int max77705_usbc_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct fwnode_handle *connector;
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
	usbc->current_role = USB_ROLE_NONE;
	usbc->orientation = TYPEC_ORIENTATION_NONE;
	mutex_init(&usbc->lock);
	INIT_WORK(&usbc->ocp_work, max77705_usbc_ocp_work);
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

	/* Resolve DT consumer dependencies before touching USBC policy state. */
	connector = device_get_named_child_node(dev, "connector");
	usbc->connector = connector;
	if (connector) {
		usbc->role_sw = fwnode_usb_role_switch_get(connector);
		if (IS_ERR(usbc->role_sw)) {
			ret = PTR_ERR(usbc->role_sw);
			fwnode_handle_put(connector);
			return dev_err_probe(dev, ret, "failed to get USB role switch\n");
		}
	}

	usbc->vbus = devm_regulator_get_optional(dev, "vbus");
	if (IS_ERR(usbc->vbus)) {
		ret = PTR_ERR(usbc->vbus);
		if (ret == -ENODEV) {
			usbc->vbus = NULL;
		} else {
			if (usbc->role_sw)
				usb_role_switch_put(usbc->role_sw);
			fwnode_handle_put(connector);
			return dev_err_probe(dev, ret, "failed to get vbus regulator\n");
		}
	}

	if (usbc->vbus) {
		usbc->vbus_nb.notifier_call = max77705_usbc_vbus_notify;
		ret = devm_regulator_register_notifier(usbc->vbus, &usbc->vbus_nb);
		if (ret) {
			if (usbc->role_sw)
				usb_role_switch_put(usbc->role_sw);
			fwnode_handle_put(connector);
			return dev_err_probe(dev, ret, "failed to register vbus notifier\n");
		}
	}

	cap.type = usbc->role_sw ? TYPEC_PORT_DRP : TYPEC_PORT_SNK;
	cap.data = usbc->role_sw ? TYPEC_PORT_DRD : TYPEC_PORT_UFP;
	cap.prefer_role = TYPEC_SINK;
	cap.revision = 0x0120;
	cap.pd_revision = 0x0300;
	cap.orientation_aware = true;
	cap.fwnode = connector ? connector : dev_fwnode(dev);

	usbc->port = typec_register_port(dev, &cap);
	if (IS_ERR(usbc->port)) {
		ret = PTR_ERR(usbc->port);
		if (usbc->role_sw)
			usb_role_switch_put(usbc->role_sw);
		fwnode_handle_put(connector);
		return dev_err_probe(dev, ret, "failed to register Type-C port\n");
	}

	dev_info(dev, "MAX77705 USBC HW=0x%02x FW=%02x.%02x PID=%u (role_sw=%u vbus=%u)\n",
		 hw_rev, fw_rev, fw_minor & 0x07, fw_minor >> 3,
		 !!usbc->role_sw, !!usbc->vbus);

	/* Mask all USBC interrupts and clear stale pending bits before policy setup. */
	mutex_lock(&usbc->lock);
	regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M,
			  masks, sizeof(masks));
	regmap_bulk_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT,
			 ints, sizeof(ints));
	usbc->pending_uic_int = 0;

	if (usbc->role_sw) {
		ret = max77705_usbc_arm_drp_locked(usbc);
		if (ret)
			dev_warn(dev, "DRP policy setup failed (%d); continuing in Sink-safe mode\n",
				 ret);
	}

	/* Always sync live state and force MUIC/role setup at boot. */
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

		masks[0] = (u8)~(MAX77705_UIC_INT_VBUS_DET | MAX77705_UIC_INT_CHGTYP);
		masks[1] = (u8)~(MAX77705_CC_INT_PIN_STAT | MAX77705_CC_INT_STAT);
		masks[2] = (u8)~(MAX77705_PD_INT_DATAROLE | MAX77705_PD_INT_PS_RDY);
		masks[3] = 0xff;
		mutex_lock(&usbc->lock);
		regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M,
				  masks, sizeof(masks));
		if (usbc->pending_uic_int & (MAX77705_UIC_INT_VBUS_DET |
					     MAX77705_UIC_INT_CHGTYP)) {
			usbc->pending_uic_int = 0;
			max77705_usbc_sync_state(usbc, "boot-pending", false);
		}
		mutex_unlock(&usbc->lock);
	}

	return 0;

err_unreg:
	max77705_usbc_teardown(usbc);
	if (usbc->partner)
		typec_unregister_partner(usbc->partner);
	typec_unregister_port(usbc->port);
	if (usbc->role_sw)
		usb_role_switch_put(usbc->role_sw);
	fwnode_handle_put(usbc->connector);
	return ret;
}

static void max77705_usbc_remove(struct i2c_client *i2c)
{
	struct max77705_usbc *usbc = i2c_get_clientdata(i2c);

	max77705_usbc_teardown(usbc);

	if (usbc->partner)
		typec_unregister_partner(usbc->partner);
	typec_unregister_port(usbc->port);
	if (usbc->role_sw)
		usb_role_switch_put(usbc->role_sw);
	fwnode_handle_put(usbc->connector);
}

static void max77705_usbc_shutdown(struct i2c_client *i2c)
{
	struct max77705_usbc *usbc = i2c_get_clientdata(i2c);

	if (usbc)
		max77705_usbc_teardown(usbc);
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
	.shutdown = max77705_usbc_shutdown,
};
module_i2c_driver(max77705_usbc_driver);

MODULE_DESCRIPTION("Maxim MAX77705 USB Type-C / MUIC controller driver");
MODULE_LICENSE("GPL");
