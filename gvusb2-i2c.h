/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GVUSB2_I2C_H
#define GVUSB2_I2C_H

#include <linux/i2c.h>
#include <linux/mutex.h>

#include "gvusb2.h"

/* Bit-banged I2C master implemented by the STK1150.  The adapter is a child
 * of the video USB interface so it disappears together with the hardware. */
struct gvusb2_i2c {
	struct gvusb2_dev *gv;
	struct device *dev;
	struct mutex lock;
	struct i2c_adapter adap;
};

int gvusb2_i2c_init(struct gvusb2_i2c *bus, struct gvusb2_dev *gv,
		    struct device *dev);
void gvusb2_i2c_exit(struct gvusb2_i2c *bus);

/* Direct register access for drivers that do not use an i2c_client. */
int gvusb2_i2c_read_regs(struct gvusb2_i2c *bus, u8 addr, u8 reg,
			 u8 *val, unsigned int count);
int gvusb2_i2c_write_reg(struct gvusb2_i2c *bus, u8 addr, u8 reg, u8 val);
int gvusb2_i2c_update_bits(struct gvusb2_i2c *bus, u8 addr, u8 reg,
			   u8 mask, u8 val);

#endif /* GVUSB2_I2C_H */
