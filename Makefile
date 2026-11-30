# SPDX-License-Identifier: GPL-2.0-only

obj-m += gvusb2.o

gvusb2-objs := \
	gvusb2-core.o \
	gvusb2-i2c.o \
	gvusb2-video.o \
	gvusb2-audio.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

ifeq ($(wildcard $(KDIR)/Makefile),)
$(error Kernel build tree not found at $(KDIR). Install headers matching the running kernel, e.g. sudo pacman -S linux618-headers, then retry make)
endif

# Out-of-tree modules do not need their own BTF.  Passing this explicitly
# avoids a hard dependency on pahole when the kernel enables module BTF.
KMAKE := $(MAKE) -C $(KDIR) M=$(PWD) CONFIG_DEBUG_INFO_BTF_MODULES=

ccflags-y += -Werror

.PHONY: all clean modules_install

all:
	+$(KMAKE) modules

clean:
	+$(KMAKE) clean

modules_install:
	+$(KMAKE) modules_install
