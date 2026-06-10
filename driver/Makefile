
QEMU_WORKSPACE	=/home/jo/workspace/qemu-workspace
ARCH            ?= arm
CROSS_COMPILE   ?= $(QEMU_WORKSPACE)/arm-gnu-toolchain/bin/arm-none-linux-gnueabihf-

KDIR ?= $(QEMU_WORKSPACE)/linux-6.12.65

PWD := $(PWD)

obj-m += vip_driver.o
obj-m += vip_dma_driver.o

all:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) M=$(PWD) clean
