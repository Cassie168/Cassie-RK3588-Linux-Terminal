ifneq ($(KERNELRELEASE),)

# 内核模块
obj-m := rk_mem_monitor.o

else

# RK3588 SDK 根目录
SDK ?= $(HOME)/alientek/rk3588_sdk_ziji

# 内核源码目录
KERNEL_DIR ?= $(SDK)/kernel

# 目标架构
ARCH ?= arm64

# 交叉编译工具链
TOOLCHAIN := $(SDK)/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin

CROSS_COMPILE ?= $(TOOLCHAIN)/aarch64-none-linux-gnu-

# 用户态程序编译器及参数
USER_CC := $(CROSS_COMPILE)gcc
USER_CFLAGS := -O2 -Wall -Wextra -std=c11

.PHONY: all modules app clean

# 默认同时编译驱动和测试程序
all: modules app

# 编译内核驱动
modules:
	$(MAKE) -C $(KERNEL_DIR) M=$(CURDIR) \
	ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules

# 编译用户态测试程序
app: monitor_app

monitor_app: monitor_app.c mem_monitor_uapi.h
	$(USER_CC) $(USER_CFLAGS) -o $@ monitor_app.c

# 清理编译产物
clean:
	$(MAKE) -C $(KERNEL_DIR) M=$(CURDIR) \
	ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) clean
	$(RM) monitor_app

endif