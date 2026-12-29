#include "app.h"
#include "functions.h"
#include <winhttp.h>

#define VERSION_HOST L"clientsettingscdn.roblox.com"

typedef struct {
    char number[64];
    char upload[64];
} RobloxVersion;

static char g_new_upload[64];
static int packing;

static void update_bundle(char *path, size_t size, const char *suffix) {
    snprintf(path, size, "%s\\update\\%s.app%s", g_files_dir, g_app->binary, suffix);
}

static int read_text_file(const char *path, char *text, size_t size) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        return 0;
    }
    size_t length = fread(text, 1, size - 1, file);
    fclose(file);
    text[length] = 0;
    return 1;
}

static int read_app_version(const char *plist_path, char *version, size_t size) {
    char text[16384];
    if (!read_text_file(plist_path, text, sizeof text)) {
        return 0;
    }
    char *key = strstr(text, "<key>CFBundleShortVersionString</key>");
    char *start = key ? strstr(key, "<string>") : NULL;
    char *end = start ? strstr(start, "</string>") : NULL;
    if (!end) {
        return 0;
    }
    start += strlen("<string>");
    snprintf(version, size, "%.*s", (int)(end - start), start);
    return 1;
}

static int newer(const char *version, const char *other) {
    for (;;) {
        char *next, *after;
        long a = strtol(version, &next, 10), b = strtol(other, &after, 10);
        if (a != b || (!*next && !*after)) {
            return a > b;
        }
        version = *next ? next + 1 : next;
        other = *after ? after + 1 : after;
    }
}

static void pendingfile(char *path) {
    snprintf(path, MAX_PATH * 2, "%s\\pending.txt", g_files_dir);
}

void clearpending(void) {
    char path[MAX_PATH * 2];
    pendingfile(path);
    DeleteFileA(path);
    g_new_upload[0] = 0;
}

static void loadpending(void) {
    char path[MAX_PATH * 2], previous[MAX_PATH * 2];
    pendingfile(path);
    app_path(previous, sizeof previous, ".previous");
    if (!file_exists(previous) || !read_text_file(path, g_new_upload, sizeof g_new_upload)) {
        g_new_upload[0] = 0;
    }
}

static void savepending(const char *upload) {
    char path[MAX_PATH * 2];
    pendingfile(path);
    snprintf(g_new_upload, sizeof g_new_upload, "%s", upload);
    FILE *file = fopen(path, "wb");
    if (file) {
        fputs(upload, file);
        fclose(file);
    }
}

int read_roblox_version(char *version, size_t size) {
    char path[MAX_PATH * 2];
    app_path(path, sizeof path, "\\Contents\\Info.plist");
    return read_app_version(path, version, size);
}

