/*
 * Android graphics driver: input
 *
 * The host app (Java/Kotlin, same process) pushes touch, mouse, keyboard and
 * scroll events with the wine_android_input_*() functions. They land in a small
 * queue and wake a Wine thread through an eventfd; that thread turns them into
 * Windows input with NtUserSendHardwareInput. No sockets, no X11/evdev layer.
 *
 * Touch is emulated as a mouse: the first finger moves and left-clicks, a
 * second finger taps the right button.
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

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <android/keycodes.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "androiddrv.h"
#include "ntuser.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(androiddrv);

enum android_event_type
{
    EVENT_TOUCH,
    EVENT_BUTTON,
    EVENT_KEY,
    EVENT_SCROLL,
    EVENT_TEXT,
};

struct android_input_event
{
    enum android_event_type type;
    int a;          /* touch: action, button: button, key: keycode, text: code point */
    int b;          /* touch: pointer id, button/key: down */
    float x, y;     /* touch/button: position, scroll: dx,dy */
};

#define QUEUE_SIZE 512

static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct android_input_event queue[QUEUE_SIZE];
static unsigned int queue_head, queue_count;
static int wake_fd = -1;
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;

static void create_wake_fd(void)
{
    wake_fd = eventfd( 0, EFD_CLOEXEC );
    if (wake_fd < 0) ERR( "eventfd failed: %d\n", errno );
}

static void push_event( const struct android_input_event *event )
{
    uint64_t one = 1;

    pthread_once( &wake_once, create_wake_fd );

    pthread_mutex_lock( &queue_mutex );
    /* Merge consecutive moves of the same finger: the game only needs the latest
     * position, and this keeps the queue and the CPU quiet during fast swipes. */
    if (event->type == EVENT_TOUCH && event->a == ANDROID_TOUCH_MOVE && queue_count)
    {
        struct android_input_event *last = &queue[(queue_head + queue_count - 1) % QUEUE_SIZE];
        if (last->type == EVENT_TOUCH && last->a == ANDROID_TOUCH_MOVE && last->b == event->b)
        {
            last->x = event->x;
            last->y = event->y;
            goto done;
        }
    }
    if (queue_count == QUEUE_SIZE)
    {
        /* Full: drop the oldest event rather than blocking the UI thread. */
        queue_head = (queue_head + 1) % QUEUE_SIZE;
        queue_count--;
    }
    queue[(queue_head + queue_count++) % QUEUE_SIZE] = *event;
done:
    pthread_mutex_unlock( &queue_mutex );
    if (wake_fd >= 0) write( wake_fd, &one, sizeof(one) );
}

static BOOL pop_event( struct android_input_event *event )
{
    BOOL ret = FALSE;

    pthread_mutex_lock( &queue_mutex );
    if (queue_count)
    {
        *event = queue[queue_head];
        queue_head = (queue_head + 1) % QUEUE_SIZE;
        queue_count--;
        ret = TRUE;
    }
    pthread_mutex_unlock( &queue_mutex );
    return ret;
}

/***********************************************************************
 *           Entry points for the host app
 */
__attribute__((visibility("default")))
void wine_android_input_touch( int action, int pointer_id, float x, float y )
{
    struct android_input_event event = { EVENT_TOUCH, action, pointer_id, x, y };
    push_event( &event );
}

__attribute__((visibility("default")))
void wine_android_input_button( int button, int down, float x, float y )
{
    struct android_input_event event = { EVENT_BUTTON, button, down, x, y };
    push_event( &event );
}

__attribute__((visibility("default")))
void wine_android_input_key( int android_keycode, int down )
{
    struct android_input_event event = { EVENT_KEY, android_keycode, down, 0, 0 };
    push_event( &event );
}

/* A typed character (soft keyboard, any language): sent as Unicode input, not as a key. */
__attribute__((visibility("default")))
void wine_android_input_text( int codepoint )
{
    struct android_input_event event = { EVENT_TEXT, codepoint, 0, 0, 0 };
    push_event( &event );
}

