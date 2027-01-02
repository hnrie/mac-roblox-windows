#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#include "app.h"
#include "modes.h"
#include <objbase.h>
#include <wincodec.h>

static void widepath(const char *path, wchar_t *out) {
    wchar_t wide[1024] = L"", full[1024] = L"";
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1024) || GetFullPathNameW(wide, 1024, full, NULL) >= 1024) {
        full[0] = 0;
    }
    swprintf(out, 1028, wcslen(full) < MAX_PATH || !wcsncmp(full, L"\\\\", 2) ? L"%ls" : L"\\\\?\\%ls", full);
}

static char *readlog(const wchar_t *path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER size = {0};
    DWORD done = 0;
    if (file != INVALID_HANDLE_VALUE) {
        GetFileSizeEx(file, &size);
    }
    char *text = allocate((size_t)size.QuadPart + 1, 1);
    if (file != INVALID_HANDLE_VALUE) {
        ReadFile(file, text, (DWORD)size.QuadPart, &done, NULL);
        CloseHandle(file);
    }
    for (DWORD i = 0; i < done; i++) {
        if (!text[i]) {
            text[i] = ' ';
        }
    }
    return text;
}

static int check(const char *name, int passed) {
    printf("%s %s\n", passed ? "ok    " : "FAILED", name);
    fflush(stdout);
    return passed;
}

static HWND findgame(HANDLE job) {
    for (HWND window = NULL; (window = FindWindowExW(NULL, window, L"macload", L"RobloxTest"));) {
        DWORD id = 0;
        BOOL inside = FALSE;
        GetWindowThreadProcessId(window, &id);
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (process) {
            IsProcessInJob(process, job, &inside);
            CloseHandle(process);
        }
        if (inside) {
            return window;
        }
    }
    return NULL;
}

static void click(HWND window, int x, int y) {
    LPARAM at = MAKELPARAM(x, y);
    PostMessageW(window, WM_MOUSEMOVE, 0, at);
    Sleep(100);
    PostMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, at);
    Sleep(100);
    PostMessageW(window, WM_LBUTTONUP, 0, at);
    Sleep(100);
}

static int waitfor(const wchar_t *logpath, const char *text, DWORD milliseconds) {
    ULONGLONG end = GetTickCount64() + milliseconds;
    int found = 0;
    while (!found && GetTickCount64() < end) {
        Sleep(200);
        char *log = readlog(logpath);
        found = strstr(log, text) != NULL;
        free(log);
    }
    return found;
}

static int speeds(const wchar_t *logpath) {
    char *log = readlog(logpath);
    int count = 0;
    for (const char *at = log; (at = strstr(at, "speed: ")); at += 7) {
        size_t digits = strspn(at + 7, "0123456789");
        count += digits && !strncmp(at + 7 + digits, " fps", 4);
    }
    free(log);
    return count;
}

static int grab(const char *path, HWND window);

