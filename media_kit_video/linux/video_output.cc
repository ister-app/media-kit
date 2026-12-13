// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/video_output.h"
#include "include/media_kit_video/texture_gl.h"
#include "include/media_kit_video/texture_sw.h"

#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <epoxy/glx.h>
#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>

// glEGLImageTargetTexture2DOES extension function pointer.
typedef void (*PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)(GLenum target,
                                                    GLeglImageOES image);

#ifndef glEGLImageTargetTexture2DOES
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = NULL;
#endif

// EGL extension function pointers (file-scope statics, guarded to avoid
// redefinition when epoxy already provides the symbol as a macro/function).
#ifndef eglCreateImageKHR
static EGLImageKHR (*eglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum,
                                        EGLClientBuffer,
                                        const EGLint*) = NULL;
#endif
#ifndef eglDestroyImageKHR
static EGLBoolean (*eglDestroyImageKHR)(EGLDisplay, EGLImageKHR) = NULL;
#endif
// EGL_KHR_fence_sync
#ifndef eglCreateSyncKHR
static EGLSyncKHR (*eglCreateSyncKHR)(EGLDisplay, EGLenum,
                                      const EGLint*) = NULL;
#endif
#ifndef eglDestroySyncKHR
static EGLBoolean (*eglDestroySyncKHR)(EGLDisplay, EGLSyncKHR) = NULL;
#endif
#ifndef eglClientWaitSyncKHR
static EGLint (*eglClientWaitSyncKHR)(EGLDisplay, EGLSyncKHR, EGLint,
                                      EGLTimeKHR) = NULL;
#endif