__attribute__((visibility("default")))
void wine_android_input_scroll( float dx, float dy )
{
    struct android_input_event event = { EVENT_SCROLL, 0, 0, dx, dy };
    push_event( &event );
}

/***********************************************************************
 *           Translation to Windows input
 */
static void send_mouse( DWORD flags, int x, int y, DWORD data )
{
    INPUT input = {.type = INPUT_MOUSE};

    input.mi.dx = x;
    input.mi.dy = y;
    input.mi.dwFlags = flags;
    input.mi.mouseData = data;
    NtUserSendHardwareInput( 0, 0, &input, 0 );
}

static void move_mouse( float fx, float fy )
{
    int x = fx, y = fy;

    if (x < 0) x = 0; else if (x >= android_display.width) x = android_display.width - 1;
    if (y < 0) y = 0; else if (y >= android_display.height) y = android_display.height - 1;
    send_mouse( MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, x, y, 0 );
}

static void send_button( int button, BOOL down )
{
    static const DWORD down_flags[] = { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN };
    DWORD flags;

    if (button < 0 || button > 2) return;
    flags = down_flags[button];
    if (!down) flags <<= 1;  /* the UP flag is the DOWN flag shifted by one */
    send_mouse( flags, 0, 0, 0 );
}

static int primary_pointer = -1;
static int secondary_pointer = -1;

/* A text caret exists while a text field has the focus: tell the host to show or hide the soft keyboard. */
static void update_kbd_state( void )
{
    GUITHREADINFO info = { sizeof(info) };

    if (NtUserGetGUIThreadInfo( 0, &info )) android_set_kbd( info.hwndCaret != 0 );
}

static void handle_touch( const struct android_input_event *e )
{
    switch (e->a)
    {
    case ANDROID_TOUCH_DOWN:
        if (primary_pointer < 0)
        {
            primary_pointer = e->b;
            move_mouse( e->x, e->y );
            send_button( 0, TRUE );
        }
        else if (secondary_pointer < 0 && e->b != primary_pointer)
        {
            secondary_pointer = e->b;
            send_button( 1, TRUE );
        }
        break;
    case ANDROID_TOUCH_MOVE:
        if (e->b == primary_pointer) move_mouse( e->x, e->y );
        break;
    case ANDROID_TOUCH_UP:
    case ANDROID_TOUCH_CANCEL:
        if (e->b == primary_pointer)
        {
            if (e->a == ANDROID_TOUCH_UP) move_mouse( e->x, e->y );
            send_button( 0, FALSE );
            if (secondary_pointer >= 0) send_button( 1, FALSE );
            primary_pointer = secondary_pointer = -1;
            update_kbd_state();
        }
        else if (e->b == secondary_pointer)
        {
            send_button( 1, FALSE );
            secondary_pointer = -1;
        }
        break;
    }
}

/* Android keycode -> PS/2 set 1 scancode, bit 8 set for the extended (E0) keys.
 * win32u turns the scancode into a virtual key with the active layout. */
#define EXT 0x100