static int checkplayer(HWND window, const wchar_t *logpath, const char *screenshot) {
    RECT area = {0};
    int passed = check("game window", window && GetClientRect(window, &area) && area.right > 1 && area.bottom > 1);
    if (passed) {
        MONITORINFO monitor = {.cbSize = sizeof monitor};
        RECT before, after;
        if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) ||
            !GetWindowRect(window, &before)) {
            return check("window placement", 0);
        }
        SendMessageW(window, WM_KEYDOWN, VK_F11, 1);
        SendMessageW(window, WM_KEYDOWN, VK_F11, MAKELPARAM(1, KF_REPEAT));
        SendMessageW(window, WM_KEYUP, VK_F11, MAKELPARAM(1, KF_REPEAT | KF_UP));
        GetClientRect(window, &area);
        MapWindowPoints(window, NULL, (POINT *)&area, 2);
        passed &= check("F11 fills the monitor", EqualRect(&area, &monitor.rcMonitor));
        GetClientRect(window, &area);
        char resized[96];
        snprintf(resized, sizeof resized, "window: resized to %ldx%ld, macOS content is now %ldx%ld", area.right,
                 area.bottom, area.right, area.bottom);
        passed &= check("fullscreen content size", waitfor(logpath, resized, 5000));
        if (screenshot) {
            char path[1024];
            const char *ext = strrchr(screenshot, '.');
            snprintf(path, sizeof path, "%.*s-fullscreen.png", ext ? (int)(ext - screenshot) : (int)strlen(screenshot),
                     screenshot);
            if (!grab(path, window)) {
                puts("no fullscreen screenshot");
            }
        }
        int right = area.right - 1, bottom = area.bottom - 1;
        int points[5][2] = {{right, bottom / 2}, {0, bottom / 2}, {right / 2, bottom}, {right, bottom}, {right / 2, 0}};
        PostMessageW(window, WM_SETFOCUS, 0, 0);
        for (int i = 0; i < 5; i++) {
            int x = points[i][0], y = points[i][1];
            char released[64], name[64];
            snprintf(released, sizeof released, "input: type 2 at %d,%d ", x, y);
            snprintf(name, sizeof name, "click at the edge %d,%d", x, y);
            click(window, x, y);
            passed &= check(name, waitfor(logpath, released, 3000));
        }
        SendMessageW(window, WM_SYSKEYDOWN, VK_RETURN, MAKELPARAM(1, KF_ALTDOWN));
        SendMessageW(window, WM_KEYUP, VK_RETURN, MAKELPARAM(1, KF_REPEAT | KF_UP));
        passed &= check("Alt+Enter restores the window", GetWindowRect(window, &after) && EqualRect(&before, &after));
    }
    int before = speeds(logpath);
    for (ULONGLONG end = GetTickCount64() + 8000; speeds(logpath) <= before && GetTickCount64() < end;) {
        Sleep(200);
    }
    passed &= check("still drawing", speeds(logpath) > before);
    return passed;
}

static int checkstudio(HWND window, const wchar_t *logpath) {
    RECT bounds, before, after;
    if (!check("Studio window", window && IsWindowVisible(window) && GetWindowRect(window, &bounds) &&
                                    GetClientRect(window, &before) && before.right > 64 && before.bottom > 64)) {
        return 0;
    }
    PostMessageW(window, WM_SETFOCUS, 0, 0);
    int y = before.bottom / 2;
    char released[64];
    snprintf(released, sizeof released, "input: type 2 at 0,%d ", y);
    click(window, 0, y);
    int passed = check("Studio mouse input", waitfor(logpath, released, 5000));
    if (!check("resize Studio",
               SetWindowPos(window, NULL, 0, 0, bounds.right - bounds.left - 32, bounds.bottom - bounds.top - 32,
                            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) &&
                   GetClientRect(window, &after) && after.right != before.right && after.bottom != before.bottom)) {
        return 0;
    }
    char painted[80];
    snprintf(painted, sizeof painted, "studio: painted %ldx%ld", after.right, after.bottom);
    passed &= check("Studio redraw at the requested size", waitfor(logpath, painted, 10000));
    HWND sheet = FindWindowExW(window, NULL, L"macload-web", NULL);
    if (sheet && IsWindowVisible(sheet)) {
        Sleep(250);
        RECT page;
        int visible = GetWindowRect(sheet, &page);
        if (visible) {
            MapWindowPoints(NULL, window, (POINT *)&page, 2);
        }
        passed &= check("Studio web view fits", visible && !IsRectEmpty(&page) && page.left >= 0 && page.top >= 0 &&
                                                    page.right <= after.right && page.bottom <= after.bottom);
    }
    return passed;
}

static int checkwindow(HANDLE job, HANDLE process, const wchar_t *logpath, const char *screenshot) {
    WaitForSingleObject(process, 30000);
    HWND window = findgame(job);
    int passed = g_app == &studio ? checkstudio(window, logpath) : checkplayer(window, logpath, screenshot);
    passed &= check("still running", WaitForSingleObject(process, 0) == WAIT_TIMEOUT);
    char *log = readlog(logpath);
    passed &= check("no crash", !strstr(log, "process crashed") && !strstr(log, "FATAL: "));
    free(log);
    return passed;
}

