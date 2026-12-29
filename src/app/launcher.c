#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include "app.h"
#include "functions.h"
#include <commctrl.h>
#include <tlhelp32.h>
#include <wchar.h>

static HWND g_launcher_window, g_file_label, g_status_label, g_progress_bar;
static volatile LONG g_stop_requested;
static HANDLE g_roblox_process;

static const wchar_t *starting_message(void) {
    return g_app == &studio ? L"Starting Roblox Studio..." : L"Starting Roblox...";
}

int is_background_test(void) {
    return getenv("ROBLOX_BACKGROUND_TEST") != NULL;
}

int stopped(void) {
    return g_stop_requested;
}

void signal_launcher(int closing) {
    static HANDLE handles[2];
    char event_name[64];
    if (!closing) {
        LOG_INFO("%s", g_app->first_frame);
        stop_loading_reports();
    }
    const char *id = getenv("ROBLOX_RUN_ID");
    if (!id) {
        return;
    }
    if (!handles[closing]) {
        snprintf(event_name, sizeof event_name, "MacRoblox-%s-%d", id, closing);
        handles[closing] = OpenEventA(EVENT_MODIFY_STATE, FALSE, event_name);
    }
    if (handles[closing]) {
        SetEvent(handles[closing]);
    }
}

static LRESULT CALLBACK launcher_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CLOSE) {
        g_stop_requested = 1;
        ShowWindow(window, SW_HIDE);
        return 0;
    }
    if (message == WM_CTLCOLORSTATIC) {
        SetBkMode((HDC)wparam, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

void show_file_name(HWND label, const wchar_t *before, const wchar_t *path) {
    enum { LONGEST = 58 };

    wchar_t text[128];
    size_t length = wcslen(path);
    if (length > LONGEST) {
        swprintf(text, 128, L"%ls...%ls", before, path + length - LONGEST);
    } else {
        swprintf(text, 128, L"%ls%ls", length ? before : L"", path);
    }
    SetWindowTextW(label, text);
}

void add_credit_label(HWND window) {
    HWND label = CreateWindowW(L"STATIC", CREDIT_TEXT, WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 20, 88, 405, 36, window, 0,
                               GetModuleHandleW(NULL), 0);
    SendMessageW(label, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), 0);
}

static DWORD WINAPI launcher_window_thread(LPVOID ready) {
    INITCOMMONCONTROLSEX control_classes = {sizeof control_classes, ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&control_classes);
    HINSTANCE instance = GetModuleHandleW(NULL);
    WNDCLASSW window_class = {.lpfnWndProc = launcher_window_proc,
                              .hInstance = instance,
                              .hCursor = LoadCursorW(0, (LPCWSTR)IDC_ARROW),
                              .hbrBackground = (HBRUSH)(COLOR_WINDOW + 1),
                              .lpszClassName = L"macstarter",
                              .hIcon = LoadIconW(instance, (LPCWSTR)MAKEINTRESOURCEW(1))};
    RegisterClassW(&window_class);
    int w = 460, h = LOADING_WINDOW_HEIGHT;
    g_launcher_window = CreateWindowW(L"macstarter", g_app->title, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                                      (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2,
                                      w, h, 0, 0, instance, 0);
    g_file_label = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 20, 14, 405, 18,
                                 g_launcher_window, 0, instance, 0);
    g_status_label = CreateWindowW(L"STATIC", starting_message(), WS_CHILD | WS_VISIBLE, 20, 38, 405, 18,
                                   g_launcher_window, 0, instance, 0);
    g_progress_bar = CreateWindowW(PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE | PBS_SMOOTH, 20, 64, 405, 16,
                                   g_launcher_window, 0, instance, 0);
    SendMessageW(g_progress_bar, PBM_SETRANGE32, 0, 1000);
    add_credit_label(g_launcher_window);
    SendMessageW(g_file_label, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), 0);
    SendMessageW(g_status_label, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), 0);
    ShowWindow(g_launcher_window, is_background_test() ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (!is_background_test()) {
        SetForegroundWindow(g_launcher_window);
    }
    UpdateWindow(g_launcher_window);
    SetEvent((HANDLE)ready);
    for (MSG message; GetMessageW(&message, 0, 0, 0) > 0;) {
        DispatchMessageW(&message);
    }
    return 0;
}

