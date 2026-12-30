/*
 * Mesa 3-D graphics library
 *
 * Copyright (c) 2014 The Chromium OS Authors.
 * Copyright © 2011 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef __redox__
#include <orbital.h>
/* i5: re-read the Orbital window size and remap its buffer after a resize (new liborbital;
 * weak so an older liborbital still loads) */
#pragma weak orb_window_resync
#endif

#include "egl_dri2.h"
#include "eglglobals.h"
#include "kopper_interface.h"
#include "loader.h"

static __DRIimage *
surfaceless_alloc_image(struct dri2_egl_display *dri2_dpy,
                        struct dri2_egl_surface *dri2_surf)
{
   return dri2_dpy->image->createImage(
      dri2_dpy->dri_screen_render_gpu, dri2_surf->base.Width,
      dri2_surf->base.Height, dri2_surf->visual, 0, NULL);
}

#ifdef __redox__
static void
redox_free_slots(struct dri2_egl_display *dri2_dpy,
                 struct dri2_egl_surface *dri2_surf)
{
   for (int i = 0; i < 3; i++) {
      if (dri2_surf->redox_slot[i]) {
         dri2_dpy->image->destroyImage(dri2_surf->redox_slot[i]);
         dri2_surf->redox_slot[i] = NULL;
      }
      dri2_surf->redox_attached[i] = false;
   }
   dri2_surf->redox_back = NULL;
   dri2_surf->redox_cur = 0;
}
#endif

static void
surfaceless_free_images(struct dri2_egl_surface *dri2_surf)
{
   struct dri2_egl_display *dri2_dpy =
      dri2_egl_display(dri2_surf->base.Resource.Display);

   if (dri2_surf->front) {
      dri2_dpy->image->destroyImage(dri2_surf->front);
      dri2_surf->front = NULL;
   }

#ifdef __redox__
   redox_free_slots(dri2_dpy, dri2_surf);
#endif

   free(dri2_surf->swrast_device_buffer);
   dri2_surf->swrast_device_buffer = NULL;
}

static int
surfaceless_image_get_buffers(__DRIdrawable *driDrawable, unsigned int format,
                              uint32_t *stamp, void *loaderPrivate,
                              uint32_t buffer_mask,
                              struct __DRIimageList *buffers)
{
   struct dri2_egl_surface *dri2_surf = loaderPrivate;
   struct dri2_egl_display *dri2_dpy =
      dri2_egl_display(dri2_surf->base.Resource.Display);

   buffers->image_mask = 0;
   buffers->front = NULL;
   buffers->back = NULL;

   /* The EGL 1.5 spec states that pbuffers are single-buffered. Specifically,
    * the spec states that they have a back buffer but no front buffer, in
    * contrast to pixmaps, which have a front buffer but no back buffer.
    *
    * Single-buffered surfaces with no front buffer confuse Mesa; so we deviate
    * from the spec, following the precedent of Mesa's EGL X11 platform. The
    * X11 platform correctly assigns pbuffers to single-buffered configs, but
    * assigns the pbuffer a front buffer instead of a back buffer.
    *
    * Pbuffers in the X11 platform mostly work today, so let's just copy its
    * behavior instead of trying to fix (and hence potentially breaking) the
    * world.
    */

#ifdef __redox__
   if (dri2_surf->orb_window && (buffer_mask & __DRI_IMAGE_BUFFER_BACK)) {
      if (!dri2_surf->redox_slot[dri2_surf->redox_cur])
         dri2_surf->redox_slot[dri2_surf->redox_cur] =
            surfaceless_alloc_image(dri2_dpy, dri2_surf);
      dri2_surf->redox_back = dri2_surf->redox_slot[dri2_surf->redox_cur];
      buffers->image_mask |= __DRI_IMAGE_BUFFER_BACK;
      buffers->back = dri2_surf->redox_back;
   }
#endif

   if (buffer_mask & __DRI_IMAGE_BUFFER_FRONT) {

      if (!dri2_surf->front)
         dri2_surf->front = surfaceless_alloc_image(dri2_dpy, dri2_surf);

      buffers->image_mask |= __DRI_IMAGE_BUFFER_FRONT;
      buffers->front = dri2_surf->front;
   }

