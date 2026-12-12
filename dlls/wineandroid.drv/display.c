/*
 * Android graphics driver: display devices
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

#include <stdio.h>
#include <stdlib.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "androiddrv.h"

#include "ntuser.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(androiddrv);

/* Placeholder until the host app reports the real Surface size. */
struct android_display_mode android_display = { 1920, 1080, 60 };

/***********************************************************************
 *           ANDROID_UpdateDisplayDevices
 *
 * Android exposes one display: the Surface given to us by the host app.
 */
UINT ANDROID_UpdateDisplayDevices( const struct gdi_device_manager *device_manager, void *param )
{
    DWORD state_flags = DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE;
    struct pci_id pci_id = {0};
    struct gdi_monitor monitor = {0};
    DEVMODEW mode = {.dmSize = sizeof(mode)};

    /* only the process that got the Surface knows its size; explorer and the others learn it from the host's env */
    if (sscanf( getenv( "WINEANDROID_DISPLAY" ) ? getenv( "WINEANDROID_DISPLAY" ) : "", "%dx%d@%d",
                &android_display.width, &android_display.height, &android_display.refresh_hz ) < 2)
        WARN( "WINEANDROID_DISPLAY not set, using %dx%d\n", android_display.width, android_display.height );

    TRACE( "%dx%d@%d\n", android_display.width, android_display.height, android_display.refresh_hz );

    device_manager->add_gpu( NULL, &pci_id, NULL, param );
    device_manager->add_source( "Android", state_flags, NtUserGetSystemDpiForProcess( NULL ), param );

    monitor.rc_monitor.left = 0;
    monitor.rc_monitor.top = 0;
    monitor.rc_monitor.right = android_display.width;
    monitor.rc_monitor.bottom = android_display.height;
    monitor.rc_work = monitor.rc_monitor;
    device_manager->add_monitor( &monitor, param );

    mode.dmFields = DM_DISPLAYORIENTATION | DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT |
                    DM_DISPLAYFLAGS | DM_DISPLAYFREQUENCY | DM_POSITION;
    mode.dmDisplayOrientation = DMDO_DEFAULT;
    mode.dmDisplayFlags = 0;
    mode.dmBitsPerPel = 32;
    mode.dmPelsWidth = android_display.width;
    mode.dmPelsHeight = android_display.height;
    mode.dmDisplayFrequency = android_display.refresh_hz;
    mode.dmPosition.x = 0;
    mode.dmPosition.y = 0;
    device_manager->add_modes( &mode, 1, &mode, param );

    return STATUS_SUCCESS;
}
