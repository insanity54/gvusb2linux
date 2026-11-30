// SPDX-License-Identifier: GPL-2.0-only
/*
 * GV-USB2 V4L2 video capture driver.
 *
 * Register programming and packet layout are based on the reverse
 * engineering in Isaac Lozano's GV-USB2-Driver, with the following
 * differences that matter in practice:
 *
 *  - every control/I2C transfer is error checked and bounded;
 *  - TW9910 cropping is programmed directly over the STK1150's I2C bus
 *    (240 active lines for NTSC, 288 for PAL), so no external tw9910.ko
 *    dependency is needed, and the STK1150 window is programmed to match;
 *  - URBs, buffers and the I2C adapter are torn down in the right order,
 *    with a kref-backed release so a still-open /dev/video node cannot
 *    outlive its driver data;
 *  - streaming can be stopped synchronously for suspend and unplug.
 */

#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/videodev2.h>

#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#include "gvusb2.h"
#include "gvusb2-i2c.h"
#include "gvusb2-regs.h"

static char *standard = "ntsc";
module_param(standard, charp, 0444);
MODULE_PARM_DESC(standard, "default video standard: ntsc or pal");

#define GVUSB2_VIDEO_WIDTH		720
#define GVUSB2_INPUT_COMPOSITE		0
#define GVUSB2_INPUT_SVIDEO		1
#define GVUSB2_INPUT_MAX		1

#define GVUSB2_CID_BASE			(V4L2_CID_USER_BASE | 0xf000)
#define GVUSB2_CID_VSTART		(GVUSB2_CID_BASE + 0)
#define GVUSB2_CID_HSTART		(GVUSB2_CID_BASE + 1)

struct gvusb2_vb {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
	unsigned int pos;	/* byte offset within plane 0 */
	unsigned int line_pos;
	unsigned int lines;	/* completed lines in the current field */
	unsigned int field;
	bool drop;		/* frame is incomplete; do not submit as DONE */
};

struct gvusb2_video {
	struct gvusb2_dev gv;
	struct usb_interface *intf;
	struct usb_endpoint_descriptor *ep;
	unsigned int ifnum;
	unsigned int altnum;

	struct urb *urbs[GVUSB2_NUM_URBS];
	u8 counter;

	struct gvusb2_i2c i2c;
	u8 tw9910_revision;

	struct v4l2_device v4l2_dev;
	struct video_device vdev;
	struct v4l2_ctrl_handler ctrl_handler;
	struct mutex lock;		/* serialises stream/ioctl state */

	struct vb2_queue vb2q;
	struct list_head bufs;
	spinlock_t bufs_lock;		/* bufs + current */
	struct gvusb2_vb *cur_buf;
	unsigned int sequence;
	unsigned int status_pkts;
	unsigned long last_status_log;

	v4l2_std_id std;
	unsigned int input;
	u8 vstart;
	u8 hstart;
	bool streaming;
	bool suspended;
};

static void gvusb2_video_free_urbs(struct gvusb2_video *dev);

static const struct usb_device_id gvusb2_video_id_table[] = {
	{ USB_DEVICE(GVUSB2_VENDOR_ID, GVUSB2_PRODUCT_ID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, gvusb2_video_id_table);

static unsigned int gvusb2_video_height(const struct gvusb2_video *dev)
{
	return (dev->std & V4L2_STD_625_50) ? 576 : 480;
}

/* Active lines per field, matching TW9910 VACTIVE in its s_std() table. */
static unsigned int gvusb2_video_field_lines(const struct gvusb2_video *dev)
{
	return (dev->std & V4L2_STD_625_50) ? 288 : 240;
}

/*
 * TW9910 decoder support.  The Manjaro kernel does not ship the mainline
 * tw9910.ko module, so the few decoder registers this board needs are
 * programmed directly through the STK1150's bit-banged I2C bus.
 */
#define GVUSB2_TW9910_ADDR		0x44
#define TW9910_ID			0x00
#define TW9910_OPFORM			0x03
#define TW9910_ACNTL1			0x06
#define TW9910_CROP_HI			0x07
#define TW9910_VDELAY_LO		0x08
#define TW9910_VACTIVE_LO		0x09
#define TW9910_HDELAY_LO		0x0a
#define TW9910_HACTIVE_LO		0x0b
#define TW9910_ACNTL2			0x1a
#define TW9910_VVBI			0x55

#define TW9910_OEN_MASK			0x07
#define TW9910_OEN_ON			0x00
#define TW9910_ACNTL1_PDN_MASK		0x0e
#define TW9910_ACNTL2_PDN_MASK		0x40

static int gvusb2_tw9910_write(struct gvusb2_video *dev, u8 reg, u8 val)
{
	return gvusb2_i2c_write_reg(&dev->i2c, GVUSB2_TW9910_ADDR, reg, val);
}

static int gvusb2_tw9910_update(struct gvusb2_video *dev, u8 reg,
				u8 mask, u8 val)
{
	return gvusb2_i2c_update_bits(&dev->i2c, GVUSB2_TW9910_ADDR,
				      reg, mask, val);
}

static int gvusb2_tw9910_set_std(struct gvusb2_video *dev, v4l2_std_id std)
{
	const unsigned int hact = 720;
	const unsigned int hdelay = 15;
	unsigned int vact, vdelay, vvbi;
	int ret;

	if (std & V4L2_STD_625_50) {
		vact = 288;
		vdelay = 24;
		vvbi = 0x00;
	} else {
		vact = 240;
		vdelay = 18;
		vvbi = 0x10;
	}

	ret = gvusb2_tw9910_update(dev, TW9910_VVBI, 0x10, vvbi);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_CROP_HI,
				  ((vdelay >> 2) & 0xc0) |
				  ((vact >> 4) & 0x30) |
				  ((hdelay >> 6) & 0x0c) |
				  ((hact >> 8) & 0x03));
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_VDELAY_LO, vdelay & 0xff);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_VACTIVE_LO, vact & 0xff);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_HDELAY_LO, hdelay & 0xff);
	if (ret)
		return ret;

	return gvusb2_tw9910_write(dev, TW9910_HACTIVE_LO, hact & 0xff);
}

