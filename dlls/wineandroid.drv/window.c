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
#include "present.h"
#include "youri_fb.h"
#include "ntuser.h"
#include "ntgdi.h"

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

/* The screen: window slots and pixel buffers in shared memory, written by every Wine process and drawn by the
 * host app's GPU compositor. WINEANDROID_FB = "fd,eventfd,size", inherited from the host through exec(). */
static struct youri_fb_header *fb;

/* The host shows the soft keyboard while this is 1 (a text caret exists) */
void android_set_kbd( int want )
{
    if (fb) __atomic_store_n( &fb->kbd, want ? 1 : 0, __ATOMIC_RELEASE );
}
static unsigned char *fb_arena;

/***********************************************************************
 *           ANDROID_SetCursor
 *
 * The host draws the pointer: tell it which of the system shapes Windows wants. Cursors an application
 * made itself are not copied yet and show as the arrow.
 */
void ANDROID_SetCursor( HWND hwnd, HCURSOR cursor )
{
    static const struct { UINT id; uint32_t shape; } shapes[] =
    {
        { 32513, YOURI_CURSOR_IBEAM },     { 32514, YOURI_CURSOR_WAIT },      { 32515, YOURI_CURSOR_CROSS },
        { 32516, YOURI_CURSOR_UP },        { 32642, YOURI_CURSOR_SIZE_NWSE }, { 32643, YOURI_CURSOR_SIZE_NESW },
        { 32644, YOURI_CURSOR_SIZE_WE },   { 32645, YOURI_CURSOR_SIZE_NS },   { 32646, YOURI_CURSOR_SIZE_ALL },
        { 32648, YOURI_CURSOR_NO },        { 32649, YOURI_CURSOR_HAND },      { 32650, YOURI_CURSOR_APPSTARTING },
        { 32651, YOURI_CURSOR_HELP },
    };
    uint32_t shape = YOURI_CURSOR_ARROW;

    if (!fb) return;
    if (!cursor) shape = YOURI_CURSOR_NONE;
    else
    {
        WCHAR module_name[MAX_PATH], res_name[MAX_PATH];
        UNICODE_STRING module = { 0, sizeof(module_name), module_name };
        UNICODE_STRING res = { 0, sizeof(res_name), res_name };
        ICONINFO info;
        unsigned int i;

        if (NtUserGetIconInfo( cursor, &info, &module, &res, NULL, 0 ))
        {
            if (info.hbmColor) NtGdiDeleteObjectApp( info.hbmColor );
            if (info.hbmMask) NtGdiDeleteObjectApp( info.hbmMask );
            /* a numbered resource comes back with no name, its number in place of the buffer */
            if (!res.Length)
                for (i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
                    if (LOWORD( res.Buffer ) == shapes[i].id) shape = shapes[i].shape;
        }
    }
    __atomic_store_n( &fb->cursor, shape, __ATOMIC_RELEASE );
}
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
        ERR( "cannot map the shared screen (fd %d, %zu bytes): is the host app older than this Winedroid?\n", fd, size );
        return;
    }
    fb = map;
    fb_arena = (unsigned char *)map + YOURI_ARENA_OFFSET;
    fb_event = ev;
    TRACE( "shared screen %ux%u\n", fb->width, fb->height );
}

static void fb_lock(void) { while (__atomic_exchange_n( &fb->lock, 1, __ATOMIC_ACQUIRE )) sched_yield(); }
static void fb_unlock(void) { __atomic_store_n( &fb->lock, 0, __ATOMIC_RELEASE ); }

/* Something the compositor must draw changed. */
static void fb_wake(void)
{
    uint64_t one = 1;

    __atomic_add_fetch( &fb->changes, 1, __ATOMIC_RELEASE );
    if (write( fb_event, &one, sizeof(one) ) < 0) { /* the compositor polls anyway */ }
}

