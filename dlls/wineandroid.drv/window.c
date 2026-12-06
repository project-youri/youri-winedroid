/*
 * Android graphics driver: the host app's Surface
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

#include <android/native_window.h>

#include "androiddrv.h"

static pthread_mutex_t window_mutex = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *main_window;
static BOOL main_window_in_use;

/***********************************************************************
 *           wine_android_set_surface
 *
 * Called by the host app (JNI, same process) with the ANativeWindow of its
 * SurfaceView, and the refresh rate of the display (0 keeps the old value).
 * Passing NULL releases the window. Must be called before the first window
 * is created.
 */
__attribute__((visibility("default")))
void wine_android_set_surface( ANativeWindow *window, int refresh_hz )
{
    pthread_mutex_lock( &window_mutex );
    if (main_window) ANativeWindow_release( main_window );
    main_window = window;
    if (window)
    {
        ANativeWindow_acquire( window );
        android_display.width = ANativeWindow_getWidth( window );
        android_display.height = ANativeWindow_getHeight( window );
        if (refresh_hz > 0) android_display.refresh_hz = refresh_hz;
    }
    pthread_mutex_unlock( &window_mutex );
}

/* Hand out the main window to a single owner: Android allows one producer
 * (one EGL/Vulkan surface) per ANativeWindow. */
ANativeWindow *android_acquire_main_window(void)
{
    ANativeWindow *ret = NULL;

    pthread_mutex_lock( &window_mutex );
    if (main_window && !main_window_in_use)
    {
        main_window_in_use = TRUE;
        ret = main_window;
    }
    pthread_mutex_unlock( &window_mutex );
    return ret;
}

void android_release_main_window( ANativeWindow *window )
{
    pthread_mutex_lock( &window_mutex );
    if (window == main_window) main_window_in_use = FALSE;
    pthread_mutex_unlock( &window_mutex );
}

/***********************************************************************
 *           Client surfaces
 *
 * A client surface ties a Vulkan swapchain to its HWND. The pixels go straight
 * from the GPU to the ANativeWindow, SurfaceFlinger composites them: there is
 * nothing to draw, copy or present on our side.
 */
struct android_client_surface
{
    struct client_surface client;
    ANativeWindow *window;
};

static void android_client_surface_destroy( struct client_surface *client )
{
    struct android_client_surface *surface = CONTAINING_RECORD( client, struct android_client_surface, client );

    if (surface->window) android_release_main_window( surface->window );
}

static void android_client_surface_noop( struct client_surface *client ) {}
static void android_client_surface_present( struct client_surface *client, HDC hdc ) {}

static const struct client_surface_funcs android_vulkan_client_funcs =
{
    .destroy = android_client_surface_destroy,
    .detach = android_client_surface_noop,
    .update = android_client_surface_noop,
    .present = android_client_surface_present,
};

/* Takes ownership of one reference on the main window (see android_acquire_main_window). */
struct client_surface *android_client_surface_create( HWND hwnd, ANativeWindow *window )
{
    struct android_client_surface *surface;

    if (!(surface = client_surface_create( sizeof(*surface), &android_vulkan_client_funcs, hwnd ))) return NULL;
    surface->window = window;
    return &surface->client;
}
