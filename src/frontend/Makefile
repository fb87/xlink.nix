ifneq ($(KERNELRELEASE),)
ccflags-y := -I$(src)
obj-m := xlink.o
xlink-objs := xlink-usb.o xlink-virtio-transport.o

else
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

default:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
endif
