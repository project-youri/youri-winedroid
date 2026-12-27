/*
 * Explorer desktop support
 *
 * Copyright 2006 Alexandre Julliard
 * Copyright 2013 Hans Leidekker for CodeWeavers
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

#include <stdio.h>
#include <stdlib.h>

#define COBJMACROS
#define OEMRESOURCE
#include <windows.h>
#include <winternl.h>
#include <rpc.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <ntuser.h>
#include <commctrl.h>
#include "exdisp.h"

#include "wine/debug.h"
#include "explorer_private.h"
#include "resource.h"

WINE_DEFAULT_DEBUG_CHANNEL(explorer);

#define DESKTOP_CLASS_ATOM ((LPCWSTR)MAKEINTATOM(32769))
#define DESKTOP_ALL_ACCESS 0x01ff

static const WCHAR default_driver[] = L"android";

static BOOL using_root = TRUE;

struct launcher
{
    WCHAR *path;
    HICON  icon;
    WCHAR *title;
    BOOL   selected;
    BOOL   band_base;  /* selected when the selection box started */
};

static WCHAR *desktop_folder;
static WCHAR *desktop_folder_public;

static int icon_cx, icon_cy, icon_offset_cx, icon_offset_cy;
static int title_cx, title_cy, title_offset_cx, title_offset_cy;
static int desktop_width, launcher_size, launchers_per_row;

static struct launcher **launchers;
static unsigned int nb_launchers, nb_allocated;
static struct launcher *focus_launcher;  /* the last one clicked, outlined while it is selected */

static REFIID tid_ids[] =
{
    &IID_IShellWindows,
    &IID_IWebBrowser2
};

typedef enum
{
    IShellWindows_tid,
    IWebBrowser2_tid,
    LAST_tid
} tid_t;

static ITypeLib *typelib;
static ITypeInfo *typeinfos[LAST_tid];

static HRESULT load_typelib(void)
{
    HRESULT hres;
    ITypeLib *tl;

    hres = LoadRegTypeLib(&LIBID_SHDocVw, 1, 0, LOCALE_SYSTEM_DEFAULT, &tl);
    if (FAILED(hres))
    {
        ERR("LoadRegTypeLib failed: %08lx\n", hres);
        return hres;
    }

    if (InterlockedCompareExchangePointer((void**)&typelib, tl, NULL))
        ITypeLib_Release(tl);
    return hres;
}

static HRESULT get_typeinfo(tid_t tid, ITypeInfo **typeinfo)
{
    HRESULT hres;

    if (!typelib) {
        hres = load_typelib();
        if (!typelib)
            return hres;
    }

    if (!typeinfos[tid]) {
        ITypeInfo *ti;

        hres = ITypeLib_GetTypeInfoOfGuid(typelib, tid_ids[tid], &ti);
        if (FAILED(hres)) {
            ERR("GetTypeInfoOfGuid(%s) failed: %08lx\n", debugstr_guid(tid_ids[tid]), hres);
            return hres;
        }

        if (InterlockedCompareExchangePointer((void**)(typeinfos+tid), ti, NULL))
            ITypeInfo_Release(ti);
    }

    *typeinfo = typeinfos[tid];
    ITypeInfo_AddRef(*typeinfo);
    return S_OK;
}

static BOOL array_reserve(void **elements, unsigned int *capacity, unsigned int count, unsigned int size)
{
    unsigned int new_capacity, max_capacity;
    void *new_elements;

    if (count <= *capacity)
        return TRUE;

    max_capacity = ~(SIZE_T)0 / size;
    if (count > max_capacity)
        return FALSE;

    new_capacity = max(4, *capacity);
    while (new_capacity < count && new_capacity <= max_capacity / 2)
        new_capacity *= 2;
    if (new_capacity < count)
        new_capacity = max_capacity;

    if (!(new_elements = realloc(*elements, new_capacity * size)))
        return FALSE;

    *elements = new_elements;
    *capacity = new_capacity;

    return TRUE;
}

static LONG cookie_counter;

struct window
{
    LONG cookie, hwnd;
    int class;
    ITEMIDLIST *pidl;
};

struct shellwindows
{
    IShellWindows IShellWindows_iface;
    CRITICAL_SECTION cs;

    unsigned int count, max;
    struct window *windows;
};

/* This is not limited to desktop itself, every file browser window that
   explorer creates supports that. Desktop instance is special in some
   aspects, for example navigation is not possible, you can't show/hide it,
   or bring up a menu. CLSID_ShellBrowserWindow class could be used to
   create instances like that, and they should be registered with
   IShellWindows as well. */
struct shellbrowserwindow
{
    IWebBrowser2 IWebBrowser2_iface;
    IServiceProvider IServiceProvider_iface;
    IShellBrowser IShellBrowser_iface;
    IShellView *view;
};

static struct shellwindows shellwindows;
static struct shellbrowserwindow desktopshellbrowserwindow;

static inline struct shellwindows *impl_from_IShellWindows(IShellWindows *iface)
{
    return CONTAINING_RECORD(iface, struct shellwindows, IShellWindows_iface);
}

static inline struct shellbrowserwindow *impl_from_IWebBrowser2(IWebBrowser2 *iface)
{
    return CONTAINING_RECORD(iface, struct shellbrowserwindow, IWebBrowser2_iface);
}

static inline struct shellbrowserwindow *impl_from_IServiceProvider(IServiceProvider *iface)
{
    return CONTAINING_RECORD(iface, struct shellbrowserwindow, IServiceProvider_iface);
}

static inline struct shellbrowserwindow *impl_from_IShellBrowser(IShellBrowser *iface)
{
    return CONTAINING_RECORD(iface, struct shellbrowserwindow, IShellBrowser_iface);
}

static void shellwindows_init(void);
static void desktopshellbrowserwindow_init(void);

/* as many icons as fit in the height of the work area, used by the column layout */
static unsigned int launchers_per_column(void)
{
    RECT work;
    int height;

    if (SystemParametersInfoW( SPI_GETWORKAREA, 0, &work, 0 )) height = work.bottom - work.top;
    else height = GetSystemMetrics( SM_CYSCREEN );
    return max( 1, height / max( 1, launcher_size ));
}

/* the Windows 10 style fills the left column first, top to bottom, as Windows does; the
 * other styles fill the top row first */
static void get_launcher_cell( unsigned int index, unsigned int *row, unsigned int *col )
{
    if (is_win10_style())
    {
        unsigned int per_column = launchers_per_column();
        *col = index / per_column;
        *row = index % per_column;
    }
    else
    {
        *row = index / launchers_per_row;
        *col = index % launchers_per_row;
    }
}

static RECT get_icon_rect( unsigned int index )
{
    RECT rect;
    unsigned int row, col;

    get_launcher_cell( index, &row, &col );

    rect.left   = col * launcher_size + icon_offset_cx;
    rect.right  = rect.left + icon_cx;
    rect.top    = row * launcher_size + icon_offset_cy;
    rect.bottom = rect.top + icon_cy;
    return rect;
}

static RECT get_title_rect( unsigned int index )
{
    RECT rect;
    unsigned int row, col;

    get_launcher_cell( index, &row, &col );

    rect.left   = col * launcher_size + title_offset_cx;
    rect.right  = rect.left + title_cx;
    rect.top    = row * launcher_size + title_offset_cy;
    rect.bottom = rect.top + title_cy;
    return rect;
}

/* the whole cell of a launcher: its icon, its title and the highlight box around the title */
static RECT get_launcher_rect( unsigned int index )
{
    RECT rect;
    unsigned int row, col;

    get_launcher_cell( index, &row, &col );
    rect.left   = col * launcher_size;
    rect.right  = rect.left + launcher_size;
    rect.top    = row * launcher_size;
    rect.bottom = rect.top + launcher_size;
    return rect;
}

/* the index of the launcher whose icon or title is at x,y, or -1 */
static int launcher_index_from_point( int x, int y )
{
    RECT icon, title;
    unsigned int index;

    if (!nb_launchers || x < 0 || y < 0) return -1;
    if (is_win10_style())
    {
        unsigned int per_column = launchers_per_column();
        if ((unsigned int)(y / launcher_size) >= per_column) return -1;
        index = (x / launcher_size) * per_column + y / launcher_size;
    }
    else index = x / launcher_size + (y / launcher_size) * launchers_per_row;
    if (index >= nb_launchers) return -1;

    icon = get_icon_rect( index );
    title = get_title_rect( index );
    if ((x < icon.left || x > icon.right || y < icon.top || y > icon.bottom) &&
        (x < title.left || x > title.right || y < title.top || y > title.bottom)) return -1;
    return index;
}

static const struct launcher *launcher_from_point( int x, int y )
{
    int index = launcher_index_from_point( x, y );

    return index == -1 ? NULL : launchers[index];
}

/* the selection box, dragged from an empty spot of the desktop */
static struct
{
    BOOL  active;  /* the left button went down on an empty spot */
    BOOL  shown;   /* the mouse moved far enough to show the box */
    POINT start;
    RECT  rect;
} band;

static int pending_click = -1;  /* a click on one of several selected launchers: it alone is selected at button up */

static void set_launcher_selected( HWND hwnd, unsigned int index, BOOL selected )
{
    RECT rect;

    if (launchers[index]->selected == selected) return;
    launchers[index]->selected = selected;
    rect = get_launcher_rect( index );
    InvalidateRect( hwnd, &rect, TRUE );
}

static void set_focus_launcher( HWND hwnd, int index )
{
    struct launcher *launcher = index == -1 ? NULL : launchers[index];
    unsigned int i;
    RECT rect;

    if (launcher == focus_launcher) return;
    for (i = 0; i < nb_launchers; i++)
    {
        if (launchers[i] != focus_launcher && launchers[i] != launcher) continue;
        rect = get_launcher_rect( i );
        InvalidateRect( hwnd, &rect, TRUE );
    }
    focus_launcher = launcher;
}

/* select the launcher at index alone, or none for -1 */
static void select_only( HWND hwnd, int index )
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++) set_launcher_selected( hwnd, i, (int)i == index );
    if (index != -1) set_focus_launcher( hwnd, index );
}

static unsigned int count_selected(void)
{
    unsigned int i, count = 0;

    for (i = 0; i < nb_launchers; i++) if (launchers[i]->selected) count++;
    return count;
}

/* a click selects the launcher under the mouse alone and Ctrl+click adds or removes it; a press on an
 * empty spot clears the selection (not with Ctrl) and starts a selection box; a right click on a
 * selected launcher, or a click on one of several selected ones, keeps the selection */
static void end_rename( BOOL commit );

static void mouse_down( HWND hwnd, int x, int y, WPARAM keys, BOOL right_button )
{
    int hit = launcher_index_from_point( x, y );
    unsigned int i;

    end_rename( TRUE );
    pending_click = -1;
    if (hit == -1)
    {
        if (!(keys & MK_CONTROL)) select_only( hwnd, -1 );
        if (right_button) return;
        for (i = 0; i < nb_launchers; i++) launchers[i]->band_base = launchers[i]->selected;
        band.active = TRUE;
        band.shown = FALSE;
        band.start.x = x;
        band.start.y = y;
        SetRectEmpty( &band.rect );
        SetCapture( hwnd );
        return;
    }
    if (right_button)
    {
        if (!launchers[hit]->selected) select_only( hwnd, hit );
        return;
    }
    if (keys & MK_CONTROL)
    {
        set_launcher_selected( hwnd, hit, !launchers[hit]->selected );
        set_focus_launcher( hwnd, hit );
        return;
    }
    if (launchers[hit]->selected && count_selected() > 1)
    {
        set_focus_launcher( hwnd, hit );
        pending_click = hit;
        return;
    }
    select_only( hwnd, hit );
}

/* the box selects every launcher whose icon or title it touches; with Ctrl it inverts them instead */
static void update_band( HWND hwnd, int x, int y )
{
    RECT old = band.rect, dirty;
    unsigned int i;

    if (!band.shown && abs( x - band.start.x ) < GetSystemMetrics( SM_CXDRAG ) &&
        abs( y - band.start.y ) < GetSystemMetrics( SM_CYDRAG )) return;
    band.shown = TRUE;
    band.rect.left   = min( band.start.x, x );
    band.rect.top    = min( band.start.y, y );
    band.rect.right  = max( band.start.x, x ) + 1;
    band.rect.bottom = max( band.start.y, y ) + 1;

    for (i = 0; i < nb_launchers; i++)
    {
        RECT dummy, icon = get_icon_rect( i ), title = get_title_rect( i );
        BOOL inside = IntersectRect( &dummy, &icon, &band.rect ) || IntersectRect( &dummy, &title, &band.rect );

        set_launcher_selected( hwnd, i, launchers[i]->band_base != inside );
    }
    UnionRect( &dirty, &old, &band.rect );
    InvalidateRect( hwnd, &dirty, FALSE );
}

static void end_band( HWND hwnd )
{
    if (!band.active) return;
    band.active = FALSE;
    if (band.shown) InvalidateRect( hwnd, &band.rect, FALSE );
    band.shown = FALSE;
    if (GetCapture() == hwnd) ReleaseCapture();
}

static void mouse_up( HWND hwnd, int x, int y )
{
    if (band.active) end_band( hwnd );
    else if (pending_click != -1)
    {
        if (pending_click < (int)nb_launchers && launcher_index_from_point( x, y ) == pending_click)
            select_only( hwnd, pending_click );
        pending_click = -1;
    }
}

/* fill a rectangle with a translucent color */
static void alpha_fill( HDC hdc, const RECT *rect, COLORREF color, BYTE alpha )
{
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, alpha, 0 };
    HDC mem;
    HBITMAP bitmap;

    if (rect->right <= rect->left || rect->bottom <= rect->top) return;
    mem = CreateCompatibleDC( hdc );
    bitmap = CreateCompatibleBitmap( hdc, 1, 1 );
    if (mem && bitmap)
    {
        HGDIOBJ old = SelectObject( mem, bitmap );

        SetPixel( mem, 0, 0, color );
        GdiAlphaBlend( hdc, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top,
                       mem, 0, 0, 1, 1, blend );
        SelectObject( mem, old );
    }
    if (bitmap) DeleteObject( bitmap );
    if (mem) DeleteDC( mem );
}

