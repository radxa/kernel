// SPDX-License-Identifier: GPL-2.0
/*
 * Aeonsemi AS21XXxX PHY Driver
 *
 * Author: Christian Marangi <ansuelsmth@gmail.com>
 */

#include <linux/bitfield.h>
#include <linux/firmware.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/regulator/consumer.h>

#define VEND1_GLB_REG_CPU_RESET_ADDR_LO_BASEADDR 0x3
#define VEND1_GLB_REG_CPU_RESET_ADDR_HI_BASEADDR 0x4

#define VEND1_GLB_REG_CPU_CTRL		0xe
#define   VEND1_GLB_CPU_CTRL_MASK	GENMASK(4, 0)
#define   VEND1_GLB_CPU_CTRL_LED_POLARITY_MASK GENMASK(12, 8)
#define   VEND1_GLB_CPU_CTRL_LED_POLARITY(_n) FIELD_PREP(VEND1_GLB_CPU_CTRL_LED_POLARITY_MASK, \
							 BIT(_n))

#define VEND1_FW_START_ADDR		0x100
#define AS22XXX_AN_STATES1		0x8005
#define AS22XXX_AN_STATES1_ARB_MASK	GENMASK(15, 12)
#define AS22XXX_LINK_GOOD		9

#define VEND1_GLB_REG_MDIO_INDIRECT_ADDRCMD 0x101
#define VEND1_GLB_REG_MDIO_INDIRECT_LOAD 0x102

#define VEND1_GLB_REG_MDIO_INDIRECT_STATUS 0x103

#define VEND1_PTP_CLK			0x142
#define   VEND1_PTP_CLK_EN		BIT(6)

/* 5 LED at step of 0x20
 * FE: Fast-Ethernet (10/100)
 * GE: Gigabit-Ethernet (1000)
 * NG: New-Generation (2500/5000/10000)
 */
#define VEND1_LED_REG(_n)		(0x1800 + ((_n) * 0x10))
#define   VEND1_LED_REG_A_EVENT		GENMASK(15, 11)
#define VEND1_LED_CONF			0x1881
#define   VEND1_LED_CONF_SUSTAIN		GENMASK(15, 13)
#define   VEND1_LED_CONFG_BLINK		GENMASK(7, 0)

#define VEND1_SPEED_STATUS		0x4002
#define   VEND1_SPEED_MASK		GENMASK(7, 0)
#define   VEND1_SPEED_10000		FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x3)
#define   VEND1_SPEED_5000		FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x5)
#define   VEND1_SPEED_2500		FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x9)
#define   VEND1_SPEED_1000		FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x10)
#define   VEND1_SPEED_100		FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x20)
#define   VEND1_SPEED_10		FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x0)
#define AS22XXX_VEND1_SPEED_10	FIELD_PREP_CONST(VEND1_SPEED_MASK, 0x40)

#define VEND1_IPC_CMD			0x5801
#define   AEON_IPC_CMD_PARITY		BIT(15)
#define   AEON_IPC_CMD_SIZE		GENMASK(10, 6)
#define   AEON_IPC_CMD_OPCODE		GENMASK(5, 0)

#define IPC_CMD_NOOP			0x0  /* Do nothing */
#define IPC_CMD_INFO			0x1  /* Get Firmware Version */
#define IPC_CMD_SYS_CPU			0x2  /* SYS_CPU */
#define IPC_CMD_BULK_DATA		0xa  /* Pass bulk data in ipc registers. */
#define IPC_CMD_BULK_WRITE		0xc  /* Write bulk data to memory */
#define IPC_CMD_CFG_PARAM		0x1a /* Write config parameters to memory */
#define IPC_CMD_NG_TESTMODE		0x1b /* Set NG test mode and tone */
#define IPC_CMD_TEMP_MON		0x15 /* Temperature monitoring function */
#define IPC_CMD_SET_LED			0x23 /* Set led */
#define IPC_OPCODE_DBGCMD		0x16
#define IPC_OPCODE_POLL			0x17
#define IPC_OPCODE_WBUF			0x18
#define IPC_DBGCMD_DPC			0x8b
#define IPC_DPC_FC_SET			0xd
#define IPC_DBGCMD_SDS			0x96
#define IPC_SDS_RESTART			26

#define VEND1_IPC_STS			0x5802
#define   AEON_IPC_STS_PARITY		BIT(15)
#define   AEON_IPC_STS_SIZE		GENMASK(14, 10)
#define   AEON_IPC_STS_OPCODE		GENMASK(9, 4)
#define   AEON_IPC_STS_STATUS		GENMASK(3, 0)
#define   AEON_IPC_STS_STATUS_RCVD	FIELD_PREP_CONST(AEON_IPC_STS_STATUS, 0x1)
#define   AEON_IPC_STS_STATUS_PROCESS	FIELD_PREP_CONST(AEON_IPC_STS_STATUS, 0x2)
#define   AEON_IPC_STS_STATUS_SUCCESS	FIELD_PREP_CONST(AEON_IPC_STS_STATUS, 0x4)
#define   AEON_IPC_STS_STATUS_ERROR	FIELD_PREP_CONST(AEON_IPC_STS_STATUS, 0x8)
#define   AEON_IPC_STS_STATUS_BUSY	FIELD_PREP_CONST(AEON_IPC_STS_STATUS, 0xe)
#define   AEON_IPC_STS_STATUS_READY	FIELD_PREP_CONST(AEON_IPC_STS_STATUS, 0xf)

#define VEND1_IPC_DATA0			0x5808
#define VEND1_IPC_DATA1			0x5809
#define VEND1_IPC_DATA2			0x580a
#define VEND1_IPC_DATA3			0x580b
#define VEND1_IPC_DATA4			0x580c
#define VEND1_IPC_DATA5			0x580d
#define VEND1_IPC_DATA6			0x580e
#define VEND1_IPC_DATA7			0x580f
#define VEND1_IPC_DATA(_n)		(VEND1_IPC_DATA0 + (_n))

/* Sub command of CMD_INFO */
#define IPC_INFO_VERSION		0x1

/* Sub command of CMD_SYS_CPU */
#define IPC_SYS_CPU_REBOOT		0x3
#define IPC_SYS_CPU_IMAGE_OFST		0x4
#define IPC_SYS_CPU_IMAGE_CHECK		0x5
#define IPC_SYS_CPU_PHY_ENABLE		0x6

/* Sub command of CMD_CFG_PARAM */
#define IPC_CFG_PARAM_DIRECT		0x4

/* CFG DIRECT sub command */
#define IPC_CFG_PARAM_DIRECT_NG_PHYCTRL	0x1
#define IPC_CFG_PARAM_DIRECT_CU_AN	0x2
#define IPC_CFG_CU_AN_RESTART		0xa
#define IPC_CFG_CU_AN_TOP_SPD		0xc

#define AEON_CU_AN_TOP_SPD_10M		BIT(1)
#define AEON_CU_AN_TOP_SPD_100M		BIT(2)
#define AEON_CU_AN_TOP_SPD_1G		BIT(3)
#define AEON_CU_AN_TOP_SPD_2500M		BIT(4)
#define AEON_CU_AN_TOP_SPD_5G		BIT(5)
#define AEON_CU_AN_TOP_SPD_10G		BIT(6)
#define IPC_CFG_PARAM_DIRECT_SDS_PCS	0x3
#define IPC_CFG_PARAM_DIRECT_AUTO_EEE	0x4
#define IPC_CFG_PARAM_DIRECT_SDS_PMA	0x5
#define IPC_CFG_PARAM_DIRECT_DPC_RA	0x6
#define IPC_CFG_PARAM_DIRECT_DPC_PKT_CHK 0x7
#define IPC_CFG_PARAM_DIRECT_DPC_SDS_WAIT_ETH 0x8
#define IPC_CFG_PARAM_DIRECT_WDT	0x9
#define IPC_CFG_PARAM_DIRECT_SDS_RESTART_AN 0x10
#define IPC_CFG_PARAM_DIRECT_TEMP_MON	0x11
#define IPC_CFG_PARAM_DIRECT_WOL	0x12

