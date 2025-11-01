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

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <present.h>
#include <sys/poll.h>
#include <lsxintrin.h>

#include "box.h"
#include "vblank.h"
#include "drmmode_display.h"
#include "loongson_debug.h"
#include "loongson_prime.h"
#include "loongson_exa.h"
#include "loongson_buffer.h"
#include "gsgpu_bo_helper.h"
#include "gsgpu_dma.h"
#include "loongson_scanout.h"
#include "loongson_shadow.h"
#include "loongson_blt.h"
#include "gsgpu_tearfree.h"

static struct xorg_list gsgpu_tearfree_drm_queue;

struct gsgpu_tearfree_rec
{
    uint64_t event_id;
    uint32_t drm_seq;
    uint32_t last_seq[GSGPU_CRTC_ALL];
    Bool flip_pending[GSGPU_CRTC_ALL];
    Bool is_pending_damage;
    Bool pre_mode;
    BoxRec pending_box;
    BoxRec old_box;
    BoxRec new_box;
    Bool is_flip_fail;
};

typedef struct gsgpu_tearfree_rec *gsgpu_tearfree_rec_ptr;

struct gsgpu_tearfree_flip_event
{
    RRCrtcPtr crtc;
    uint64_t event_id;
    int crtc_id;
    Bool unflip;
};

/*
 * Event data for an in progress flip.
 * This contains a pointer to the vblank event,
 * and information about the flip in progress.
 * a reference to this is stored in the per-crtc
 * flips.
 */
struct gsgpu_flipdata
{
    ScreenPtr screen;
    void *event;
    pageflip_handler_cb event_handler;
    pageflip_abort_cb abort_handler;
    /* number of CRTC events referencing this */
    int flip_count;
    uint64_t fe_msc;
    uint64_t fe_usec;
    uint32_t old_fb_id;
};

/*
 * Per crtc pageflipping infomation,
 * These are submitted to the queuing code
 * one of them per crtc per flip.
 */
struct gsgpu_crtc_pageflip
{
    Bool on_reference_crtc;
    /* reference to the gsgpu_flipdata */
    struct gsgpu_flipdata *flipdata;
};

/**
 * A tracked handler for an event that will hopefully be generated
 * by the kernel, and what to do when it is encountered.
 */
struct gsgpu_drm_queue
{
    struct xorg_list list;
    xf86CrtcPtr crtc;
    uint32_t seq;
    void *data;
    ScrnInfoPtr scrn;
    ms_drm_handler_proc handler;
    ms_drm_abort_proc abort;
};

/*
 * return false if this crtc is not in use
 */
static Bool gsgpu_is_crtc_on(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return crtc->enabled && drmmode_crtc->dpms_mode == DPMSModeOn;
}

