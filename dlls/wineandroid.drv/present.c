/*
 * Android graphics driver: zero-copy presentation through the host app
 *
 * Only the first Wine process has the app's Surface, but games run in other processes. So a Vulkan
 * surface draws into an AImageReader of its own, and each finished AHardwareBuffer is handed to the
 * host app over a socket. The host puts it on screen as it is and gives it back with a release fence.
 * The pixels are never copied.
 *
 * The threads here are not Wine threads: no Wine calls in this file.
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

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImageReader.h>

#include "present.h"
#include "youri_present.h"

#define MAX_IMAGES   5
#define MAX_IN_FLIGHT 3   /* with the host; the game waits for one to come back before drawing more */

/* libmediandk is loaded only by processes that present */
static media_status_t (*p_newWithUsage)( int32_t, int32_t, int32_t, uint64_t, int32_t, AImageReader ** );
static media_status_t (*p_getWindow)( AImageReader *, ANativeWindow ** );
static media_status_t (*p_setImageListener)( AImageReader *, AImageReader_ImageListener * );
static media_status_t (*p_acquireNextAsync)( AImageReader *, AImage **, int * );
static media_status_t (*p_getHardwareBuffer)( const AImage *, AHardwareBuffer ** );
static void (*p_deleteAsync)( AImage *, int );
static void (*p_readerDelete)( AImageReader * );
static int media_ok;

struct youri_present
{
    pthread_mutex_t lock;     /* guards everything below, and keeps messages in one piece */
    pthread_t thread;         /* reads the host's acks */
    AImageReader *reader;
    ANativeWindow *window;
    AImageReader_ImageListener listener;
    int sock;
    int closing, broken;
    int pending;              /* frames queued in the reader and not acquired yet */
    uint32_t next_id;
    uint32_t returned;        /* frames the host has given back */
    struct { AImage *image; uint32_t id; } flight[MAX_IN_FLIGHT];
    struct youri_present_msg geo;
};

static void load_media(void)
{
    void *lib = dlopen( "libmediandk.so", RTLD_NOW );

    if (!lib) { fprintf( stderr, "youri-present: no libmediandk.so: %s\n", dlerror() ); return; }
    p_newWithUsage = dlsym( lib, "AImageReader_newWithUsage" );
    p_getWindow = dlsym( lib, "AImageReader_getWindow" );
    p_setImageListener = dlsym( lib, "AImageReader_setImageListener" );
    p_acquireNextAsync = dlsym( lib, "AImageReader_acquireNextImageAsync" );
    p_getHardwareBuffer = dlsym( lib, "AImage_getHardwareBuffer" );
    p_deleteAsync = dlsym( lib, "AImage_deleteAsync" );
    p_readerDelete = dlsym( lib, "AImageReader_delete" );
    media_ok = p_newWithUsage && p_getWindow && p_setImageListener && p_acquireNextAsync &&
               p_getHardwareBuffer && p_deleteAsync && p_readerDelete;
}

static int send_msg( int sock, const struct youri_present_msg *msg, int fence )
{
    struct iovec iov = { (void *)msg, sizeof(*msg) };
    union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int))]; } control;
    struct msghdr hdr = { 0 };

    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    if (fence >= 0)
    {
        struct cmsghdr *cmsg;

        memset( &control, 0, sizeof(control) );
        hdr.msg_control = control.buf;
        hdr.msg_controllen = sizeof(control.buf);
        cmsg = CMSG_FIRSTHDR( &hdr );
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN( sizeof(int) );
        memcpy( CMSG_DATA( cmsg ), &fence, sizeof(int) );
    }
    return sendmsg( sock, &hdr, MSG_NOSIGNAL ) == sizeof(*msg) ? 0 : -1;
}