int app_installed(void) {
    char path[MAX_PATH * 2], executable[80];
    snprintf(executable, sizeof executable, "\\Contents\\MacOS\\%s", g_app->binary);
    app_path(path, sizeof path, executable);
    DWORD attributes = GetFileAttributesA(path);
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static int read_json_value(const char *json, const char *key, char *value, size_t size) {
    char pattern[64];
    snprintf(pattern, sizeof pattern, "\"%s\":\"", key);
    const char *start = strstr(json, pattern);
    if (!start) {
        return 0;
    }
    start += strlen(pattern);
    size_t length = strspn(start, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
    if (!length || length >= size || start[length] != '"') {
        return 0;
    }
    memcpy(value, start, length);
    value[length] = 0;
    return 1;
}

typedef struct {
    HINTERNET session, connection, request;
    uint64_t size;
} Download;

static void close_download(Download *download) {
    if (download->request) {
        WinHttpCloseHandle(download->request);
    }
    if (download->connection) {
        WinHttpCloseHandle(download->connection);
    }
    if (download->session) {
        WinHttpCloseHandle(download->session);
    }
    memset(download, 0, sizeof *download);
}

static int open_download(Download *download, const wchar_t *host, const wchar_t *path) {
    memset(download, 0, sizeof *download);
    download->session = WinHttpOpen(L"MacRoblox", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!download->session) {
        return 0;
    }
    WinHttpSetTimeouts(download->session, 3000, 3000, 5000, 10000);
    download->connection = WinHttpConnect(download->session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (download->connection) {
        download->request =
            WinHttpOpenRequest(download->connection, L"GET", path, NULL, NULL, NULL, WINHTTP_FLAG_SECURE);
    }
    DWORD status = 0, status_size = sizeof status;
    if (!download->request || !WinHttpSendRequest(download->request, NULL, 0, NULL, 0, 0, 0) ||
        !WinHttpReceiveResponse(download->request, NULL) ||
        !WinHttpQueryHeaders(download->request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status,
                             &status_size, NULL) ||
        status != 200) {
        close_download(download);
        return 0;
    }
    wchar_t length[32];
    DWORD length_size = sizeof length;
    if (WinHttpQueryHeaders(download->request, WINHTTP_QUERY_CONTENT_LENGTH, NULL, length, &length_size, NULL)) {
        download->size = _wcstoui64(length, NULL, 10);
    }
    return 1;
}

static int fetch_latest_version(RobloxVersion *latest) {
    Download download;
    char json[2048];
    DWORD length = 0, bytes_read = 0;
    if (!open_download(&download, VERSION_HOST, g_app->version_path)) {
        return 0;
    }
    while (length < sizeof json - 1 &&
           WinHttpReadData(download.request, json + length, (DWORD)sizeof json - 1 - length, &bytes_read) &&
           bytes_read) {
        length += bytes_read;
    }
    json[length] = 0;
    close_download(&download);
    return read_json_value(json, "version", latest->number, sizeof latest->number) &&
           read_json_value(json, "clientVersionUpload", latest->upload, sizeof latest->upload);
}

int downloadfile(const wchar_t *const *hosts, int count, const wchar_t *url_path, const char *target,
                 const wchar_t *label) {
    Download download;
    wchar_t status[200];
    int index = 0;
    while (index < count && !open_download(&download, hosts[index], url_path)) {
        index++;
    }
    if (index == count) {
        return 0;
    }
    FILE *file = fopen(target, "wb");
    uint8_t *buffer = malloc(1 << 20);
    uint64_t received = 0;
    DWORD bytes_read = 0;
    int is_good = file && buffer;
    while (is_good && (is_good = !stopped() && WinHttpReadData(download.request, buffer, 1 << 20, &bytes_read)) &&
           bytes_read) {
        is_good = fwrite(buffer, 1, bytes_read, file) == bytes_read;
        received += bytes_read;
        int progress = download.size ? (int)(received * 800 / download.size) : 0;
        swprintf(status, 200, L"%ls: %llu of %llu MB", label, received >> 20, download.size >> 20);
        set_status(status, progress);
    }
    if (file && fclose(file)) {
        is_good = 0;
    }
    free(buffer);
    uint64_t expected = download.size;
    close_download(&download);
    return is_good && received && (!expected || received == expected);
}

static int download_roblox(const RobloxVersion *version, const char *zip_path) {
    static const wchar_t *const hosts[] = {L"setup-aws.rbxcdn.com", L"setup.rbxcdn.com"};
    wchar_t url_path[160], label[160];
    swprintf(url_path, 160, L"/mac/%hs-%hs", version->upload, g_app->archive);
    swprintf(label, 160, L"Updating %ls to %hs", g_app->title, version->number[0] ? version->number : version->upload);
    return downloadfile(hosts, 2, url_path, zip_path, label);
}

static int run_and_wait(const char *command, const char *folder) {
    char line[MAX_PATH * 3];
    snprintf(line, sizeof line, "%s", command);
    STARTUPINFOA startup_info = {.cb = sizeof startup_info};
    PROCESS_INFORMATION process_info;
    DWORD code = 1;
    if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, folder, &startup_info, &process_info)) {
        return 0;
    }
    WaitForSingleObject(process_info.hProcess, 600000);
    GetExitCodeProcess(process_info.hProcess, &code);
    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
    return code == 0;
}

static int check_binary(const char *path, int executable) {
    wchar_t wide[MAX_PATH * 2];
    uint32_t type = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, MAX_PATH * 2) ? macho_file_type(wide) : 0;
    if (!type || (executable && type != MH_EXECUTE)) {
        LOG_ERROR("missing or invalid x86_64 binary: %s", path);
        return 0;
    }
    return 1;
}