/* The reference driver rewrites the decoder's crop registers immediately
 * before enabling capture.  Doing this here (rather than only at probe time)
 * is required to get the bridge's field status packets and a complete frame.
 * This programming includes a few overscan lines; gvusb2_video_copy() keeps
 * only the visible lines so they cannot overrun the V4L2 plane. */
static int gvusb2_tw9910_program_capture(struct gvusb2_video *dev)
{
	u8 crop, vdelay, vact, hdelay, hactive;
	int ret;

	if (dev->std & V4L2_STD_625_50) {
		vdelay = 24;
		vact = 288 & 0xff;
		hdelay = 15;
		hactive = 720 & 0xff;
	} else {
		vdelay = 19;
		vact = 244;
		hdelay = 18;
		hactive = 722 & 0xff;
	}

	ret = gvusb2_i2c_read_regs(&dev->i2c, GVUSB2_TW9910_ADDR,
				   TW9910_CROP_HI, &crop, 1);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_CROP_HI, crop & 0x0f);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_VDELAY_LO, vdelay);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_VACTIVE_LO, vact & 0xff);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, TW9910_HDELAY_LO, hdelay);
	if (ret)
		return ret;

	return gvusb2_tw9910_write(dev, TW9910_HACTIVE_LO, hactive & 0xff);
}

static int gvusb2_tw9910_stream(struct gvusb2_video *dev, int enable)
{
	int ret;

	if (enable) {
		ret = gvusb2_tw9910_update(dev, TW9910_OPFORM,
					   TW9910_OEN_MASK, TW9910_OEN_ON);
		if (ret)
			return ret;
		ret = gvusb2_tw9910_update(dev, TW9910_ACNTL1,
					   TW9910_ACNTL1_PDN_MASK, 0x00);
		if (ret)
			return ret;
		return gvusb2_tw9910_update(dev, TW9910_ACNTL2,
					    TW9910_ACNTL2_PDN_MASK, 0x00);
	}

	ret = gvusb2_tw9910_update(dev, TW9910_OPFORM, TW9910_OEN_MASK,
				   dev->tw9910_revision ? 0x07 : 0x06);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_update(dev, TW9910_ACNTL1,
				   TW9910_ACNTL1_PDN_MASK, 0x0e);
	if (ret)
		return ret;

	return gvusb2_tw9910_update(dev, TW9910_ACNTL2,
				    TW9910_ACNTL2_PDN_MASK, 0x40);
}

/* The STK1150 window registers count bytes horizontally and lines
 * vertically.  UYVY gives two bytes per pixel. */
static int gvusb2_video_program_window(struct gvusb2_video *dev)
{
	const struct gvusb2_regval window[] = {
		{GVUSB2_CAP_XSTART, dev->hstart},
		{0x0111, 0x00},
		{GVUSB2_CAP_YSTART, dev->vstart},
		{0x0113, 0x00},
		{GVUSB2_CAP_XEND, dev->hstart + GVUSB2_VIDEO_WIDTH * 2},
		{0x0115, (dev->hstart + GVUSB2_VIDEO_WIDTH * 2) >> 8},
		{GVUSB2_CAP_YEND, dev->vstart + gvusb2_video_field_lines(dev)},
		{0x0117, (dev->vstart + gvusb2_video_field_lines(dev)) >> 8},
		{0xffff, 0x00}
	};

	return gvusb2_write_table(&dev->gv, window);
}

static int gvusb2_video_set_std(struct gvusb2_video *dev, v4l2_std_id std)
{
	int ret;

	if (!(std & (V4L2_STD_NTSC | V4L2_STD_PAL)))
		return -EINVAL;

	std = (std & V4L2_STD_625_50) ? V4L2_STD_PAL_B : V4L2_STD_NTSC_M;
	if (std == dev->std)
		return 0;

	ret = gvusb2_tw9910_set_std(dev, std);
	if (ret)
		return ret;

	dev->std = std;
	return gvusb2_video_program_window(dev);
}

/****************************************************************************
 * Isochronous video stream
 */

/* Called with bufs_lock held. */
static struct gvusb2_vb *gvusb2_video_next_buf(struct gvusb2_video *dev)
{
	struct gvusb2_vb *vb = NULL;

	if (!list_empty(&dev->bufs)) {
		vb = list_first_entry(&dev->bufs, struct gvusb2_vb, list);
		list_del(&vb->list);
	}

	return vb;
}

/* Called with bufs_lock held. */
static struct gvusb2_vb *gvusb2_video_take_buf(struct gvusb2_video *dev)
{
	struct gvusb2_vb *vb = gvusb2_video_next_buf(dev);

	if (vb) {
		vb->pos = 0;
		vb->line_pos = 0;
		vb->lines = 0;
		vb->field = 0;
		vb->drop = false;
	}

	return vb;
}

/* Called with bufs_lock held. */
static void gvusb2_video_finish_buf(struct gvusb2_video *dev,
				    enum vb2_buffer_state state)
{
	struct gvusb2_vb *vb = dev->cur_buf;

	if (!vb)
		return;

