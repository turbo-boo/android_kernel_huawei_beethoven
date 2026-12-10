/* Copyright (c) 2013-2014, Hisilicon Tech. Co., Ltd. All rights reserved.
*
* This program is free software; you can redistribute it and/or modify
* it under the terms of the GNU General Public License version 2 and
* only version 2 as published by the Free Software Foundation.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.	See the
* GNU General Public License for more details.
*
*/

#include <linux/highmem.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <asm/cacheflush.h>
#include "hisi_overlay_utils.h"
#include "hisi_dpe_utils.h"

/*
 * Vulkan AFBC images use a tight layout: the body starts right after the header
 * (1K aligned) and rows are only 16-pixel aligned, unlike gralloc's 64-pixel rows
 * and 4K body offset. Derive the real layout from the first header entry. The DSS
 * needs 64-byte aligned header rows, so narrower headers are re-strided into a
 * shadow buffer once the acquire fence has signalled. The online and offline
 * composers run concurrently, so each keeps its own shadow state. The DSS adds the
 * body offsets to the header pointer without wrapping, so both shadows are reserved
 * before the boot framebuffer, below every buffer that can be rebased onto them.
 * The buffers belong to the DSS as a whole, not to whichever framebuffer probed
 * first, and are released once the last user unbinds.
 */
#define AFBC_SHADOW_SLOTS	8
#define AFBC_SHADOW_SLOT_SIZE	(SZ_256K + SZ_32K)

struct afbc_shadow_job {
	struct ion_handle *src;
	void *dst;
	uint32_t row, pitch, rows, hdr, iova;
};

struct afbc_shadow {
	struct ion_handle *handle;
	void *va;
	uint32_t iova;
	uint32_t next;
	struct afbc_shadow_job jobs[AFBC_SHADOW_SLOTS];
	uint32_t njobs;
};

static struct afbc_shadow afbc_shadows[2];
static struct ion_client *afbc_shadow_client;
static uint32_t afbc_shadow_users;

static struct afbc_shadow *hisi_afbc_shadow_get(struct hisi_fb_data_type *hisifd)
{
	return &afbc_shadows[hisifd->index == AUXILIARY_PANEL_IDX];
}

static void hisi_afbc_shadow_free(struct afbc_shadow *sh)
{
	uint32_t i;

	for (i = 0; i < sh->njobs; i++)
		ion_free(afbc_shadow_client, sh->jobs[i].src);
	sh->njobs = 0;
	sh->next = 0;

	if (!sh->handle)
		return;

	ion_unmap_iommu(afbc_shadow_client, sh->handle);
	ion_unmap_kernel(afbc_shadow_client, sh->handle);
	ion_free(afbc_shadow_client, sh->handle);
	sh->handle = NULL;
	sh->va = NULL;
	sh->iova = 0;
}

static bool hisi_afbc_shadow_init(struct afbc_shadow *sh)
{
	struct iommu_map_format fmt;
	struct ion_handle *handle;
	void *va;

	if (sh->handle)
		return true;
	if (!afbc_shadow_client)
		return false;

	handle = ion_alloc(afbc_shadow_client, AFBC_SHADOW_SLOTS * AFBC_SHADOW_SLOT_SIZE,
		PAGE_SIZE, ION_HEAP(ION_SYSTEM_HEAP_ID), 0);
	if (IS_ERR_OR_NULL(handle))
		return false;
	va = ion_map_kernel(afbc_shadow_client, handle);
	if (IS_ERR_OR_NULL(va))
		goto err_free;
	memset(&fmt, 0, sizeof(fmt));
	if (ion_map_iommu(afbc_shadow_client, handle, &fmt))
		goto err_unmap;

	sh->va = va;
	sh->iova = fmt.iova_start;
	sh->handle = handle;
	return true;

err_unmap:
	ion_unmap_kernel(afbc_shadow_client, handle);
err_free:
	ion_free(afbc_shadow_client, handle);
	return false;
}

int hisi_afbc_shadow_bind(void)
{
	if (!afbc_shadow_client) {
		afbc_shadow_client = hisi_ion_client_create("hisi_afbc_shadow");
		if (IS_ERR_OR_NULL(afbc_shadow_client)) {
			afbc_shadow_client = NULL;
			return -ENOMEM;
		}
	}
	afbc_shadow_users++;
	return 0;
}

void hisi_afbc_shadow_unbind(void)
{
	if (!afbc_shadow_users)
		return;
	if (--afbc_shadow_users)
		return;

	hisi_afbc_shadow_free(&afbc_shadows[0]);
	hisi_afbc_shadow_free(&afbc_shadows[1]);
	ion_client_destroy(afbc_shadow_client);
	afbc_shadow_client = NULL;
}

void hisi_afbc_shadow_reserve(struct hisi_fb_data_type *hisifd)
{
	uint32_t i;

	for (i = 0; i < ARRAY_SIZE(afbc_shadows); i++) {
		if (hisi_afbc_shadow_init(&afbc_shadows[i]))
			continue;
		HISI_FB_ERR("fb%d, failed to reserve afbc shadow %u\n", hisifd->index, i);
		hisi_afbc_shadow_free(&afbc_shadows[0]);
		hisi_afbc_shadow_free(&afbc_shadows[1]);
		return;
	}
}

