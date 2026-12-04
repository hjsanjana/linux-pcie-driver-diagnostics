// SPDX-License-Identifier: GPL-2.0
/*
 * edu_pci.c - Linux PCI driver for QEMU's "edu" educational device
 *
 * Device (QEMU docs/specs/edu.rst): vendor 0x1234, device 0x11e8,
 * 1 MiB BAR0 with an ID register, a liveness register, a factorial engine,
 * an interrupt controller (INTx or MSI) and a DMA engine with a 4 KiB
 * device-side buffer and a 28-bit DMA address mask.
 *
 * What the driver demonstrates:
 *   - probe with explicit goto-based unwinding, and a `fail_at=N` module
 *     parameter that forces probe step N to fail so every unwind path can
 *     be tested (resources must be fully released, and a later probe must
 *     succeed)
 *   - MSI with INTx fallback (`use_msi=0`), shared-line aware handler
 *   - coherent DMA within a restricted DMA mask
 *   - one in-flight operation per device, with timeouts that cannot be
 *     confused by a late interrupt from an earlier, timed-out operation
 *   - a misc character device per function (/dev/eduN): ioctls, and a
 *     read-only mmap of BAR0
 *   - surprise removal while user space holds the device open: the device
 *     structure is reference counted, later ioctls return -ENODEV and live
 *     mmaps are zapped (accesses fault instead of touching a dead BAR)
 *   - counters in sysfs (irq_count, spurious_irqs, timeouts, irq_mode)
 *   - `drop_irq_ppm`: a fault-injection knob that loses completions at a
 *     chosen rate, used by stress testing to create intermittent timeouts
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/interrupt.h>
#include <linux/dma-mapping.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/kref.h>
#include <linux/idr.h>
#include <linux/slab.h>
#include <linux/ktime.h>
#include <linux/io.h>
#include <linux/io-64-nonatomic-lo-hi.h>

#include "edu_ioctl.h"

#define DRV_NAME		"edu_pci"
#define EDU_VENDOR_ID		0x1234
#define EDU_DEVICE_ID		0x11e8

/* BAR0 register map */
#define REG_ID			0x00
#define REG_LIVENESS		0x04
#define REG_FACTORIAL		0x08
#define REG_STATUS		0x20
#define REG_IRQ_STATUS		0x24
#define REG_IRQ_RAISE		0x60
#define REG_IRQ_ACK		0x64
#define REG_DMA_SRC		0x80
#define REG_DMA_DST		0x88
#define REG_DMA_CNT		0x90
#define REG_DMA_CMD		0x98

#define STATUS_COMPUTING	0x01
#define STATUS_IRQ_FACT		0x80
#define IRQ_FACT		0x00000001
#define IRQ_DMA			0x00000100
#define DMA_CMD_START		0x01
#define DMA_CMD_TO_RAM		0x02
#define DMA_CMD_IRQ		0x04
#define EDU_DMA_DEV_ADDR	0x40000	/* device buffer in the device's own space */
#define EDU_DMA_MASK_BITS	28
#define EDU_PROBE_STEPS		9

#ifndef PCI_IRQ_INTX			/* renamed from PCI_IRQ_LEGACY in v6.8+ */
#define PCI_IRQ_INTX		PCI_IRQ_LEGACY
#endif

static bool use_msi = true;
module_param(use_msi, bool, 0444);
MODULE_PARM_DESC(use_msi, "Use MSI (default) or legacy INTx");

static unsigned int timeout_ms = 2000;
module_param(timeout_ms, uint, 0644);
MODULE_PARM_DESC(timeout_ms, "Per-operation completion timeout");

static int fail_at;
module_param(fail_at, int, 0444);
MODULE_PARM_DESC(fail_at, "Fault injection: force probe step N (1..9) to fail");

static unsigned int drop_irq_ppm;
module_param(drop_irq_ppm, uint, 0644);
MODULE_PARM_DESC(drop_irq_ppm,
		 "Fault injection for stress testing: lose this many completions per million interrupts");

static DEFINE_IDA(edu_ida);

