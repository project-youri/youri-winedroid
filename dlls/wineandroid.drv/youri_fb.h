/* Shared framebuffer between the host app (compositor) and every Wine process (wineandroid.drv).
 * Keep identical to cpp/youri_fb.h in the wine-youri host app. */
#ifndef YOURI_FB_H
#define YOURI_FB_H
#include <stdint.h>

#define YOURI_FB_MAGIC 0x31424659u   /* "YFB1" */
#define YOURI_FB_HEADER 4096         /* pixels start here: RGBA, top-down, stride = width * 4 */

struct youri_fb_header
{
    uint32_t magic;
    uint32_t width, height;
    uint32_t lock;                   /* spinlock for the dirty rectangle */
    int32_t  dx0, dy0, dx1, dy1;     /* dirty rectangle (empty when dx1 <= dx0), guarded by lock */
};
#endif