/* a one pixel translucent frame */
static void alpha_frame( HDC hdc, const RECT *rect, COLORREF color, BYTE alpha )
{
    RECT line;

    SetRect( &line, rect->left, rect->top, rect->right, rect->top + 1 );
    alpha_fill( hdc, &line, color, alpha );
    SetRect( &line, rect->left, rect->bottom - 1, rect->right, rect->bottom );
    alpha_fill( hdc, &line, color, alpha );
    SetRect( &line, rect->left, rect->top + 1, rect->left + 1, rect->bottom - 1 );
    alpha_fill( hdc, &line, color, alpha );
    SetRect( &line, rect->right - 1, rect->top + 1, rect->right, rect->bottom - 1 );
    alpha_fill( hdc, &line, color, alpha );
}

/* the box as Windows draws it: translucent inside, solid border; Windows 10 blue for the
 * Windows 10 style (not the accent, which may be grey), the highlight color otherwise */
static void draw_band( HDC hdc )
{
    COLORREF color = is_win10_style() ? RGB(0x00,0x78,0xd7) : GetSysColor( COLOR_HIGHLIGHT );
    HBRUSH brush = CreateSolidBrush( color );

    alpha_fill( hdc, &band.rect, color, 0x50 );
    FrameRect( hdc, &band.rect, brush );
    DeleteObject( brush );
}

/* in-place rename of a launcher title, as on Windows */
#define WM_RENAME_END (WM_APP + 1)
static HWND rename_edit;
static HFONT rename_font;
static struct launcher *rename_launcher;
static WNDPROC rename_orig_proc;

static BOOL launcher_exists( const struct launcher *launcher )
{
    unsigned int i;

    for (i = 0; i < nb_launchers; i++) if (launchers[i] == launcher) return TRUE;
    return FALSE;
}

/* the new name goes to the .lnk file; the folder watcher then shows the launcher under it */
static void end_rename( BOOL commit )
{
    WCHAR name[MAX_PATH], *path, *slash;
    HWND edit = rename_edit;
    int len = 0, dir_len;

    if (!edit) return;
    rename_edit = NULL;
    if (commit) len = GetWindowTextW( edit, name, ARRAY_SIZE(name) - 5 );
    DestroyWindow( edit );
    if (rename_font) DeleteObject( rename_font );
    rename_font = 0;

    while (len && name[len - 1] == ' ') name[--len] = 0;
    if (!len || !launcher_exists( rename_launcher ) || !wcscmp( name, rename_launcher->title )) return;
    if (wcspbrk( name, L"\\/:*?\"<>|" ) || !(slash = wcsrchr( rename_launcher->path, '\\' )))
    {
        MessageBeep( MB_ICONWARNING );
        return;
    }
    dir_len = slash - rename_launcher->path + 1;
    if (!(path = malloc( (dir_len + len + 5) * sizeof(WCHAR) ))) return;
    memcpy( path, rename_launcher->path, dir_len * sizeof(WCHAR) );
    memcpy( path + dir_len, name, len * sizeof(WCHAR) );
    lstrcpyW( path + dir_len + len, L".lnk" );
    if (!MoveFileW( rename_launcher->path, path )) MessageBeep( MB_ICONWARNING );
    free( path );
}

static LRESULT CALLBACK rename_proc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS;
    case WM_KEYDOWN:
        if (wp == VK_RETURN || wp == VK_ESCAPE)
        {
            end_rename( wp == VK_RETURN );
            return 0;
        }
        break;
    case WM_CHAR:
        if (wp == '\r' || wp == 0x1b) return 0;
        break;
    case WM_KILLFOCUS:
        PostMessageW( hwnd, WM_RENAME_END, 0, 0 );
        break;
    case WM_RENAME_END:
        if (hwnd == rename_edit) end_rename( TRUE );
        return 0;
    }
    return CallWindowProcW( rename_orig_proc, hwnd, msg, wp, lp );
}

static void start_rename( HWND hwnd, unsigned int index )
{
    RECT rect = get_title_rect( index );
    LOGFONTW lf;

    end_rename( TRUE );
    MapWindowPoints( hwnd, 0, (POINT *)&rect, 2 );
    rename_edit = CreateWindowExW( WS_EX_TOPMOST, L"Edit", launchers[index]->title,
                                   WS_POPUP | WS_BORDER | ES_AUTOHSCROLL | ES_CENTER,
                                   rect.left - 2, rect.top - 1, rect.right - rect.left + 4, title_cy / 2 + 6,
                                   hwnd, 0, 0, NULL );
    if (!rename_edit) return;
    rename_launcher = launchers[index];
    SystemParametersInfoW( SPI_GETICONTITLELOGFONT, sizeof(lf), &lf, 0 );
    if ((rename_font = CreateFontIndirectW( &lf ))) SendMessageW( rename_edit, WM_SETFONT, (WPARAM)rename_font, FALSE );
    rename_orig_proc = (WNDPROC)SetWindowLongPtrW( rename_edit, GWLP_WNDPROC, (LONG_PTR)rename_proc );
    SendMessageW( rename_edit, EM_SETSEL, 0, -1 );
    ShowWindow( rename_edit, SW_SHOW );
    SetForegroundWindow( rename_edit );
    SetFocus( rename_edit );
}

/* the selected launchers go to the Trash together, with one confirmation */
static void delete_selected(void)
{
    SHFILEOPSTRUCTW op = { 0 };
    unsigned int i, size = 1;
    WCHAR *list, *p;

    for (i = 0; i < nb_launchers; i++) if (launchers[i]->selected) size += lstrlenW( launchers[i]->path ) + 1;
    if (size == 1 || !(list = p = malloc( size * sizeof(WCHAR) ))) return;
    for (i = 0; i < nb_launchers; i++)
    {
        if (!launchers[i]->selected) continue;
        lstrcpyW( p, launchers[i]->path );
        p += lstrlenW( p ) + 1;
    }
    *p = 0;
    op.wFunc = FO_DELETE;
    op.pFrom = list;
    op.fFlags = FOF_ALLOWUNDO;
    SHFileOperationW( &op );
    free( list );
}

/* Properties of several selected launchers: one sheet for all of them, as Windows shows it */
struct multi_properties
{
    WCHAR      **paths;
    unsigned int count;
};

static const struct { UINT id; DWORD attr; } multi_attribs[] =
{
    { IDC_MP_READONLY, FILE_ATTRIBUTE_READONLY },
    { IDC_MP_HIDDEN,   FILE_ATTRIBUTE_HIDDEN },
    { IDC_MP_ARCHIVE,  FILE_ATTRIBUTE_ARCHIVE },
};

static void init_multi_properties( HWND dlg, const struct multi_properties *props )
{
    WCHAR format[64], text[MAX_PATH + 64], type[80], first_type[80] = { 0 }, folder[MAX_PATH] = { 0 };
    WCHAR size[32], bytes[32];
    unsigned int i, j, set[ARRAY_SIZE(multi_attribs)] = { 0 };
    BOOL same_type = TRUE, same_folder = TRUE;
    HMODULE shell32 = GetModuleHandleW( L"shell32.dll" );
    ULONGLONG total = 0;

    if (shell32)  /* IDI_SHELL_FILES */
        SendDlgItemMessageW( dlg, IDC_MP_ICON, STM_SETICON,
                             (WPARAM)LoadImageW( shell32, MAKEINTRESOURCEW( 133 ), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE ), 0 );

    for (i = 0; i < props->count; i++)
    {
        const WCHAR *slash = wcsrchr( props->paths[i], '\\' );
        size_t dir_len = slash ? slash - props->paths[i] : 0;
        WIN32_FILE_ATTRIBUTE_DATA data;
        SHFILEINFOW info;

        if (GetFileAttributesExW( props->paths[i], GetFileExInfoStandard, &data ))
        {
            total += ((ULONGLONG)data.nFileSizeHigh << 32) | data.nFileSizeLow;
            for (j = 0; j < ARRAY_SIZE(multi_attribs); j++)
                if (data.dwFileAttributes & multi_attribs[j].attr) set[j]++;
        }
        type[0] = 0;
        if (SHGetFileInfoW( props->paths[i], 0, &info, sizeof(info), SHGFI_TYPENAME ))
            lstrcpynW( type, info.szTypeName, ARRAY_SIZE(type) );
        if (!i)
        {
            lstrcpyW( first_type, type );
            lstrcpynW( folder, props->paths[i], min( dir_len + 1, ARRAY_SIZE(folder) ) );
        }
        else
        {
            if (wcscmp( type, first_type )) same_type = FALSE;
            if (dir_len != wcslen( folder ) || wcsnicmp( props->paths[i], folder, dir_len )) same_folder = FALSE;
        }
    }

    LoadStringW( NULL, IDS_MP_FILES, format, ARRAY_SIZE(format) );
    swprintf( text, ARRAY_SIZE(text), format, props->count );
    SetDlgItemTextW( dlg, IDC_MP_COUNT, text );

    if (same_type)
    {
        LoadStringW( NULL, IDS_MP_ALL_TYPE, format, ARRAY_SIZE(format) );
        swprintf( text, ARRAY_SIZE(text), format, first_type );
    }
    else LoadStringW( NULL, IDS_MP_MULTIPLE_TYPES, text, ARRAY_SIZE(text) );
    SetDlgItemTextW( dlg, IDC_MP_TYPE, text );

    if (same_folder)
    {
        LoadStringW( NULL, IDS_MP_ALL_IN, format, ARRAY_SIZE(format) );
        swprintf( text, ARRAY_SIZE(text), format, folder );
    }
    else LoadStringW( NULL, IDS_MP_VARIOUS_FOLDERS, text, ARRAY_SIZE(text) );
    SetDlgItemTextW( dlg, IDC_MP_LOCATION, text );

    StrFormatByteSizeW( total, size, ARRAY_SIZE(size) );
    swprintf( bytes, ARRAY_SIZE(bytes), L"%I64u", total );
    LoadStringW( NULL, IDS_MP_SIZE, format, ARRAY_SIZE(format) );
    swprintf( text, ARRAY_SIZE(text), format, size, bytes );
    SetDlgItemTextW( dlg, IDC_MP_SIZE, text );

    /* an attribute that only some of them have shows the third (mixed) state */
    for (j = 0; j < ARRAY_SIZE(multi_attribs); j++)
    {
        HWND button = GetDlgItem( dlg, multi_attribs[j].id );

        if (!set[j] || set[j] == props->count)
        {
            SendMessageW( button, BM_SETSTYLE, BS_AUTOCHECKBOX, FALSE );
            SendMessageW( button, BM_SETCHECK, set[j] ? BST_CHECKED : BST_UNCHECKED, 0 );
        }
        else SendMessageW( button, BM_SETCHECK, BST_INDETERMINATE, 0 );
    }
}

static INT_PTR CALLBACK multi_properties_proc( HWND dlg, UINT msg, WPARAM wp, LPARAM lp )
{
    struct multi_properties *props = (struct multi_properties *)GetWindowLongPtrW( dlg, DWLP_USER );
    unsigned int i, j;

    switch (msg)
    {
    case WM_INITDIALOG:
        props = (struct multi_properties *)((PROPSHEETPAGEW *)lp)->lParam;
        SetWindowLongPtrW( dlg, DWLP_USER, (LONG_PTR)props );
        init_multi_properties( dlg, props );
        /* the desktop never holds the foreground: the sheet takes it, as on Windows */
        SetForegroundWindow( GetParent( dlg ));
        return TRUE;

    case WM_COMMAND:
        for (j = 0; j < ARRAY_SIZE(multi_attribs); j++)
            if (LOWORD(wp) == multi_attribs[j].id && HIWORD(wp) == BN_CLICKED)
                SendMessageW( GetParent( dlg ), PSM_CHANGED, (WPARAM)dlg, 0 );
        break;

    case WM_NOTIFY:
        if (((NMHDR *)lp)->code != PSN_APPLY || !props) break;
        for (i = 0; i < props->count; i++)
        {
            DWORD attr = GetFileAttributesW( props->paths[i] ), new_attr;

            if (attr == INVALID_FILE_ATTRIBUTES) continue;
            new_attr = attr;
            for (j = 0; j < ARRAY_SIZE(multi_attribs); j++)
            {
                UINT state = IsDlgButtonChecked( dlg, multi_attribs[j].id );

                if (state == BST_CHECKED) new_attr |= multi_attribs[j].attr;
                else if (state == BST_UNCHECKED) new_attr &= ~multi_attribs[j].attr;
            }
            if (new_attr != attr) SetFileAttributesW( props->paths[i], new_attr ? new_attr : FILE_ATTRIBUTE_NORMAL );
        }
        SetWindowLongPtrW( dlg, DWLP_MSGRESULT, PSNRET_NOERROR );
        return TRUE;

    case WM_DESTROY:
    {
        HICON icon = (HICON)SendDlgItemMessageW( dlg, IDC_MP_ICON, STM_GETICON, 0, 0 );

        if (icon) DestroyIcon( icon );
        break;
    }
    }
    return FALSE;
}

static void show_multi_properties(void)
{
    struct multi_properties props = { 0 };
    PROPSHEETPAGEW page = { sizeof(page) };
    PROPSHEETHEADERW header = { sizeof(header) };
    WCHAR caption[MAX_PATH] = { 0 };
    unsigned int i;

    if (!nb_launchers || !(props.paths = calloc( nb_launchers, sizeof(*props.paths) ))) return;
    for (i = 0; i < nb_launchers; i++)
    {
        if (!launchers[i]->selected || !(props.paths[props.count] = wcsdup( launchers[i]->path ))) continue;
        if (props.count < 2)
        {
            if (props.count) wcsncat( caption, L", ", ARRAY_SIZE(caption) - wcslen( caption ) - 1 );
            wcsncat( caption, launchers[i]->title, ARRAY_SIZE(caption) - wcslen( caption ) - 1 );
        }
        else if (props.count == 2) wcsncat( caption, L", ...", ARRAY_SIZE(caption) - wcslen( caption ) - 1 );
        props.count++;
    }

    if (props.count)
    {
        page.hInstance = GetModuleHandleW( NULL );
        page.pszTemplate = MAKEINTRESOURCEW( IDD_MULTI_PROPERTIES );
        page.pfnDlgProc = multi_properties_proc;
        page.lParam = (LPARAM)&props;
        /* no owner: a dialog owned by the desktop window would leave it disabled */
        header.dwFlags = PSH_PROPSHEETPAGE | PSH_PROPTITLE;
        header.hInstance = page.hInstance;
        header.pszCaption = caption;
        header.nPages = 1;
        header.ppsp = &page;
        PropertySheetW( &header );
    }
    for (i = 0; i < props.count; i++) free( props.paths[i] );
    free( props.paths );
}