/* Gives a window a slot and a buffer of w x h pixels in the arena (first fit). Returns -1 when there is no room. */
static int slot_alloc( HWND hwnd, int w, int h, uint32_t *gen )
{
    uint64_t bytes = ((uint64_t)w * h * 4 + 4095) & ~4095ull, cand = 0;
    int i, j, slot = -1, moved;

    pthread_once( &fb_once, fb_attach );
    if (!fb || w <= 0 || h <= 0) return -1;

    fb_lock();
    for (i = 0; i < YOURI_MAX_WINDOWS; i++) if (fb->win[i].state == YOURI_WIN_FREE) { slot = i; break; }
    if (slot >= 0)
    {
        do
        {
            moved = 0;
            for (j = 0; j < YOURI_MAX_WINDOWS; j++)
            {
                struct youri_window *o = &fb->win[j];
                uint64_t o_bytes = ((uint64_t)o->w * o->h * 4 + 4095) & ~4095ull;
                if (o->state == YOURI_WIN_FREE) continue;
                if (cand < o->off + o_bytes && o->off < cand + bytes) { cand = o->off + o_bytes; moved = 1; }
            }
        } while (moved);
        if (cand + bytes <= fb->arena_size)
        {
            struct youri_window *n = &fb->win[slot];
            n->state = YOURI_WIN_HIDDEN;   /* shown by its first flush */
            n->seq = 0;
            n->gen++;
            n->w = w; n->h = h;
            n->x = n->y = 0;
            n->off = (uint32_t)cand;
            n->dy0 = n->dy1 = 0;
            /* A new window is in front until update_z_order() puts it where Wine has it. The desktop
             * window is not one of its own children, so it is never reordered: keep it at the bottom. */
            n->z = hwnd == NtUserGetDesktopWindow() ? 0 : (1 << 20) + (fb->zcounter += 2);
            n->hwnd = (UINT_PTR)hwnd;
            *gen = n->gen;
        }
        else slot = -1;
    }
    fb_unlock();
    if (slot < 0) ERR( "no room for a %dx%d window buffer\n", w, h );
    else memset( fb_arena + fb->win[slot].off, 0, bytes );
    return slot;
}

static void slot_free( int slot, uint32_t gen )
{
    if (!fb || slot < 0) return;
    fb_lock();
    if (fb->win[slot].gen == gen)   /* never free a slot that was handed to another window meanwhile */
    {
        fb->win[slot].state = YOURI_WIN_FREE;
        fb->win[slot].w = fb->win[slot].h = 0;
    }
    fb_unlock();
    fb_wake();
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
    ANativeWindow *window;          /* the app's Surface, or NULL */
    struct youri_present *present;  /* or an image reader of our own, shown by the host */
};

/* Tells the host where the window is. */
static void client_surface_place( struct android_client_surface *surface )
{
    HWND hwnd = surface->client.hwnd;
    POINT pt = {0, 0};
    RECT rect = {0};
    DWORD style;
    UINT dpi;

    if (!surface->present || !hwnd) return;
    dpi = NtUserGetDpiForWindow( hwnd );
    style = NtUserGetWindowLongW( hwnd, GWL_STYLE );
    NtUserGetClientRect( hwnd, &rect, dpi );
    NtUserMapWindowPoints( hwnd, 0, &pt, 1, dpi );
    youri_present_geometry( surface->present, pt.x, pt.y, rect.right - rect.left, rect.bottom - rect.top,
                            NtUserIsWindowVisible( hwnd ) && !(style & WS_MINIMIZE) );
}

static void android_client_surface_destroy( struct client_surface *client )
{
    struct android_client_surface *surface = CONTAINING_RECORD( client, struct android_client_surface, client );

    if (surface->present) youri_present_destroy( surface->present );
    if (surface->window) android_release_main_window( surface->window );
}

static void android_client_surface_detach( struct client_surface *client )
{
    struct android_client_surface *surface = CONTAINING_RECORD( client, struct android_client_surface, client );

    if (surface->present) youri_present_geometry( surface->present, 0, 0, 0, 0, FALSE );
}

static void android_client_surface_update( struct client_surface *client )
{
    client_surface_place( CONTAINING_RECORD( client, struct android_client_surface, client ) );
}

