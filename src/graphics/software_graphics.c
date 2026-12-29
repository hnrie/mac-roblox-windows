#include "app.h"
#include "functions.h"
#include <bcrypt.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>

#define SWITCH_NAME "ROBLOX_SOFTWARE_GRAPHICS"
#define GRAPHICS_CHECK_WAIT_MS 20000

typedef struct {
    int is_usable;
    char card_name[256];
} GraphicsCheck;

static GraphicsCheck g_check = {.is_usable = 1};
static HANDLE g_check_thread;

static int hasfile(const char *path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    return GetFileAttributesExA(path, GetFileExInfoStandard, &data) && (data.nFileSizeHigh || data.nFileSizeLow);
}

static void get_driver_path(char *path, size_t size, const char *name) {
    char local_app_data[MAX_PATH], packed[MAX_PATH * 2];
    snprintf(packed, sizeof packed, "%s\\dyld-mini\\software_graphics\\libgallium_wgl.dll", g_files_dir);
    if (g_files_dir[0] && hasfile(packed)) {
        snprintf(path, size, "%s\\dyld-mini\\software_graphics\\%s", g_files_dir, name);
        return;
    }
    GetEnvironmentVariableA("LOCALAPPDATA", local_app_data, sizeof local_app_data);
    snprintf(path, size, "%s\\%s\\software_graphics\\%s", local_app_data, g_app->profile, name);
}

static int can_create_mac_context(HDC device_context) {
    static const int format_attributes[] = {WGL_DRAW_TO_WINDOW_ARB,
                                            1,
                                            WGL_SUPPORT_OPENGL_ARB,
                                            1,
                                            WGL_DOUBLE_BUFFER_ARB,
                                            1,
                                            WGL_ACCELERATION_ARB,
                                            WGL_FULL_ACCELERATION_ARB,
                                            WGL_PIXEL_TYPE_ARB,
                                            WGL_TYPE_RGBA_ARB,
                                            WGL_COLOR_BITS_ARB,
                                            32,
                                            WGL_ALPHA_BITS_ARB,
                                            8,
                                            WGL_DEPTH_BITS_ARB,
                                            24,
                                            WGL_STENCIL_BITS_ARB,
                                            8,
                                            0};
    static const int context_attributes[] = {
        WGL_CONTEXT_MAJOR_VERSION_ARB,    4, WGL_CONTEXT_MINOR_VERSION_ARB, 1, WGL_CONTEXT_PROFILE_MASK_ARB,
        WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0};
    PFNWGLCHOOSEPIXELFORMATARBPROC choose_format = (void *)wglGetProcAddress("wglChoosePixelFormatARB");
    PFNWGLCREATECONTEXTATTRIBSARBPROC create_context = (void *)wglGetProcAddress("wglCreateContextAttribsARB");
    int format;
    UINT format_count = 0;
    if (!choose_format || !create_context ||
        !choose_format(device_context, format_attributes, NULL, 1, &format, &format_count) || !format_count) {
        return 0;
    }
    HGLRC context = create_context(device_context, NULL, context_attributes);
    if (!context) {
        return 0;
    }
    wglDeleteContext(context);
    return 1;
}

static DWORD WINAPI check_graphics_thread(LPVOID context) {
    (void)context;
    PIXELFORMATDESCRIPTOR format = {sizeof format, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                    PFD_TYPE_RGBA, 32};
    format.cAlphaBits = 8;
    format.cDepthBits = 24;
    format.cStencilBits = 8;
    HWND window = CreateWindowW(L"STATIC", L"", WS_POPUP, 0, 0, 8, 8, 0, 0, 0, 0);
    HDC device_context = GetDC(window);
    SetPixelFormat(device_context, ChoosePixelFormat(device_context, &format), &format);
    HGLRC basic_context = wglCreateContext(device_context);
    if (getenv("ROBLOX_TEST_NO_GRAPHICS")) {
        g_check.is_usable = 0;
    } else if (basic_context && wglMakeCurrent(device_context, basic_context)) {
        const char *name = (const char *)glGetString(GL_RENDERER);
        snprintf(g_check.card_name, sizeof g_check.card_name, "%s", name ? name : "unknown");
        g_check.is_usable = can_create_mac_context(device_context);
        wglMakeCurrent(NULL, NULL);
    } else {
        g_check.is_usable = 0;
    }
    if (basic_context) {
        wglDeleteContext(basic_context);
    }
    ReleaseDC(window, device_context);
    DestroyWindow(window);
    return 0;
}