void hisi_afbc_shadow_copy(struct hisi_fb_data_type *hisifd)
{
	struct afbc_shadow *sh = hisi_afbc_shadow_get(hisifd);
	struct sg_mapping_iter miter;
	struct sg_table *table;
	uint32_t j, off, n, len;

	for (j = 0; j < sh->njobs; j++) {
		struct afbc_shadow_job *job = &sh->jobs[j];

		table = ion_sg_table(afbc_shadow_client, job->src);
		if (!IS_ERR_OR_NULL(table)) {
			off = 0;
			sg_miter_start(&miter, table->sgl, table->nents, SG_MITER_FROM_SG | SG_MITER_ATOMIC);
			while ((off < job->row * job->rows) && sg_miter_next(&miter)) {
				__flush_dcache_area(miter.addr, miter.length);
				for (n = 0; (n < miter.length) && (off < job->row * job->rows); n += len, off += len) {
					len = min_t(uint32_t, miter.length - n, job->row - off % job->row);
					memcpy(job->dst + off / job->row * job->pitch + off % job->row,
						miter.addr + n, len);
				}
			}
			sg_miter_stop(&miter);
			/* padding blocks decode as solid, so no payload is fetched for them */
			for (n = 0; n < job->rows; n++) {
				uint32_t *e = job->dst + n * job->pitch;
				uint32_t k;

				memset((void *)e + job->row, 0, job->pitch - job->row);
				/* body offsets are relative to the header base, which moved */
				for (k = 0; k < job->row / sizeof(uint32_t); k += 4)
					if (e[k])
						e[k] += job->hdr - job->iova;
			}
			__flush_dcache_area(job->dst, job->pitch * job->rows);
		}
		ion_free(afbc_shadow_client, job->src);
	}
	sh->njobs = 0;
}

void hisi_afbc_fix_payload_addr(struct hisi_fb_data_type *hisifd,
	dss_overlay_t *pov_req, dss_overlay_block_t *blocks)
{
	struct afbc_shadow *sh = hisi_afbc_shadow_get(hisifd);
	struct ion_handle *handle;
	struct sg_table *table;
	struct afbc_shadow_job *job;
	uint32_t m, i, off0, hdr_size, bw, bh, slot;
	void *va;

	/* drop jobs left behind by a frame that failed before its fence wait */
	for (i = 0; i < sh->njobs; i++)
		ion_free(afbc_shadow_client, sh->jobs[i].src);
	sh->njobs = 0;

	for (m = 0; m < pov_req->ov_block_nums; m++) {
		for (i = 0; i < blocks[m].layer_nums; i++) {
			dss_layer_t *layer = &blocks[m].layer_infos[i];

			if (!(layer->need_cap & CAP_AFBCD) || (layer->img.shared_fd < 0))
				continue;

			handle = ion_import_dma_buf(afbc_shadow_client, layer->img.shared_fd);
			if (IS_ERR_OR_NULL(handle))
				continue;
			off0 = 0;
			table = ion_sg_table(afbc_shadow_client, handle);
			if (!IS_ERR_OR_NULL(table) && table->sgl) {
				va = kmap_atomic(sg_page(table->sgl));
				__flush_dcache_area(va, sizeof(off0));
				off0 = *(uint32_t *)va;
				kunmap_atomic(va);
			}

			if ((off0 >= layer->img.buf_size) || (off0 & (AFBC_PAYLOAD_ADDR_ALIGN_32 - 1)))
				goto put;
			bh = layer->img.height / AFBC_BLOCK_ALIGN;
			for (bw = layer->img.width / AFBC_BLOCK_ALIGN; bw > 0; bw--) {
				hdr_size = ALIGN(bw * bh * AFBC_HEADER_STRIDE_BLOCK, AFBC_PAYLOAD_ADDR_ALIGN_32);
				if (hdr_size <= off0)
					break;
			}
			if (!bw)
				goto put;
			layer->img.afbc_payload_addr = layer->img.afbc_header_addr + off0;

			if ((hdr_size != off0) || (bw * AFBC_BLOCK_ALIGN >= layer->img.width) ||
				(bw * AFBC_BLOCK_ALIGN < layer->src_rect.x + layer->src_rect.w))
				goto put;
			/* a layer split across overlay blocks shares one shadow copy */
			for (slot = 0; slot < sh->njobs; slot++)
				if (sh->jobs[slot].hdr == layer->img.afbc_header_addr)
					break;
			if (slot < sh->njobs) {
				job = &sh->jobs[slot];
				ion_free(afbc_shadow_client, handle);
				goto apply;
			}
			if ((sh->njobs == AFBC_SHADOW_SLOTS) || !hisi_afbc_shadow_init(sh))
				goto put;
			job = &sh->jobs[sh->njobs];
			job->row = bw * AFBC_HEADER_STRIDE_BLOCK;
			job->pitch = ALIGN(job->row, AFBC_HEADER_STRIDE_ALIGN);
			job->rows = bh;
			if (job->pitch * job->rows > AFBC_SHADOW_SLOT_SIZE)
				goto put;

			slot = sh->next++ % AFBC_SHADOW_SLOTS;
			job->dst = sh->va + slot * AFBC_SHADOW_SLOT_SIZE;
			job->iova = sh->iova + slot * AFBC_SHADOW_SLOT_SIZE;
			job->hdr = layer->img.afbc_header_addr;
			job->src = handle;
			sh->njobs++;
apply:
			layer->img.width = bw * AFBC_BLOCK_ALIGN;
			layer->img.afbc_header_addr = job->iova;
			continue;
put:
			ion_free(afbc_shadow_client, handle);
		}
	}
}

