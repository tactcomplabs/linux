// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sample native host driver for a CXL type-2 accelerator: it attaches
 * the device directly to the host CXL core (no guest, no VFIO) and
 * exposes the resulting device memory to host userspace through a
 * plain misc device.
 *
 * Compare with drivers/vfio/pci/cxl-accel/main.c, which drives the
 * exact same cxl_accel_ctx_* sequence but hands the region to a guest
 * through vfio-pci-core instead. Here there is no guest to fool, so
 * there is no shadow copy of the component registers and no emulated
 * HDM decoder writes: the real decoder gets committed for real, and
 * this driver owns the device's resource regions outright instead of
 * racing vfio-pci-core for them.
 */

#include <linux/bitfield.h>
#include <linux/cxl_accel_core.h>
#include <linux/cxl_accel_pci.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/sizes.h>

/*
 * Peer link status DVSEC exposed by QEMU's cxl-accel. Keep in sync with
 * CXL_ACCEL_LINK_* in QEMU's include/hw/cxl/cxl_device.h.
 */
#define CXL_ACCEL_LINK_DVSEC_ID 0x8000
#define CXL_ACCEL_LINK_DVSEC_CTRL 0x0a
#define CXL_ACCEL_LINK_DVSEC_STATUS 0x0c
#define CXL_ACCEL_LINK_CTRL_IRQ_EN BIT(0)
#define CXL_ACCEL_LINK_STS_CONNECTED BIT(0)
#define CXL_ACCEL_LINK_STS_READY BIT(1)
#define CXL_ACCEL_LINK_STS_GEN GENMASK(31, 16)
#define CXL_ACCEL_LINK_MSIX_VEC 6
#define CXL_ACCEL_MSIX_NUM 7

struct cxl_accel_native_dev {
	struct pci_dev *pdev;
	struct cxl_accel_ctx ctx;
	struct miscdevice misc;
	struct miscdevice local_misc;
	void __iomem *local_store_bar_vaddr;
	resource_size_t local_store_bar_start;
	resource_size_t local_store_bar_len;
	u16 link_dvsec; /* 0 if the device has no link status DVSEC */
	/* Shared by every open of @misc so link changes can zap all mappings */
	struct address_space *mapping;
	struct mutex map_lock;
};

/* Read link status from DVSEC register */
static u32 cxl_accel_link_status(struct cxl_accel_native_dev *adev)
{
	u32 sts;

	pci_read_config_dword(adev->pdev,
			      adev->link_dvsec + CXL_ACCEL_LINK_DVSEC_STATUS,
			      &sts);
	return sts;
}

/* Zap every user mapping of the peer region; the next access refaults */
static void cxl_accel_zap_mappings(struct cxl_accel_native_dev *adev)
{
	struct address_space *mapping;

	mutex_lock(&adev->map_lock);
	mapping = adev->mapping;
	mutex_unlock(&adev->map_lock);

	if (mapping)
		unmap_mapping_range(mapping, 0, 0, 1);
}

/*
 * The peer link changed state. Invalidate all user mappings of the peer
 * region (accesses fault, and are refused with SIGBUS until the link is
 * ready again) and wake anyone polling the sysfs attributes. Zap on every
 * change, not just on link-down, so a quick down/up flap can't leave stale
 * mappings in place. Readers re-read the status register, so there is
 * nothing else to latch here.
 */
static irqreturn_t cxl_accel_link_irq(int irq, void *data)
{
	struct cxl_accel_native_dev *adev = data;
	u32 sts = cxl_accel_link_status(adev);

	dev_dbg(&adev->pdev->dev, "peer link status %#010x\n", sts);
	cxl_accel_zap_mappings(adev);
	sysfs_notify(&adev->pdev->dev.kobj, NULL, "link_state");
	sysfs_notify(&adev->pdev->dev.kobj, NULL, "link_generation");
	return IRQ_HANDLED;
}

static ssize_t link_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct cxl_accel_native_dev *adev = dev_get_drvdata(dev);
	u32 sts = cxl_accel_link_status(adev);

	if (sts & CXL_ACCEL_LINK_STS_READY)
		return sysfs_emit(buf, "ready\n");
	if (sts & CXL_ACCEL_LINK_STS_CONNECTED)
		return sysfs_emit(buf, "connected\n");
	return sysfs_emit(buf, "down\n");
}
static DEVICE_ATTR_RO(link_state);

static ssize_t link_generation_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct cxl_accel_native_dev *adev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%lu\n",
			  FIELD_GET(CXL_ACCEL_LINK_STS_GEN,
				    cxl_accel_link_status(adev)));
}
static DEVICE_ATTR_RO(link_generation);

