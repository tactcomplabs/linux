/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright(c) 2024 NVIDIA CORPORATION & AFFILIATES. All rights reserved */

#ifndef __CXL_ACCEL_CORE_H
#define __CXL_ACCEL_CORE_H

#include <linux/pci.h>
#include <linux/cxl_accel_mem.h>

/*
 * Result of standing up a CXL region on top of a type-2 endpoint: the
 * host-physical window the region decodes to, its kernel mapping, and
 * the cxl_region object itself.
 */
struct cxl_accel_region {
	u64 size;
	u64 addr;
	void *vaddr;
	struct cxl_region *region;
};

/*
 * Device-agnostic CXL type-2 (accelerator) enablement state.
 *
 * This is deliberately free of any notion of VFIO, a guest, or any
 * other consumer: it is exactly the state needed to walk a type-2
 * endpoint through DVSEC discovery, DPA/HPA negotiation, and CXL
 * region creation, the same way the CXL core does for type-3 memory
 * expanders. Front-end drivers (a VFIO variant driver exposing the
 * device to a guest, or a native host driver using the device
 * directly) embed this and build whatever exposure mechanism they
 * need on top of ctx.region.
 */
struct cxl_accel_ctx {
	struct pci_dev *pdev;

	u8 caps;
	u64 dpa_size;
	struct resource dpa_res;
	struct resource ram_res;

	u32 hdm_count;
	u64 hdm_reg_offset;
	u64 hdm_reg_size;

	struct cxl_dev_state *cxlds;
	struct cxl_memdev *cxlmd;
	struct cxl_root_decoder *cxlrd;
	struct cxl_port *endpoint;
	struct cxl_endpoint_decoder *cxled;

	struct cxl_accel_region region;
};

void cxl_accel_ctx_init(struct cxl_accel_ctx *ctx, struct pci_dev *pdev);
void cxl_accel_ctx_set_resource(struct cxl_accel_ctx *ctx, struct resource res,
				enum accel_resource type);
void cxl_accel_ctx_set_region_size(struct cxl_accel_ctx *ctx, u64 size);
void cxl_accel_ctx_set_driver_hdm_cap(struct cxl_accel_ctx *ctx);

/* Runs the standard CXL type-2 enablement sequence and creates ctx->region. */
int cxl_accel_ctx_enable(struct cxl_accel_ctx *ctx);
void cxl_accel_ctx_disable(struct cxl_accel_ctx *ctx);

#endif /* __CXL_ACCEL_CORE_H */