void start_graphics_check(void) {
    if (!getenv(SWITCH_NAME)) {
        g_check_thread = CreateThread(NULL, 0, check_graphics_thread, NULL, 0, NULL);
    }
}

static int needs_software_graphics(void) {
    if (g_check_thread) {
        int is_finished = WaitForSingleObject(g_check_thread, GRAPHICS_CHECK_WAIT_MS) == WAIT_OBJECT_0;
        CloseHandle(g_check_thread);
        g_check_thread = NULL;
        return is_finished && !g_check.is_usable;
    }
    return getenv(SWITCH_NAME) != NULL;
}

static int write_driver_file(const char *path, const uint8_t *data, uint32_t size) {
    DWORD bytes_written = 0;
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int is_good = WriteFile(file, data, size, &bytes_written, NULL) && bytes_written == size;
    CloseHandle(file);
    return is_good;
}

static int hashfile(const char *path, char *text) {
    BCRYPT_ALG_HANDLE algorithm;
    BCRYPT_HASH_HANDLE hash;
    uint8_t digest[32];
    int is_good = 0;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0)) {
        return 0;
    }
    FILE *file = fopen(path, "rb");
    uint8_t *buffer = malloc(1 << 20);
    if (file && buffer && !BCryptCreateHash(algorithm, &hash, NULL, 0, NULL, 0, 0)) {
        size_t length;
        is_good = 1;
        while (is_good && (length = fread(buffer, 1, 1 << 20, file)) > 0) {
            is_good = !BCryptHashData(hash, buffer, (ULONG)length, 0);
        }
        is_good = is_good && !ferror(file) && !BCryptFinishHash(hash, digest, sizeof digest, 0);
        BCryptDestroyHash(hash);
    }
    if (file) {
        fclose(file);
    }
    free(buffer);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    for (int i = 0; is_good && i < 32; i++) {
        sprintf(text + i * 2, "%02x", digest[i]);
    }
    return is_good;
}

static int runin(const char *folder, const char *command) {
    char line[MAX_PATH * 4];
    snprintf(line, sizeof line, "%s", command);
    STARTUPINFOA startup_info = {.cb = sizeof startup_info};
    PROCESS_INFORMATION process_info;
    DWORD code = 1;
    if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, folder, &startup_info,
                        &process_info)) {
        return 0;
    }
    WaitForSingleObject(process_info.hProcess, 600000);
    GetExitCodeProcess(process_info.hProcess, &code);
    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
    return code == 0;
}

static int extractdrivers(const char *folder) {
    char system[MAX_PATH], programs[MAX_PATH] = "C:\\Program Files", command[MAX_PATH * 3];
    GetSystemDirectoryA(system, sizeof system);
    snprintf(command, sizeof command,
             "\"%s\\tar.exe\" -xf mesa.7z x64/opengl32.dll x64/libgallium_wgl.dll", system);
    if (runin(folder, command)) {
        return 1;
    }
    GetEnvironmentVariableA("ProgramFiles", programs, sizeof programs);
    snprintf(command, sizeof command,
             "\"%s\\7-Zip\\7z.exe\" x -y mesa.7z x64\\opengl32.dll x64\\libgallium_wgl.dll", programs);
    return runin(folder, command);
}