struct edu_dev {
	struct pci_dev *pdev;
	void __iomem *bar0;
	resource_size_t bar0_len;
	int index;
	char name[16];
	struct miscdevice misc;
	unsigned int irq;
	bool msi;

	void *dma_buf;
	dma_addr_t dma_handle;

	struct kref ref;		/* device struct outlives open files */
	struct mutex lock;		/* one hardware operation at a time */
	bool dead;			/* removed: every new request fails */
	unsigned int open_count;
	struct address_space *mapping;	/* /dev node, for zapping mmaps */

	spinlock_t irq_lock;		/* wait_mask / seen vs. the IRQ handler */
	u32 wait_mask;			/* status bits the current waiter expects */
	u32 seen;
	struct completion done;

	atomic64_t irq_count;
	atomic64_t spurious;
	atomic64_t timeouts;
	atomic64_t dropped;		/* completions lost on purpose (drop_irq_ppm) */
	u32 id;
};

static void edu_free(struct kref *ref)
{
	kfree(container_of(ref, struct edu_dev, ref));
}

/* ------------------------------------------------------------------------ */
/* interrupt handling                                                       */
/* ------------------------------------------------------------------------ */
static irqreturn_t edu_irq(int irq, void *data)
{
	struct edu_dev *edu = data;
	unsigned long flags;
	u32 status;

	status = ioread32(edu->bar0 + REG_IRQ_STATUS);
	if (!status)
		return IRQ_NONE;		/* shared INTx line: not ours */
	iowrite32(status, edu->bar0 + REG_IRQ_ACK);
	atomic64_inc(&edu->irq_count);

	spin_lock_irqsave(&edu->irq_lock, flags);
	if (edu->wait_mask & status) {
		if (unlikely(drop_irq_ppm) && get_random_u32_below(1000000) < drop_irq_ppm) {
			/* injected fault: behave like a lost completion */
			atomic64_inc(&edu->dropped);
			spin_unlock_irqrestore(&edu->irq_lock, flags);
			return IRQ_HANDLED;
		}
		edu->seen |= status & edu->wait_mask;
		if ((edu->seen & edu->wait_mask) == edu->wait_mask)
			complete(&edu->done);
	}
	if (status & ~edu->wait_mask)
		atomic64_inc(&edu->spurious);	/* nobody asked for these bits */
	spin_unlock_irqrestore(&edu->irq_lock, flags);
	return IRQ_HANDLED;
}

/* Arm the completion BEFORE ringing the doorbell. */
static void edu_arm(struct edu_dev *edu, u32 mask)
{
	unsigned long flags;

	spin_lock_irqsave(&edu->irq_lock, flags);
	edu->wait_mask = mask;
	edu->seen = 0;
	reinit_completion(&edu->done);
	spin_unlock_irqrestore(&edu->irq_lock, flags);
}

/*
 * Wait for the armed bits. The mask is cleared under the lock whatever the
 * outcome, so an interrupt that arrives after a timeout is counted as
 * spurious instead of completing the *next* operation.
 */
static int edu_wait(struct edu_dev *edu, ktime_t t0, u64 *latency_ns, u32 *seen)
{
	unsigned long left, flags;
	int ret = 0;

	left = wait_for_completion_timeout(&edu->done, msecs_to_jiffies(timeout_ms));
	spin_lock_irqsave(&edu->irq_lock, flags);
	if (!left && (edu->seen & edu->wait_mask) != edu->wait_mask) {
		ret = -ETIMEDOUT;
		atomic64_inc(&edu->timeouts);
		dev_warn_ratelimited(&edu->pdev->dev, "%s: timed out waiting for interrupt (wanted %#x, saw %#x)\n",
				     edu->name, edu->wait_mask, edu->seen);
	}
	if (seen)
		*seen = edu->seen;
	edu->wait_mask = 0;
	spin_unlock_irqrestore(&edu->irq_lock, flags);
	*latency_ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	return ret;
}