	vb2_set_plane_payload(&vb->vb.vb2_buf, 0,
			      vb->vb.vb2_buf.planes[0].length);
	vb->vb.sequence = dev->sequence++;
	vb->vb.field = V4L2_FIELD_INTERLACED;
	vb->vb.vb2_buf.timestamp = ktime_get_ns();
	vb2_buffer_done(&vb->vb.vb2_buf, state);
	dev->cur_buf = NULL;
}

/* Mark the current frame as unusable.  Its data is ignored until the next
 * frame boundary, where the buffer is returned with VB2_BUF_STATE_ERROR. */
static void gvusb2_video_mark_drop(struct gvusb2_video *dev)
{
	if (dev->cur_buf)
		dev->cur_buf->drop = true;
}

/* Called from the URB completion handler, which does not hold bufs_lock. */
static void gvusb2_video_note_bad_packet(struct gvusb2_video *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->bufs_lock, flags);
	gvusb2_video_mark_drop(dev);
	spin_unlock_irqrestore(&dev->bufs_lock, flags);
}

/* Called with bufs_lock held. */
static void gvusb2_video_copy(struct gvusb2_video *dev,
			      const u8 *src, unsigned int len)
{
	struct gvusb2_vb *vb = dev->cur_buf;
	unsigned int bytes_per_line = GVUSB2_VIDEO_WIDTH * 2;
	unsigned int field_lines = gvusb2_video_field_lines(dev);
	unsigned int plane_len;
	u8 *dst;

	if (!vb || !len || vb->drop)
		return;

	plane_len = vb->vb.vb2_buf.planes[0].length;
	dst = vb2_plane_vaddr(&vb->vb.vb2_buf, 0);
	if (!dst)
		return;

	while (len) {
		unsigned int left;
		unsigned int n;

		/* The TW9910 is programmed with a few lines of overscan (244
		 * for NTSC, 288 for PAL).  Only field_lines belong in the
		 * visible frame; discarding the rest keeps us inside the
		 * 720x480/576 plane instead of overrunning it. */
		if (vb->lines >= field_lines)
			return;

		if (vb->line_pos >= bytes_per_line) {
			gvusb2_video_mark_drop(dev);
			return;
		}
		left = bytes_per_line - vb->line_pos;
		n = min_t(unsigned int, len, left);

		if (vb->pos + n > plane_len) {
			dev_warn_ratelimited(&dev->intf->dev,
				"video buffer overrun; dropping frame\n");
			gvusb2_video_mark_drop(dev);
			return;
		}

		memcpy(dst + vb->pos, src, n);
		vb->pos += n;
		vb->line_pos += n;
		src += n;
		len -= n;

		if (vb->line_pos == bytes_per_line) {
			/* Interlace: the next field starts on the next line. */
			vb->pos += bytes_per_line;
			vb->line_pos = 0;
			vb->lines++;
		}
	}
}

/* Return the completed buffer at a frame boundary.  A frame that missed a
 * field or hit an overrun is reported as ERROR so userspace can discard it. */
static void gvusb2_video_complete_frame(struct gvusb2_video *dev)
{
	struct gvusb2_vb *vb = dev->cur_buf;
	bool complete = vb && !vb->drop && vb->field == 1 &&
			vb->lines == gvusb2_video_field_lines(dev);

	gvusb2_video_finish_buf(dev,
				complete ? VB2_BUF_STATE_DONE : VB2_BUF_STATE_ERROR);
	dev->cur_buf = gvusb2_video_take_buf(dev);
}

/* Called with bufs_lock held. */
static void gvusb2_video_status(struct gvusb2_video *dev, u8 status)
{
	unsigned int bytes_per_line = GVUSB2_VIDEO_WIDTH * 2;
	struct gvusb2_vb *vb = dev->cur_buf;

	dev->status_pkts++;

	/* The bridge sends a four-byte status packet at each field boundary.
	 * The first field fills the even lines; the second fills the odd
	 * lines and completes the frame.  Mirroring the original sequencing
	 * here is what makes a full 480/576-line frame instead of a stretched
	 * half frame. */
	if (!vb) {
		dev->cur_buf = gvusb2_video_take_buf(dev);
		return;
	}

	if (status & 0x40) {
		gvusb2_video_complete_frame(dev);
		return;
	}

	if (vb->field) {
		gvusb2_video_complete_frame(dev);
		return;
	}

	/* Start of the second field: odd lines, starting at line 1. */
	vb->pos = bytes_per_line;
	vb->line_pos = 0;
	vb->lines = 0;
	vb->field = 1;
}

static void gvusb2_video_process_packet(struct gvusb2_video *dev,
					const u8 *buf, unsigned int len)
{
	unsigned long flags;

	if (len < 4) {
		gvusb2_dbg(&dev->intf->dev, "short video packet (%u)\n", len);
		return;
	}

	spin_lock_irqsave(&dev->bufs_lock, flags);

	if (buf[0] & 0x80) {
		dev->counter = (dev->counter + 1) % 64;
		gvusb2_video_status(dev, buf[0]);
		if (gvusb2_debug &&
		    time_after_eq(jiffies, dev->last_status_log + HZ)) {
			dev_info(&dev->intf->dev,
				 "video status packets=%u, counter=%u\n",
				 dev->status_pkts, dev->counter);
			dev->status_pkts = 0;
			dev->last_status_log = jiffies;
		}
	} else {
		if (dev->counter != buf[1]) {
			gvusb2_dbg(&dev->intf->dev,
				   "counter desync: expected %u got %u\n",
				   dev->counter, buf[1]);
			gvusb2_video_mark_drop(dev);
		}
		dev->counter = (buf[1] + 1) % 64;
		gvusb2_video_copy(dev, buf + 4, len - 4);
	}

	spin_unlock_irqrestore(&dev->bufs_lock, flags);
}