static uint64_t gsgpu_create_event_id(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr = (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    return tf_ptr->event_id++;
}

/*
 * General DRM kernel handler.
 * Looks for the matching sequence number in the
 * drm event queue and calls the handler for it.
 */
static void gsgpu_sequence_handler(int fd,
                                   uint64_t frame,
                                   uint64_t ns,
                                   Bool is64bit,
                                   uint64_t user_data)
{
    struct ls_drm_queue *q, *tmp;
    uint32_t seq = (uint32_t)user_data;

    xorg_list_for_each_entry_safe(q, tmp,
                                  &gsgpu_tearfree_drm_queue, list)
    {
        if (q->seq == seq)
        {
            uint64_t msc;

            DEBUG_MSG("%s, seq=%u\n", __func__, seq);

            msc = ms_kernel_msc_to_crtc_msc(q->crtc, frame,
                                            is64bit);
            xorg_list_del(&q->list);
            q->handler(msc, ns / 1000, q->data);
            free(q);
            break;
        }
    }
}

static void gsgpu_tearfree_hander(int fd,
                                  uint32_t frame,
                                  uint32_t sec,
                                  uint32_t usec,
                                  void *user_ptr)
{
    uint64_t ns;

    ns = ((uint64_t)sec * 1000000 + usec) * 1000;

    /* frame is 32 bit wrapped into 64 bit */
    gsgpu_sequence_handler(fd, frame, ns, FALSE,
                           (uint32_t)(uintptr_t)user_ptr);
}

/*
 * Test to see if page flipping is possible on the target crtc
 *
 * We ignore sw-cursors when *disabling* flipping, we may very well be
 * returning to scanning out the normal framebuffer *because* we just
 * switched to sw-cursor mode and check_flip just failed because of that.
 */
static Bool gsgpu_present_check_unflip(RRCrtcPtr crtc,
                                       WindowPtr window,
                                       PixmapPtr pixmap,
                                       Bool sync_flip,
                                       PresentFlipReason *reason)
{
    ScreenPtr pScreen = window->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr ms = loongsonPTR(pScrn);
    struct drmmode_rec *const pDrmMode = &ms->drmmode;
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(pScrn);
    int num_crtcs_on = 0;
    int i;

    if (!pScrn->vtSema)
        return FALSE;

    for (i = 0; i < config->num_crtc; i++)
    {
        drmmode_crtc_private_ptr drmmode_crtc = config->crtc[i]->driver_private;

        /* Don't do pageflipping if CRTCs are rotated. */
        if (drmmode_crtc->rotate_bo && drmmode_crtc->rotate_bo->gbm)
        {
            INFO_MSG("Don't do pageflipping because of CRTCs are rotated");
            return FALSE;
        }

        if (gsgpu_is_crtc_on(config->crtc[i]))
            num_crtcs_on++;
    }

    /* We can't do pageflipping if all the CRTCs are off */
    if (num_crtcs_on == 0)
    {
        return FALSE;
    }

    /* Check stride, can't change that on flip */
    if (ms->atomic_modeset == FALSE)
    {
        uint32_t fbo_patch = drmmode_bo_get_pitch(pDrmMode->front_bo);
        if (pixmap->devKind != fbo_patch)
        {
            INFO_MSG("pixmap->devKind: %d, fbo_patch: %d",
                     pixmap->devKind, fbo_patch);
            return FALSE;
        }
    }

    return TRUE;
}

/*
 * Flush the DRM event queue when full; makes space for new events.
 *
 * Returns a negative value on error, 0 if there was nothing to process,
 * or 1 if we handled any events.
 */
static int gsgpu_flush_drm_events(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr ms = loongsonPTR(pScrn);

    struct pollfd p = {
        .fd = ms->fd,
        .events = POLLIN};
    int r;

    do
    {
        r = poll(&p, 1, 0);
    } while (r == -1 && (errno == EINTR || errno == EAGAIN));

    /* If there was an error, r will be < 0.  Return that.  If there was
     * nothing to process, r == 0.  Return that.
     */
    if (r <= 0)
        return r;

    /* Try to handle the event.  If there was an error, return it. */
    do
    {
        r = drmHandleEvent(ms->fd, &ms->event_context);
    } while (r < 0 && (errno == EINTR || errno == EAGAIN));
    /* Otherwise return 1 to indicate that we handled an event. */
    return r;
}

static Bool gsgpu_do_queue_flip_on_crtc(loongsonPtr lsp,
                                        xf86CrtcPtr crtc,
                                        uint32_t flags,
                                        uint32_t seq, uint32_t fb_id)
{
    return drmmode_crtc_flip(crtc,
                             fb_id,
                             flags,
                             (void *)(uintptr_t)seq);
}

static void gsgpu_pageflip_free(struct gsgpu_crtc_pageflip *flip)
{
    struct gsgpu_flipdata *flipdata = flip->flipdata;

    free(flip);
    if (--flipdata->flip_count > 0)
        return;
    free(flipdata);
}

/**
 * Callback for the DRM event queue when a single flip has completed
 *
 * Once the flip has been completed on all pipes, notify the
 * extension code telling it when that happened
 */
static void gsgpu_pageflip_handler_cb(uint64_t msc, uint64_t ust, void *data)
{
    struct gsgpu_crtc_pageflip *flip = data;
    struct gsgpu_flipdata *flipdata = flip->flipdata;
    ScreenPtr pScreen = flipdata->screen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);

    if (flip->on_reference_crtc)
    {
        flipdata->fe_msc = msc;
        flipdata->fe_usec = ust;
    }

    if (flipdata->flip_count == 1)
    {
        flipdata->event_handler(lsp,
                                flipdata->fe_msc,
                                flipdata->fe_usec,
                                flipdata->event);
    }

    gsgpu_pageflip_free(flip);
}

