ifneq ($(KERNELRELEASE),)
obj-m += joke_module.o
else
MODULE_NAME := joke_module
DEVICE_NAME := joke
KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

.PHONY: all build load unload clean

all: build

build:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

load: build
	sudo insmod $(MODULE_NAME).ko
	@if [ ! -e /dev/$(DEVICE_NAME) ]; then \
		major=$$(awk '$$2 == "$(DEVICE_NAME)" { print $$1 }' /proc/devices); \
		if [ -z "$$major" ]; then \
			echo "Could not find a major number for /dev/$(DEVICE_NAME)."; \
			exit 1; \
		fi; \
		sudo mknod /dev/$(DEVICE_NAME) c $$major 0; \
	fi

unload:
	@if lsmod | awk '{ print $$1 }' | grep -qx "$(MODULE_NAME)"; then \
		sudo rmmod $(MODULE_NAME); \
	fi
	@if [ -e /dev/$(DEVICE_NAME) ]; then \
		sudo rm -f /dev/$(DEVICE_NAME); \
	fi

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
endif