/* ------------------------------------------------------------------------ */
/* operations (called with edu->lock held)                                  */
/* ------------------------------------------------------------------------ */
static int edu_do_factorial(struct edu_dev *edu, struct edu_factorial *f)
{
	ktime_t t0;
	int ret;

	if (f->n > EDU_FACT_MAX)
		return -EINVAL;
	if (ioread32(edu->bar0 + REG_STATUS) & STATUS_COMPUTING)
		return -EBUSY;			/* a timed-out computation is still running */

	edu_arm(edu, IRQ_FACT);
	iowrite32(STATUS_IRQ_FACT, edu->bar0 + REG_STATUS);
	t0 = ktime_get();
	iowrite32(f->n, edu->bar0 + REG_FACTORIAL);
	ret = edu_wait(edu, t0, &f->latency_ns, NULL);
	if (!ret)
		f->result = ioread32(edu->bar0 + REG_FACTORIAL);
	return ret;
}

static int edu_do_raise(struct edu_dev *edu, struct edu_irq *r)
{
	ktime_t t0;

	if (!r->value || (r->value & EDU_IRQ_RESERVED))
		return -EINVAL;
	edu_arm(edu, r->value);
	t0 = ktime_get();
	iowrite32(r->value, edu->bar0 + REG_IRQ_RAISE);
	return edu_wait(edu, t0, &r->latency_ns, &r->seen);
}

static int edu_dma_check(const struct edu_dma *d)
{
	if (!d->len || d->len > EDU_DMA_BUF_SIZE || d->dev_offset >= EDU_DMA_BUF_SIZE ||
	    d->len > EDU_DMA_BUF_SIZE - d->dev_offset)
		return -EINVAL;
	return 0;
}

static int edu_do_dma(struct edu_dev *edu, struct edu_dma *d, bool to_dev)
{
	void __user *ubuf = u64_to_user_ptr(d->user_buf);
	u64 dev_addr = EDU_DMA_DEV_ADDR + d->dev_offset;
	ktime_t t0;
	int ret;

	ret = edu_dma_check(d);
	if (ret)
		return ret;
	if (readq(edu->bar0 + REG_DMA_CMD) & DMA_CMD_START)
		return -EBUSY;
	if (to_dev && copy_from_user(edu->dma_buf, ubuf, d->len))
		return -EFAULT;

	edu_arm(edu, IRQ_DMA);
	writeq(to_dev ? edu->dma_handle : dev_addr, edu->bar0 + REG_DMA_SRC);
	writeq(to_dev ? dev_addr : edu->dma_handle, edu->bar0 + REG_DMA_DST);
	writeq(d->len, edu->bar0 + REG_DMA_CNT);
	t0 = ktime_get();
	/* writeq orders the earlier normal-memory stores before the doorbell */
	writeq(DMA_CMD_START | DMA_CMD_IRQ | (to_dev ? 0 : DMA_CMD_TO_RAM),
	       edu->bar0 + REG_DMA_CMD);
	ret = edu_wait(edu, t0, &d->latency_ns, NULL);
	if (ret)
		return ret;
	if (!to_dev) {
		dma_rmb();
		if (copy_to_user(ubuf, edu->dma_buf, d->len))
			return -EFAULT;
	}
	return 0;
}

/* ------------------------------------------------------------------------ */
/* character device                                                         */
/* ------------------------------------------------------------------------ */
static int edu_open(struct inode *inode, struct file *file)
{
	/* misc_open() holds misc_mtx here, so remove() cannot run concurrently */
	struct edu_dev *edu = container_of(file->private_data, struct edu_dev, misc);

	mutex_lock(&edu->lock);
	if (edu->dead) {
		mutex_unlock(&edu->lock);
		return -ENODEV;
	}
	kref_get(&edu->ref);
	edu->open_count++;
	edu->mapping = file->f_mapping;
	mutex_unlock(&edu->lock);
	file->private_data = edu;
	return 0;
}

static int edu_release(struct inode *inode, struct file *file)
{
	struct edu_dev *edu = file->private_data;

	mutex_lock(&edu->lock);
	if (--edu->open_count == 0)
		edu->mapping = NULL;
	mutex_unlock(&edu->lock);
	kref_put(&edu->ref, edu_free);
	return 0;
}