/*
 * Callback for the DRM queue abort code.  A flip has been aborted.
 */
static void gsgpu_pageflip_abort_cb(void *data)
{
    struct gsgpu_crtc_pageflip *flip = data;
    struct gsgpu_flipdata *flipdata = flip->flipdata;
    ScreenPtr pScreen = flipdata->screen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);

    if (flipdata->flip_count == 1)
        flipdata->abort_handler(lsp, flipdata->event);

    gsgpu_pageflip_free(flip);
}

/*
 * Enqueue a potential drm response; when the associated response
 * appears, we've got data to pass to the handler from here
 */
static uint32_t gsgpu_drm_queue_alloc(xf86CrtcPtr crtc,
                                      void *data,
                                      ms_drm_handler_proc handler,
                                      ms_drm_abort_proc abort)
{
    ScreenPtr pScreen = crtc->randr_crtc->pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    struct gsgpu_drm_queue *q =
        calloc(1, sizeof(struct gsgpu_drm_queue));

    if (!q)
        return 0;

    if (tf_ptr->drm_seq == 0)
        ++tf_ptr->drm_seq;

    q->seq = tf_ptr->drm_seq++;
    q->scrn = pScrn;
    q->crtc = crtc;
    q->data = data;
    q->handler = handler;
    q->abort = abort;

    xorg_list_add(&q->list, &gsgpu_tearfree_drm_queue);

    return q->seq;
}

/**
 * Abort one queued DRM entry, removing it
 * from the list, calling the abort function and
 * freeing the memory
 */
static void gsgpu_drm_abort_one(struct gsgpu_drm_queue *q)
{
    xorg_list_del(&q->list);
    q->abort(q->data);
    free(q);
}

/**
 * Abort by drm queue sequence number.
 */
static void gsgpu_drm_abort_seq(ScrnInfoPtr scrn, uint32_t seq)
{
    struct gsgpu_drm_queue *q, *tmp;

    xorg_list_for_each_entry_safe(q, tmp,
                                  &gsgpu_tearfree_drm_queue, list)
    {
        if (q->seq == seq)
        {
            gsgpu_drm_abort_one(q);
            break;
        }
    }
}

static Bool gsgpu_queue_flip_on_crtc(ScreenPtr pScreen,
                                     xf86CrtcPtr crtc,
                                     struct gsgpu_flipdata *flipdata,
                                     int ref_crtc_vblank_pipe,
                                     uint32_t flags,
                                     Rotation rotation,
                                     uint32_t fb_id)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    struct gsgpu_tearfree_flip_event *event = flipdata->event;
    struct gsgpu_crtc_pageflip *flip;
    uint32_t seq;
    int err;

    flip = calloc(1, sizeof(struct gsgpu_crtc_pageflip));
    if (flip == NULL)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
                   "flip queue: carrier alloc failed.\n");
        return FALSE;
    }

    /*
     * Only the reference crtc will finally deliver its page flip
     * completion event. All other crtc's events will be discarded.
     */

    flip->on_reference_crtc =
        (drmmode_crtc->vblank_pipe == ref_crtc_vblank_pipe);
    flip->flipdata = flipdata;

    seq = gsgpu_drm_queue_alloc(crtc,
                                flip,
                                gsgpu_pageflip_handler_cb,
                                gsgpu_pageflip_abort_cb);
    if (!seq)
    {
        free(flip);
        return FALSE;
    }

    /* take a reference on flipdata for use in flip */
    flipdata->flip_count++;
    while (gsgpu_do_queue_flip_on_crtc(lsp,
                                       crtc,
                                       flags,
                                       seq,
                                       fb_id))
    {
        err = errno;
        /* We may have failed because the event queue was full.  Flush it
         * and retry.  If there was nothing to flush, then we failed for
         * some other reason and should just return an error.
         */
        if (gsgpu_flush_drm_events(pScreen) <= 0)
        {
            xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
                       "flip queue failed: %s\n", strerror(err));
            /* Aborting will also decrement flip_count and free(flip). */
            gsgpu_drm_abort_seq(pScrn, seq);
            return FALSE;
        }

        /* We flushed some events, so try again. */
        xf86DrvMsg(pScrn->scrnIndex, X_WARNING, "flip queue retry\n");
    }
    tf_ptr->last_seq[event->crtc_id] = seq;
    /* The page flip succeded. */
    return TRUE;
}