   return 1;
}

static _EGLSurface *
dri2_surfaceless_create_surface(_EGLDisplay *disp, EGLint type,
                                _EGLConfig *conf, const EGLint *attrib_list)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct dri2_egl_config *dri2_conf = dri2_egl_config(conf);
   struct dri2_egl_surface *dri2_surf;
   const __DRIconfig *config;

   /* Make sure to calloc so all pointers
    * are originally NULL.
    */
   dri2_surf = calloc(1, sizeof *dri2_surf);

   if (!dri2_surf) {
      _eglError(EGL_BAD_ALLOC, "eglCreatePbufferSurface");
      return NULL;
   }

   if (!dri2_init_surface(&dri2_surf->base, disp, type, conf, attrib_list,
                          false, NULL))
      goto cleanup_surface;

   config = dri2_get_dri_config(dri2_conf, type, dri2_surf->base.GLColorspace);

   if (!config) {
      _eglError(EGL_BAD_MATCH,
                "Unsupported surfacetype/colorspace configuration");
      goto cleanup_surface;
   }

   dri2_surf->visual = dri2_image_format_for_pbuffer_config(dri2_dpy, config);
   if (dri2_surf->visual == __DRI_IMAGE_FORMAT_NONE)
      goto cleanup_surface;

   if (!dri2_create_drawable(dri2_dpy, config, dri2_surf, dri2_surf))
      goto cleanup_surface;

   return &dri2_surf->base;

cleanup_surface:
   free(dri2_surf);
   return NULL;
}

static EGLBoolean
surfaceless_destroy_surface(_EGLDisplay *disp, _EGLSurface *surf)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(surf);

   surfaceless_free_images(dri2_surf);

   dri2_dpy->core->destroyDrawable(dri2_surf->dri_drawable);
#ifdef __redox__
   if (dri2_surf->orb_window) {
      orb_window_destroy(dri2_surf->orb_window);
      dri2_surf->orb_window = NULL;
   }
#endif

   dri2_fini_surface(surf);
   free(dri2_surf);
   return EGL_TRUE;
}

static _EGLSurface *
dri2_surfaceless_create_pbuffer_surface(_EGLDisplay *disp, _EGLConfig *conf,
                                        const EGLint *attrib_list)
{
   return dri2_surfaceless_create_surface(disp, EGL_PBUFFER_BIT, conf,
                                          attrib_list);
}


#ifdef __redox__
/* SP3: window surfaces on the GPU (render node) path. The window's colour buffer is a GPU image;
 * eglSwapBuffers maps it (the driver blits tiled -> linear) and copies it into the Orbital window.
 * Select with EGL_PLATFORM=surfaceless (+ MESA_LOADER_DRIVER_OVERRIDE=crocus on the SP3). */
static _EGLSurface *
dri2_surfaceless_create_window_surface(_EGLDisplay *disp, _EGLConfig *conf,
                                       void *native_window,
                                       const EGLint *attrib_list)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct dri2_egl_config *dri2_conf = dri2_egl_config(conf);
   struct dri2_egl_surface *dri2_surf;
   const __DRIconfig *config;

   if (!native_window) {
      _eglError(EGL_BAD_NATIVE_WINDOW, "dri2_surfaceless_create_window_surface");
      return NULL;
   }

   dri2_surf = calloc(1, sizeof *dri2_surf);
   if (!dri2_surf) {
      _eglError(EGL_BAD_ALLOC, "dri2_surfaceless_create_window_surface");
      return NULL;
   }

   if (!dri2_init_surface(&dri2_surf->base, disp, EGL_WINDOW_BIT, conf,
                          attrib_list, false, native_window))
      goto cleanup_surface;

   dri2_surf->orb_window = orb_window_from_fd((int)(intptr_t)native_window);
   if (!dri2_surf->orb_window) {
      _eglError(EGL_BAD_NATIVE_WINDOW, "orb_window_from_fd");
      goto cleanup_surface;
   }
   dri2_surf->base.Width = orb_window_width(dri2_surf->orb_window);
   dri2_surf->base.Height = orb_window_height(dri2_surf->orb_window);

   config = dri2_get_dri_config(dri2_conf, EGL_WINDOW_BIT,
                                dri2_surf->base.GLColorspace);
   if (!config) {
      _eglError(EGL_BAD_MATCH,
                "Unsupported surfacetype/colorspace configuration");
      goto cleanup_window;
   }

   dri2_surf->visual = dri2_image_format_for_pbuffer_config(dri2_dpy, config);
   if (dri2_surf->visual == __DRI_IMAGE_FORMAT_NONE)
      goto cleanup_window;

   if (!dri2_create_drawable(dri2_dpy, config, dri2_surf, dri2_surf))
      goto cleanup_window;

   return &dri2_surf->base;