void show_launcher(int visible) {
    if (g_launcher_window) {
        ShowWindowAsync(g_launcher_window, visible ? SW_SHOW : SW_HIDE);
    }
}

void set_status(const wchar_t *text, int progress) {
    if (g_launcher_window) {
        if (text) {
            SetWindowTextW(g_status_label, text);
        }
        PostMessageW(g_progress_bar, PBM_SETPOS, progress, 0);
    }
}

static void show_loading_file(void) {
    static wchar_t shown[512];
    wchar_t file[512];
    read_loading_file(file, 512);
    if (!g_launcher_window || !wcscmp(file, shown)) {
        return;
    }
    wcscpy(shown, file);
    show_file_name(g_file_label, L"Loading ", file);
}

static int find_other_copies(DWORD *pid, int max, int *visible);

static HANDLE studio_marker(DWORD pid, int create) {
    char name[64];
    snprintf(name, sizeof name, "Local\\MacRobloxStudio-%lu", pid);
    return create ? CreateEventA(NULL, TRUE, FALSE, name) : OpenEventA(SYNCHRONIZE, FALSE, name);
}

typedef struct {
    DWORD *process_ids;
    int count, found;
} WindowSearch;

static BOOL CALLBACK find_visible_window(HWND window, LPARAM lparam) {
    WindowSearch *k = (WindowSearch *)lparam;
    DWORD process_id;
    GetWindowThreadProcessId(window, &process_id);
    if (IsWindowVisible(window) && !GetWindow(window, GW_OWNER)) {
        for (int i = 0; i < k->count; i++) {
            if (k->process_ids[i] == process_id) {
                k->found = 1;
            }
        }
    }
    return TRUE;
}

static int find_other_copies(DWORD *pid, int max, int *visible) {
    wchar_t own_path[MAX_PATH];
    GetModuleFileNameW(NULL, own_path, MAX_PATH);
    const wchar_t *own_name = wcsrchr(own_path, L'\\');
    own_name = own_name ? own_name + 1 : own_path;
    int count = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry = {.dwSize = sizeof entry};
    if (snapshot != INVALID_HANDLE_VALUE) {
        for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
            if ((!_wcsicmp(entry.szExeFile, own_name) || !_wcsicmp(entry.szExeFile, L"Roblox (latest).exe") ||
                 !_wcsicmp(entry.szExeFile, L"Roblox Mac.exe")) &&
                entry.th32ProcessID != GetCurrentProcessId() && count < max) {
                HANDLE editor = studio_marker(entry.th32ProcessID, 0);
                if (editor) {
                    CloseHandle(editor);
                    continue;
                }
                pid[count++] = entry.th32ProcessID;
            }
        }
        CloseHandle(snapshot);
    }
    WindowSearch k = {pid, count, 0};
    EnumWindows(find_visible_window, (LPARAM)&k);
    *visible = k.found;
    return count;
}

static int close_other_copies(void) {
    if (g_app == &studio) {
        HANDLE instance = CreateMutexW(NULL, FALSE, L"Local\\MacRobloxStudioLauncher");
        if (instance && GetLastError() != ERROR_ALREADY_EXISTS) {
            return 1;
        }
        static const wchar_t *const buttons[] = {L"OK"};
        ask_player(L"Roblox Studio could not start",
                   instance ? L"Roblox Studio for Mac is already running. Save your work and close it first."
                            : L"Could not check whether another copy is running.",
                   1, buttons);
        return 0;
    }
    DWORD process_ids[64];
    int has_window, count = find_other_copies(process_ids, 64, &has_window);
    if (!count) {
        return 1;
    }
    static const wchar_t *const buttons[] = {L"Close it and start again", L"Cancel"};
    if (ask_player(
            L"Roblox is already open",
            has_window
                ? L"Close the one that is open and start again?"
                : L"It is still running in the background without a window, so it probably got stuck. Close it and "
                  L"start again?",
            2, buttons)) {
        return 0;
    }
    for (int i = 0; i < count; i++) {
        HANDLE handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, process_ids[i]);
        if (handle) {
            TerminateProcess(handle, 1);
            WaitForSingleObject(handle, 5000);
            CloseHandle(handle);
        }
    }
    return 1;
}