/* Sub command of CMD_TEMP_MON */
#define IPC_CMD_TEMP_MON_GET		0x4

#define AS21XXX_MDIO_AN_C22		0xffe0

#define PHY_ID_AS21XXX			0x75009410
/* AS21xxx ID Legend
 * AS21x1xxB1
 *     ^ ^^
 *     | |J: Supports SyncE/PTP
 *     | |P: No SyncE/PTP support
 *     | 1: Supports 2nd Serdes
 *     | 2: Not 2nd Serdes support
 *     0: 10G, 5G, 2.5G
 *     5: 5G, 2.5G
 *     2: 2.5G
 */
#define PHY_ID_AS21011JB1		0x75009402
#define PHY_ID_AS21011PB1		0x75009412
#define PHY_ID_AS21010JB1		0x75009422
#define PHY_ID_AS21010PB1		0x75009432
#define PHY_ID_AS21511JB1		0x75009442
#define PHY_ID_AS21511PB1		0x75009452
#define PHY_ID_AS21510JB1		0x75009462
#define PHY_ID_AS21510PB1		0x75009472
#define PHY_ID_AS21210JB1		0x75009482
#define PHY_ID_AS21210PB1		0x75009492
#define PHY_ID_AS22XXX			0x750094a1
#define PHY_VENDOR_AEONSEMI		0x75009400

#define AEON_MAX_LEDS			5
#define AEON_IPC_DELAY			10000
#define AEON_IPC_TIMEOUT		(AEON_IPC_DELAY * 100)
#define AEON_IPC_DATA_NUM_REGISTERS	8
#define AEON_IPC_DATA_MAX		(AEON_IPC_DATA_NUM_REGISTERS * sizeof(u16))

#define AEON_BOOT_ADDR			0x1000
#define AEON_CPU_BOOT_ADDR		0x2000
#define AEON_CPU_CTRL_FW_LOAD		(BIT(4) | BIT(2) | BIT(1) | BIT(0))
#define AEON_CPU_CTRL_FW_START		BIT(0)

/*
 * RESETN_PU in the AS22010 datasheet: the reset must stay asserted for at
 * least 2 ms after the supplies are up.
 */
#define AS22XXX_RESETN_PU_US		2000

static const char * const as22xxx_supply_names[] = {
	"dvdd", "vddio1", "vddio2", "vd18-sebuff", "avddh", "avddl", "xfivdd",
};

#define AS22XXX_NUM_SUPPLIES		ARRAY_SIZE(as22xxx_supply_names)

enum as21xxx_led_event {
	VEND1_LED_REG_A_EVENT_ON_10 = 0x0,
	VEND1_LED_REG_A_EVENT_ON_100,
	VEND1_LED_REG_A_EVENT_ON_1000,
	VEND1_LED_REG_A_EVENT_ON_2500,
	VEND1_LED_REG_A_EVENT_ON_5000,
	VEND1_LED_REG_A_EVENT_ON_10000,
	VEND1_LED_REG_A_EVENT_ON_FE_GE,
	VEND1_LED_REG_A_EVENT_ON_NG,
	VEND1_LED_REG_A_EVENT_ON_FULL_DUPLEX,
	VEND1_LED_REG_A_EVENT_ON_COLLISION,
	VEND1_LED_REG_A_EVENT_BLINK_TX,
	VEND1_LED_REG_A_EVENT_BLINK_RX,
	VEND1_LED_REG_A_EVENT_BLINK_ACT,
	VEND1_LED_REG_A_EVENT_ON_LINK,
	VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_ACT,
	VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_RX,
	VEND1_LED_REG_A_EVENT_ON_FE_GE_BLINK_ACT,
	VEND1_LED_REG_A_EVENT_ON_NG_BLINK_ACT,
	VEND1_LED_REG_A_EVENT_ON_NG_BLINK_FE_GE,
	VEND1_LED_REG_A_EVENT_ON_FD_BLINK_COLLISION,
	VEND1_LED_REG_A_EVENT_ON,
	VEND1_LED_REG_A_EVENT_OFF,
};

struct as21xxx_led_pattern_info {
	unsigned int pattern;
	u16 val;
};

struct as21xxx_priv {
	bool parity_status;
	/* Protect concurrent IPC access */
	struct mutex ipc_lock;
	unsigned long led_mask;
	u16 led_events[AEON_MAX_LEDS];
	u16 led_polarity;
	bool copper_enabled;
	bool leds_configured;
	struct regulator_bulk_data supplies[AS22XXX_NUM_SUPPLIES];
	unsigned int num_supplies;
	/* Serialize powering the PHY off and on */
	struct mutex power_lock;
	bool supplies_off;
};

static struct as21xxx_led_pattern_info as21xxx_led_supported_pattern[] = {
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10),
		.val = VEND1_LED_REG_A_EVENT_ON_10
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_100),
		.val = VEND1_LED_REG_A_EVENT_ON_100
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_1000),
		.val = VEND1_LED_REG_A_EVENT_ON_1000
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_2500),
		.val = VEND1_LED_REG_A_EVENT_ON_2500
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_5000),
		.val = VEND1_LED_REG_A_EVENT_ON_5000
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10000),
		.val = VEND1_LED_REG_A_EVENT_ON_10000
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK),
		.val = VEND1_LED_REG_A_EVENT_ON_LINK
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10) |
			   BIT(TRIGGER_NETDEV_LINK_100) |
			   BIT(TRIGGER_NETDEV_LINK_1000),
		.val = VEND1_LED_REG_A_EVENT_ON_FE_GE
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_2500) |
			   BIT(TRIGGER_NETDEV_LINK_5000) |
			   BIT(TRIGGER_NETDEV_LINK_10000),
		.val = VEND1_LED_REG_A_EVENT_ON_NG
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_FULL_DUPLEX),
		.val = VEND1_LED_REG_A_EVENT_ON_FULL_DUPLEX
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_TX),
		.val = VEND1_LED_REG_A_EVENT_BLINK_TX
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_RX),
		.val = VEND1_LED_REG_A_EVENT_BLINK_RX
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_TX) |
			   BIT(TRIGGER_NETDEV_RX),
		.val = VEND1_LED_REG_A_EVENT_BLINK_ACT
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10) |
			   BIT(TRIGGER_NETDEV_LINK_100) |
			   BIT(TRIGGER_NETDEV_LINK_1000) |
			   BIT(TRIGGER_NETDEV_LINK_2500) |
			   BIT(TRIGGER_NETDEV_LINK_5000) |
			   BIT(TRIGGER_NETDEV_LINK_10000),
		.val = VEND1_LED_REG_A_EVENT_ON_LINK
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10) |
			   BIT(TRIGGER_NETDEV_LINK_100) |
			   BIT(TRIGGER_NETDEV_LINK_1000) |
			   BIT(TRIGGER_NETDEV_LINK_2500) |
			   BIT(TRIGGER_NETDEV_LINK_5000) |
			   BIT(TRIGGER_NETDEV_LINK_10000) |
			   BIT(TRIGGER_NETDEV_TX) |
			   BIT(TRIGGER_NETDEV_RX),
		.val = VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_ACT
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10) |
			   BIT(TRIGGER_NETDEV_LINK_100) |
			   BIT(TRIGGER_NETDEV_LINK_1000) |
			   BIT(TRIGGER_NETDEV_LINK_2500) |
			   BIT(TRIGGER_NETDEV_LINK_5000) |
			   BIT(TRIGGER_NETDEV_LINK_10000) |
			   BIT(TRIGGER_NETDEV_RX),
		.val = VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_RX
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_10) |
			   BIT(TRIGGER_NETDEV_LINK_100) |
			   BIT(TRIGGER_NETDEV_LINK_1000) |
			   BIT(TRIGGER_NETDEV_TX) |
			   BIT(TRIGGER_NETDEV_RX),
		.val = VEND1_LED_REG_A_EVENT_ON_FE_GE_BLINK_ACT
	},
	{
		.pattern = BIT(TRIGGER_NETDEV_LINK_2500) |
			   BIT(TRIGGER_NETDEV_LINK_5000) |
			   BIT(TRIGGER_NETDEV_LINK_10000) |
			   BIT(TRIGGER_NETDEV_TX) |
			   BIT(TRIGGER_NETDEV_RX),
		.val = VEND1_LED_REG_A_EVENT_ON_NG_BLINK_ACT
	}
};

