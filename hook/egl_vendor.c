/* SPDX-License-Identifier: MIT */
/*
 * glvnd EGL vendor entry point for libmali, with per-application routing
 *
 * libmali is a classic libEGL: installed as libEGL.so.1 it takes every EGL
 * application, and an application that needs desktop GL fails at
 * eglBindAPI(EGL_OPENGL_API), because libmali has only GLES. Built with
 * -Dglvnd=true, libmali-hook is instead a glvnd vendor library
 * (egl_vendor.d/10_mali.json), so glvnd's libEGL.so.1 picks libmali or Mesa
 * for each process and each display:
 *
 *   - no /dev/mali0                      -> decline: Mesa
 *   - app listed under "mesa"            -> MESA_LOADER_DRIVER_OVERRIDE=zink,
 *                                           decline: zink on libmali's Vulkan
 *   - app listed under "swrast"          -> LIBGL_ALWAYS_SOFTWARE=1, decline
 *   - otherwise ("mali" or unlisted)     -> libmali, except for X11 displays
 *
 * libmali's X11 platform loses the dma-buf fd of the window buffers it
 * allocates: it sends DRI3 PixmapFromBuffer with fd -1, which never reaches
 * the server, and then waits for the reply forever. So X11 (and XCB) displays,
 * and the default display, which Mesa would open on X11 too, are left to the
 * next vendor, which is Mesa: zink on X11. libmali keeps the Wayland and GBM
 * platforms.
 *
 * The routing file is /etc/mali/app.json, in CIX's format (see app_config.h).
 * Environment: MALI_EGL={mali|mesa|swrast|off} overrides the decision (and
 * the /dev/mali0 check); MALI_EGL_CONFIG names another app.json;
 * MALI_EGL_DEBUG=1 logs the decisions to stderr. Variables set here are never
 * overwritten if already set.
 *
 * libmali's functions are handed to glvnd through the hook's own
 * eglGetProcAddress, so the hook's overrides apply as with the wrappers.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sys/mman.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <glvnd/libeglabi.h>

#include "app_config.h"

#ifndef MALI_APP_CONFIG
#define MALI_APP_CONFIG "/etc/mali/app.json"
#endif

#define MALI_DEVICE "/dev/mali0"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x)/sizeof(x[0]))
#endif

static const __EGLapiExports *egl_exports;
static PFNEGLGETPLATFORMDISPLAYPROC mali_eglGetPlatformDisplay;

static bool
debug_enabled(void)
{
   const char *v = getenv("MALI_EGL_DEBUG");

   return v && *v && strcmp(v, "0");
}

static void __attribute__((format(printf, 1, 2)))
debug(const char *fmt, ...)
{
   va_list ap;

   if (!debug_enabled())
      return;

   fprintf(stderr, "[MALI-HOOK] %s: ", program_invocation_short_name);
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
   fputc('\n', stderr);
}

/* Dispatch stubs for the display (and device) extension functions of libmali
 *
 * glvnd dispatches core EGL functions itself, but an extension function that
 * takes an EGLDisplay needs a stub from a vendor, which finds the vendor that
 * owns the display and calls its function.
 */

#define DISPLAY_FUNCS(X) \
   X(EGLImageKHR, EGL_NO_IMAGE_KHR, eglCreateImageKHR, \
     (EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list), \
     (dpy, ctx, target, buffer, attrib_list)) \
   X(EGLBoolean, EGL_FALSE, eglDestroyImageKHR, \
     (EGLDisplay dpy, EGLImageKHR image), (dpy, image)) \
   X(EGLSyncKHR, EGL_NO_SYNC_KHR, eglCreateSyncKHR, \
     (EGLDisplay dpy, EGLenum type, const EGLint *attrib_list), (dpy, type, attrib_list)) \
   X(EGLBoolean, EGL_FALSE, eglDestroySyncKHR, \
     (EGLDisplay dpy, EGLSyncKHR sync), (dpy, sync)) \
   X(EGLint, EGL_FALSE, eglClientWaitSyncKHR, \
     (EGLDisplay dpy, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout), (dpy, sync, flags, timeout)) \
   X(EGLBoolean, EGL_FALSE, eglGetSyncAttribKHR, \
     (EGLDisplay dpy, EGLSyncKHR sync, EGLint attribute, EGLint *value), (dpy, sync, attribute, value)) \
   X(EGLint, EGL_FALSE, eglWaitSyncKHR, \
     (EGLDisplay dpy, EGLSyncKHR sync, EGLint flags), (dpy, sync, flags)) \
   X(EGLint, EGL_NO_NATIVE_FENCE_FD_ANDROID, eglDupNativeFenceFDANDROID, \
     (EGLDisplay dpy, EGLSyncKHR sync), (dpy, sync)) \
   X(EGLBoolean, EGL_FALSE, eglExportDMABUFImageQueryMESA, \
     (EGLDisplay dpy, EGLImageKHR image, int *fourcc, int *num_planes, EGLuint64KHR *modifiers), \
     (dpy, image, fourcc, num_planes, modifiers)) \
   X(EGLBoolean, EGL_FALSE, eglExportDMABUFImageMESA, \
     (EGLDisplay dpy, EGLImageKHR image, int *fds, EGLint *strides, EGLint *offsets), \
     (dpy, image, fds, strides, offsets)) \
   X(EGLBoolean, EGL_FALSE, eglQueryDmaBufFormatsEXT, \
     (EGLDisplay dpy, EGLint max_formats, EGLint *formats, EGLint *num_formats), \
     (dpy, max_formats, formats, num_formats)) \
   X(EGLBoolean, EGL_FALSE, eglQueryDmaBufModifiersEXT, \
     (EGLDisplay dpy, EGLint format, EGLint max_modifiers, EGLuint64KHR *modifiers, EGLBoolean *external_only, EGLint *num_modifiers), \
     (dpy, format, max_modifiers, modifiers, external_only, num_modifiers)) \
   X(EGLBoolean, EGL_FALSE, eglSwapBuffersWithDamageEXT, \
     (EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects)) \
   X(EGLBoolean, EGL_FALSE, eglSwapBuffersWithDamageKHR, \
     (EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects)) \
   X(EGLBoolean, EGL_FALSE, eglSetDamageRegionKHR, \
     (EGLDisplay dpy, EGLSurface surface, EGLint *rects, EGLint n_rects), (dpy, surface, rects, n_rects)) \
   X(EGLBoolean, EGL_FALSE, eglBindWaylandDisplayWL, \
     (EGLDisplay dpy, struct wl_display *display), (dpy, display)) \
   X(EGLBoolean, EGL_FALSE, eglUnbindWaylandDisplayWL, \
     (EGLDisplay dpy, struct wl_display *display), (dpy, display)) \
   X(EGLBoolean, EGL_FALSE, eglQueryWaylandBufferWL, \
     (EGLDisplay dpy, struct wl_resource *buffer, EGLint attribute, EGLint *value), (dpy, buffer, attribute, value))