static long edu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct edu_dev *edu = file->private_data;
	void __user *up = (void __user *)arg;
	long ret = 0;

	if (_IOC_TYPE(cmd) != EDU_IOC_MAGIC)
		return -ENOTTY;
	if (mutex_lock_interruptible(&edu->lock))
		return -ERESTARTSYS;
	if (edu->dead) {
		ret = -ENODEV;
		goto out;
	}

	switch (cmd) {
	case EDU_IOC_INFO: {
		struct edu_info info = {
			.id = edu->id,
			.irq_mode = edu->msi,
			.irq = edu->irq,
			.index = edu->index,
			.bar0_len = edu->bar0_len,
			.dma_buf_size = EDU_DMA_BUF_SIZE,
			.dma_mask_bits = EDU_DMA_MASK_BITS,
			.irq_count = atomic64_read(&edu->irq_count),
			.spurious_irqs = atomic64_read(&edu->spurious),
			.timeouts = atomic64_read(&edu->timeouts),
		};

		if (copy_to_user(up, &info, sizeof(info)))
			ret = -EFAULT;
		break;
	}
	case EDU_IOC_LIVENESS: {
		struct edu_liveness l;

		if (copy_from_user(&l, up, sizeof(l))) {
			ret = -EFAULT;
			break;
		}
		iowrite32(l.in, edu->bar0 + REG_LIVENESS);
		l.out = ioread32(edu->bar0 + REG_LIVENESS);
		if (copy_to_user(up, &l, sizeof(l)))
			ret = -EFAULT;
		break;
	}
	case EDU_IOC_FACTORIAL: {
		struct edu_factorial f;

		if (copy_from_user(&f, up, sizeof(f))) {
			ret = -EFAULT;
			break;
		}
		ret = edu_do_factorial(edu, &f);
		if (!ret && copy_to_user(up, &f, sizeof(f)))
			ret = -EFAULT;
		break;
	}
	case EDU_IOC_RAISE_IRQ: {
		struct edu_irq r;

		if (copy_from_user(&r, up, sizeof(r))) {
			ret = -EFAULT;
			break;
		}
		ret = edu_do_raise(edu, &r);
		if (!ret && copy_to_user(up, &r, sizeof(r)))
			ret = -EFAULT;
		break;
	}
	case EDU_IOC_DMA_TO_DEV:
	case EDU_IOC_DMA_FROM_DEV: {
		struct edu_dma d;

		if (copy_from_user(&d, up, sizeof(d))) {
			ret = -EFAULT;
			break;
		}
		ret = edu_do_dma(edu, &d, cmd == EDU_IOC_DMA_TO_DEV);
		if (!ret && copy_to_user(up, &d, sizeof(d)))
			ret = -EFAULT;
		break;
	}
	default:
		ret = -ENOTTY;
	}
out:
	mutex_unlock(&edu->lock);
	return ret;
}

/* Read-only, uncached mapping of BAR0 for register inspection. */
static int edu_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct edu_dev *edu = file->private_data;
	unsigned long len = vma->vm_end - vma->vm_start;
	int ret;

	if (vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EPERM;
	if (vma->vm_pgoff || len > edu->bar0_len)
		return -EINVAL;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);

	mutex_lock(&edu->lock);
	if (edu->dead) {
		mutex_unlock(&edu->lock);
		return -ENODEV;
	}
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	ret = io_remap_pfn_range(vma, vma->vm_start,
				 pci_resource_start(edu->pdev, 0) >> PAGE_SHIFT,
				 len, vma->vm_page_prot);
	mutex_unlock(&edu->lock);
	return ret;
}

static const struct file_operations edu_fops = {
	.owner = THIS_MODULE,
	.open = edu_open,
	.release = edu_release,
	.unlocked_ioctl = edu_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.mmap = edu_mmap,
	.llseek = noop_llseek,
};