static void android_client_surface_present( struct client_surface *client, HDC hdc )
{
    client_surface_place( CONTAINING_RECORD( client, struct android_client_surface, client ) );
}

static const struct client_surface_funcs android_vulkan_client_funcs =
{
    .destroy = android_client_surface_destroy,
    .detach = android_client_surface_detach,
    .update = android_client_surface_update,
    .present = android_client_surface_present,
};

/* Draws into an image reader that the host shows when it offers that (games run in processes without
 * the app's Surface), else on the main window, of which there is only one. */
struct client_surface *android_client_surface_create( HWND hwnd, ANativeWindow **window )
{
    struct android_client_surface *surface;

    if (!(surface = client_surface_create( sizeof(*surface), &android_vulkan_client_funcs, hwnd ))) return NULL;

    if ((surface->present = youri_present_create( android_display.width, android_display.height )))
        *window = youri_present_window( surface->present );
    else if ((surface->window = android_acquire_main_window()))
        *window = surface->window;
    else
    {
        client_surface_release( &surface->client );
        return NULL;
    }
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
    int slot;                 /* window slot in the shared screen, -1 when there is none */
    uint32_t gen;             /* generation of the slot when we got it */
    int origin_x, origin_y;   /* screen position of the surface rect */
    int vis_w, vis_h;         /* size of the window inside the (padded) surface */
    BOOL hidden;              /* the window was hidden but kept its surface */
    BOOL painted;             /* the first flush happened: there is something to show */
};

static struct android_window_surface *get_android_surface( struct window_surface *surface )
{
    return CONTAINING_RECORD( surface, struct android_window_surface, header );
}

static void android_surface_set_clip( struct window_surface *surface, const RECT *rects, UINT count )
{
}

/* Publishes the position and visibility of the surface's window. */
static void surface_publish( struct android_window_surface *s )
{
    struct youri_window *w;

    if (!fb || s->slot < 0) return;
    w = &fb->win[s->slot];
    fb_lock();
    if (w->gen != s->gen) { fb_unlock(); return; }   /* the slot is not ours any more */
    w->x = s->origin_x;
    w->y = s->origin_y;
    w->vw = s->vis_w;
    w->vh = s->vis_h;
    w->state = (s->painted && !s->hidden) ? YOURI_WIN_VISIBLE : YOURI_WIN_HIDDEN;
    if (w->state == YOURI_WIN_VISIBLE)   /* a window has one picture: an older buffer of it must not stay on screen */
    {
        int i;
        for (i = 0; i < YOURI_MAX_WINDOWS; i++)
            if (i != s->slot && fb->win[i].state == YOURI_WIN_VISIBLE && fb->win[i].hwnd == w->hwnd)
                fb->win[i].state = YOURI_WIN_HIDDEN;
    }
    fb_unlock();
    fb_wake();
}

static BOOL android_surface_flush( struct window_surface *window_surface, const RECT *rect, const RECT *dirty,
                                   const BITMAPINFO *color_info, const void *color_bits, BOOL shape_changed,
                                   const BITMAPINFO *shape_info, const void *shape_bits )
{
    struct android_window_surface *surface = get_android_surface( window_surface );
    int w = color_info->bmiHeader.biWidth, h = abs( color_info->bmiHeader.biHeight ), y0, y1;
    struct youri_window *win;

    if (!fb || surface->slot < 0) return TRUE;
    win = &fb->win[surface->slot];
    if (win->gen != surface->gen || (int)win->w != w || (int)win->h != h) return TRUE;   /* a stale surface of a window that was resized */

    y0 = max( 0, dirty->top );
    y1 = min( h, dirty->bottom );
    if (y1 <= y0) return TRUE;

    /* the buffer has the same layout as the DIB (BGRA, top-down, same stride): copy the changed rows */
    __atomic_add_fetch( &win->seq, 1, __ATOMIC_ACQ_REL );   /* odd: the compositor will not read it now */
    memcpy( fb_arena + win->off + (size_t)y0 * w * 4, (const unsigned char *)color_bits + (size_t)y0 * w * 4,
            (size_t)(y1 - y0) * w * 4 );
    __atomic_add_fetch( &win->seq, 1, __ATOMIC_ACQ_REL );

    fb_lock();
    if (win->dy1 <= win->dy0) { win->dy0 = y0; win->dy1 = y1; }
    else { win->dy0 = min( win->dy0, y0 ); win->dy1 = max( win->dy1, y1 ); }
    fb_unlock();
    if (!surface->painted) { surface->painted = TRUE; surface_publish( surface ); }
    else fb_wake();
    return TRUE;
}