static int aeon_firmware_boot(struct phy_device *phydev, const u8 *data,
			      size_t size)
{
	int i, ret;
	u16 val;

	ret = phy_modify_mmd(phydev, MDIO_MMD_VEND1, VEND1_GLB_REG_CPU_CTRL,
			     VEND1_GLB_CPU_CTRL_MASK, AEON_CPU_CTRL_FW_LOAD);
	if (ret)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, VEND1_FW_START_ADDR,
			    AEON_BOOT_ADDR);
	if (ret)
		return ret;

	ret = phy_modify_mmd(phydev, MDIO_MMD_VEND1,
			     VEND1_GLB_REG_MDIO_INDIRECT_ADDRCMD,
			     0x3ffc, 0xc000);
	if (ret)
		return ret;

	val = phy_read_mmd(phydev, MDIO_MMD_VEND1,
			   VEND1_GLB_REG_MDIO_INDIRECT_STATUS);
	if (val > 1) {
		phydev_err(phydev, "wrong origin mdio_indirect_status: %x\n", val);
		return -EINVAL;
	}

	/* Firmware is always aligned to u16 */
	for (i = 0; i < size; i += 2) {
		val = data[i + 1] << 8 | data[i];

		ret = phy_write_mmd(phydev, MDIO_MMD_VEND1,
				    VEND1_GLB_REG_MDIO_INDIRECT_LOAD, val);
		if (ret)
			return ret;
	}

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1,
			    VEND1_GLB_REG_CPU_RESET_ADDR_LO_BASEADDR,
			    lower_16_bits(AEON_CPU_BOOT_ADDR));
	if (ret)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1,
			    VEND1_GLB_REG_CPU_RESET_ADDR_HI_BASEADDR,
			    upper_16_bits(AEON_CPU_BOOT_ADDR));
	if (ret)
		return ret;

	return phy_modify_mmd(phydev, MDIO_MMD_VEND1, VEND1_GLB_REG_CPU_CTRL,
			      VEND1_GLB_CPU_CTRL_MASK, AEON_CPU_CTRL_FW_START);
}

static int aeon_firmware_load(struct phy_device *phydev)
{
	struct device *dev = &phydev->mdio.dev;
	const struct firmware *fw;
	const char *fw_name;
	int ret;

	ret = of_property_read_string(dev->of_node, "firmware-name",
				      &fw_name);
	if (ret)
		return ret;

	ret = request_firmware(&fw, fw_name, dev);
	if (ret) {
		phydev_err(phydev, "failed to find FW file %s (%d)\n",
			   fw_name, ret);
		return ret;
	}

	ret = aeon_firmware_boot(phydev, fw->data, fw->size);

	release_firmware(fw);

	return ret;
}

static bool aeon_ipc_ready(u16 val, bool parity_status)
{
	u16 status;

	if (FIELD_GET(AEON_IPC_STS_PARITY, val) != parity_status)
		return false;

	status = val & AEON_IPC_STS_STATUS;

	return status != AEON_IPC_STS_STATUS_RCVD &&
	       status != AEON_IPC_STS_STATUS_PROCESS &&
	       status != AEON_IPC_STS_STATUS_BUSY;
}

static int aeon_ipc_wait_cmd(struct phy_device *phydev, bool parity_status)
{
	u16 val;

	/* Exit condition logic:
	 * - Wait for parity bit equal
	 * - Wait for status success, error OR ready
	 */
	return phy_read_mmd_poll_timeout(phydev, MDIO_MMD_VEND1, VEND1_IPC_STS, val,
					 aeon_ipc_ready(val, parity_status),
					 AEON_IPC_DELAY, AEON_IPC_TIMEOUT, false);
}

static int aeon_ipc_send_cmd(struct phy_device *phydev,
			     struct as21xxx_priv *priv,
			     u16 cmd, u16 *ret_sts)
{
	bool curr_parity;
	int ret;

	/* The IPC sync by using a single parity bit.
	 * Each CMD have alternately this bit set or clear
	 * to understand correct flow and packet order.
	 */
	curr_parity = priv->parity_status;
	if (priv->parity_status)
		cmd |= AEON_IPC_CMD_PARITY;

	/* Always update parity for next packet */
	priv->parity_status = !priv->parity_status;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, VEND1_IPC_CMD, cmd);
	if (ret)
		return ret;

	/* Wait for packet to be processed */
	usleep_range(AEON_IPC_DELAY, AEON_IPC_DELAY + 5000);

	/* With no ret_sts, ignore waiting for packet completion
	 * (ipc parity bit sync)
	 */
	if (!ret_sts)
		return 0;

	ret = aeon_ipc_wait_cmd(phydev, curr_parity);
	if (ret)
		return ret;

	ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_IPC_STS);
	if (ret < 0)
		return ret;

	*ret_sts = ret;
	if ((*ret_sts & AEON_IPC_STS_STATUS) != AEON_IPC_STS_STATUS_SUCCESS)
		return -EINVAL;

	return 0;
}

/* If data is NULL, return 0 or negative error.
 * If data not NULL, return number of Bytes received from IPC or
 * a negative error.
 */
static int aeon_ipc_send_msg_locked(struct phy_device *phydev,
				    u16 opcode, u16 *data, unsigned int data_len,
				    u16 *ret_data)
{
	struct as21xxx_priv *priv = phydev->priv;
	unsigned int ret_size;
	u16 cmd, ret_sts;
	int ret;
	int i;

	/* IPC have a max of 8 register to transfer data,
	 * make sure we never exceed this.
	 */
	if (data_len > AEON_IPC_DATA_MAX)
		return -EINVAL;

	for (i = 0; i < DIV_ROUND_UP(data_len, sizeof(u16)); i++) {
		ret = phy_write_mmd(phydev, MDIO_MMD_VEND1,
				    VEND1_IPC_DATA(i), data[i]);
		if (ret < 0)
			return ret;
	}

	cmd = FIELD_PREP(AEON_IPC_CMD_SIZE, data_len) |
	      FIELD_PREP(AEON_IPC_CMD_OPCODE, opcode);

	ret = aeon_ipc_send_cmd(phydev, priv, cmd, &ret_sts);
	if (ret) {
		phydev_err(phydev, "failed to send ipc msg for %x: %d\n",
			   opcode, ret);
		goto out;
	}

	if (!data)
		goto out;

	if ((ret_sts & AEON_IPC_STS_STATUS) == AEON_IPC_STS_STATUS_ERROR) {
		ret = -EINVAL;
		goto out;
	}

	/* Prevent IPC from stack smashing the kernel.
	 * We can't trust IPC to return a good value and we always
	 * preallocate space for 16 Bytes.
	 */
	ret_size = FIELD_GET(AEON_IPC_STS_SIZE, ret_sts);
	if (ret_size > AEON_IPC_DATA_MAX) {
		ret = -EINVAL;
		goto out;
	}

	/* Read data from IPC data register for ret_size value from IPC */
	for (i = 0; i < DIV_ROUND_UP(ret_size, sizeof(u16)); i++) {
		ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_IPC_DATA(i));
		if (ret < 0)
			goto out;

		ret_data[i] = ret;
	}

	ret = ret_size;

out:
	return ret;
}

static int aeon_ipc_send_msg(struct phy_device *phydev,
			     u16 opcode, u16 *data, unsigned int data_len,
			     u16 *ret_data)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	mutex_lock(&priv->ipc_lock);
	ret = aeon_ipc_send_msg_locked(phydev, opcode, data, data_len, ret_data);
	mutex_unlock(&priv->ipc_lock);

	return ret;
}

static int as22xxx_cfg_poll(struct phy_device *phydev)
{
	int ret;

	ret = aeon_ipc_send_msg_locked(phydev, IPC_OPCODE_POLL, NULL, 0, NULL);
	if (ret < 0)
		return ret;

	return phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_IPC_DATA(0));
}

