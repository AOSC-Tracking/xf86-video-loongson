#ifndef GSGPU_TEARFREE_H_
#define GSGPU_TEARFREE_H_

#include <gsgpu_drm.h>
#include <gsgpu.h>

void gsgpu_tearfree_init(ScreenPtr pScreen);
void gsgpu_tearfree_flush(ScreenPtr pScreen);
void gsgpu_tearfree_deinit(ScreenPtr pScreen);
void gsgpu_tearfree_dispatch_dirty(ScreenPtr pScreen);

#endif