static BOOL launcher_in_folder( const struct launcher *launcher, const WCHAR *folder )
{
    int len = lstrlenW( folder );

    return !wcsnicmp( launcher->path, folder, len ) && launcher->path[len] == '\\' &&
           !wcschr( launcher->path + len + 1, '\\' );
}

/* the shell's context menu of the selected launchers of one desktop folder, or NULL */
static IContextMenu *get_folder_menu( HWND hwnd, const WCHAR *folder )
{
    IShellFolder *desktop, *shell_folder = NULL;
    IContextMenu *menu = NULL;
    LPITEMIDLIST pidl, *children;
    unsigned int i, count = 0;

    if (!folder || !nb_launchers || !(children = calloc( nb_launchers, sizeof(*children) ))) return NULL;
    if (SUCCEEDED( SHGetDesktopFolder( &desktop ) ))
    {
        if (SUCCEEDED( SHParseDisplayName( folder, NULL, &pidl, 0, NULL ) ))
        {
            IShellFolder_BindToObject( desktop, pidl, NULL, &IID_IShellFolder, (void **)&shell_folder );
            ILFree( pidl );
        }
        IShellFolder_Release( desktop );
    }
    if (shell_folder)
    {
        for (i = 0; i < nb_launchers; i++)
        {
            if (!launchers[i]->selected || !launcher_in_folder( launchers[i], folder )) continue;
            if (SUCCEEDED( IShellFolder_ParseDisplayName( shell_folder, hwnd, NULL,
                                                          launchers[i]->path + lstrlenW( folder ) + 1,
                                                          NULL, &children[count], NULL ) ))
                count++;
        }
        if (count)
            IShellFolder_GetUIObjectOf( shell_folder, hwnd, count, (LPCITEMIDLIST *)children,
                                        &IID_IContextMenu, NULL, (void **)&menu );
        IShellFolder_Release( shell_folder );
    }
    for (i = 0; i < count; i++) ILFree( children[i] );
    free( children );
    return menu;
}

#define IDM_LAUNCHER_FIRST 1       /* the shell menu commands */
#define IDM_LAUNCHER_LAST  0x6fff
#define IDM_LAUNCHER_OPEN  0x7000

/* one name at a time: the shell only knows about the selected launchers of one folder */
static void disable_rename( HMENU menu, IContextMenu *context )
{
    int i, count = GetMenuItemCount( menu );

    for (i = 0; i < count; i++)
    {
        UINT id = GetMenuItemID( menu, i );
        WCHAR verb[32] = { 0 };

        if (id < IDM_LAUNCHER_FIRST || id > IDM_LAUNCHER_LAST) continue;
        if (SUCCEEDED( IContextMenu_GetCommandString( context, id - IDM_LAUNCHER_FIRST, GCS_VERBW, NULL,
                                                      (char *)verb, ARRAY_SIZE(verb) ) ) &&
            !wcscmp( verb, L"rename" ))
            EnableMenuItem( menu, id, MF_BYCOMMAND | MF_GRAYED );
    }
}

/* right click on a selected launcher: Open, then the shell's file menu (Cut, Copy, Create Link, Delete,
 * Rename, Properties); a command runs on the selected launchers of both desktop folders */
static void show_launcher_menu( HWND hwnd, unsigned int index, LPARAM lparam )
{
    const WCHAR *folders[2] = { desktop_folder, desktop_folder_public };
    IContextMenu *menus[2], *main_menu;
    WCHAR str[64], verb[32] = { 0 };
    unsigned int i, g;
    HMENU menu;
    POINT pt;
    int cmd;

    for (g = 0; g < 2; g++) menus[g] = get_folder_menu( hwnd, folders[g] );
    main_menu = menus[folders[1] && launcher_in_folder( launchers[index], folders[1] ) ? 1 : 0];
    if (!main_menu) main_menu = menus[0] ? menus[0] : menus[1];
    if (!(menu = CreatePopupMenu())) goto done;

    LoadStringW( NULL, IDS_DESKTOP_OPEN, str, ARRAY_SIZE(str) );
    AppendMenuW( menu, MF_STRING, IDM_LAUNCHER_OPEN, str );
    if (main_menu)
    {
        AppendMenuW( menu, MF_SEPARATOR, 0, NULL );
        IContextMenu_QueryContextMenu( main_menu, menu, 2, IDM_LAUNCHER_FIRST, IDM_LAUNCHER_LAST, CMF_CANRENAME );
        if (count_selected() > 1) disable_rename( menu, main_menu );
    }
    SetMenuDefaultItem( menu, IDM_LAUNCHER_OPEN, FALSE );

    pt.x = (short)LOWORD( lparam );
    pt.y = (short)HIWORD( lparam );
    ClientToScreen( hwnd, &pt );
    cmd = TrackPopupMenuEx( menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN, pt.x, pt.y, hwnd, NULL );
    DestroyMenu( menu );

    if (cmd == IDM_LAUNCHER_OPEN)
    {
        for (i = 0; i < nb_launchers; i++)
            if (launchers[i]->selected) ShellExecuteW( NULL, L"open", launchers[i]->path, NULL, NULL, SW_SHOWNORMAL );
    }
    else if (cmd >= IDM_LAUNCHER_FIRST && cmd <= IDM_LAUNCHER_LAST && main_menu)
    {
        IContextMenu_GetCommandString( main_menu, cmd - IDM_LAUNCHER_FIRST, GCS_VERBW, NULL, (char *)verb,
                                       ARRAY_SIZE(verb) );
        if (!wcscmp( verb, L"rename" )) start_rename( hwnd, index );
        else if (!wcscmp( verb, L"delete" )) delete_selected();
        else if (!wcscmp( verb, L"properties" ) && count_selected() > 1) show_multi_properties();
        else
        {
            static BOOL ole_ready;  /* Cut and Copy use the OLE clipboard */

            if (!ole_ready) ole_ready = SUCCEEDED( OleInitialize( NULL ) );
            for (g = 0; g < 2; g++)
            {
                /* no owner: a dialog owned by the desktop window would leave it disabled */
                CMINVOKECOMMANDINFO info = { sizeof(info) };
                HMENU dummy;

                if (!menus[g]) continue;
                if (menus[g] != main_menu && (dummy = CreatePopupMenu()))
                {
                    IContextMenu_QueryContextMenu( menus[g], dummy, 0, IDM_LAUNCHER_FIRST, IDM_LAUNCHER_LAST,
                                                   CMF_CANRENAME );
                    DestroyMenu( dummy );
                }
                info.lpVerb = MAKEINTRESOURCEA( cmd - IDM_LAUNCHER_FIRST );
                info.nShow = SW_SHOWNORMAL;
                IContextMenu_InvokeCommand( menus[g], &info );
            }
        }
    }

done:
    for (g = 0; g < 2; g++) if (menus[g]) IContextMenu_Release( menus[g] );
}