static int as22xxx_set_byte_cfg(struct phy_device *phydev, u16 section,
				u16 command, u8 value)
{
	u16 hdr[] = { (section << 8) | command, 1, 0 };
	struct as21xxx_priv *priv = phydev->priv;
	u16 payload = value, reply[AEON_IPC_DATA_NUM_REGISTERS];
	int ret, status, cleanup;

	mutex_lock(&priv->ipc_lock);
	ret = aeon_ipc_send_msg_locked(phydev, IPC_OPCODE_DBGCMD, hdr,
				       sizeof(hdr), reply);
	if (ret < 0)
		goto out;
	ret = aeon_ipc_send_msg_locked(phydev, IPC_CMD_NOOP, NULL, 0, NULL);
	if (ret < 0)
		goto out;
	ret = aeon_ipc_send_msg_locked(phydev, IPC_OPCODE_WBUF, &payload,
				       sizeof(u8), reply);
	if (ret < 0)
		goto out;
	ret = aeon_ipc_send_msg_locked(phydev, IPC_CMD_NOOP, NULL, 0, NULL);
	if (ret < 0)
		goto out;

	ret = read_poll_timeout(as22xxx_cfg_poll, status, status,
				1000, AEON_IPC_TIMEOUT, false, phydev);
	if (ret)
		goto out;
	if (status < 0) {
		ret = status;
		goto out;
	}
	ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_IPC_DATA(1));
	if (ret > 0)
		ret = -EIO;
out:
	cleanup = aeon_ipc_send_msg_locked(phydev, IPC_CMD_NOOP, NULL, 0, NULL);
	mutex_unlock(&priv->ipc_lock);

	return ret < 0 ? ret : cleanup;
}

/* Firmware LED modes differ from the hardware signal_map encoding. */
static const u8 as22xxx_led_modes[] = {
	[VEND1_LED_REG_A_EVENT_ON_10] = 0x12,
	[VEND1_LED_REG_A_EVENT_ON_100] = 0x11,
	[VEND1_LED_REG_A_EVENT_ON_1000] = 0x0e,
	[VEND1_LED_REG_A_EVENT_ON_2500] = 0x0d,
	[VEND1_LED_REG_A_EVENT_ON_5000] = 0x0f,
	[VEND1_LED_REG_A_EVENT_ON_10000] = 0x13,
	[VEND1_LED_REG_A_EVENT_ON_FE_GE] = 0x07,
	[VEND1_LED_REG_A_EVENT_ON_NG] = 0x08,
	[VEND1_LED_REG_A_EVENT_ON_FULL_DUPLEX] = 0x09,
	[VEND1_LED_REG_A_EVENT_ON_COLLISION] = 0x0a,
	[VEND1_LED_REG_A_EVENT_BLINK_TX] = 0x0b,
	[VEND1_LED_REG_A_EVENT_BLINK_RX] = 0x0c,
	[VEND1_LED_REG_A_EVENT_BLINK_ACT] = 0x04,
	[VEND1_LED_REG_A_EVENT_ON_LINK] = 0x03,
	[VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_ACT] = 0x05,
	[VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_RX] = 0x10,
	[VEND1_LED_REG_A_EVENT_ON_FE_GE_BLINK_ACT] = 0x02,
	[VEND1_LED_REG_A_EVENT_ON_NG_BLINK_ACT] = 0x01,
	[VEND1_LED_REG_A_EVENT_ON_NG_BLINK_FE_GE] = 0x06,
	[VEND1_LED_REG_A_EVENT_ON_FD_BLINK_COLLISION] = 0x14,
	[VEND1_LED_REG_A_EVENT_ON] = 0x15,
	[VEND1_LED_REG_A_EVENT_OFF] = 0x00,
};

static int as22xxx_leds_restore(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	u16 cfg[AEON_MAX_LEDS + 2] = {};
	u16 expected[AEON_MAX_LEDS];
	unsigned int index;
	bool changed = false;
	int ret;

	/* A powered-off PHY gets its LEDs restored when it is powered up. */
	if (!priv->leds_configured || priv->supplies_off)
		return 0;

	cfg[AEON_MAX_LEDS] =
		FIELD_GET(VEND1_GLB_CPU_CTRL_LED_POLARITY_MASK, priv->led_polarity);
	cfg[AEON_MAX_LEDS + 1] = 3; /* Approximately 4 Hz. */

	for_each_set_bit(index, &priv->led_mask, AEON_MAX_LEDS) {
		u16 event = FIELD_GET(VEND1_LED_REG_A_EVENT, priv->led_events[index]);

		if (!priv->copper_enabled || !phydev->link) {
			event = VEND1_LED_REG_A_EVENT_OFF;
		} else if (event == VEND1_LED_REG_A_EVENT_BLINK_ACT) {
			/* Invert link/activity for visible pulses with idle dark. */
			cfg[AEON_MAX_LEDS] ^= BIT(index);
			event = VEND1_LED_REG_A_EVENT_ON_LINK_BLINK_ACT;
		}

		if (event >= ARRAY_SIZE(as22xxx_led_modes))
			return -EOPNOTSUPP;
		cfg[index] = as22xxx_led_modes[event];
		expected[index] = FIELD_PREP(VEND1_LED_REG_A_EVENT, event);
	}

	ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_GLB_REG_CPU_CTRL);
	if (ret < 0)
		return ret;
	changed = FIELD_GET(VEND1_GLB_CPU_CTRL_LED_POLARITY_MASK, ret) !=
		  cfg[AEON_MAX_LEDS];

	for_each_set_bit(index, &priv->led_mask, AEON_MAX_LEDS) {
		ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_LED_REG(index));
		if (ret < 0)
			return ret;
		changed |= (ret & VEND1_LED_REG_A_EVENT) != expected[index];
	}

	ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_LED_CONF);
	if (ret < 0)
		return ret;
	changed |= FIELD_GET(VEND1_LED_CONFG_BLINK, ret) != 7;
	if (!changed)
		return 0;

	/* Firmware reinitialization can clear LEDs without a sampled link
	 * transition. Check on the existing PHY poll and restore through IPC.
	 */
	ret = aeon_ipc_send_msg(phydev, IPC_CMD_SET_LED, cfg, sizeof(cfg), NULL);
	return ret < 0 ? ret : 0;
}

static int as22xxx_enable_pause(struct phy_device *phydev)
{
	int ret;

	if (phydev->interface != PHY_INTERFACE_MODE_10GBASER)
		return 0;

	ret = as22xxx_set_byte_cfg(phydev, IPC_DBGCMD_DPC, IPC_DPC_FC_SET, 1);
	if (ret)
		return ret;

	/* Firmware latches the MAC-side flow control setting on SDS restart. */
	return as22xxx_set_byte_cfg(phydev, IPC_DBGCMD_SDS, IPC_SDS_RESTART, 0);
}

static int aeon_ipc_noop(struct phy_device *phydev,
			 struct as21xxx_priv *priv, u16 *ret_sts)
{
	u16 cmd;

	cmd = FIELD_PREP(AEON_IPC_CMD_SIZE, 0) |
	      FIELD_PREP(AEON_IPC_CMD_OPCODE, IPC_CMD_NOOP);

	return aeon_ipc_send_cmd(phydev, priv, cmd, ret_sts);
}

/* Logic to sync parity bit with IPC.
 * We send 2 NOP cmd with same partity and we wait for IPC
 * to handle the packet only for the second one. This way
 * we make sure we are sync for every next cmd.
 */
static int aeon_ipc_sync_parity(struct phy_device *phydev,
				struct as21xxx_priv *priv)
{
	u16 ret_sts;
	int ret;

	mutex_lock(&priv->ipc_lock);

	/* Send NOP with no parity */
	aeon_ipc_noop(phydev, priv, NULL);

	/* Reset packet parity */
	priv->parity_status = false;

	/* Send second NOP with no parity */
	ret = aeon_ipc_noop(phydev, priv, &ret_sts);

	mutex_unlock(&priv->ipc_lock);

	/* We expect to return -EINVAL */
	if (ret != -EINVAL)
		return ret;

	if ((ret_sts & AEON_IPC_STS_STATUS) != AEON_IPC_STS_STATUS_READY) {
		phydev_err(phydev, "Invalid IPC status on sync parity: %x\n",
			   ret_sts);
		return -EINVAL;
	}

