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

#include <linux/cxl_accel_core.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/sizes.h>

struct cxl_accel_native_dev {
	struct pci_dev *pdev;
	struct cxl_accel_ctx ctx;
	struct miscdevice misc;
	struct miscdevice local_misc;
	void __iomem *local_store_bar_vaddr;
	resource_size_t local_store_bar_start;
	resource_size_t local_store_bar_len;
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
	unsigned long pfn = (adev->ctx.region.addr >> PAGE_SHIFT) + pgoff;
	unsigned long req_len = vma->vm_end - vma->vm_start;
	u64 req_start = pgoff << PAGE_SHIFT;

	if (req_start + req_len > adev->ctx.region.size)
		return -EINVAL;

	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

	return remap_pfn_range(vma, vma->vm_start, pfn, req_len,
			       vma->vm_page_prot);
}

static const struct file_operations cxl_accel_native_fops = {
	.owner	= THIS_MODULE,
	.mmap	= cxl_accel_native_mmap,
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

      vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
      vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);
      vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);

      return remap_pfn_range(vma, vma->vm_start, pfn, req_len,
                             vma->vm_page_prot);
}

static const struct file_operations cxl_accel_native_local_fops = {
      .owner  = THIS_MODULE,
      .mmap   = cxl_accel_native_local_mmap,
};

static int cxl_accel_native_probe(struct pci_dev *pdev,
				  const struct pci_device_id *id)
{
	struct cxl_accel_native_dev *adev;
	struct resource res;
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
	cxl_accel_ctx_init(&adev->ctx, pdev);

	/* Device DPA */
	res = DEFINE_RES_MEM(0, SZ_256M);
	cxl_accel_ctx_set_resource(&adev->ctx, res, CXL_ACCEL_RES_DPA);

	/* Device RAM */
	res = DEFINE_RES_MEM_NAMED(0, SZ_256M, "ram");
	cxl_accel_ctx_set_resource(&adev->ctx, res, CXL_ACCEL_RES_RAM);

	/* The expected size of the CXL region to be created */
	cxl_accel_ctx_set_region_size(&adev->ctx, SZ_256M);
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

	ret = misc_register(&adev->misc);
	if (ret)
		goto err_disable_ctx;

	adev->local_misc.minor = MISC_DYNAMIC_MINOR;
	adev->local_misc.parent = &pdev->dev;
	adev->local_misc.name = devm_kasprintf(&pdev->dev, GFP_KERNEL,
					"cxl_accel_local%d", pdev->dev.id);
	if (!adev->local_misc.name) {
		ret = -ENOMEM;
		goto err_deregister_misc;
	}
	adev->local_misc.fops = &cxl_accel_native_local_fops;

	ret = misc_register(&adev->local_misc);
	if (ret)
		goto err_deregister_misc;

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
	.name		= KBUILD_MODNAME,
	.id_table	= cxl_accel_native_table,
	.probe		= cxl_accel_native_probe,
	.remove		= cxl_accel_native_remove,
};
module_pci_driver(cxl_accel_native_driver);

// TODO: module author credit?
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Zhi Wang <zhiw@nvidia.com>");
MODULE_DESCRIPTION("Sample native host driver for CXL type-2 accelerators");
MODULE_IMPORT_NS(CXL_ACCEL);
