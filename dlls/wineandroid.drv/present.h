/*
 * Android graphics driver: zero-copy presentation through the host app
 */
#ifndef __WINE_ANDROIDDRV_PRESENT_H
#define __WINE_ANDROIDDRV_PRESENT_H

#include <android/native_window.h>

struct youri_present;

/* NULL when the host does not offer it (or something failed) */
extern struct youri_present *youri_present_create( int width, int height );
extern ANativeWindow *youri_present_window( struct youri_present *p );
extern void youri_present_geometry( struct youri_present *p, int x, int y, int w, int h, int visible );
extern void youri_present_destroy( struct youri_present *p );

#endif
