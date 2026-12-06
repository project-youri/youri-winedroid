/*
 * Android gamepad bus for winebus.
 *
 * The host app owns the real controllers (InputDevice / MotionEvent /
 * KeyEvent); it pushes their state here through the exported C functions
 * below.  No evdev, udev, hidraw or SDL.  Each controller shows up as an
 * Xbox 360 HID gamepad, which winexinput/XInput and DirectInput already
 * know, with the usual XUSB report layout.
 *
 * Host calls are non-blocking: they queue a command and kick an eventfd; the
 * winebus bus thread (blocked in android_bus_wait) applies it.
 *
 * Copyright 2026 ProtonDroid contributors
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
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/eventfd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ddk/wdm.h"
#include "ddk/hidtypes.h"
#include "ddk/hidsdi.h"
#include "hidusage.h"

#include "wine/debug.h"
#include "wine/hid.h"
#include "wine/unixlib.h"

#include "unix_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(hid);

#define MAX_PADS 8

/* Button bit = HID button index of the XUSB report (same as the old SDL mapping). */
enum
{
    PAD_A = 0, PAD_B = 1, PAD_X = 2, PAD_Y = 3, PAD_LB = 4, PAD_RB = 5, PAD_BACK = 6, PAD_START = 7,
    PAD_LSTICK = 8, PAD_RSTICK = 9, PAD_DPAD_UP = 10, PAD_DPAD_RIGHT = 11, PAD_DPAD_DOWN = 12,
    PAD_DPAD_LEFT = 13, PAD_GUIDE = 16,
};

struct pad_state
{
    uint32_t buttons;
    int16_t axes[6]; /* LX LY RX RY LT RT; Y down-positive like Android AXIS_Y; triggers 0..32767 */
};

enum cmd_type { CMD_CONNECT, CMD_DISCONNECT, CMD_STATE };

struct cmd
{
    struct list entry;
    enum cmd_type type;
    int id;
    struct pad_state state;
    char name[64];
};

struct android_pad
{
    struct unix_device unix_device;
    int id;
    BOOL started;
    struct pad_state last;
};

static pthread_mutex_t pad_cs = PTHREAD_MUTEX_INITIALIZER;
static struct list cmd_queue = LIST_INIT(cmd_queue);   /* host -> bus thread, under pad_cs */
static struct list event_queue = LIST_INIT(event_queue); /* bus thread -> winebus, bus thread only */
static struct android_pad *pads[MAX_PADS];
static int wake_fd = -1;
static BOOL quit;

static void (*rumble_cb)(int id, unsigned int low, unsigned int high, unsigned int ms);

static inline struct android_pad *impl_from_unix_device(struct unix_device *iface)
{
    return CONTAINING_RECORD(iface, struct android_pad, unix_device);
}

/* ---- host API ---------------------------------------------------------- */

static void post_cmd(enum cmd_type type, int id, const struct pad_state *state, const char *name)
{
    struct cmd *cmd;
    uint64_t one = 1;

    if (wake_fd < 0 || id < 0 || id >= MAX_PADS) return;
    if (!(cmd = calloc(1, sizeof(*cmd)))) return;
    cmd->type = type;
    cmd->id = id;
    if (state) cmd->state = *state;
    if (name) snprintf(cmd->name, sizeof(cmd->name), "%s", name);

    pthread_mutex_lock(&pad_cs);
    list_add_tail(&cmd_queue, &cmd->entry);
    pthread_mutex_unlock(&pad_cs);
    if (write(wake_fd, &one, sizeof(one)) < 0) { /* counter full: the bus thread is awake anyway */ }
}

__attribute__((visibility("default")))
void wine_android_gamepad_connect(int id, const char *name)
{
    post_cmd(CMD_CONNECT, id, NULL, name ? name : "Android Gamepad");
}

__attribute__((visibility("default")))
void wine_android_gamepad_disconnect(int id)
{
    post_cmd(CMD_DISCONNECT, id, NULL, NULL);
}