static gpointer vo_init_egl_extensions_once(gpointer data) {
#ifndef glEGLImageTargetTexture2DOES
  glEGLImageTargetTexture2DOES =
      (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress(
          "glEGLImageTargetTexture2DOES");
#endif
#ifndef eglCreateImageKHR
  eglCreateImageKHR =
      (EGLImageKHR(*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer,
                      const EGLint*))eglGetProcAddress("eglCreateImageKHR");
#endif
#ifndef eglDestroyImageKHR
  eglDestroyImageKHR = (EGLBoolean(*)(EGLDisplay,
                                      EGLImageKHR))eglGetProcAddress(
      "eglDestroyImageKHR");
#endif
#ifndef eglCreateSyncKHR
  eglCreateSyncKHR = (EGLSyncKHR(*)(EGLDisplay, EGLenum,
                                    const EGLint*))eglGetProcAddress(
      "eglCreateSyncKHR");
#endif
#ifndef eglDestroySyncKHR
  eglDestroySyncKHR =
      (EGLBoolean(*)(EGLDisplay, EGLSyncKHR))eglGetProcAddress(
          "eglDestroySyncKHR");
#endif
#ifndef eglClientWaitSyncKHR
  eglClientWaitSyncKHR =
      (EGLint(*)(EGLDisplay, EGLSyncKHR, EGLint,
                 EGLTimeKHR))eglGetProcAddress("eglClientWaitSyncKHR");
#endif
  return NULL;
}

static void vo_init_egl_extensions() {
  static GOnce once = G_ONCE_INIT;
  g_once(&once, vo_init_egl_extensions_once, NULL);
}

#define VIDEO_OUTPUT_BUFFER_COUNT 3

/* One entry of the triple-buffer ring. The FBO and mpv texture live in the
 * render thread's EGL context; the EGLImage is the cross-context handle the
 * raster thread binds to Flutter's texture. */
typedef struct {
  GLuint fbo;
  GLuint mpv_texture;
  EGLImageKHR egl_image;
  guint32 width;
  guint32 height;
} BufferSlot;

/* What happened to the frames mpv rendered, per reporting window. Answers
 * "does every frame reach the screen, and how evenly": a frame that is
 * |replaced| was rendered but overwritten in the mailbox before Flutter's
 * raster thread picked it up, so it was never shown. */
typedef struct {
  gint64 window_started_at;
  guint rendered;  /* published by the render thread */
  guint shown;     /* picked up by the raster thread */
  guint replaced;  /* overwritten before being picked up */
  gint64 last_shown_at;
  gint64 wait_sum; /* render -> pick-up, microseconds */
  gint64 wait_max;
  gint64 interval_min; /* between consecutive pick-ups, microseconds */
  gint64 interval_max;
  gint64 interval_sum;
  guint intervals;
  gint64 render_sum; /* mpv_render_context_render + GPU fence */
  gint64 render_max;
} FrameStats;

#define VIDEO_OUTPUT_STATS_WINDOW_US (5 * G_USEC_PER_SEC)

struct _VideoOutput {
  GObject parent_instance;
  TextureGL* texture_gl;
  EGLDisplay egl_display; /* EGL display (shared with Flutter). */
  EGLContext egl_context; /* Isolated EGL context owned by render thread. */
  EGLSurface egl_surface; /* Placeholder surface (unused). */
  guint8* pixel_buffer;
  TextureSW* texture_sw;
  GMutex mutex; /* S/W rendering only. */
  mpv_handle* handle;
  mpv_render_context* render_context;
  gint64 width;
  gint64 height;
  VideoOutputConfiguration configuration;
  TextureUpdateCallback texture_update_callback;
  gpointer texture_update_callback_context;
  GDestroyNotify texture_update_callback_context_destroy;
  FlTextureRegistrar* texture_registrar;
  gboolean destroyed;

  /* ---- Render thread ---- */
  GThread* render_thread;
  GMutex render_mutex; /* guards render_requested + destroyed */
  GCond render_cond;
  gboolean render_requested;

  /* ---- Buffer ring (slot ownership protected by buffer_mutex) ----
   *
   * Triple buffering with mailbox semantics. The render thread only ever
   * writes into (or rebuilds) a slot that is neither |display_slot| nor
   * |ready_slot|; with three slots such a slot always exists. The raster
   * thread promotes |ready_slot| to |display_slot| and binds its EGLImage
   * while still holding |buffer_mutex|, so the render thread can never
   * touch an image the Flutter texture references. GL resources inside a
   * slot are created/destroyed by the render thread only (and by dispose
   * after the thread has been joined). */
  GMutex buffer_mutex;
  BufferSlot buffers[VIDEO_OUTPUT_BUFFER_COUNT];
  gint display_slot; /* bound to Flutter's texture; -1 = none yet */
  gint ready_slot;   /* newest rendered frame awaiting the raster thread */

  /* ---- Video-dimensions cache (avoids mpv_get_property every frame) ---- */
  GMutex dims_mutex;
  gint64 cached_dw;
  gint64 cached_dh;
  gint64 cached_rotate;
  gboolean dims_valid; /* FALSE = cache must be refreshed from mpv */

  /* ---- Frame pacing statistics (MEDIA_KIT_VIDEO_STATS=1) ----
   * All under |buffer_mutex|. */
  gboolean stats_enabled;
  FrameStats stats;
  gint64 slot_published_at[VIDEO_OUTPUT_BUFFER_COUNT];
};

G_DEFINE_TYPE(VideoOutput, video_output, G_TYPE_OBJECT)

// ---------------------------------------------------------------------------
// Render thread
// ---------------------------------------------------------------------------

/* Render thread (or dispose, after join) only — requires the render EGL
 * context to be current. */
static void buffer_slot_destroy(VideoOutput* self, BufferSlot* slot) {
  if (slot->egl_image != EGL_NO_IMAGE_KHR) {
    eglDestroyImageKHR(self->egl_display, slot->egl_image);
    slot->egl_image = EGL_NO_IMAGE_KHR;
  }
  if (slot->fbo) {
    glDeleteFramebuffers(1, &slot->fbo);
    slot->fbo = 0;
  }
  if (slot->mpv_texture) {
    glDeleteTextures(1, &slot->mpv_texture);
    slot->mpv_texture = 0;
  }
  slot->width = 0;
  slot->height = 0;
}

/* Render thread, |buffer_mutex| held, before |ready_slot| is replaced. */
static void video_output_stats_published(VideoOutput* self,
                                         gint slot_index,
                                         gint64 render_started_at,
                                         gint32 width,
                                         gint32 height) {
  FrameStats* stats = &self->stats;
  gint64 now = g_get_monotonic_time();
  if (stats->window_started_at == 0) {
    stats->window_started_at = now;
  }
  stats->rendered++;
  if (self->ready_slot >= 0) {
    stats->replaced++;
  }
  gint64 render_time = now - render_started_at;
  stats->render_sum += render_time;
  stats->render_max = MAX(stats->render_max, render_time);
  self->slot_published_at[slot_index] = now;

  gint64 elapsed = now - stats->window_started_at;
  if (elapsed < VIDEO_OUTPUT_STATS_WINDOW_US) {
    return;
  }
  g_printerr(
      "media_kit: video stats %.1fs %dx%d: rendered=%u shown=%u replaced=%u "
      "| render ms avg=%.1f max=%.1f | wait ms avg=%.1f max=%.1f "
      "| interval ms min=%.1f avg=%.1f max=%.1f\n",
      elapsed / 1e6, width, height, stats->rendered, stats->shown,
      stats->replaced,
      stats->rendered ? stats->render_sum / 1e3 / stats->rendered : 0.0,
      stats->render_max / 1e3,
      stats->shown ? stats->wait_sum / 1e3 / stats->shown : 0.0,
      stats->wait_max / 1e3,
      stats->intervals ? stats->interval_min / 1e3 : 0.0,
      stats->intervals ? stats->interval_sum / 1e3 / stats->intervals : 0.0,
      stats->interval_max / 1e3);
  gint64 last_shown_at = stats->last_shown_at;
  *stats = FrameStats{};
  stats->window_started_at = now;
  stats->last_shown_at = last_shown_at;
}

/* Raster thread, |buffer_mutex| held, when the mailbox frame is taken. */
static void video_output_stats_shown(VideoOutput* self, gint slot_index) {
  FrameStats* stats = &self->stats;
  gint64 now = g_get_monotonic_time();
  stats->shown++;
  gint64 wait = now - self->slot_published_at[slot_index];
  stats->wait_sum += wait;
  stats->wait_max = MAX(stats->wait_max, wait);
  if (stats->last_shown_at != 0) {
    gint64 interval = now - stats->last_shown_at;
    stats->interval_min =
        stats->intervals ? MIN(stats->interval_min, interval) : interval;
    stats->interval_max = MAX(stats->interval_max, interval);
    stats->interval_sum += interval;
    stats->intervals++;
  }
  stats->last_shown_at = now;
}

static gpointer render_thread_func(gpointer data) {
  VideoOutput* self = (VideoOutput*)data;

  // Take ownership of egl_context on this thread.
  eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                 self->egl_context);

  g_mutex_lock(&self->render_mutex);
  while (TRUE) {
    while (!self->render_requested && !self->destroyed)
      g_cond_wait(&self->render_cond, &self->render_mutex);

    if (self->destroyed) {
      g_mutex_unlock(&self->render_mutex);
      break;
    }

    self->render_requested = FALSE;
    g_mutex_unlock(&self->render_mutex);

    gint32 w = (gint32)video_output_get_width(self);
    gint32 h = (gint32)video_output_get_height(self);

    if (w > 0 && h > 0) {
      // Pick a slot that the raster thread cannot be reading: neither the
      // one bound to Flutter's texture nor the pending mailbox frame. With
      // three slots one always exists. Ownership indices only change on the
      // raster thread (consume) and below (publish), and neither ever makes
      // a slot equal to the one chosen here.
      g_mutex_lock(&self->buffer_mutex);
      gint slot_index = -1;
      for (gint i = 0; i < VIDEO_OUTPUT_BUFFER_COUNT; i++) {
        if (i != self->display_slot && i != self->ready_slot) {
          slot_index = i;
          break;
        }
      }
      g_mutex_unlock(&self->buffer_mutex);

      if (slot_index < 0) {
        // Invariant violation — should be impossible with 3 slots.
        g_printerr("media_kit: render_thread: no writable buffer slot.\n");
        g_mutex_lock(&self->render_mutex);
        continue;
      }

      BufferSlot* slot = &self->buffers[slot_index];

      // (Re)build the slot's resources when dimensions changed or it was
      // never built.
      if (slot->fbo == 0 || w != (gint32)slot->width ||
          h != (gint32)slot->height) {
        buffer_slot_destroy(self, slot);

        // Create texture.
        glGenTextures(1, &slot->mpv_texture);
        glBindTexture(GL_TEXTURE_2D, slot->mpv_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, NULL);
        glBindTexture(GL_TEXTURE_2D, 0);

        // Create FBO.
        glGenFramebuffers(1, &slot->fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, slot->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, slot->mpv_texture, 0);
        GLenum fbo_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);

        if (fbo_status != GL_FRAMEBUFFER_COMPLETE) {
          g_printerr(
              "media_kit: render_thread: Framebuffer incomplete: 0x%x\n",
              fbo_status);
          buffer_slot_destroy(self, slot);
          g_mutex_lock(&self->render_mutex);
          continue;
        }

        // Create EGLImage from the new texture.
        EGLint img_attribs[] = {EGL_NONE};
        slot->egl_image = eglCreateImageKHR(
            self->egl_display, self->egl_context, EGL_GL_TEXTURE_2D_KHR,
            (EGLClientBuffer)(guintptr)slot->mpv_texture, img_attribs);

        slot->width = (guint32)w;
        slot->height = (guint32)h;
      }

      // Render mpv frame into the slot.
      mpv_opengl_fbo fbo = {(gint32)slot->fbo, w, h, 0};
      int flip_y = 0;
      mpv_render_param params[] = {
          {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
          {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
          {MPV_RENDER_PARAM_INVALID, NULL},
      };
      gint64 render_started_at =
          self->stats_enabled ? g_get_monotonic_time() : 0;
      mpv_render_context_render(self->render_context, params);

      // Wait for the GPU to finish rendering before swapping. A fence sync
      // is more precise than glFinish(): it inserts a marker into the command
      // stream and blocks only until that point is reached.
      if (eglCreateSyncKHR && eglClientWaitSyncKHR && eglDestroySyncKHR) {
        EGLSyncKHR sync =
            eglCreateSyncKHR(self->egl_display, EGL_SYNC_FENCE_KHR, NULL);
        if (sync != EGL_NO_SYNC_KHR) {
          eglClientWaitSyncKHR(self->egl_display, sync,
                               EGL_SYNC_FLUSH_COMMANDS_BIT_KHR,
                               EGL_FOREVER_KHR);
          eglDestroySyncKHR(self->egl_display, sync);
        } else {
          glFlush();
        }
      } else {
        glFlush();
      }

      // Publish the slot as the mailbox frame. A previous unconsumed ready
      // frame simply becomes free again — the raster thread always gets the
      // newest frame.
      g_mutex_lock(&self->buffer_mutex);
      if (self->stats_enabled) {
        video_output_stats_published(self, slot_index, render_started_at, w,
                                     h);
      }
      self->ready_slot = slot_index;
      g_mutex_unlock(&self->buffer_mutex);

      fl_texture_registrar_mark_texture_frame_available(
          self->texture_registrar, FL_TEXTURE(self->texture_gl));
    }

    g_mutex_lock(&self->render_mutex);
  }

  // Release egl_context before the thread exits.
  eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                 EGL_NO_CONTEXT);
  return NULL;
}