static int grab(const char *path, HWND window) {
    RECT area = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)}, bounds;
    if (g_app == &studio) {
        if (!window || !GetClientRect(window, &area) || IsRectEmpty(&area)) {
            return 0;
        }
    } else if (window) {
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        Sleep(2000);
        if (GetWindowRect(window, &bounds)) {
            IntersectRect(&area, &area, &bounds);
        }
    }
    int w = area.right - area.left, h = area.bottom - area.top;
    BITMAPINFO info = {.bmiHeader = {sizeof info.bmiHeader, w, -h, 1, 32, BI_RGB}};
    uint32_t *pixels = NULL;
    HDC screen = GetDC(NULL), memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, (void **)&pixels, NULL, 0);
    HGDIOBJ old = SelectObject(memory, bitmap);
    int copied =
        bitmap && (g_app == &studio ? PrintWindow(window, memory, PW_CLIENTONLY | PW_RENDERFULLCONTENT)
                                    : BitBlt(memory, 0, 0, w, h, screen, area.left, area.top, SRCCOPY | CAPTUREBLT));
    GdiFlush();
    int varied = 0;
    for (int i = 0; copied && i < w * h; i++) {
        pixels[i] |= 0xFF000000u;
        varied |= pixels[i] != pixels[0];
    }
    if (g_app == &studio) {
        copied = check("nonblank Studio client", copied && varied);
    }
    if (!path || !copied) {
        SelectObject(memory, old);
        DeleteObject(bitmap);
        DeleteDC(memory);
        ReleaseDC(NULL, screen);
        return copied;
    }
    wchar_t wide[1028];
    widepath(path, wide);
    HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    int saved =
        copied &&
        SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                   (void **)&factory)) &&
        SUCCEEDED(IWICImagingFactory_CreateStream(factory, &stream)) &&
        SUCCEEDED(IWICStream_InitializeFromFilename(stream, wide, GENERIC_WRITE)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(factory, &GUID_ContainerFormatPng, NULL, &encoder)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(encoder, (IStream *)stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, w, h)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &format)) &&
        IsEqualGUID(&format, &GUID_WICPixelFormat32bppBGRA) &&
        SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, h, w * 4, w * h * 4, (BYTE *)pixels)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) && SUCCEEDED(IWICBitmapEncoder_Commit(encoder));
    if (frame) {
        IWICBitmapFrameEncode_Release(frame);
    }
    if (encoder) {
        IWICBitmapEncoder_Release(encoder);
    }
    if (stream) {
        IWICStream_Release(stream);
    }
    if (factory) {
        IWICImagingFactory_Release(factory);
    }
    if (SUCCEEDED(com)) {
        CoUninitialize();
    }
    SelectObject(memory, old);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(NULL, screen);
    return saved;
}