/*
 * Same as 'check_flip' but it can return a 'reason' why the flip would fail.
 */
static Bool gsgpu_tearfree_check_flip(RRCrtcPtr crtc,
                                      WindowPtr window,
                                      PixmapPtr pixmap,
                                      Bool sync_flip,
                                      PresentFlipReason *reason)
{
    ScreenPtr pScreen = window->drawable.pScreen;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    struct drmmode_rec *const pDrmMode = &lsp->drmmode;

    if (pDrmMode->sprites_visible > 0)
    {
        INFO_MSG("visible sprites: %d\n", pDrmMode->sprites_visible);
        return FALSE;
    }

    return gsgpu_present_check_unflip(crtc, window, pixmap, sync_flip, reason);
}

static Bool gsgpu_tearfree_pageflip(ScreenPtr screen,
                                    PixmapPtr new_front,
                                    void *event,
                                    int ref_crtc_vblank_pipe,
                                    Bool async,
                                    xf86CrtcPtr crtc,
                                    pageflip_handler_cb pHandlerCB,
                                    pageflip_abort_cb pAbortCB,
                                    const char *log_prefix,
                                    Rotation rotation,
                                    uint32_t fb_id)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(screen);
    struct gsgpu_flipdata *flipdata;
    uint32_t flags;

    flipdata = calloc(1, sizeof(struct gsgpu_flipdata));
    if (!flipdata)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: Failed to allocate flipdata\n", log_prefix);
        return FALSE;
    }

    flipdata->event = event;
    flipdata->screen = screen;
    flipdata->event_handler = pHandlerCB;
    flipdata->abort_handler = pAbortCB;

    /*
     * Take a local reference on flipdata.
     * if the first flip fails, the sequence abort
     * code will free the crtc flip data, and drop
     * it's reference which would cause this to be
     * freed when we still required it.
     */
    flipdata->flip_count++;
    flipdata->old_fb_id = fb_id;

    flags = DRM_MODE_PAGE_FLIP_EVENT;
    if (!async)
        flags |= DRM_MODE_PAGE_FLIP_ASYNC;

    /* Queue flips on all enabled CRTCs.
     *
     * Note that if/when we get per-CRTC buffers, we'll have to update this.
     * Right now it assumes a single shared fb across all CRTCs, with the
     * kernel fixing up the offset of each CRTC as necessary.
     *
     * Also, flips queued on disabled or incorrectly configured displays
     * may never complete; this is a configuration error.
     */

    if (!gsgpu_is_crtc_on(crtc))
        goto error_undo;

    if (!gsgpu_queue_flip_on_crtc(screen, crtc, flipdata,
                                  ref_crtc_vblank_pipe,
                                  flags, rotation, fb_id))
    {
        xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
                   "%s: Queue flip on CRTC failed: %s\n",
                   log_prefix, strerror(errno));
        goto error_undo;
    }

    /*
     * Do we have more than our local reference,
     * if so and no errors, then drop our local
     * reference and return now.
     */
    if (flipdata->flip_count > 1)
    {
        flipdata->flip_count--;
        return TRUE;
    }

error_undo:
    if (flipdata->flip_count == 1)
        free(flipdata);
    else
        flipdata->flip_count--;

    return FALSE;
}

/**
 * Callback for the DRM event queue when a flip has completed on all pipes
 *
 * Notify the extension code
 */