static struct attribute *cxl_accel_link_attrs[] = {
	&dev_attr_link_state.attr,
	&dev_attr_link_generation.attr,
	NULL,
};

static umode_t cxl_accel_link_attr_visible(struct kobject *kobj,
					   struct attribute *a, int n)
{
	struct cxl_accel_native_dev *adev = dev_get_drvdata(kobj_to_dev(kobj));

	return adev && adev->link_dvsec ? a->mode : 0;
}

static const struct attribute_group cxl_accel_link_group = {
	.attrs = cxl_accel_link_attrs,
	.is_visible = cxl_accel_link_attr_visible,
};
__ATTRIBUTE_GROUPS(cxl_accel_link);

/*
 * Optional: an older device without the link DVSEC still works, userspace
 * just can't see the peer going away.
 */
static int cxl_accel_link_init(struct cxl_accel_native_dev *adev)
{
	struct pci_dev *pdev = adev->pdev;
	int ret;

	adev->link_dvsec = pci_find_dvsec_capability(pdev, PCI_VENDOR_ID_INTEL,
						     CXL_ACCEL_LINK_DVSEC_ID);
	if (!adev->link_dvsec)
		return 0;

	/* Freed by pcim on driver detach */
	ret = pci_alloc_irq_vectors(pdev, CXL_ACCEL_MSIX_NUM,
				    CXL_ACCEL_MSIX_NUM, PCI_IRQ_MSIX);
	if (ret < 0) {
		adev->link_dvsec = 0;
		return ret;
	}

	ret = devm_request_threaded_irq(
		&pdev->dev, pci_irq_vector(pdev, CXL_ACCEL_LINK_MSIX_VEC), NULL,
		cxl_accel_link_irq, IRQF_ONESHOT, "cxl_accel_link", adev);

	if (ret) {
		adev->link_dvsec = 0;
		return ret;
	}

	pci_write_config_word(pdev,
			      adev->link_dvsec + CXL_ACCEL_LINK_DVSEC_CTRL,
			      CXL_ACCEL_LINK_CTRL_IRQ_EN);
	return 0;
}

/* Mark link as broken by zeroing control bit */
static void cxl_accel_link_fini(struct cxl_accel_native_dev *adev)
{
	if (adev->link_dvsec)
		pci_write_config_word(
			adev->pdev,
			adev->link_dvsec + CXL_ACCEL_LINK_DVSEC_CTRL, 0);
}

/*
 * Make every open file share one address_space so that
 * unmap_mapping_range() on link changes reaches all mappings.
 */
static int cxl_accel_native_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *misc = filp->private_data;
	struct cxl_accel_native_dev *adev =
		container_of(misc, struct cxl_accel_native_dev, misc);

	mutex_lock(&adev->map_lock);
	if (!adev->mapping)
		adev->mapping = inode->i_mapping;
	filp->f_mapping = adev->mapping;
	mutex_unlock(&adev->map_lock);
	return 0;
}

/*
 * Refuse to map the peer region while the link isn't ready: accesses that
 * reach QEMU with no peer get MEMTX_ERROR, which KVM silently ignores, so
 * the user would see stale data. SIGBUS makes the failure impossible to miss.
 */
static vm_fault_t cxl_accel_native_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct cxl_accel_native_dev *adev = vma->vm_private_data;

	if (adev->link_dvsec &&
	    !(cxl_accel_link_status(adev) & CXL_ACCEL_LINK_STS_READY))
		return VM_FAULT_SIGBUS;

	/* vmf->pgoff already includes vma->vm_pgoff */
	return vmf_insert_pfn(vma, vmf->address,
			      (adev->ctx.region.addr >> PAGE_SHIFT) +
				      vmf->pgoff);
}

static const struct vm_operations_struct cxl_accel_native_vm_ops = {
	.fault = cxl_accel_native_fault,
};

// supports mmapping the misc device to access peer guest space via type 2 interface
static int cxl_accel_native_mmap(struct file *filp, struct vm_area_struct *vma)
{
	// TODO: miscdevice's name derived from pdev->dev.id which
	// is always zero and may limit guests to one usable
	// cxl-accel device. That's fine for now
	struct miscdevice *misc = filp->private_data;
	struct cxl_accel_native_dev *adev =
		container_of(misc, struct cxl_accel_native_dev, misc);
	u64 pgoff = vma->vm_pgoff;
	unsigned long req_len = vma->vm_end - vma->vm_start;
	u64 req_start = pgoff << PAGE_SHIFT;

	if (req_start + req_len > adev->ctx.region.size)
		return -EINVAL;

	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

	/* PTEs are installed lazily by the fault handler so they can be revoked */
	vma->vm_ops = &cxl_accel_native_vm_ops;
	vma->vm_private_data = adev;
	return 0;
}