// ---------------------------------------------------------------------------
// GObject lifecycle
// ---------------------------------------------------------------------------

// On X11, GTK 3 draws through GLX and leaves its GdkGLContext current on the
// platform thread. libglvnd allows one window-system API per thread, so every
// eglMakeCurrent there fails with EGL_BAD_ACCESS until GLX lets go. Step GDK's
// context aside for the duration of our EGL work and put it back afterwards.
static GdkGLContext* vo_gdk_gl_step_aside() {
  GdkGLContext* current = gdk_gl_context_get_current();
  if (current != NULL) {
    g_object_ref(current);
    gdk_gl_context_clear_current();
  }
  return current;
}

static void vo_gdk_gl_restore(GdkGLContext* context) {
  if (context != NULL) {
    gdk_gl_context_make_current(context);
    g_object_unref(context);
  }
}

static void video_output_dispose(GObject* object) {
  VideoOutput* self = VIDEO_OUTPUT(object);

  // H/W
  if (self->texture_gl) {
    // 1. Stop mpv from firing new render callbacks.
    if (self->render_context) {
      mpv_render_context_set_update_callback(self->render_context, NULL, NULL);
    }

    // 2. Unregister the Flutter texture so populate_texture is never called
    //    again. Keep texture_gl alive until after thread join to prevent the
    //    render thread from reading a dangling FL_TEXTURE(self->texture_gl).
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_gl));

    // 3. Signal render thread to stop.
    g_mutex_lock(&self->render_mutex);
    self->destroyed = TRUE;
    g_cond_signal(&self->render_cond);
    g_mutex_unlock(&self->render_mutex);

    // 4. Wait for render thread to finish (it releases egl_context first).
    if (self->render_thread) {
      g_thread_join(self->render_thread);
      self->render_thread = NULL;
    }

    // 5a. Safe to release texture_gl now — render thread has exited.
    g_object_unref(self->texture_gl);
    self->texture_gl = NULL;

    // 5b. Make egl_context current on this thread for resource cleanup.
    GdkGLContext* gdk_context = NULL;
    if (self->egl_context != EGL_NO_CONTEXT) {
      if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
        gdk_context = vo_gdk_gl_step_aside();
      }
      eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                     self->egl_context);
    }

    // 6. Free mpv render context.
    if (self->render_context) {
      mpv_render_context_free(self->render_context);
      self->render_context = NULL;
    }

    // 7. Clean up all GL/EGL resources (egl_context is current).
    for (gint i = 0; i < VIDEO_OUTPUT_BUFFER_COUNT; i++) {
      buffer_slot_destroy(self, &self->buffers[i]);
    }
    self->display_slot = -1;
    self->ready_slot = -1;

    // 8. Release and destroy the isolated EGL context.
    if (self->egl_context != EGL_NO_CONTEXT) {
      eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                     EGL_NO_CONTEXT);
      eglDestroyContext(self->egl_display, self->egl_context);
      self->egl_context = EGL_NO_CONTEXT;
    }
    vo_gdk_gl_restore(gdk_context);
  }

  // S/W
  if (self->texture_sw) {
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_sw));
    g_free(self->pixel_buffer);
    g_object_unref(self->texture_sw);
    self->destroyed = TRUE;
    if (self->render_context != NULL) {
      mpv_render_context_free(self->render_context);
      self->render_context = NULL;
    }
  }

  if (self->texture_update_callback_context_destroy &&
      self->texture_update_callback_context) {
    self->texture_update_callback_context_destroy(
        self->texture_update_callback_context);
    self->texture_update_callback_context = NULL;
  }

  g_mutex_clear(&self->mutex);
  g_mutex_clear(&self->render_mutex);
  g_cond_clear(&self->render_cond);
  g_mutex_clear(&self->buffer_mutex);
  g_mutex_clear(&self->dims_mutex);
  G_OBJECT_CLASS(video_output_parent_class)->dispose(object);
}

