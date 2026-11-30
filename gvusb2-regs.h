/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GVUSB2_REGS_H
#define GVUSB2_REGS_H

#include <linux/bits.h>

/* STK1150 GPIO (0x0000 = value, 0x0002 = direction). */
#define GVUSB2_GPIO_VAL			0x0000
#define GVUSB2_GPIO_DIR			0x0002
#define GVUSB2_GPIO_VDEC_RESET		BIT(3)	/* active low */
#define GVUSB2_GPIO_SDA_RESET		BIT(4)	/* active low */
#define GVUSB2_GPIO_SOUND_ENABLE	BIT(5)

/* Video capture engine. */
#define GVUSB2_CAP_CTRL			0x0100
#define GVUSB2_CAP_CTRL_RUN		BIT(7)
#define GVUSB2_CAP_VBI			0x0103
#define GVUSB2_CAP_XSTART		0x0110	/* 16-bit little endian, bytes */
#define GVUSB2_CAP_YSTART		0x0112	/* 16-bit little endian, lines */
#define GVUSB2_CAP_XEND			0x0114
#define GVUSB2_CAP_YEND			0x0116

/* Serial (I2C) interface. */
#define GVUSB2_I2C_CTRL			0x0200
#define GVUSB2_I2C_CTRL_READ		0x60
#define GVUSB2_I2C_CTRL_WRITE		0x05
#define GVUSB2_I2C_STATUS		0x0201
#define GVUSB2_I2C_STATUS_READ_DONE	BIT(0)
#define GVUSB2_I2C_STATUS_WRITE_DONE	BIT(2)
#define GVUSB2_I2C_CLKDIV		0x0202
#define GVUSB2_I2C_SLAVE_ADDR		0x0203	/* (addr << 1) | read_bit */
#define GVUSB2_I2C_TX_SUBADDR		0x0204
#define GVUSB2_I2C_TX_DATA		0x0205
#define GVUSB2_I2C_RX_SUBADDR		0x0208
#define GVUSB2_I2C_RX_DATA		0x0209
#define GVUSB2_I2C_ALT_DISABLE		0x02ff

/* PLL / decoder glue. */
#define GVUSB2_PLL_CTRL			0x0300
#define GVUSB2_TIMING_CTRL		0x0350
#define GVUSB2_DATA_WIDTH		0x05f0	/* set bit 3 for 32-bit words */

/* Audio routing. */
#define GVUSB2_AC97_CTRL		0x0500
#define GVUSB2_I2S_CTRL			0x050c

/* Vendor control requests used for register access. */
#define GVUSB2_REQ_READ_REG		0x00
#define GVUSB2_REQ_WRITE_REG		0x01
/* Register accesses normally complete in <1 ms.  Keeping this short avoids
 * multi-second stalls if the bridge stops responding on unplug. */
#define GVUSB2_CTRL_TIMEOUT_MS		100

#endif /* GVUSB2_REGS_H */