	return 0;
}

static int aeon_ipc_get_fw_version(struct phy_device *phydev)
{
	u16 ret_data[AEON_IPC_DATA_NUM_REGISTERS], data[1];
	char fw_version[AEON_IPC_DATA_MAX + 1];
	int ret;

	data[0] = IPC_INFO_VERSION;

	ret = aeon_ipc_send_msg(phydev, IPC_CMD_INFO, data,
				sizeof(data), ret_data);
	if (ret < 0)
		return ret;

	/* Make sure FW version is NULL terminated */
	memcpy(fw_version, ret_data, ret);
	fw_version[ret] = '\0';

	phydev_info(phydev, "Firmware Version: %s\n", fw_version);

	return 0;
}

static int aeon_dpc_ra_enable(struct phy_device *phydev)
{
	u16 data[2];

	data[0] = IPC_CFG_PARAM_DIRECT;
	data[1] = IPC_CFG_PARAM_DIRECT_DPC_RA;

	return aeon_ipc_send_msg(phydev, IPC_CMD_CFG_PARAM, data,
				 sizeof(data), NULL);
}

static int as21xxx_probe(struct phy_device *phydev)
{
	struct as21xxx_priv *priv;
	int ret;

	priv = devm_kzalloc(&phydev->mdio.dev,
			    sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	phydev->priv = priv;

	ret = devm_mutex_init(&phydev->mdio.dev,
			      &priv->ipc_lock);
	if (ret)
		return ret;

	ret = aeon_ipc_sync_parity(phydev, priv);
	if (ret)
		return ret;

	ret = aeon_ipc_get_fw_version(phydev);
	if (ret)
		return ret;

	/* Enable PTP clk if not already Enabled */
	ret = phy_set_bits_mmd(phydev, MDIO_MMD_VEND1, VEND1_PTP_CLK,
			       VEND1_PTP_CLK_EN);
	if (ret)
		return ret;

	return aeon_dpc_ra_enable(phydev);
}

static int as21xxx_read_link(struct phy_device *phydev, int *bmcr)
{
	int status;

	/* Normal C22 BMCR report inconsistent data, use
	 * the mapped C22 in C45 to have more consistent link info.
	 */
	*bmcr = phy_read_mmd(phydev, MDIO_MMD_AN,
			     AS21XXX_MDIO_AN_C22 + MII_BMCR);
	if (*bmcr < 0)
		return *bmcr;

	/* Autoneg is being started, therefore disregard current
	 * link status and report link as down.
	 */
	if (*bmcr & BMCR_ANRESTART) {
		phydev->link = 0;
		return 0;
	}

	status = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_STAT1);
	if (status < 0)
		return status;

	phydev->link = !!(status & MDIO_STAT1_LSTATUS);

	return 0;
}

static int as21xxx_read_c22_lpa(struct phy_device *phydev)
{
	int lpagb;

	/* MII_STAT1000 are only filled in the mapped C22
	 * in C45, use that to fill lpagb values and check.
	 */
	lpagb = phy_read_mmd(phydev, MDIO_MMD_AN,
			     AS21XXX_MDIO_AN_C22 + MII_STAT1000);
	if (lpagb < 0)
		return lpagb;

	if (lpagb & LPA_1000MSFAIL) {
		int adv = phy_read_mmd(phydev, MDIO_MMD_AN,
				       AS21XXX_MDIO_AN_C22 + MII_CTRL1000);

		if (adv < 0)
			return adv;

		if (adv & CTL1000_ENABLE_MASTER)
			phydev_err(phydev, "Master/Slave resolution failed, maybe conflicting manual settings?\n");
		else
			phydev_err(phydev, "Master/Slave resolution failed\n");
		return -ENOLINK;
	}

	mii_stat1000_mod_linkmode_lpa_t(phydev->lp_advertising,
					lpagb);

	return 0;
}

static int as21xxx_read_status(struct phy_device *phydev)
{
	int bmcr, old_link = phydev->link;
	int ret;

	ret = as21xxx_read_link(phydev, &bmcr);
	if (ret)
		return ret;

	/* why bother the PHY if nothing can have changed */
	if (phydev->autoneg == AUTONEG_ENABLE && old_link && phydev->link)
		return 0;

	phydev->speed = SPEED_UNKNOWN;
	phydev->duplex = DUPLEX_UNKNOWN;
	phydev->pause = 0;
	phydev->asym_pause = 0;

	if (phydev->autoneg == AUTONEG_ENABLE) {
		ret = genphy_c45_read_lpa(phydev);
		if (ret)
			return ret;

		ret = as21xxx_read_c22_lpa(phydev);
		if (ret)
			return ret;

		phy_resolve_aneg_linkmode(phydev);
	} else {
		int speed;

		linkmode_zero(phydev->lp_advertising);

		speed = phy_read_mmd(phydev, MDIO_MMD_VEND1,
				     VEND1_SPEED_STATUS);
		if (speed < 0)
			return speed;

		switch (speed & VEND1_SPEED_STATUS) {
		case VEND1_SPEED_10000:
			phydev->speed = SPEED_10000;
			phydev->duplex = DUPLEX_FULL;
			break;
		case VEND1_SPEED_5000:
			phydev->speed = SPEED_5000;
			phydev->duplex = DUPLEX_FULL;
			break;
		case VEND1_SPEED_2500:
			phydev->speed = SPEED_2500;
			phydev->duplex = DUPLEX_FULL;
			break;
		case VEND1_SPEED_1000:
			phydev->speed = SPEED_1000;
			if (bmcr & BMCR_FULLDPLX)
				phydev->duplex = DUPLEX_FULL;
			else
				phydev->duplex = DUPLEX_HALF;
			break;
		case VEND1_SPEED_100:
			phydev->speed = SPEED_100;
			phydev->duplex = DUPLEX_FULL;
			break;
		case VEND1_SPEED_10:
			phydev->speed = SPEED_10;
			phydev->duplex = DUPLEX_FULL;
			break;
		default:
			return -EINVAL;
		}
	}

	return 0;
}

static int as22xxx_read_link(struct phy_device *phydev, int *bmcr)
{
	int status = 0;
	bool link_up;

	*bmcr = phy_read_mmd(phydev, MDIO_MMD_AN,
			     AS21XXX_MDIO_AN_C22 + MII_BMCR);
	if (*bmcr < 0)
		return *bmcr;

	if (*bmcr & BMCR_ANRESTART)
		goto done;

	status = phy_read_mmd(phydev, MDIO_MMD_AN, AS22XXX_AN_STATES1);
	if (status < 0)
		return status;

done:
	link_up = FIELD_GET(AS22XXX_AN_STATES1_ARB_MASK, status) ==
		  AS22XXX_LINK_GOOD;
	phydev->link = link_up;
	phydev->autoneg_complete = link_up;

	if (phydev->autoneg == AUTONEG_ENABLE && !phydev->autoneg_complete)
		phydev->link = 0;

	return 0;
}

static int as22xxx_config_init(struct phy_device *phydev)
{
	/* Buffered EEE is not configured for the XFI rate matching path. */
	if (phydev->interface == PHY_INTERFACE_MODE_10GBASER)
		phy_disable_eee(phydev);

	return 0;
}