static char *collect_problem_details(DWORD code, const char *when) {
    char path[MAX_PATH + 40], line[2048], cpu[49] = "";
    size_t capacity = 24000, size = 0;
    char *text = malloc(capacity);
    for (unsigned i = 0; i < 3; i++) {
        unsigned cpuid_words[4];
        __asm__ volatile("cpuid"
                         : "=a"(cpuid_words[0]), "=b"(cpuid_words[1]), "=c"(cpuid_words[2]), "=d"(cpuid_words[3])
                         : "a"(0x80000002u + i), "c"(0));
        memcpy(cpu + i * 16, cpuid_words, 16);
    }
    DISPLAY_DEVICEA display = {.cb = sizeof display};
    EnumDisplayDevicesA(NULL, 0, &display, 0);
    DWORD build = 0, build_size = 64;
    char build_text[64] = "";
    RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "CurrentBuildNumber",
                 RRF_RT_REG_SZ, NULL, build_text, &build_size);
    build = (DWORD)atoi(build_text);
    size += snprintf(text + size, capacity - size,
                     "%s (Mac on Windows) stopped %s, code %#lx\r\nWindows build %lu, %s, %s\r\n", g_app->name, when,
                     code, build, cpu, display.DeviceString);
    snprintf(path, sizeof path, "%s\\macload.log", g_data_folder);
    FILE *file = fopen(path, "r");
    char last[12][300] = {{0}};
    int k = 0, errs = 0;
    while (file && fgets(line, sizeof line, file)) {
        line[strcspn(line, "\r\n")] = 0;
        int err = strstr(line, "[ERR ") != NULL, is_own_line = !strstr(line, "[mac fd") && !strstr(line, "://");
        if (err && errs++ < 70 && size < capacity - 400) {
            size += snprintf(text + size, capacity - size, "%.300s\r\n", line);
        } else if (is_own_line) {
            snprintf(last[k++ % 12], 300, "%.299s", line);
        }
    }
    if (file) {
        fclose(file);
    } else {
        size += snprintf(text + size, capacity - size, "(no log)\r\n");
    }
    size += snprintf(text + size, capacity - size, "last:\r\n");
    for (int i = 0; i < 12; i++) {
        if (last[(k + i) % 12][0] && size < capacity - 400) {
            size += snprintf(text + size, capacity - size, "%s\r\n", last[(k + i) % 12]);
        }
    }
    snprintf(path, sizeof path, "%s\\problem.txt", g_data_folder);
    if ((file = fopen(path, "wb"))) {
        fputs(text, file);
        fclose(file);
    }
    return text;
}

static void copy_to_clipboard(const char *text) {
    int count = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, count * 2);
    MultiByteToWideChar(CP_UTF8, 0, text, -1, GlobalLock(memory), count);
    GlobalUnlock(memory);
    HWND owner = CreateWindowW(L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, 0, 0, 0);
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        SetClipboardData(CF_UNICODETEXT, memory);
        CloseClipboard();
    }
    DestroyWindow(owner);
}

static void repair_files(void) {
    char folder[MAX_PATH * 2], backup[MAX_PATH * 2];
    clearpending();
    snprintf(folder, sizeof folder, "%s\\skipped_version.txt", g_files_dir);
    DeleteFileA(folder);
    snprintf(folder, sizeof folder, "%s\\version", g_files_dir);
    if (g_is_packed) {
        DeleteFileA(folder);
    }
    snprintf(folder, sizeof folder, "%s\\root\\Users\\player%s", g_files_dir, g_app == &studio ? "\\Library" : "");
    SYSTEMTIME now;
    GetLocalTime(&now);
    snprintf(backup, sizeof backup, "%s-%04d%02d%02d-%02d%02d%02d", folder, now.wYear, now.wMonth, now.wDay, now.wHour,
             now.wMinute, now.wSecond);
    MoveFileA(folder, backup);
    for (char *text = folder + strlen(g_files_dir) + 1; *text; text++) {
        if (*text == '\\') {
            *text = 0;
            CreateDirectoryA(folder, 0);
            *text = '\\';
        }
    }
    CreateDirectoryA(folder, 0);
    if (g_app == &player) {
        strcat(folder, "\\Library");
        CreateDirectoryA(folder, 0);
    }
}

enum { AGAIN = 1, REPAIR = 2, DONE = 0 };