static void android_surface_destroy( struct window_surface *window_surface )
{
    struct android_window_surface *s = get_android_surface( window_surface );
    slot_free( s->slot, s->gen );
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
    struct android_window_surface *s;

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
    s = get_android_surface( *window_surface );
    s->slot = slot_alloc( hwnd, surface_rect->right, surface_rect->bottom, &s->gen );
    s->origin_x = s->origin_y = 0;
    s->vis_w = s->vis_h = 0;   /* unknown until the first position change: not drawn before */
    s->hidden = s->painted = FALSE;
    if (previous) window_surface_release( previous );
    return TRUE;
}

/***********************************************************************
 *           ANDROID_HasWindowManager
 *
 * Windows always keep their title bar, text and buttons.
 */
BOOL ANDROID_HasWindowManager( const char *name )
{
    return FALSE;
}

/* Stacking order: ask Wine, which keeps the order of all top-level windows of all processes. */
static void update_z_order(void)
{
    HWND list[256];
    int count = 0, i, j;
    HWND hwnd = NtUserGetWindowRelative( NtUserGetDesktopWindow(), GW_CHILD );

    while (hwnd && count < 256)
    {
        list[count++] = hwnd;
        hwnd = NtUserGetWindowRelative( hwnd, GW_HWNDNEXT );
    }

    fb_lock();
    for (i = 0; i < YOURI_MAX_WINDOWS; i++)
    {
        if (fb->win[i].state == YOURI_WIN_FREE) continue;
        for (j = 0; j < count; j++)
            if (fb->win[i].hwnd == (UINT_PTR)list[j]) { fb->win[i].z = (int64_t)(count - j) * 2; break; }
    }
    fb_unlock();
    fb_wake();
}

static void hide_hwnd_slots( HWND hwnd )
{
    int i, changed = 0;

    fb_lock();
    for (i = 0; i < YOURI_MAX_WINDOWS; i++)
        if (fb->win[i].state == YOURI_WIN_VISIBLE && fb->win[i].hwnd == (UINT_PTR)hwnd)
        {
            fb->win[i].state = YOURI_WIN_HIDDEN;
            changed = 1;
        }
    fb_unlock();
    if (changed) fb_wake();
}

void ANDROID_WindowPosChanged( HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                               const struct window_rects *new_rects, struct window_surface *surface )
{
    TRACE( "hwnd %p %s surface %p\n", hwnd, debugstr_window_rects( new_rects ), surface );
    if (!fb) return;
    if (!surface || surface->funcs != &android_window_surface_funcs)
    {
        hide_hwnd_slots( hwnd );   /* hidden or without a surface of ours: nothing of it may stay on screen */
        return;
    }

    {
        struct android_window_surface *s = get_android_surface( surface );

        if (s->slot < 0) return;
        s->origin_x = new_rects->visible.left;
        s->origin_y = new_rects->visible.top;
        s->vis_w = new_rects->visible.right - new_rects->visible.left;
        s->vis_h = new_rects->visible.bottom - new_rects->visible.top;
        if (swp_flags & SWP_HIDEWINDOW) s->hidden = TRUE;
        if (swp_flags & SWP_SHOWWINDOW) s->hidden = FALSE;

        if (!(swp_flags & SWP_NOZORDER) || (swp_flags & (SWP_SHOWWINDOW | SWP_HIDEWINDOW))) update_z_order();
        surface_publish( s );
    }
}