static void video_output_class_init(VideoOutputClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = video_output_dispose;
}

static void video_output_init(VideoOutput* self) {
  self->texture_gl = NULL;
  self->egl_display = EGL_NO_DISPLAY;
  self->egl_context = EGL_NO_CONTEXT;
  self->egl_surface = EGL_NO_SURFACE;
  self->texture_sw = NULL;
  self->pixel_buffer = NULL;
  self->handle = NULL;
  self->render_context = NULL;
  self->width = 0;
  self->height = 0;
  self->configuration = VideoOutputConfiguration{};
  self->texture_update_callback = NULL;
  self->texture_update_callback_context = NULL;
  self->texture_update_callback_context_destroy = NULL;
  self->texture_registrar = NULL;
  self->destroyed = FALSE;
  g_mutex_init(&self->mutex);

  // Render thread.
  self->render_thread = NULL;
  self->render_requested = FALSE;
  g_mutex_init(&self->render_mutex);
  g_cond_init(&self->render_cond);

  // Buffer ring.
  g_mutex_init(&self->buffer_mutex);
  for (gint i = 0; i < VIDEO_OUTPUT_BUFFER_COUNT; i++) {
    self->buffers[i].fbo = 0;
    self->buffers[i].mpv_texture = 0;
    self->buffers[i].egl_image = EGL_NO_IMAGE_KHR;
    self->buffers[i].width = 0;
    self->buffers[i].height = 0;
  }
  self->display_slot = -1;
  self->ready_slot = -1;

  // Frame pacing statistics.
  self->stats_enabled =
      g_strcmp0(g_getenv("MEDIA_KIT_VIDEO_STATS"), "1") == 0;
  self->stats = FrameStats{};
  for (gint i = 0; i < VIDEO_OUTPUT_BUFFER_COUNT; i++) {
    self->slot_published_at[i] = 0;
  }

  // Dimensions cache.
  g_mutex_init(&self->dims_mutex);
  self->cached_dw = 0;
  self->cached_dh = 0;
  self->cached_rotate = 0;
  self->dims_valid = FALSE;
}