cleanup_window:
   orb_window_destroy(dri2_surf->orb_window);
cleanup_surface:
   free(dri2_surf);
   return NULL;
}

/* B2: hand the finished back buffer to Orbital as a dma-buf instead of mapping and copying it.
 * Protocol (orbital core.rs): write "X,B,slot,w,h,fourcc,stride,offset,modifier" + sendfd of the
 * buffer once per slot, then "X,P,slot,alpha" per frame; the present is answered once the frame that
 * shows it is drawn, which also says the previous buffer is free. Returns false when Orbital cannot
 * do it (old Orbital, no GPU compositor): the caller then uses the CPU copy path for good. */
extern long redox_sys_call_v0(unsigned long fd, void *payload,
                              unsigned long len, unsigned long flags,
                              const unsigned long *meta,
                              unsigned long meta_len);

static bool
redox_dmabuf_present(struct dri2_egl_display *dri2_dpy,
                     struct dri2_egl_context *dri2_ctx,
                     struct dri2_egl_surface *s)
{
   if (s->redox_dmabuf < 0)
      return false;
   if (s->redox_dmabuf == 0) {
      const char *e = getenv("EGL_REDOX_DMABUF");
      if (e && *e == '0') {
         s->redox_dmabuf = -1;
         return false;
      }
   }
   int cur = s->redox_cur;
   __DRIimage *img = s->redox_slot[cur];
   if (!img || !s->orb_window)
      return false;
   int winfd = orb_window_fd(s->orb_window);

   if (!s->redox_attached[cur]) {
      int fd = -1, stride = 0, fourcc = 0, mod_hi = 0, mod_lo = 0, offset = 0;
      if (!dri2_dpy->image->queryImage(img, __DRI_IMAGE_ATTRIB_FD, &fd) ||
          fd < 0 ||
          !dri2_dpy->image->queryImage(img, __DRI_IMAGE_ATTRIB_STRIDE, &stride) ||
          !dri2_dpy->image->queryImage(img, __DRI_IMAGE_ATTRIB_FOURCC, &fourcc)) {
         if (fd >= 0)
            close(fd);
         s->redox_dmabuf = -1;
         return false;
      }
      dri2_dpy->image->queryImage(img, __DRI_IMAGE_ATTRIB_OFFSET, &offset);
      unsigned long long mod = 0; /* DRM_FORMAT_MOD_LINEAR when the driver says nothing */
      if (dri2_dpy->image->queryImage(img, __DRI_IMAGE_ATTRIB_MODIFIER_UPPER, &mod_hi) &&
          dri2_dpy->image->queryImage(img, __DRI_IMAGE_ATTRIB_MODIFIER_LOWER, &mod_lo))
         mod = ((unsigned long long)(unsigned)mod_hi << 32) | (unsigned)mod_lo;
      _eglLog(_EGL_WARNING, "redox window dma-buf slot %d: %dx%d fourcc %#x stride %d offset %d modifier %#llx",
              cur, s->base.Width, s->base.Height, (unsigned)fourcc, stride, offset, mod);
      char cmd[160];
      int n = snprintf(cmd, sizeof cmd, "X,B,%d,%d,%d,%u,%d,%d,%llu", cur,
                       s->base.Width, s->base.Height, (unsigned)fourcc,
                       stride, offset, mod);
      unsigned long fdv = (unsigned long)fd;
      unsigned long meta[1] = {0};
      /* WRITE | FD | FD_CLONE: a sendfd call (relibc/syscall CallFlags) */
      bool ok = write(winfd, cmd, n) == n &&
                redox_sys_call_v0(winfd, &fdv, sizeof fdv,
                                  (1UL << 9) | (1UL << 11) | (1UL << 13),
                                  meta, 0) >= 0;
      close(fd);
      if (!ok) {
         s->redox_dmabuf = -1;
         return false;
      }
      s->redox_attached[cur] = true;
   }