static const struct file_operations cxl_accel_native_fops = {
	.owner = THIS_MODULE,
	.open = cxl_accel_native_open,
	.mmap = cxl_accel_native_mmap,
};

// supports mmapping the local misc device to access the underlying
// region that a peer would write into (needed since accessing the region
// would normally be forwarded to the peer's space instead of locally fulfilled)
static int cxl_accel_native_local_mmap(struct file *filp,
				       struct vm_area_struct *vma)
{
	struct miscdevice *misc = filp->private_data;
	struct cxl_accel_native_dev *adev =
		container_of(misc, struct cxl_accel_native_dev, local_misc);
	u64 pgoff = vma->vm_pgoff;
	unsigned long pfn = (adev->local_store_bar_start >> PAGE_SHIFT) + pgoff;
	unsigned long req_len = vma->vm_end - vma->vm_start;
	u64 req_start = pgoff << PAGE_SHIFT;

	if (req_start + req_len > adev->local_store_bar_len)
		return -EINVAL;

	vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

	return remap_pfn_range(vma, vma->vm_start, pfn, req_len,
			       vma->vm_page_prot);
}

static const struct file_operations cxl_accel_native_local_fops = {
	.owner = THIS_MODULE,
	.mmap = cxl_accel_native_local_mmap,
};

/*
 * Advertize the size of each chardev (i.e. how many bytes are available to mmap).
 * For our purposes, these values will be read by UCX, which affects the number
 * of slots and thus the number of processes that can run on each guest. The sizes 
 * can differ: the peer window is the whole device memory, but QEMU clips the local 
 * BAR 5 to a power of two of at most 2 GiB. Users should take the smaller of the two.
 *
 * misc_register() creates these with the device, so they exist before its
 * uevent, and misc_deregister() drains readers before remove tears down the
 * state they read. The device's drvdata is the miscdevice.
 */
static ssize_t peer_size_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct cxl_accel_native_dev *adev =
		container_of(misc, struct cxl_accel_native_dev, misc);

	return sysfs_emit(buf, "%llu\n", (u64)adev->ctx.region.size);
}

static ssize_t local_size_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct miscdevice *misc = dev_get_drvdata(dev);
	struct cxl_accel_native_dev *adev =
		container_of(misc, struct cxl_accel_native_dev, local_misc);

	return sysfs_emit(buf, "%llu\n", (u64)adev->local_store_bar_len);
}

/* Both named "size", so spelled out instead of DEVICE_ATTR_RO() */
static struct device_attribute dev_attr_peer_size =
	__ATTR(size, 0444, peer_size_show, NULL);
static struct device_attribute dev_attr_local_size =
	__ATTR(size, 0444, local_size_show, NULL);

static struct attribute *cxl_accel_peer_attrs[] = {
	&dev_attr_peer_size.attr,
	NULL,
};
ATTRIBUTE_GROUPS(cxl_accel_peer);

static struct attribute *cxl_accel_local_attrs[] = {
	&dev_attr_local_size.attr,
	NULL,
};
ATTRIBUTE_GROUPS(cxl_accel_local);

/*
 * Size of the device memory, from DVSEC range 1. QEMU's cxl-accel fills it in
 * from its memdev, so the size tracks the QEMU command line. The low register
 * only carries bits 31:28, so the size is always a multiple of 256 MiB.
 */
static int cxl_accel_native_mem_size(struct pci_dev *pdev, u64 *size)
{
	u32 hi, lo;
	u16 dvsec;

	dvsec = pci_find_dvsec_capability(pdev, PCI_VENDOR_ID_CXL,
					  CXL_DVSEC_PCIE_DEVICE);
	if (!dvsec)
		return -ENODEV;

	pci_read_config_dword(pdev, dvsec + CXL_DVSEC_RANGE_SIZE_HIGH(0), &hi);
	pci_read_config_dword(pdev, dvsec + CXL_DVSEC_RANGE_SIZE_LOW(0), &lo);
	if (!(lo & CXL_DVSEC_MEM_INFO_VALID)) {
		pci_err(pdev, "DVSEC range 1 size is not valid\n");
		return -ENXIO;
	}

	*size = ((u64)hi << 32) | (lo & CXL_DVSEC_MEM_SIZE_LOW_MASK);
	if (!*size) {
		pci_err(pdev, "DVSEC range 1 reports no device memory\n");
		return -ENXIO;
	}
	return 0;
}