VideoOutput* video_output_new(FlTextureRegistrar* texture_registrar,
                              FlView* view,
                              gint64 handle,
                              VideoOutputConfiguration configuration) {
  VideoOutput* self = VIDEO_OUTPUT(g_object_new(video_output_get_type(), NULL));
  self->texture_registrar = texture_registrar;
  self->handle = (mpv_handle*)handle;
  self->width = configuration.width;
  self->height = configuration.height;
  self->configuration = configuration;
#ifndef MPV_RENDER_API_TYPE_SW
  // MPV_RENDER_API_TYPE_SW must be available for S/W rendering.
  if (!self->configuration.enable_hardware_acceleration) {
    g_printerr("media_kit: VideoOutput: S/W rendering is not supported.\n");
  }
  self->configuration.enable_hardware_acceleration = TRUE;
#endif
  mpv_set_option_string(self->handle, "video-sync", "audio");
  gboolean hardware_acceleration_supported = FALSE;
  if (self->configuration.enable_hardware_acceleration) {
    vo_init_egl_extensions();

    EGLDisplay flutter_display = eglGetCurrentDisplay();
    EGLContext flutter_context = eglGetCurrentContext();
    EGLSurface flutter_draw_surface = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface flutter_read_surface = eglGetCurrentSurface(EGL_READ);

    // Flutter >= 3.50 no longer leaves a context current on the platform
    // thread while a plugin call runs, so there is nothing to query. Fall
    // back to the display the embedder itself opens (fl_opengl_manager.cc:
    // the platform display of the default GdkDisplay) — EGL hands out the
    // same EGLDisplay for the same native display, which is all the
    // EGLImage hand-over in texture_gl.cc needs.
    GdkGLContext* gdk_context = NULL;
    if (flutter_display == EGL_NO_DISPLAY || flutter_context == EGL_NO_CONTEXT) {
      gdk_context = vo_gdk_gl_step_aside();
      flutter_context = EGL_NO_CONTEXT;
      flutter_display = EGL_NO_DISPLAY;
      GdkDisplay* gdk_display = gdk_display_get_default();
      if (GDK_IS_WAYLAND_DISPLAY(gdk_display)) {
        flutter_display = eglGetPlatformDisplayEXT(
            EGL_PLATFORM_WAYLAND_EXT,
            gdk_wayland_display_get_wl_display(gdk_display), NULL);
      } else if (GDK_IS_X11_DISPLAY(gdk_display)) {
        flutter_display = eglGetPlatformDisplayEXT(
            EGL_PLATFORM_X11_EXT, gdk_x11_display_get_xdisplay(gdk_display),
            NULL);
      }
      if (flutter_display != EGL_NO_DISPLAY &&
          !eglInitialize(flutter_display, NULL, NULL)) {
        flutter_display = EGL_NO_DISPLAY;
      }
    }

    if (flutter_display != EGL_NO_DISPLAY) {
      self->egl_display = flutter_display;

      eglBindAPI(EGL_OPENGL_ES_API);

      EGLConfig config = NULL;
      EGLint config_id = 0;

      if (flutter_context == EGL_NO_CONTEXT) {
        // The attributes the embedder picks its own config with.
        const EGLint config_attribs[] = {
            EGL_RED_SIZE,   8, EGL_GREEN_SIZE,   8, EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE,   8, EGL_STENCIL_SIZE, 8,
            EGL_NONE};
        EGLint num_configs = 0;
        if (!eglChooseConfig(self->egl_display, config_attribs, &config, 1,
                             &num_configs) ||
            num_configs < 1) {
          g_printerr("media_kit: VideoOutput: No usable EGL config.\n");
          config = NULL;
        }
      } else if (eglQueryContext(self->egl_display, flutter_context,
                                 EGL_CONFIG_ID, &config_id)) {
        g_print("media_kit: VideoOutput: Flutter's EGL config ID: %d\n",
                config_id);

        EGLint num_configs = 0;
        EGLint config_attribs[] = {EGL_CONFIG_ID, config_id, EGL_NONE};

        if (eglChooseConfig(self->egl_display, config_attribs, &config, 1,
                            &num_configs) &&
            num_configs > 0) {
          g_print("media_kit: VideoOutput: Using Flutter's EGL config.\n");
        } else {
          g_printerr(
              "media_kit: VideoOutput: Failed to get Flutter's EGL config by "
              "ID.\n");
          config = NULL;
        }
      } else {
        g_printerr(
            "media_kit: VideoOutput: Failed to query Flutter's EGL config "
            "ID.\n");
      }

      if (config != NULL) {
        EGLint context_attribs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE,
        };

        self->egl_context = eglCreateContext(self->egl_display, config,
                                             EGL_NO_CONTEXT, context_attribs);

        if (self->egl_context != EGL_NO_CONTEXT) {
          // Make our isolated context current for mpv initialisation.
          if (eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                             self->egl_context)) {
            self->texture_gl = texture_gl_new(self);

            if (fl_texture_registrar_register_texture(
                    texture_registrar, FL_TEXTURE(self->texture_gl))) {
              mpv_opengl_init_params gl_init_params{
                  [](auto, auto name) {
                    return (void*)eglGetProcAddress(name);
                  },
                  NULL,
              };

              mpv_render_param params[] = {
                  {MPV_RENDER_PARAM_API_TYPE,
                   (void*)MPV_RENDER_API_TYPE_OPENGL},
                  {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS,
                   (void*)&gl_init_params},
                  {MPV_RENDER_PARAM_INVALID, (void*)0},
                  {MPV_RENDER_PARAM_INVALID, (void*)0},
              };

              GdkDisplay* display = gdk_display_get_default();
              if (GDK_IS_WAYLAND_DISPLAY(display)) {
                params[2].type = MPV_RENDER_PARAM_WL_DISPLAY;
                params[2].data =
                    gdk_wayland_display_get_wl_display(display);
              } else if (GDK_IS_X11_DISPLAY(display)) {
                params[2].type = MPV_RENDER_PARAM_X11_DISPLAY;
                params[2].data = gdk_x11_display_get_xdisplay(display);
              }

              if (mpv_render_context_create(&self->render_context,
                                            self->handle, params) == 0) {
                // Signal the render thread instead of calling
                // fl_texture_registrar_mark_texture_frame_available directly.
                mpv_render_context_set_update_callback(
                    self->render_context,
                    [](void* data) {
                      VideoOutput* self = (VideoOutput*)data;
                      if (self->destroyed) {
                        return;
                      }
                      // Invalidate dimension cache so the render thread
                      // fetches fresh video-out-params for this frame.
                      g_mutex_lock(&self->dims_mutex);
                      self->dims_valid = FALSE;
                      g_mutex_unlock(&self->dims_mutex);

                      g_mutex_lock(&self->render_mutex);
                      self->render_requested = TRUE;
                      g_cond_signal(&self->render_cond);
                      g_mutex_unlock(&self->render_mutex);
                    },
                    self);

                hardware_acceleration_supported = TRUE;
                g_print(
                    "media_kit: VideoOutput: H/W rendering with dedicated "
                    "render thread.\n");
              } else {
                g_printerr(
                    "media_kit: VideoOutput: Failed to create "
                    "mpv_render_context.\n");
              }
            } else {
              g_printerr(
                  "media_kit: VideoOutput: Failed to register texture.\n");
            }

            // Release egl_context from this thread before the render thread
            // takes ownership.
            eglMakeCurrent(self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                           EGL_NO_CONTEXT);
            // Restore Flutter's context (when there was one).
            if (flutter_context != EGL_NO_CONTEXT &&
                !eglMakeCurrent(flutter_display, flutter_draw_surface,
                                flutter_read_surface, flutter_context)) {
              g_printerr(
                  "media_kit: VideoOutput: Failed to restore Flutter EGL "
                  "context: 0x%x\n",
                  eglGetError());
            }

            if (hardware_acceleration_supported) {
              // Start the dedicated render thread.
              self->render_thread =
                  g_thread_new("media_kit_render", render_thread_func, self);
            }
          } else {
            g_printerr(
                "media_kit: VideoOutput: Failed to make isolated EGL context "
                "current. Error: 0x%x\n",
                eglGetError());
          }
        } else {
          g_printerr(
              "media_kit: VideoOutput: Failed to create isolated EGL context. "
              "Error: 0x%x\n",
              eglGetError());
        }
      } else {
        g_printerr(
            "media_kit: VideoOutput: Could not obtain Flutter's EGL config.\n");
      }
    } else {
      g_printerr(
          "media_kit: VideoOutput: EGL display or context is invalid.\n");
    }
    vo_gdk_gl_restore(gdk_context);
  }