/* ------------------------------------------------------------------------ */
/* sysfs                                                                    */
/* ------------------------------------------------------------------------ */
#define EDU_COUNTER_ATTR(_name, _field)						\
static ssize_t _name##_show(struct device *dev, struct device_attribute *a,	\
			    char *buf)						\
{										\
	struct edu_dev *edu = pci_get_drvdata(to_pci_dev(dev));			\
	return sysfs_emit(buf, "%lld\n", (long long)atomic64_read(&edu->_field));	\
}										\
static DEVICE_ATTR_RO(_name)

EDU_COUNTER_ATTR(irq_count, irq_count);
EDU_COUNTER_ATTR(spurious_irqs, spurious);
EDU_COUNTER_ATTR(timeouts, timeouts);

static ssize_t irq_mode_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct edu_dev *edu = pci_get_drvdata(to_pci_dev(dev));

	return sysfs_emit(buf, "%s\n", edu->msi ? "msi" : "intx");
}
static DEVICE_ATTR_RO(irq_mode);

static struct attribute *edu_attrs[] = {
	&dev_attr_irq_count.attr,
	&dev_attr_spurious_irqs.attr,
	&dev_attr_timeouts.attr,
	&dev_attr_irq_mode.attr,
	NULL,
};
ATTRIBUTE_GROUPS(edu);

/* ------------------------------------------------------------------------ */
/* probe / remove                                                           */
/* ------------------------------------------------------------------------ */
static int edu_inject(struct pci_dev *pdev, int step)
{
	if (fail_at != step)
		return 0;
	dev_warn(&pdev->dev, "fault injection: probe step %d forced to fail\n", step);
	return -ENODEV;
}

static int edu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	unsigned int irq_flags = use_msi ? PCI_IRQ_MSI : PCI_IRQ_INTX;
	struct edu_dev *edu;
	u32 live;
	int ret;

	edu = kzalloc(sizeof(*edu), GFP_KERNEL);
	if (!edu)
		return -ENOMEM;
	kref_init(&edu->ref);
	mutex_init(&edu->lock);
	spin_lock_init(&edu->irq_lock);
	init_completion(&edu->done);
	edu->pdev = pdev;

	edu->index = ida_alloc(&edu_ida, GFP_KERNEL);
	if (edu->index < 0) {
		ret = edu->index;
		goto err_free;
	}
	snprintf(edu->name, sizeof(edu->name), "edu%d", edu->index);

	ret = edu_inject(pdev, 1) ?: pci_enable_device(pdev);		/* step 1 */
	if (ret)
		goto err_ida;

	ret = edu_inject(pdev, 2) ?: pci_request_regions(pdev, DRV_NAME);	/* step 2 */
	if (ret)
		goto err_disable;

	ret = edu_inject(pdev, 3);						/* step 3 */
	if (ret)
		goto err_regions;
	edu->bar0 = pci_iomap(pdev, 0, 0);
	if (!edu->bar0) {
		ret = -ENOMEM;
		goto err_regions;
	}
	edu->bar0_len = pci_resource_len(pdev, 0);

	ret = edu_inject(pdev, 4);						/* step 4 */
	if (ret)
		goto err_unmap;
	edu->id = ioread32(edu->bar0 + REG_ID);
	iowrite32(0x5aa5c33c, edu->bar0 + REG_LIVENESS);
	live = ioread32(edu->bar0 + REG_LIVENESS);
	if ((edu->id & 0xff) != 0xed || live != ~0x5aa5c33cu) {
		dev_err(&pdev->dev, "not an edu device (id %#x, liveness %#x)\n", edu->id, live);
		ret = -ENODEV;
		goto err_unmap;
	}

	pci_set_master(pdev);
	ret = edu_inject(pdev, 5) ?:						/* step 5 */
	      dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(EDU_DMA_MASK_BITS));
	if (ret)
		goto err_master;

	ret = edu_inject(pdev, 6);						/* step 6 */
	if (ret)
		goto err_master;
	edu->dma_buf = dma_alloc_coherent(&pdev->dev, EDU_DMA_BUF_SIZE,
					  &edu->dma_handle, GFP_KERNEL);
	if (!edu->dma_buf) {
		ret = -ENOMEM;
		goto err_master;
	}

	ret = edu_inject(pdev, 7);						/* step 7 */
	if (ret)
		goto err_dma;
	ret = pci_alloc_irq_vectors(pdev, 1, 1, irq_flags);
	if (ret < 0)
		goto err_dma;
	edu->irq = pci_irq_vector(pdev, 0);
	edu->msi = pdev->msi_enabled;

	ret = edu_inject(pdev, 8) ?:						/* step 8 */
	      request_irq(edu->irq, edu_irq, edu->msi ? 0 : IRQF_SHARED, edu->name, edu);
	if (ret)
		goto err_vectors;

	pci_set_drvdata(pdev, edu);
	edu->misc.minor = MISC_DYNAMIC_MINOR;
	edu->misc.name = edu->name;
	edu->misc.fops = &edu_fops;
	edu->misc.parent = &pdev->dev;
	edu->misc.mode = 0600;
	ret = edu_inject(pdev, 9) ?: misc_register(&edu->misc);		/* step 9 */
	if (ret)
		goto err_irq;

	dev_info(&pdev->dev, "%s: id %#010x (v%u.%u), BAR0 %pR, %s irq %u, DMA buffer %pad\n",
		 edu->name, edu->id, edu->id >> 24, (edu->id >> 16) & 0xff,
		 &pdev->resource[0], edu->msi ? "MSI" : "INTx", edu->irq, &edu->dma_handle);
	return 0;

