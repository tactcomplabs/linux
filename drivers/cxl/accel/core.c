// SPDX-License-Identifier: GPL-2.0-only
/*
 * Device-agnostic enablement sequence for CXL type-2 (accelerator)
 * devices, factored out of the VFIO CXL variant driver so that a
 * native host driver can drive the same endpoint without going
 * through VFIO/a guest at all. See drivers/vfio/pci/vfio_cxl_core.c
 * for the guest-facing consumer of this API, and
 * drivers/cxl/accel/native.c for a host-side consumer.
 */

#include <linux/cxl_accel_core.h>
#include <linux/cxl_accel_pci.h>
#include <linux/module.h>
#include <linux/pci.h>

static int cxl_accel_get_hpa_and_dpa(struct cxl_accel_ctx *ctx)
{
	struct pci_dev *pdev = ctx->pdev;
	u64 max;

	ctx->cxlrd = cxl_get_hpa_freespace(ctx->endpoint, 1,
					   CXL_DECODER_F_RAM |
					   CXL_DECODER_F_TYPE2,
					   &max);
	if (IS_ERR(ctx->cxlrd)) {
		pci_err(pdev, "Fail to get HPA space.\n");
		return PTR_ERR(ctx->cxlrd);
	}

	if (max < ctx->region.size) {
		pci_err(pdev, "No enough free HPA space %llu < %llu\n",
			max, ctx->region.size);
		return -ENOSPC;
	}

	ctx->cxled = cxl_request_dpa(ctx->endpoint, true, ctx->region.size,
				    ctx->region.size);
	if (IS_ERR(ctx->cxled)) {
		pci_err(pdev, "Fail to request DPA\n");
		return PTR_ERR(ctx->cxled);
	}

	return 0;
}

static int cxl_accel_create_region(struct cxl_accel_ctx *ctx)
{
	struct pci_dev *pdev = ctx->pdev;
	resource_size_t start, end;
	int ret;

	ret = cxl_accel_request_resource(ctx->cxlds, true);
	if (ret) {
		pci_err(pdev, "Fail to request CXL resource\n");
		return ret;
	}

	if (!cxl_await_media_ready(ctx->cxlds)) {
		cxl_accel_set_media_ready(ctx->cxlds);
	} else {
		pci_err(pdev, "CXL media is not active\n");
		return ret;
	}

	ctx->cxlmd = devm_cxl_add_memdev(&pdev->dev, ctx->cxlds);
	if (IS_ERR(ctx->cxlmd)) {
		pci_err(pdev, "Fail to create CXL memdev\n");
		return PTR_ERR(ctx->cxlmd);
	}

	ctx->endpoint = cxl_acquire_endpoint(ctx->cxlmd);
	if (IS_ERR(ctx->endpoint)) {
		ret = PTR_ERR(ctx->endpoint);
		/*
		 * -ENXIO: cxl_mem has not attached the endpoint yet (we probed
		 * before it registered at boot). Defer so the probe is retried.
		 */
		if (ret == -ENXIO)
			ret = -EPROBE_DEFER;
		else
			pci_err(pdev, "Fail to acquire CXL endpoint\n");
		return ret;
	}

	ret = cxl_accel_get_hpa_and_dpa(ctx);
	if (ret)
		goto out;

	ctx->region.region = cxl_create_region(ctx->cxlrd, &ctx->cxled, 1);
	if (IS_ERR(ctx->region.region)) {
		ret = PTR_ERR(ctx->region.region);
		pci_err(pdev, "Fail to create CXL region\n");
		cxl_dpa_free(ctx->cxled);
		goto out;
	}

	cxl_accel_get_region_params(ctx->region.region, &start, &end);

	ctx->region.addr = start;
	ctx->region.vaddr = ioremap(start, end - start);
	if (!ctx->region.addr) {
		pci_err(pdev, "Fail to map CXL region\n");
		cxl_region_detach(ctx->cxled);
		cxl_dpa_free(ctx->cxled);
		goto out;
	}
out:
	cxl_release_endpoint(ctx->cxlmd, ctx->endpoint);
	return ret;
}

