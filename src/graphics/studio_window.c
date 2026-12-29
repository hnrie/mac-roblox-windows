#include "functions.h"
#include "mac_libraries.h"
#include "studio.h"

#define WM_STUDIO_FRAME (WM_APP + 6)
#define WM_STUDIO_HIDE (WM_APP + 7)
#define WM_STUDIO_ATTACH (WM_APP + 8)
#define WM_STUDIO_RESIZE (WM_APP + 9)
#define WM_STUDIO_RELEASE (WM_APP + 10)

typedef struct {
    double x, y, w, h;
} Rect;

typedef struct {
    uint64_t guest, style;
    uint32_t number;
    int x, y, width, height, main;
    RECT destination;
    const void *pixels;
    int pixel_width, pixel_height, stride;
    wchar_t title[256];
} Frame;

typedef struct StudioWindow {
    struct StudioWindow *next;
    HWND window;
    uint64_t guest;
    uint32_t number;
    int main, sizing, x, y, width, height;
    HDC backing;
    HBITMAP bitmap;
    HGDIOBJ original;
} StudioWindow;

typedef struct Viewport {
    struct Viewport *next;
    HWND window;
    HDC dc;
    uint32_t number, surface;
    int references;
} Viewport;

static HWND g_receiver;
static StudioWindow *g_windows, *g_primary;
static Viewport *g_viewports;

