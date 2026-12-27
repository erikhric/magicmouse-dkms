obj-m := hid-magicmouse.o
ccflags-y += $(if $(shell grep -s hid_get_battery $(srctree)/include/linux/hid.h),-DHAVE_HID_GET_BATTERY)

ifeq ($(KERNELRELEASE),)
KDIR ?= /lib/modules/$(shell uname -r)/build
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
endif
