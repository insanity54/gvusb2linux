// SPDX-License-Identifier: GPL-2.0-only
/*
 * GV-USB2 shared USB register access and hardware bring-up.
 */

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/usb.h>

#include "gvusb2.h"
#include "gvusb2-regs.h"

MODULE_DESCRIPTION("I-O DATA GV-USB2 video and audio capture driver");
MODULE_AUTHOR("GV-USB2 driver contributors");
MODULE_LICENSE("GPL v2");

int gvusb2_debug;
module_param(gvusb2_debug, int, 0644);
MODULE_PARM_DESC(gvusb2_debug, "enable verbose GV-USB2 messages");

int gvusb2_core_init(struct gvusb2_dev *gv, struct usb_interface *intf)
{
	gv->udev = usb_get_dev(interface_to_usbdev(intf));
	gv->dev = &intf->dev;

	return 0;
}

void gvusb2_core_exit(struct gvusb2_dev *gv)
{
	usb_put_dev(gv->udev);
	gv->udev = NULL;
	gv->dev = NULL;
}

int gvusb2_read_reg_timeout(struct gvusb2_dev *gv, u16 reg, u8 *val,
			    unsigned int timeout_ms)
{
	int ret;
	u8 *buf;

	if (!gv->udev)
		return -ENODEV;
	if (!timeout_ms)
		timeout_ms = 1;

	/* usb_control_msg() may DMA from this buffer, so it must not live
	 * on the stack. */
	buf = kmalloc(1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = usb_control_msg(gv->udev, usb_rcvctrlpipe(gv->udev, 0),
			      GVUSB2_REQ_READ_REG,
			      USB_DIR_IN | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      0, reg, buf, 1,
			      msecs_to_jiffies(timeout_ms));
	if (ret < 0) {
		dev_err_ratelimited(gv->dev, "read reg 0x%04x failed: %d\n",
				    reg, ret);
		kfree(buf);
		return ret;
	}
	if (ret != 1) {
		kfree(buf);
		return -EIO;
	}

	*val = buf[0];
	kfree(buf);

	return 0;
}

int gvusb2_read_reg(struct gvusb2_dev *gv, u16 reg, u8 *val)
{
	return gvusb2_read_reg_timeout(gv, reg, val, GVUSB2_CTRL_TIMEOUT_MS);
}

int gvusb2_write_reg_timeout(struct gvusb2_dev *gv, u16 reg, u8 val,
			     unsigned int timeout_ms)
{
	int ret;

	if (!gv->udev)
		return -ENODEV;
	if (!timeout_ms)
		timeout_ms = 1;

	ret = usb_control_msg(gv->udev, usb_sndctrlpipe(gv->udev, 0),
			      GVUSB2_REQ_WRITE_REG,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      val, reg, NULL, 0,
			      msecs_to_jiffies(timeout_ms));
	if (ret < 0) {
		dev_err_ratelimited(gv->dev, "write reg 0x%04x failed: %d\n",
				    reg, ret);
		return ret;
	}

	return 0;
}

int gvusb2_write_reg(struct gvusb2_dev *gv, u16 reg, u8 val)
{
	return gvusb2_write_reg_timeout(gv, reg, val, GVUSB2_CTRL_TIMEOUT_MS);
}

int gvusb2_update_bits(struct gvusb2_dev *gv, u16 reg, u8 mask, u8 val)
{
	u8 old;
	int ret;

	ret = gvusb2_read_reg(gv, reg, &old);
	if (ret)
		return ret;

	return gvusb2_write_reg(gv, reg, (old & ~mask) | (val & mask));
}

int gvusb2_write_table(struct gvusb2_dev *gv,
		       const struct gvusb2_regval *table)
{
	int i, ret;

	for (i = 0; table[i].reg != 0xffff; i++) {
		ret = gvusb2_write_reg(gv, table[i].reg, table[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * STK1150 boot sequence for the TW9910.  The register values come from the
 * original reverse-engineered driver; unlike there, every write is checked.
 */
static const struct gvusb2_regval gvusb2_vdec_init[] = {
	{0x000d, 0x00}, {0x000f, 0x00},
	{0x0018, 0x10}, {0x001b, 0x0e}, {0x001c, 0x46},
	{0x001a, 0x14}, {0x0019, 0x00},
	{0x0300, 0x12}, {0x0350, 0x41}, {0x0351, 0x00},
	{0x0352, 0x00}, {0x0353, 0x00}, {0x0300, 0x80},
	{0x0018, 0x10}, {0x0103, 0x00}, {0x0100, 0x33},
	{0x0202, 0x08},
	{0xffff, 0x00}
};

int gvusb2_reset_video_decoder(struct gvusb2_dev *gv)
{
	u8 gpio;
	int ret;

	/* Make the decoder reset line an output and keep it high. */
	ret = gvusb2_update_bits(gv, GVUSB2_GPIO_DIR,
				 GVUSB2_GPIO_VDEC_RESET,
				 GVUSB2_GPIO_VDEC_RESET);
	if (ret)
		return ret;
	ret = gvusb2_update_bits(gv, GVUSB2_GPIO_VAL,
				 GVUSB2_GPIO_VDEC_RESET,
				 GVUSB2_GPIO_VDEC_RESET);
	if (ret)
		return ret;

	ret = gvusb2_read_reg(gv, GVUSB2_GPIO_VAL, &gpio);
	if (ret)
		return ret;

	ret = gvusb2_write_reg(gv, GVUSB2_GPIO_VAL,
			       gpio & ~GVUSB2_GPIO_VDEC_RESET);
	if (ret)
		return ret;
	fsleep(10000);
	ret = gvusb2_write_reg(gv, GVUSB2_GPIO_VAL,
			       gpio | GVUSB2_GPIO_VDEC_RESET);
	if (ret)
		return ret;
	fsleep(10000);

	return gvusb2_write_table(gv, gvusb2_vdec_init);
}

int gvusb2_reset_audio_adc(struct gvusb2_dev *gv)
{
	int ret;

	/* GPIO 4/5 outputs: SDA reset released, sound path enabled. */
	ret = gvusb2_update_bits(gv, GVUSB2_GPIO_DIR,
				 GVUSB2_GPIO_SDA_RESET |
				 GVUSB2_GPIO_SOUND_ENABLE,
				 GVUSB2_GPIO_SDA_RESET |
				 GVUSB2_GPIO_SOUND_ENABLE);
	if (ret)
		return ret;
	ret = gvusb2_update_bits(gv, GVUSB2_GPIO_VAL,
				 GVUSB2_GPIO_SDA_RESET |
				 GVUSB2_GPIO_SOUND_ENABLE,
				 GVUSB2_GPIO_SDA_RESET);
	if (ret)
		return ret;

	/* The chip has an AC97 block, but this board wires up I2S. */
	ret = gvusb2_write_reg(gv, GVUSB2_AC97_CTRL, 0x00);
	if (ret)
		return ret;

	return gvusb2_write_reg(gv, GVUSB2_I2S_CTRL, 0x01);
}

static int __init gvusb2_init(void)
{
	int ret;

	ret = gvusb2_video_init();
	if (ret)
		return ret;

	ret = gvusb2_audio_init();
	if (ret) {
		gvusb2_video_exit();
		return ret;
	}

	return 0;
}

static void __exit gvusb2_exit(void)
{
	gvusb2_audio_exit();
	gvusb2_video_exit();
}

module_init(gvusb2_init);
module_exit(gvusb2_exit);