static int extract_roblox(const RobloxVersion *version, const char *folder) {
    char windows[MAX_PATH], command[MAX_PATH * 3], path[MAX_PATH * 2], number[64];
    GetWindowsDirectoryA(windows, sizeof windows);
    const char *omit = g_app == &studio ? " --exclude=Qt*.framework/Qt* --exclude=Qt*.framework/Resources"
                                          " --exclude=Qt*.framework/Versions/Current"
                                        : "";
    snprintf(command, sizeof command, "\"%s\\System32\\tar.exe\" -xf \"%s\"%s", windows, g_app->archive, omit);
    if (!run_and_wait(command, folder)) {
        LOG_ERROR("cannot unpack %s", g_app->archive);
        return 0;
    }
    char executable[80];
    snprintf(executable, sizeof executable, "\\Contents\\MacOS\\%s", g_app->binary);
    update_bundle(path, sizeof path, executable);
    if (!check_binary(path, 1)) {
        return 0;
    }
    update_bundle(path, sizeof path, "\\Contents\\Info.plist");
    if (!read_app_version(path, number, sizeof number) || (version->number[0] && strcmp(number, version->number))) {
        LOG_ERROR("invalid %s version in %s", g_app->name, path);
        return 0;
    }
    if (g_app == &studio) {
        static const char *const required[] = {"\\Contents\\Frameworks\\QtCore.framework\\Versions\\5\\QtCore",
                                               "\\Contents\\Frameworks\\QtGui.framework\\Versions\\5\\QtGui",
                                               "\\Contents\\Frameworks\\QtWidgets.framework\\Versions\\5\\QtWidgets",
                                               "\\Contents\\Plugins\\Qt5\\platforms\\libqcocoa.dylib",
                                               "\\Contents\\MacOS\\libfbxsdk.dylib"};
        for (size_t i = 0; i < sizeof required / sizeof *required; i++) {
            update_bundle(path, sizeof path, required[i]);
            if (!check_binary(path, 0)) {
                return 0;
            }
        }
    }
    snprintf(executable, sizeof executable, "\\Contents\\MacOS\\%sInstaller.app", g_app->binary);
    update_bundle(path, sizeof path, executable);
    delete_folder(path);
    update_bundle(path, sizeof path, "\\Contents\\Resources\\shaders\\shaders_metal_osx.pack");
    DeleteFileA(path);
    if (!packing) {
        update_bundle(path, sizeof path, "");
        snprintf(command, sizeof command, "\"%s\\System32\\compact.exe\" /c /i /q /s /exe:xpress16k", windows);
        run_and_wait(command, path);
    }
    return 1;
}

static int put_in_place(void) {
    char app[MAX_PATH * 2], previous[MAX_PATH * 2], failed[MAX_PATH * 2], fresh[MAX_PATH * 2];
    app_path(app, sizeof app, "");
    app_path(previous, sizeof previous, ".previous");
    app_path(failed, sizeof failed, ".failed");
    update_bundle(fresh, sizeof fresh, "");
    const char *aside = g_new_upload[0] && file_exists(previous) ? failed : previous;
    delete_folder(aside);
    int had_one = file_exists(app);
    if (had_one && !MoveFileA(app, aside)) {
        return 0;
    }
    if (!MoveFileA(fresh, app)) {
        if (had_one) {
            MoveFileA(aside, app);
        }
        return 0;
    }
    if (aside == failed) {
        delete_folder(failed);
    }
    return 1;
}

static int has_free_space(void) {
    ULARGE_INTEGER available;
    uint64_t needed = g_app == &studio ? 2ull << 30 : 900ull << 20;
    return !GetDiskFreeSpaceExA(g_files_dir, &available, NULL, NULL) || available.QuadPart > needed;
}

