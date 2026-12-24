/*
 * Zero-copy presentation of Vulkan windows: the protocol between wineandroid.drv and the host app.
 * The host listens on the unix SOCK_SEQPACKET socket named by WINEANDROID_PRESENT; every Vulkan
 * surface connects once. The same file is in the host app.
 */
#ifndef YOURI_PRESENT_H
#define YOURI_PRESENT_H

#include <stdint.h>

#define YOURI_PRESENT_MAGIC 0x52505259u

enum { YOURI_PRESENT_FRAME = 1,      /* followed by one AHardwareBuffer_sendHandleToUnixSocket message */
       YOURI_PRESENT_GEOMETRY = 2 }; /* the window moved, was hidden, ... */

struct youri_present_msg
{
    uint32_t magic, type;
    uint32_t id;          /* frame number, the host names it when it gives the buffer back */
    int32_t x, y, w, h;   /* the window's client area, in Wine screen pixels */
    uint32_t visible;
};                        /* a FRAME carries its acquire fence in SCM_RIGHTS, when it has one */

struct youri_present_ack
{
    uint32_t magic, id;
};                        /* carries the release fence in SCM_RIGHTS, when there is one */

#endif
