/*
 * Android graphics driver: Unix side entry point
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

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "androiddrv.h"

/* Functions left NULL fall back to win32u defaults. Each stage of the driver
 * (window surfaces, Vulkan, OpenGL, input) adds its entries here. */
static const struct user_driver_funcs androiddrv_funcs =
{
    .pSetCursor = ANDROID_SetCursor,
    .pUpdateDisplayDevices = ANDROID_UpdateDisplayDevices,
    .pCreateWindowSurface = ANDROID_CreateWindowSurface,
    .pWindowPosChanged = ANDROID_WindowPosChanged,
    .pHasWindowManager = ANDROID_HasWindowManager,
    .pOpenGLInit = ANDROID_OpenGLInit,
    .pVulkanInit = ANDROID_VulkanInit,
};

static NTSTATUS androiddrv_unix_init( void *arg )
{
    __wine_set_user_driver( &androiddrv_funcs, WINE_GDI_DRIVER_VERSION );
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    androiddrv_unix_init,
    androiddrv_unix_input_loop,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == androiddrv_unix_func_count );

#ifdef _WIN64

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    androiddrv_unix_init,
    androiddrv_unix_input_loop,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == androiddrv_unix_func_count );

#endif /* _WIN64 */