/* buttons: bitmask of PAD_* bits; axes: lx, ly, rx, ry (-32768..32767, Y down-positive), lt, rt (0..32767) */
__attribute__((visibility("default")))
void wine_android_gamepad_state(int id, unsigned int buttons, int lx, int ly, int rx, int ry, int lt, int rt)
{
    struct pad_state s = {.buttons = buttons, .axes = {lx, ly, rx, ry, lt, rt}};
    post_cmd(CMD_STATE, id, &s, NULL);
}

/* cb(id, low_freq 0..65535, high_freq 0..65535, duration_ms); may be called from a Wine thread. */
__attribute__((visibility("default")))
void wine_android_gamepad_set_rumble_callback(void (*cb)(int, unsigned int, unsigned int, unsigned int))
{
    rumble_cb = cb;
}

/* ---- HID device -------------------------------------------------------- */

static NTSTATUS build_report_descriptor(struct unix_device *iface)
{
    const USAGE_AND_PAGE device_usage = {.UsagePage = HID_USAGE_PAGE_GENERIC, .Usage = HID_USAGE_GENERIC_GAMEPAD};

    if (!hid_device_begin_report_descriptor(iface, &device_usage)) return STATUS_NO_MEMORY;
    if (!hid_device_add_gamepad(iface)) return STATUS_NO_MEMORY;
    if (!hid_device_add_haptics(iface)) return STATUS_NO_MEMORY;
    if (!hid_device_end_report_descriptor(iface)) return STATUS_NO_MEMORY;

    /* centered hat */
    hid_device_move_hatswitch(iface, 0, 0, 1);
    hid_device_move_hatswitch(iface, 0, 1, 0);
    return STATUS_SUCCESS;
}

static void pad_destroy(struct unix_device *iface)
{
}

static NTSTATUS pad_start(struct unix_device *iface)
{
    pthread_mutex_lock(&pad_cs);
    impl_from_unix_device(iface)->started = TRUE;
    pthread_mutex_unlock(&pad_cs);
    return STATUS_SUCCESS;
}

static void pad_stop(struct unix_device *iface)
{
    struct android_pad *pad = impl_from_unix_device(iface);

    pthread_mutex_lock(&pad_cs);
    pad->started = FALSE;
    if (pads[pad->id] == pad) pads[pad->id] = NULL;
    pthread_mutex_unlock(&pad_cs);
}

static NTSTATUS pad_haptics_start(struct unix_device *iface, UINT duration_ms,
                                  USHORT rumble_intensity, USHORT buzz_intensity,
                                  USHORT left_intensity, USHORT right_intensity)
{
    struct android_pad *pad = impl_from_unix_device(iface);

    if (!rumble_cb) return STATUS_NOT_SUPPORTED;
    rumble_cb(pad->id, rumble_intensity, buzz_intensity, duration_ms);
    return STATUS_SUCCESS;
}

static NTSTATUS pad_haptics_stop(struct unix_device *iface)
{
    struct android_pad *pad = impl_from_unix_device(iface);

    if (rumble_cb) rumble_cb(pad->id, 0, 0, 0);
    return STATUS_SUCCESS;
}