   /* The GPU must be done with the frame before Orbital samples it: crocus/Haswell has no implicit
    * synchronisation between processes (measured, #67), so wait for a fence. */
   void *fence = dri2_dpy->fence ? dri2_dpy->fence->create_fence(dri2_ctx->dri_context) : NULL;
   if (fence) {
      dri2_dpy->fence->client_wait_sync(dri2_ctx->dri_context, fence,
                                        __DRI2_FENCE_FLAG_FLUSH_COMMANDS,
                                        1000000000ull * 5);
      dri2_dpy->fence->destroy_fence(dri2_dpy->dri_screen_render_gpu, fence);
   }

   char cmd[32];
   int n = snprintf(cmd, sizeof cmd, "X,P,%d,0", cur);
   if (write(winfd, cmd, n) != n) {
      s->redox_dmabuf = -1;
      return false;
   }
   s->redox_dmabuf = 1;
   s->redox_cur = (cur + 1) % 3;
   s->redox_back = NULL;
   return true;
}

static EGLBoolean
dri2_surfaceless_swap_buffers(_EGLDisplay *disp, _EGLSurface *draw)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct dri2_egl_surface *dri2_surf = dri2_egl_surface(draw);
   _EGLContext *ctx = _eglGetCurrentContext();

   dri2_flush_drawable_for_swapbuffers(disp, draw);

   if (!dri2_surf->orb_window || !dri2_surf->redox_back || !ctx)
      return EGL_TRUE;

   struct dri2_egl_context *dri2_ctx = dri2_egl_context(ctx);
   int w = dri2_surf->base.Width, h = dri2_surf->base.Height;
   /* The window object made from the fd caches its size and mapping; the client's resize events
    * never reach it, so re-sync before reading the size and the data pointer. */
   if (orb_window_resync)
      orb_window_resync(dri2_surf->orb_window);
   int ww = orb_window_width(dri2_surf->orb_window);
   int wh = orb_window_height(dri2_surf->orb_window);
   char *dst = (char *)orb_window_data(dri2_surf->orb_window);
   bool dmabuf_shown = redox_dmabuf_present(dri2_dpy, dri2_ctx, dri2_surf);

   if (!dmabuf_shown && dst && ww > 0 && wh > 0) {
      int stride = 0;
      void *map_data = NULL;
      char *src = dri2_dpy->image->mapImage(dri2_ctx->dri_context,
                                            dri2_surf->redox_back, 0, 0, w, h,
                                            __DRI_IMAGE_TRANSFER_READ,
                                            &stride, &map_data);
      if (src) {
         static int flip = -1;
         if (flip < 0) {
            const char *e = getenv("EGL_REDOX_FLIP");
            flip = e && *e == '1';
         }
         int cw = (w < ww ? w : ww) * 4;
         int ch = h < wh ? h : wh;
         for (int y = 0; y < ch; y++) {
            const char *srow = src + (size_t)(flip ? (h - 1 - y) : y) * stride;
            memcpy(dst + (size_t)y * ww * 4, srow, cw);
         }
         dri2_dpy->image->unmapImage(dri2_ctx->dri_context,
                                     dri2_surf->redox_back, map_data);
      } else {
         _eglLog(_EGL_WARNING, "surfaceless: mapImage of the window back buffer failed");
      }
      orb_window_sync(dri2_surf->orb_window);
   }

   if (dmabuf_shown && dri2_dpy->flush && dri2_dpy->flush->invalidate)
      dri2_dpy->flush->invalidate(dri2_surf->dri_drawable);

   /* the Orbital window was resized: follow it with new buffers */
   if (ww > 0 && wh > 0 && (ww != w || wh != h)) {
      if (dri2_surf->redox_dmabuf > 0) {
         int winfd = orb_window_fd(dri2_surf->orb_window);
         if (write(winfd, "X,R", 3) != 3)
            dri2_surf->redox_dmabuf = -1;
      }
      redox_free_slots(dri2_dpy, dri2_surf);
      dri2_surf->base.Width = ww;
      dri2_surf->base.Height = wh;
      if (dri2_dpy->flush && dri2_dpy->flush->invalidate)
         dri2_dpy->flush->invalidate(dri2_surf->dri_drawable);
   }
   return EGL_TRUE;
}

