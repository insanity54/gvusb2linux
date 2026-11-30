/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * GV-USB2: shared definitions for the video and audio interface drivers.
 *
 * The I-O DATA GV-USB2 is a composite/S-video capture device built around
 * an STK1150 USB bridge and a Techwell TW9910 video decoder.  It exposes
 * two vendor-specific interfaces: interface 0 streams video on EP 0x82 and
 * interface 2 streams audio on EP 0x84.  Both interfaces share the same
 * vendor control endpoint (register space) on EP 0.
 */

#ifndef GVUSB2_H
#define GVUSB2_H

#include <linux/device.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/usb.h>

#define GVUSB2_VENDOR_ID		0x04bb
#define GVUSB2_PRODUCT_ID		0x0532

/* USB transfers.  Keeping the URB count low but the packet count high
 * avoids gaps in the isochronous stream without allocating megabytes. */
#define GVUSB2_NUM_URBS			4
#define GVUSB2_VIDEO_PKTS_PER_URB	256
#define GVUSB2_AUDIO_PKTS_PER_URB	256
#define GVUSB2_VIDEO_PKT_SIZE		3072	/* wMaxPacketSize 0x1400 */
#define GVUSB2_AUDIO_PKT_SIZE		256

/* Runtime debug knob (module parameter of the core module). */
extern int gvusb2_debug;

#define gvusb2_dbg(dev, fmt, ...)					\
	do {								\
		if (unlikely(gvusb2_debug))				\
			dev_info(dev, fmt, ##__VA_ARGS__);		\
	} while (0)

/* One reference to the USB device is held while an interface driver is
 * bound.  This keeps register access and URB callbacks from touching a
 * released usb_device after unplug. */
struct gvusb2_dev {
	struct usb_device *udev;
	struct device *dev;		/* &usb_interface.dev, for logging */
};

struct gvusb2_regval {
	u16 reg;
	u8 val;
};

int gvusb2_core_init(struct gvusb2_dev *gv, struct usb_interface *intf);
void gvusb2_core_exit(struct gvusb2_dev *gv);

int gvusb2_read_reg_timeout(struct gvusb2_dev *gv, u16 reg, u8 *val,
			    unsigned int timeout_ms);
int gvusb2_read_reg(struct gvusb2_dev *gv, u16 reg, u8 *val);
int gvusb2_write_reg_timeout(struct gvusb2_dev *gv, u16 reg, u8 val,
			     unsigned int timeout_ms);
int gvusb2_write_reg(struct gvusb2_dev *gv, u16 reg, u8 val);
int gvusb2_update_bits(struct gvusb2_dev *gv, u16 reg, u8 mask, u8 val);
int gvusb2_write_table(struct gvusb2_dev *gv,
		       const struct gvusb2_regval *table);

/* Shared hardware setup helpers. */
int gvusb2_reset_video_decoder(struct gvusb2_dev *gv);
int gvusb2_reset_audio_adc(struct gvusb2_dev *gv);

/* The video and USB interface drivers are linked into one module. */
int gvusb2_video_init(void);
void gvusb2_video_exit(void);
int gvusb2_audio_init(void);
void gvusb2_audio_exit(void);

#endif /* GVUSB2_H */
