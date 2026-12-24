/*
 * Android graphics driver: Unix side declarations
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

#ifndef __WINE_ANDROIDDRV_H
#define __WINE_ANDROIDDRV_H

#include <pthread.h>

#include "windef.h"
#include "winbase.h"
#include "ntgdi.h"
#include "wine/gdi_driver.h"
#include "wine/opengl_driver.h"
#include "wine/vulkan_driver.h"

#include "unixlib.h"

/* Size of the Android surface the process draws on. Set from the host app. */
struct android_display_mode
{
    int width;
    int height;
    int refresh_hz;
};

extern struct android_display_mode android_display;

#include <android/native_window.h>
/* Touch actions for wine_android_input_touch(), set by the host from MotionEvent. */
enum { ANDROID_TOUCH_DOWN, ANDROID_TOUCH_UP, ANDROID_TOUCH_MOVE, ANDROID_TOUCH_CANCEL };
extern NTSTATUS androiddrv_unix_input_loop( void *arg );

extern void android_count_frame(void);
extern void android_set_kbd( int want );
extern ANativeWindow *android_acquire_main_window(void);
extern void android_release_main_window( ANativeWindow *window );
extern struct client_surface *android_client_surface_create( HWND hwnd, ANativeWindow **window );
extern UINT ANDROID_VulkanInit( UINT version, void *vulkan_handle,
                                const struct vulkan_driver_funcs **driver_funcs );
extern UINT ANDROID_OpenGLInit( UINT version, const struct opengl_funcs *funcs,
                                const struct opengl_driver_funcs **driver_funcs );

extern BOOL ANDROID_CreateWindowSurface( HWND hwnd, BOOL layered, const RECT *surface_rect, struct window_surface **window_surface );
extern void ANDROID_SetCursor( HWND hwnd, HCURSOR cursor );
extern BOOL ANDROID_HasWindowManager( const char *name );
extern void ANDROID_WindowPosChanged( HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                                      const struct window_rects *new_rects, struct window_surface *surface );
extern UINT ANDROID_UpdateDisplayDevices( const struct gdi_device_manager *device_manager, void *param );

#endif /* __WINE_ANDROIDDRV_H */