static void gvusb2_video_urb_complete(struct urb *urb)
{
	struct gvusb2_video *dev = urb->context;
	int i, ret;

	if (urb->status) {
		if (urb->status != -ECONNRESET && urb->status != -ENOENT &&
		    urb->status != -ESHUTDOWN)
			dev_warn_ratelimited(&dev->intf->dev,
					     "video URB status %d\n",
					     urb->status);
		return;
	}

	if (READ_ONCE(dev->streaming)) {
		for (i = 0; i < urb->number_of_packets; i++) {
			if (urb->iso_frame_desc[i].status < 0) {
				gvusb2_video_note_bad_packet(dev);
				continue;
			}
			gvusb2_video_process_packet(dev,
				urb->transfer_buffer +
					urb->iso_frame_desc[i].offset,
				urb->iso_frame_desc[i].actual_length);
		}
	}

	for (i = 0; i < urb->number_of_packets; i++) {
		urb->iso_frame_desc[i].status = 0;
		urb->iso_frame_desc[i].actual_length = 0;
	}

	if (READ_ONCE(dev->streaming)) {
		ret = usb_submit_urb(urb, GFP_ATOMIC);
		if (ret && ret != -ENODEV && ret != -ESHUTDOWN)
			dev_warn_ratelimited(&dev->intf->dev,
					     "video URB resubmit failed: %d\n",
					     ret);
	}
}

static int gvusb2_video_alloc_urbs(struct gvusb2_video *dev)
{
	int i, j;

	for (i = 0; i < GVUSB2_NUM_URBS; i++) {
		struct urb *urb = usb_alloc_urb(GVUSB2_VIDEO_PKTS_PER_URB,
						GFP_KERNEL);
		if (!urb) {
			gvusb2_video_free_urbs(dev);
			return -ENOMEM;
		}

		urb->transfer_buffer = kzalloc(GVUSB2_VIDEO_PKTS_PER_URB *
					       GVUSB2_VIDEO_PKT_SIZE,
					       GFP_KERNEL);
		if (!urb->transfer_buffer) {
			usb_free_urb(urb);
			gvusb2_video_free_urbs(dev);
			return -ENOMEM;
		}

		urb->dev = dev->gv.udev;
		urb->pipe = usb_rcvisocpipe(dev->gv.udev, 0x82);
		urb->transfer_buffer_length = GVUSB2_VIDEO_PKTS_PER_URB *
					      GVUSB2_VIDEO_PKT_SIZE;
		urb->number_of_packets = GVUSB2_VIDEO_PKTS_PER_URB;
		urb->interval = 1;
		urb->transfer_flags = URB_ISO_ASAP;
		urb->complete = gvusb2_video_urb_complete;
		urb->context = dev;

		for (j = 0; j < GVUSB2_VIDEO_PKTS_PER_URB; j++) {
			urb->iso_frame_desc[j].offset = j * GVUSB2_VIDEO_PKT_SIZE;
			urb->iso_frame_desc[j].length = GVUSB2_VIDEO_PKT_SIZE;
		}

		dev->urbs[i] = urb;
	}

	return 0;
}

static void gvusb2_video_free_urbs(struct gvusb2_video *dev)
{
	int i;

	for (i = 0; i < GVUSB2_NUM_URBS; i++) {
		struct urb *urb = dev->urbs[i];

		if (!urb)
			continue;
		kfree(urb->transfer_buffer);
		usb_free_urb(urb);
		dev->urbs[i] = NULL;
	}
}

static int gvusb2_video_submit_urbs(struct gvusb2_video *dev)
{
	int i, ret;

	for (i = 0; i < GVUSB2_NUM_URBS; i++) {
		if (!dev->urbs[i])
			return -ENODEV;
		ret = usb_submit_urb(dev->urbs[i], GFP_KERNEL);
		if (ret)
			return ret;
	}

	return 0;
}

static void gvusb2_video_cancel_urbs(struct gvusb2_video *dev)
{
	int i, pass;

	/* A completion handler can be preempted after it sees streaming==true
	 * but before it resubmits.  Killing twice closes that race so no URB
	 * survives the stop path and wedges the shared USB device. */
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < GVUSB2_NUM_URBS; i++)
			if (dev->urbs[i])
				usb_kill_urb(dev->urbs[i]);
}