static void gsgpu_tearfree_flip_hander(loongsonPtr ls,
                                       uint64_t msc,
                                       uint64_t ust,
                                       void *data)
{
    struct gsgpu_tearfree_flip_event *pEvent = data;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pEvent->crtc->pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    if (pEvent->unflip)
    {
        tf_ptr->flip_pending[pEvent->crtc_id] = FALSE;
        tf_ptr->last_seq[pEvent->crtc_id] = 0;
        if (tf_ptr->is_pending_damage)
            gsgpu_tearfree_dispatch_dirty(pEvent->crtc->pScreen);
    }
    free(pEvent);
}

/*
 * Callback for the DRM queue abort code.  A flip has been aborted.
 */
static void gsgpu_tearfree_flip_abort(loongsonPtr ms, void *data)
{
    struct gsgpu_tearfree_flip_event *pEvent = data;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pEvent->crtc->pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    tf_ptr->last_seq[pEvent->crtc_id] = 0;
    free(pEvent);
}

static Bool _gsgpu_tearfree_flip(ScreenPtr pScreen, RRCrtcPtr crtc,
                                 int crtc_id, uint32_t fb_id)
{
    ScreenPtr screen = pScreen;
    PixmapPtr pPixmap = pScreen->GetScreenPixmap(pScreen);
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    xf86CrtcPtr xf86_crtc = crtc->devPrivate;
    drmmode_crtc_private_ptr drmmode_crtc =
        xf86_crtc->driver_private;
    Bool ret = FALSE;
    struct gsgpu_tearfree_flip_event *event;

    if (tf_ptr->flip_pending[crtc_id] == TRUE)
        return FALSE;

    ret = gsgpu_tearfree_check_flip(crtc,
                                    screen->root,
                                    pPixmap,
                                    FALSE,
                                    NULL);
    if (ret == FALSE)
    {
        return FALSE;
    }

    event = calloc(1, sizeof(struct gsgpu_tearfree_flip_event));
    if (!event)
        return FALSE;

    event->event_id = gsgpu_create_event_id(pScreen);
    event->crtc = crtc;
    event->crtc_id = crtc_id;
    event->unflip = TRUE;

    ret = gsgpu_tearfree_pageflip(screen, pPixmap, event,
                                  drmmode_crtc->vblank_pipe,
                                  FALSE, xf86_crtc,
                                  gsgpu_tearfree_flip_hander,
                                  gsgpu_tearfree_flip_abort,
                                  "gsgpu-tearfree-flip",
                                  crtc->rotation,
                                  fb_id);
    if (ret == TRUE)
        tf_ptr->flip_pending[crtc_id] = TRUE;

    return ret;
}

void gsgpu_tearfree_init(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    xorg_list_init(&gsgpu_tearfree_drm_queue);
    lsp->event_context.page_flip_handler =
        gsgpu_tearfree_hander;

    if (tf_ptr)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: tf_ptr is exist\n", __func__);
        return;
    }

    tf_ptr = calloc(1, sizeof(struct gsgpu_tearfree_rec));
    if (!tf_ptr)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: tf_ptr failed\n", __func__);
        return;
    }

    lsp->tearfree_engine = (void *)tf_ptr;
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "%s: tearfree init successful\n", __func__);
}

void gsgpu_tearfree_deinit(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    if (!tf_ptr)
    {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "%s: tf_ptr is not exist\n", __func__);
        return;
    }

    free(tf_ptr);
    tf_ptr = NULL;
    lsp->tearfree_engine = (void *)tf_ptr;
    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
               "%s: tearfree deinit\n", __func__);
}

static Bool gsgpu_tearfree_state_is_idle(loongsonPtr lsp, int crtc_id)
{
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    int i;
    for (i = 0; i < GSGPU_CRTC_ALL; i++)
    {
        if ((crtc_id & i) && tf_ptr->flip_pending[i] == TRUE)
            return FALSE;
    }
    return TRUE;
}