/* the highlight box behind the title of a selected launcher: the drawn lines, centred, with a margin */
static RECT get_title_box( HDC hdc, unsigned int index, const WCHAR *text )
{
    RECT title = get_title_rect( index ), box = title;
    int width;

    DrawTextW( hdc, text, -1, &box, DT_CALCRECT|DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
    width = min( box.right - box.left, title.right - title.left );
    box.left = title.left + (title.right - title.left - width) / 2;
    box.right = box.left + width;
    box.top = title.top;
    box.bottom = min( box.bottom, title.bottom );
    InflateRect( &box, 2, 1 );
    return box;
}

/* a selected launcher has its icon tinted with the highlight colour, as Windows XP draws it
 * (the Windows 10 style puts a light box behind the whole launcher instead) */
static void draw_launcher_icon( HDC hdc, const struct launcher *launcher, RECT rect )
{
    if (launcher->selected && !is_win10_style())
    {
        HIMAGELIST list = ImageList_Create( icon_cx, icon_cy, ILC_COLOR32 | ILC_MASK, 1, 0 );
        BOOL drawn = FALSE;

        if (list)
        {
            if (ImageList_AddIcon( list, launcher->icon ) != -1)
                drawn = ImageList_DrawEx( list, 0, hdc, rect.left, rect.top, icon_cx, icon_cy, CLR_NONE,
                                          GetSysColor( COLOR_HIGHLIGHT ), ILD_TRANSPARENT | ILD_BLEND50 );
            ImageList_Destroy( list );
        }
        if (drawn) return;
    }
    DrawIconEx( hdc, rect.left, rect.top, launcher->icon, icon_cx, icon_cy, 0, 0, DI_DEFAULTSIZE|DI_NORMAL );
}

static void draw_launchers( HDC hdc, RECT update_rect )
{
    COLORREF color = SetTextColor( hdc, RGB(255,255,255) ); /* FIXME: depends on background color */
    int mode = SetBkMode( hdc, TRANSPARENT );
    unsigned int i;
    LOGFONTW lf;
    HFONT font;

    SystemParametersInfoW( SPI_GETICONTITLELOGFONT, sizeof(lf), &lf, 0 );
    font = SelectObject( hdc, CreateFontIndirectW( &lf ) );

    for (i = 0; i < nb_launchers; i++)
    {
        RECT dummy, icon = get_icon_rect( i ), title = get_title_rect( i );
        const struct launcher *launcher = launchers[i];

        if (is_win10_style())
        {
            RECT cell = get_launcher_rect( i ), text = get_title_box( hdc, i, launcher->title ), box;

            if (!IntersectRect( &dummy, &cell, &update_rect )) continue;
            if (launcher->selected)
            {
                /* a light box around the icon and its title */
                BOOL focus = launcher == focus_launcher;

                SetRect( &box, cell.left + 2, icon.top - 3, cell.right - 2, text.bottom + 2 );
                alpha_fill( hdc, &box, RGB(0x99,0xd1,0xff), focus ? 0x6b : 0x55 );
                alpha_frame( hdc, &box, focus ? RGB(0xbe,0xe4,0xff) : RGB(0x99,0xd1,0xff), focus ? 0xd9 : 0x8c );
            }
            DrawIconEx( hdc, icon.left, icon.top, launcher->icon, icon_cx, icon_cy, 0, 0, DI_DEFAULTSIZE|DI_NORMAL );
            /* white titles with a shadow, readable on any background */
            OffsetRect( &title, 1, 1 );
            SetTextColor( hdc, RGB(0,0,0) );
            DrawTextW( hdc, launcher->title, -1, &title, DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
            OffsetRect( &title, -1, -1 );
            SetTextColor( hdc, RGB(255,255,255) );
            DrawTextW( hdc, launcher->title, -1, &title, DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
            continue;
        }

        if (IntersectRect( &dummy, &icon, &update_rect ))
            draw_launcher_icon( hdc, launcher, icon );

        if (launcher->selected)
        {
            RECT box = get_title_box( hdc, i, launcher->title );

            if (IntersectRect( &dummy, &box, &update_rect ))
            {
                FillRect( hdc, &box, GetSysColorBrush( COLOR_HIGHLIGHT ) );
                SetTextColor( hdc, GetSysColor( COLOR_HIGHLIGHTTEXT ) );
                DrawTextW( hdc, launcher->title, -1, &title,
                           DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
                SetTextColor( hdc, RGB(255,255,255) );
                if (launcher == focus_launcher) DrawFocusRect( hdc, &box );
            }
        }
        else if (IntersectRect( &dummy, &title, &update_rect ))
            DrawTextW( hdc, launcher->title, -1, &title,
                       DT_CENTER|DT_WORDBREAK|DT_EDITCONTROL|DT_END_ELLIPSIS );
    }

    font = SelectObject( hdc, font );
    DeleteObject( font );
    SetTextColor( hdc, color );
    SetBkMode( hdc, mode );
}

static WCHAR *append_path( const WCHAR *path, const WCHAR *filename, int len_filename )
{
    int len_path = lstrlenW( path );
    WCHAR *ret;

    if (len_filename == -1) len_filename = lstrlenW( filename );
    if (!(ret = malloc( (len_path + len_filename + 2) * sizeof(WCHAR) ))) return NULL;
    memcpy( ret, path, len_path * sizeof(WCHAR) );
    ret[len_path] = '\\';
    memcpy( ret + len_path + 1, filename, len_filename * sizeof(WCHAR) );
    ret[len_path + 1 + len_filename] = 0;
    return ret;
}

static IShellLinkW *load_shelllink( const WCHAR *path )
{
    HRESULT hr;
    IShellLinkW *link;
    IPersistFile *file;

    hr = CoCreateInstance( &CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW,
                           (void **)&link );
    if (FAILED( hr )) return NULL;

    hr = IShellLinkW_QueryInterface( link, &IID_IPersistFile, (void **)&file );
    if (FAILED( hr ))
    {
        IShellLinkW_Release( link );
        return NULL;
    }
    hr = IPersistFile_Load( file, path, 0 );
    IPersistFile_Release( file );
    if (FAILED( hr ))
    {
        IShellLinkW_Release( link );
        return NULL;
    }
    return link;
}

static HICON extract_icon( IShellLinkW *link )
{
    WCHAR tmp_path[MAX_PATH], icon_path[MAX_PATH], target_path[MAX_PATH];
    HICON icon = NULL;
    int index;

    tmp_path[0] = 0;
    IShellLinkW_GetIconLocation( link, tmp_path, MAX_PATH, &index );
    ExpandEnvironmentStringsW( tmp_path, icon_path, MAX_PATH );

    if (icon_path[0]) ExtractIconExW( icon_path, index, &icon, NULL, 1 );
    if (!icon)
    {
        tmp_path[0] = 0;
        IShellLinkW_GetPath( link, tmp_path, MAX_PATH, NULL, SLGP_RAWPATH );
        ExpandEnvironmentStringsW( tmp_path, target_path, MAX_PATH );
        ExtractIconExW( target_path, index, &icon, NULL, 1 );
    }
    return icon;
}

/* icon of the target of a shortcut file, used by the start menu */
HICON get_shortcut_icon( const WCHAR *path )
{
    IShellLinkW *link = load_shelllink( path );
    HICON icon;

    if (!link) return NULL;
    icon = extract_icon( link );
    IShellLinkW_Release( link );
    return icon;
}

static WCHAR *build_title( const WCHAR *filename, int len )
{
    const WCHAR *p;
    WCHAR *ret;

    if (len == -1) len = lstrlenW( filename );
    for (p = filename + len - 1; p >= filename; p--)
    {
        if (*p == '.')
        {
            len = p - filename;
            break;
        }
    }
    if (!(ret = malloc( (len + 1) * sizeof(WCHAR) ))) return NULL;
    memcpy( ret, filename, len * sizeof(WCHAR) );
    ret[len] = 0;
    return ret;
}

static BOOL add_launcher( const WCHAR *folder, const WCHAR *filename, int len_filename )
{
    struct launcher *launcher;
    IShellLinkW *link;

    if (nb_launchers == nb_allocated)
    {
        unsigned int count = nb_allocated * 2;
        struct launcher **tmp = realloc( launchers, count * sizeof(*tmp) );
        if (!tmp) return FALSE;
        launchers = tmp;
        nb_allocated = count;
    }

    if (!(launcher = malloc( sizeof(*launcher) ))) return FALSE;
    launcher->selected = launcher->band_base = FALSE;
    if (!(launcher->path = append_path( folder, filename, len_filename ))) goto error;
    if (!(link = load_shelllink( launcher->path ))) goto error;

    launcher->icon = extract_icon( link );
    launcher->title = build_title( filename, len_filename );
    IShellLinkW_Release( link );
    if (launcher->icon && launcher->title)
    {
        launchers[nb_launchers++] = launcher;
        return TRUE;
    }
    free( launcher->title );
    DestroyIcon( launcher->icon );

error:
    free( launcher->path );
    free( launcher );
    return FALSE;
}

static void free_launcher( struct launcher *launcher )
{
    if (focus_launcher == launcher) focus_launcher = NULL;
    DestroyIcon( launcher->icon );
    free( launcher->path );
    free( launcher->title );
    free( launcher );
}

static BOOL remove_launcher( const WCHAR *folder, const WCHAR *filename, int len_filename )
{
    UINT i;
    WCHAR *path;
    BOOL ret = FALSE;

    if (!(path = append_path( folder, filename, len_filename ))) return FALSE;
    for (i = 0; i < nb_launchers; i++)
    {
        if (!wcsicmp( launchers[i]->path, path ))
        {
            free_launcher( launchers[i] );
            if (--nb_launchers)
                memmove( &launchers[i], &launchers[i + 1], sizeof(launchers[i]) * (nb_launchers - i) );
            ret = TRUE;
            break;
        }
    }
    free( path );
    return ret;
}

static BOOL get_icon_text_metrics( HWND hwnd, TEXTMETRICW *tm )
{
    BOOL ret;
    HDC hdc;
    LOGFONTW lf;
    HFONT hfont;

    hdc = GetDC( hwnd );
    SystemParametersInfoW( SPI_GETICONTITLELOGFONT, sizeof(lf), &lf, 0 );
    hfont = SelectObject( hdc, CreateFontIndirectW( &lf ) );
    ret = GetTextMetricsW( hdc, tm );
    hfont = SelectObject( hdc, hfont );
    DeleteObject( hfont );
    ReleaseDC( hwnd, hdc );
    return ret;
}

static BOOL process_changes( const WCHAR *folder, char *buf )
{
    FILE_NOTIFY_INFORMATION *info = (FILE_NOTIFY_INFORMATION *)buf;
    BOOL ret = FALSE;

    for (;;)
    {
        switch (info->Action)
        {
        case FILE_ACTION_ADDED:
        case FILE_ACTION_RENAMED_NEW_NAME:
            if (add_launcher( folder, info->FileName, info->FileNameLength / sizeof(WCHAR) ))
                ret = TRUE;
            break;

        case FILE_ACTION_REMOVED:
        case FILE_ACTION_RENAMED_OLD_NAME:
            if (remove_launcher( folder, info->FileName, info->FileNameLength / sizeof(WCHAR) ))
                ret = TRUE;
            break;

        default:
            WARN( "unexpected action %lu\n", info->Action );
            break;
        }
        if (!info->NextEntryOffset) break;
        info = (FILE_NOTIFY_INFORMATION *)((char *)info + info->NextEntryOffset);
    }
    return ret;
}

static DWORD CALLBACK watch_desktop_folders( LPVOID param )
{
    HWND hwnd = param;
    HRESULT init = CoInitialize( NULL );
    HANDLE dir0, dir1, events[2];
    OVERLAPPED ovl0, ovl1;
    char *buf0 = NULL, *buf1 = NULL;
    DWORD count, size = 4096, error = ERROR_OUTOFMEMORY;
    BOOL ret, redraw;

    dir0 = CreateFileW( desktop_folder, FILE_LIST_DIRECTORY|SYNCHRONIZE, FILE_SHARE_READ|FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED, NULL );
    if (dir0 == INVALID_HANDLE_VALUE) return GetLastError();
    dir1 = CreateFileW( desktop_folder_public, FILE_LIST_DIRECTORY|SYNCHRONIZE, FILE_SHARE_READ|FILE_SHARE_WRITE,
                        NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED, NULL );
    if (dir1 == INVALID_HANDLE_VALUE)
    {
        CloseHandle( dir0 );
        return GetLastError();
    }
    if (!(ovl0.hEvent = events[0] = CreateEventW( NULL, FALSE, FALSE, NULL ))) goto error;
    if (!(ovl1.hEvent = events[1] = CreateEventW( NULL, FALSE, FALSE, NULL ))) goto error;
    if (!(buf0 = malloc( size ))) goto error;
    if (!(buf1 = malloc( size ))) goto error;

    for (;;)
    {
        ret = ReadDirectoryChangesW( dir0, buf0, size, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, NULL, &ovl0, NULL );
        if (!ret)
        {
            error = GetLastError();
            goto error;
        }
        ret = ReadDirectoryChangesW( dir1, buf1, size, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, NULL, &ovl1, NULL );
        if (!ret)
        {
            error = GetLastError();
            goto error;
        }

        redraw = FALSE;
        switch ((error = WaitForMultipleObjects( 2, events, FALSE, INFINITE )))
        {
        case WAIT_OBJECT_0:
            if (!GetOverlappedResult( dir0, &ovl0, &count, FALSE ) || !count) break;
            if (process_changes( desktop_folder, buf0 )) redraw = TRUE;
            break;

        case WAIT_OBJECT_0 + 1:
            if (!GetOverlappedResult( dir1, &ovl1, &count, FALSE ) || !count) break;
            if (process_changes( desktop_folder_public, buf1 )) redraw = TRUE;
            break;

        default:
            goto error;
        }
        if (redraw) InvalidateRect( hwnd, NULL, TRUE );
    }

error:
    CloseHandle( dir0 );
    CloseHandle( dir1 );
    CloseHandle( events[0] );
    CloseHandle( events[1] );
    free( buf0 );
    free( buf1 );
    if (SUCCEEDED( init )) CoUninitialize();
    return error;
}

static void add_folder( const WCHAR *folder )
{
    static const WCHAR lnkW[] = L"\\*.lnk";
    int len = lstrlenW( folder ) + lstrlenW( lnkW );
    WIN32_FIND_DATAW data;
    HANDLE handle;
    WCHAR *glob;

    if (!(glob = malloc( (len + 1) * sizeof(WCHAR) ))) return;
    lstrcpyW( glob, folder );
    lstrcatW( glob, lnkW );

    if ((handle = FindFirstFileW( glob, &data )) != INVALID_HANDLE_VALUE)
    {
        do { add_launcher( folder, data.cFileName, -1 ); } while (FindNextFileW( handle, &data ));
        FindClose( handle );
    }
    free( glob );
}

#define BORDER_SIZE  4
#define PADDING_SIZE 4
#define TITLE_CHARS  14

static void initialize_launchers( HWND hwnd )
{
    HRESULT hr, init;
    TEXTMETRICW tm;
    int icon_size;

    if (!(get_icon_text_metrics( hwnd, &tm ))) return;

    icon_cx = GetSystemMetrics( SM_CXICON );
    icon_cy = GetSystemMetrics( SM_CYICON );
    icon_size = max( icon_cx, icon_cy );
    title_cy = tm.tmHeight * 2;
    title_cx = max( tm.tmAveCharWidth * TITLE_CHARS, icon_size + PADDING_SIZE + title_cy );
    launcher_size = BORDER_SIZE + title_cx + BORDER_SIZE;
    icon_offset_cx = (launcher_size - icon_cx) / 2;
    icon_offset_cy = BORDER_SIZE + (icon_size - icon_cy) / 2;
    title_offset_cx = BORDER_SIZE;
    title_offset_cy = BORDER_SIZE + icon_size + PADDING_SIZE;
    desktop_width = GetSystemMetrics( SM_CXSCREEN );
    launchers_per_row = desktop_width / launcher_size;
    if (!launchers_per_row) launchers_per_row = 1;

    hr = SHGetKnownFolderPath( &FOLDERID_Desktop, KF_FLAG_CREATE, NULL, &desktop_folder );
    if (FAILED( hr ))
    {
        ERR( "Could not get user desktop folder\n" );
        return;
    }
    hr = SHGetKnownFolderPath( &FOLDERID_PublicDesktop, KF_FLAG_CREATE, NULL, &desktop_folder_public );
    if (FAILED( hr ))
    {
        ERR( "Could not get public desktop folder\n" );
        CoTaskMemFree( desktop_folder );
        return;
    }
    if ((launchers = malloc( 2 * sizeof(launchers[0]) )))
    {
        nb_allocated = 2;

        init = CoInitialize( NULL );
        add_folder( desktop_folder );
        add_folder( desktop_folder_public );
        if (SUCCEEDED( init )) CoUninitialize();

        CreateThread( NULL, 0, watch_desktop_folders, hwnd, 0, NULL );
    }
}

static void wait_named_mutex( const WCHAR *name )
{
    HANDLE mutex;

    mutex = CreateMutexW( NULL, TRUE, name );
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        TRACE( "waiting for mutex %s\n", debugstr_w( name ));
        WaitForSingleObject( mutex, INFINITE );
    }
}

/**************************************************************************
 *		wait_clipboard_mutex
 *
 * Make sure that there's only one clipboard thread per window station.
 */
static BOOL wait_clipboard_mutex(void)
{
    static const WCHAR prefix[] = L"__wine_clipboard_";
    WCHAR buffer[MAX_PATH + ARRAY_SIZE( prefix )];

    memcpy( buffer, prefix, sizeof(prefix) );
    if (!GetUserObjectInformationW( GetProcessWindowStation(), UOI_NAME,
                                    buffer + ARRAY_SIZE( prefix ) - 1,
                                    sizeof(buffer) - sizeof(prefix), NULL ))
    {
        ERR( "failed to get winstation name\n" );
        return FALSE;
    }
    wait_named_mutex( buffer );
    return TRUE;
}


/**************************************************************************
 *		clipboard_wndproc
 *
 * Window procedure for the clipboard manager.
 */
static LRESULT CALLBACK clipboard_wndproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    switch (msg)
    {
    case WM_NCCREATE:
    case WM_CLIPBOARDUPDATE:
    case WM_RENDERFORMAT:
    case WM_TIMER:
    case WM_DESTROYCLIPBOARD:
    case WM_USER:
        return NtUserMessageCall( hwnd, msg, wp, lp, 0, NtUserClipboardWindowProc, FALSE );
    }

    return DefWindowProcW( hwnd, msg, wp, lp );
}


/**************************************************************************
 *		clipboard_thread
 *
 * Thread running inside the desktop process to manage the clipboard
 */
static DWORD WINAPI clipboard_thread( void *arg )
{
    static const WCHAR clipboard_classname[] = L"__wine_clipboard_manager";
    WNDCLASSW class;
    ATOM atom;
    MSG msg;

    if (!wait_clipboard_mutex()) return 0;

    memset( &class, 0, sizeof(class) );
    class.lpfnWndProc   = clipboard_wndproc;
    class.lpszClassName = clipboard_classname;

    if (!(atom = RegisterClassW( &class )) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        ERR( "could not register clipboard window class err %lu\n", GetLastError() );
        return 0;
    }
    if (!CreateWindowW( clipboard_classname, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, NULL ))
    {
        TRACE( "failed to create clipboard window err %lu\n", GetLastError() );
        UnregisterClassW( MAKEINTRESOURCEW(atom), NULL );
        return 0;
    }

    while (GetMessageW( &msg, 0, 0, 0 )) DispatchMessageW( &msg );
    return 0;
}

static HANDLE fullscreen_process;

static LRESULT WINAPI display_settings_restorer_wndproc( HWND hwnd, UINT message, WPARAM wp, LPARAM lp )
{
    TRACE( "got msg %04x wp %Ix lp %Ix\n", message, wp, lp );

    switch(message)
    {
    case WM_USER + 0:
        TRACE( "fullscreen process id %Iu.\n", lp );

        if (fullscreen_process)
        {
            CloseHandle( fullscreen_process );
            fullscreen_process = NULL;
        }

        if (lp)
            fullscreen_process = OpenProcess( SYNCHRONIZE, FALSE, lp );

        return 0;
    }

    return DefWindowProcW( hwnd, message, wp, lp );
}

static DWORD WINAPI display_settings_restorer_thread( void *param )
{
    static const WCHAR *display_settings_restorer_classname = L"__wine_display_settings_restorer";
    DWORD wait_result;
    WNDCLASSW class;
    MSG msg;

    SetThreadDescription( GetCurrentThread(), L"wine_explorer_display_settings_restorer" );

    wait_named_mutex( L"__wine_display_settings_restorer_mutex" );

    memset( &class, 0, sizeof(class) );
    class.lpfnWndProc   = display_settings_restorer_wndproc;
    class.lpszClassName = display_settings_restorer_classname;

    if (!RegisterClassW( &class ) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        ERR( "could not register display settings restorer window class err %lu\n", GetLastError() );
        return 0;
    }
    if (!CreateWindowW( display_settings_restorer_classname, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, NULL ))
    {
        WARN( "failed to create display settings restorer window err %lu\n", GetLastError() );
        UnregisterClassW( display_settings_restorer_classname, NULL );
        return 0;
    }

    for (;;)
    {
        if (PeekMessageW( &msg, NULL, 0, 0, PM_REMOVE ))
        {
            if (msg.message == WM_QUIT)
                break;
            DispatchMessageW( &msg );
            continue;
        }

        wait_result = MsgWaitForMultipleObjects( fullscreen_process ? 1 : 0, &fullscreen_process,
                                                 FALSE, INFINITE, QS_ALLINPUT );
        if (wait_result == WAIT_FAILED)
            break;
        if (!fullscreen_process || wait_result != WAIT_OBJECT_0)
            continue;

        TRACE( "restoring display settings on process exit\n" );

        ChangeDisplaySettingsExW( NULL, NULL, NULL, 0, NULL );

        CloseHandle( fullscreen_process );
        fullscreen_process = NULL;
    }

    return 0;
}

static WNDPROC desktop_orig_wndproc;

/* window procedure for the desktop window */
static LRESULT WINAPI desktop_wnd_proc( HWND hwnd, UINT message, WPARAM wp, LPARAM lp )
{
    TRACE( "got msg %04x wp %Ix lp %Ix\n", message, wp, lp );

    switch(message)
    {
    case WM_SYSCOMMAND:
        switch(wp & 0xfff0)
        {
        case SC_CLOSE:
            ExitWindows( 0, 0 );
            return 0;
        }
        break;

    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;

    case WM_SETCURSOR:
        return (LRESULT)SetCursor( LoadCursorA( 0, (LPSTR)IDC_ARROW ) );

    case WM_NCHITTEST:
        return HTCLIENT;

    case WM_ERASEBKGND:
        if (!using_root && !paint_xp_wallpaper( hwnd, (HDC)wp )) PaintDesktop( (HDC)wp );
        return TRUE;

    case WM_SETTINGCHANGE:
        if (wp == SPI_SETDESKWALLPAPER)
        {
            SystemParametersInfoW( SPI_SETDESKWALLPAPER, 0, NULL, FALSE );
            reset_xp_wallpaper();
        }
        return 0;

    case WM_PARENTNOTIFY:
        handle_parent_notify( (HWND)lp, wp );
        return 0;

    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
        if (!using_root)
            mouse_down( hwnd, (short)LOWORD(lp), (short)HIWORD(lp), wp, message == WM_RBUTTONDOWN );
        break;

    case WM_MOUSEMOVE:
        if (!using_root && band.active) update_band( hwnd, (short)LOWORD(lp), (short)HIWORD(lp) );
        break;

    case WM_LBUTTONUP:
        if (!using_root) mouse_up( hwnd, (short)LOWORD(lp), (short)HIWORD(lp) );
        break;

    case WM_CAPTURECHANGED:
        if ((HWND)lp != hwnd) end_band( hwnd );
        break;

    case WM_LBUTTONDBLCLK:
        if (!using_root)
        {
            const struct launcher *launcher = launcher_from_point( (short)LOWORD(lp), (short)HIWORD(lp) );
            if (launcher) ShellExecuteW( NULL, L"open", launcher->path, NULL, NULL, 0 );
            /* a quick second press on an empty spot (a tap, then a drag) is a press like any other */
            else mouse_down( hwnd, (short)LOWORD(lp), (short)HIWORD(lp), wp, FALSE );
        }
        return 0;

    case WM_RBUTTONUP:
        if (!using_root)
        {
            int hit = launcher_index_from_point( (short)LOWORD(lp), (short)HIWORD(lp) );

            if (hit != -1 && launchers[hit]->selected) show_launcher_menu( hwnd, hit, lp );
            else show_desktop_menu( hwnd, lp );
        }
        return 0;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            BeginPaint( hwnd, &ps );
            if (!using_root)
            {
                if (!paint_xp_wallpaper( hwnd, ps.hdc )) PaintDesktop( ps.hdc );
                draw_launchers( ps.hdc, ps.rcPaint );
                if (band.shown) draw_band( ps.hdc );
            }
            EndPaint( hwnd, &ps );
        }
        return 0;
    }

    return desktop_orig_wndproc( hwnd, message, wp, lp );
}

/* parse the desktop size specification */
static BOOL parse_size( const WCHAR *size, unsigned int *width, unsigned int *height )
{
    WCHAR *end;

    *width = wcstoul( size, &end, 10 );
    if (end == size) return FALSE;
    if (*end != 'x') return FALSE;
    size = end + 1;
    *height = wcstoul( size, &end, 10 );
    return !*end;
}

/* retrieve the desktop name to use if not specified on the command line */
static const WCHAR *get_default_desktop_name(void)
{
    static WCHAR buffer[MAX_PATH];
    DWORD size = sizeof(buffer);
    HDESK desk = GetThreadDesktop( GetCurrentThreadId() );
    WCHAR *ret = NULL;
    HKEY hkey;

    if (desk && GetUserObjectInformationW( desk, UOI_NAME, buffer, ARRAY_SIZE( buffer ), NULL ))
    {
        if (wcsicmp( buffer, L"Default" )) return buffer;
    }

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer */
    if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer", &hkey ))
    {
        if (!RegQueryValueExW( hkey, L"Desktop", 0, NULL, (LPBYTE)buffer, &size ) && *buffer) ret = buffer;
        RegCloseKey( hkey );
    }
    return ret;
}

/* retrieve the default desktop size from the registry */
static BOOL get_default_desktop_size( const WCHAR *name, unsigned int *width, unsigned int *height )
{
    HKEY hkey;
    WCHAR buffer[64];
    DWORD size = sizeof(buffer);
    BOOL found = FALSE;

    *width = 800;
    *height = 600;

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Desktops */
    if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Desktops", &hkey ))
    {
        if (!RegQueryValueExW( hkey, name, 0, NULL, (LPBYTE)buffer, &size ))
        {
            found = TRUE;
            if (!parse_size( buffer, width, height )) *width = *height = 0;
        }
        RegCloseKey( hkey );
    }
    return found;
}

static BOOL get_default_enable_shell( const WCHAR *name )
{
    HKEY hkey;
    BOOL found = FALSE;
    BOOL result;
    DWORD size = sizeof(result);

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Desktops */
    if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Desktops", &hkey ))
    {
        if (!RegGetValueW( hkey, name, L"EnableShell", RRF_RT_REG_DWORD, NULL, &result, &size ))
            found = TRUE;
        RegCloseKey( hkey );
    }
    /* Default off, except for the magic desktop name "shell" */
    if (!found) result = (lstrcmpiW( name, L"shell" ) == 0);
    return result;
}

static BOOL get_default_enable_launchers(void)
{
    BOOL result;
    DWORD size = sizeof(result);

    if (!RegGetValueW( HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoDesktop", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return !result;

    if (!RegGetValueW( HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoDesktop", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return !result;

    return TRUE;
}

static BOOL get_default_show_systray( const WCHAR *name )
{
    HKEY hkey;
    BOOL found = FALSE;
    BOOL result;
    DWORD size = sizeof(result);

    /* @@ Wine registry key: HKCU\Software\Wine\Explorer\Desktops */
    if (name && !RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer\\Desktops", &hkey ))
    {
        if (!RegGetValueW( hkey, name, L"ShowSystray", RRF_RT_REG_DWORD, NULL, &result, &size ))
            found = TRUE;
        RegCloseKey( hkey );
    }

    /* Try again with a global Explorer setting */
    /* @@ Wine registry key: HKCU\Software\Wine\Explorer */
    if (!found && !RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Explorer", &hkey ))
    {
        if (!RegGetValueW( hkey, NULL, L"ShowSystray", RRF_RT_REG_DWORD, NULL, &result, &size ))
            found = TRUE;
        RegCloseKey( hkey );
    }

    /* Default on */
    if (!found) result = TRUE;
    return result;
}

static BOOL get_no_tray_items_display(void)
{
    BOOL result;
    DWORD size = sizeof(result);

    if (!RegGetValueW( HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoTrayItemsDisplay", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return result;

    if (!RegGetValueW( HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                       L"NoTrayItemsDisplay", RRF_RT_REG_DWORD, NULL, &result, &size ))
        return result;

    return FALSE;
}

static void load_graphics_driver( const WCHAR *driver, GUID *guid )
{
    static const WCHAR device_keyW[] = L"System\\CurrentControlSet\\Control\\Video\\{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\\0000";

    WCHAR buffer[MAX_PATH], libname[32], *name, *next;
    WCHAR key[ARRAY_SIZE( device_keyW ) + 39];
    BOOL null_driver = FALSE;
    HMODULE module = 0;
    HKEY hkey;
    char error[80];

    if (!driver)
    {
        lstrcpyW( buffer, default_driver );

        /* @@ Wine registry key: HKCU\Software\Wine\Drivers */
        if (!RegOpenKeyW( HKEY_CURRENT_USER, L"Software\\Wine\\Drivers", &hkey ))
        {
            DWORD count = sizeof(buffer);
            RegQueryValueExW( hkey, L"Graphics", 0, NULL, (LPBYTE)buffer, &count );
            RegCloseKey( hkey );
        }
    }
    else lstrcpynW( buffer, driver, ARRAY_SIZE( buffer ));

    name = buffer;
    while (name)
    {
        next = wcschr( name, ',' );
        if (next) *next++ = 0;

        if (!wcscmp( name, L"null" ))
        {
            memset( guid, 0, sizeof(*guid) );
            TRACE( "display %s using null driver\n", debugstr_guid(guid) );
            wcscpy( libname, L"null" );
            null_driver = TRUE;
            break;
        }

        swprintf( libname, ARRAY_SIZE( libname ), L"wine%s.drv", name );
        if ((module = LoadLibraryW( libname )) != 0) break;
        switch (GetLastError())
        {
        case ERROR_MOD_NOT_FOUND:
            strcpy( error, "The graphics driver is missing. Check your build!" );
            break;
        case ERROR_DLL_INIT_FAILED:
            strcpy( error, "Make sure that your display server is running and that its variables are set." );
            break;
        default:
            sprintf( error, "Unknown error (%lu).", GetLastError() );
            break;
        }
        name = next;
    }

    TRACE( "display %s driver %s\n", debugstr_guid(guid), debugstr_w(libname) );

    swprintf( key, ARRAY_SIZE(key), device_keyW, guid->Data1, guid->Data2, guid->Data3,
              guid->Data4[0], guid->Data4[1], guid->Data4[2], guid->Data4[3],
              guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7] );

    if (!RegCreateKeyExW( HKEY_LOCAL_MACHINE, key, 0, NULL,
                          REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &hkey, NULL  ))
    {
        if (module || null_driver)
            RegSetValueExW( hkey, L"GraphicsDriver", 0, REG_SZ,
                            (BYTE *)libname, (lstrlenW(libname) + 1) * sizeof(WCHAR) );
        else
            RegSetValueExA( hkey, "DriverError", 0, REG_SZ, (BYTE *)error, strlen(error) + 1 );
        RegCloseKey( hkey );
    }
}

static const char *debugstr_devmodew( const DEVMODEW *devmode )
{
    char position[32] = {0};

    if (devmode->dmFields & DM_POSITION)
    {
        snprintf( position, sizeof(position), " at (%d,%d)",
                 (int)devmode->dmPosition.x, (int)devmode->dmPosition.y );
    }

    return wine_dbg_sprintf( "%ux%u %ubits %uHz rotated %u degrees%s",
                             (unsigned int)devmode->dmPelsWidth,
                             (unsigned int)devmode->dmPelsHeight,
                             (unsigned int)devmode->dmBitsPerPel,
                             (unsigned int)devmode->dmDisplayFrequency,
                             (unsigned int)devmode->dmDisplayOrientation * 90,
                             position );
}

static void initialize_display_settings( unsigned int width, unsigned int height )
{
    DISPLAY_DEVICEW device = {.cb = sizeof(DISPLAY_DEVICEW)};
    DWORD i = 0, flags = CDS_GLOBAL | CDS_UPDATEREGISTRY;
    HANDLE thread;

    /* Store current display mode in the registry */
    while (EnumDisplayDevicesW( NULL, i++, &device, 0 ))
    {
        DEVMODEW devmode = {.dmSize = sizeof(DEVMODEW)};

        if (!EnumDisplaySettingsExW( device.DeviceName, ENUM_CURRENT_SETTINGS, &devmode, 0))
        {
            ERR( "Failed to query current display settings for %s.\n", debugstr_w( device.DeviceName ) );
            continue;
        }

        TRACE( "Device %s current display mode %s.\n", debugstr_w( device.DeviceName ), debugstr_devmodew( &devmode ) );

        if (ChangeDisplaySettingsExW( device.DeviceName, &devmode, 0, flags | CDS_NORESET, 0 ))
            ERR( "Failed to initialize registry display settings for %s.\n", debugstr_w( device.DeviceName ) );
    }

    if (!using_root)
    {
        DEVMODEW devmode =
        {
            .dmSize = sizeof(DEVMODEW),
            .dmFields = DM_PELSWIDTH | DM_PELSHEIGHT,
            .dmPelsWidth = width,
            .dmPelsHeight = height,
        };

        /* in virtual desktop mode, set the primary display settings to match desktop size */
        if (ChangeDisplaySettingsExW( NULL, &devmode, 0, flags, NULL ))
            ERR( "Failed to set primary display settings.\n" );
    }

    thread = CreateThread( NULL, 0, display_settings_restorer_thread, NULL, 0, NULL );
    if (thread) CloseHandle( thread );
}

static void set_desktop_window_title( HWND hwnd, const WCHAR *name )
{
    static const WCHAR desktop_name_separatorW[] = L" - ";
    WCHAR desktop_titleW[64];
    WCHAR *window_titleW = NULL;
    int window_title_len;

    LoadStringW( NULL, IDS_DESKTOP_TITLE, desktop_titleW, ARRAY_SIZE(desktop_titleW) );

    if (!name[0] || !wcscmp( name, L"Default" ))
    {
        SetWindowTextW( hwnd, desktop_titleW );
        return;
    }

    window_title_len = (wcslen(name) + wcslen(desktop_titleW)) * sizeof(WCHAR)
                     + sizeof(desktop_name_separatorW);
    window_titleW = malloc( window_title_len );
    if (!window_titleW)
    {
        SetWindowTextW( hwnd, desktop_titleW );
        return;
    }

    lstrcpyW( window_titleW, name );
    lstrcatW( window_titleW, desktop_name_separatorW );
    lstrcatW( window_titleW, desktop_titleW );

    SetWindowTextW( hwnd, window_titleW );
    free( window_titleW );
}

static inline BOOL is_whitespace(WCHAR c)
{
    return c == ' ' || c == '\t';
}

/* Set the shell window if appropriate for the current desktop. We should set
   the shell window on the "Default" desktop on a visible window station, but
   not for other desktops. */
static void set_shell_window( HWND hwnd )
{
    HWINSTA winsta;
    USEROBJECTFLAGS flags;
    HDESK desk;
    WCHAR desk_name[MAX_PATH];

    if (!(winsta = GetProcessWindowStation()) ||
        !GetUserObjectInformationW( winsta, UOI_FLAGS, &flags, sizeof(flags), NULL ) ||
        !(flags.dwFlags & WSF_VISIBLE))
    {
        return;
    }

    if (!(desk = GetThreadDesktop( GetCurrentThreadId() )) ||
        !GetUserObjectInformationW( desk, UOI_NAME, desk_name, ARRAY_SIZE( desk_name ), NULL ) ||
        wcscmp( desk_name, L"Default" ))
    {
        return;
    }

    SetShellWindow( hwnd );
}

static HANDLE start_tabtip_process(void)
{
    static const WCHAR tabtip_started_event[] = L"TABTIP_STARTED_EVENT";
    PROCESS_INFORMATION pi;
    STARTUPINFOW si = { sizeof(si) };
    HANDLE wait_handles[2];

    if (!CreateProcessW(L"C:\\windows\\system32\\tabtip.exe", NULL,
                        NULL, NULL, TRUE, DETACHED_PROCESS, NULL, NULL, &si, &pi))
    {
        WINE_ERR("Couldn't start tabtip.exe: error %lu\n", GetLastError());
        return FALSE;
    }
    CloseHandle(pi.hThread);

    wait_handles[0] = CreateEventW(NULL, TRUE, FALSE, tabtip_started_event);
    wait_handles[1] = pi.hProcess;

    /* wait for the event to become available or the process to exit */
    if ((WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE)) == WAIT_OBJECT_0 + 1)
    {
        DWORD exit_code;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        WINE_ERR("Unexpected termination of tabtip.exe - exit code %ld\n", exit_code);
        CloseHandle(wait_handles[0]);
        return pi.hProcess;
    }

    CloseHandle(wait_handles[0]);
    return pi.hProcess;
}

static void start_xalia_process(void)
{
    PROCESS_INFORMATION pi;
    STARTUPINFOW si = { sizeof(si) };
    WCHAR use_envvar[2];
    LPWSTR path;
    LPCWSTR path_suffix = L"/../xalia/xalia.exe";
    DWORD ret, buffersize;

    /* check if xalia is enabled */
    ret = GetEnvironmentVariableW(L"PROTON_USE_XALIA", use_envvar, ARRAY_SIZE(use_envvar));
    if (!ret || (ret <= ARRAY_SIZE(use_envvar) && lstrcmpW(use_envvar, L"0") == 0))
        return;

    /* locate xalia.exe */
    ret = GetEnvironmentVariableW(L"WINEDATADIR", NULL, 0);
    if (ret == 0)
        return;

    buffersize = ret + lstrlenW(path_suffix);
    path = HeapAlloc(GetProcessHeap(), 0, buffersize * sizeof(*path));

    GetEnvironmentVariableW(L"WINEDATADIR", path, ret);
    if (!memcmp(path, L"\\??\\", 8))  path[1] = '\\';  /* change \??\ into \\?\ */
    lstrcatW(path, path_suffix);

    /* setup environment */
    SetEnvironmentVariableW(L"XALIA_WINE_SYSTEM_PROCESS", L"1");

    if (!CreateProcessW(path, NULL,
                        NULL, NULL, TRUE, DETACHED_PROCESS, NULL, NULL, &si, &pi))
    {
        WINE_ERR("Couldn't start xalia.exe: error %lu\n", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return;
}

/* main desktop management function */
void manage_desktop( WCHAR *arg )
{
    HDESK desktop = 0;
    GUID guid;
    MSG msg;
    HWND hwnd;
    unsigned int width, height;
    WCHAR *cmdline = NULL, *driver = NULL;
    WCHAR *p = arg;
    const WCHAR *name = NULL;
    BOOL enable_shell, enable_launchers, show_systray, no_tray_items;
    void (WINAPI *pShellDDEInit)( BOOL ) = NULL;
    HMODULE shell32;
    HANDLE thread;
    DWORD id;
    NTSTATUS status;
    HANDLE tabtip = NULL;

    {
        char s[1024];
        if (!__wine_get_unix_env("EXPLORER_LD_PRELOAD", s, sizeof(s)))
        {
            TRACE("EXPLORER_LD_PRELOAD %s.\n", s);
            __wine_set_unix_env("LD_PRELOAD", s);
            __wine_set_unix_env("EXPLORER_LD_PRELOAD", NULL);
        }
    }

    /* get the rest of the command line (if any) */
    while (*p && !is_whitespace(*p)) p++;
    if (*p)
    {
        *p++ = 0;
        while (*p && is_whitespace(*p)) p++;
        if (*p) cmdline = p;
    }

    /* parse the desktop option */
    /* the option is of the form /desktop=name[,widthxheight[,driver]] */
    if ((arg[0] == '=' || arg[0] == ',') && arg[1] && arg[1] != ',')
    {
        arg++;
        name = arg;
        if ((p = wcschr( arg, ',' )))
        {
            *p++ = 0;
            if ((driver = wcschr( p, ',' ))) *driver++ = 0;
        }
        if (!p || !parse_size( p, &width, &height ))
            get_default_desktop_size( name, &width, &height );
    }
    else if ((name = get_default_desktop_name()))
    {
        if (!get_default_desktop_size( name, &width, &height )) width = height = 0;
    }

    enable_shell = name ? get_default_enable_shell( name ) : FALSE;
    enable_launchers = get_default_enable_launchers();
    show_systray = get_default_show_systray( name );
    no_tray_items = get_no_tray_items_display();

    UuidCreate( &guid );
    TRACE( "display guid %s\n", debugstr_guid(&guid) );
    load_graphics_driver( driver, &guid );

    if (name && width && height)
    {
        DEVMODEW devmode = {.dmPelsWidth = width, .dmPelsHeight = height};
        /* magic: desktop "root" means use the root window */
        if ((using_root = !wcsicmp( name, L"root" ))) desktop = CreateDesktopW( name, NULL, NULL, DF_WINE_ROOT_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
        else desktop = CreateDesktopW( name, NULL, &devmode, DF_WINE_VIRTUAL_DESKTOP, DESKTOP_ALL_ACCESS, NULL );
        if (!desktop)
        {
            ERR( "failed to create desktop %s error %ld\n", debugstr_w(name), GetLastError() );
            ExitProcess( 1 );
        }
        SetThreadDesktop( desktop );
    }
#if defined(__ANDROID__) || defined(__aarch64__)
    else
    {
        int wine_no_duplicate_explorer = getenv("WINE_NO_DUPLICATE_EXPLORER") && atoi(getenv("WINE_NO_DUPLICATE_EXPLORER"));
        if (wine_no_duplicate_explorer == 1)
        {
            ExitProcess( 0 );
        }
    }
#endif

    /* the desktop process should always have an admin token */
    status = NtSetInformationProcess( GetCurrentProcess(), ProcessWineGrantAdminToken, NULL, 0 );
    if (status) WARN( "couldn't set admin token for desktop, error %08lx\n", status );

    /* create the desktop window */
    hwnd = CreateWindowExW( 0, DESKTOP_CLASS_ATOM, NULL,
                            WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0, 0, 0, 0, 0, 0, &guid );

    if (hwnd)
    {
        /* create the HWND_MESSAGE parent */
        CreateWindowExW( 0, L"Message", NULL, WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                         0, 0, 100, 100, 0, 0, 0, NULL );

        desktop_orig_wndproc = (WNDPROC)SetWindowLongPtrW( hwnd, GWLP_WNDPROC,
            (LONG_PTR)desktop_wnd_proc );
        SendMessageW( hwnd, WM_SETICON, ICON_BIG, (LPARAM)LoadIconW( 0, MAKEINTRESOURCEW(OIC_WINLOGO)));
        if (name) set_desktop_window_title( hwnd, name );
        SetWindowPos( hwnd, 0, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                      GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                      SWP_SHOWWINDOW );
        thread = CreateThread( NULL, 0, clipboard_thread, NULL, 0, &id );
        if (thread) CloseHandle( thread );
        SystemParametersInfoW( SPI_SETDESKWALLPAPER, 0, NULL, FALSE );
        ClipCursor( NULL );
        initialize_display_settings( width, height );
        initialize_appbar();

        initialize_systray( using_root, enable_shell, show_systray, no_tray_items );
        if (!using_root && enable_launchers) initialize_launchers( hwnd );

        if ((shell32 = LoadLibraryW( L"shell32.dll" )) &&
            (pShellDDEInit = (void *)GetProcAddress( shell32, (LPCSTR)188)))
        {
            pShellDDEInit( TRUE );
        }
    }

    /* if we have a command line, execute it */
    if (cmdline)
    {
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;

        memset( &si, 0, sizeof(si) );
        si.cb = sizeof(si);
        TRACE( "starting %s\n", debugstr_w(cmdline) );
        if (CreateProcessW( NULL, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi ))
        {
            CloseHandle( pi.hThread );
            CloseHandle( pi.hProcess );
        }
    }

    desktopshellbrowserwindow_init();
    shellwindows_init();

    /* Ideally we would set the window of an IShellView here, but we never
       actually create one, so the desktop window itself will have to do. */
    set_shell_window( hwnd );

    /* run the desktop message loop */
    if (hwnd)
    {
        /* FIXME: hack, run tabtip.exe on startup. */
        tabtip = start_tabtip_process();

        start_xalia_process();

        TRACE( "desktop message loop starting on hwnd %p\n", hwnd );
        while (GetMessageW( &msg, 0, 0, 0 )) DispatchMessageW( &msg );
        TRACE( "desktop message loop exiting for hwnd %p\n", hwnd );
    }

    if (pShellDDEInit) pShellDDEInit( FALSE );

    if (tabtip)
    {
        TerminateProcess( tabtip, 0 );
        WaitForSingleObject( tabtip, INFINITE );
        CloseHandle( tabtip );
    }

    ExitProcess( 0 );
}

/* IShellWindows implementation */
static HRESULT WINAPI shellwindows_QueryInterface(IShellWindows *iface, REFIID riid, void **ppvObject)
{
    struct shellwindows *This = impl_from_IShellWindows(iface);

    TRACE("%s %p\n", debugstr_guid(riid), ppvObject);

    if (IsEqualGUID(riid, &IID_IShellWindows) ||
        IsEqualGUID(riid, &IID_IDispatch) ||
        IsEqualGUID(riid, &IID_IUnknown))
    {
        *ppvObject = &This->IShellWindows_iface;
    }
    else
    {
        WARN("Unsupported interface %s\n", debugstr_guid(riid));
        *ppvObject = NULL;
    }

    if (*ppvObject)
    {
        IUnknown_AddRef((IUnknown*)*ppvObject);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static ULONG WINAPI shellwindows_AddRef(IShellWindows *iface)
{
    return 2;
}

static ULONG WINAPI shellwindows_Release(IShellWindows *iface)
{
    return 1;
}

static HRESULT WINAPI shellwindows_GetTypeInfoCount(IShellWindows *iface, UINT *pctinfo)
{
    TRACE("%p\n", pctinfo);
    *pctinfo = 1;
    return S_OK;
}

static HRESULT WINAPI shellwindows_GetTypeInfo(IShellWindows *iface,
        UINT iTInfo, LCID lcid, ITypeInfo **ppTInfo)
{
    TRACE("%d %ld %p\n", iTInfo, lcid, ppTInfo);
    return get_typeinfo(IShellWindows_tid, ppTInfo);
}

static HRESULT WINAPI shellwindows_GetIDsOfNames(IShellWindows *iface,
        REFIID riid, LPOLESTR *rgszNames, UINT cNames, LCID lcid,
        DISPID *rgDispId)
{
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("%s %p %d %ld %p\n", debugstr_guid(riid), rgszNames, cNames,
          lcid, rgDispId);

    if (!rgszNames || cNames == 0 || !rgDispId)
        return E_INVALIDARG;

    hr = get_typeinfo(IShellWindows_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_GetIDsOfNames(typeinfo, rgszNames, cNames, rgDispId);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

static HRESULT WINAPI shellwindows_Invoke(IShellWindows *iface,
        DISPID dispIdMember, REFIID riid, LCID lcid, WORD wFlags,
        DISPPARAMS *pDispParams, VARIANT *pVarResult,
        EXCEPINFO *pExcepInfo, UINT *puArgErr)
{
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("%ld %s %ld %08x %p %p %p %p\n", dispIdMember, debugstr_guid(riid),
            lcid, wFlags, pDispParams, pVarResult, pExcepInfo, puArgErr);

    hr = get_typeinfo(IShellWindows_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_Invoke(typeinfo, iface, dispIdMember, wFlags,
                pDispParams, pVarResult, pExcepInfo, puArgErr);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

static HRESULT WINAPI shellwindows_get_Count(IShellWindows *iface, LONG *count)
{
    FIXME("%p\n", count);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_Item(IShellWindows *iface, VARIANT index,
    IDispatch **folder)
{
    FIXME("%s %p\n", debugstr_variant(&index), folder);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows__NewEnum(IShellWindows *iface, IUnknown **ppunk)
{
    FIXME("%p\n", ppunk);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_Register(IShellWindows *iface,
        IDispatch *disp, LONG hwnd, int class, LONG *cookie)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    struct window *window;

    TRACE("iface %p, disp %p, hwnd %#lx, class %u, cookie %p.\n", iface, disp, hwnd, class, cookie);

    if (!hwnd)
        return E_POINTER;

    if (disp)
        FIXME("Ignoring IDispatch %p.\n", disp);

    EnterCriticalSection(&sw->cs);

    if (!array_reserve((void **)&sw->windows, &sw->max, sw->count + 1, sizeof(*sw->windows)))
    {
        LeaveCriticalSection(&sw->cs);
        return E_OUTOFMEMORY;
    }

    window = &sw->windows[sw->count++];
    window->hwnd = hwnd;
    window->class = class;
    *cookie = window->cookie = ++cookie_counter;
    window->pidl = NULL;

    LeaveCriticalSection(&sw->cs);
    return S_OK;
}

static HRESULT WINAPI shellwindows_RegisterPending(IShellWindows *iface,
    LONG threadid, VARIANT *loc, VARIANT *root, int class, LONG *cookie)
{
    FIXME("0x%lx %s %s 0x%x %p\n", threadid, debugstr_variant(loc), debugstr_variant(root),
            class, cookie);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_Revoke(IShellWindows *iface, LONG cookie)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    unsigned int i;

    TRACE("iface %p, cookie %lu.\n", iface, cookie);

    EnterCriticalSection(&sw->cs);

    for (i = 0; i < sw->count; ++i)
    {
        if (sw->windows[i].cookie == cookie)
        {
            --sw->count;
            memmove(&sw->windows[i], &sw->windows[i + 1], (sw->count - i) * sizeof(*sw->windows));
            LeaveCriticalSection(&sw->cs);
            return S_OK;
        }
    }

    LeaveCriticalSection(&sw->cs);
    return S_FALSE;
}

static HRESULT WINAPI shellwindows_OnNavigate(IShellWindows *iface, LONG cookie, VARIANT *location)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    unsigned int i;

    TRACE("iface %p, cookie %lu, location %s.\n", iface, cookie, debugstr_variant(location));

    if (V_VT(location) != (VT_ARRAY | VT_UI1))
    {
        FIXME("Unexpected variant type %s.\n", debugstr_vt(V_VT(location)));
        return E_NOTIMPL;
    }

    EnterCriticalSection(&sw->cs);

    for (i = 0; i < sw->count; ++i)
    {
        if (sw->windows[i].cookie == cookie)
        {
            size_t len = V_ARRAY(location)->rgsabound[0].cElements;
            if (!(sw->windows[i].pidl = realloc(sw->windows[i].pidl, len)))
            {
                LeaveCriticalSection(&sw->cs);
                return E_OUTOFMEMORY;
            }
            memcpy(sw->windows[i].pidl, V_ARRAY(location)->pvData, len);

            LeaveCriticalSection(&sw->cs);
            return S_OK;
        }
    }

    LeaveCriticalSection(&sw->cs);
    return E_INVALIDARG;
}

static HRESULT WINAPI shellwindows_OnActivated(IShellWindows *iface, LONG cookie, VARIANT_BOOL active)
{
    FIXME("0x%lx 0x%x\n", cookie, active);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_FindWindowSW(IShellWindows *iface, VARIANT *location,
        VARIANT *root, int class, LONG *hwnd, int options, IDispatch **disp)
{
    struct shellwindows *sw = impl_from_IShellWindows(iface);
    unsigned int i;

    TRACE("iface %p, location %p, root %p, class %#x, hwnd %p, options %#x, disp %p.\n",
            iface, location, root, class, hwnd, options, disp);

    if (class == SWC_DESKTOP)
    {
        *hwnd = (LONG)(LONG_PTR)GetDesktopWindow();
        if (options & SWFO_NEEDDISPATCH)
        {
            *disp = (IDispatch *)&desktopshellbrowserwindow.IWebBrowser2_iface;
            IDispatch_AddRef(*disp);
        }
        return S_OK;
    }

    if (options)
        FIXME("Ignoring options %#x.\n", options);

    if (V_VT(location) != (VT_ARRAY | VT_UI1))
    {
        FIXME("Unexpected variant type %s.\n", debugstr_vt(V_VT(location)));
        return E_NOTIMPL;
    }

    EnterCriticalSection(&sw->cs);

    for (i = 0; i < sw->count; ++i)
    {
        if (sw->windows[i].class == class && ILIsEqual(V_ARRAY(location)->pvData, sw->windows[i].pidl))
        {
            *hwnd = sw->windows[i].hwnd;
            LeaveCriticalSection(&sw->cs);
            return S_OK;
        }
    }

    LeaveCriticalSection(&sw->cs);
    return S_FALSE;
}

static HRESULT WINAPI shellwindows_OnCreated(IShellWindows *iface, LONG cookie, IUnknown *punk)
{
    FIXME("0x%lx %p\n", cookie, punk);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellwindows_ProcessAttachDetach(IShellWindows *iface, VARIANT_BOOL attach)
{
    FIXME("0x%x\n", attach);
    return E_NOTIMPL;
}

static const IShellWindowsVtbl shellwindowsvtbl =
{
    shellwindows_QueryInterface,
    shellwindows_AddRef,
    shellwindows_Release,
    shellwindows_GetTypeInfoCount,
    shellwindows_GetTypeInfo,
    shellwindows_GetIDsOfNames,
    shellwindows_Invoke,
    shellwindows_get_Count,
    shellwindows_Item,
    shellwindows__NewEnum,
    shellwindows_Register,
    shellwindows_RegisterPending,
    shellwindows_Revoke,
    shellwindows_OnNavigate,
    shellwindows_OnActivated,
    shellwindows_FindWindowSW,
    shellwindows_OnCreated,
    shellwindows_ProcessAttachDetach
};

struct shellwindows_classfactory
{
    IClassFactory IClassFactory_iface;
    DWORD classreg;
};

static inline struct shellwindows_classfactory *impl_from_IClassFactory(IClassFactory *iface)
{
    return CONTAINING_RECORD(iface, struct shellwindows_classfactory, IClassFactory_iface);
}

static HRESULT WINAPI swclassfactory_QueryInterface(IClassFactory *iface, REFIID riid, void **ppvObject)
{
    struct shellwindows_classfactory *This = impl_from_IClassFactory(iface);

    TRACE("%s %p\n", debugstr_guid(riid), ppvObject);

    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IClassFactory))
    {
        *ppvObject = &This->IClassFactory_iface;
    }
    else
    {
        WARN("Unsupported interface %s\n", debugstr_guid(riid));
        *ppvObject = NULL;
    }

    if (*ppvObject)
    {
        IUnknown_AddRef((IUnknown*)*ppvObject);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static ULONG WINAPI swclassfactory_AddRef(IClassFactory *iface)
{
    return 2;
}

static ULONG WINAPI swclassfactory_Release(IClassFactory *iface)
{
    return 1;
}

static HRESULT WINAPI swclassfactory_CreateInstance(IClassFactory *iface,
    IUnknown *pUnkOuter, REFIID riid, void **ppvObject)
{
    TRACE("%p %s %p\n", pUnkOuter, debugstr_guid(riid), ppvObject);
    return IShellWindows_QueryInterface(&shellwindows.IShellWindows_iface, riid, ppvObject);
}

static HRESULT WINAPI swclassfactory_LockServer(IClassFactory *iface, BOOL lock)
{
    TRACE("%u\n", lock);
    return E_NOTIMPL;
}

static const IClassFactoryVtbl swclassfactoryvtbl =
{
    swclassfactory_QueryInterface,
    swclassfactory_AddRef,
    swclassfactory_Release,
    swclassfactory_CreateInstance,
    swclassfactory_LockServer
};

static struct shellwindows_classfactory shellwindows_classfactory = { { &swclassfactoryvtbl } };

static HRESULT WINAPI webbrowser_QueryInterface(IWebBrowser2 *iface, REFIID riid, void **ppv)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);

    *ppv = NULL;

    if (IsEqualGUID(&IID_IWebBrowser2, riid) ||
        IsEqualGUID(&IID_IWebBrowserApp, riid) ||
        IsEqualGUID(&IID_IWebBrowser, riid) ||
        IsEqualGUID(&IID_IDispatch, riid) ||
        IsEqualGUID(&IID_IUnknown, riid))
    {
        *ppv = &This->IWebBrowser2_iface;
    }
    else if (IsEqualGUID(&IID_IServiceProvider, riid))
    {
        *ppv = &This->IServiceProvider_iface;
    }

    if (*ppv)
    {
        IUnknown_AddRef((IUnknown*)*ppv);
        return S_OK;
    }

    FIXME("(%p)->(%s %p) interface not supported\n", This, debugstr_guid(riid), ppv);
    return E_NOINTERFACE;
}

static ULONG WINAPI webbrowser_AddRef(IWebBrowser2 *iface)
{
    return 2;
}

static ULONG WINAPI webbrowser_Release(IWebBrowser2 *iface)
{
    return 1;
}

/* IDispatch methods */
static HRESULT WINAPI webbrowser_GetTypeInfoCount(IWebBrowser2 *iface, UINT *pctinfo)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    TRACE("(%p)->(%p)\n", This, pctinfo);
    *pctinfo = 1;
    return S_OK;
}

static HRESULT WINAPI webbrowser_GetTypeInfo(IWebBrowser2 *iface, UINT iTInfo, LCID lcid,
                                     LPTYPEINFO *ppTInfo)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    TRACE("(%p)->(%d %ld %p)\n", This, iTInfo, lcid, ppTInfo);
    return get_typeinfo(IWebBrowser2_tid, ppTInfo);
}

static HRESULT WINAPI webbrowser_GetIDsOfNames(IWebBrowser2 *iface, REFIID riid,
                                       LPOLESTR *rgszNames, UINT cNames,
                                       LCID lcid, DISPID *rgDispId)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("(%p)->(%s %p %d %ld %p)\n", This, debugstr_guid(riid), rgszNames, cNames,
          lcid, rgDispId);

    if(!rgszNames || cNames == 0 || !rgDispId)
        return E_INVALIDARG;

    hr = get_typeinfo(IWebBrowser2_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_GetIDsOfNames(typeinfo, rgszNames, cNames, rgDispId);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

static HRESULT WINAPI webbrowser_Invoke(IWebBrowser2 *iface, DISPID dispIdMember,
                                REFIID riid, LCID lcid, WORD wFlags,
                                DISPPARAMS *pDispParams, VARIANT *pVarResult,
                                EXCEPINFO *pExcepInfo, UINT *puArgErr)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    ITypeInfo *typeinfo;
    HRESULT hr;

    TRACE("(%p)->(%ld %s %ld %08x %p %p %p %p)\n", This, dispIdMember, debugstr_guid(riid),
            lcid, wFlags, pDispParams, pVarResult, pExcepInfo, puArgErr);

    hr = get_typeinfo(IWebBrowser2_tid, &typeinfo);
    if (SUCCEEDED(hr))
    {
        hr = ITypeInfo_Invoke(typeinfo, &This->IWebBrowser2_iface, dispIdMember, wFlags,
                pDispParams, pVarResult, pExcepInfo, puArgErr);
        ITypeInfo_Release(typeinfo);
    }

    return hr;
}

/* IWebBrowser methods */
static HRESULT WINAPI webbrowser_GoBack(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GoForward(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GoHome(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GoSearch(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Navigate(IWebBrowser2 *iface, BSTR szUrl,
                                  VARIANT *Flags, VARIANT *TargetFrameName,
                                  VARIANT *PostData, VARIANT *Headers)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s %s %s %s): stub\n", This, debugstr_w(szUrl), debugstr_variant(Flags),
          debugstr_variant(TargetFrameName), debugstr_variant(PostData),
          debugstr_variant(Headers));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Refresh(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Refresh2(IWebBrowser2 *iface, VARIANT *Level)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s): stub\n", This, debugstr_variant(Level));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Stop(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p): stub\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Application(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);

    TRACE("(%p)->(%p)\n", This, ppDisp);

    *ppDisp = (IDispatch*)iface;
    IDispatch_AddRef(*ppDisp);

    return S_OK;
}

static HRESULT WINAPI webbrowser_get_Parent(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, ppDisp);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Container(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, ppDisp);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Document(IWebBrowser2 *iface, IDispatch **ppDisp)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, ppDisp);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_TopLevelContainer(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Type(IWebBrowser2 *iface, BSTR *Type)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Type);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Left(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Left(IWebBrowser2 *iface, LONG Left)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Left);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Top(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Top(IWebBrowser2 *iface, LONG Top)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Top);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Width(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Width(IWebBrowser2 *iface, LONG Width)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Width);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Height(IWebBrowser2 *iface, LONG *pl)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pl);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Height(IWebBrowser2 *iface, LONG Height)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%ld)\n", This, Height);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_LocationName(IWebBrowser2 *iface, BSTR *LocationName)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, LocationName);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_LocationURL(IWebBrowser2 *iface, BSTR *LocationURL)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, LocationURL);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Busy(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Quit(IWebBrowser2 *iface)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)\n", This);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_ClientToWindow(IWebBrowser2 *iface, int *pcx, int *pcy)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p %p)\n", This, pcx, pcy);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_PutProperty(IWebBrowser2 *iface, BSTR szProperty, VARIANT vtValue)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s)\n", This, debugstr_w(szProperty), debugstr_variant(&vtValue));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_GetProperty(IWebBrowser2 *iface, BSTR szProperty, VARIANT *pvtValue)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s)\n", This, debugstr_w(szProperty), debugstr_variant(pvtValue));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Name(IWebBrowser2 *iface, BSTR *Name)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Name);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_HWND(IWebBrowser2 *iface, SHANDLE_PTR *pHWND)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pHWND);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_FullName(IWebBrowser2 *iface, BSTR *FullName)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, FullName);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Path(IWebBrowser2 *iface, BSTR *Path)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Path);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Visible(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Visible(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_StatusBar(IWebBrowser2 *iface, VARIANT_BOOL *pBool)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pBool);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_StatusBar(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_StatusText(IWebBrowser2 *iface, BSTR *StatusText)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, StatusText);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_StatusText(IWebBrowser2 *iface, BSTR StatusText)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s)\n", This, debugstr_w(StatusText));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_ToolBar(IWebBrowser2 *iface, int *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_ToolBar(IWebBrowser2 *iface, int Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_MenuBar(IWebBrowser2 *iface, VARIANT_BOOL *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_MenuBar(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_FullScreen(IWebBrowser2 *iface, VARIANT_BOOL *pbFullScreen)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbFullScreen);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_FullScreen(IWebBrowser2 *iface, VARIANT_BOOL bFullScreen)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bFullScreen);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_Navigate2(IWebBrowser2 *iface, VARIANT *URL, VARIANT *Flags,
        VARIANT *TargetFrameName, VARIANT *PostData, VARIANT *Headers)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s %s %s %s)\n", This, debugstr_variant(URL), debugstr_variant(Flags),
          debugstr_variant(TargetFrameName), debugstr_variant(PostData), debugstr_variant(Headers));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_QueryStatusWB(IWebBrowser2 *iface, OLECMDID cmdID, OLECMDF *pcmdf)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%d %p)\n", This, cmdID, pcmdf);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_ExecWB(IWebBrowser2 *iface, OLECMDID cmdID,
        OLECMDEXECOPT cmdexecopt, VARIANT *pvaIn, VARIANT *pvaOut)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%d %d %s %p)\n", This, cmdID, cmdexecopt, debugstr_variant(pvaIn), pvaOut);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_ShowBrowserBar(IWebBrowser2 *iface, VARIANT *pvaClsid,
        VARIANT *pvarShow, VARIANT *pvarSize)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%s %s %s)\n", This, debugstr_variant(pvaClsid), debugstr_variant(pvarShow),
          debugstr_variant(pvarSize));
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_ReadyState(IWebBrowser2 *iface, READYSTATE *lpReadyState)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, lpReadyState);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Offline(IWebBrowser2 *iface, VARIANT_BOOL *pbOffline)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbOffline);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Offline(IWebBrowser2 *iface, VARIANT_BOOL bOffline)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bOffline);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Silent(IWebBrowser2 *iface, VARIANT_BOOL *pbSilent)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbSilent);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Silent(IWebBrowser2 *iface, VARIANT_BOOL bSilent)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bSilent);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_RegisterAsBrowser(IWebBrowser2 *iface,
        VARIANT_BOOL *pbRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_RegisterAsBrowser(IWebBrowser2 *iface,
        VARIANT_BOOL bRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_RegisterAsDropTarget(IWebBrowser2 *iface,
        VARIANT_BOOL *pbRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_RegisterAsDropTarget(IWebBrowser2 *iface,
        VARIANT_BOOL bRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, bRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_TheaterMode(IWebBrowser2 *iface, VARIANT_BOOL *pbRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, pbRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_TheaterMode(IWebBrowser2 *iface, VARIANT_BOOL bRegister)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    TRACE("(%p)->(%x)\n", This, bRegister);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_AddressBar(IWebBrowser2 *iface, VARIANT_BOOL *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_AddressBar(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_get_Resizable(IWebBrowser2 *iface, VARIANT_BOOL *Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%p)\n", This, Value);
    return E_NOTIMPL;
}

static HRESULT WINAPI webbrowser_put_Resizable(IWebBrowser2 *iface, VARIANT_BOOL Value)
{
    struct shellbrowserwindow *This = impl_from_IWebBrowser2(iface);
    FIXME("(%p)->(%x)\n", This, Value);
    return E_NOTIMPL;
}

static const IWebBrowser2Vtbl webbrowser2vtbl =
{
    webbrowser_QueryInterface,
    webbrowser_AddRef,
    webbrowser_Release,
    webbrowser_GetTypeInfoCount,
    webbrowser_GetTypeInfo,
    webbrowser_GetIDsOfNames,
    webbrowser_Invoke,
    webbrowser_GoBack,
    webbrowser_GoForward,
    webbrowser_GoHome,
    webbrowser_GoSearch,
    webbrowser_Navigate,
    webbrowser_Refresh,
    webbrowser_Refresh2,
    webbrowser_Stop,
    webbrowser_get_Application,
    webbrowser_get_Parent,
    webbrowser_get_Container,
    webbrowser_get_Document,
    webbrowser_get_TopLevelContainer,
    webbrowser_get_Type,
    webbrowser_get_Left,
    webbrowser_put_Left,
    webbrowser_get_Top,
    webbrowser_put_Top,
    webbrowser_get_Width,
    webbrowser_put_Width,
    webbrowser_get_Height,
    webbrowser_put_Height,
    webbrowser_get_LocationName,
    webbrowser_get_LocationURL,
    webbrowser_get_Busy,
    webbrowser_Quit,
    webbrowser_ClientToWindow,
    webbrowser_PutProperty,
    webbrowser_GetProperty,
    webbrowser_get_Name,
    webbrowser_get_HWND,
    webbrowser_get_FullName,
    webbrowser_get_Path,
    webbrowser_get_Visible,
    webbrowser_put_Visible,
    webbrowser_get_StatusBar,
    webbrowser_put_StatusBar,
    webbrowser_get_StatusText,
    webbrowser_put_StatusText,
    webbrowser_get_ToolBar,
    webbrowser_put_ToolBar,
    webbrowser_get_MenuBar,
    webbrowser_put_MenuBar,
    webbrowser_get_FullScreen,
    webbrowser_put_FullScreen,
    webbrowser_Navigate2,
    webbrowser_QueryStatusWB,
    webbrowser_ExecWB,
    webbrowser_ShowBrowserBar,
    webbrowser_get_ReadyState,
    webbrowser_get_Offline,
    webbrowser_put_Offline,
    webbrowser_get_Silent,
    webbrowser_put_Silent,
    webbrowser_get_RegisterAsBrowser,
    webbrowser_put_RegisterAsBrowser,
    webbrowser_get_RegisterAsDropTarget,
    webbrowser_put_RegisterAsDropTarget,
    webbrowser_get_TheaterMode,
    webbrowser_put_TheaterMode,
    webbrowser_get_AddressBar,
    webbrowser_put_AddressBar,
    webbrowser_get_Resizable,
    webbrowser_put_Resizable
};

static HRESULT WINAPI serviceprovider_QueryInterface(IServiceProvider *iface, REFIID riid, void **ppv)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);
    return IWebBrowser2_QueryInterface(&This->IWebBrowser2_iface, riid, ppv);
}

static ULONG WINAPI serviceprovider_AddRef(IServiceProvider *iface)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);
    return IWebBrowser2_AddRef(&This->IWebBrowser2_iface);
}

static ULONG WINAPI serviceprovider_Release(IServiceProvider *iface)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);
    return IWebBrowser2_Release(&This->IWebBrowser2_iface);
}