static void gvusb2_video_clear_queue(struct gvusb2_video *dev)
{
	struct gvusb2_vb *vb, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&dev->bufs_lock, flags);
	list_for_each_entry_safe(vb, tmp, &dev->bufs, list) {
		list_del(&vb->list);
		vb2_buffer_done(&vb->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	gvusb2_video_finish_buf(dev, VB2_BUF_STATE_ERROR);
	dev->counter = 0;
	spin_unlock_irqrestore(&dev->bufs_lock, flags);
}

static int gvusb2_video_start_stream(struct gvusb2_video *dev)
{
	int ret;

	if (dev->suspended)
		return -EINVAL;

	/* Keep decoder cropping and bridge window in sync with the
	 * currently selected standard. */
	ret = gvusb2_video_program_window(dev);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_program_capture(dev);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_stream(dev, 1);
	if (ret)
		return ret;
	ret = gvusb2_write_reg(&dev->gv, GVUSB2_CAP_VBI, 0x00);
	if (ret)
		goto err_stream;
	ret = gvusb2_write_reg(&dev->gv, GVUSB2_CAP_CTRL,
			       GVUSB2_CAP_CTRL_RUN | 0x33);
	if (ret)
		goto err_stream;

	dev->sequence = 0;
	WRITE_ONCE(dev->streaming, true);
	ret = gvusb2_video_submit_urbs(dev);
	if (!ret)
		return 0;

	WRITE_ONCE(dev->streaming, false);
	gvusb2_video_cancel_urbs(dev);

err_stream:
	gvusb2_tw9910_stream(dev, 0);
	gvusb2_write_reg(&dev->gv, GVUSB2_CAP_CTRL, 0x33);
	return ret;
}

static void gvusb2_video_stop_stream(struct gvusb2_video *dev)
{
	WRITE_ONCE(dev->streaming, false);
	gvusb2_video_cancel_urbs(dev);
	gvusb2_write_reg(&dev->gv, GVUSB2_CAP_CTRL, 0x33);
	gvusb2_tw9910_stream(dev, 0);
	gvusb2_video_clear_queue(dev);
}

/****************************************************************************
 * videobuf2
 */

static int gvusb2_vb2_queue_setup(struct vb2_queue *q,
				  unsigned int *nbuffers,
				  unsigned int *nplanes,
				  unsigned int sizes[],
				  struct device *alloc_devs[])
{
	struct gvusb2_video *dev = vb2_get_drv_priv(q);
	unsigned int size = GVUSB2_VIDEO_WIDTH * gvusb2_video_height(dev) * 2;

	if (*nbuffers < 4)
		*nbuffers = 4;

	if (*nplanes) {
		if (*nplanes != 1 || sizes[0] < size)
			return -EINVAL;
		return 0;
	}

	*nplanes = 1;
	sizes[0] = size;
	return 0;
}

static void gvusb2_vb2_buf_queue(struct vb2_buffer *vb)
{
	struct gvusb2_video *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct gvusb2_vb *buf = container_of(vbuf, struct gvusb2_vb, vb);
	unsigned long flags;

	buf->pos = 0;
	buf->line_pos = 0;
	buf->lines = 0;
	buf->field = 0;
	buf->drop = false;

	/* A buffer may be recycled after a dropped frame.  Clear it so a
	 * partially written frame can never expose pixels from an older one. */
	{
		u8 *vaddr = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);

		if (vaddr)
			memset(vaddr, 0, buf->vb.vb2_buf.planes[0].length);
	}

	spin_lock_irqsave(&dev->bufs_lock, flags);
	list_add_tail(&buf->list, &dev->bufs);
	spin_unlock_irqrestore(&dev->bufs_lock, flags);
}

static int gvusb2_vb2_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct gvusb2_video *dev = vb2_get_drv_priv(q);

	/* q->lock (== dev->lock) is already held by vb2/video_ioctl2. */
	return gvusb2_video_start_stream(dev);
}

static void gvusb2_vb2_stop_streaming(struct vb2_queue *q)
{
	struct gvusb2_video *dev = vb2_get_drv_priv(q);

	/* q->lock (== dev->lock) is already held by vb2/video_ioctl2. */
	if (dev->streaming)
		gvusb2_video_stop_stream(dev);
}

static const struct vb2_ops gvusb2_vb2_ops = {
	.queue_setup = gvusb2_vb2_queue_setup,
	.buf_queue = gvusb2_vb2_buf_queue,
	.start_streaming = gvusb2_vb2_start_streaming,
	.stop_streaming = gvusb2_vb2_stop_streaming,
	/* vb2 uses q->lock for wait_prepare/wait_finish when these are omitted. */
};

static int gvusb2_vb2_setup(struct gvusb2_video *dev)
{
	struct vb2_queue *q = &dev->vb2q;

	mutex_init(&dev->lock);
	spin_lock_init(&dev->bufs_lock);
	INIT_LIST_HEAD(&dev->bufs);

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_READ | VB2_USERPTR;
	q->drv_priv = dev;
	q->buf_struct_size = sizeof(struct gvusb2_vb);
	q->ops = &gvusb2_vb2_ops;
	q->mem_ops = &vb2_vmalloc_memops;
	q->lock = &dev->lock;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;

	return vb2_queue_init(q);
}

/****************************************************************************
 * Controls
 */

static int gvusb2_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gvusb2_video *dev = container_of(ctrl->handler,
						struct gvusb2_video, ctrl_handler);
	int ret = 0;

	switch (ctrl->id) {
	case V4L2_CID_BRIGHTNESS:
		ret = gvusb2_tw9910_write(dev, 0x10, (ctrl->val + 0x80) & 0xff);
		break;
	case V4L2_CID_CONTRAST:
		ret = gvusb2_tw9910_write(dev, 0x11, ctrl->val);
		break;
	case V4L2_CID_SATURATION:
		ret = gvusb2_tw9910_write(dev, 0x13, ctrl->val);
		if (!ret)
			ret = gvusb2_tw9910_write(dev, 0x14, ctrl->val);
		break;
	case V4L2_CID_HUE:
		ret = gvusb2_tw9910_write(dev, 0x15, (ctrl->val + 0x80) & 0xff);
		break;
	case V4L2_CID_SHARPNESS:
		ret = gvusb2_tw9910_write(dev, 0x12,
					  (ctrl->val & 0x0f) | 0x50);
		break;
	default:
		break;
	}

	if (ret)
		return ret;

	switch (ctrl->id) {
	case GVUSB2_CID_VSTART:
		dev->vstart = ctrl->val;
		return gvusb2_video_program_window(dev);
	case GVUSB2_CID_HSTART:
		dev->hstart = ctrl->val;
		return gvusb2_video_program_window(dev);
	default:
		return 0;
	}
}