const char *fetchdrivers(const char *folder) {
    static const wchar_t *const hosts[] = {L"github.com"};
    char archive[MAX_PATH * 2], inner[MAX_PATH * 2], opengl_path[MAX_PATH * 2], driver_path[MAX_PATH * 2],
        digest[65] = "";
    snprintf(opengl_path, sizeof opengl_path, "%s\\opengl32.dll", folder);
    snprintf(driver_path, sizeof driver_path, "%s\\libgallium_wgl.dll", folder);
    if (hasfile(opengl_path) && hasfile(driver_path)) {
        return NULL;
    }
    snprintf(archive, sizeof archive, "%s\\mesa.7z", folder);
    create_folders(archive);
    if (!downloadfile(hosts, 1,
                      L"/pal1000/mesa-dist-win/releases/download/26.3.2/mesa3d-26.3.2-release-msvc.7z", archive,
                      L"Downloading slow-mode graphics")) {
        return "the download failed";
    }
    if (!hashfile(archive, digest) ||
        strcmp(digest, "c84f03ab5732298821e9d72c9d459f5301a1f1a98ce9a195f0e5fabfc8056d08")) {
        DeleteFileA(archive);
        return "the download is damaged";
    }
    int is_good = extractdrivers(folder);
    DeleteFileA(archive);
    if (!is_good) {
        return "the download could not be unpacked";
    }
    snprintf(inner, sizeof inner, "%s\\x64\\libgallium_wgl.dll", folder);
    is_good = MoveFileExA(inner, driver_path, MOVEFILE_REPLACE_EXISTING);
    snprintf(inner, sizeof inner, "%s\\x64\\opengl32.dll", folder);
    is_good = is_good && MoveFileExA(inner, opengl_path, MOVEFILE_REPLACE_EXISTING);
    snprintf(inner, sizeof inner, "%s\\x64", folder);
    RemoveDirectoryA(inner);
    return is_good ? NULL : "the files could not be moved into place";
}

static int does_player_accept_slow_mode(void) {
    static const wchar_t *const buttons[] = {L"Start anyway", L"Close"};
    char marker_path[MAX_PATH * 2];
    wchar_t text[700];
    get_driver_path(marker_path, sizeof marker_path, "accepted.txt");
    if (is_background_test() || file_exists(marker_path)) {
        return 1;
    }
    swprintf(
        text, 700,
        L"The graphics card here (%hs) does not offer the OpenGL version %ls needs, so the processor has to "
        L"draw the picture. The menus work, but 3D scenes can be very slow.\n\nOn a normal PC, updating the graphics "
        L"driver usually fixes this. In a virtual machine this is as good as it gets.",
        g_check.card_name, g_app->title);
    if (ask_player(g_app == &studio ? L"Roblox Studio will run in slow mode" : L"Roblox will run in slow mode", text, 2,
                   buttons)) {
        return 0;
    }
    write_driver_file(marker_path, (const uint8_t *)"1", 1);
    return 1;
}

int prepare_graphics(void) {
    if (!needs_software_graphics()) {
        SetEnvironmentVariableA(SWITCH_NAME, NULL);
        return 1;
    }
    set_status(L"Preparing slow mode (drawing with the processor)...", 0);
    char folder[MAX_PATH * 2];
    get_driver_path(folder, sizeof folder, "");
    folder[strlen(folder) - 1] = 0;
    const char *problem = fetchdrivers(folder);
    if (problem) {
        if (stopped()) {
            return 0;
        }
        if (is_background_test()) {
            stop_with_error("slow-mode graphics: %s", problem);
        }
        LOG_ERROR("slow-mode graphics: %s", problem);
        static const wchar_t *const buttons[] = {L"Close"};
        ask_player(g_app == &studio ? L"This graphics card cannot run Roblox Studio"
                                    : L"This graphics card cannot run Roblox",
                   L"It does not offer OpenGL 4.1, and the files for drawing with the processor could not be "
                   L"downloaded. Check the internet connection and the free disk space.",
                   1, buttons);
        return 0;
    }
    if (!does_player_accept_slow_mode()) {
        return 0;
    }
    SetEnvironmentVariableA(SWITCH_NAME, "1");
    SetEnvironmentVariableA("ROBLOX_NO_TEXTURE_FILTER", "1");
    SetEnvironmentVariableA("GALLIUM_DRIVER", "llvmpipe");
    return 1;
}

int is_software_graphics(void) {
    return getenv(SWITCH_NAME) != NULL;
}

void load_software_graphics(void) {
    char path[MAX_PATH * 2];
    if (!is_software_graphics()) {
        return;
    }
    SetEnvironmentVariableA("GALLIUM_DRIVER", "llvmpipe");
    get_driver_path(path, sizeof path, "opengl32.dll");
    if (!LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH)) {
        stop_with_error("The files for drawing with the processor could not be loaded (error %lu).", GetLastError());
    }
    LOG_INFO("gl: drawing with the processor");
}