static unsigned int keycode_to_scancode( int code )
{
    static const unsigned short letters[26] =
    {   /* A..Z */
        0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
        0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c,
    };
    static const unsigned short digits[10] =
        { 0x0b, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a };
    static const unsigned short numpad[10] =
        { 0x52, 0x4f, 0x50, 0x51, 0x4b, 0x4c, 0x4d, 0x47, 0x48, 0x49 };

    if (code >= AKEYCODE_A && code <= AKEYCODE_Z) return letters[code - AKEYCODE_A];
    if (code >= AKEYCODE_0 && code <= AKEYCODE_9) return digits[code - AKEYCODE_0];
    if (code >= AKEYCODE_NUMPAD_0 && code <= AKEYCODE_NUMPAD_9) return numpad[code - AKEYCODE_NUMPAD_0];
    if (code >= AKEYCODE_F1 && code <= AKEYCODE_F10) return 0x3b + (code - AKEYCODE_F1);

    switch (code)
    {
    case AKEYCODE_F11: return 0x57;
    case AKEYCODE_F12: return 0x58;
    case AKEYCODE_ENTER: return 0x1c;
    case AKEYCODE_ESCAPE: return 0x01;
    case AKEYCODE_BACK: return 0x01;          /* Back acts as Escape */
    case AKEYCODE_DEL: return 0x0e;           /* Backspace */
    case AKEYCODE_TAB: return 0x0f;
    case AKEYCODE_SPACE: return 0x39;
    case AKEYCODE_MINUS: return 0x0c;
    case AKEYCODE_EQUALS: return 0x0d;
    case AKEYCODE_LEFT_BRACKET: return 0x1a;
    case AKEYCODE_RIGHT_BRACKET: return 0x1b;
    case AKEYCODE_BACKSLASH: return 0x2b;
    case AKEYCODE_SEMICOLON: return 0x27;
    case AKEYCODE_APOSTROPHE: return 0x28;
    case AKEYCODE_GRAVE: return 0x29;
    case AKEYCODE_COMMA: return 0x33;
    case AKEYCODE_PERIOD: return 0x34;
    case AKEYCODE_SLASH: return 0x35;
    case AKEYCODE_CAPS_LOCK: return 0x3a;
    case AKEYCODE_NUM_LOCK: return 0x45;
    case AKEYCODE_SCROLL_LOCK: return 0x46;
    case AKEYCODE_SHIFT_LEFT: return 0x2a;
    case AKEYCODE_SHIFT_RIGHT: return 0x36;
    case AKEYCODE_CTRL_LEFT: return 0x1d;
    case AKEYCODE_CTRL_RIGHT: return EXT | 0x1d;
    case AKEYCODE_ALT_LEFT: return 0x38;
    case AKEYCODE_ALT_RIGHT: return EXT | 0x38;
    case AKEYCODE_META_LEFT: return EXT | 0x5b;
    case AKEYCODE_META_RIGHT: return EXT | 0x5c;
    case AKEYCODE_MENU: return EXT | 0x5d;
    case AKEYCODE_DPAD_UP: return EXT | 0x48;
    case AKEYCODE_DPAD_DOWN: return EXT | 0x50;
    case AKEYCODE_DPAD_LEFT: return EXT | 0x4b;
    case AKEYCODE_DPAD_RIGHT: return EXT | 0x4d;
    case AKEYCODE_MOVE_HOME: return EXT | 0x47;
    case AKEYCODE_MOVE_END: return EXT | 0x4f;
    case AKEYCODE_PAGE_UP: return EXT | 0x49;
    case AKEYCODE_PAGE_DOWN: return EXT | 0x51;
    case AKEYCODE_INSERT: return EXT | 0x52;
    case AKEYCODE_FORWARD_DEL: return EXT | 0x53;
    case AKEYCODE_NUMPAD_DIVIDE: return EXT | 0x35;
    case AKEYCODE_NUMPAD_MULTIPLY: return 0x37;
    case AKEYCODE_NUMPAD_SUBTRACT: return 0x4a;
    case AKEYCODE_NUMPAD_ADD: return 0x4e;
    case AKEYCODE_NUMPAD_DOT: return 0x53;
    case AKEYCODE_NUMPAD_ENTER: return EXT | 0x1c;
    default: return 0;
    }
}

static void handle_key( int keycode, BOOL down )
{
    unsigned int scan = keycode_to_scancode( keycode );
    INPUT input = {.type = INPUT_KEYBOARD};

    if (!scan)
    {
        TRACE( "unmapped Android keycode %d\n", keycode );
        return;
    }

    {
        static int logged;
        if (logged < 30)
        {
            logged++;
            ERR( "key %d (scan %#x) %s, focus %p\n", keycode, scan, down ? "down" : "up", NtUserGetForegroundWindow() );
        }
    }
    input.ki.wScan = scan & 0xff;
    input.ki.dwFlags = KEYEVENTF_SCANCODE;
    if (scan & EXT) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (!down) input.ki.dwFlags |= KEYEVENTF_KEYUP;
    NtUserSendHardwareInput( 0, 0, &input, 0 );
}