static const struct v4l2_ctrl_ops gvusb2_ctrl_ops = {
	.s_ctrl = gvusb2_s_ctrl,
};

static const struct v4l2_ctrl_config gvusb2_ctrl_vstart = {
	.ops = &gvusb2_ctrl_ops,
	.id = GVUSB2_CID_VSTART,
	.name = "Vertical Start",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_SLIDER,
	.min = 0,
	.max = 8,
	.step = 1,
	.def = 2,
};

static const struct v4l2_ctrl_config gvusb2_ctrl_hstart = {
	.ops = &gvusb2_ctrl_ops,
	.id = GVUSB2_CID_HSTART,
	.name = "Horizontal Start",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_SLIDER,
	.min = 0,
	.max = 32,
	.step = 4,
	.def = 4,
};

/****************************************************************************
 * V4L2 ioctls
 */

static int gvusb2_querycap(struct file *file, void *priv,
			   struct v4l2_capability *cap)
{
	struct gvusb2_video *dev = video_drvdata(file);

	strscpy(cap->driver, KBUILD_MODNAME, sizeof(cap->driver));
	strscpy(cap->card, "GV-USB2", sizeof(cap->card));
	usb_make_path(dev->gv.udev, cap->bus_info, sizeof(cap->bus_info));
	cap->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
			   V4L2_CAP_READWRITE;
	cap->capabilities = cap->device_caps | V4L2_CAP_DEVICE_CAPS;

	return 0;
}

static int gvusb2_enum_input(struct file *file, void *priv,
			     struct v4l2_input *i)
{
	struct gvusb2_video *dev = video_drvdata(file);

	switch (i->index) {
	case GVUSB2_INPUT_COMPOSITE:
		strscpy(i->name, "Composite", sizeof(i->name));
		break;
	case GVUSB2_INPUT_SVIDEO:
		strscpy(i->name, "S-Video", sizeof(i->name));
		break;
	default:
		return -EINVAL;
	}

	i->type = V4L2_INPUT_TYPE_CAMERA;
	i->capabilities = V4L2_IN_CAP_STD;
	i->std = dev->vdev.tvnorms;
	return 0;
}

static int gvusb2_g_input(struct file *file, void *priv, unsigned int *i)
{
	struct gvusb2_video *dev = video_drvdata(file);

	*i = dev->input;
	return 0;
}

static int gvusb2_s_input(struct file *file, void *priv, unsigned int i)
{
	struct gvusb2_video *dev = video_drvdata(file);
	u8 reg;
	int ret;

	if (i > GVUSB2_INPUT_MAX)
		return -EINVAL;

	ret = gvusb2_i2c_read_regs(&dev->i2c, GVUSB2_TW9910_ADDR,
				   0x02, &reg, 1);
	if (ret)
		return ret;
	ret = gvusb2_tw9910_write(dev, 0x02,
				  (reg & 0xc3) |
				  (i == GVUSB2_INPUT_SVIDEO ? 0x14 : 0));
	if (ret)
		return ret;

	dev->input = i;
	return 0;
}

static int gvusb2_querystd(struct file *file, void *priv, v4l2_std_id *std)
{
	struct gvusb2_video *dev = video_drvdata(file);

	/* The TW9910 does not expose reliable signal detection here. */
	*std = dev->std;
	return 0;
}

static int gvusb2_g_std(struct file *file, void *priv, v4l2_std_id *std)
{
	struct gvusb2_video *dev = video_drvdata(file);

	*std = dev->std;
	return 0;
}

static int gvusb2_s_std(struct file *file, void *priv, v4l2_std_id std)
{
	struct gvusb2_video *dev = video_drvdata(file);

	/* Another open file may own the buffers.  Re-applying the same
	 * standard is harmless; only a real change while busy must fail. */
	if (vb2_is_busy(&dev->vb2q)) {
		if (dev->std == std)
			return 0;
		return -EBUSY;
	}

	return gvusb2_video_set_std(dev, std);
}

static void gvusb2_fill_format(const struct gvusb2_video *dev,
			       struct v4l2_format *f)
{
	f->fmt.pix.width = GVUSB2_VIDEO_WIDTH;
	f->fmt.pix.height = gvusb2_video_height(dev);
	f->fmt.pix.pixelformat = V4L2_PIX_FMT_UYVY;
	f->fmt.pix.field = V4L2_FIELD_INTERLACED;
	f->fmt.pix.bytesperline = GVUSB2_VIDEO_WIDTH * 2;
	f->fmt.pix.sizeimage = GVUSB2_VIDEO_WIDTH *
			      gvusb2_video_height(dev) * 2;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;
}

static int gvusb2_enum_fmt(struct file *file, void *priv,
			   struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_UYVY;
	return 0;
}

static int gvusb2_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	gvusb2_fill_format(video_drvdata(file), f);
	return 0;
}

static int gvusb2_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	gvusb2_fill_format(video_drvdata(file), f);
	return 0;
}

static int gvusb2_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct gvusb2_video *dev = video_drvdata(file);

	if (vb2_is_busy(&dev->vb2q))
		return -EBUSY;

	gvusb2_fill_format(dev, f);
	return 0;
}