/* Sends the queued frames while the host has room for them. Called with p->lock held. */
static void pump( struct youri_present *p )
{
    while (!p->closing && p->pending > 0)
    {
        AHardwareBuffer *ahb = NULL;
        AImage *image = NULL;
        int i, fence = -1;

        for (i = 0; i < MAX_IN_FLIGHT; i++) if (!p->flight[i].image) break;
        if (!p->broken && i == MAX_IN_FLIGHT) return;

        if (p_acquireNextAsync( p->reader, &image, &fence ) != AMEDIA_OK || !image)
        {
            p->pending = 0;
            return;
        }
        p->pending--;
        if (p->broken)   /* nobody shows it: give it straight back, or the game blocks for ever */
        {
            p_deleteAsync( image, fence );
            continue;
        }
        if (p_getHardwareBuffer( image, &ahb ) != AMEDIA_OK || !ahb)
        {
            p_deleteAsync( image, fence );
            continue;
        }
        p->geo.type = YOURI_PRESENT_FRAME;
        p->geo.id = ++p->next_id;
        if (send_msg( p->sock, &p->geo, fence ) || AHardwareBuffer_sendHandleToUnixSocket( ahb, p->sock ))
        {
            fprintf( stderr, "youri-present: the host went away: %s\n", strerror( errno ) );
            p->broken = 1;
            p_deleteAsync( image, fence );
            return;
        }
        if (p->next_id == 1)
        {
            AHardwareBuffer_Desc desc;

            AHardwareBuffer_describe( ahb, &desc );
            fprintf( stderr, "youri-present: first frame %ux%u sent to the host\n", desc.width, desc.height );
        }
        if (fence >= 0) close( fence );   /* the host has its own copy */
        p->flight[i].image = image;
        p->flight[i].id = p->geo.id;
    }
}

static void image_available( void *context, AImageReader *reader )
{
    struct youri_present *p = context;

    pthread_mutex_lock( &p->lock );
    p->pending++;
    pump( p );
    pthread_mutex_unlock( &p->lock );
}

/* One line every few seconds: a frozen picture is either the game no longer drawing ("sent" stands
 * still with nothing held) or the host no longer giving frames back (three held). */
static void report( struct youri_present *p, time_t *last )
{
    struct timespec now;
    int i, held = 0;

    clock_gettime( CLOCK_MONOTONIC, &now );
    if (now.tv_sec - *last < 5) return;
    *last = now.tv_sec;
    pthread_mutex_lock( &p->lock );
    for (i = 0; i < MAX_IN_FLIGHT; i++) if (p->flight[i].image) held++;
    fprintf( stderr, "youri-present: sent %u, returned %u, held by the host %d, queued %d\n",
             p->next_id, p->returned, held, p->pending );
    pthread_mutex_unlock( &p->lock );
}

static void *ack_thread( void *arg )
{
    struct youri_present *p = arg;
    time_t last = 0;

    for (;;)
    {
        struct pollfd ready = { p->sock, POLLIN, 0 };
        struct youri_present_ack ack;
        struct iovec iov = { &ack, sizeof(ack) };
        union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int))]; } control;
        struct msghdr hdr = { 0 };
        struct cmsghdr *cmsg;
        int i, fence = -1;
        ssize_t n;

        report( p, &last );
        if (poll( &ready, 1, 5000 ) == 0) continue;

        hdr.msg_iov = &iov;
        hdr.msg_iovlen = 1;
        hdr.msg_control = control.buf;
        hdr.msg_controllen = sizeof(control.buf);
        do n = recvmsg( p->sock, &hdr, MSG_CMSG_CLOEXEC ); while (n < 0 && errno == EINTR);
        if (n <= 0) break;
        for (cmsg = CMSG_FIRSTHDR( &hdr ); cmsg; cmsg = CMSG_NXTHDR( &hdr, cmsg ))
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS)
                memcpy( &fence, CMSG_DATA( cmsg ), sizeof(int) );
        if (n != sizeof(ack) || ack.magic != YOURI_PRESENT_MAGIC)
        {
            if (fence >= 0) close( fence );
            continue;
        }

        pthread_mutex_lock( &p->lock );
        for (i = 0; i < MAX_IN_FLIGHT; i++)
        {
            if (!p->flight[i].image || p->flight[i].id != ack.id) continue;
            p_deleteAsync( p->flight[i].image, fence );   /* takes the fence */
            p->flight[i].image = NULL;
            p->returned++;
            fence = -1;
            break;
        }
        pump( p );
        pthread_mutex_unlock( &p->lock );
        if (fence >= 0) close( fence );
    }

    /* without the host nobody gives buffers back: take them back so the game does not block for ever */
    pthread_mutex_lock( &p->lock );
    p->broken = 1;
    if (!p->closing)
    {
        int i;

        for (i = 0; i < MAX_IN_FLIGHT; i++)
        {
            if (p->flight[i].image) p_deleteAsync( p->flight[i].image, -1 );
            p->flight[i].image = NULL;
        }
        pump( p );
    }
    pthread_mutex_unlock( &p->lock );
    return NULL;
}