#define DEVICE_FUNCS(X) \
   X(const char *, NULL, eglQueryDeviceStringEXT, \
     (EGLDeviceEXT dev, EGLint name), (dev, name)) \
   X(EGLBoolean, EGL_FALSE, eglQueryDeviceAttribEXT, \
     (EGLDeviceEXT dev, EGLint attribute, EGLAttrib *value), (dev, attribute, value))

enum {
#define STUB_INDEX(ret, err, name, params, args) STUB_ ## name,
   DISPLAY_FUNCS(STUB_INDEX)
   DEVICE_FUNCS(STUB_INDEX)
#undef STUB_INDEX
   STUB_COUNT
};

static int stub_index[STUB_COUNT];

static __eglMustCastToProperFunctionPointerType
fetch_entry(__EGLvendorInfo *vendor, int stub, EGLint error)
{
   __eglMustCastToProperFunctionPointerType func = NULL;

   if (vendor && stub_index[stub] >= 0)
      func = egl_exports->fetchDispatchEntry(vendor, stub_index[stub]);

   if (func)
      egl_exports->setLastVendor(vendor);
   else
      egl_exports->setEGLError(error);

   return func;
}

#define DISPLAY_STUB(ret, err, name, params, args) \
static ret EGLAPIENTRY \
stub_ ## name params \
{ \
   ret (EGLAPIENTRY *func) params; \
\
   egl_exports->threadInit(); \
   func = (ret (EGLAPIENTRY *) params) \
      fetch_entry(egl_exports->getVendorFromDisplay(dpy), STUB_ ## name, EGL_BAD_DISPLAY); \
   return func ? func args : err; \
}
DISPLAY_FUNCS(DISPLAY_STUB)

#define DEVICE_STUB(ret, err, name, params, args) \
static ret EGLAPIENTRY \
stub_ ## name params \
{ \
   ret (EGLAPIENTRY *func) params; \
\
   egl_exports->threadInit(); \
   func = (ret (EGLAPIENTRY *) params) \
      fetch_entry(egl_exports->getVendorFromDevice(dev), STUB_ ## name, EGL_BAD_DEVICE_EXT); \
   return func ? func args : err; \
}
DEVICE_FUNCS(DEVICE_STUB)

static const struct {
   const char *name;
   void *func;
} stubs[STUB_COUNT] = {
#define STUB_ENTRY(ret, err, name, params, args) [STUB_ ## name] = { #name, (void *)stub_ ## name },
   DISPLAY_FUNCS(STUB_ENTRY)
   DEVICE_FUNCS(STUB_ENTRY)
#undef STUB_ENTRY
};

static int
find_stub(const char *name)
{
   for (int i = 0; i < STUB_COUNT; i++) {
      if (!strcmp(stubs[i].name, name))
         return i;
   }

   return -1;
}

static void *
vendor_getDispatchAddress(const char *name)
{
   int stub = find_stub(name);

   return stub >= 0 ? stubs[stub].func : NULL;
}

static void
vendor_setDispatchIndex(const char *name, int index)
{
   int stub = find_stub(name);

   if (stub >= 0)
      stub_index[stub] = index;
}

/* Vendor imports */

static void *
vendor_getProcAddress(const char *name)
{
   /* The hook's eglGetProcAddress: its overrides, then libmali's functions */
   return (void *)eglGetProcAddress(name);
}

static EGLBoolean
vendor_getSupportsAPI(EGLenum api)
{
   return api == EGL_OPENGL_ES_API;
}

/* The same native display detection as Mesa's EGL: the first member of a
 * wl_display is its interface, the first one of a gbm_device is
 * gbm_create_device. */
static bool
native_display_starts_with(void *native, const char *symbol)
{
   long page_size = sysconf(_SC_PAGESIZE);
   void *first, *page;
   unsigned char valid;

   if (!native || page_size <= 0)
      return false;

   /* Is the pointer dereferenceable at all? */
   page = (void *)((uintptr_t)native & ~((uintptr_t)page_size - 1));
   if (mincore(page, page_size, &valid) < 0)
      return false;

   first = *(void **)native;
   return first && first == dlsym(RTLD_DEFAULT, symbol);
}

static EGLDisplay
vendor_getPlatformDisplay(EGLenum platform, void *native,
                          const EGLAttrib *attrib_list)
{
   switch (platform) {
   case EGL_PLATFORM_X11_KHR:
   case EGL_PLATFORM_XCB_EXT:
      debug("X11 display: left to the next vendor");
      return EGL_NO_DISPLAY;
   case EGL_NONE:
      /* eglGetDisplay() with a display that glvnd could not tell the
       * platform of: the default display, or one that is neither Wayland
       * nor GBM is X11 for Mesa as well. */
      if (!native_display_starts_with(native, "wl_display_interface") &&
          !native_display_starts_with(native, "gbm_create_device")) {
         debug("%s display: left to the next vendor",
               native ? "unknown" : "default");
         return EGL_NO_DISPLAY;
      }
      return eglGetDisplay((EGLNativeDisplayType)native);
   default:
      return mali_eglGetPlatformDisplay(platform, native, attrib_list);
   }
}

/* Routing */

static bool
route_from_env(enum mali_route *route, bool *off)
{
   const char *v = getenv("MALI_EGL");

   *off = false;
   if (!v || !*v)
      return false;

   if (!strcmp(v, "mali") || !strcmp(v, "1")) {
      *route = MALI_ROUTE_MALI;
   } else if (!strcmp(v, "mesa") || !strcmp(v, "zink")) {
      *route = MALI_ROUTE_MESA;
   } else if (!strcmp(v, "swrast")) {
      *route = MALI_ROUTE_SWRAST;
   } else if (!strcmp(v, "off") || !strcmp(v, "0")) {
      *off = true;
   } else {
      debug("ignoring unknown MALI_EGL=%s", v);
      return false;
   }

   return true;
}

static bool
use_mali(void)
{
   enum mali_route route;
   const char *config;
   bool off;

   if (route_from_env(&route, &off)) {
      if (off) {
         debug("MALI_EGL=off, declining");
         return false;
      }
      debug("MALI_EGL forces %s", mali_route_name(route));
   } else {
      if (access(MALI_DEVICE, R_OK | W_OK)) {
         debug(MALI_DEVICE " unavailable (%s), declining", strerror(errno));
         return false;
      }

      config = getenv("MALI_EGL_CONFIG");
      if (!config || !*config)
         config = MALI_APP_CONFIG;

      route = mali_app_route(config, program_invocation_short_name);
      debug("%s routes to %s", config, mali_route_name(route));
   }

   switch (route) {
   case MALI_ROUTE_MESA:
      setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 0);
      return false;
   case MALI_ROUTE_SWRAST:
      setenv("LIBGL_ALWAYS_SOFTWARE", "1", 0);
      return false;
   default:
      return true;
   }
}

__attribute__((visibility("default"))) EGLBoolean
__egl_Main(uint32_t version, const __EGLapiExports *exports,
           __EGLvendorInfo *vendor, __EGLapiImports *imports)
{
   if (EGL_VENDOR_ABI_GET_MAJOR_VERSION(version) !=
       EGL_VENDOR_ABI_MAJOR_VERSION) {
      debug("unsupported glvnd vendor ABI 0x%x, declining", version);
      return EGL_FALSE;
   }

   if (!use_mali())
      return EGL_FALSE;

   mali_eglGetPlatformDisplay = (PFNEGLGETPLATFORMDISPLAYPROC)
      eglGetProcAddress("eglGetPlatformDisplay");
   if (!mali_eglGetPlatformDisplay)
      return EGL_FALSE;

   for (int i = 0; i < STUB_COUNT; i++)
      stub_index[i] = -1;

   egl_exports = exports;

   /* glvnd hands over the imports zeroed: the optional ones stay unset */
   imports->getPlatformDisplay = vendor_getPlatformDisplay;
   imports->getSupportsAPI = vendor_getSupportsAPI;
   imports->getProcAddress = vendor_getProcAddress;
   imports->getDispatchAddress = vendor_getDispatchAddress;
   imports->setDispatchIndex = vendor_setDispatchIndex;

   return EGL_TRUE;
}