static int is_skipped(const RobloxVersion *version) {
    char path[MAX_PATH * 2], text[64];
    snprintf(path, sizeof path, "%s\\skipped_version.txt", g_files_dir);
    return read_text_file(path, text, sizeof text) && !strcmp(text, version->upload);
}

static int fetchroblox(const RobloxVersion *version) {
    char folder[MAX_PATH * 2], zip_path[MAX_PATH * 2];
    snprintf(folder, sizeof folder, "%s\\update", g_files_dir);
    delete_folder(folder);
    if (!CreateDirectoryA(folder, NULL)) {
        LOG_ERROR("cannot prepare %s (error %lu)", folder, GetLastError());
        return 0;
    }
    snprintf(zip_path, sizeof zip_path, "%s\\%s", folder, g_app->archive);
    int is_ready = download_roblox(version, zip_path);
    if (is_ready) {
        set_status(L"Unpacking the new version...", 850);
        is_ready = extract_roblox(version, folder) && put_in_place();
    }
    if (!is_ready && !stopped()) {
        LOG_ERROR("could not install %s %s", g_app->name, version->upload);
    }
    delete_folder(folder);
    return is_ready;
}

int latestupload(char *upload, size_t size) {
    RobloxVersion latest;
    if (!fetch_latest_version(&latest)) {
        return 0;
    }
    snprintf(upload, size, "%s", latest.upload);
    return 1;
}

int installroblox(const char *upload) {
    RobloxVersion version = {0};
    snprintf(version.upload, sizeof version.upload, "%s", upload);
    g_new_upload[0] = 0;
    packing = 1;
    return fetchroblox(&version);
}

void update_roblox(void) {
    char installed[64] = "none", preview[64], path[MAX_PATH * 2];
    RobloxVersion latest;
    loadpending();
    if (getenv("ROBLOX_NO_UPDATE") || (is_background_test() && !getenv("ROBLOX_UPDATE_IN_TESTS"))) {
        return;
    }
    set_status(g_app == &studio ? L"Looking for a new version of Roblox Studio..."
                                : L"Looking for a new version of Roblox...",
               0);
    if (app_installed()) {
        read_roblox_version(installed, sizeof installed);
    }
    if (!fetch_latest_version(&latest)) {
        LOG_WARNING("cannot look up the newest %s", g_app->name);
        return;
    }
    snprintf(path, sizeof path, "%s\\dyld-mini\\preview.txt", g_files_dir);
    if (!strcmp(installed, latest.number)) {
        DeleteFileA(path);
        return;
    }
    if (is_skipped(&latest)) {
        return;
    }
    if (!has_free_space()) {
        LOG_WARNING("not enough space to update %s", g_app->name);
        return;
    }
    if (read_text_file(path, preview, sizeof preview) && !strcmp(preview, installed) &&
        newer(installed, latest.number)) {
        return;
    }
    snprintf(path, sizeof path, "%s\\Applications", g_mac_root);
    CreateDirectoryA(path, NULL);
    if (fetchroblox(&latest)) {
        savepending(latest.upload);
    }
}

int undo_roblox_update(void) {
    char app[MAX_PATH * 2], previous[MAX_PATH * 2], failed[MAX_PATH * 2], path[MAX_PATH * 2];
    if (!g_new_upload[0]) {
        return 0;
    }
    app_path(app, sizeof app, "");
    app_path(previous, sizeof previous, ".previous");
    app_path(failed, sizeof failed, ".failed");
    if (!file_exists(previous) || !MoveFileA(app, failed)) {
        return 0;
    }
    if (!MoveFileA(previous, app)) {
        MoveFileA(failed, app);
        return 0;
    }
    delete_folder(failed);
    snprintf(path, sizeof path, "%s\\skipped_version.txt", g_files_dir);
    FILE *file = fopen(path, "wb");
    if (file) {
        fputs(g_new_upload, file);
        fclose(file);
    }
    clearpending();
    return 1;
}

void keep_roblox_update(void) {
    char previous[MAX_PATH * 2];
    app_path(previous, sizeof previous, ".previous");
    delete_folder(previous);
    clearpending();
}
