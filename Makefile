# -----------------------------------------------------------------------------
# Linux PCI driver for QEMU's edu device + C++ diagnostics, tested in a VM
#
#   make            fetch kernel, build driver + diagnostics + initramfs
#   make test       boot QEMU (2 edu devices) and run the full validation
#   make clean
# -----------------------------------------------------------------------------
BUILD   := $(CURDIR)/build
KVER     = $(shell cat $(BUILD)/kernel/version 2>/dev/null)
KDIR    ?= $(BUILD)/kernel/root/usr/src/linux-headers-$(KVER)
CXX     ?= g++
SEED    ?= $(shell date +%s)
CYCLES  ?= 20
NDEV    ?= 2

.PHONY: all kernel driver diag initramfs test bugs clean

all: initramfs

kernel: $(BUILD)/kernel/version
$(BUILD)/kernel/version:
	./scripts/fetch_kernel.sh $(BUILD)/kernel

driver: kernel
	$(MAKE) -C driver KDIR=$(KDIR)

diag: $(BUILD)/edu_diag
$(BUILD)/edu_diag: diag/edu_diag.cpp driver/edu_ioctl.h
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Werror -static -pthread -Idriver $< -o $@

initramfs: driver diag
	python3 scripts/mkinitramfs.py $(BUILD)/initramfs.cpio.gz --init guest/init \
	  --file /bin/busybox=$$(command -v busybox) \
	  --file /bin/edu_diag=$(BUILD)/edu_diag \
	  --file /lib/edu_pci.ko=driver/edu_pci.ko

test: initramfs
	python3 scripts/run_vm.py --kernel $(BUILD)/kernel/vmlinuz --initrd $(BUILD)/initramfs.cpio.gz \
	  --ndev $(NDEV) --seed $(SEED) --cycles $(CYCLES) --log $(BUILD)/serial.log \
	  --json $(BUILD)/results.json --junit $(BUILD)/junit.xml

clean:
	-$(MAKE) -C driver KDIR=$(KDIR) clean
	rm -rf $(BUILD)/edu_diag $(BUILD)/initramfs.cpio.gz $(BUILD)/*.log $(BUILD)/*.json $(BUILD)/*.xml

bugs:
	python3 scripts/mutation_test.py