static int as22xxx_config_aneg(struct phy_device *phydev)
{
	u16 data[4] = { IPC_CFG_PARAM_DIRECT, IPC_CFG_PARAM_DIRECT_CU_AN,
			IPC_CFG_CU_AN_TOP_SPD, AEON_CU_AN_TOP_SPD_10M };
	bool changed;
	int ret;
	u16 adv;

	if (phydev->autoneg == AUTONEG_DISABLE)
		return genphy_c45_pma_setup_forced(phydev);

	if (linkmode_test_bit(ETHTOOL_LINK_MODE_10000baseT_Full_BIT,
			      phydev->advertising))
		data[3] = AEON_CU_AN_TOP_SPD_10G;
	else if (linkmode_test_bit(ETHTOOL_LINK_MODE_5000baseT_Full_BIT,
				   phydev->advertising))
		data[3] = AEON_CU_AN_TOP_SPD_5G;
	else if (linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				   phydev->advertising))
		data[3] = AEON_CU_AN_TOP_SPD_2500M;
	else if (linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT,
				   phydev->advertising))
		data[3] = AEON_CU_AN_TOP_SPD_1G;
	else if (linkmode_test_bit(ETHTOOL_LINK_MODE_100baseT_Full_BIT,
				   phydev->advertising) ||
		 linkmode_test_bit(ETHTOOL_LINK_MODE_100baseT_Half_BIT,
				   phydev->advertising))
		data[3] = AEON_CU_AN_TOP_SPD_100M;

	ret = aeon_ipc_send_msg(phydev, IPC_CMD_CFG_PARAM, data,
				sizeof(data), NULL);
	if (ret < 0)
		return ret;

	data[2] = IPC_CFG_CU_AN_RESTART;
	ret = aeon_ipc_send_msg(phydev, IPC_CMD_CFG_PARAM, data,
				3 * sizeof(*data), NULL);
	if (ret < 0)
		return ret;

	/* Firmware restart restores its default advertisement. Apply the
	 * requested modes afterwards, including the mapped C22 gigabit bits.
	 */
	ret = genphy_c45_an_config_aneg(phydev);
	if (ret < 0)
		return ret;
	changed = ret > 0;

	adv = linkmode_adv_to_mii_ctrl1000_t(phydev->advertising);
	ret = phy_modify_mmd_changed(phydev, MDIO_MMD_AN,
				     AS21XXX_MDIO_AN_C22 + MII_CTRL1000,
				     ADVERTISE_1000FULL | ADVERTISE_1000HALF,
				     adv);
	if (ret < 0)
		return ret;
	changed |= ret > 0;

	ret = phy_set_bits_mmd(phydev, MDIO_MMD_AN,
			       AS21XXX_MDIO_AN_C22 + MII_BMCR,
			       BMCR_ANENABLE | BMCR_ANRESTART);
	if (ret < 0)
		return ret;

	ret = genphy_c45_check_and_restart_aneg(phydev, changed);
	if (ret < 0)
		return ret;

	/* Restarting copper autonegotiation resets the LED event selectors. */
	return as22xxx_leds_restore(phydev);
}

static int as22xxx_get_rate_matching(struct phy_device *phydev,
				     phy_interface_t interface)
{
	/* XFI stays at 10G; the PHY uses PAUSE to throttle the MAC. */
	if (interface == PHY_INTERFACE_MODE_10GBASER)
		return RATE_MATCH_PAUSE;

	return RATE_MATCH_NONE;
}

static int as22xxx_read_lpa(struct phy_device *phydev)
{
	int lpa, ret;

	if (phydev->autoneg == AUTONEG_ENABLE && !phydev->autoneg_complete) {
		mii_stat1000_mod_linkmode_lpa_t(phydev->lp_advertising, 0);
		mii_lpa_mod_linkmode_lpa_t(phydev->lp_advertising, 0);
		return 0;
	}

	ret = as21xxx_read_c22_lpa(phydev);
	if (ret)
		return ret;

	lpa = phy_read_mmd(phydev, MDIO_MMD_AN,
			   AS21XXX_MDIO_AN_C22 + MII_LPA);
	if (lpa < 0)
		return lpa;

	mii_lpa_mod_linkmode_lpa_t(phydev->lp_advertising, lpa);

	lpa = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_STAT);
	if (lpa < 0)
		return lpa;

	mii_10gbt_stat_mod_linkmode_lpa_t(phydev->lp_advertising, lpa);

	return 0;
}

static int as22xxx_read_speed(struct phy_device *phydev, int bmcr)
{
	int speed;

	speed = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_SPEED_STATUS);
	if (speed < 0)
		return speed;

	speed &= VEND1_SPEED_MASK;
	if (speed == VEND1_SPEED_10000) {
		phydev->speed = SPEED_10000;
		phydev->duplex = DUPLEX_FULL;
	} else if (speed == VEND1_SPEED_5000) {
		phydev->speed = SPEED_5000;
		phydev->duplex = DUPLEX_FULL;
	} else if (speed == VEND1_SPEED_2500) {
		phydev->speed = SPEED_2500;
		phydev->duplex = DUPLEX_FULL;
	} else if (speed == VEND1_SPEED_1000) {
		phydev->speed = SPEED_1000;
		if (bmcr & BMCR_FULLDPLX)
			phydev->duplex = DUPLEX_FULL;
		else
			phydev->duplex = DUPLEX_HALF;
	} else if (speed == VEND1_SPEED_100) {
		phydev->speed = SPEED_100;
		if (bmcr & BMCR_FULLDPLX)
			phydev->duplex = DUPLEX_FULL;
		else
			phydev->duplex = DUPLEX_HALF;
	} else if (speed == AS22XXX_VEND1_SPEED_10) {
		phydev->speed = SPEED_10;
		phydev->duplex = DUPLEX_FULL;
	} else {
		return -EINVAL;
	}

	return 0;
}

static int as22xxx_read_status(struct phy_device *phydev)
{
	int bmcr, old_link = phydev->link;
	int old_speed = phydev->speed;
	int ret;

	phydev->rate_matching = as22xxx_get_rate_matching(phydev,
							  phydev->interface);

	ret = as22xxx_read_link(phydev, &bmcr);
	if (ret)
		return ret;

	if (phydev->autoneg == AUTONEG_ENABLE && old_link && phydev->link) {
		ret = as22xxx_read_speed(phydev, bmcr);
		if (ret)
			return ret;
		if (phydev->speed == old_speed)
			return as22xxx_leds_restore(phydev);
	}

	phydev->speed = SPEED_UNKNOWN;
	phydev->duplex = DUPLEX_UNKNOWN;
	phydev->pause = 0;
	phydev->asym_pause = 0;

	if (phydev->autoneg == AUTONEG_ENABLE) {
		ret = genphy_c45_read_lpa(phydev);
		if (ret)
			return ret;

		ret = as22xxx_read_lpa(phydev);
		if (ret)
			return ret;

		if (phydev->autoneg_complete) {
			ret = as22xxx_read_speed(phydev, bmcr);
			if (ret)
				return ret;
			phy_resolve_aneg_pause(phydev);
		}
	} else {
		linkmode_zero(phydev->lp_advertising);
		ret = as22xxx_read_speed(phydev, bmcr);
		if (ret)
			return ret;
	}

	if (phydev->link && (!old_link || old_speed != phydev->speed)) {
		ret = as22xxx_enable_pause(phydev);
		if (ret)
			return ret;
	}

	return as22xxx_leds_restore(phydev);
}

static int as21xxx_led_set_event(struct phy_device *phydev, u8 index, u16 event)
{
	struct as21xxx_priv *priv = phydev->priv;
	u16 val = FIELD_PREP(VEND1_LED_REG_A_EVENT, event);
	int ret;

	if (index >= AEON_MAX_LEDS)
		return -EINVAL;

	if (phydev->drv->phy_id == PHY_ID_AS22XXX) {
		u16 old = priv->led_events[index];

		priv->led_events[index] = val;
		ret = as22xxx_leds_restore(phydev);
		if (ret)
			priv->led_events[index] = old;
		return ret;
	}

	ret = phy_modify_mmd(phydev, MDIO_MMD_VEND1, VEND1_LED_REG(index),
			     VEND1_LED_REG_A_EVENT, val);
	if (ret)
		return ret;

	priv->led_events[index] = val;
	set_bit(index, &priv->led_mask);
	return 0;
}

static int as21xxx_led_brightness_set(struct phy_device *phydev,
				      u8 index, enum led_brightness value)
{
	u16 val = VEND1_LED_REG_A_EVENT_OFF;

	if (index >= AEON_MAX_LEDS)
		return -EINVAL;

	if (value)
		val = VEND1_LED_REG_A_EVENT_ON;

	return as21xxx_led_set_event(phydev, index, val);
}

static int as21xxx_led_hw_is_supported(struct phy_device *phydev, u8 index,
				       unsigned long rules)
{
	int i;

	if (index >= AEON_MAX_LEDS)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(as21xxx_led_supported_pattern); i++)
		if (rules == as21xxx_led_supported_pattern[i].pattern)
			return 0;

	return -EOPNOTSUPP;
}

