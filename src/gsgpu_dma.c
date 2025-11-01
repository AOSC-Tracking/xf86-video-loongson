/*
 * Copyright (C) 2022 Loongson Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Authors:
 *    wuqianhai <wuqianhai@loongson.cn>
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <xf86str.h>
#include <xf86Crtc.h>
#include <xf86drm.h>

#include "driver.h"
#include "dumb_bo.h"

#include "loongson_prime.h"
#include "loongson_exa.h"
#include "loongson_buffer.h"
#include "gsgpu_bo_helper.h"
#include "gsgpu_dma.h"
#include "gsgpu_tearfree.h"
#include "loongson_scanout.h"

#define GSGPU_CMD_NOP 0x80
#define GSGPU_CMD_WRITE 0x81
#define GSGPU_CMD_INDIRECT 0x82
#define GSGPU_CMD_FENCE 0x83
#define GSGPU_CMD_TRAP 0x84
#define GSGPU_CMD_POLL 0x85

#define GSGPU_CMD_XDMA_COPY 0xc0

#define GSGPU_CMD_XDMA_FORMAT_RGBA8 0
#define GSGPU_CMD_XDMA_FORMAT_RGBA16 1
#define GSGPU_CMD_XDMA_FORMAT_RG8 10
#define GSGPU_CMD_XDMA_FORMAT_RG16 11
#define GSGPU_CMD_XDMA_FORMAT_R8 20
#define GSGPU_CMD_XDMA_FORMAT_R16 21
#define GSGPU_CMD_XDMA_FORMAT_RGB10A2 30
#define GSGPU_CMD_XDMA_FORMAT_RGB5A1 33
#define GSGPU_CMD_XDMA_FORMAT_R5G6B5 34
#define GSGPU_CMD_XDMA_FORMAT_D16 36
#define GSGPU_CMD_XDMA_FORMAT_D24 37
#define GSGPU_CMD_XDMA_FORMAT_D24S8 39
#define GSGPU_CMD_XDMA_FORMAT_S8 41

#define GSGPU_CMD_XDMA_MODE_L2L 1
#define GSGPU_CMD_XDMA_MODE_L2T 2
#define GSGPU_CMD_XDMA_MDOE_T2L 3
#define GSGPU_CMD_XDMA_MODE_MSAA 4
#define GSGPU_CMD_XDMA_MODE_MIPMAP 5
#define GSGPU_CMD_XDMA_MODE_MEMSET 7

#define GSGPU_CMD_XDMA_SUB_MODE_DEFAULT 0
#define GSGPU_CMD_XDMA_SUB_MODE_TILED_4X4 0
#define GSGPU_CMD_XDMA_SUB_MODE_TILED_8X8 1

#define GSGPU_CMD_XDMA_SUB_MODE_PAGE_GEN_PTEPDE 0x1
#define GSGPU_CMD_XDMA_SUB_MODE_PAGE_SIZE_4K (0x0 << 1)
#define GSGPU_CMD_XDMA_SUB_MODE_PAGE_SIZE_16K (0x1 << 1)
#define GSGPU_CMD_XDMA_SUB_MODE_PAGE_SIZE_2M (0x2 << 1)
#define GSGPU_CMD_XDMA_SUB_MODE_PAGE_SIZE_32M (0x3 << 1)

#define GSGPU_CMD_XDMA_BODY_NR (8)

#define BUFFER_SIZE (16 * 1024)
#define BUFFER_ALIGN (16 * 1024)

#define GSGPU_DMA_IP_NUM 2
#define GSGPU_DMA_RESOURCE_MAX (5 * 2)
#define GSGPU_LOW_ADDRESS(x) (uint32_t)(0xffffffff & x)
#define GSGPU_HIGH_ADDRESS(x) (uint32_t)((0xffffffff00000000 & x) >> 32)

static inline int
gsgpu_bo_alloc_and_map(gsgpu_device_handle dev, unsigned size,
                       unsigned alignment, unsigned heap,
                       uint64_t flags,
                       gsgpu_bo_handle *bo, void **cpu,
                       uint64_t *mc_address,
                       gsgpu_va_handle *va_handle)
{
    struct gsgpu_bo_alloc_request request = {};
    gsgpu_bo_handle buf_handle;
    gsgpu_va_handle handle;
    uint64_t vmc_addr;
    int r;

    request.alloc_size = size;
    request.phys_alignment = alignment;
    request.preferred_heap = heap;
    request.flags = flags;

    r = gsgpu_bo_alloc(dev, &request, &buf_handle);
    if (r)
        return r;

    r = gsgpu_va_range_alloc(dev,
                             gsgpu_gpu_va_range_general,
                             size, alignment, 0, &vmc_addr,
                             &handle, 0);
    if (r)
        goto error_va_alloc;

    r = gsgpu_bo_va_op(buf_handle, 0, size, vmc_addr,
                       0, GSGPU_VA_OP_MAP);
    if (r)
        goto error_va_map;

    r = gsgpu_bo_cpu_map(buf_handle, cpu);
    if (r)
        goto error_cpu_map;

    *bo = buf_handle;
    *mc_address = vmc_addr;
    *va_handle = handle;

    return 0;

error_cpu_map:
    gsgpu_bo_cpu_unmap(buf_handle);

error_va_map:
    gsgpu_bo_va_op(buf_handle, 0, size, vmc_addr, 0,
                   GSGPU_VA_OP_UNMAP);

error_va_alloc:
    gsgpu_bo_free(buf_handle);
    return r;
}

static inline int
gsgpu_bo_unmap_and_free(gsgpu_bo_handle bo,
                        gsgpu_va_handle va_handle,
                        uint64_t mc_addr, uint64_t size)
{
    gsgpu_bo_cpu_unmap(bo);
    gsgpu_bo_va_op(bo, 0, size, mc_addr, 0, GSGPU_VA_OP_UNMAP);
    gsgpu_va_range_free(va_handle);
    gsgpu_bo_free(bo);

    return 0;
}

struct gsgpu_dma_engine_cmd_body
{
    union
    {
        uint32_t data_size;
        struct
        {
            uint16_t width;
            uint16_t height;
        } size;
    };
    uint32_t src_lo;
    uint32_t src_hi;
    uint32_t dst_lo;
    uint32_t dst_hi;
    uint32_t src_stride;
    uint32_t dst_stride;
    union
    {
        uint32_t val;
        struct
        {
            uint32_t : 12;
            uint32_t rd : 5;
            uint32_t rd_en : 1;
            uint32_t : 2;
            uint32_t wr : 5;
            uint32_t wr_en : 1;
            uint32_t : 0;
        };
    } sema;
};

struct gsgpu_dma_engine_cmd_desc
{
    union
    {
        uint32_t val;
        struct
        {
            uint32_t opcode : 8;
            uint32_t format : 8;
            uint32_t length : 8;
            uint32_t opmode : 4;
            uint32_t sub_mode : 4;
        } sec;
    } header0;

    struct gsgpu_dma_engine_cmd_body body0;
};

struct gsgpu_dma_engine_bo_rec
{
    gsgpu_bo_handle bo_handle;
    gsgpu_va_handle bo_va_handle;
    uint64_t bo_va;
};

typedef struct gsgpu_dma_engine_bo_rec *gsgpu_dma_engine_bo_ptr;

struct gsgpu_dma_engine_crtc_rec
{
    Bool gsgpu_crtc_dma_enable;
    struct gsgpu_dma_engine_bo_rec front_bo[2];
    struct gsgpu_dma_engine_bo_rec back_bo;
    int size;
    uint32_t fb_id[2];
    uint32_t scanout_id;
};

typedef struct gsgpu_dma_engine_crtc_rec *gsgpu_dma_engine_crtc_rec_ptr;

struct gsgpu_dme_engine_rec
{
    Bool gsgpu_dma_enable;
    int gsgpu_hw_ip;
    ScreenPtr pScreen;
    gsgpu_device_handle device_handle;
    gsgpu_context_handle context_handle;
    gsgpu_bo_handle *resources;
    struct gsgpu_cs_ib_info *ib_info;
    struct gsgpu_cs_request *ibs_request;
    void *ib_ptr;
    uint64_t ib_bo_va;
    gsgpu_bo_handle ib_handle;
    gsgpu_va_handle ib_va_handle;
    gsgpu_bo_handle *all_res;

    uint32_t *lgpkt;
    struct drm_gsgpu_info_hw_ip hw_ip_info;
    int instance;

    struct gsgpu_dma_engine_crtc_rec crtc;
};

typedef struct gsgpu_dme_engine_rec *gsgpu_dme_engine_ptr;

#define GSGPU_DMA_CMD_LEN (sizeof(struct gsgpu_dma_engine_cmd_body) / sizeof(uint32_t) + 1)
static int gsgpu_rescouces_update(gsgpu_dme_engine_ptr dma_ptr, gsgpu_bo_handle bo, Bool f_add);

static int gsgpu_dma_enigne_import_bo(drmmode_ptr drmmode,
                                      drmmode_bo *bo,
                                      uint32_t *fb_id,
                                      int index)
{
    ScrnInfoPtr pScrn = drmmode->scrn;
    uint32_t kms_handle;
    uint32_t pitch;
    int ret = -1;

    kms_handle = drmmode_bo_get_handle(bo, index);
    pitch = drmmode_bo_get_pitch(bo);

    ret = drmModeAddFB(drmmode->fd, bo->width, bo->height,
                       pScrn->depth, drmmode->kbpp,
                       pitch, kms_handle, fb_id);
    if (ret)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: Add DUMB BO(handle=%u): %dx%d, pitch:%u cpu addr: %p\n",
                   __func__, kms_handle, bo->width, bo->height, pitch,
                   dumb_bo_cpu_addr(bo->dumb));
        return ret;
    }
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "tearfree FB(fb_id = %d) get import\n", fb_id[0]);
    return 0;
}

static int gsgpu_dma_enigne_remove_bo(drmmode_ptr drmmode,
                                      uint32_t *fb_id)
{
    ScrnInfoPtr pScrn = drmmode->scrn;
    drmModeRmFB(drmmode->fd, *fb_id);
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "tearfree FB(fb_id = %d) get removed\n", fb_id[0]);
    *fb_id = 0;
    return 0;
}

static void gsgpu_dma_width_pbox_align(BoxPtr pbox)
{
    if (pbox->x1 & 0x1)
        pbox->x1 -= 1;

    if ((pbox->x2 - pbox->x1) & 0x1)
        pbox->x2 += 1;
}

static Bool gsgpu_dma_fill_lgpkt(gsgpu_dme_engine_ptr dma_ptr,
                                 BoxPtr pbox)
{
    int i, x, y, w, h;
    uint64_t back_bo_va, front_bo_va;
    uint32_t width;
    gsgpu_dma_engine_crtc_rec_ptr pCrtc_rec = &dma_ptr->crtc;
    uint32_t *ring_ptr = dma_ptr->ib_ptr;
    int cmd_len = GSGPU_DMA_CMD_LEN;

    for (i = 0; i < dma_ptr->instance; i++)
        ring_ptr[i] = GSGPU_CMD_NOP;

    memcpy(ring_ptr, dma_ptr->lgpkt,
           cmd_len * sizeof(uint32_t));

    x = pbox->x1;
    y = pbox->y1;
    w = pbox->x2 - pbox->x1;
    h = pbox->y2 - pbox->y1;

    if (w != 0 && h != 0)
    {
        width = ring_ptr[1] & 0xffff;
        width = w / 2;
        ring_ptr[1] = h << 16 | width;

        back_bo_va = pCrtc_rec->back_bo.bo_va;
        front_bo_va = pCrtc_rec->front_bo[!pCrtc_rec->scanout_id].bo_va;
        back_bo_va += ring_ptr[6] * y + x * 4;
        front_bo_va += ring_ptr[6] * y + x * 4;

        ring_ptr[2] = GSGPU_LOW_ADDRESS(back_bo_va);
        ring_ptr[3] = GSGPU_HIGH_ADDRESS(back_bo_va);
        ring_ptr[4] = GSGPU_LOW_ADDRESS(front_bo_va);
        ring_ptr[5] = GSGPU_HIGH_ADDRESS(front_bo_va);
        return TRUE;
    }
    return FALSE;
}

uint32_t gsgpu_get_fb_id(loongsonPtr lsp)
{
    gsgpu_dme_engine_ptr dma_ptr =
        (gsgpu_dme_engine_ptr)lsp->dma_engine;
    gsgpu_dma_engine_crtc_rec_ptr pRec;
    uint32_t fb = 0;
    if (!dma_ptr)
        return 0;

    pRec = &dma_ptr->crtc;
    if (pRec->fb_id[0] && pRec->fb_id[1])
    {
        fb = pRec->fb_id[pRec->scanout_id];
        pRec->scanout_id ^= 1;
        return fb;
    }
    return 0;
}

void gsgpu_dma_engine_copy(ScreenPtr pScreen,
                           BoxPtr pbox)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_dme_engine_ptr dma_ptr =
        (gsgpu_dme_engine_ptr)lsp->dma_engine;
    if (dma_ptr->gsgpu_dma_enable)
    {
        gsgpu_dma_width_pbox_align(pbox);

        if (gsgpu_dma_fill_lgpkt(dma_ptr, pbox))
            gsgpu_cs_submit(dma_ptr->context_handle, 0, dma_ptr->ibs_request, 1);
    }
    return;
}

static int gsgpu_rescouces_update(gsgpu_dme_engine_ptr dma_ptr,
                                  gsgpu_bo_handle bo, Bool f_add)
{
    int i, j;
    if (!dma_ptr)
        return -1;

    if (f_add)
    {
        for (i = 0; i < GSGPU_DMA_RESOURCE_MAX; i++)
            if (dma_ptr->resources[i] == NULL)
            {
                dma_ptr->resources[i] = bo;
                break;
            }
    }
    else
    {
        for (i = 0; i < GSGPU_DMA_RESOURCE_MAX; i++)
            if (dma_ptr->resources[i] == bo)
            {
                dma_ptr->resources[i] = NULL;
                break;
            }
    }

    if (i < GSGPU_DMA_RESOURCE_MAX)
    {
    loop:
        j = -1;
        for (i = 0; i < GSGPU_DMA_RESOURCE_MAX; i++)
        {
            if (dma_ptr->resources[i] == NULL)
            {
                if (j == -1)
                    j = i;
            }
            if (j >= 0 && dma_ptr->resources[i] != NULL)
            {
                dma_ptr->resources[j] = dma_ptr->resources[i];
                dma_ptr->resources[i] = NULL;
                goto loop;
            }
        }
        j = (j >= 0) ? j : GSGPU_DMA_RESOURCE_MAX;
        return j;
    }
    else
        return -1;
}

static void gsgpu_dma_enigne_bo_free(gsgpu_dme_engine_ptr dma_ptr,
                                     gsgpu_dma_engine_bo_ptr bo)
{
    gsgpu_rescouces_update(dma_ptr, bo->bo_handle, FALSE);
    gsgpu_bo_va_op(bo->bo_handle, 0,
                   dma_ptr->crtc.size, bo->bo_va, 0, GSGPU_VA_OP_UNMAP);
    bo->bo_handle = NULL;
    gsgpu_va_range_free(bo->bo_va_handle);
    bo->bo_va_handle = NULL;
}

static int gsgpu_dma_engine_bo_create(gsgpu_dme_engine_ptr dma_ptr,
                                      gsgpu_bo_handle bo_handle,
                                      gsgpu_dma_engine_bo_ptr bo)
{
    int r;
    int size = dma_ptr->crtc.size;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(dma_ptr->pScreen);

    r = gsgpu_va_range_alloc(dma_ptr->device_handle,
                             gsgpu_gpu_va_range_general,
                             size, 0x4000, 0, &bo->bo_va,
                             &bo->bo_va_handle, 0);
    if (r)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: %d\n", __func__, __LINE__);
        return r;
    }

    r = gsgpu_bo_va_op(bo_handle, 0,
                       size, bo->bo_va, 0, GSGPU_VA_OP_MAP);
    if (r)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: %d\n", __func__, __LINE__);
        gsgpu_va_range_free(bo->bo_va_handle);
        return r;
    }
    bo->bo_handle = bo_handle;
    return r;
}

static void gsgpu_dma_engine_align_lgpkt(gsgpu_dme_engine_ptr dma_ptr)
{
    int align_dw, j;
    int i = dma_ptr->instance;
    align_dw = dma_ptr->hw_ip_info.ib_size_alignment -
               (dma_ptr->instance & (dma_ptr->hw_ip_info.ib_size_alignment - 1));
    if (align_dw != dma_ptr->hw_ip_info.ib_size_alignment)
        for (j = 0; j < align_dw; j++)
        {
            dma_ptr->lgpkt[i++] = GSGPU_CMD_NOP;
        }
}

static int gsgpu_dma_engine_fill_lgpkt(gsgpu_dme_engine_ptr dma_ptr,
                                       struct DrmModeBO *bo)
{
    struct gsgpu_dma_engine_cmd_desc cmd_buffer = {
        .header0.sec = {
            GSGPU_CMD_XDMA_COPY,
            GSGPU_CMD_XDMA_FORMAT_RGBA16,
            GSGPU_CMD_XDMA_BODY_NR,
            GSGPU_CMD_XDMA_MODE_L2L,
            GSGPU_CMD_XDMA_SUB_MODE_DEFAULT,
        }};

    cmd_buffer.body0.size.width = bo->width / 2;
    cmd_buffer.body0.size.height = bo->height;
    cmd_buffer.body0.src_stride =
        dumb_bo_pitch(bo->dumb);
    cmd_buffer.body0.dst_stride =
        dumb_bo_pitch(bo->dumb);
    cmd_buffer.body0.sema.val = 0;
    memcpy(dma_ptr->lgpkt, &cmd_buffer, sizeof(cmd_buffer));
    return sizeof(cmd_buffer) / 4;
}

void gsgpu_dma_engine_update(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_dme_engine_ptr dma_ptr =
        (gsgpu_dme_engine_ptr)lsp->dma_engine;
    struct drmmode_rec *pDrmMode;
    struct DrmModeBO *pNewFrontBO;
    int r, i;
    gsgpu_dma_engine_crtc_rec_ptr pRec;

    if (!dma_ptr)
        return;

    pDrmMode = &lsp->drmmode;
    pNewFrontBO = pDrmMode->front_bo;
    pRec = &dma_ptr->crtc;

    gsgpu_tearfree_flush(pScreen);

    if (pRec->back_bo.bo_va_handle &&
        pRec->gsgpu_crtc_dma_enable)
        gsgpu_dma_enigne_bo_free(dma_ptr, &pRec->back_bo);

    if (pRec->front_bo[0].bo_handle &&
        pRec->gsgpu_crtc_dma_enable)
    {
        gsgpu_dma_enigne_remove_bo(pDrmMode, &pRec->fb_id[0]);
        gsgpu_dma_enigne_bo_free(dma_ptr, &pRec->front_bo[0]);
    }
    if (pRec->front_bo[1].bo_handle &&
        pRec->gsgpu_crtc_dma_enable)
    {
        gsgpu_dma_enigne_remove_bo(pDrmMode, &pRec->fb_id[1]);
        gsgpu_dma_enigne_bo_free(dma_ptr, &pRec->front_bo[1]);
    }
    pRec->gsgpu_crtc_dma_enable = FALSE;

    if (pNewFrontBO->tbo.front[0] &&
        pNewFrontBO->tbo.front[1] &&
        pNewFrontBO->tbo.back)
    {
        int size = dumb_bo_pitch(pNewFrontBO->dumb) *
                   pNewFrontBO->height;
        pRec->size = size;

        r = gsgpu_dma_engine_bo_create(dma_ptr, pNewFrontBO->tbo.front[0],
                                       &pRec->front_bo[0]);
        if (r)
        {
            xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                       "%s: %d\n", __func__, __LINE__);
            return;
        }

        r = gsgpu_dma_engine_bo_create(dma_ptr, pNewFrontBO->tbo.front[1],
                                       &pRec->front_bo[1]);
        if (r)
        {
            xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                       "%s: %d\n", __func__, __LINE__);
            goto error_dma_bo_front_0;
        }

        r = gsgpu_dma_engine_bo_create(dma_ptr, pNewFrontBO->tbo.back,
                                       &pRec->back_bo);
        if (r)
        {
            xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                       "%s: %d\n", __func__, __LINE__);
            goto error_dma_bo_front_1;
        }

        dma_ptr->instance = gsgpu_dma_engine_fill_lgpkt(dma_ptr, pNewFrontBO);
        /* ib cmd packet align */
        gsgpu_dma_engine_align_lgpkt(dma_ptr);

        gsgpu_rescouces_update(dma_ptr, pRec->front_bo[0].bo_handle, TRUE);
        gsgpu_rescouces_update(dma_ptr, pRec->front_bo[1].bo_handle, TRUE);
        i = gsgpu_rescouces_update(dma_ptr, pRec->back_bo.bo_handle, TRUE);
        dma_ptr->all_res = alloca(sizeof(dma_ptr->resources[0]) * (i + 1));
        memcpy(dma_ptr->all_res, dma_ptr->resources,
               sizeof(dma_ptr->resources[0]) * i);
        dma_ptr->all_res[i] = dma_ptr->ib_handle;
        if (dma_ptr->ibs_request->resources)
        {
            r = gsgpu_bo_list_destroy(dma_ptr->ibs_request->resources);
            dma_ptr->ibs_request->resources = NULL;
            if (r)
            {
                xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                           "%s: %d\n", __func__, __LINE__);
                goto error_dma_bo_back;
            }
        }
        dma_ptr->ib_info->ib_mc_address =
            dma_ptr->ib_bo_va;
        dma_ptr->ib_info->size = dma_ptr->instance;
        dma_ptr->ibs_request->ip_type = dma_ptr->gsgpu_hw_ip;
        dma_ptr->ibs_request->ring = 0;
        dma_ptr->ibs_request->number_of_ibs = 1;
        dma_ptr->ibs_request->ibs = dma_ptr->ib_info;
        dma_ptr->ibs_request->fence_info.handle = NULL;
        r = gsgpu_bo_list_create(dma_ptr->device_handle,
                                 i + 1, dma_ptr->all_res,
                                 NULL,
                                 &dma_ptr->ibs_request->resources);
        if (r)
        {
            xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                       "%s: %d\n", __func__, __LINE__);
            goto error_dma_bo_back;
        }
        gsgpu_dma_enigne_import_bo(pDrmMode, pNewFrontBO,
                                   &pRec->fb_id[0], 0);
        gsgpu_dma_enigne_import_bo(pDrmMode, pNewFrontBO,
                                   &pRec->fb_id[1], 1);
        pRec->scanout_id = 0;
        pRec->gsgpu_crtc_dma_enable = TRUE;
        dma_ptr->gsgpu_dma_enable = TRUE;
        return;

    error_dma_bo_back:
        gsgpu_dma_enigne_bo_free(dma_ptr, &pRec->back_bo);
    error_dma_bo_front_1:
        gsgpu_dma_enigne_bo_free(dma_ptr, &pRec->front_bo[1]);
    error_dma_bo_front_0:
        gsgpu_dma_enigne_bo_free(dma_ptr, &pRec->front_bo[0]);
    }
    return;
}

