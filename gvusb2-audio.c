// SPDX-License-Identifier: GPL-2.0-only
/*
 * GV-USB2 ALSA audio capture driver.
 *
 * The audio interface is vendor-specific (not USB Audio Class): 48 kHz,
 * stereo, 16-bit little endian samples arrive on an isochronous IN endpoint.
 * Compared with the original reverse-engineered driver this version lets
 * ALSA choose a free card index, uses ALSA-managed DMA buffers, checks every
 * URB submission, and ties card/URB lifetime to the ALSA card release
 * callback instead of freeing state from USB disconnect.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/usb.h>

#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#include "gvusb2.h"
#include "gvusb2-regs.h"

static int index = SNDRV_DEFAULT_IDX1;
module_param(index, int, 0444);
MODULE_PARM_DESC(index, "ALSA card index (-1 = first free slot)");

static char *id = SNDRV_DEFAULT_STR1;
module_param(id, charp, 0444);
MODULE_PARM_DESC(id, "ALSA card ID string");

struct gvusb2_audio {
	struct gvusb2_dev gv;
	struct usb_interface *intf;
	unsigned int ifnum;
	unsigned int altnum;
	u8 ep_addr;
	u8 interval;

	struct urb *urbs[GVUSB2_NUM_URBS];

	struct snd_card *card;
	struct snd_pcm *pcm;
	struct snd_pcm_substream *substream;

	spinlock_t lock;
	unsigned int hw_ptr;		/* frames */
	unsigned int dma_offset;	/* bytes */
	unsigned int period_frames;
	bool prepared;
	bool running;
	bool disconnected;
};

static const struct usb_device_id gvusb2_audio_id_table[] = {
	{ USB_DEVICE(GVUSB2_VENDOR_ID, GVUSB2_PRODUCT_ID) },
	{ }
};
MODULE_DEVICE_TABLE(usb, gvusb2_audio_id_table);

static struct snd_pcm_hardware gvusb2_audio_hw = {
	.info = SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_MMAP_VALID,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = 48000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = 256 * 1024,
	.period_bytes_min = 4 * 1024,
	.period_bytes_max = 64 * 1024,
	.periods_min = 2,
	.periods_max = 32,
};

static void gvusb2_audio_free_urbs(struct gvusb2_audio *dev)
{
	int i;

	for (i = 0; i < GVUSB2_NUM_URBS; i++) {
		struct urb *urb = dev->urbs[i];

		if (!urb)
			continue;
		kfree(urb->transfer_buffer);
		urb->transfer_buffer = NULL;
		usb_free_urb(urb);
		dev->urbs[i] = NULL;
	}
}

static void gvusb2_audio_cancel_urbs(struct gvusb2_audio *dev)
{
	int i;

	for (i = 0; i < GVUSB2_NUM_URBS; i++)
		if (dev->urbs[i])
			usb_kill_urb(dev->urbs[i]);
}

static int gvusb2_audio_submit_urbs(struct gvusb2_audio *dev)
{
	int i, ret;

	for (i = 0; i < GVUSB2_NUM_URBS; i++) {
		if (!dev->urbs[i])
			return -ENODEV;
		ret = usb_submit_urb(dev->urbs[i], GFP_KERNEL);
		if (ret) {
			gvusb2_audio_cancel_urbs(dev);
			return ret;
		}
	}

	return 0;
}

static void gvusb2_audio_reset_ptr(struct gvusb2_audio *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	dev->hw_ptr = 0;
	dev->dma_offset = 0;
	dev->period_frames = 0;
	spin_unlock_irqrestore(&dev->lock, flags);
}

static void gvusb2_audio_process_pcm(struct gvusb2_audio *dev,
				     struct snd_pcm_substream *substream,
				     const u8 *buf, unsigned int len)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	unsigned int frames = bytes_to_frames(runtime, len);
	unsigned int wake = 0;
	unsigned long flags;

	if (!frames || !runtime->dma_area || !runtime->dma_bytes)
		return;

	spin_lock_irqsave(&dev->lock, flags);

	if (dev->dma_offset + len > runtime->dma_bytes) {
		unsigned int first = runtime->dma_bytes - dev->dma_offset;

		memcpy(runtime->dma_area + dev->dma_offset, buf, first);
		buf += first;
		len -= first;
		dev->dma_offset = 0;
	}
	memcpy(runtime->dma_area + dev->dma_offset, buf, len);
	dev->dma_offset += len;
	if (dev->dma_offset == runtime->dma_bytes)
		dev->dma_offset = 0;

	dev->hw_ptr += frames;
	if (runtime->buffer_size && dev->hw_ptr >= runtime->buffer_size)
		dev->hw_ptr -= runtime->buffer_size;

	if (!runtime->period_size) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return;
	}

	/* Avoid a burst of period notifications after a long stall (e.g. a
	 * suspend/resume cycle).  Two periods is enough to keep ALSA fed. */
	dev->period_frames += frames;
	if (dev->period_frames > runtime->period_size * 2)
		dev->period_frames = runtime->period_size * 2;
	while (dev->period_frames >= runtime->period_size) {
		dev->period_frames -= runtime->period_size;
		wake++;
	}

	spin_unlock_irqrestore(&dev->lock, flags);

	while (wake--)
		snd_pcm_period_elapsed(substream);
}