static int as21xxx_led_hw_control_get(struct phy_device *phydev, u8 index,
				      unsigned long *rules)
{
	struct as21xxx_priv *priv = phydev->priv;
	int i, val;

	if (index >= AEON_MAX_LEDS)
		return -EINVAL;

	if (phydev->drv->phy_id == PHY_ID_AS22XXX) {
		val = priv->led_events[index];
	} else {
		val = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_LED_REG(index));
		if (val < 0)
			return val;
	}

	val = FIELD_GET(VEND1_LED_REG_A_EVENT, val);
	for (i = 0; i < ARRAY_SIZE(as21xxx_led_supported_pattern); i++)
		if (val == as21xxx_led_supported_pattern[i].val) {
			*rules = as21xxx_led_supported_pattern[i].pattern;
			return 0;
		}

	/* Should be impossible */
	return -EINVAL;
}

static int as21xxx_led_hw_control_set(struct phy_device *phydev, u8 index,
				      unsigned long rules)
{
	u16 val = 0;
	int i;

	if (index >= AEON_MAX_LEDS)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(as21xxx_led_supported_pattern); i++)
		if (rules == as21xxx_led_supported_pattern[i].pattern) {
			val = as21xxx_led_supported_pattern[i].val;
			break;
		}

	return as21xxx_led_set_event(phydev, index, val);
}

static int as21xxx_led_polarity_set(struct phy_device *phydev, int index,
				    unsigned long modes)
{
	struct as21xxx_priv *priv = phydev->priv;
	bool led_active_low = false;
	u16 mask, val = 0;
	u32 mode;

	if (index >= AEON_MAX_LEDS)
		return -EINVAL;

	for_each_set_bit(mode, &modes, __PHY_LED_MODES_NUM) {
		switch (mode) {
		case PHY_LED_ACTIVE_LOW:
			led_active_low = true;
			break;
		case PHY_LED_ACTIVE_HIGH: /* default mode */
			led_active_low = false;
			break;
		default:
			return -EINVAL;
		}
	}

	mask = VEND1_GLB_CPU_CTRL_LED_POLARITY(index);
	if (led_active_low)
		val = VEND1_GLB_CPU_CTRL_LED_POLARITY(index);

	if (phydev->drv->phy_id == PHY_ID_AS22XXX) {
		u16 old = priv->led_polarity;
		int ret;

		priv->led_polarity = (priv->led_polarity & ~mask) | val;
		ret = as22xxx_leds_restore(phydev);
		if (ret)
			priv->led_polarity = old;
		return ret;
	}

	return phy_modify_mmd(phydev, MDIO_MMD_VEND1,
			      VEND1_GLB_REG_CPU_CTRL,
			      mask, val);
}

static int as21xxx_match_phy_device(struct phy_device *phydev,
				    const struct phy_driver *phydrv)
{
	struct as21xxx_priv *priv;
	u16 ret_sts;
	u32 phy_id;
	int ret;

	/* Skip PHY that are not AS21xxx */
	if (!phy_id_compare_vendor(phydev->c45_ids.device_ids[MDIO_MMD_PCS],
				   PHY_VENDOR_AEONSEMI))
		return genphy_match_phy_device(phydev, phydrv);

	/* Read PHY ID to handle firmware loaded or HW reset */
	ret = phy_read_mmd(phydev, MDIO_MMD_PCS, MII_PHYSID1);
	if (ret < 0)
		return ret;
	phy_id = ret << 16;

	ret = phy_read_mmd(phydev, MDIO_MMD_PCS, MII_PHYSID2);
	if (ret < 0)
		return ret;
	phy_id |= ret;

	/* With PHY ID not the generic AS21xxx one assume
	 * the firmware just loaded
	 */
	if (phy_id != PHY_ID_AS21XXX)
		return phy_id == phydrv->phy_id;

	/* Allocate temp priv and load the firmware */
	priv = kzalloc_obj(*priv);
	if (!priv)
		return -ENOMEM;

	mutex_init(&priv->ipc_lock);

	ret = aeon_firmware_load(phydev);
	if (ret)
		goto out;

	/* Sync parity... */
	ret = aeon_ipc_sync_parity(phydev, priv);
	if (ret)
		goto out;

	/* ...and send a third NOOP cmd to wait for firmware finish loading */
	ret = aeon_ipc_noop(phydev, priv, &ret_sts);
	if (ret)
		goto out;

out:
	mutex_destroy(&priv->ipc_lock);
	kfree(priv);

	/* Return can either be 0 or a negative error code.
	 * Returning 0 here means THIS is NOT a suitable PHY.
	 *
	 * For the specific case of the generic Aeonsemi PHY ID that
	 * needs the firmware the be loaded first to have a correct PHY ID,
	 * this is OK as a matching PHY ID will be found right after.
	 * This relies on the driver probe order where the first PHY driver
	 * probed is the generic one.
	 */
	return ret;
}

static int as22xxx_set_phy_enable(struct phy_device *phydev, bool enable)
{
	struct as21xxx_priv *priv = phydev->priv;
	u16 data[] = { IPC_SYS_CPU_PHY_ENABLE, enable };
	int ret;

	ret = aeon_ipc_send_msg(phydev, IPC_CMD_SYS_CPU, data, sizeof(data), NULL);
	if (ret < 0)
		return ret;

	priv->copper_enabled = enable;
	return 0;
}

/* Sustain short activity events for 100 ms and blink at about 4 Hz. */
static int as22xxx_leds_conf(struct phy_device *phydev)
{
	return phy_modify_mmd(phydev, MDIO_MMD_VEND1, VEND1_LED_CONF,
			      VEND1_LED_CONF_SUSTAIN | VEND1_LED_CONFG_BLINK,
			      FIELD_PREP(VEND1_LED_CONF_SUSTAIN, 3) |
			      FIELD_PREP(VEND1_LED_CONFG_BLINK, 7));
}

static int as22xxx_get_supplies(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	struct device *dev = &phydev->mdio.dev;
	struct regulator *reg;

	for (unsigned int i = 0; i < AS22XXX_NUM_SUPPLIES; i++) {
		reg = devm_regulator_get_optional(dev, as22xxx_supply_names[i]);
		if (IS_ERR(reg)) {
			if (PTR_ERR(reg) == -ENODEV)
				continue;
			return dev_err_probe(dev, PTR_ERR(reg),
					     "failed to get %s supply\n",
					     as22xxx_supply_names[i]);
		}

		priv->supplies[priv->num_supplies].supply = as22xxx_supply_names[i];
		priv->supplies[priv->num_supplies].consumer = reg;
		priv->num_supplies++;
	}

	return 0;
}

/*
 * Power the PHY up with its reset held until the supplies are stable. The
 * PHY comes out of reset without firmware, as22xxx_boot() has to follow.
 */
static int as22xxx_power_up(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	phy_device_reset(phydev, 1);

	ret = regulator_bulk_enable(priv->num_supplies, priv->supplies);
	if (ret)
		return ret;

	fsleep(AS22XXX_RESETN_PU_US);
	phy_device_reset(phydev, 0);

	return 0;
}

static int as22xxx_power_down(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	ret = regulator_bulk_disable(priv->num_supplies, priv->supplies);
	if (ret)
		return ret;

	phy_device_reset(phydev, 1);

	return 0;
}

static void as22xxx_power_off(void *data)
{
	struct phy_device *phydev = data;
	struct as21xxx_priv *priv = phydev->priv;

	if (!priv->supplies_off)
		as22xxx_power_down(phydev);
}

/* Boot the firmware of a PHY that has just come out of reset. */
static int as22xxx_boot(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	if (of_property_present(phydev->mdio.dev.of_node, "firmware-name")) {
		ret = aeon_firmware_load(phydev);
		if (ret)
			return ret;
	}

	ret = read_poll_timeout(aeon_ipc_sync_parity, ret, !ret,
				0, 10000000, false, phydev, priv);
	if (ret) {
		phydev_err(phydev, "timed out waiting for firmware boot\n");
		return ret;
	}

	ret = phy_set_bits_mmd(phydev, MDIO_MMD_VEND1, VEND1_PTP_CLK,
			       VEND1_PTP_CLK_EN);
	if (ret)
		return ret;

	/* The firmware enables the copper PHY when it boots. */
	priv->copper_enabled = true;

	return 0;
}