static int cxl_accel_native_probe(struct pci_dev *pdev,
				  const struct pci_device_id *id)
{
	struct cxl_accel_native_dev *adev;
	struct resource res;
	u64 mem_size;
	int ret;

	adev = devm_kzalloc(&pdev->dev, sizeof(*adev), GFP_KERNEL);
	if (!adev)
		return -ENOMEM;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	pci_set_master(pdev);

	ret = pcim_iomap_regions(pdev, BIT(5), KBUILD_MODNAME);
	if (ret) {
		return ret;
	}
	adev->local_store_bar_vaddr = pcim_iomap_table(pdev)[5];
	adev->local_store_bar_start = pci_resource_start(pdev, 5);
	adev->local_store_bar_len = pci_resource_len(pdev, 5);

	adev->pdev = pdev;
	mutex_init(&adev->map_lock);
	cxl_accel_ctx_init(&adev->ctx, pdev);

	ret = cxl_accel_native_mem_size(pdev, &mem_size);
	if (ret)
		return ret;
	pci_info(pdev, "device memory size %#llx\n", mem_size);

	/* Device DPA */
	res = DEFINE_RES_MEM(0, mem_size);
	cxl_accel_ctx_set_resource(&adev->ctx, res, CXL_ACCEL_RES_DPA);

	/* Device RAM */
	res = DEFINE_RES_MEM_NAMED(0, mem_size, "ram");
	cxl_accel_ctx_set_resource(&adev->ctx, res, CXL_ACCEL_RES_RAM);

	/* The expected size of the CXL region to be created */
	cxl_accel_ctx_set_region_size(&adev->ctx, mem_size);
	cxl_accel_ctx_set_driver_hdm_cap(&adev->ctx);

	ret = cxl_accel_ctx_enable(&adev->ctx);
	if (ret)
		return ret;

	/*
	 * adev->ctx.region.vaddr is now a plain ioremap()'d kernel VA
	 * for the device's CXL-attached memory. A real driver would
	 * typically use it directly (DMA target, on-board scratch
	 * memory, command buffers, ...); this sketch just lets a host
	 * process mmap it instead, with no VM and no VFIO involved.
	 */
	adev->misc.minor = MISC_DYNAMIC_MINOR;
	adev->misc.parent = &pdev->dev;
	adev->misc.name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "cxl_accel%d",
					 pdev->dev.id);
	if (!adev->misc.name) {
		ret = -ENOMEM;
		goto err_disable_ctx;
	}
	adev->misc.fops = &cxl_accel_native_fops;
	adev->misc.groups = cxl_accel_peer_groups;

	ret = misc_register(&adev->misc);
	if (ret)
		goto err_disable_ctx;

	adev->local_misc.minor = MISC_DYNAMIC_MINOR;
	adev->local_misc.parent = &pdev->dev;
	adev->local_misc.name = devm_kasprintf(
		&pdev->dev, GFP_KERNEL, "cxl_accel_local%d", pdev->dev.id);
	if (!adev->local_misc.name) {
		ret = -ENOMEM;
		goto err_deregister_misc;
	}
	adev->local_misc.fops = &cxl_accel_native_local_fops;
	adev->local_misc.groups = cxl_accel_local_groups;

	ret = misc_register(&adev->local_misc);
	if (ret)
		goto err_deregister_misc;

	/* Not fatal: the link status attributes still work without it */
	ret = cxl_accel_link_init(adev);
	if (ret)
		dev_warn(&pdev->dev, "peer link interrupt unavailable: %d\n",
			 ret);

	pci_set_drvdata(pdev, adev);
	return 0;

// If local_misc fails to be registered, we also need to
// unregister the other misc to correctly tear down the
// whole device
err_deregister_misc:
	misc_deregister(&adev->misc);
err_disable_ctx:
	cxl_accel_ctx_disable(&adev->ctx);
	return ret;
}

static void cxl_accel_native_remove(struct pci_dev *pdev)
{
	struct cxl_accel_native_dev *adev = pci_get_drvdata(pdev);

	cxl_accel_link_fini(adev);
	cxl_accel_zap_mappings(adev);
	misc_deregister(&adev->local_misc);
	misc_deregister(&adev->misc);
	cxl_accel_ctx_disable(&adev->ctx);
}

static const struct pci_device_id cxl_accel_native_table[] = {
	{ PCI_VDEVICE(INTEL, 0xd94) },
	{}
};
MODULE_DEVICE_TABLE(pci, cxl_accel_native_table);

static struct pci_driver cxl_accel_native_driver = {
	.name = KBUILD_MODNAME,
	.id_table = cxl_accel_native_table,
	.probe = cxl_accel_native_probe,
	.remove = cxl_accel_native_remove,
	.dev_groups = cxl_accel_link_groups,
};
module_pci_driver(cxl_accel_native_driver);

// TODO: module author credit?
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Zhi Wang <zhiw@nvidia.com>");
MODULE_DESCRIPTION("Sample native host driver for CXL type-2 accelerators");
MODULE_IMPORT_NS(CXL_ACCEL);