static int show_problem(DWORD code, int shown) {
    char *text = collect_problem_details(code, shown ? "while running" : "before its window opened");
    if (is_background_test()) {
        free(text);
        return DONE;
    }
    wchar_t name_text[900], *wide_text = NULL;
    const char *why = strstr(text, "FATAL: "), *name = strstr(text, " reason: "), *x = strstr(text, "crashed: ");
    why = why ? why + 7 : name ? name + 9 : x;
    (void)wide_text;
    wchar_t first[300] = L"";
    if (why) {
        int count = MultiByteToWideChar(CP_UTF8, 0, why, (int)strcspn(why, "\r\n"), first, 299);
        first[count > 0 ? count : 0] = 0;
        first[200] = 0;
    }
    swprintf(name_text, 900,
             L"%ls\nCode %#lx\n\nThe details were copied: paste them (Ctrl+V) to whoever helps you with "
             L"this.\n\nRepair sets the files up again and starts with clean settings, so you have to sign in again.",
             first, code);
    copy_to_clipboard(text);
    free(text);
    static const wchar_t *const buttons[] = {L"Try again", L"Repair", L"Close"};
    wchar_t title[64];
    swprintf(title, 64, L"%ls %ls", g_app->title, shown ? L"stopped" : L"could not start");
    int answer = ask_player(title, name_text, 3, buttons);
    return answer == 0 ? AGAIN : answer == 1 ? REPAIR : DONE;
}

static LONG CALLBACK report_launcher_crash(EXCEPTION_POINTERS *exception) {
    char text[200];
    snprintf(text, sizeof text, "The starter crashed (%#lx at %p). Take a photo of this message.",
             exception->ExceptionRecord->ExceptionCode,
             (void *)((char *)exception->ExceptionRecord->ExceptionAddress - (char *)GetModuleHandleW(NULL)));
    if (!is_background_test()) {
        MessageBoxA(NULL, text, g_app->name, MB_ICONERROR);
    }
    ExitProcess(1);
}

static int run_roblox(const wchar_t *place) {
    char id[32], event_name[64];
    static int count;
    snprintf(id, sizeof id, "%lu-%d", GetCurrentProcessId(), ++count);
    wchar_t own_path[MAX_PATH];
    GetModuleFileNameW(NULL, own_path, MAX_PATH);
    HANDLE events[2];
    for (int i = 0; i < 2; i++) {
        snprintf(event_name, sizeof event_name, "MacRoblox-%s-%d", id, i);
        events[i] = CreateEventA(NULL, TRUE, FALSE, event_name);
    }
    SetEnvironmentVariableA("ROBLOX_RUN_ID", id);
    create_loading_status(id);
    char log[MAX_PATH + 40];
    snprintf(log, sizeof log, "%s\\macload.log", g_data_folder);
    DeleteFileA(log);
    STARTUPINFOW startup_info = {.cb = sizeof startup_info};
    PROCESS_INFORMATION process_info;
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits = {
        .BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK};
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &job_limits, sizeof job_limits);
    AllowSetForegroundWindow(ASFW_ANY);
    wchar_t command[MAX_PATH + 1050];
    if (*place) {
        swprintf(command, MAX_PATH + 1050, L"\"%ls\" --studio \"%ls\"", own_path, place);
    } else {
        swprintf(command, MAX_PATH + 1050, L"\"%ls\"%ls", own_path, g_app == &studio ? L" --studio" : L"");
    }
    if (!CreateProcessW(own_path, command, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &startup_info,
                        &process_info)) {
        DWORD error = GetLastError();
        CloseHandle(job);
        show_launcher(0);
        return show_problem(0xE0000000 | error, 0);
    }
    AssignProcessToJobObject(job, process_info.hProcess);
    ResumeThread(process_info.hThread);
    CloseHandle(process_info.hThread);
    g_roblox_process = process_info.hProcess;
    ULONGLONG started = GetTickCount64(), ask_again_at = started + 90000;
    int shown = 0, next = DONE;
    DWORD code = 0;
    for (;;) {
        HANDLE handles[2] = {process_info.hProcess, events[0]};
        DWORD waited = WaitForMultipleObjects(shown ? 1 : 2, handles, FALSE, shown ? INFINITE : 30);
        if (waited == WAIT_OBJECT_0) {
            break;
        }
        if (waited == WAIT_OBJECT_0 + 1) {
            shown = 1;
            keep_roblox_update();
            set_status(NULL, 1000);
            show_launcher(0);
            continue;
        }
        show_loading_file();
        ULONGLONG milliseconds = GetTickCount64() - started;
        set_status(milliseconds > 25000 ? L"Still starting. The first time can take a minute..." : starting_message(),
                   (int)(milliseconds * 1000 / (milliseconds + 4000)));
        if (g_stop_requested) {
            TerminateProcess(process_info.hProcess, 0);
            WaitForSingleObject(process_info.hProcess, 5000);
            goto out;
        }
        if (GetTickCount64() > ask_again_at) {
            ask_again_at = GetTickCount64() + 90000;
            if (is_background_test()) {
                continue;
            }
            static const wchar_t *const buttons[] = {L"Keep waiting", L"Stop and show what happened"};
            if (ask_player(L"Startup is taking a long time", L"No window has opened yet.", 2, buttons)) {
                TerminateProcess(process_info.hProcess, 0xDEAD);
                WaitForSingleObject(process_info.hProcess, 5000);
                break;
            }
        }
    }
    GetExitCodeProcess(process_info.hProcess, &code);
    show_launcher(0);
    if (code == 1 && g_app == &player) {
        next = DONE;
    } else if (WaitForSingleObject(events[1], 0) == WAIT_OBJECT_0) {
        next = DONE;
    } else if (!shown && undo_roblox_update()) {
        next = AGAIN;
    } else if (code || !shown) {
        next = show_problem(code, shown);
    }