static NTSTATUS pad_not_supported_u(struct unix_device *iface, USAGE control) { return STATUS_NOT_SUPPORTED; }
static NTSTATUS pad_not_supported_g(struct unix_device *iface, BYTE percent) { return STATUS_NOT_SUPPORTED; }
static NTSTATUS pad_not_supported_c(struct unix_device *iface, BYTE index, USAGE control, BYTE iterations)
{
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS pad_not_supported_e(struct unix_device *iface, BYTE index, struct effect_params *params)
{
    return STATUS_NOT_SUPPORTED;
}

static const struct hid_device_vtbl pad_vtbl =
{
    pad_destroy,
    pad_start,
    pad_stop,
    pad_haptics_start,
    pad_haptics_stop,
    pad_not_supported_u,
    pad_not_supported_g,
    pad_not_supported_c,
    pad_not_supported_e,
};

/* ---- bus thread -------------------------------------------------------- */

static void apply_state(struct android_pad *pad, const struct pad_state *s)
{
    struct unix_device *iface = &pad->unix_device;
    struct hid_device_state *hs = &iface->hid_device_state;
    int i, x, y;

    if (!pad->started) return;
    if (!memcmp(s, &pad->last, sizeof(*s))) return;
    pad->last = *s;

    for (i = 0; i < 6; i++)
    {
        int v = s->axes[i];
        if (i == 1 || i == 3) v = -v - 1; /* match XUSB / GIP protocol (Y up-positive) */
        hid_device_set_abs_axis(iface, i, v);
    }
    for (i = 0; i < 17; i++)
        hid_device_set_button(iface, i, !!(s->buttons & (1u << i)));

    x = !!(s->buttons & (1u << PAD_DPAD_RIGHT)) - !!(s->buttons & (1u << PAD_DPAD_LEFT));
    y = !!(s->buttons & (1u << PAD_DPAD_DOWN)) - !!(s->buttons & (1u << PAD_DPAD_UP));
    hid_device_set_hatswitch_x(iface, 0, x);
    hid_device_set_hatswitch_y(iface, 0, y);

    bus_event_queue_input_report(&event_queue, iface, hs->report_buf, hs->report_len);
}

static void pad_connect(int id, const char *name)
{
    struct device_desc desc =
    {
        .vid = 0x045e, .pid = 0x028e, /* Xbox 360 controller: recognised by winexinput/XInput */
        .version = 0x0114,
        .input = -1,
        .uid = id,
        .is_gamepad = TRUE,
        .manufacturer = {'A','n','d','r','o','i','d',0},
        .serialnumber = {'0','0','0','0',0},
    };
    struct android_pad *pad;

    if (pads[id]) return;
    ntdll_umbstowcs(name, strlen(name) + 1, desc.product, ARRAY_SIZE(desc.product));
    if (!(pad = hid_device_create(&pad_vtbl, sizeof(*pad)))) return;
    pad->id = id;
    if (build_report_descriptor(&pad->unix_device))
    {
        pad->unix_device.vtbl->destroy(&pad->unix_device);
        return;
    }
    pthread_mutex_lock(&pad_cs);
    pads[id] = pad;
    pthread_mutex_unlock(&pad_cs);
    bus_event_queue_device_created(&event_queue, &pad->unix_device, &desc);
}

static void process_cmds(void)
{
    struct list local = LIST_INIT(local);
    struct cmd *cmd, *next;

    pthread_mutex_lock(&pad_cs);
    list_move_tail(&local, &cmd_queue);
    pthread_mutex_unlock(&pad_cs);

    LIST_FOR_EACH_ENTRY_SAFE(cmd, next, &local, struct cmd, entry)
    {
        struct android_pad *pad = pads[cmd->id];

        switch (cmd->type)
        {
        case CMD_CONNECT: pad_connect(cmd->id, cmd->name); break;
        case CMD_DISCONNECT:
            if (pad) bus_event_queue_device_removed(&event_queue, &pad->unix_device);
            break;
        case CMD_STATE:
            if (pad) apply_state(pad, &cmd->state);
            break;
        }
        list_remove(&cmd->entry);
        free(cmd);
    }
}

NTSTATUS android_bus_init(void *args)
{
    quit = FALSE;
    if (wake_fd < 0 && (wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0)
    {
        ERR("eventfd failed: %d\n", errno);
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS android_bus_wait(void *args)
{
    struct bus_event *result = args;
    struct pollfd pfd = {.fd = wake_fd, .events = POLLIN};
    uint64_t v;

    bus_event_cleanup(result);

    for (;;)
    {
        if (bus_event_queue_pop(&event_queue, result)) return STATUS_PENDING;
        if (quit) break;
        process_cmds();
        if (!list_empty(&event_queue)) continue;
        if (quit) break;
        if (poll(&pfd, 1, -1) > 0 && read(wake_fd, &v, sizeof(v)) < 0) { /* spurious */ }
    }

    bus_event_queue_destroy(&event_queue);
    return STATUS_SUCCESS;
}

NTSTATUS android_bus_stop(void *args)
{
    uint64_t one = 1;

    quit = TRUE;
    if (wake_fd >= 0 && write(wake_fd, &one, sizeof(one)) < 0) { /* already signalled */ }
    return STATUS_SUCCESS;
}
