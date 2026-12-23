/* Shared screen between the host app (GPU compositor) and every Wine process (wineandroid.drv).
 * Every top-level window owns a slot: its position, size, stacking order and a pixel buffer inside the arena.
 * The Wine processes write BGRA pixels into their buffers; the compositor draws all windows in order.
 * Keep identical to dlls/wineandroid.drv/youri_fb.h (youri-winedroid) and cpp/youri_fb.h (wine-youri host). */
#ifndef YOURI_FB_H
#define YOURI_FB_H
#include <stdint.h>

#define YOURI_FB_MAGIC 0x32424659u        /* "YFB2" */
#define YOURI_MAX_WINDOWS 128
#define YOURI_ARENA_OFFSET 65536          /* pixel buffers start here */

enum { YOURI_WIN_FREE = 0, YOURI_WIN_HIDDEN = 1, YOURI_WIN_VISIBLE = 2 };

struct youri_window
{
    uint32_t state;                       /* YOURI_WIN_*, guarded by the header lock */
    uint32_t seq;                         /* odd while a writer is copying pixels, even otherwise */
    uint32_t gen;                         /* changes when the slot gets a new buffer */
    uint32_t w, h;                        /* buffer size in pixels, stride = w * 4, BGRA, top-down */
    int32_t  x, y;                        /* screen position */
    uint32_t vw, vh;                      /* visible size: the buffer is padded to multiples of 128, only vw x vh is the window */
    uint32_t off;                         /* buffer offset inside the arena, in bytes */
    int32_t  dy0, dy1;                    /* changed rows (empty when dy1 <= dy0), guarded by the lock */
    int64_t  z;                           /* stacking order, higher is in front */
    uint64_t hwnd;
};

struct youri_fb_header
{
    uint32_t magic;
    uint32_t width, height;               /* the Wine screen */
    uint32_t lock;                        /* spinlock for everything marked "guarded" */
    uint32_t arena_size;
    uint32_t changes;                     /* grows with every change the compositor must draw */
    int64_t  zcounter;
    struct youri_window win[YOURI_MAX_WINDOWS];
    uint32_t kbd;                         /* 1 while a text caret exists: the host shows the soft keyboard */
    uint32_t cursor;                      /* shape of the mouse pointer (YOURI_CURSOR_*), drawn by the host */
};

enum
{
    YOURI_CURSOR_ARROW, YOURI_CURSOR_NONE, YOURI_CURSOR_IBEAM, YOURI_CURSOR_WAIT, YOURI_CURSOR_CROSS,
    YOURI_CURSOR_SIZE_NWSE, YOURI_CURSOR_SIZE_NESW, YOURI_CURSOR_SIZE_WE, YOURI_CURSOR_SIZE_NS, YOURI_CURSOR_SIZE_ALL,
    YOURI_CURSOR_NO, YOURI_CURSOR_HAND, YOURI_CURSOR_APPSTARTING, YOURI_CURSOR_HELP, YOURI_CURSOR_UP
};
#endif