void gsgpu_tearfree_flush(ScreenPtr pScreen)
{
    int i;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    if (!tf_ptr)
        return;

    for (i = 0; i < GSGPU_CRTC_ALL; i++)
        while (tf_ptr->last_seq[i] != 0)
            gsgpu_flush_drm_events(pScreen);

    return;
}

/**
 * Callback for the DRM event queue when a flip has completed on all pipes
 *
 * Notify the extension code
 */

static void gsgpu_randr_crtc_box(RRCrtcPtr crtc, BoxPtr crtc_box)
{
    xf86CrtcPtr t_crtc = (xf86CrtcPtr)crtc->devPrivate;
    BoxPtr bounds_pbox = &t_crtc->bounds;
    crtc_box->x1 = bounds_pbox->x1;
    crtc_box->x2 = bounds_pbox->x2;
    crtc_box->y1 = bounds_pbox->y1;
    crtc_box->y2 = bounds_pbox->y2;
}

static void gsgpu_fill_update_back(struct DrmModeBO *pFrontBO,
                                   BoxPtr cur_pbox)
{
    cur_pbox->x1 = 0;
    cur_pbox->y1 = 0;
    cur_pbox->x2 = pFrontBO->width;
    cur_pbox->y2 = pFrontBO->height;
}

static void gsgpu_box_update_back(BoxPtr pbox,
                                  BoxPtr cur_pbox)
{
    if (cur_pbox->x1 == 0 &&
        cur_pbox->x2 == 0 &&
        cur_pbox->y1 == 0 &&
        cur_pbox->y2 == 0)
    {
        cur_pbox->x1 = pbox->x1;
        cur_pbox->x2 = pbox->x2;
        cur_pbox->y1 = pbox->y1;
        cur_pbox->y2 = pbox->y2;
        return;
    }

    if (cur_pbox->x1 > pbox->x1)
        cur_pbox->x1 = pbox->x1;
    if (cur_pbox->x2 < pbox->x2)
        cur_pbox->x2 = pbox->x2;
    if (cur_pbox->y1 > pbox->y1)
        cur_pbox->y1 = pbox->y1;
    if (cur_pbox->y2 < pbox->y2)
        cur_pbox->y2 = pbox->y2;
    return;
}

static Bool gsgpu_check_box_valid(loongsonPtr lsp,
                                  BoxPtr pbox)
{
    struct DrmModeBO *const pFrontBO = lsp->drmmode.front_bo;

    if (pbox->x1 < 0 || pbox->y1 < 0)
        return FALSE;

    if (pbox->x2 > pFrontBO->width ||
        pbox->y2 > pFrontBO->height)
        return FALSE;

    return TRUE;
}

static void gsgpu_damage_update_back(RegionPtr damage,
                                     BoxPtr cur_pbox)
{
    int nbox = RegionNumRects(damage);
    BoxPtr pbox = RegionRects(damage);
    if (cur_pbox->x1 == 0 &&
        cur_pbox->x2 == 0 &&
        cur_pbox->y1 == 0 &&
        cur_pbox->y2 == 0)
    {
        cur_pbox->x1 = pbox->x1;
        cur_pbox->x2 = pbox->x2;
        cur_pbox->y1 = pbox->y1;
        cur_pbox->y2 = pbox->y2;
    }
    while (nbox--)
    {
        if (cur_pbox->x1 > pbox->x1)
            cur_pbox->x1 = pbox->x1;
        if (cur_pbox->x2 < pbox->x2)
            cur_pbox->x2 = pbox->x2;
        if (cur_pbox->y1 > pbox->y1)
            cur_pbox->y1 = pbox->y1;
        if (cur_pbox->y2 < pbox->y2)
            cur_pbox->y2 = pbox->y2;

        pbox++;
    }
}