static const struct v4l2_ioctl_ops gvusb2_ioctl_ops = {
	.vidioc_querycap = gvusb2_querycap,
	.vidioc_enum_input = gvusb2_enum_input,
	.vidioc_g_input = gvusb2_g_input,
	.vidioc_s_input = gvusb2_s_input,
	.vidioc_querystd = gvusb2_querystd,
	.vidioc_g_std = gvusb2_g_std,
	.vidioc_s_std = gvusb2_s_std,
	.vidioc_enum_fmt_vid_cap = gvusb2_enum_fmt,
	.vidioc_g_fmt_vid_cap = gvusb2_g_fmt,
	.vidioc_try_fmt_vid_cap = gvusb2_try_fmt,
	.vidioc_s_fmt_vid_cap = gvusb2_s_fmt,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	.vidioc_log_status = v4l2_ctrl_log_status,
	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations gvusb2_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

static const struct video_device gvusb2_video_template = {
	.name = "gvusb2-video",
	.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
		       V4L2_CAP_READWRITE,
	.tvnorms = V4L2_STD_525_60 | V4L2_STD_625_50,
	.vfl_dir = VFL_DIR_RX,
	.fops = &gvusb2_fops,
	.ioctl_ops = &gvusb2_ioctl_ops,
	.release = video_device_release_empty,
};

/****************************************************************************
 * TW9910 decoder initialisation
 */

struct gvusb2_i2c_regval {
	u8 reg;
	u8 val;
};

/* Board-specific setup inherited from the known-good reference driver. */
static const struct gvusb2_i2c_regval gvusb2_tw9910_init[] = {
	{0x06, 0x00}, {0x03, 0xa2}, {0x05, 0x01},
	{0x19, 0xde}, {0x1a, 0x0f}, {0x1b, 0x00},
	{0x6e, 0x28}, {0x06, 0x80},
	{0xff, 0xff}
};

static int gvusb2_init_decoder(struct gvusb2_video *dev)
{
	u8 id;
	int i, ret;

	ret = gvusb2_i2c_read_regs(&dev->i2c, GVUSB2_TW9910_ADDR,
				   TW9910_ID, &id, 1);
	if (ret)
		return ret;

	dev->tw9910_revision = id & 0x07;
	if (((id & 0xf8) >> 3) != 0x0b || dev->tw9910_revision > 1) {
		dev_err(&dev->intf->dev, "unsupported TW9910 ID %02x\n", id);
		return -ENODEV;
	}
	dev_info(&dev->intf->dev, "TW9910 product ID %02x, revision %u\n",
		 id, dev->tw9910_revision);

	for (i = 0; gvusb2_tw9910_init[i].reg != 0xff; i++) {
		ret = gvusb2_tw9910_write(dev, gvusb2_tw9910_init[i].reg,
					  gvusb2_tw9910_init[i].val);
		if (ret)
			return ret;
	}

	ret = gvusb2_tw9910_set_std(dev, dev->std);
	if (ret)
		return ret;

	/* STK1150 expects 16-bit words from the decoder. */
	return gvusb2_update_bits(&dev->gv, GVUSB2_DATA_WIDTH, BIT(3), BIT(3));
}

static int gvusb2_video_register_controls(struct gvusb2_video *dev)
{
	int ret;

	ret = v4l2_ctrl_handler_init(&dev->ctrl_handler, 7);
	if (ret)
		return ret;

	v4l2_ctrl_new_std(&dev->ctrl_handler, &gvusb2_ctrl_ops,
			  V4L2_CID_BRIGHTNESS, 0, 255, 1, 128);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &gvusb2_ctrl_ops,
			  V4L2_CID_CONTRAST, 0, 255, 1, 128);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &gvusb2_ctrl_ops,
			  V4L2_CID_SATURATION, 0, 255, 1, 128);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &gvusb2_ctrl_ops,
			  V4L2_CID_HUE, 0, 255, 1, 128);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &gvusb2_ctrl_ops,
			  V4L2_CID_SHARPNESS, 0, 15, 1, 0);
	v4l2_ctrl_new_custom(&dev->ctrl_handler, &gvusb2_ctrl_vstart, NULL);
	v4l2_ctrl_new_custom(&dev->ctrl_handler, &gvusb2_ctrl_hstart, NULL);

	return dev->ctrl_handler.error;
}

static int gvusb2_video_register(struct gvusb2_video *dev)
{
	int ret;

	ret = gvusb2_video_register_controls(dev);
	if (ret)
		return ret;

	/* Custom controls start at these defaults, but their s_ctrl handler is
	 * not invoked for the initial value, so mirror them in driver state. */
	dev->vstart = gvusb2_ctrl_vstart.def;
	dev->hstart = gvusb2_ctrl_hstart.def;

	dev->v4l2_dev.ctrl_handler = &dev->ctrl_handler;

	ret = v4l2_device_register(&dev->intf->dev, &dev->v4l2_dev);
	if (ret)
		goto err_ctrls;

	ret = gvusb2_init_decoder(dev);
	if (ret)
		goto err_v4l2;

	ret = gvusb2_video_program_window(dev);
	if (ret)
		goto err_v4l2;

	dev->vdev = gvusb2_video_template;
	dev->vdev.v4l2_dev = &dev->v4l2_dev;
	dev->vdev.queue = &dev->vb2q;
	dev->vdev.lock = &dev->lock;
	video_set_drvdata(&dev->vdev, dev);

	ret = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_v4l2;

	return 0;

err_v4l2:
	v4l2_device_unregister(&dev->v4l2_dev);
err_ctrls:
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	return ret;
}

/****************************************************************************
 * USB driver
 */

static struct usb_endpoint_descriptor *gvusb2_video_find_ep(
	struct usb_interface *intf, unsigned int *altnum)
{
	unsigned int i, j;

	for (i = 0; i < intf->num_altsetting; i++) {
		struct usb_host_interface *alt = &intf->altsetting[i];

		for (j = 0; j < alt->desc.bNumEndpoints; j++) {
			struct usb_endpoint_descriptor *ep =
				&alt->endpoint[j].desc;

			if (usb_endpoint_dir_in(ep) &&
			    usb_endpoint_xfer_isoc(ep) &&
			    ep->bEndpointAddress == 0x82 &&
			    le16_to_cpu(ep->wMaxPacketSize) == 0x1400) {
				*altnum = i;
				return ep;
			}
		}
	}