Bool gsgpu_dma_engine_create_tbo(ScreenPtr pScreen,
                                 struct DrmModeBO *bo)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    struct drmmode_rec *const pDrmMode = &lsp->drmmode;
    struct gsgpu_device *gsgpu = lsp->gsgpu;
    uint32_t size = bo->height * dumb_bo_pitch(bo->dumb);
    bo->pitch = dumb_bo_pitch(bo->dumb);

    bo->tbo.back = gsgpu_bo_create(gsgpu, size,
                                   4096 * 4,
                                   GSGPU_GEM_DOMAIN_GTT);
    if (!bo->tbo.back)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: Create Back BO(%dx%d, %d bpp) failed\n",
                   __func__, bo->width, bo->height, pDrmMode->kbpp);

        return FALSE;
    }
    gsgpu_bo_cpu_map(bo->tbo.back, &bo->tbo.back_ptr);
    memset(bo->tbo.back_ptr, 0, size);

    bo->tbo.front[0] = gsgpu_bo_create(gsgpu, size,
                                       4096 * 4,
                                       GSGPU_GEM_DOMAIN_VRAM);
    if (!bo->tbo.front[0])
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: Create Front BO[0](%dx%d, %d bpp) failed\n",
                   __func__, bo->width, bo->height, pDrmMode->kbpp);

        return FALSE;
    }
    gsgpu_bo_cpu_map(bo->tbo.front[0], &bo->tbo.front_ptr[0]);
    memset(bo->tbo.front_ptr[0], 0, size);

    bo->tbo.front[1] = gsgpu_bo_create(gsgpu, size,
                                       4096 * 4,
                                       GSGPU_GEM_DOMAIN_VRAM);
    if (!bo->tbo.front[1])
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: Create Front BO[1](%dx%d, %d bpp) failed\n",
                   __func__, bo->width, bo->height, pDrmMode->kbpp);

        return FALSE;
    }
    gsgpu_bo_cpu_map(bo->tbo.front[1], &bo->tbo.front_ptr[1]);
    memset(bo->tbo.front_ptr[1], 0, size);
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "tearfree FB (%p) create successful %d\n", bo, __LINE__);
    return TRUE;
}