/* Power up a PHY that as22xxx_suspend() powered off, and reload its firmware */
static int as22xxx_power_restore(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	ret = as22xxx_power_up(phydev);
	if (ret)
		return ret;

	ret = as22xxx_boot(phydev);
	if (ret)
		goto err_power_down;

	if (priv->leds_configured) {
		ret = as22xxx_leds_conf(phydev);
		if (ret)
			goto err_power_down;
	}

	priv->supplies_off = false;

	return 0;

err_power_down:
	/* Power the PHY off again, the next resume starts over from power-up */
	if (as22xxx_power_down(phydev))
		priv->supplies_off = false;

	return ret;
}

static int as22xxx_suspend(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	/*
	 * Without Wake-on-LAN support, a suspended PHY has nothing left to do.
	 * Powering it off also stops the copper link and the LEDs.
	 */
	if (priv->num_supplies) {
		/*
		 * phy_stop() and the state machine can both see PHY_HALTED
		 * and call phy_suspend(), which does not serialize them.
		 */
		ret = 0;
		mutex_lock(&priv->power_lock);
		if (!priv->supplies_off) {
			ret = as22xxx_power_down(phydev);
			if (!ret) {
				priv->supplies_off = true;
				priv->copper_enabled = false;
			}
		}
		mutex_unlock(&priv->power_lock);

		return ret;
	}

	ret = as22xxx_set_phy_enable(phydev, false);
	if (ret)
		return ret;

	return as22xxx_leds_restore(phydev);
}

static int as22xxx_resume(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	int ret;

	if (!phydev->suspended)
		return 0;

	mutex_lock(&priv->power_lock);
	if (priv->supplies_off)
		ret = as22xxx_power_restore(phydev);
	else
		ret = as22xxx_set_phy_enable(phydev, true);
	mutex_unlock(&priv->power_lock);
	if (ret)
		return ret;

	/*
	 * Booting the firmware or enabling the copper PHY resets the LED event
	 * selectors to OFF.
	 */
	return as22xxx_leds_restore(phydev);
}

static int as22xxx_leds_init(struct phy_device *phydev)
{
	struct as21xxx_priv *priv = phydev->priv;
	struct device_node *leds;
	int ret;

	leds = of_get_child_by_name(phydev->mdio.dev.of_node, "leds");
	if (!leds)
		return 0;
	priv->leds_configured = true;

	for_each_available_child_of_node_scoped(leds, led) {
		u32 index;
		u16 event;

		ret = of_property_read_u32(led, "reg", &index);
		if (ret)
			goto out;
		if (index >= AEON_MAX_LEDS) {
			ret = -EINVAL;
			goto out;
		}

		/* Firmware leaves the LEDs off. Use LED0 for activity and the
		 * other outputs for link indication, independent of link speed.
		 */
		event = index ? VEND1_LED_REG_A_EVENT_ON_LINK :
				VEND1_LED_REG_A_EVENT_BLINK_ACT;
		ret = as21xxx_led_set_event(phydev, index, event);
		if (ret)
			goto out;
	}

	ret = as22xxx_leds_conf(phydev);
out:
	of_node_put(leds);
	return ret;
}

static int as22xxx_probe(struct phy_device *phydev)
{
	struct device *dev = &phydev->mdio.dev;
	struct as21xxx_priv *priv;
	int index, ret;

	/* Gen2 keeps its generic PHY ID before and after firmware load and may
	 * expose only PMA/PMD initially. Force the MMD bitmap used by generic C45
	 * helpers, then load firmware from probe and wait for IPC to come alive.
	 */
	phydev->c45_ids.mmds_present |= MDIO_DEVS_PMAPMD | MDIO_DEVS_PCS |
					MDIO_DEVS_AN;

	priv = devm_kzalloc(&phydev->mdio.dev,
			    sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	phydev->priv = priv;

	ret = devm_mutex_init(&phydev->mdio.dev,
			      &priv->ipc_lock);
	if (ret)
		return ret;

	ret = devm_mutex_init(dev, &priv->power_lock);
	if (ret)
		return ret;

	ret = as22xxx_get_supplies(phydev);
	if (ret)
		return ret;

	if (priv->num_supplies) {
		ret = as22xxx_power_up(phydev);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to enable supplies\n");

		ret = devm_add_action_or_reset(dev, as22xxx_power_off, phydev);
		if (ret)
			return ret;
	}

	ret = as22xxx_boot(phydev);
	if (ret)
		return ret;

	ret = aeon_ipc_get_fw_version(phydev);
	if (ret)
		return ret;

	ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_GLB_REG_CPU_CTRL);
	if (ret < 0)
		return ret;
	priv->led_polarity = ret & VEND1_GLB_CPU_CTRL_LED_POLARITY_MASK;

	/* Preserve firmware defaults for outputs not described in DT as well. */
	for (index = 0; index < AEON_MAX_LEDS; index++) {
		ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, VEND1_LED_REG(index));
		if (ret < 0)
			return ret;
		priv->led_events[index] = ret & VEND1_LED_REG_A_EVENT;
		set_bit(index, &priv->led_mask);
	}

	return as22xxx_leds_init(phydev);
}

static struct phy_driver as21xxx_drivers[] = {
	{
		/* PHY expose in C45 as 0x7500 0x9410
		 * before firmware is loaded.
		 * This driver entry must be attempted first to load
		 * the firmware and thus update the ID registers.
		 */
		PHY_ID_MATCH_EXACT(PHY_ID_AS21XXX),
		.name		= "Aeonsemi AS21xxx",
		.match_phy_device = as21xxx_match_phy_device,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21011JB1),
		.name		= "Aeonsemi AS21011JB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21011PB1),
		.name		= "Aeonsemi AS21011PB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21010PB1),
		.name		= "Aeonsemi AS21010PB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21010JB1),
		.name		= "Aeonsemi AS21010JB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21210PB1),
		.name		= "Aeonsemi AS21210PB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21510JB1),
		.name		= "Aeonsemi AS21510JB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21510PB1),
		.name		= "Aeonsemi AS21510PB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21511JB1),
		.name		= "Aeonsemi AS21511JB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21210JB1),
		.name		= "Aeonsemi AS21210JB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS21511PB1),
		.name		= "Aeonsemi AS21511PB1",
		.probe		= as21xxx_probe,
		.match_phy_device = as21xxx_match_phy_device,
		.read_status	= as21xxx_read_status,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
	{
		PHY_ID_MATCH_EXACT(PHY_ID_AS22XXX),
		.name		= "Aeonsemi AS22XXX",
		.probe		= as22xxx_probe,
		.config_init	= as22xxx_config_init,
		.config_aneg	= as22xxx_config_aneg,
		.get_rate_matching = as22xxx_get_rate_matching,
		.read_status	= as22xxx_read_status,
		.suspend	= as22xxx_suspend,
		.resume		= as22xxx_resume,
		.led_brightness_set = as21xxx_led_brightness_set,
		.led_hw_is_supported = as21xxx_led_hw_is_supported,
		.led_hw_control_set = as21xxx_led_hw_control_set,
		.led_hw_control_get = as21xxx_led_hw_control_get,
		.led_polarity_set = as21xxx_led_polarity_set,
	},
};
module_phy_driver(as21xxx_drivers);

static struct mdio_device_id __maybe_unused as21xxx_tbl[] = {
	{ PHY_ID_MATCH_VENDOR(PHY_VENDOR_AEONSEMI) },
	{ }
};
MODULE_DEVICE_TABLE(mdio, as21xxx_tbl);

MODULE_FIRMWARE("aeonsemi/as22x1x_fw.bin");
MODULE_DESCRIPTION("Aeonsemi AS21xxx/AS22xxx PHY driver");
MODULE_AUTHOR("Christian Marangi <ansuelsmth@gmail.com>");
MODULE_LICENSE("GPL");