out:
    if (is_background_test() && code) {
        ExitProcess(code);
    }
    g_roblox_process = NULL;
    CloseHandle(process_info.hProcess);
    CloseHandle(job);
    for (int i = 0; i < 2; i++) {
        CloseHandle(events[i]);
    }
    return next;
}

void start_launcher(const char *place) {
    if (g_app == &studio && !studio_marker(GetCurrentProcessId(), 1)) {
        stop_with_error("cannot mark the Studio process (error %lu)", GetLastError());
    }
    if (getenv("ROBLOX_RUN_ID")) {
        const char *text = getenv("ROBLOX_TEST_EXIT_CODE");
        if (text) {
            ExitProcess((UINT)atoi(text));
        }
        return;
    }
    SetUnhandledExceptionFilter(report_launcher_crash);
    if (!is_background_test() || getenv("ROBLOX_SHOW_LAUNCHER_IN_TESTS")) {
        HANDLE ready = CreateEventW(0, 1, 0, 0), thread = CreateThread(NULL, 0, launcher_window_thread, ready, 0, NULL);
        if (thread) {
            WaitForSingleObject(ready, 3000);
            CloseHandle(thread);
        }
        if (!is_background_test() && !close_other_copies()) {
            ExitProcess(0);
        }
    }
    int is_retry = 0;
    wchar_t document[1024] = L"";
    for (;;) {
        if (!find_mac_files()) {
            if (is_background_test()) {
                stop_with_error("the Mac files are missing");
            }
            show_launcher(0);
            static const wchar_t *const buttons[] = {L"OK"};
            wchar_t message[400];
            swprintf(message, 400,
                     L"Copy the complete %ls Mac program again, or put the Mac files in a \"%hs\" folder beside "
                     L"this program.",
                     g_app->title, g_app->macdata);
            ask_player(L"The macOS files are missing", message, 1, buttons);
            ExitProcess(1);
        }
        show_launcher(1);
        if (!is_retry) {
            start_graphics_check();
            update_roblox();
            if (!stopped() && g_app == &studio && !app_installed()) {
                const char *message = "Roblox Studio for Mac is not installed. Allow updates, check your internet "
                                      "connection and make sure at least 2 GB of free space is available.";
                if (is_background_test()) {
                    stop_with_error("%s", message);
                }
                show_launcher(0);
                MessageBoxA(NULL, message, g_app->name, MB_ICONERROR);
                ExitProcess(1);
            }
            if (stopped() || !prepare_graphics() || stopped()) {
                ExitProcess(0);
            }
        }
        if (place && !*document) {
            prepare_studio_place(place, document, 1024);
        }
        set_status(starting_message(), 0);
        int next = run_roblox(document);
        if (next == DONE) {
            ExitProcess(0);
        }
        if (next == REPAIR) {
            show_launcher(1);
            set_status(L"Repairing...", 0);
            repair_files();
        }
        is_retry = next != REPAIR;
        g_stop_requested = 0;
    }
}