Bool gsgpu_dma_engine_destory_tbo(ScreenPtr pScreen,
                                  struct DrmModeBO *pFB)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    if (!pFB)
        return TRUE;

    if (pFB->tbo.back)
    {
        gsgpu_bo_cpu_unmap(pFB->tbo.back);
        gsgpu_bo_free(pFB->tbo.back);
        pFB->tbo.back = NULL;
        pFB->tbo.back_ptr = NULL;
    }

    if (pFB->tbo.front[0])
    {
        gsgpu_bo_cpu_unmap(pFB->tbo.front[0]);
        gsgpu_bo_free(pFB->tbo.front[0]);
        pFB->tbo.front[0] = NULL;
    }

    if (pFB->tbo.front[1])
    {
        gsgpu_bo_cpu_unmap(pFB->tbo.front[1]);
        gsgpu_bo_free(pFB->tbo.front[1]);
        pFB->tbo.front[1] = NULL;
    }
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "tearfree FB (%p) destory %d\n", pFB, __LINE__);
    return TRUE;
}

Bool gsgpu_dma_engine_init(struct gsgpu_device *gdev,
                           ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_dme_engine_ptr dma_ptr =
        (gsgpu_dme_engine_ptr)lsp->dma_engine;
    int r;

    if (dma_ptr)
        return FALSE;

    dma_ptr = calloc(1, sizeof(struct gsgpu_dme_engine_rec));
    if (!dma_ptr)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: dma_ptr failed\n", __func__);
        return FALSE;
    }

    dma_ptr->pScreen = pScreen;
    dma_ptr->device_handle = gdev;
    dma_ptr->gsgpu_hw_ip = GSGPU_DMA_IP_NUM;

    dma_ptr->lgpkt = calloc(64, sizeof(uint32_t));
    if (!dma_ptr->lgpkt)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: dma_ptr->lgpkt failed\n", __func__);
        goto err_dma_ptr;
    }

    dma_ptr->ib_info = calloc(1, sizeof(*dma_ptr->ib_info));
    if (!dma_ptr->ib_info)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: dma_ptr->ib_info failed\n", __func__);
        goto err_dma_pm4;
    }

    dma_ptr->ibs_request = calloc(1, sizeof(*dma_ptr->ibs_request));
    if (!dma_ptr->ibs_request)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: dma_ptr->ibs_request failed\n", __func__);
        goto err_dma_ib_info;
    }

    r = gsgpu_query_hw_ip_info(gdev,
                               dma_ptr->gsgpu_hw_ip, 0,
                               &dma_ptr->hw_ip_info);
    if (r < 0)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: gsgpu_query_hw_ip_info failed\n", __func__);
        goto err_dma_ibs_request;
    }

    r = gsgpu_cs_ctx_create(gdev, &dma_ptr->context_handle);
    if (r < 0)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: gsgpu_cs_ctx_create failed\n", __func__);
        goto err_dma_ibs_request;
    }

    dma_ptr->resources =
        calloc(GSGPU_DMA_RESOURCE_MAX, sizeof(*dma_ptr->resources));
    if (!dma_ptr->resources)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: dma_ptr->resources failed\n", __func__);
        goto err_dma_ctx;
    }

    r = gsgpu_bo_alloc_and_map(gdev, BUFFER_SIZE, BUFFER_ALIGN,
                               GSGPU_GEM_DOMAIN_GTT, 0,
                               &dma_ptr->ib_handle,
                               &dma_ptr->ib_ptr,
                               &dma_ptr->ib_bo_va,
                               &dma_ptr->ib_va_handle);
    if (r < 0)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: gsgpu_cs_ib_create failed\n", __func__);
        goto err_dma_res;
    }

    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "DMA Init successful .\n");
    lsp->dma_engine = (void *)dma_ptr;
    dma_ptr->gsgpu_dma_enable = FALSE;

    return TRUE;