static int hisi_get_ov_data_from_user(struct hisi_fb_data_type *hisifd,
	dss_overlay_t *pov_req, void __user *argp)
{
	int ret = 0;
	dss_overlay_block_t *pov_h_block_infos = NULL;

	if (NULL == hisifd) {
		HISI_FB_ERR("hisifd is NULL\n");
		return -EINVAL;
	}
	if (NULL == pov_req) {
		HISI_FB_ERR("pov_req is NULL\n");
		return -EINVAL;
	}

	if (NULL == argp) {
		HISI_FB_ERR("user data is invalid\n");
		return -EINVAL;
	}

	pov_h_block_infos = hisifd->ov_block_infos;

	ret = copy_from_user(pov_req, argp, sizeof(dss_overlay_t));
	if (ret) {
		HISI_FB_ERR("fb%d, copy_from_user failed!\n", hisifd->index);
		return -EINVAL;
	}

	pov_req->release_fence = -1;

	if ((pov_req->ov_block_nums <= 0) ||
		(pov_req->ov_block_nums > HISI_DSS_OV_BLOCK_NUMS)) {
		HISI_FB_ERR("fb%d, ov_block_nums(%d) is out of range!\n",
			hisifd->index, pov_req->ov_block_nums);
		return -EINVAL;
	}

	ret = copy_from_user(pov_h_block_infos, (dss_overlay_block_t *)pov_req->ov_block_infos_ptr,
		pov_req->ov_block_nums * sizeof(dss_overlay_block_t));
	if (ret) {
		HISI_FB_ERR("fb%d, dss_overlay_block_t copy_from_user failed!\n",
			hisifd->index);
		return -EINVAL;
	}

	ret = hisi_dss_check_userdata(hisifd, pov_req, pov_h_block_infos);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_check_userdata failed!\n", hisifd->index);
		return -EINVAL;
	}
	hisi_afbc_fix_payload_addr(hisifd, pov_req, pov_h_block_infos);
	pov_req->ov_block_infos_ptr = (uint64_t)pov_h_block_infos;

	return ret;
}

/*lint -e776 -e737 -e574*/
int hisi_check_vsync_timediff(struct hisi_fb_data_type *hisifd, dss_overlay_t *pov_req)
{
	ktime_t prepare_timestamp;
	uint64_t vsync_timediff;
	uint64_t timestamp;
	int ret;

	if (NULL == hisifd) {
		HISI_FB_ERR("hisi fd is invalid\n");
		return 0;
	}

	ret = hisifb_buf_sync_handle(hisifd, pov_req);
	if (ret < 0) {
		HISI_FB_ERR("fb%d, hisifb_buf_sync_handle failed! ret=%d\n", hisifd->index, ret);
		return -1;
	}
	hisi_afbc_shadow_copy(hisifd);

	timestamp = 4000000;
	if (g_dss_version_tag == FB_ACCEL_HI625x) {
		timestamp = 2000000;
	}

	if (is_mipi_video_panel(hisifd)) {
		vsync_timediff = (uint64_t)(hisifd->panel_info.xres + hisifd->panel_info.ldi.h_back_porch +
			hisifd->panel_info.ldi.h_front_porch + hisifd->panel_info.ldi.h_pulse_width) * (hisifd->panel_info.yres +
			hisifd->panel_info.ldi.v_back_porch + hisifd->panel_info.ldi.v_front_porch + hisifd->panel_info.ldi.v_pulse_width)	 *
			1000000000UL / hisifd->panel_info.pxl_clk_rate;

		prepare_timestamp = ktime_get();
		if ((ktime_to_ns(prepare_timestamp) > ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp))
			&& ((ktime_to_ns(prepare_timestamp) - ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp)) < (vsync_timediff - timestamp))
			&& (ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp_prev) != ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp))) {
			HISI_FB_DEBUG("fb%d, vsync_timediff=%llu, timestamp_diff=%llu.\n", hisifd->index,
				vsync_timediff, ktime_to_ns(prepare_timestamp) - ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp));
		} else {
			HISI_FB_DEBUG("fb%d, vsync_timediff=%llu.\n", hisifd->index, vsync_timediff);

			ret = hisi_vactive0_start_config(hisifd, pov_req);
			if (ret != 0) {
				HISI_FB_ERR("fb%d, hisi_vactive0_start_config failed! ret=%d\n", hisifd->index, ret);
				return -1;
			}
		}

		hisifd->vsync_ctrl.vsync_timestamp_prev = hisifd->vsync_ctrl.vsync_timestamp;
	}

	if (is_mipi_cmd_panel(hisifd) && (g_dss_version_tag == FB_ACCEL_KIRIN970)) {
		prepare_timestamp = ktime_get();
		if ((ktime_to_ns(prepare_timestamp) > ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp))
			&& (((ktime_to_ns(prepare_timestamp) - ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp)) > 15000000)
			|| ((ktime_to_ns(prepare_timestamp) - ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp)) < 2000000))) {
			mdelay(5);
			vsync_timediff = ktime_to_ns(prepare_timestamp) - ktime_to_ns(hisifd->vsync_ctrl.vsync_timestamp);
			HISI_FB_DEBUG("fb%d, vsync_timediff=%llu.\n", hisifd->index, vsync_timediff);
		}
	}

	return 0;
}