static void send_unicode_unit( WORD unit )
{
    INPUT input = {.type = INPUT_KEYBOARD};

    input.ki.wScan = unit;
    input.ki.dwFlags = KEYEVENTF_UNICODE;
    NtUserSendHardwareInput( 0, 0, &input, 0 );
    input.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    NtUserSendHardwareInput( 0, 0, &input, 0 );
}

static void handle_text( int cp )
{
    if (cp == -1) { update_kbd_state(); return; }   /* only look at the caret */
    if (cp == '\n') { handle_key( AKEYCODE_ENTER, TRUE ); handle_key( AKEYCODE_ENTER, FALSE ); return; }
    if (cp < 0 || cp > 0x10ffff) return;
    if (cp >= 0x10000)   /* UTF-16 surrogate pair */
    {
        cp -= 0x10000;
        send_unicode_unit( 0xd800 + (cp >> 10) );
        send_unicode_unit( 0xdc00 + (cp & 0x3ff) );
    }
    else send_unicode_unit( cp );
}

/* The desktop this thread sends input to, and the windows that are on it: printed once. */
static void log_desktop_windows(void)
{
    static int done;
    WCHAR desktop[64] = {0};
    DWORD needed;
    HWND hwnd, root = NtUserGetDesktopWindow();
    int i;

    if (done) return;
    done = 1;
    NtUserGetObjectInformation( NtUserGetThreadDesktop( GetCurrentThreadId() ), UOI_NAME,
                                desktop, sizeof(desktop) - sizeof(WCHAR), &needed );
    ERR( "input goes to desktop %s, desktop window %p, unix process %d\n",
         debugstr_w( desktop ), root, getpid() );

    hwnd = NtUserGetWindowRelative( root, GW_CHILD );
    for (i = 0; hwnd && i < 40; i++, hwnd = NtUserGetWindowRelative( hwnd, GW_HWNDNEXT ))
    {
        WCHAR buffer[64] = {0};
        UNICODE_STRING name = { 0, sizeof(buffer), buffer };
        RECT rect = {0};

        NtUserGetClassName( hwnd, FALSE, &name );
        NtUserGetWindowRect( hwnd, &rect, 0 );
        ERR( "  window %p %s %d,%d-%d,%d style %08x\n", hwnd, debugstr_w( buffer ),
             (int)rect.left, (int)rect.top, (int)rect.right, (int)rect.bottom,
             (int)NtUserGetWindowLongW( hwnd, GWL_STYLE ) );
    }
}

/* Which window a press lands on, for the log: a taskbar that does not answer is either not there or covered. */
static void log_click_target( int x, int y )
{
    static int logged;
    WCHAR buffer[64] = {0};
    UNICODE_STRING name = { 0, sizeof(buffer), buffer };
    HWND hwnd;

    if (logged >= 100) return;
    logged++;
    log_desktop_windows();
    hwnd = NtUserWindowFromPoint( x, y );
    NtUserGetClassName( hwnd, FALSE, &name );
    ERR( "press at %d,%d on window %p %s, foreground %p, screen %ux%u\n", x, y, hwnd,
         debugstr_w( buffer ), NtUserGetForegroundWindow(),
         (int)android_display.width, (int)android_display.height );
}

static void handle_event( const struct android_input_event *e )
{
    switch (e->type)
    {
    case EVENT_TOUCH:
        handle_touch( e );
        break;
    case EVENT_BUTTON:
        if (e->a >= 0)
        {
            static int logged;
            if (logged < 20)
            {
                logged++;
                ERR( "button %d %s at %d,%d\n", e->a, e->b ? "down" : "up", (int)e->x, (int)e->y );
            }
        }
        move_mouse( e->x, e->y );
        if (e->a >= 0 && e->b) log_click_target( e->x, e->y );
        send_button( e->a, e->b );
        break;
    case EVENT_KEY:
        handle_key( e->a, e->b );
        break;
    case EVENT_TEXT:
        handle_text( e->a );
        break;
    case EVENT_SCROLL:
        if (e->y) send_mouse( MOUSEEVENTF_WHEEL, 0, 0, (int)(e->y * WHEEL_DELTA) );
        if (e->x) send_mouse( MOUSEEVENTF_HWHEEL, 0, 0, (int)(e->x * WHEEL_DELTA) );
        break;
    }
}