#ifdef MPV_RENDER_API_TYPE_SW
  if (!hardware_acceleration_supported) {
    g_printerr("media_kit: VideoOutput: S/W rendering.\n");
    self->pixel_buffer = g_new0(guint8, SW_RENDERING_PIXEL_BUFFER_SIZE);
    self->texture_gl = NULL;
    self->texture_sw = texture_sw_new(self);
    if (fl_texture_registrar_register_texture(texture_registrar,
                                              FL_TEXTURE(self->texture_sw))) {
      mpv_render_param params[] = {
          {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
          {MPV_RENDER_PARAM_INVALID, (void*)0},
      };
      if (mpv_render_context_create(&self->render_context, self->handle,
                                    params) == 0) {
        mpv_render_context_set_update_callback(
            self->render_context,
            [](void* data) {
              gdk_threads_add_idle(
                  [](gpointer data) -> gboolean {
                    VideoOutput* self = (VideoOutput*)data;
                    if (self->destroyed) {
                      return FALSE;
                    }
                    g_mutex_lock(&self->mutex);
                    gint64 width = video_output_get_width(self);
                    gint64 height = video_output_get_height(self);
                    if (width > 0 && height > 0) {
                      gint32 size[]{(gint32)width, (gint32)height};
                      gint32 pitch = 4 * (gint32)width;
                      mpv_render_param params[]{
                          {MPV_RENDER_PARAM_SW_SIZE, size},
                          {MPV_RENDER_PARAM_SW_FORMAT, (void*)"rgb0"},
                          {MPV_RENDER_PARAM_SW_STRIDE, &pitch},
                          {MPV_RENDER_PARAM_SW_POINTER, self->pixel_buffer},
                          {MPV_RENDER_PARAM_INVALID, (void*)0},
                      };
                      mpv_render_context_render(self->render_context, params);
                      fl_texture_registrar_mark_texture_frame_available(
                          self->texture_registrar,
                          FL_TEXTURE(self->texture_sw));
                    }
                    g_mutex_unlock(&self->mutex);
                    return FALSE;
                  },
                  data);
            },
            self);
      }
    }
  }
#endif
  return self;
}