/* Standard CXL type-2 driver initialization sequence. */
static int cxl_accel_setup(struct cxl_accel_ctx *ctx, u16 dvsec)
{
	struct pci_dev *pdev = ctx->pdev;
	u32 count;
	u64 offset, size;
	int ret;

	ctx->cxlds = cxl_accel_state_create(&pdev->dev, ctx->caps);
	if (IS_ERR(ctx->cxlds))
		return PTR_ERR(ctx->cxlds);

	cxl_accel_set_dvsec(ctx->cxlds, dvsec);
	cxl_accel_set_serial(ctx->cxlds, pdev->dev.id);

	cxl_accel_set_resource(ctx->cxlds, ctx->dpa_res, CXL_ACCEL_RES_DPA);
	cxl_accel_set_resource(ctx->cxlds, ctx->ram_res, CXL_ACCEL_RES_RAM);

	ret = cxl_pci_accel_setup_regs(pdev, ctx->cxlds);
	if (ret) {
		pci_err(pdev, "Fail to setup CXL accel regs\n");
		return ret;
	}

	ret = cxl_get_hdm_info(ctx->cxlds, &count, &offset, &size);
	if (ret)
		return ret;

	if (!count || !size) {
		pci_err(pdev, "Fail to find CXL HDM reg offset\n");
		return -ENODEV;
	}

	ctx->hdm_count = count;
	ctx->hdm_reg_offset = offset;
	ctx->hdm_reg_size = size;

	return cxl_accel_create_region(ctx);
}

static void cxl_accel_teardown(struct cxl_accel_ctx *ctx)
{
	if (ctx->region.region) {
		iounmap(ctx->region.vaddr);
		cxl_region_detach(ctx->cxled);
	}

	if (ctx->cxled)
		cxl_dpa_free(ctx->cxled);
}

void cxl_accel_ctx_init(struct cxl_accel_ctx *ctx, struct pci_dev *pdev)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->pdev = pdev;
}
EXPORT_SYMBOL_NS_GPL(cxl_accel_ctx_init, CXL_ACCEL);

/*
 * Configure the resource required by the kernel CXL core: device DPA
 * and device RAM size.
 */
void cxl_accel_ctx_set_resource(struct cxl_accel_ctx *ctx, struct resource res,
				enum accel_resource type)
{
	switch (type) {
	case CXL_ACCEL_RES_DPA:
		ctx->dpa_size = res.end - res.start + 1;
		ctx->dpa_res = res;
		break;

	case CXL_ACCEL_RES_RAM:
		ctx->ram_res = res;
		break;

	default:
		WARN(1, "invalid resource type: %d\n", type);
		break;
	}
}
EXPORT_SYMBOL_NS_GPL(cxl_accel_ctx_set_resource, CXL_ACCEL);

/* Configure the expected CXL region size to be created. */
void cxl_accel_ctx_set_region_size(struct cxl_accel_ctx *ctx, u64 size)
{
	if (WARN_ON(size > ctx->dpa_size))
		return;

	if (WARN_ON(ctx->region.region))
		return;

	ctx->region.size = size;
}
EXPORT_SYMBOL_NS_GPL(cxl_accel_ctx_set_region_size, CXL_ACCEL);

/* Configure the driver cap required by the kernel CXL core. */
void cxl_accel_ctx_set_driver_hdm_cap(struct cxl_accel_ctx *ctx)
{
	ctx->caps |= CXL_ACCEL_DRIVER_CAP_HDM;
}
EXPORT_SYMBOL_NS_GPL(cxl_accel_ctx_set_driver_hdm_cap, CXL_ACCEL);

int cxl_accel_ctx_enable(struct cxl_accel_ctx *ctx)
{
	u16 dvsec;

	dvsec = pci_find_dvsec_capability(ctx->pdev, PCI_VENDOR_ID_CXL,
					  CXL_DVSEC_PCIE_DEVICE);
	if (!dvsec)
		return -ENODEV;

	if (!ctx->region.size)
		return -EINVAL;

	return cxl_accel_setup(ctx, dvsec);
}
EXPORT_SYMBOL_NS_GPL(cxl_accel_ctx_enable, CXL_ACCEL);

void cxl_accel_ctx_disable(struct cxl_accel_ctx *ctx)
{
	cxl_accel_teardown(ctx);
}
EXPORT_SYMBOL_NS_GPL(cxl_accel_ctx_disable, CXL_ACCEL);

// TODO: module credits? Do these matter?
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Zhi Wang <zhiw@nvidia.com>");
MODULE_DESCRIPTION("Device-agnostic core for CXL type-2 (accelerator) devices");
MODULE_IMPORT_NS(CXL);