err_dma_res:
    free(dma_ptr->resources);
err_dma_ctx:
    gsgpu_cs_ctx_free(dma_ptr->context_handle);
err_dma_ibs_request:
    free(dma_ptr->ibs_request);
err_dma_ib_info:
    free(dma_ptr->ib_info);
err_dma_pm4:
    free(dma_ptr->lgpkt);
err_dma_ptr:
    free(dma_ptr);

    return FALSE;
}

Bool gsgpu_dma_engine_deinit(struct gsgpu_device *gdev,
                             ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_dme_engine_ptr dma_ptr =
        (gsgpu_dme_engine_ptr)lsp->dma_engine;
    int r;

    if (!dma_ptr)
        return FALSE;

    gsgpu_tearfree_flush(dma_ptr->pScreen);

    pScrn = xf86ScreenToScrn(dma_ptr->pScreen);
    r = gsgpu_bo_unmap_and_free(dma_ptr->ib_handle,
                                dma_ptr->ib_va_handle,
                                dma_ptr->ib_bo_va,
                                BUFFER_SIZE);
    if (r < 0)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: gsgpu_cs_ib_free failed\n", __func__);
    }
    free(dma_ptr->resources);
    r = gsgpu_cs_ctx_free(dma_ptr->context_handle);
    if (r < 0)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: gsgpu_cs_ctx_free failed\n", __func__);
        return FALSE;
    }
    free(dma_ptr->ibs_request);
    free(dma_ptr->ib_info);
    free(dma_ptr->lgpkt);
    free(dma_ptr);
    dma_ptr = NULL;
    lsp->dma_engine = NULL;
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "DMA DeInit successful .\n");
    return TRUE;
}