static void gvusb2_audio_urb_complete(struct urb *urb)
{
	struct gvusb2_audio *dev = urb->context;
	struct snd_pcm_substream *substream;
	int i, ret;

	if (urb->status == -ECONNRESET || urb->status == -ENOENT ||
	    urb->status == -ESHUTDOWN)
		return;
	if (urb->status) {
		dev_warn_ratelimited(&dev->intf->dev,
				     "audio URB status %d\n", urb->status);
		return;
	}

	substream = READ_ONCE(dev->substream);
	if (substream && READ_ONCE(dev->running)) {
		const u8 *data = urb->transfer_buffer;

		for (i = 0; i < urb->number_of_packets; i++) {
			if (urb->iso_frame_desc[i].status < 0) {
				gvusb2_dbg(&dev->intf->dev,
					   "skipping bad audio packet (%d)\n",
					   urb->iso_frame_desc[i].status);
				continue;
			}
			gvusb2_audio_process_pcm(dev, substream,
				data + urb->iso_frame_desc[i].offset,
				urb->iso_frame_desc[i].actual_length);
		}
	}

	for (i = 0; i < urb->number_of_packets; i++) {
		urb->iso_frame_desc[i].status = 0;
		urb->iso_frame_desc[i].actual_length = 0;
	}

	if (READ_ONCE(dev->disconnected) || !READ_ONCE(dev->prepared))
		return;

	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -ENODEV && ret != -ESHUTDOWN)
		dev_warn_ratelimited(&dev->intf->dev,
				     "audio URB resubmit failed: %d\n", ret);
}

static int gvusb2_audio_alloc_urbs(struct gvusb2_audio *dev)
{
	int i, j;

	for (i = 0; i < GVUSB2_NUM_URBS; i++) {
		struct urb *urb = usb_alloc_urb(GVUSB2_AUDIO_PKTS_PER_URB,
						GFP_KERNEL);
		if (!urb) {
			gvusb2_audio_free_urbs(dev);
			return -ENOMEM;
		}

		urb->transfer_buffer = kzalloc(GVUSB2_AUDIO_PKTS_PER_URB *
					       GVUSB2_AUDIO_PKT_SIZE,
					       GFP_KERNEL);
		if (!urb->transfer_buffer) {
			usb_free_urb(urb);
			gvusb2_audio_free_urbs(dev);
			return -ENOMEM;
		}

		urb->dev = dev->gv.udev;
		urb->pipe = usb_rcvisocpipe(dev->gv.udev, dev->ep_addr);
		urb->transfer_buffer_length = GVUSB2_AUDIO_PKTS_PER_URB *
					      GVUSB2_AUDIO_PKT_SIZE;
		urb->number_of_packets = GVUSB2_AUDIO_PKTS_PER_URB;
		urb->interval = dev->interval;
		urb->transfer_flags = URB_ISO_ASAP;
		urb->complete = gvusb2_audio_urb_complete;
		urb->context = dev;

		for (j = 0; j < GVUSB2_AUDIO_PKTS_PER_URB; j++) {
			urb->iso_frame_desc[j].offset =
				j * GVUSB2_AUDIO_PKT_SIZE;
			urb->iso_frame_desc[j].length = GVUSB2_AUDIO_PKT_SIZE;
		}

		dev->urbs[i] = urb;
	}

	return 0;
}

/****************************************************************************
 * ALSA PCM callbacks
 */

