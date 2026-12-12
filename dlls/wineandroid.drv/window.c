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

#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <android/native_window.h>

#include "androiddrv.h"
#include "youri_fb.h"
#include "ntuser.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(androiddrv);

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
/* Frames shown by GL swaps (the host's compositor counts the ones it shows itself). */
static unsigned int frame_counter;

void android_count_frame(void)
{
    __atomic_add_fetch( &frame_counter, 1, __ATOMIC_RELAXED );
}

__attribute__((visibility("default")))
unsigned int wine_android_frame_count(void)
{
    return __atomic_load_n( &frame_counter, __ATOMIC_RELAXED );
}

/* The screen: a framebuffer in shared memory, written by every Wine process and shown by the host app's GPU
 * compositor. WINEANDROID_FB = "fd,eventfd,size", inherited from the host through exec(). */
static struct youri_fb_header *fb;
static unsigned char *fb_pixels;
static int fb_event = -1;
static pthread_once_t fb_once = PTHREAD_ONCE_INIT;

static void fb_attach(void)
{
    const char *s = getenv( "WINEANDROID_FB" );
    int fd, ev;
    size_t size;
    void *map;

    if (!s || sscanf( s, "%d,%d,%zu", &fd, &ev, &size ) != 3)
    {
        ERR( "WINEANDROID_FB not set: the host app is too old for this Winedroid, nothing will be shown\n" );
        return;
    }
    map = mmap( NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
    if (map == MAP_FAILED || ((struct youri_fb_header *)map)->magic != YOURI_FB_MAGIC)
    {
        ERR( "cannot map the shared framebuffer (fd %d, %zu bytes)\n", fd, size );
        return;
    }
    fb = map;
    fb_pixels = (unsigned char *)map + YOURI_FB_HEADER;
    fb_event = ev;
    TRACE( "shared framebuffer %ux%u\n", fb->width, fb->height );
}

/* The same spinlock also guards the pixels, so the host's compositor copies a whole frame and never
 * a half-written one: hold it around the copy and the rectangle update, then signal once. */
static void fb_lock(void)
{
    while (__atomic_exchange_n( &fb->lock, 1, __ATOMIC_ACQUIRE )) sched_yield();
}

static void fb_unlock(void)
{
    __atomic_store_n( &fb->lock, 0, __ATOMIC_RELEASE );
}

static void fb_mark_dirty_locked( int x0, int y0, int x1, int y1 )
{
    if (fb->dx1 <= fb->dx0) { fb->dx0 = x0; fb->dy0 = y0; fb->dx1 = x1; fb->dy1 = y1; }
    else
    {
        fb->dx0 = min( fb->dx0, x0 ); fb->dy0 = min( fb->dy0, y0 );
        fb->dx1 = max( fb->dx1, x1 ); fb->dy1 = max( fb->dy1, y1 );
    }
}

static void fb_signal(void)
{
    uint64_t one = 1;

    if (write( fb_event, &one, sizeof(one) ) < 0) { /* the compositor polls anyway */ }
}

/***********************************************************************
 *           wine_android_set_surface
 *
 * Called by the host app (JNI, same process) with the ANativeWindow of its
 * SurfaceView. It is only for the GL and Vulkan paths now: the host's compositor shows the
 * screen. Passing NULL releases the window.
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
        if (!getenv( "WINEANDROID_DISPLAY" ))   /* an old host: the display is the Surface */
        {
            android_display.width = ANativeWindow_getWidth( window );
            android_display.height = ANativeWindow_getHeight( window );
            if (refresh_hz > 0) android_display.refresh_hz = refresh_hz;
        }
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

/***********************************************************************
 *           Window surfaces (GDI windows)
 *
 * Every top-level window draws into a DIB owned by win32u. On flush the dirty part is
 * copied (BGRA -> RGBA) into the ANativeWindow at the window's screen position and posted.
 * This is the software path: ordinary Windows programs and the desktop. Games use the
 * Vulkan/OpenGL client surfaces above, which own the ANativeWindow instead (the lock then fails
 * and the flush does nothing).
 */
struct android_window_surface
{
    struct window_surface header;
    int origin_x, origin_y;   /* screen position of the surface rect */
    RECT last;                /* where the window was on screen the last time */
};

static struct android_window_surface *get_android_surface( struct window_surface *surface )
{
    return CONTAINING_RECORD( surface, struct android_window_surface, header );
}

static void android_surface_set_clip( struct window_surface *surface, const RECT *rects, UINT count )
{
}

static BOOL android_surface_flush( struct window_surface *window_surface, const RECT *rect, const RECT *dirty,
                                   const BITMAPINFO *color_info, const void *color_bits, BOOL shape_changed,
                                   const BITMAPINFO *shape_info, const void *shape_bits )
{
    struct android_window_surface *surface = get_android_surface( window_surface );
    int src_stride = color_info->bmiHeader.biWidth, x0, y0, x1, y1, y;

    pthread_once( &fb_once, fb_attach );
    if (!fb) return TRUE;

    /* dirty (surface coordinates) -> screen, clipped to the display */
    x0 = max( 0, surface->origin_x + dirty->left );
    y0 = max( 0, surface->origin_y + dirty->top );
    x1 = min( (int)fb->width, surface->origin_x + dirty->right );
    y1 = min( (int)fb->height, surface->origin_y + dirty->bottom );
    if (x1 <= x0 || y1 <= y0) return TRUE;

    fb_lock();
    for (y = y0; y < y1; y++)
    {
        const UINT *src = (const UINT *)color_bits + (y - surface->origin_y) * src_stride + (x0 - surface->origin_x);
        UINT *dst = (UINT *)fb_pixels + (size_t)y * fb->width + x0;
        int x;
        for (x = 0; x < x1 - x0; x++)
        {
            UINT p = src[x];   /* BGRA in memory */
            dst[x] = 0xff000000 | (p & 0x0000ff00) | ((p & 0x00ff0000) >> 16) | ((p & 0x000000ff) << 16);
        }
    }
    fb_mark_dirty_locked( x0, y0, x1, y1 );
    fb_unlock();
    fb_signal();
    return TRUE;
}

static void android_surface_destroy( struct window_surface *surface )
{
}

static const struct window_surface_funcs android_window_surface_funcs =
{
    android_surface_set_clip,
    android_surface_flush,
    android_surface_destroy,
};

BOOL ANDROID_CreateWindowSurface( HWND hwnd, BOOL layered, const RECT *surface_rect, struct window_surface **window_surface )
{
    char buffer[FIELD_OFFSET( BITMAPINFO, bmiColors[256] )];
    BITMAPINFO *info = (BITMAPINFO *)buffer;
    struct window_surface *previous = *window_surface;

    TRACE( "hwnd %p layered %d rect %s\n", hwnd, layered, wine_dbgstr_rect( surface_rect ));

    if (previous && previous->funcs == &android_window_surface_funcs) return TRUE;

    memset( info, 0, sizeof(*info) );
    info->bmiHeader.biSize        = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth       = surface_rect->right;
    info->bmiHeader.biHeight      = -surface_rect->bottom;   /* top-down */
    info->bmiHeader.biPlanes      = 1;
    info->bmiHeader.biBitCount    = 32;
    info->bmiHeader.biSizeImage   = surface_rect->right * surface_rect->bottom * 4;
    info->bmiHeader.biCompression = BI_RGB;

    *window_surface = window_surface_create( sizeof(struct android_window_surface), &android_window_surface_funcs,
                                             hwnd, surface_rect, info, 0 );
    memset( &get_android_surface( *window_surface )->last, 0, sizeof(RECT) );
    if (previous) window_surface_release( previous );
    return TRUE;
}

/***********************************************************************
 *           ANDROID_HasWindowManager
 *
 * There is no window manager and the Android app already has its own title bar. Answering "steamcompmgr"
 * (gamescope) turns on Wine's undecorated mode for that case: no caption and no frame, maximised windows
 * fill the display, minimise is ignored. WINEANDROID_FRAMES=1 brings the Windows frames back.
 */
BOOL ANDROID_HasWindowManager( const char *name )
{
    static int frames = -1;

    if (frames == -1) frames = getenv( "WINEANDROID_FRAMES" ) && getenv( "WINEANDROID_FRAMES" )[0] == '1';
    return !frames && !strcmp( name, "steamcompmgr" );
}

void ANDROID_WindowPosChanged( HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                               const struct window_rects *new_rects, struct window_surface *surface )
{
    RECT old = {0}, r;
    BOOL have_old = FALSE, moved = FALSE;

    TRACE( "hwnd %p %s surface %p\n", hwnd, debugstr_window_rects( new_rects ), surface );
    if (surface && surface->funcs == &android_window_surface_funcs)
    {
        struct android_window_surface *s = get_android_surface( surface );

        window_surface_lock( surface );
        old = s->last;
        have_old = old.right > old.left && old.bottom > old.top;
        s->origin_x = new_rects->visible.left;
        s->origin_y = new_rects->visible.top;
        s->last = new_rects->visible;
        window_surface_unlock( surface );
        window_surface_flush( surface );
        moved = have_old && (old.left != new_rects->visible.left || old.top != new_rects->visible.top ||
                             old.right != new_rects->visible.right || old.bottom != new_rects->visible.bottom);
    }

    /* The screen is one framebuffer, there is no window manager to expose what a window used to cover:
     * when a top-level window goes away or moves, make everything under its old place repaint. */
    if (((swp_flags & SWP_HIDEWINDOW) || moved) && NtUserGetAncestor( hwnd, GA_PARENT ) == NtUserGetDesktopWindow())
    {
        if (have_old) r = old;
        else { r.left = r.top = 0; r.right = android_display.width; r.bottom = android_display.height; }
        NtUserRedrawWindow( NtUserGetDesktopWindow(), &r, 0, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME );
    }
}