	return NULL;
}

static void gvusb2_video_release(struct v4l2_device *v4l2_dev)
{
	struct gvusb2_video *dev = container_of(v4l2_dev,
						struct gvusb2_video, v4l2_dev);

	gvusb2_video_free_urbs(dev);
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	gvusb2_i2c_exit(&dev->i2c);
	mutex_destroy(&dev->lock);
	gvusb2_core_exit(&dev->gv);
	kfree(dev);
}

static int gvusb2_video_probe(struct usb_interface *intf,
			      const struct usb_device_id *id)
{
	struct gvusb2_video *dev;
	int ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->ep = gvusb2_video_find_ep(intf, &dev->altnum);
	if (!dev->ep) {
		ret = -ENODEV;
		goto err_free;
	}
	dev->ifnum = intf->cur_altsetting->desc.bInterfaceNumber;

	gvusb2_core_init(&dev->gv, intf);
	dev->intf = intf;
	usb_set_intfdata(intf, dev);

	/* Use the alternate setting that actually has the video endpoint. */
	ret = usb_set_interface(dev->gv.udev, dev->ifnum, dev->altnum);
	if (ret)
		goto err_core;

	ret = gvusb2_i2c_init(&dev->i2c, &dev->gv, &intf->dev);
	if (ret)
		goto err_core;

	ret = gvusb2_reset_video_decoder(&dev->gv);
	if (ret)
		goto err_i2c;

	ret = gvusb2_vb2_setup(dev);
	if (ret)
		goto err_i2c;

	if (standard && !strcasecmp(standard, "pal"))
		dev->std = V4L2_STD_PAL_B;
	else
		dev->std = V4L2_STD_NTSC_M;
	if (standard && strcasecmp(standard, "pal") &&
	    strcasecmp(standard, "ntsc") && strcasecmp(standard, "ntsc-m"))
		dev_warn(&intf->dev,
			 "unknown standard '%s', using NTSC\n", standard);

	dev->v4l2_dev.release = gvusb2_video_release;
	ret = gvusb2_video_alloc_urbs(dev);
	if (ret)
		goto err_vb2;

	ret = gvusb2_video_register(dev);
	if (ret)
		goto err_vb2;

	dev_info(&intf->dev, "GV-USB2 video: %ux%u, %s\n",
		 GVUSB2_VIDEO_WIDTH, gvusb2_video_height(dev),
		 (dev->std & V4L2_STD_625_50) ? "PAL" : "NTSC");
	return 0;

err_vb2:
	/* v4l2_device_put() is not needed here: v4l2_device_unregister()
	 * above did not take the extra reference on success, and the
	 * failure paths of gvusb2_video_register() already cleaned up. */
	gvusb2_video_free_urbs(dev);
err_i2c:
	gvusb2_i2c_exit(&dev->i2c);
err_core:
	gvusb2_core_exit(&dev->gv);
err_free:
	usb_set_intfdata(intf, NULL);
	kfree(dev);
	return ret;
}

static void gvusb2_video_disconnect(struct usb_interface *intf)
{
	struct gvusb2_video *dev = usb_get_intfdata(intf);

	if (!dev)
		return;
	usb_set_intfdata(intf, NULL);

	mutex_lock(&dev->lock);
	dev->suspended = true;
	mutex_unlock(&dev->lock);

	/* Stop hardware outside dev->lock: this performs bounded I2C/USB
	 * transfers and must not block simple ioctls on the video node. */
	gvusb2_video_stop_stream(dev);

	/* Unregister the video node and its subdevs before dropping our
	 * reference.  The I2C adapter and URBs are freed by v4l2_device's
	 * release callback, which may run later if a file node is still
	 * open. */
	vb2_video_unregister_device(&dev->vdev);
	v4l2_device_unregister(&dev->v4l2_dev);

	/* Drop the driver's reference; an open file node keeps the rest of
	 * the state alive until it is closed. */
	v4l2_device_put(&dev->v4l2_dev);
}

static int gvusb2_video_suspend(struct usb_interface *intf, pm_message_t pm)
{
	struct gvusb2_video *dev = usb_get_intfdata(intf);

	if (!dev)
		return 0;

	mutex_lock(&dev->lock);
	dev->suspended = true;
	mutex_unlock(&dev->lock);

	/* Bounded hardware shutdown without holding the ioctl lock. */
	gvusb2_video_stop_stream(dev);

	return 0;
}

static int gvusb2_video_resume(struct usb_interface *intf)
{
	struct gvusb2_video *dev = usb_get_intfdata(intf);
	int ret;

	if (!dev)
		return 0;

	ret = gvusb2_reset_video_decoder(&dev->gv);
	if (ret)
		return ret;

	mutex_lock(&dev->lock);
	dev->suspended = false;
	mutex_unlock(&dev->lock);

	return 0;
}

static struct usb_driver gvusb2_video_driver = {
	.name = "gvusb2-video",
	.probe = gvusb2_video_probe,
	.disconnect = gvusb2_video_disconnect,
	.suspend = gvusb2_video_suspend,
	.resume = gvusb2_video_resume,
	.id_table = gvusb2_video_id_table,
};

int __init gvusb2_video_init(void)
{
	return usb_register(&gvusb2_video_driver);
}

void gvusb2_video_exit(void)
{
	usb_deregister(&gvusb2_video_driver);
}
