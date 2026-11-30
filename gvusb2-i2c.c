// SPDX-License-Identifier: GPL-2.0-only
/*
 * I2C master provided by the STK1150 bridge.  The TW9910 decoder hangs off
 * this bus; there is no separate i2c adapter device in the USB descriptors.
 */

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/string.h>

#include "gvusb2-i2c.h"
#include "gvusb2-regs.h"

/* The bridge completes a byte transfer in well under a millisecond.  Bound
 * both each control transfer and the overall wait so a wedged bus can never
 * stall probe/unplug for seconds. */
#define GVUSB2_I2C_IO_TIMEOUT_MS	20
#define GVUSB2_I2C_WAIT_TIMEOUT_MS	30

static int gvusb2_i2c_wait(struct gvusb2_i2c *bus, u8 done_bit)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(GVUSB2_I2C_WAIT_TIMEOUT_MS);

	for (;;) {
		u8 status;
		unsigned int timeout = GVUSB2_I2C_IO_TIMEOUT_MS;
		int ret;

		if (time_before(jiffies, deadline))
			timeout = jiffies_to_msecs(deadline - jiffies);
		if (!timeout)
			return -ETIMEDOUT;

		ret = gvusb2_read_reg_timeout(bus->gv, GVUSB2_I2C_STATUS,
					      &status, timeout);
		if (ret)
			return ret;
		if (status & done_bit)
			return 0;
		if (!time_before(jiffies, deadline))
			return -ETIMEDOUT;
		fsleep(100);
	}
}

int gvusb2_i2c_read_regs(struct gvusb2_i2c *bus, u8 addr, u8 reg,
			 u8 *val, unsigned int count)
{
	unsigned int i;
	int ret;

	mutex_lock(&bus->lock);

	for (i = 0; i < count; i++) {
		ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_SLAVE_ADDR,
					       (addr << 1) | 1,
					       GVUSB2_I2C_IO_TIMEOUT_MS);
		if (ret)
			goto out;
		ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_RX_SUBADDR,
					       reg + i,
					       GVUSB2_I2C_IO_TIMEOUT_MS);
		if (ret)
			goto out;
		ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_CTRL,
					       GVUSB2_I2C_CTRL_READ,
					       GVUSB2_I2C_IO_TIMEOUT_MS);
		if (ret)
			goto out;
		ret = gvusb2_i2c_wait(bus, GVUSB2_I2C_STATUS_READ_DONE);
		if (ret)
			goto out;
		ret = gvusb2_read_reg_timeout(bus->gv, GVUSB2_I2C_RX_DATA,
					      &val[i],
					      GVUSB2_I2C_IO_TIMEOUT_MS);
		if (ret)
			goto out;
	}

out:
	mutex_unlock(&bus->lock);
	return ret;
}

int gvusb2_i2c_write_reg(struct gvusb2_i2c *bus, u8 addr, u8 reg, u8 val)
{
	int ret;

	mutex_lock(&bus->lock);

	ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_SLAVE_ADDR,
				       addr << 1, GVUSB2_I2C_IO_TIMEOUT_MS);
	if (ret)
		goto out;
	ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_TX_SUBADDR,
				       reg, GVUSB2_I2C_IO_TIMEOUT_MS);
	if (ret)
		goto out;
	ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_TX_DATA,
				       val, GVUSB2_I2C_IO_TIMEOUT_MS);
	if (ret)
		goto out;
	ret = gvusb2_write_reg_timeout(bus->gv, GVUSB2_I2C_CTRL,
				       GVUSB2_I2C_CTRL_WRITE,
				       GVUSB2_I2C_IO_TIMEOUT_MS);
	if (ret)
		goto out;
	ret = gvusb2_i2c_wait(bus, GVUSB2_I2C_STATUS_WRITE_DONE);

out:
	mutex_unlock(&bus->lock);
	return ret;
}

int gvusb2_i2c_update_bits(struct gvusb2_i2c *bus, u8 addr, u8 reg,
			   u8 mask, u8 val)
{
	u8 old;
	int ret;

	ret = gvusb2_i2c_read_regs(bus, addr, reg, &old, 1);
	if (ret)
		return ret;

	return gvusb2_i2c_write_reg(bus, addr, reg,
				    (old & ~mask) | (val & mask));
}

static int gvusb2_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			   int num)
{
	struct gvusb2_i2c *bus = i2c_get_adapdata(adap);
	int i, ret;

	for (i = 0; i < num; i++) {
		if (msgs[i].len == 0)
			return -EINVAL;

		/* SMBus byte-data read: <reg> followed by <value>. */
		if (i + 1 < num && !(msgs[i].flags & I2C_M_RD) &&
		    (msgs[i + 1].flags & I2C_M_RD) &&
		    msgs[i].len == 1 && msgs[i].addr == msgs[i + 1].addr) {
			ret = gvusb2_i2c_read_regs(bus, msgs[i].addr,
						   msgs[i].buf[0],
						   msgs[i + 1].buf,
						   msgs[i + 1].len);
			if (ret)
				return ret;
			i++;
			continue;
		}

		/* SMBus byte-data write: <reg>, <value>. */
		if (!(msgs[i].flags & I2C_M_RD) && msgs[i].len == 2) {
			ret = gvusb2_i2c_write_reg(bus, msgs[i].addr,
						   msgs[i].buf[0],
						   msgs[i].buf[1]);
			if (ret)
				return ret;
			continue;
		}

		gvusb2_dbg(bus->dev, "unsupported i2c transfer (len %u)\n",
			   msgs[i].len);
		return -EOPNOTSUPP;
	}

	return num;
}

static u32 gvusb2_i2c_functionality(struct i2c_adapter *adap)
{
	return I2C_FUNC_SMBUS_BYTE_DATA;
}

static const struct i2c_algorithm gvusb2_i2c_algo = {
	.master_xfer = gvusb2_i2c_xfer,
	.functionality = gvusb2_i2c_functionality,
};

int gvusb2_i2c_init(struct gvusb2_i2c *bus, struct gvusb2_dev *gv,
		    struct device *dev)
{
	int ret;

	bus->gv = gv;
	bus->dev = dev;
	mutex_init(&bus->lock);

	/* Set the clock divider and turn off the alternate (GPIO-based)
	 * I2C engine before the first client can probe. */
	ret = gvusb2_write_reg(gv, GVUSB2_I2C_CLKDIV, 0x08);
	if (ret)
		goto err_mutex;
	ret = gvusb2_write_reg(gv, GVUSB2_I2C_ALT_DISABLE, 0x00);
	if (ret)
		goto err_mutex;

	bus->adap.owner = THIS_MODULE;
	bus->adap.algo = &gvusb2_i2c_algo;
	bus->adap.algo_data = bus;
	bus->adap.dev.parent = dev;
	strscpy(bus->adap.name, "gvusb2-i2c", sizeof(bus->adap.name));
	i2c_set_adapdata(&bus->adap, bus);

	ret = i2c_add_adapter(&bus->adap);
	if (ret)
		goto err_mutex;

	return 0;

err_mutex:
	mutex_destroy(&bus->lock);
	return ret;
}

void gvusb2_i2c_exit(struct gvusb2_i2c *bus)
{
	i2c_del_adapter(&bus->adap);
	mutex_destroy(&bus->lock);
}