err_irq:
	pci_set_drvdata(pdev, NULL);
	free_irq(edu->irq, edu);
err_vectors:
	pci_free_irq_vectors(pdev);
err_dma:
	dma_free_coherent(&pdev->dev, EDU_DMA_BUF_SIZE, edu->dma_buf, edu->dma_handle);
err_master:
	pci_clear_master(pdev);
err_unmap:
	pci_iounmap(pdev, edu->bar0);
err_regions:
	pci_release_regions(pdev);
err_disable:
	pci_disable_device(pdev);
err_ida:
	ida_free(&edu_ida, edu->index);
err_free:
	kref_put(&edu->ref, edu_free);
	return ret;
}

static void edu_remove(struct pci_dev *pdev)
{
	struct edu_dev *edu = pci_get_drvdata(pdev);

	misc_deregister(&edu->misc);		/* no new opens after this */

	mutex_lock(&edu->lock);			/* waits for an in-flight operation */
	edu->dead = true;
	if (edu->mapping)			/* revoke live user mappings of BAR0 */
		unmap_mapping_range(edu->mapping, 0, 0, 1);
	mutex_unlock(&edu->lock);

	free_irq(edu->irq, edu);
	pci_free_irq_vectors(pdev);
	dma_free_coherent(&pdev->dev, EDU_DMA_BUF_SIZE, edu->dma_buf, edu->dma_handle);
	pci_clear_master(pdev);
	pci_iounmap(pdev, edu->bar0);
	pci_release_regions(pdev);
	pci_disable_device(pdev);
	ida_free(&edu_ida, edu->index);
	dev_info(&pdev->dev, "%s removed (%lld interrupts handled)\n", edu->name,
		 (long long)atomic64_read(&edu->irq_count));
	kref_put(&edu->ref, edu_free);		/* freed when the last file closes */
}

static const struct pci_device_id edu_ids[] = {
	{ PCI_DEVICE(EDU_VENDOR_ID, EDU_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, edu_ids);

static struct pci_driver edu_driver = {
	.name = DRV_NAME,
	.id_table = edu_ids,
	.probe = edu_probe,
	.remove = edu_remove,
	/* NOT .driver.dev_groups: __pci_register_driver() overwrites that field
	 * with pci_driver.dev_groups, so attributes set there silently vanish. */
	.dev_groups = edu_groups,
};
module_pci_driver(edu_driver);

MODULE_AUTHOR("Sanjana Halavarthi Jagadeesha");
MODULE_DESCRIPTION("PCI driver for the QEMU edu device: MMIO, MSI/INTx, DMA, hot-unplug safe");
MODULE_LICENSE("GPL");