static int connect_host( const char *path )
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int sock;

    if (strlen( path ) >= sizeof(addr.sun_path)) return -1;
    strcpy( addr.sun_path, path );
    if ((sock = socket( AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0 )) < 0) return -1;
    if (connect( sock, (struct sockaddr *)&addr, sizeof(addr) ))
    {
        fprintf( stderr, "youri-present: cannot reach the host at %s: %s\n", path, strerror( errno ) );
        close( sock );
        return -1;
    }
    return sock;
}

struct youri_present *youri_present_create( int width, int height )
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    const char *path = getenv( "WINEANDROID_PRESENT" );
    uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | (1ULL << 11) /* composer overlay */;
    struct youri_present *p;
    media_status_t status;

    if (!path) return NULL;
    pthread_once( &once, load_media );
    if (!media_ok) return NULL;
    if (!(p = calloc( 1, sizeof(*p) ))) return NULL;
    pthread_mutex_init( &p->lock, NULL );
    p->geo.magic = YOURI_PRESENT_MAGIC;
    if ((p->sock = connect_host( path )) < 0) goto failed;

    status = p_newWithUsage( width, height, AIMAGE_FORMAT_PRIVATE, usage, MAX_IMAGES, &p->reader );
    if (status != AMEDIA_OK)
        status = p_newWithUsage( width, height, AIMAGE_FORMAT_PRIVATE,
                                 AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &p->reader );
    if (status != AMEDIA_OK || p_getWindow( p->reader, &p->window ) != AMEDIA_OK)
    {
        fprintf( stderr, "youri-present: no image reader (%d)\n", (int)status );
        goto failed;
    }
    p->listener.context = p;
    p->listener.onImageAvailable = image_available;
    if (p_setImageListener( p->reader, &p->listener ) != AMEDIA_OK) goto failed;
    if (pthread_create( &p->thread, NULL, ack_thread, p )) goto failed;
    return p;

failed:
    if (p->reader) p_readerDelete( p->reader );
    if (p->sock >= 0) close( p->sock );
    pthread_mutex_destroy( &p->lock );
    free( p );
    return NULL;
}

ANativeWindow *youri_present_window( struct youri_present *p )
{
    return p->window;
}

void youri_present_geometry( struct youri_present *p, int x, int y, int w, int h, int visible )
{
    pthread_mutex_lock( &p->lock );
    if (p->geo.x != x || p->geo.y != y || p->geo.w != w || p->geo.h != h || p->geo.visible != (uint32_t)visible)
    {
        p->geo.x = x;
        p->geo.y = y;
        p->geo.w = w;
        p->geo.h = h;
        p->geo.visible = visible;
        if (p->next_id && !p->broken)
        {
            p->geo.type = YOURI_PRESENT_GEOMETRY;
            send_msg( p->sock, &p->geo, -1 );
        }
    }
    pthread_mutex_unlock( &p->lock );
}

void youri_present_destroy( struct youri_present *p )
{
    pthread_mutex_lock( &p->lock );
    p->closing = 1;
    pthread_mutex_unlock( &p->lock );

    shutdown( p->sock, SHUT_RDWR );   /* the host takes the picture down, the ack thread ends */
    pthread_join( p->thread, NULL );
    p_setImageListener( p->reader, NULL );
    p_readerDelete( p->reader );      /* also lets go of the images in flight */
    close( p->sock );
    pthread_mutex_destroy( &p->lock );
    free( p );
}