static int gvusb2_audio_capture_open(struct snd_pcm_substream *substream)
{
	struct gvusb2_audio *dev = snd_pcm_substream_chip(substream);
	unsigned long flags;
	int ret;

	if (READ_ONCE(dev->disconnected))
		return -ENODEV;

	spin_lock_irqsave(&dev->lock, flags);
	if (dev->substream) {
		spin_unlock_irqrestore(&dev->lock, flags);
		return -EBUSY;
	}
	dev->substream = substream;
	spin_unlock_irqrestore(&dev->lock, flags);

	gvusb2_audio_reset_ptr(dev);
	substream->runtime->hw = gvusb2_audio_hw;
	ret = snd_pcm_hw_constraint_integer(substream->runtime,
					    SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	return 0;
}

static int gvusb2_audio_capture_close(struct snd_pcm_substream *substream)
{
	struct gvusb2_audio *dev = snd_pcm_substream_chip(substream);

	WRITE_ONCE(dev->running, false);
	WRITE_ONCE(dev->prepared, false);
	gvusb2_audio_cancel_urbs(dev);

	spin_lock(&dev->lock);
	dev->substream = NULL;
	spin_unlock(&dev->lock);

	return 0;
}

static int gvusb2_audio_hw_params(struct snd_pcm_substream *substream,
				  struct snd_pcm_hw_params *params)
{
	struct gvusb2_audio *dev = snd_pcm_substream_chip(substream);

	if (READ_ONCE(dev->disconnected))
		return -ENODEV;

	return snd_pcm_lib_malloc_pages(substream, params_buffer_bytes(params));
}

static int gvusb2_audio_hw_free(struct snd_pcm_substream *substream)
{
	return snd_pcm_lib_free_pages(substream);
}

static int gvusb2_audio_prepare(struct snd_pcm_substream *substream)
{
	struct gvusb2_audio *dev = snd_pcm_substream_chip(substream);
	int ret;

	if (READ_ONCE(dev->disconnected))
		return -ENODEV;

	gvusb2_audio_reset_ptr(dev);
	WRITE_ONCE(dev->running, false);

	if (READ_ONCE(dev->prepared))
		return 0;

	ret = gvusb2_audio_submit_urbs(dev);
	if (ret)
		return ret;

	WRITE_ONCE(dev->prepared, true);
	return 0;
}

static int gvusb2_audio_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct gvusb2_audio *dev = snd_pcm_substream_chip(substream);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		gvusb2_audio_reset_ptr(dev);
		WRITE_ONCE(dev->running, true);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		WRITE_ONCE(dev->running, false);
		gvusb2_audio_reset_ptr(dev);
		return 0;
	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t gvusb2_audio_pointer(
	struct snd_pcm_substream *substream)
{
	struct gvusb2_audio *dev = snd_pcm_substream_chip(substream);
	snd_pcm_uframes_t ptr;
	unsigned long flags;

	spin_lock_irqsave(&dev->lock, flags);
	ptr = dev->hw_ptr;
	spin_unlock_irqrestore(&dev->lock, flags);

	return ptr;
}

static const struct snd_pcm_ops gvusb2_audio_pcm_ops = {
	.open = gvusb2_audio_capture_open,
	.close = gvusb2_audio_capture_close,
	.ioctl = snd_pcm_lib_ioctl,
	.hw_params = gvusb2_audio_hw_params,
	.hw_free = gvusb2_audio_hw_free,
	.prepare = gvusb2_audio_prepare,
	.trigger = gvusb2_audio_trigger,
	.pointer = gvusb2_audio_pointer,
};

static void gvusb2_audio_card_free(struct snd_card *card)
{
	struct gvusb2_audio *dev = card->private_data;

	gvusb2_audio_free_urbs(dev);
	gvusb2_core_exit(&dev->gv);
	kfree(dev);
}

static int gvusb2_audio_create_card(struct gvusb2_audio *dev)
{
	struct snd_card *card;
	int ret;

	ret = snd_card_new(&dev->intf->dev, index, id, THIS_MODULE, 0, &card);
	if (ret < 0)
		return ret;

	dev->card = card;
	card->private_data = dev;
	card->private_free = gvusb2_audio_card_free;

	ret = snd_pcm_new(card, "GV-USB2 analog in", 0, 0, 1, &dev->pcm);
	if (ret < 0)
		goto err_card;

	dev->pcm->private_data = dev;
	snd_pcm_set_ops(dev->pcm, SNDRV_PCM_STREAM_CAPTURE,
			&gvusb2_audio_pcm_ops);
	ret = snd_pcm_set_managed_buffer_all(dev->pcm, SNDRV_DMA_TYPE_VMALLOC,
					     NULL, 64 * 1024, 256 * 1024);
	if (ret < 0)
		goto err_card;

	strscpy(card->shortname, "GV-USB2", sizeof(card->shortname));
	strscpy(card->longname, "GV-USB2 analog capture", sizeof(card->longname));
	strscpy(card->driver, KBUILD_MODNAME, sizeof(card->driver));

	ret = snd_card_register(card);
	if (ret < 0)
		goto err_card;

	return 0;

err_card:
	snd_card_free(card);
	return ret;
}

/****************************************************************************
 * USB driver
 */

static int gvusb2_audio_find_ep(struct usb_interface *intf,
				unsigned int *altnum, u8 *ep_addr, u8 *interval)
{
	unsigned int i, j;

	for (i = 0; i < intf->num_altsetting; i++) {
		struct usb_host_interface *alt = &intf->altsetting[i];

		for (j = 0; j < alt->desc.bNumEndpoints; j++) {
			struct usb_endpoint_descriptor *ep =
				&alt->endpoint[j].desc;

			if (usb_endpoint_dir_in(ep) &&
			    usb_endpoint_xfer_isoc(ep) &&
			    ep->bEndpointAddress == 0x84 &&
			    le16_to_cpu(ep->wMaxPacketSize) == 0x100) {
				*altnum = i;
				*ep_addr = ep->bEndpointAddress;
				*interval = ep->bInterval ?: 1;
				return 0;
			}
		}
	}

	return -ENODEV;
}

static int gvusb2_audio_probe(struct usb_interface *intf,
			      const struct usb_device_id *id)
{
	struct gvusb2_audio *dev;
	int ret;

	/* The capture endpoint lives on the USB Audio Class streaming
	 * interface.  snd-usb-audio is unreliable for this device, so we
	 * deliberately drive that interface ourselves. */

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	ret = gvusb2_audio_find_ep(intf, &dev->altnum, &dev->ep_addr,
				   &dev->interval);
	if (ret)
		goto err_free;

	dev->ifnum = intf->cur_altsetting->desc.bInterfaceNumber;
	spin_lock_init(&dev->lock);
	gvusb2_core_init(&dev->gv, intf);
	dev->intf = intf;
	usb_set_intfdata(intf, dev);

	ret = usb_set_interface(dev->gv.udev, dev->ifnum, dev->altnum);
	if (ret)
		goto err_core;

	ret = gvusb2_reset_audio_adc(&dev->gv);
	if (ret)
		goto err_core;

	ret = gvusb2_audio_alloc_urbs(dev);
	if (ret)
		goto err_core;

	ret = gvusb2_audio_create_card(dev);
	if (ret) {
		/* snd_card_free() already ran the card's private_free callback,
		 * which released dev and its USB reference. */
		usb_set_intfdata(intf, NULL);
		return ret;
	}

	dev_info(&intf->dev, "GV-USB2 audio: 48 kHz stereo capture\n");
	return 0;

err_core:
	gvusb2_core_exit(&dev->gv);
err_free:
	usb_set_intfdata(intf, NULL);
	kfree(dev);
	return ret;
}

static void gvusb2_audio_disconnect(struct usb_interface *intf)
{
	struct gvusb2_audio *dev = usb_get_intfdata(intf);

	if (!dev)
		return;

	usb_set_intfdata(intf, NULL);
	WRITE_ONCE(dev->disconnected, true);

	/* This stops PCM activity and invokes close() before we touch the
	 * URBs, so no callback can reference a released substream. */
	snd_card_disconnect_sync(dev->card);
	gvusb2_audio_cancel_urbs(dev);
	WRITE_ONCE(dev->prepared, false);
	WRITE_ONCE(dev->running, false);

	/* The card's private_free callback releases the URBs, USB reference
	 * and driver state once the last userspace handle is gone. */
	snd_card_free_when_closed(dev->card);
}

static int gvusb2_audio_suspend(struct usb_interface *intf, pm_message_t pm)
{
	struct gvusb2_audio *dev = usb_get_intfdata(intf);

	if (!dev)
		return 0;

	WRITE_ONCE(dev->prepared, false);
	WRITE_ONCE(dev->running, false);
	gvusb2_audio_cancel_urbs(dev);
	gvusb2_audio_reset_ptr(dev);

	return 0;
}

static int gvusb2_audio_resume(struct usb_interface *intf)
{
	struct gvusb2_audio *dev = usb_get_intfdata(intf);
	int ret;

	if (!dev || READ_ONCE(dev->disconnected))
		return 0;

	ret = gvusb2_reset_audio_adc(&dev->gv);
	if (ret)
		return ret;

	/* If ALSA still has the stream open, restart the isochronous ring;
	 * playback/capture remains stopped until ALSA issues START again. */
	if (READ_ONCE(dev->substream) && !READ_ONCE(dev->prepared)) {
		ret = gvusb2_audio_submit_urbs(dev);
		if (ret)
			return ret;
		WRITE_ONCE(dev->prepared, true);
	}

	return 0;
}

static struct usb_driver gvusb2_audio_driver = {
	.name = "gvusb2-audio",
	.probe = gvusb2_audio_probe,
	.disconnect = gvusb2_audio_disconnect,
	.suspend = gvusb2_audio_suspend,
	.resume = gvusb2_audio_resume,
	.id_table = gvusb2_audio_id_table,
};

int __init gvusb2_audio_init(void)
{
	return usb_register(&gvusb2_audio_driver);
}

void gvusb2_audio_exit(void)
{
	usb_deregister(&gvusb2_audio_driver);
}