#endif

static const struct dri2_egl_display_vtbl dri2_surfaceless_display_vtbl = {
   .create_pbuffer_surface = dri2_surfaceless_create_pbuffer_surface,
#ifdef __redox__
   .create_window_surface = dri2_surfaceless_create_window_surface,
   .swap_buffers = dri2_surfaceless_swap_buffers,
#endif
   .destroy_surface = surfaceless_destroy_surface,
   .create_image = dri2_create_image_khr,
   .get_dri_drawable = dri2_surface_get_dri_drawable,
};

static void
surfaceless_flush_front_buffer(__DRIdrawable *driDrawable, void *loaderPrivate)
{
}

static unsigned
surfaceless_get_capability(void *loaderPrivate, enum dri_loader_cap cap)
{
   /* Note: loaderPrivate is _EGLDisplay* */
   switch (cap) {
   case DRI_LOADER_CAP_FP16:
      return 1;
   default:
      return 0;
   }
}

static const __DRIkopperLoaderExtension kopper_loader_extension = {
   .base = {__DRI_KOPPER_LOADER, 1},

   .SetSurfaceCreateInfo = NULL,
};

static const __DRIimageLoaderExtension image_loader_extension = {
   .base = {__DRI_IMAGE_LOADER, 2},
   .getBuffers = surfaceless_image_get_buffers,
   .flushFrontBuffer = surfaceless_flush_front_buffer,
   .getCapability = surfaceless_get_capability,
};

static const __DRIextension *image_loader_extensions[] = {
   &image_loader_extension.base,  &image_lookup_extension.base,
   &use_invalidate.base,          &background_callable_extension.base,
   &kopper_loader_extension.base, NULL,
};

static const __DRIextension *swrast_loader_extensions[] = {
   &swrast_pbuffer_loader_extension.base, &image_loader_extension.base,
   &image_lookup_extension.base,          &use_invalidate.base,
   &kopper_loader_extension.base,         NULL,
};

static bool
surfaceless_probe_device(_EGLDisplay *disp, bool swrast, bool zink)
{
   const unsigned node_type = swrast ? DRM_NODE_PRIMARY : DRM_NODE_RENDER;
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   _EGLDevice *dev_list = _eglGlobal.DeviceList;
   drmDevicePtr device;

   while (dev_list) {
      if (!_eglDeviceSupports(dev_list, _EGL_DEVICE_DRM))
         goto next;

      if (_eglHasAttrib(disp, EGL_DEVICE_EXT) && dev_list != disp->Device) {
         goto next;
      }

      device = _eglDeviceDrm(dev_list);
      assert(device);

      if (!(device->available_nodes & (1 << node_type)))
         goto next;

      dri2_dpy->fd_render_gpu = loader_open_device(device->nodes[node_type]);
      if (dri2_dpy->fd_render_gpu < 0)
         goto next;

      disp->Device = dev_list;

      char *driver_name = loader_get_driver_for_fd(dri2_dpy->fd_render_gpu);
      if (swrast) {
         /* Use kms swrast only with vgem / virtio_gpu.
          * virtio-gpu fallbacks to software rendering when 3D features
          * are unavailable since 6c5ab, and kms_swrast is more
          * feature complete than swrast.
          */
         if (driver_name && (strcmp(driver_name, "vgem") == 0 ||
                             strcmp(driver_name, "virtio_gpu") == 0))
            dri2_dpy->driver_name = strdup("kms_swrast");
         free(driver_name);
      } else {
         /* Use the given hardware driver */
         dri2_dpy->driver_name = driver_name;
      }

      if (dri2_dpy->driver_name && dri2_load_driver_dri3(disp)) {
         if (swrast || zink)
            dri2_dpy->loader_extensions = swrast_loader_extensions;
         else
            dri2_dpy->loader_extensions = image_loader_extensions;
         break;
      }

      free(dri2_dpy->driver_name);
      dri2_dpy->driver_name = NULL;
      close(dri2_dpy->fd_render_gpu);
      dri2_dpy->fd_render_gpu = -1;

   next:
      dev_list = _eglDeviceNext(dev_list);
   }

   if (!dev_list)
      return false;

   return true;
}