static RRCrtcPtr gsgpu_select_randr_crtc(ScreenPtr pScreen,
                                         BoxPtr box,
                                         int *crtc_id,
                                         Bool *is_double)
{
    rrScrPrivPtr pScrPriv;
    RRCrtcPtr best_crtc;
    int c, i;
    BoxRec crtc_box;
    best_crtc = NULL;

    if (!dixPrivateKeyRegistered(rrPrivKey))
    {
        ERROR_MSG("rrPrivKey is not registered");
        return NULL;
    }

    pScrPriv = rrGetScrPriv(pScreen);
    if (!pScrPriv)
    {
        ERROR_MSG("can not get screen private");
        return NULL;
    }

    for (c = 0, i = 0; c < pScrPriv->numCrtcs; c++)
    {
        RRCrtcPtr crtc;

        crtc = pScrPriv->crtcs[c];

        if (c >= GSGPU_CRTC_MAX)
            continue;

        /* If the CRTC is off, treate it as not covering */
        if (gsgpu_is_crtc_on((xf86CrtcPtr)crtc->devPrivate) == FALSE)
            continue;

        i++;

        gsgpu_randr_crtc_box(crtc, &crtc_box);
        if ((box->x1 >= crtc_box.x1 && box->x1 < crtc_box.x2) ||
            (box->x2 > crtc_box.x1 && box->x2 <= crtc_box.x2))
        {
            best_crtc = crtc;
            *crtc_id |= 0x1 << c;
        }
    }

    if (i > 1)
        *is_double = TRUE;

    return best_crtc;
}

static void gsgpu_damage_copy_back_mem(loongsonPtr lsp,
                                       PixmapPtr pShadow,
                                       BoxPtr pbox,
                                       Bool is_unflip)
{
    struct drmmode_rec *const pDrmMode = &lsp->drmmode;
    struct DrmModeBO *const pFrontBO = pDrmMode->front_bo;

    uint32_t *shaBase = (uint32_t *)pDrmMode->shadow_fb;
    uint32_t *winBase = (uint32_t *)pFrontBO->tbo.back_ptr;
    uint32_t src_stride = pShadow->devKind / sizeof(uint32_t);
    uint32_t dst_stride = src_stride;
    int x, y, w, h, len;
    uint32_t *src, *dst;
    if (is_unflip)
        winBase = (uint32_t *)pFrontBO->tbo.front_ptr[0];

    x = pbox->x1;
    y = pbox->y1;
    w = pbox->x2 - pbox->x1;
    h = pbox->y2 - pbox->y1;
    src = shaBase + y * src_stride + x;
    dst = winBase + y * dst_stride + x;
    len = w;

    if (!gsgpu_check_box_valid(lsp, pbox))
        return;

    while (h--)
    {
        loongson_blt((uint8_t *)dst,
                     (uint8_t *)src, len * 4);
        src += src_stride;
        dst += dst_stride;
    }
}

static void gsgpu_crtc_modeset_flush(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    rrScrPrivPtr pScrPriv;
    int c;

    if (!dixPrivateKeyRegistered(rrPrivKey))
    {
        ERROR_MSG("rrPrivKey is not registered");
        return;
    }

    pScrPriv = rrGetScrPriv(pScreen);
    if (!pScrPriv)
    {
        ERROR_MSG("can not get screen private");
        return;
    }

    for (c = 0; c < pScrPriv->numCrtcs; c++)
    {
        xf86CrtcPtr x86_crtc = (xf86CrtcPtr)pScrPriv->crtcs[c]->devPrivate;
        if (gsgpu_is_crtc_on(x86_crtc) == TRUE)
        {
            drmmode_set_mode_major(x86_crtc, &x86_crtc->mode,
                                   x86_crtc->rotation, x86_crtc->x, x86_crtc->y);
            xf86DrvMsg(pScrn->scrnIndex, X_INFO,
                       "%s: tearfree flush crtc(%d) ro(%d) x(%d) y(%d)\n",
                       __func__, c, x86_crtc->rotation, x86_crtc->x, x86_crtc->y);
        }
    }
    return;
}

static Bool gsgpu_check_crtc_rotate(rrScrPrivPtr pScrPriv)
{
    int i;
    for (i = 0; i < pScrPriv->numCrtcs; i++)
        if (gsgpu_is_crtc_on((xf86CrtcPtr)pScrPriv->crtcs[i]->devPrivate) &&
            pScrPriv->crtcs[i]->rotation != RR_Rotate_0)
            return FALSE;

    return TRUE;
}