void video_output_set_texture_update_callback(
    VideoOutput* self,
    TextureUpdateCallback texture_update_callback,
    gpointer texture_update_callback_context,
    GDestroyNotify texture_update_callback_context_destroy) {
  self->texture_update_callback = texture_update_callback;
  self->texture_update_callback_context = texture_update_callback_context;
  self->texture_update_callback_context_destroy =
      texture_update_callback_context_destroy;
  gint64 texture_id = video_output_get_texture_id(self);
  if (self->width == 0 || self->height == 0) {
    self->texture_update_callback(texture_id, 1, 1,
                                  self->texture_update_callback_context);
  } else {
    self->texture_update_callback(texture_id, self->width, self->height,
                                  self->texture_update_callback_context);
  }
}

void video_output_set_size(VideoOutput* self, gint64 width, gint64 height) {
  if (self->texture_gl) {
    gboolean changed = self->width != width || self->height != height;
    self->width = width;
    self->height = height;
    // mpv only asks for a redraw when it has a new frame. Without this a
    // paused video keeps its old-size frame until playback resumes.
    if (changed && self->render_thread != NULL) {
      g_mutex_lock(&self->render_mutex);
      self->render_requested = TRUE;
      g_cond_signal(&self->render_cond);
      g_mutex_unlock(&self->render_mutex);
    }
  }
  if (self->texture_sw) {
    self->width = CLAMP(width, 0, SW_RENDERING_MAX_WIDTH);
    self->height = CLAMP(height, 0, SW_RENDERING_MAX_HEIGHT);
  }
}

mpv_render_context* video_output_get_render_context(VideoOutput* self) {
  return self->render_context;
}

EGLDisplay video_output_get_egl_display(VideoOutput* self) {
  return self->egl_display;
}

EGLContext video_output_get_egl_context(VideoOutput* self) {
  return self->egl_context;
}

EGLSurface video_output_get_egl_surface(VideoOutput* self) {
  return self->egl_surface;
}

guint8* video_output_get_pixel_buffer(VideoOutput* self) {
  return self->pixel_buffer;
}

