#ifndef GSGPU_DMA_H_
#define GSGPU_DMA_H_

#include <gsgpu_drm.h>
#include <gsgpu.h>

#define GSGPU_CRTC_MAX 2
#define GSGPU_CRTC_NULL 0x0
#define GSGPU_CRTC_1 0x1
#define GSGPU_CRTC_2 0x2
#define GSGPU_CRTC_ALL 0x3

Bool gsgpu_dma_engine_create_tbo(ScreenPtr pScreen,
                                 struct DrmModeBO *bo);
Bool gsgpu_dma_engine_destory_tbo(ScreenPtr pScreen,
                                  struct DrmModeBO *bo);
uint32_t gsgpu_get_fb_id(loongsonPtr lsp);
void gsgpu_dma_engine_copy(ScreenPtr pScreen,
                           BoxPtr pbox);
void gsgpu_dma_engine_update(ScreenPtr pScreen);
Bool gsgpu_dma_engine_init(struct gsgpu_device *gdev,
                           ScreenPtr pScreen);
Bool gsgpu_dma_engine_deinit(struct gsgpu_device *gdev,
                             ScreenPtr pScreen);

#endif