static Bool gsgpu_tearfree_update_modeset(ScreenPtr pScreen,
                                          Bool is_double)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    Bool is_unflip;

    is_unflip = is_double || tf_ptr->is_flip_fail;
    if (tf_ptr->pre_mode != is_unflip)
        gsgpu_crtc_modeset_flush(pScreen);
    tf_ptr->pre_mode = is_unflip;

    return is_unflip;
}

static void gsgpu_tearfree_update_damage(loongsonPtr lsp)
{
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    RegionPtr pRegion = DamageRegion(lsp->damage);

    if (RegionNotEmpty(pRegion))
    {
        tf_ptr->is_pending_damage = TRUE;
        gsgpu_damage_update_back(pRegion, &tf_ptr->pending_box);
        DamageEmpty(lsp->damage);
    }
}

static void gsgpu_tearfree_clear_damage(gsgpu_tearfree_rec_ptr tf_ptr)
{
    tf_ptr->is_pending_damage = FALSE;
    memset(&tf_ptr->pending_box, 0, sizeof(tf_ptr->pending_box));
}

static void gsgpu_dma_update_pending_mem(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    memcpy(&tf_ptr->new_box, &tf_ptr->pending_box, sizeof(BoxRec));
    gsgpu_box_update_back(&tf_ptr->old_box, &tf_ptr->pending_box);
    memcpy(&tf_ptr->old_box, &tf_ptr->new_box, sizeof(BoxRec));

    if (!gsgpu_check_box_valid(lsp, &tf_ptr->pending_box))
        gsgpu_fill_update_back(lsp->drmmode.front_bo,
                               &tf_ptr->pending_box);

    gsgpu_dma_engine_copy(pScreen, &tf_ptr->pending_box);
}

static void gsgpu_tearfree_flip(ScreenPtr pScreen, RRCrtcPtr crtc,
                                int crtc_id)
{
    uint32_t fb;
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;

    fb = gsgpu_get_fb_id(lsp);
    gsgpu_dma_update_pending_mem(pScreen);
    if (fb && !_gsgpu_tearfree_flip(pScreen,
                                    crtc,
                                    crtc_id,
                                    fb))
    {
        xf86CrtcPtr x86_crtc = crtc->devPrivate;
        drmmode_set_mode_major(x86_crtc, &x86_crtc->mode,
                               x86_crtc->rotation, x86_crtc->x, x86_crtc->y);
        tf_ptr->is_flip_fail = TRUE;
        xf86DrvMsg(pScrn->scrnIndex, X_INFO,
                   "%s: tearfree fail and change to no tearfree mode\n",
                   __func__);
    }
}

void gsgpu_tearfree_dispatch_dirty(ScreenPtr pScreen)
{
    ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
    loongsonPtr lsp = loongsonPTR(pScrn);
    gsgpu_tearfree_rec_ptr tf_ptr =
        (gsgpu_tearfree_rec_ptr)lsp->tearfree_engine;
    int crtc_id = 0;
    Bool is_unflip = FALSE;
    Bool is_double = FALSE;
    RRCrtcPtr crtc;

    gsgpu_tearfree_update_damage(lsp);

    if (!tf_ptr->is_pending_damage)
        return;

    crtc = gsgpu_select_randr_crtc(pScreen,
                                   &tf_ptr->pending_box,
                                   &crtc_id,
                                   &is_double);

    if (!crtc)
        return;

    is_unflip = gsgpu_tearfree_update_modeset(pScreen, is_double);

    if (!gsgpu_tearfree_state_is_idle(lsp, crtc_id))
        return;

    gsgpu_damage_copy_back_mem(lsp,
                               pScreen->GetScreenPixmap(pScreen),
                               &tf_ptr->pending_box,
                               is_unflip);

    if (!gsgpu_check_crtc_rotate(rrGetScrPriv(pScreen)))
        goto clear_damage;

    if (!is_unflip)
        gsgpu_tearfree_flip(pScreen, crtc, crtc_id);

clear_damage:
    gsgpu_tearfree_clear_damage(tf_ptr);
    return;
}