int hisi_overlay_pan_display(struct hisi_fb_data_type *hisifd)
{
	int ret = 0;
	struct fb_info *fbi = NULL;
	dss_overlay_t *pov_req = NULL;
	dss_overlay_t *pov_req_prev = NULL;
	dss_overlay_block_t *pov_h_block_infos = NULL;
	dss_overlay_block_t *pov_h_block = NULL;
	dss_layer_t *layer = NULL;
	dss_rect_ltrb_t clip_rect;
	dss_rect_t aligned_rect;
	bool rdma_stretch_enable = false;
	uint32_t offset = 0;
	uint32_t addr = 0;
	int hal_format = 0;
	uint32_t cmdlist_pre_idxs = 0;
	uint32_t cmdlist_idxs = 0;
	int enable_cmdlist = 0;
	bool has_base = false;

	if (NULL == hisifd) {
		HISI_FB_ERR("hisi fd is invalid\n");
		return -EINVAL;
	}
	fbi = hisifd->fbi;
	if (NULL == fbi) {
		HISI_FB_ERR("hisifd fbi is invalid\n");
		return -EINVAL;
	}

	pov_req = &(hisifd->ov_req);
	pov_req_prev = &(hisifd->ov_req_prev);

	if (!hisifd->panel_power_on) {
		HISI_FB_INFO("fb%d, panel is power off!", hisifd->index);
		return 0;
	}

	if (g_debug_ldi_underflow) {
		if (g_err_status & (DSS_PDP_LDI_UNDERFLOW | DSS_SDP_LDI_UNDERFLOW))
			return 0;
	}

	offset = fbi->var.xoffset * (fbi->var.bits_per_pixel >> 3) +
		fbi->var.yoffset * fbi->fix.line_length;
	addr = fbi->fix.smem_start + offset;
	if (!fbi->fix.smem_start) {
		HISI_FB_ERR("fb%d, smem_start is null!\n", hisifd->index);
		return -EINVAL;
	}

	if (fbi->fix.smem_len <= 0) {
		HISI_FB_ERR("fb%d, smem_len(%d) is out of range!\n",
			hisifd->index, fbi->fix.smem_len);
		return -EINVAL;
	}

	hal_format = hisi_get_hal_format(fbi);
	if (hal_format < 0) {
		HISI_FB_ERR("fb%d, not support this fb_info's format!\n", hisifd->index);
		return -EINVAL;
	}

	enable_cmdlist = g_enable_ovl_cmdlist_online;
	if ((hisifd->index == EXTERNAL_PANEL_IDX) && hisifd->panel_info.fake_external)
		enable_cmdlist = 0;

	hisifb_activate_vsync(hisifd);

	ret = hisi_vactive0_start_config(hisifd, pov_req);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_vactive0_start_config failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}

	if (g_debug_ovl_online_composer == 1) {
		HISI_FB_INFO("offset=%u.\n", offset);
		dumpDssOverlay(hisifd, pov_req);
	}

	memset(pov_req, 0, sizeof(dss_overlay_t));
	pov_req->ov_block_infos_ptr = (uint64_t)(&(hisifd->ov_block_infos));
	pov_req->ov_block_nums = 1;
	pov_req->ovl_idx = DSS_OVL0;
	pov_req->dirty_rect.x = 0;
	pov_req->dirty_rect.y = 0;
	pov_req->dirty_rect.w = fbi->var.xres;
	pov_req->dirty_rect.h = fbi->var.yres;

	pov_req->res_updt_rect.x = 0;
	pov_req->res_updt_rect.y = 0;
	pov_req->res_updt_rect.w = fbi->var.xres;
	pov_req->res_updt_rect.h = fbi->var.yres;
	pov_req->release_fence = -1;

	pov_h_block_infos = (dss_overlay_block_t *)(pov_req->ov_block_infos_ptr);
	pov_h_block = &(pov_h_block_infos[0]);
	pov_h_block->layer_nums = 1;

	layer = &(pov_h_block->layer_infos[0]);
	layer->img.format = hal_format;
	layer->img.width = fbi->var.xres;
	layer->img.height = fbi->var.yres;
	layer->img.bpp = fbi->var.bits_per_pixel >> 3;
	layer->img.stride = fbi->fix.line_length;
	layer->img.buf_size = layer->img.stride * layer->img.height;
	layer->img.phy_addr = addr;
	layer->img.vir_addr = addr;
	layer->img.mmu_enable = 1;
	layer->img.shared_fd = -1;
	layer->src_rect.x = 0;
	layer->src_rect.y = 0;
	layer->src_rect.w = fbi->var.xres;
	layer->src_rect.h = fbi->var.yres;
	layer->dst_rect.x = 0;
	layer->dst_rect.y = 0;
	layer->dst_rect.w = fbi->var.xres;
	layer->dst_rect.h = fbi->var.yres;
	layer->transform = HISI_FB_TRANSFORM_NOP;
	layer->blending = HISI_FB_BLENDING_NONE;
	layer->glb_alpha = 0xFF;
	layer->color = 0x0;
	layer->layer_idx = 0x0;
	layer->chn_idx = DSS_RCHN_D2;
	layer->need_cap = 0;

	hisi_dss_handle_cur_ovl_req(hisifd, pov_req);

	ret = hisi_dss_module_init(hisifd);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_module_init failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}

	hisi_mmbuf_info_get_online(hisifd);

	if (enable_cmdlist) {
		hisifd->set_reg = hisi_cmdlist_set_reg;

		hisi_cmdlist_data_get_online(hisifd);

		ret = hisi_cmdlist_get_cmdlist_idxs(pov_req_prev, &cmdlist_pre_idxs, NULL);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_cmdlist_get_cmdlist_idxs pov_req_prev failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		ret = hisi_cmdlist_get_cmdlist_idxs(pov_req, &cmdlist_pre_idxs, &cmdlist_idxs);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_cmdlist_get_cmdlist_idxs pov_req failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		hisi_cmdlist_add_nop_node(hisifd, cmdlist_pre_idxs, 0, 0);
		hisi_cmdlist_add_nop_node(hisifd, cmdlist_idxs, 0, 0);
	} else {
		hisifd->set_reg = hisifb_set_reg;

		hisi_dss_mctl_mutex_lock(hisifd, pov_req->ovl_idx);
		cmdlist_pre_idxs = ~0;
	}

	hisi_dss_prev_module_set_regs(hisifd, pov_req_prev, cmdlist_pre_idxs, enable_cmdlist, NULL);

	hisi_dss_aif_handler(hisifd, pov_req, pov_h_block);

	ret = hisi_dss_ovl_base_config(hisifd, pov_req, NULL, NULL, pov_req->ovl_idx, 0);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_ovl_init failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}

	ret = hisi_ov_compose_handler(hisifd, pov_req, pov_h_block, layer, NULL, NULL,
		&clip_rect, &aligned_rect, &rdma_stretch_enable, &has_base, true, enable_cmdlist);
	if (ret != 0) {
		HISI_FB_ERR("hisi_ov_compose_handler failed! ret = %d\n", ret);
		goto err_return;
	}

	ret = hisi_dss_mctl_ov_config(hisifd, pov_req, pov_req->ovl_idx, has_base, true);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_mctl_config failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}

	if (hisifd->panel_info.dirty_region_updt_support) {
		ret= hisi_dss_dirty_region_dbuf_config(hisifd, pov_req);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_dss_dirty_region_dbuf_config failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}
	}

	ret = hisi_dss_post_scf_config(hisifd, pov_req);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_post_scf_config failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}


	ret = hisi_dss_ov_module_set_regs(hisifd, pov_req, pov_req->ovl_idx, enable_cmdlist, 0, 0, true);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_module_config failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}

	if (!g_fake_lcd_flag) {
		hisi_dss_unflow_handler(hisifd, pov_req, true);
	}

	if (enable_cmdlist) {
		//add taskend for share channel
		hisi_cmdlist_add_nop_node(hisifd, cmdlist_idxs, 0, 0);

		//remove ch cmdlist
		hisi_cmdlist_config_stop(hisifd, cmdlist_pre_idxs);

		cmdlist_idxs |= cmdlist_pre_idxs;
		hisi_cmdlist_flush_cache(hisifd, cmdlist_idxs);

		if (g_debug_ovl_cmdlist) {
			hisi_cmdlist_dump_all_node(hisifd, NULL, cmdlist_idxs);
		}

		hisi_cmdlist_config_start(hisifd, pov_req->ovl_idx, cmdlist_idxs, 0);
	} else {
		hisi_dss_mctl_mutex_unlock(hisifd, pov_req->ovl_idx);
	}

	if (hisifd->panel_info.dirty_region_updt_support) {
		hisi_dss_dirty_region_updt_config(hisifd, pov_req);
	}

	single_frame_update(hisifd);
	hisifb_frame_updated(hisifd);

	hisifb_deactivate_vsync(hisifd);

	hisifd->frame_count++;
	memcpy(&hisifd->ov_req_prev_prev, &hisifd->ov_req_prev, sizeof(dss_overlay_t));
	memcpy(&(hisifd->ov_block_infos_prev_prev), &(hisifd->ov_block_infos_prev),
		hisifd->ov_req_prev.ov_block_nums * sizeof(dss_overlay_block_t));
	hisifd->ov_req_prev_prev.ov_block_infos_ptr = (uint64_t)(&(hisifd->ov_block_infos_prev_prev));

	memcpy(&hisifd->ov_req_prev, pov_req, sizeof(dss_overlay_t));
	memcpy(&(hisifd->ov_block_infos_prev), &(hisifd->ov_block_infos),
		pov_req->ov_block_nums * sizeof(dss_overlay_block_t));
	hisifd->ov_req_prev.ov_block_infos_ptr = (uint64_t)(&(hisifd->ov_block_infos_prev));

	return 0;