static void position_viewport(Viewport *viewport) {
    StudioWindow *parent = g_windows;
    while (parent && parent->number != viewport->number) {
        parent = parent->next;
    }
    HWND host = parent ? parent->window : g_receiver;
    RECT bounds = surface_bounds(viewport->surface);
    if (GetParent(viewport->window) != host) {
        SetParent(viewport->window, host);
    }
    SetWindowPos(viewport->window, HWND_BOTTOM, bounds.left, bounds.top, bounds.right - bounds.left,
                 bounds.bottom - bounds.top, SWP_NOACTIVATE | (parent ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

static HDC open_viewport(uint32_t number, uint32_t surface, int format) {
    for (Viewport *item = g_viewports; item; item = item->next) {
        if (item->number == number && item->surface == surface) {
            item->references++;
            return item->dc;
        }
    }
    HWND window = CreateWindowW(L"macload", L"", WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, 1, 1, g_receiver, NULL,
                                GetModuleHandleW(NULL), NULL);
    HDC dc = window ? GetDC(window) : NULL;
    PIXELFORMATDESCRIPTOR info = {sizeof info, 1};
    if (!dc || !DescribePixelFormat(dc, format, sizeof info, &info) || !SetPixelFormat(dc, format, &info)) {
        LOG_ERROR("studio: cannot create the OpenGL viewport (%lu)", GetLastError());
        if (window) {
            DestroyWindow(window);
        }
        return NULL;
    }
    Viewport *item = allocate(1, sizeof *item);
    *item = (Viewport){g_viewports, window, dc, number, surface, 1};
    g_viewports = item;
    position_viewport(item);
    return dc;
}

HDC attach_studio_viewport(uint32_t number, uint32_t surface, int pixel_format) {
    g_receiver = studio_host();
    return (HDC)SendMessageW(g_receiver, WM_STUDIO_ATTACH, (uint64_t)number << 32 | surface, pixel_format);
}

void resize_studio_viewport(uint32_t surface_id) {
    if (g_receiver) {
        SendMessageW(g_receiver, WM_STUDIO_RESIZE, surface_id, 0);
    }
}

void release_studio_viewport(HDC dc) {
    SendMessageW(g_receiver, WM_STUDIO_RELEASE, (WPARAM)dc, 0);
}

static StudioWindow *find_window(uint64_t guest) {
    for (StudioWindow *item = g_windows; item; item = item->next) {
        if (item->guest == guest) {
            return item;
        }
    }
    return NULL;
}

static void choose_primary(StudioWindow *item) {
    g_primary = item;
    if (item) {
        select_studio_window(item->window, item->guest, item->number, item->width, item->height);
    } else {
        select_studio_window(NULL, 0, 0, 0, 0);
    }
}

static void forget_window(StudioWindow *item) {
    StudioWindow **link = &g_windows;
    while (*link && *link != item) {
        link = &(*link)->next;
    }
    if (*link) {
        *link = item->next;
    }
    if (g_primary == item) {
        StudioWindow *next = g_windows;
        while (next && !next->main) {
            next = next->next;
        }
        choose_primary(next);
    }
    SelectObject(item->backing, item->original);
    DeleteObject(item->bitmap);
    DeleteDC(item->backing);
    free(item);
}

static void resize_backing(StudioWindow *item, int width, int height) {
    HDC dc = GetDC(item->window);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, width, height);
    ReleaseDC(item->window, dc);
    if (!bitmap) {
        stop_with_error("cannot allocate Studio window bitmap (%dx%d)", width, height);
    }
    HGDIOBJ old = SelectObject(item->backing, bitmap);
    if (item->bitmap) {
        DeleteObject(old);
    } else {
        item->original = old;
    }
    item->bitmap = bitmap;
    item->width = width;
    item->height = height;
    PatBlt(item->backing, 0, 0, width, height, BLACKNESS);
}

static StudioWindow *open_window(const Frame *frame, DWORD style, const RECT *bounds) {
    StudioWindow *item = allocate(1, sizeof *item);
    item->guest = frame->guest;
    item->number = frame->number;
    item->main = frame->main;
    item->x = frame->x;
    item->y = frame->y;
    POINT origin = {frame->x, frame->y};
    if (!item->main && g_primary) {
        origin.x -= g_primary->x;
        origin.y -= g_primary->y;
        ClientToScreen(g_primary->window, &origin);
    }
    item->window =
        CreateWindowExW(item->main ? 0 : WS_EX_TOOLWINDOW, L"macload", frame->title, style, origin.x + bounds->left,
                        origin.y + bounds->top, bounds->right - bounds->left, bounds->bottom - bounds->top,
                        !item->main && g_primary ? g_primary->window : NULL, NULL, GetModuleHandleW(NULL), NULL);
    item->backing = CreateCompatibleDC(NULL);
    if (!item->window || !item->backing) {
        stop_with_error("cannot create Studio window (error %lu)", GetLastError());
    }
    resize_backing(item, frame->width, frame->height);
    item->next = g_windows;
    g_windows = item;
    SetWindowLongPtrW(item->window, GWLP_USERDATA, (LONG_PTR)item);
    if (item->main) {
        choose_primary(item);
        RAWINPUTDEVICE mouse = {1, 2, 0, NULL};
        if (!RegisterRawInputDevices(&mouse, 1, sizeof mouse)) {
            LOG_WARNING("studio: cannot register for raw mouse input (%lu)", GetLastError());
        }
    }
    for (Viewport *view = g_viewports; view; view = view->next) {
        if (view->number == item->number) {
            position_viewport(view);
        }
    }
    LOG_INFO("studio: %s window %u, %dx%d at %d,%d, style %#llx", item->main ? "main" : "auxiliary", item->number,
             frame->width, frame->height, frame->x, frame->y, frame->style);
    return item;
}

static void draw_frame(const Frame *frame) {
    DWORD style = (frame->main ? WS_OVERLAPPEDWINDOW : WS_POPUP) | WS_CLIPCHILDREN;
    RECT bounds = {0, 0, frame->width, frame->height};
    AdjustWindowRect(&bounds, style, FALSE);
    StudioWindow *item = find_window(frame->guest);
    int resized = !item || frame->width != item->width || frame->height != item->height;
    if (!item) {
        item = open_window(frame, style, &bounds);
    } else if (resized) {
        resize_backing(item, frame->width, frame->height);
        RECT client;
        GetClientRect(item->window, &client);
        if (client.right != item->width || client.bottom != item->height) {
            item->sizing = 1;
            SetWindowPos(item->window, NULL, 0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top,
                         SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
            item->sizing = 0;
        }
        if (item == g_primary) {
            choose_primary(item);
        }
    }
    item->x = frame->x;
    item->y = frame->y;
    wchar_t previous[256];
    GetWindowTextW(item->window, previous, 256);
    if (wcscmp(previous, frame->title)) {
        SetWindowTextW(item->window, frame->title);
    }
    RECT area = frame->destination;
    BITMAPINFO info = {.bmiHeader = {sizeof(BITMAPINFOHEADER), frame->stride / 4, -frame->pixel_height, 1, 32, BI_RGB}};
    int copied = StretchDIBits(item->backing, area.left, area.top, area.right - area.left, area.bottom - area.top, 0, 0,
                               frame->pixel_width, frame->pixel_height, frame->pixels, &info, DIB_RGB_COLORS, SRCCOPY);
    if (!copied || copied == (int)GDI_ERROR) {
        LOG_ERROR("studio: drawing window %u failed (%lu)", frame->number, GetLastError());
        return;
    }
    if (!IsWindowVisible(item->window)) {
        if (is_background_test()) {
            SetWindowPos(item->window, HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            ShowWindow(item->window, item->main ? SW_SHOW : SW_SHOWNOACTIVATE);
        }
    }
    InvalidateRect(item->window, &area, FALSE);
    UpdateWindow(item->window);
    if (resized && item->main) {
        LOG_INFO("studio: painted %dx%d", item->width, item->height);
    }
    static int ready;
    if (item->main && !ready && IsWindowVisible(item->window)) {
        ready = 1;
        signal_launcher(0);
    }
}

LRESULT studio_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (window == g_receiver && message == WM_STUDIO_FRAME) {
        draw_frame((const Frame *)lparam);
        return 0;
    }
    if (window == g_receiver && message == WM_STUDIO_HIDE) {
        StudioWindow *item = find_window(wparam);
        if (item) {
            for (Viewport *view = g_viewports; view; view = view->next) {
                if (GetParent(view->window) == item->window) {
                    ShowWindow(view->window, SW_HIDE);
                    SetParent(view->window, g_receiver);
                }
            }
            DestroyWindow(item->window);
        }
        return 0;
    }
    if (window == g_receiver && message == WM_STUDIO_ATTACH) {
        return (LRESULT)open_viewport((uint32_t)(wparam >> 32), (uint32_t)wparam, (int)lparam);
    }
    if (window == g_receiver && message == WM_STUDIO_RESIZE) {
        for (Viewport *view = g_viewports; view; view = view->next) {
            if (view->surface == wparam) {
                position_viewport(view);
            }
        }
        return 0;
    }
    if (window == g_receiver && message == WM_STUDIO_RELEASE) {
        for (Viewport **link = &g_viewports; *link; link = &(*link)->next) {
            Viewport *view = *link;
            if (view->dc == (HDC)wparam) {
                if (!--view->references) {
                    *link = view->next;
                    ReleaseDC(view->window, view->dc);
                    DestroyWindow(view->window);
                    free(view);
                }
                break;
            }
        }
        return 0;
    }
    StudioWindow *item = (StudioWindow *)GetWindowLongPtrW(window, GWLP_USERDATA);
    if (!item) {
        return DefWindowProcW(window, message, wparam, lparam);
    }
    switch (message) {
        case WM_NCDESTROY:
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            forget_window(item);
            return DefWindowProcW(window, message, wparam, lparam);
        case WM_PAINT:
        case WM_PRINTCLIENT: {
            PAINTSTRUCT paint;
            HDC dc = message == WM_PAINT ? BeginPaint(window, &paint) : (HDC)wparam;
            BitBlt(dc, 0, 0, item->width, item->height, item->backing, 0, 0, SRCCOPY);
            if (message == WM_PAINT) {
                EndPaint(window, &paint);
            }
            return 0;
        }
        case WM_SIZE:
            if (item->sizing || wparam == SIZE_MINIMIZED) {
                return 0;
            }
            break;
        case WM_SETFOCUS:
            if (item->main) {
                choose_primary(item);
            }
            break;
        case WM_CLOSE:
            if (item->main) {
                int last = 1;
                for (StudioWindow *other = g_windows; other; other = other->next) {
                    if (other != item && other->main) {
                        last = 0;
                    }
                }
                if (last) {
                    message = WM_STUDIO_QUIT;
                }
            }
            break;
    }
    return studio_input(window, item->number, message, wparam, lparam);
}

void present_studio_view(uint64_t view, const void *pixels, int width, int height, int stride) {
    uint64_t window = objc_send(view, "window", 0, 0, 0, 0);
    uint64_t content = window ? objc_send(window, "contentView", 0, 0, 0, 0) : 0;
    if (!content || (objc_send(view, "isHiddenOrHasHiddenAncestor", 0, 0, 0, 0) & 0xff)) {
        return;
    }
    static uint64_t send_rect;
    if (!send_rect) {
        send_rect = find_mac_function(LIBRARY_OBJC, "_objc_msgSend_stret");
    }
    typedef MAC Rect (*GetRect)(uint64_t, uint64_t);
    typedef MAC Rect (*ConvertRect)(uint64_t, uint64_t, Rect, uint64_t);
    Rect bounds = ((GetRect)send_rect)(content, objc_selector("bounds"));
    Rect rect = ((GetRect)send_rect)(window, objc_selector("frame"));
    if (bounds.w < 1 || bounds.h < 1 || bounds.w > 16384 || bounds.h > 16384) {
        return;
    }
    Rect area = bounds;
    if (view != content) {
        area = ((GetRect)send_rect)(view, objc_selector("bounds"));
        area = ((ConvertRect)send_rect)(view, objc_selector("convertRect:toView:"), area, content);
        if (!(objc_send(content, "isFlipped", 0, 0, 0, 0) & 0xff)) {
            area.y = bounds.h - area.y - area.h;
        }
    }
    Frame frame = {.guest = window,
                   .number = (uint32_t)objc_send(window, "windowNumber", 0, 0, 0, 0),
                   .style = objc_send(window, "styleMask", 0, 0, 0, 0),
                   .x = (int)rect.x,
                   .y = GetSystemMetrics(SM_CYSCREEN) - (int)(rect.y + bounds.h),
                   .width = (int)bounds.w,
                   .height = (int)bounds.h,
                   .destination = {(LONG)area.x, (LONG)area.y, (LONG)(area.x + area.w), (LONG)(area.y + area.h)},
                   .pixels = pixels,
                   .pixel_width = width,
                   .pixel_height = height,
                   .stride = stride};
    frame.main = (frame.style & (1 | 8)) != 0;
    uint64_t title = objc_send(window, "title", 0, 0, 0, 0);
    const char *text = title ? (const char *)objc_send(title, "UTF8String", 0, 0, 0, 0) : NULL;
    if (frame.main && getenv("ROBLOX_WINDOW_TITLE")) {
        text = getenv("ROBLOX_WINDOW_TITLE");
    }
    if (!text || !*text || !MultiByteToWideChar(CP_UTF8, 0, text, -1, frame.title, 256)) {
        wcscpy(frame.title, g_app->title);
    }
    g_receiver = studio_host();
    SendMessageW(g_receiver, WM_STUDIO_FRAME, 0, (LPARAM)&frame);
}

void hide_studio_window(uint64_t window) {
    if (g_receiver) {
        SendMessageW(g_receiver, WM_STUDIO_HIDE, window, 0);
    }
}
