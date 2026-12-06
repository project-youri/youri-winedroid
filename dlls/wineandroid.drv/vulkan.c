/*
 * Android graphics driver: Vulkan
 *
 * Vulkan is the native Android graphics API. winevulkan loads the system
 * libvulkan.so directly; this file only creates the VkSurfaceKHR on the
 * ANativeWindow of the host app (VK_KHR_android_surface) and translates the
 * window-system extensions. There are no buffers to copy and no layers.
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

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "androiddrv.h"
#include "wine/debug.h"

#include "wine/vulkan.h"
#include "wine/vulkan_driver.h"

WINE_DEFAULT_DEBUG_CHANNEL(vulkan);

static VkResult android_vulkan_surface_create( HWND hwnd, BOOL raw, const struct vulkan_instance *instance,
                                               VkSurfaceKHR *handle, struct client_surface **client )
{
    VkAndroidSurfaceCreateInfoKHR create_info = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    ANativeWindow *window;
    VkResult res;

    TRACE( "%p %p %p %p\n", hwnd, instance, handle, client );

    /* Android allows a single producer per ANativeWindow, so only the first
     * Vulkan window gets the screen; the others cannot present. */
    if (!(window = android_acquire_main_window())) return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;

    if (!(*client = android_client_surface_create( hwnd, window )))
    {
        android_release_main_window( window );
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    create_info.window = window;
    res = instance->p_vkCreateAndroidSurfaceKHR( instance->host.instance, &create_info, NULL, handle );
    if (res != VK_SUCCESS)
    {
        ERR( "Failed to create the Android Vulkan surface, res=%d\n", res );
        client_surface_release( *client );   /* releases the main window too */
        *client = NULL;
        return res;
    }

    TRACE( "Created surface=0x%s, client=%p\n", wine_dbgstr_longlong( *handle ), *client );
    return VK_SUCCESS;
}

/* There is no vkGetPhysicalDeviceAndroidPresentationSupport: every graphics
 * queue of an Android Vulkan driver can present to the app's window. */
static VkBool32 android_get_physical_device_presentation_support( struct vulkan_physical_device *physical_device,
                                                                  uint32_t index )
{
    TRACE( "%p %u\n", physical_device, index );
    return VK_TRUE;
}

static void android_map_instance_extensions( struct vulkan_instance_extensions *extensions )
{
    if (extensions->has_VK_KHR_win32_surface) extensions->has_VK_KHR_android_surface = 1;
    if (extensions->has_VK_KHR_android_surface) extensions->has_VK_KHR_win32_surface = 1;
}

/* Windows shares memory/semaphores/fences with handles, Android with fds. */
static void android_map_device_extensions( struct vulkan_device_extensions *extensions )
{
    if (extensions->has_VK_KHR_external_memory_win32) extensions->has_VK_KHR_external_memory_fd = 1;
    if (extensions->has_VK_KHR_external_memory_fd) extensions->has_VK_KHR_external_memory_win32 = 1;
    if (extensions->has_VK_KHR_external_semaphore_win32) extensions->has_VK_KHR_external_semaphore_fd = 1;
    if (extensions->has_VK_KHR_external_semaphore_fd) extensions->has_VK_KHR_external_semaphore_win32 = 1;
    if (extensions->has_VK_KHR_external_fence_win32) extensions->has_VK_KHR_external_fence_fd = 1;
    if (extensions->has_VK_KHR_external_fence_fd) extensions->has_VK_KHR_external_fence_win32 = 1;
}

static const struct vulkan_driver_funcs android_vulkan_driver_funcs =
{
    .p_vulkan_surface_create = android_vulkan_surface_create,
    .p_get_physical_device_presentation_support = android_get_physical_device_presentation_support,
    .p_map_instance_extensions = android_map_instance_extensions,
    .p_map_device_extensions = android_map_device_extensions,
};

UINT ANDROID_VulkanInit( UINT version, void *vulkan_handle, const struct vulkan_driver_funcs **driver_funcs )
{
    if (version != WINE_VULKAN_DRIVER_VERSION)
    {
        ERR( "version mismatch, win32u wants %u but driver has %u\n", version, WINE_VULKAN_DRIVER_VERSION );
        return STATUS_INVALID_PARAMETER;
    }

    *driver_funcs = &android_vulkan_driver_funcs;
    return STATUS_SUCCESS;
}
