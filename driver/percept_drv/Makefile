# RK3588 第五章，放在 driver/percept_drv/，与两个 .c 文件同级。
ifneq ($(KERNELRELEASE),)

# 内核 Kbuild 只编译驱动，生成 percept_drv.ko。
obj-m := percept_drv.o

else

SDK ?= $(HOME)/alientek/rk3588_sdk_ziji
KERNELDIR ?= $(SDK)/kernel
ARCH ?= arm64
TOOLCHAIN := $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin
CROSS_COMPILE ?= $(TOOLCHAIN)/aarch64-none-linux-gnu-
USER_CC ?= $(CROSS_COMPILE)gcc
USER_CFLAGS ?= -O2 -Wall -Wextra -Werror

.PHONY: all modules app clean check help

all: modules app

check:
	@test -f "$(KERNELDIR)/Makefile" || { echo "找不到内核 Makefile，请检查 $(KERNELDIR)" >&2; exit 1; }
	@command -v "$(CROSS_COMPILE)gcc" >/dev/null || { echo "找不到 $(CROSS_COMPILE)gcc" >&2; exit 1; }
	@test -s "$(KERNELDIR)/Module.symvers" || echo "提示：未找到有效的 Module.symvers，请确认已编译目标板内核。" >&2

# make -C 进入内核目录，M 指向当前驱动源码目录。
modules: check
	$(MAKE) -C "$(KERNELDIR)" M="$(CURDIR)" ARCH=$(ARCH) CROSS_COMPILE="$(CROSS_COMPILE)" modules

# 用户态测试程序只需要交叉编译器和协议头文件。
app: percept_app

percept_app: percept_app.c percept_uapi.h Makefile
	$(USER_CC) $(USER_CFLAGS) -o $@ percept_app.c

clean:
	$(RM) percept_app
	$(MAKE) -C "$(KERNELDIR)" M="$(CURDIR)" ARCH=$(ARCH) CROSS_COMPILE="$(CROSS_COMPILE)" clean

help:
	@echo "make          Build percept_drv.ko and percept_app"
	@echo "make modules  Build percept_drv.ko only"
	@echo "make app      Build percept_app only"
	@echo "make clean    Clean build outputs"
	@echo "Driver: $(CURDIR)"
	@echo "Kernel: $(KERNELDIR)"
	@echo "Compiler: $(CROSS_COMPILE)gcc"

endif