static void get_video_dimensions(VideoOutput* self,
                                  gint64* out_width,
                                  gint64* out_height) {
  // Fast path: serve from cache (set valid by mpv update callback, refreshed
  // once per render cycle when invalidated).
  g_mutex_lock(&self->dims_mutex);
  if (self->dims_valid) {
    gint64 dw = self->cached_dw;
    gint64 dh = self->cached_dh;
    gint64 rotate = self->cached_rotate;
    g_mutex_unlock(&self->dims_mutex);

    gint64 width  = (rotate == 0 || rotate == 180) ? dw : dh;
    gint64 height = (rotate == 0 || rotate == 180) ? dh : dw;
    if (self->texture_sw != NULL) {
      if (width >= SW_RENDERING_MAX_WIDTH) {
        width  = SW_RENDERING_MAX_WIDTH;
        height = height > 0 ? width * height / (dw > 0 ? dw : 1) : 0;
      } else if (height >= SW_RENDERING_MAX_HEIGHT) {
        height = SW_RENDERING_MAX_HEIGHT;
        width  = width > 0 ? height * width / (dh > 0 ? dh : 1) : 0;
      }
    }
    *out_width  = width;
    *out_height = height;
    return;
  }
  g_mutex_unlock(&self->dims_mutex);

  // Slow path: query mpv (at most once per frame; callback invalidates cache).
  gint64 dw = 0, dh = 0, rotate = 0;
  mpv_node params;
  mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE, &params);
  if (params.format == MPV_FORMAT_NODE_MAP) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0)     dw     = value.u.int64;
        if (strcmp(key, "dh") == 0)     dh     = value.u.int64;
        if (strcmp(key, "rotate") == 0) rotate = value.u.int64;
      }
    }
    mpv_free_node_contents(&params);
  }

  // Update cache.
  g_mutex_lock(&self->dims_mutex);
  self->cached_dw     = dw;
  self->cached_dh     = dh;
  self->cached_rotate = rotate;
  self->dims_valid    = TRUE;
  g_mutex_unlock(&self->dims_mutex);

  gint64 width  = (rotate == 0 || rotate == 180) ? dw : dh;
  gint64 height = (rotate == 0 || rotate == 180) ? dh : dw;
  if (self->texture_sw != NULL) {
    if (width >= SW_RENDERING_MAX_WIDTH) {
      width  = SW_RENDERING_MAX_WIDTH;
      height = height > 0 ? width * height / (dw > 0 ? dw : 1) : 0;
    } else if (height >= SW_RENDERING_MAX_HEIGHT) {
      height = SW_RENDERING_MAX_HEIGHT;
      width  = width > 0 ? height * width / (dh > 0 ? dh : 1) : 0;
    }
  }
  *out_width  = width;
  *out_height = height;
}

gint64 video_output_get_width(VideoOutput* self) {
  if (self->width) {
    return self->width;
  }
  gint64 width = 0, height = 0;
  get_video_dimensions(self, &width, &height);
  return width;
}

gint64 video_output_get_height(VideoOutput* self) {
  if (self->height) {
    return self->height;
  }
  gint64 width = 0, height = 0;
  get_video_dimensions(self, &width, &height);
  return height;
}

gint64 video_output_get_texture_id(VideoOutput* self) {
  if (self->texture_gl) {
    return (gint64)self->texture_gl;
  }
  if (self->texture_sw) {
    return (gint64)self->texture_sw;
  }
  g_assert_not_reached();
  return -1;
}

void video_output_notify_texture_update(VideoOutput* self) {
  gint64 id = video_output_get_texture_id(self);
  gint64 width = video_output_get_width(self);
  gint64 height = video_output_get_height(self);
  gpointer context = self->texture_update_callback_context;
  if (self->texture_update_callback != NULL) {
    self->texture_update_callback(id, width, height, context);
  }
}

gboolean video_output_bind_display_image(VideoOutput* self,
                                         guint32 texture_name,
                                         guint32* out_width,
                                         guint32* out_height) {
  g_mutex_lock(&self->buffer_mutex);

  if (self->ready_slot >= 0) {
    // Consume the mailbox frame: promote it to display (the old display
    // slot becomes free for the render thread). The bind happens while
    // still holding buffer_mutex so the slot can never be recycled between
    // being claimed and being attached to Flutter's texture.
    self->display_slot = self->ready_slot;
    self->ready_slot = -1;
    if (self->stats_enabled) {
      video_output_stats_shown(self, self->display_slot);
    }
    BufferSlot* slot = &self->buffers[self->display_slot];
    glBindTexture(GL_TEXTURE_2D, texture_name);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D,
                                 (GLeglImageOES)slot->egl_image);
    glBindTexture(GL_TEXTURE_2D, 0);
  }

  if (self->display_slot < 0) {
    g_mutex_unlock(&self->buffer_mutex);
    return FALSE;
  }

  BufferSlot* slot = &self->buffers[self->display_slot];
  *out_width = slot->width;
  *out_height = slot->height;
  gboolean valid =
      slot->egl_image != EGL_NO_IMAGE_KHR && slot->width > 0 && slot->height > 0;
  g_mutex_unlock(&self->buffer_mutex);
  return valid;
}
