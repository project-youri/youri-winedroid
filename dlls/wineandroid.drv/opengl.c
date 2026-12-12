/*
 * Android graphics driver: OpenGL on EGL
 *
 * win32u already implements WGL on top of EGL. This file only provides what
 * is Android specific: the EGL platform and the window surface, which is the
 * ANativeWindow of the host app. The EGL library itself is selected with
 * WINE_EGL_LIBRARY (desktop GL needs a bundled implementation such as Zink,
 * the system libEGL only exposes GLES).
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdlib.h>
#include <android/native_window.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "androiddrv.h"
#include "ntuser.h"
#include "wine/opengl_driver.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(androiddrv);

/* Window surfaces on an ANativeWindow are served by Mesa's surfaceless platform
 * (patched for Android, see android/zink); the system libEGL has no desktop GL. */
#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

static const struct egl_platform *egl;
static const struct opengl_funcs *funcs;
static struct opengl_driver_funcs android_driver_funcs;

struct android_gl_drawable
{
    struct opengl_drawable base;
    ANativeWindow *window;   /* NULL when rendering to a pbuffer (secondary windows) */
};

static struct android_gl_drawable *impl_from_opengl_drawable( struct opengl_drawable *base )
{
    return CONTAINING_RECORD( base, struct android_gl_drawable, base );
}

static EGLConfig egl_config_for_format( int format )
{
    return egl->configs[(format - 1) % egl->config_count];
}

/* The client surface only ties the drawable to its HWND, the pixels go straight
 * to the ANativeWindow and are composited by SurfaceFlinger. */
static void client_noop( struct client_surface *client ) {}
static void client_present( struct client_surface *client, HDC hdc ) {}

static const struct client_surface_funcs android_client_funcs =
{
    .destroy = client_noop,
    .detach = client_noop,
    .update = client_noop,
    .present = client_present,
};

static void android_drawable_destroy( struct opengl_drawable *base )
{
    struct android_gl_drawable *gl = impl_from_opengl_drawable( base );

    TRACE( "%s\n", debugstr_opengl_drawable( base ));

    if (base->surface) funcs->p_eglDestroySurface( egl->display, base->surface );
    if (gl->window) android_release_main_window( gl->window );
}

static void android_drawable_flush( struct opengl_drawable *base, UINT flags )
{
    if (flags & GL_FLUSH_INTERVAL) funcs->p_eglSwapInterval( egl->display, abs( base->interval ));
}

static BOOL android_drawable_swap( struct opengl_drawable *base )
{
    struct android_gl_drawable *gl = impl_from_opengl_drawable( base );

    /* Secondary (pbuffer) windows are never shown: nothing to swap. */
    if (!gl->window) return TRUE;
    if (!funcs->p_eglSwapBuffers( egl->display, base->surface )) return FALSE;
    android_count_frame();
    return TRUE;
}

static const struct opengl_drawable_funcs android_drawable_funcs =
{
    .destroy = android_drawable_destroy,
    .flush = android_drawable_flush,
    .swap = android_drawable_swap,
};

static BOOL android_surface_create( HWND hwnd, BOOL raw, int format, struct opengl_drawable **drawable )
{
    EGLConfig config = egl_config_for_format( format );
    struct opengl_drawable *previous = *drawable;
    struct client_surface *client;
    struct android_gl_drawable *gl;
    RECT rect;

    TRACE( "hwnd=%p format=%d\n", hwnd, format );

    if (previous && previous->format == format) return TRUE;

    NtUserGetClientRect( hwnd, &rect, NtUserGetDpiForWindow( hwnd ));
    if (rect.right <= rect.left) rect.right = rect.left + 1;
    if (rect.bottom <= rect.top) rect.bottom = rect.top + 1;

    if (!(client = client_surface_create( sizeof(*client), &android_client_funcs, hwnd ))) return FALSE;
    gl = opengl_drawable_create( sizeof(*gl), &android_drawable_funcs, format, client );
    client_surface_release( client );
    if (!gl) return FALSE;

    gl->base.buffer_map[0] = GL_BACK_LEFT;
    gl->base.buffer_map[1] = GL_BACK_RIGHT;
    gl->base.buffer_map[GL_FRONT - GL_FRONT_LEFT] = GL_BACK;
    gl->base.buffer_map[GL_FRONT_AND_BACK - GL_FRONT_LEFT] = GL_BACK;

    if ((gl->window = android_acquire_main_window()))
    {
        /* Render at the size the app asked for; SurfaceFlinger/HWC scales it to
         * the screen for free, so a low-resolution game costs less GPU. */
        ANativeWindow_setBuffersGeometry( gl->window, rect.right - rect.left, rect.bottom - rect.top, 0 );
        gl->base.surface = funcs->p_eglCreateWindowSurface( egl->display, config, gl->window, NULL );
    }
    else
    {
        EGLint attribs[] = { EGL_WIDTH, rect.right - rect.left, EGL_HEIGHT, rect.bottom - rect.top, EGL_NONE };
        WARN( "main window unavailable, using an offscreen pbuffer for %p\n", hwnd );
        gl->base.surface = funcs->p_eglCreatePbufferSurface( egl->display, config, attribs );
    }
    if (!gl->base.surface) goto err;

    TRACE( "Created drawable %s with egl_surface %p\n", debugstr_opengl_drawable( &gl->base ), gl->base.surface );

    if (previous) opengl_drawable_release( previous );
    *drawable = &gl->base;
    return TRUE;

err:
    opengl_drawable_release( &gl->base );
    return FALSE;
}

static void android_init_egl_platform( struct egl_platform *platform )
{
    platform->type = EGL_PLATFORM_SURFACELESS_MESA;
    platform->native_display = EGL_DEFAULT_DISPLAY;
    egl = platform;
}

/**********************************************************************
 *           ANDROID_OpenGLInit
 */
UINT ANDROID_OpenGLInit( UINT version, const struct opengl_funcs *opengl_funcs,
                         const struct opengl_driver_funcs **driver_funcs )
{
    if (version != WINE_OPENGL_DRIVER_VERSION)
    {
        ERR( "Version mismatch, opengl32 wants %u but driver has %u\n", version, WINE_OPENGL_DRIVER_VERSION );
        return STATUS_INVALID_PARAMETER;
    }

    if (!opengl_funcs->egl_handle) return STATUS_NOT_SUPPORTED;
    funcs = opengl_funcs;

    /* Everything not listed here is the generic EGL implementation of win32u. */
    android_driver_funcs = **driver_funcs;
    android_driver_funcs.p_init_egl_platform = android_init_egl_platform;
    android_driver_funcs.p_surface_create = android_surface_create;

    *driver_funcs = &android_driver_funcs;
    return STATUS_SUCCESS;
}