static void report(char *log) {
    const char *last[60] = {0};
    int important = 0, kept = 0;
    for (char *line = strtok(log, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        if (strstr(line, "://")) {
            continue;
        }
        if (important < 150 && (strstr(line, "ERR") || strstr(line, "WARN") || strstr(line, "FATAL") ||
                                strstr(line, "unresolved") || strstr(line, "UNIMPLEMENTED") || strstr(line, "cannot") ||
                                strstr(line, "crash"))) {
            puts(line);
            important++;
        }
        last[kept++ % 60] = line;
    }
    puts("--- last lines");
    for (int i = 0; i < 60; i++) {
        if (last[(kept + i) % 60]) {
            puts(last[(kept + i) % 60]);
        }
    }
    fflush(stdout);
}

static void removetree(const wchar_t *path) {
    size_t length = wcslen(path) + MAX_PATH + 2;
    wchar_t *item = allocate(length, sizeof *item);
    WIN32_FIND_DATAW found;
    swprintf(item, length, L"%ls\\*", path);
    HANDLE search = FindFirstFileW(item, &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) {
                continue;
            }
            swprintf(item, length, L"%ls\\%ls", path, found.cFileName);
            if (found.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
                SetFileAttributesW(item, FILE_ATTRIBUTE_NORMAL);
            }
            if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                DeleteFileW(item);
            } else if (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                RemoveDirectoryW(item);
            } else {
                removetree(item);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    free(item);
    RemoveDirectoryW(path);
}

int selftest(const char *program, const char *screenshot, int install_studio) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t local[MAX_PATH] = L"", temp[MAX_PATH] = L"", folder[MAX_PATH], logpath[MAX_PATH], app[1028], command[1050];
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    swprintf(logpath, MAX_PATH, L"%ls\\%hs\\macload.log", local, g_app->profile);
    if (!DeleteFileW(logpath) && GetFileAttributesW(logpath) != INVALID_FILE_ATTRIBUTES) {
        check("remove the old log (is another copy running?)", 0);
        return 1;
    }
    DWORD length = GetTempPathW(MAX_PATH, temp);
    swprintf(folder, MAX_PATH, L"%lsselftest-%llx", temp, GetTickCount64());
    if (!length || length >= MAX_PATH || !CreateDirectoryW(folder, NULL)) {
        check("make a temporary folder", 0);
        return 1;
    }
    SetEnvironmentVariableW(L"ROBLOX_BACKGROUND_TEST", L"1");
    SetEnvironmentVariableW(L"ROBLOX_WINDOW_TITLE", L"RobloxTest");
    if (install_studio) {
        SetEnvironmentVariableW(L"ROBLOX_UPDATE_IN_TESTS", L"1");
    } else {
        SetEnvironmentVariableW(L"ROBLOX_NO_UPDATE", L"1");
    }
    SetEnvironmentVariableW(L"ROBLOX_FILES_FOLDER", folder);
    widepath(program, app);
    swprintf(command, 1050, L"\"%ls\"%ls", app, install_studio ? L" --studio" : L"");
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {
        .BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    STARTUPINFOW startup = {.cb = sizeof startup};
    PROCESS_INFORMATION process = {0};
    int passed = CreateProcessW(app, command, NULL, NULL, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL,
                                &startup, &process) &&
                 AssignProcessToJobObject(job, process.hProcess) && ResumeThread(process.hThread) != (DWORD)-1;
    if (!passed) {
        printf("cannot start %s (error %lu)\n", program, GetLastError());
        TerminateProcess(process.hProcess, 1);
    } else {
        ULONGLONG end = GetTickCount64() + 900000;
        int gone = 0, shown = 0, fatal = 0;
        while (!gone && !shown && !fatal && GetTickCount64() < end) {
            gone = WaitForSingleObject(process.hProcess, 500) == WAIT_OBJECT_0;
            char *log = readlog(logpath);
            shown = strstr(log, g_app->first_frame) != NULL;
            fatal = strstr(log, "FATAL: ") != NULL;
            free(log);
        }
        passed = check("first frame", shown) && checkwindow(job, process.hProcess, logpath, screenshot);
    }
    if (g_app == &studio) {
        passed &= grab(screenshot, findgame(job));
    } else if (screenshot && !grab(screenshot, findgame(job))) {
        puts("no screenshot");
    }
    DWORD code;
    if (WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0 && GetExitCodeProcess(process.hProcess, &code)) {
        printf("exit code: %lu\n", code);
    }
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION usage = {0};
    TerminateJobObject(job, 1);
    for (int i = 0; i < 100 &&
                    QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &usage, sizeof usage, NULL) &&
                    usage.ActiveProcesses;
         i++) {
        Sleep(100);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);
    char *log = readlog(logpath);
    report(log);
    free(log);
    wchar_t trash[MAX_PATH + 4];
    swprintf(trash, MAX_PATH + 4, L"\\\\?\\%ls", folder);
    for (int i = 0; i < 20; i++) {
        removetree(trash);
        if (GetFileAttributesW(trash) == INVALID_FILE_ATTRIBUTES) {
            break;
        }
        Sleep(500);
    }
    return !passed;
}