err_return:
	if (is_mipi_cmd_panel(hisifd)) {
		hisifd->vactive0_start_flag = 1;
	} else {
		single_frame_update(hisifd);
	}
	hisifb_deactivate_vsync(hisifd);

	return ret;
}

int hisi_ov_online_play(struct hisi_fb_data_type *hisifd, void __user *argp)
{
	static int dss_free_buffer_refcount = 0;
	dss_overlay_t *pov_req = NULL;
	dss_overlay_t *pov_req_prev = NULL;
	dss_overlay_block_t *pov_h_block_infos = NULL;
	dss_overlay_block_t *pov_h_block = NULL;
	dss_layer_t *layer = NULL;
	dss_rect_ltrb_t clip_rect;
	dss_rect_t aligned_rect;
	bool rdma_stretch_enable = false;
	uint32_t cmdlist_pre_idxs = 0;
	uint32_t cmdlist_idxs = 0;
	int enable_cmdlist = 0;
	bool has_base = false;
	unsigned long flags = 0;
	int need_skip = 0;
	int i = 0;
	int m = 0;
	int ret = 0;
	uint32_t timediff = 0;
	bool vsync_time_checked = false;
	struct list_head lock_list;
	struct timeval tv0;
	struct timeval tv1;
	struct timeval tv2;
	struct timeval tv3;
	struct hisi_fb_data_type *fb1;

	if (NULL == hisifd) {
		HISI_FB_ERR("NULL Pointer!\n");
		return -EINVAL;
	}

	if (NULL == argp) {
		HISI_FB_ERR("NULL Pointer!\n");
		return -EINVAL;
	}

	fb1 = hisifd_list[EXTERNAL_PANEL_IDX];
	pov_req = &(hisifd->ov_req);
	pov_req_prev = &(hisifd->ov_req_prev);
	INIT_LIST_HEAD(&lock_list);

	if (!hisifd->panel_power_on) {
		HISI_FB_INFO("fb%d, panel is power off!\n", hisifd->index);
		return 0;
	}

	if (g_debug_ldi_underflow) {
		if (g_err_status & (DSS_PDP_LDI_UNDERFLOW | DSS_SDP_LDI_UNDERFLOW)) {
			msleep(HISI_DSS_COMPOSER_HOLD_TIME);
			return 0;
		}
	}

	if (g_debug_ovl_online_composer_return) {
		return 0;
	}

	if (g_debug_ovl_online_composer_timediff & 0x2) {
		hisifb_get_timestamp(&tv0);
	}

	enable_cmdlist = g_enable_ovl_cmdlist_online;
	if ((hisifd->index == EXTERNAL_PANEL_IDX) && hisifd->panel_info.fake_external) {
		enable_cmdlist = 0;
	}

	hisifb_activate_vsync(hisifd);

	hisifb_snd_cmd_before_frame(hisifd);

	if (g_debug_ovl_online_composer_timediff & 0x4) {
		hisifb_get_timestamp(&tv2);
	}

	ret = hisi_get_ov_data_from_user(hisifd, pov_req, argp);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_get_ov_data_from_user failed! ret=%d\n", hisifd->index, ret);
		need_skip = 1;
		goto err_return;
	}

	/* video panels keep the hisi_check_vsync_timediff() path below */
	if ((g_dss_version_tag == FB_ACCEL_HI365x) && is_mipi_cmd_panel(hisifd)) {
		ret = hisi_vactive0_start_config(hisifd, pov_req);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_vactive0_start_config failed! ret=%d\n", hisifd->index, ret);
			need_skip = 1;
			goto err_return;
		}
	} else {
		if (is_mipi_cmd_panel(hisifd) || (dss_free_buffer_refcount < 2)) {
			ret = hisi_vactive0_start_config(hisifd, pov_req);
			if (ret != 0) {
				HISI_FB_ERR("fb%d, hisi_vactive0_start_config failed! ret=%d\n", hisifd->index, ret);
				need_skip = 1;
				goto err_return;
			}
		}
	}

	if (g_debug_ovl_online_composer_timediff & 0x4) {
		hisifb_get_timestamp(&tv3);
		timediff = hisifb_timestamp_diff(&tv2, &tv3);
		if (timediff >= g_debug_ovl_online_composer_time_threshold)
			HISI_FB_ERR("ONLINE_VACTIVE_TIMEDIFF is %u us!\n", timediff);
	}

	down(&hisifd->blank_sem0);

	if (g_debug_ovl_online_composer == 1) {
		dumpDssOverlay(hisifd, pov_req);
	}

	ret = hisifb_layerbuf_lock(hisifd, pov_req, &lock_list);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisifb_layerbuf_lock failed! ret=%d\n", hisifd->index, ret);
		goto err_return;
	}

	hisi_dss_handle_cur_ovl_req(hisifd, pov_req);

	ret = hisi_dss_module_init(hisifd);
	if (ret != 0) {
		HISI_FB_ERR("fb%d, hisi_dss_module_init failed! ret = %d\n", hisifd->index, ret);
		goto err_return;
	}

	hisi_mmbuf_info_get_online(hisifd);

	if (enable_cmdlist) {
		hisifd->set_reg = hisi_cmdlist_set_reg;

		hisi_cmdlist_data_get_online(hisifd);

		ret = hisi_cmdlist_get_cmdlist_idxs(pov_req_prev, &cmdlist_pre_idxs, NULL);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_cmdlist_get_cmdlist_idxs pov_req_prev failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		ret = hisi_cmdlist_get_cmdlist_idxs(pov_req, &cmdlist_pre_idxs, &cmdlist_idxs);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_cmdlist_get_cmdlist_idxs pov_req failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		hisi_cmdlist_add_nop_node(hisifd, cmdlist_pre_idxs, 0, 0);
		hisi_cmdlist_add_nop_node(hisifd, cmdlist_idxs, 0, 0);
	} else {
		hisifd->set_reg = hisifb_set_reg;
		hisi_dss_mctl_mutex_lock(hisifd, pov_req->ovl_idx);
		cmdlist_pre_idxs = ~0;
	}

	hisi_dss_prev_module_set_regs(hisifd, pov_req_prev, cmdlist_pre_idxs, enable_cmdlist, NULL);

	pov_h_block_infos = (dss_overlay_block_t *)(pov_req->ov_block_infos_ptr);
	for (m = 0; m < pov_req->ov_block_nums; m++) {
		pov_h_block = &(pov_h_block_infos[m]);

		ret = hisi_dss_module_init(hisifd);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_dss_module_init failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		hisi_dss_aif_handler(hisifd, pov_req, pov_h_block);

		ret = hisi_dss_ovl_base_config(hisifd, pov_req, pov_h_block, NULL, pov_req->ovl_idx, m);
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_dss_ovl_init failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		/* Go through all layers */
		for (i = 0; i < pov_h_block->layer_nums; i++) {
			layer = &(pov_h_block->layer_infos[i]);
			memset(&clip_rect, 0, sizeof(dss_rect_ltrb_t));
			memset(&aligned_rect, 0, sizeof(dss_rect_ltrb_t));
			rdma_stretch_enable = false;

			ret = hisi_ov_compose_handler(hisifd, pov_req, pov_h_block, layer, NULL, NULL,
				&clip_rect, &aligned_rect, &rdma_stretch_enable, &has_base, true, enable_cmdlist);
			if (ret != 0) {
				HISI_FB_ERR("fb%d, hisi_ov_compose_handler failed! ret = %d\n", hisifd->index, ret);
				goto err_return;
			}
		}

		ret = hisi_dss_mctl_ov_config(hisifd, pov_req, pov_req->ovl_idx, has_base, (m == 0));
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_dss_mctl_config failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}

		if (m == 0) {
			if (hisifd->panel_info.dirty_region_updt_support) {
				ret= hisi_dss_dirty_region_dbuf_config(hisifd, pov_req);
				if (ret != 0) {
					HISI_FB_ERR("fb%d, hisi_dss_dirty_region_dbuf_config failed! ret = %d\n", hisifd->index, ret);
					goto err_return;
				}
			}

			ret = hisi_dss_post_scf_config(hisifd, pov_req);
			if (ret != 0) {
				HISI_FB_ERR("fb%d, hisi_dss_post_scf_config failed! ret = %d\n", hisifd->index, ret);
				goto err_return;
			}


			if (is_mipi_video_panel(hisifd) && (g_dss_version_tag != FB_ACCEL_HI625x)) {
				vsync_time_checked = true;
				ret = hisi_check_vsync_timediff(hisifd, pov_req);
				if (ret < 0) {
					goto err_return;
				}
			}
		}

		ret = hisi_dss_ov_module_set_regs(hisifd, pov_req, pov_req->ovl_idx, enable_cmdlist, 0, 0, (m == 0));
		if (ret != 0) {
			HISI_FB_ERR("fb%d, hisi_dss_module_config failed! ret = %d\n", hisifd->index, ret);
			goto err_return;
		}
	}

	hisi_sec_mctl_set_regs(hisifd);

	if (enable_cmdlist) {
		g_online_cmdlist_idxs |= cmdlist_idxs;
		//add taskend for share channel
		hisi_cmdlist_add_nop_node(hisifd, cmdlist_idxs, 0, 0);

		//remove ch cmdlist
		hisi_cmdlist_config_stop(hisifd, cmdlist_pre_idxs);

		cmdlist_idxs |= cmdlist_pre_idxs;
		hisi_cmdlist_flush_cache(hisifd, cmdlist_idxs);
	}

	if (!g_fake_lcd_flag) {
		hisi_dss_unflow_handler(hisifd, pov_req, true);
	}

	if (g_dss_version_tag == FB_ACCEL_HI365x) {
		if (is_mipi_cmd_panel(hisifd)) {
			ret = hisifb_buf_sync_handle(hisifd, pov_req);
			if (ret < 0) {
				HISI_FB_ERR("fb%d, hisifb_buf_sync_handle failed! ret=%d\n", hisifd->index, ret);
				goto err_return;
			}
			hisi_afbc_shadow_copy(hisifd);
		}
	} else {
		if (!vsync_time_checked) {
			ret = hisi_check_vsync_timediff(hisifd, pov_req);
			if (ret < 0) {
				goto err_return;
			}
		}
	}

	pov_req->release_fence = hisifb_buf_sync_create_fence(hisifd, ++hisifd->buf_sync_ctrl.timeline_max);
	if (pov_req->release_fence < 0) {
		HISI_FB_INFO("fb%d, hisi_create_fence failed! pov_req->release_fence = 0x%x\n", hisifd->index, pov_req->release_fence);
	} else if (hisifd->aod_function) {
		sys_close(pov_req->release_fence);
		pov_req->release_fence = -1;
	}

	spin_lock_irqsave(&hisifd->buf_sync_ctrl.refresh_lock, flags);
	hisifd->buf_sync_ctrl.refresh++;
	spin_unlock_irqrestore(&hisifd->buf_sync_ctrl.refresh_lock, flags);

	if (enable_cmdlist) {
		hisi_cmdlist_config_start(hisifd, pov_req->ovl_idx, cmdlist_idxs, 0);
	} else {
		hisi_dss_mctl_mutex_unlock(hisifd, pov_req->ovl_idx);
	}

	if (hisifd->panel_info.dirty_region_updt_support) {
		hisi_dss_dirty_region_updt_config(hisifd, pov_req);
	}

	/* cpu config drm layer */
	hisi_drm_layer_online_config(hisifd, pov_req_prev, pov_req);

	single_frame_update(hisifd);
	hisifb_frame_updated(hisifd);

	if (hisifd->ov_req_prev.release_fence >= 0)
		hisifd->ov_req_prev.retire_fence = pov_req->release_fence;

	if (copy_to_user((struct dss_overlay_t __user *)argp,
			&(hisifd->ov_req_prev), sizeof(dss_overlay_t))) {
		ret = -EFAULT;

		HISI_FB_ERR("fb%d, copy_to_user failed.\n", hisifd->index);
		if (hisifd->ov_req_prev.release_fence >= 0) {
			sys_close(hisifd->ov_req_prev.release_fence);
			hisifd->ov_req_prev.release_fence = -1;
		}
		goto err_return;
	}
	/* pass to hwcomposer handle, driver doesn't use it no longer */
	hisifd->ov_req_prev.release_fence = -1;
	hisifd->ov_req_prev.retire_fence = -1;

	hisifb_deactivate_vsync(hisifd);

	hisifb_layerbuf_flush(hisifd, &lock_list);

	if ((hisifd->index == PRIMARY_PANEL_IDX) && (dss_free_buffer_refcount > 1)) {
		if (!hisifd->fb_mem_free_flag) {
			hisifb_free_fb_buffer(hisifd);
			hisifd->fb_mem_free_flag = true;
		}

		if (g_logo_buffer_base && g_logo_buffer_size) {
			hisifb_free_logo_buffer(hisifd);
			HISI_FB_INFO("dss_free_buffer_refcount = %d !\n", dss_free_buffer_refcount);
		}

		/*wakeup DP when android system has been startup*/
		if (fb1 != NULL) {
			fb1->dp.dptx_gate = true;
			if (fb1->dp_wakeup != NULL) {
				fb1->dp_wakeup(fb1);
			}
		}
	}

	if (g_debug_ovl_online_composer == 2) {
		dumpDssOverlay(hisifd, pov_req);
	}

	if (g_debug_ovl_cmdlist && enable_cmdlist)
		hisi_cmdlist_dump_all_node(hisifd, NULL, cmdlist_idxs);

	hisifd->frame_count++;
	dss_free_buffer_refcount++;
	memcpy(&hisifd->ov_req_prev_prev, &hisifd->ov_req_prev, sizeof(dss_overlay_t));
	memcpy(&(hisifd->ov_block_infos_prev_prev), &(hisifd->ov_block_infos_prev),
		hisifd->ov_req_prev.ov_block_nums * sizeof(dss_overlay_block_t));
	hisifd->ov_req_prev_prev.ov_block_infos_ptr = (uint64_t)(&(hisifd->ov_block_infos_prev_prev));

	memcpy(&hisifd->ov_req_prev, pov_req, sizeof(dss_overlay_t));
	memcpy(&(hisifd->ov_block_infos_prev), &(hisifd->ov_block_infos),
		pov_req->ov_block_nums * sizeof(dss_overlay_block_t));
	hisifd->ov_req_prev.ov_block_infos_ptr = (uint64_t)(&(hisifd->ov_block_infos_prev));

	/* copy to ov_req_prev, don't need save it */
	pov_req->release_fence = -1;

	if (g_debug_ovl_online_composer_timediff & 0x2) {
		hisifb_get_timestamp(&tv1);
		timediff = hisifb_timestamp_diff(&tv0, &tv1);
		if (timediff >= g_debug_ovl_online_composer_time_threshold)  /*lint !e737*/
			HISI_FB_ERR("ONLINE_TIMEDIFF is %u us!\n", timediff);
	}
	up(&hisifd->blank_sem0);

	return 0;

err_return:
	if (is_mipi_cmd_panel(hisifd)) {
		hisifd->vactive0_start_flag = 1;
	}
	hisifb_layerbuf_lock_exception(hisifd, &lock_list);
	hisifb_deactivate_vsync(hisifd);
	if (!need_skip) {
		up(&hisifd->blank_sem0);
	}
	return ret;
}

/*lint +e776 +e737 +e574*/