/* Programs run in their own Unix processes, so the queue above only serves the host's own process.
 * A host that sees this symbol sends events over a socket instead (WINEANDROID_INPUT=fd, one
 * struct android_input_event per packet), which every Wine process inherits. */
__attribute__((visibility("default")))
const int wine_android_input_channel = 1;

/* Only one process reads at a time, to keep presses and releases in order. The lock goes away
 * with its owner, and the next waiting process takes over. */
static BOOL lock_input_channel(void)
{
    const char *tmp = getenv( "TMPDIR" );
    struct flock lock = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    char path[512];
    int fd;

    snprintf( path, sizeof(path), "%s/winehost-input.lock", tmp ? tmp : "/tmp" );
    if ((fd = open( path, O_RDWR | O_CREAT | O_CLOEXEC, 0600 )) < 0) return FALSE;
    while (fcntl( fd, F_SETLKW, &lock ) < 0)
    {
        if (errno == EINTR) continue;
        close( fd );
        return FALSE;
    }
    return TRUE;   /* fd stays open: closing it would drop the lock */
}

/* The input thread is created before explorer switches to its virtual desktop, so it stays on the
 * old one, where no window can be hit. The host names the desktop: move there once it exists. */
static void attach_desktop(void)
{
    static BOOL attached;
    const char *env = getenv( "WINEANDROID_DESKTOP" );
    OBJECT_ATTRIBUTES attr = {0};
    UNICODE_STRING name;
    WCHAR buffer[64];
    HDESK desktop;
    int i;

    if (attached || !env || !env[0]) return;
    for (i = 0; env[i] && i < 63; i++) buffer[i] = (unsigned char)env[i];
    buffer[i] = 0;
    name.Buffer = buffer;
    name.Length = i * sizeof(WCHAR);
    name.MaximumLength = name.Length + sizeof(WCHAR);
    InitializeObjectAttributes( &attr, &name, OBJ_CASE_INSENSITIVE, NtUserGetProcessWindowStation(), NULL );

    if (!(desktop = NtUserOpenDesktop( &attr, 0, DESKTOP_ALL_ACCESS ))) return;
    if (!NtUserSetThreadDesktop( desktop )) return;
    attached = TRUE;
    ERR( "input thread moved to desktop %s\n", debugstr_w( buffer ) );
}

static NTSTATUS channel_loop( int fd )
{
    struct android_input_event event;
    ssize_t n;

    if (!lock_input_channel()) ERR( "cannot lock the input channel: %d\n", errno );
    ERR( "reading the host's input in unix process %d\n", getpid() );
    for (;;)
    {
        n = recv( fd, &event, sizeof(event), 0 );
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
        {
            ERR( "input channel closed: %d\n", errno );
            return STATUS_UNSUCCESSFUL;
        }
        do
        {
            if (n == sizeof(event)) push_event( &event );   /* merges consecutive moves */
        } while ((n = recv( fd, &event, sizeof(event), MSG_DONTWAIT )) > 0);
        attach_desktop();
        while (pop_event( &event )) handle_event( &event );
    }
}

/***********************************************************************
 *           androiddrv_unix_input_loop
 *
 * Runs on a Wine thread created by the PE side and never returns.
 */
NTSTATUS androiddrv_unix_input_loop( void *arg )
{
    struct android_input_event event;
    const char *channel = getenv( "WINEANDROID_INPUT" );
    uint64_t count;

    if (channel) return channel_loop( atoi( channel ) );

    pthread_once( &wake_once, create_wake_fd );
    if (wake_fd < 0) return STATUS_UNSUCCESSFUL;

    for (;;)
    {
        while (pop_event( &event )) handle_event( &event );
        /* blocks until the host pushes something */
        if (read( wake_fd, &count, sizeof(count) ) < 0 && errno != EINTR)
        {
            ERR( "input wait failed: %d\n", errno );
            return STATUS_UNSUCCESSFUL;
        }
    }
}