static bool
surfaceless_probe_device_sw(_EGLDisplay *disp)
{
   struct dri2_egl_display *dri2_dpy = dri2_egl_display(disp);
   struct _egl_device *device = _eglFindDevice(dri2_dpy->fd_render_gpu, true);

   dri2_dpy->fd_render_gpu = -1;

   if (_eglHasAttrib(disp, EGL_DEVICE_EXT) && disp->Device != device) {
      return false;
   }

   disp->Device = device;
   assert(disp->Device);

   dri2_dpy->driver_name = strdup(disp->Options.Zink ? "zink" : "swrast");
   if (!dri2_dpy->driver_name)
      return false;

   if (!dri2_load_driver_swrast(disp)) {
      free(dri2_dpy->driver_name);
      dri2_dpy->driver_name = NULL;
      return false;
   }

   dri2_dpy->loader_extensions = swrast_loader_extensions;
   return true;
}

EGLBoolean
dri2_initialize_surfaceless(_EGLDisplay *disp)
{
   const char *err;
   bool driver_loaded = false;
   struct dri2_egl_display *dri2_dpy = dri2_display_create();
   if (!dri2_dpy)
      return EGL_FALSE;

   disp->DriverData = (void *)dri2_dpy;

   /* When ForceSoftware is false, we try the HW driver.  When ForceSoftware
    * is true, we try kms_swrast and swrast in order.
    */
   driver_loaded = surfaceless_probe_device(disp, disp->Options.ForceSoftware,
                                            disp->Options.Zink);
   if (!driver_loaded && disp->Options.ForceSoftware) {
      _eglLog(_EGL_DEBUG, "Falling back to surfaceless swrast without DRM.");
      driver_loaded = surfaceless_probe_device_sw(disp);
   }

   if (!driver_loaded) {
      err = "DRI2: failed to load driver";
      goto cleanup;
   }

   dri2_dpy->fd_display_gpu = dri2_dpy->fd_render_gpu;

   if (!dri2_create_screen(disp)) {
      err = "DRI2: failed to create screen";
      goto cleanup;
   }

   if (!dri2_setup_extensions(disp)) {
      err = "DRI2: failed to find required DRI extensions";
      goto cleanup;
   }

   dri2_setup_screen(disp);
#ifdef HAVE_WAYLAND_PLATFORM
   dri2_dpy->device_name =
      loader_get_device_name_for_fd(dri2_dpy->fd_render_gpu);
#endif
   dri2_set_WL_bind_wayland_display(disp);

#ifdef __redox__
   if (!dri2_add_pbuffer_configs_for_visuals_type(
          disp, EGL_PBUFFER_BIT | EGL_WINDOW_BIT)) {
#else
   if (!dri2_add_pbuffer_configs_for_visuals(disp)) {
#endif
      err = "DRI2: failed to add configs";
      goto cleanup;
   }

   /* Fill vtbl last to prevent accidentally calling virtual function during
    * initialization.
    */
   dri2_dpy->vtbl = &dri2_surfaceless_display_vtbl;

   return EGL_TRUE;

cleanup:
   dri2_display_destroy(disp);
   return _eglError(EGL_NOT_INITIALIZED, err);
}
