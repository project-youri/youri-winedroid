/*
 * Android graphics driver: PE side entry point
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

#include "androiddrv_dll.h"

static DWORD WINAPI input_thread( void *arg )
{
    ANDROIDDRV_UNIX_CALL( input_loop, NULL );   /* only returns on error */
    return 0;
}

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, void *reserved )
{
    if (reason != DLL_PROCESS_ATTACH) return TRUE;

    DisableThreadLibraryCalls( instance );
    if (__wine_init_unix_call()) return FALSE;

    if (ANDROIDDRV_UNIX_CALL( init, NULL )) return FALSE;
    CloseHandle( CreateThread( NULL, 0, input_thread, NULL, 0, NULL ) );
    return TRUE;
}