static HRESULT WINAPI serviceprovider_QueryService(IServiceProvider *iface, REFGUID service,
    REFIID riid, void **ppv)
{
    struct shellbrowserwindow *This = impl_from_IServiceProvider(iface);

    TRACE("%s %s %p\n", debugstr_guid(service), debugstr_guid(riid), ppv);

    if (IsEqualGUID(service, &SID_STopLevelBrowser))
        return IShellBrowser_QueryInterface(&This->IShellBrowser_iface, riid, ppv);

    WARN("unknown service id %s\n", debugstr_guid(service));
    return E_NOTIMPL;
}

static const IServiceProviderVtbl serviceprovidervtbl =
{
    serviceprovider_QueryInterface,
    serviceprovider_AddRef,
    serviceprovider_Release,
    serviceprovider_QueryService
};

/* IShellBrowser */
static HRESULT WINAPI shellbrowser_QueryInterface(IShellBrowser *iface, REFIID riid, void **ppv)
{
    TRACE("%s %p\n", debugstr_guid(riid), ppv);

    *ppv = NULL;

    if (IsEqualGUID(&IID_IShellBrowser, riid) ||
        IsEqualGUID(&IID_IOleWindow, riid) ||
        IsEqualGUID(&IID_IUnknown, riid))
    {
        *ppv = iface;
    }

    if (*ppv)
    {
        IUnknown_AddRef((IUnknown*)*ppv);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static ULONG WINAPI shellbrowser_AddRef(IShellBrowser *iface)
{
    struct shellbrowserwindow *This = impl_from_IShellBrowser(iface);
    return IWebBrowser2_AddRef(&This->IWebBrowser2_iface);
}

static ULONG WINAPI shellbrowser_Release(IShellBrowser *iface)
{
    struct shellbrowserwindow *This = impl_from_IShellBrowser(iface);
    return IWebBrowser2_Release(&This->IWebBrowser2_iface);
}

static HRESULT WINAPI shellbrowser_GetWindow(IShellBrowser *iface, HWND *phwnd)
{
    FIXME("%p\n", phwnd);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_ContextSensitiveHelp(IShellBrowser *iface, BOOL mode)
{
    FIXME("%d\n", mode);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_InsertMenusSB(IShellBrowser *iface, HMENU hmenuShared,
    OLEMENUGROUPWIDTHS *menuwidths)
{
    FIXME("%p %p\n", hmenuShared, menuwidths);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SetMenuSB(IShellBrowser *iface, HMENU hmenuShared,
    HOLEMENU holemenuReserved, HWND hwndActiveObject)
{
    FIXME("%p %p %p\n", hmenuShared, holemenuReserved, hwndActiveObject);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_RemoveMenusSB(IShellBrowser *iface, HMENU hmenuShared)
{
    FIXME("%p\n", hmenuShared);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SetStatusTextSB(IShellBrowser *iface, LPCOLESTR text)
{
    FIXME("%s\n", debugstr_w(text));
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_EnableModelessSB(IShellBrowser *iface, BOOL enable)
{
    FIXME("%d\n", enable);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_TranslateAcceleratorSB(IShellBrowser *iface, MSG *pmsg, WORD wID)
{
    FIXME("%p 0x%x\n", pmsg, wID);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_BrowseObject(IShellBrowser *iface, LPCITEMIDLIST pidl, UINT flags)
{
    FIXME("%p %x\n", pidl, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_GetViewStateStream(IShellBrowser *iface, DWORD mode, IStream **stream)
{
    FIXME("0x%lx %p\n", mode, stream);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_GetControlWindow(IShellBrowser *iface, UINT id, HWND *phwnd)
{
    FIXME("%d %p\n", id, phwnd);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SendControlMsg(IShellBrowser *iface, UINT id, UINT uMsg,
    WPARAM wParam, LPARAM lParam, LRESULT *pret)
{
    FIXME("%d %d %Ix %Ix %p\n", id, uMsg, wParam, lParam, pret);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_QueryActiveShellView(IShellBrowser *iface, IShellView **view)
{
    TRACE("%p\n", view);

    *view = desktopshellbrowserwindow.view;
    IShellView_AddRef(*view);
    return S_OK;
}

static HRESULT WINAPI shellbrowser_OnViewWindowActive(IShellBrowser *iface, IShellView *view)
{
    FIXME("%p\n", view);
    return E_NOTIMPL;
}

static HRESULT WINAPI shellbrowser_SetToolbarItems(IShellBrowser *iface, LPTBBUTTONSB buttons,
    UINT count, UINT flags)
{
    FIXME("%p %d 0x%x\n", buttons, count, flags);
    return E_NOTIMPL;
}

static const IShellBrowserVtbl shellbrowservtbl = {
    shellbrowser_QueryInterface,
    shellbrowser_AddRef,
    shellbrowser_Release,
    shellbrowser_GetWindow,
    shellbrowser_ContextSensitiveHelp,
    shellbrowser_InsertMenusSB,
    shellbrowser_SetMenuSB,
    shellbrowser_RemoveMenusSB,
    shellbrowser_SetStatusTextSB,
    shellbrowser_EnableModelessSB,
    shellbrowser_TranslateAcceleratorSB,
    shellbrowser_BrowseObject,
    shellbrowser_GetViewStateStream,
    shellbrowser_GetControlWindow,
    shellbrowser_SendControlMsg,
    shellbrowser_QueryActiveShellView,
    shellbrowser_OnViewWindowActive,
    shellbrowser_SetToolbarItems
};

static void desktopshellbrowserwindow_init(void)
{
    IShellFolder *folder;

    desktopshellbrowserwindow.IWebBrowser2_iface.lpVtbl = &webbrowser2vtbl;
    desktopshellbrowserwindow.IServiceProvider_iface.lpVtbl = &serviceprovidervtbl;
    desktopshellbrowserwindow.IShellBrowser_iface.lpVtbl = &shellbrowservtbl;

    if (FAILED(SHGetDesktopFolder(&folder)))
        return;

    IShellFolder_CreateViewObject(folder, NULL, &IID_IShellView, (void**)&desktopshellbrowserwindow.view);
}

static void shellwindows_init(void)
{
    HRESULT hr;

    CoInitialize(NULL);

    shellwindows.IShellWindows_iface.lpVtbl = &shellwindowsvtbl;
    InitializeCriticalSectionEx(&shellwindows.cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    shellwindows.cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": shellwindows.cs");

    hr = CoRegisterClassObject(&CLSID_ShellWindows,
        (IUnknown*)&shellwindows_classfactory.IClassFactory_iface,
        CLSCTX_LOCAL_SERVER,
        REGCLS_MULTIPLEUSE,
        &shellwindows_classfactory.classreg);

    if (FAILED(hr))
        WARN("Failed to register ShellWindows object: %08lx\n", hr);
}
