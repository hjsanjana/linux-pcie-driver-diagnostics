/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * edu_ioctl.h - user/kernel interface of the edu_pci driver
 *
 * Shared by the kernel module and the C++ diagnostic suite. Every structure
 * uses fixed-size types and explicit padding so the layout is identical for
 * 32- and 64-bit user space (compat_ptr_ioctl).
 */
#ifndef EDU_IOCTL_H
#define EDU_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define EDU_DMA_BUF_SIZE	4096u	/* device-side DMA buffer */
#define EDU_FACT_MAX		65535u	/* largest accepted factorial input */
#define EDU_IRQ_RESERVED	0x00000101u	/* bits used by factorial/DMA IRQs */

struct edu_info {
	__u32 id;		/* BAR0 0x00: 0xMMmm00ed */
	__u32 irq_mode;		/* 1 = MSI, 0 = INTx */
	__u32 irq;		/* Linux IRQ number */
	__u32 index;		/* N in /dev/eduN */
	__u64 bar0_len;
	__u32 dma_buf_size;
	__u32 dma_mask_bits;
	__u64 irq_count;	/* interrupts handled */
	__u64 spurious_irqs;	/* interrupts nobody was waiting for */
	__u64 timeouts;		/* operations that timed out */
};

struct edu_liveness {
	__u32 in;
	__u32 out;		/* device returns ~in */
};

struct edu_factorial {
	__u32 n;
	__u32 result;		/* n! mod 2^32, computed by the device */
	__u64 latency_ns;	/* doorbell to completion interrupt */
};

struct edu_irq {
	__u32 value;		/* written to the raise register */
	__u32 seen;		/* status bits observed by the IRQ handler */
	__u64 latency_ns;
};

struct edu_dma {
	__u64 user_buf;		/* user pointer, cast to __u64 */
	__u32 len;		/* 1 .. EDU_DMA_BUF_SIZE */
	__u32 dev_offset;	/* offset in the device buffer */
	__u64 latency_ns;	/* doorbell to completion interrupt */
};

#define EDU_IOC_MAGIC		'E'
#define EDU_IOC_INFO		_IOR(EDU_IOC_MAGIC, 0, struct edu_info)
#define EDU_IOC_LIVENESS	_IOWR(EDU_IOC_MAGIC, 1, struct edu_liveness)
#define EDU_IOC_FACTORIAL	_IOWR(EDU_IOC_MAGIC, 2, struct edu_factorial)
#define EDU_IOC_RAISE_IRQ	_IOWR(EDU_IOC_MAGIC, 3, struct edu_irq)
#define EDU_IOC_DMA_TO_DEV	_IOWR(EDU_IOC_MAGIC, 4, struct edu_dma)
#define EDU_IOC_DMA_FROM_DEV	_IOWR(EDU_IOC_MAGIC, 5, struct edu_dma)

#endif /* EDU_IOCTL_H */
