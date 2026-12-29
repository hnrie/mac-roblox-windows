#include "app.h"
#include "functions.h"
#include "kernel.h"
#include "modes.h"
#include <wchar.h>

#define SETTINGS_FOLDER "\\Users\\player\\Library\\Roblox"
#define UNLIMITED_FPS "5000"

typedef struct {
    const char *cache_path;
    const char *data_folder;
    const char *program;
    int argument_count;
    char **arguments;
    int check_imports_only;
} StartOptions;

extern MacImage *g_main_image;
extern int g_unresolved_count;

char g_files_dir[MAX_PATH];
int g_is_packed;
char g_data_folder[MAX_PATH];
static char g_cache_path[MAX_PATH];

static void print_usage(void) {
    fprintf(stderr, "usage: macload [--studio] [place.rbxl|place.rbxlx]\n"
                    "       macload --root <macOS root dir> --cache <dyld_shared_cache_x86_64h> --data <dir> "
                    "[--bind-only] [-v] <mac path of executable> [args...]\n"
                    "       macload --pack <mac files> <program.exe> <out.exe> [version-upload] [live|beta]\n"
                    "       macload --replace <packed.exe> <program.exe> <out.exe>\n"
                    "       macload [--studio] --test <program.exe> [screenshot.png]\n");
    ExitProcess(2);
}

static void use_cache_file(const char *path) {
    snprintf(g_cache_path, sizeof g_cache_path, "%s", path);
    snprintf(g_mac_root, sizeof g_mac_root, "%s\\root", g_files_dir);
}

static int find_files_nearby(void) {
    char parent[64];
    snprintf(parent, sizeof parent, "..\\%s", g_app->macdata);
    const char *const folders[] = {g_app->macdata, parent, "..\\..\\mac-native-data", "..\\..\\..\\mac-native-data",
                                   "..\\mac-native-data"};
    size_t count = g_app == &studio ? 2 : sizeof folders / sizeof *folders;
    static const char *const cache_folders[] = {"dyld-mini", "dyld-slim", "dyld"};
    char own_folder[MAX_PATH];
    GetModuleFileNameA(NULL, own_folder, sizeof own_folder);
    *strrchr(own_folder, '\\') = 0;
    for (size_t i = 0; i < count; i++) {
        char folder[MAX_PATH * 2], cache_path[MAX_PATH * 2];
        snprintf(folder, sizeof folder, "%s\\%s", own_folder, folders[i]);
        DWORD length = GetFullPathNameA(folder, MAX_PATH, g_files_dir, NULL);
        if (!length || length >= MAX_PATH) {
            continue;
        }
        for (size_t k = 0; k < sizeof cache_folders / sizeof *cache_folders; k++) {
            snprintf(cache_path, sizeof cache_path, "%s\\%s\\dyld_shared_cache_x86_64h", g_files_dir, cache_folders[k]);
            if (file_exists(cache_path)) {
                use_cache_file(cache_path);
                return 1;
            }
        }
    }
    return 0;
}

int find_mac_files(void) {
    if (!getenv("ROBLOX_FILES_FOLDER") && find_files_nearby()) {
        return file_exists(g_mac_root);
    }
    g_is_packed = open_packed_files(g_files_dir, sizeof g_files_dir);
    if (!g_is_packed) {
        return 0;
    }
    char cache_path[MAX_PATH * 2];
    snprintf(cache_path, sizeof cache_path, "%s\\dyld-mini\\dyld_shared_cache_x86_64h", g_files_dir);
    use_cache_file(cache_path);
    return file_exists(g_cache_path);
}

static void write_resource_file(int resource_id, const char *path) {
    HRSRC resource = FindResourceA(NULL, MAKEINTRESOURCEA(resource_id), (LPCSTR)RT_RCDATA);
    if (!resource) {
        return;
    }
    void *data = LockResource(LoadResource(NULL, resource));
    DWORD bytes_written;
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
    if (file != INVALID_HANDLE_VALUE) {
        WriteFile(file, data, SizeofResource(NULL, resource), &bytes_written, 0);
        CloseHandle(file);
    }
}

static void prepare_data_folder(void) {
    char local_app_data[MAX_PATH];
    DWORD length = GetEnvironmentVariableA("LOCALAPPDATA", local_app_data, sizeof local_app_data);
    if (!length || length >= sizeof local_app_data ||
        snprintf(g_data_folder, sizeof g_data_folder, "%s\\%s", local_app_data, g_app->profile) >= MAX_PATH ||
        (!CreateDirectoryA(g_data_folder, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)) {
        stop_with_error("cannot prepare the %s data folder", g_app->name);
    }
}

static int replace_setting(char *text, size_t capacity, const char *key, const char *value) {
    char *start = strstr(text, key);
    if (!start || strlen(text) + strlen(value) >= capacity) {
        return 0;
    }
    start += strlen(key);
    char *end = strchr(start, '<');
    if (!end) {
        return 0;
    }
    memmove(start + strlen(value), end, strlen(end) + 1);
    memcpy(start, value, strlen(value));
    return 1;
}

static int read_setting(const char *text, const char *key) {
    const char *start = strstr(text, key);
    return start ? atoi(start + strlen(key)) : -1;
}

static void adjust_settings_file(const char *path, int has_weak_graphics, int is_first_start) {
    static const char fps_key[] = "<int name=\"FramerateCap\">";
    static char text[65536];
    FILE *file = fopen(path, "rb");
    if (!file) {
        return;
    }
    size_t length = fread(text, 1, sizeof text - 1, file);
    fclose(file);
    text[length] = 0;
    if (length == sizeof text - 1) {
        return;
    }

    int is_changed = 0, fps = read_setting(text, fps_key);
    if (strstr(text, fps_key) && !has_weak_graphics && (fps <= 0 || fps == 240)) {
        is_changed |= replace_setting(text, sizeof text, fps_key, UNLIMITED_FPS);
    } else if (has_weak_graphics && fps == atoi(UNLIMITED_FPS)) {
        is_changed |= replace_setting(text, sizeof text, fps_key, "240");
    }
    if (has_weak_graphics && is_first_start) {
        is_changed |= replace_setting(text, sizeof text, "<token name=\"SavedQualityLevel\">", "0");
        is_changed |= replace_setting(text, sizeof text, "<int name=\"GraphicsQualityLevel\">", "0");
    }
    if (is_changed && (file = fopen(path, "wb"))) {
        fwrite(text, 1, strlen(text), file);
        fclose(file);
    }
}

static void prepare_roblox_settings(void) {
    char pattern[MAX_PATH * 2], path[MAX_PATH * 3];
    int has_weak_graphics = is_software_graphics() || gpu_memory_mb() < 3000, is_first_start = 0;
    WIN32_FIND_DATAA found;
    snprintf(pattern, sizeof pattern, "%s" SETTINGS_FOLDER "\\GlobalBasicSettings_*.xml", g_mac_root);
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        snprintf(path, sizeof path, "%s" SETTINGS_FOLDER "\\GlobalBasicSettings_13.xml", g_mac_root);
        create_folders(path);
        write_resource_file(104, path);
        is_first_start = 1;
        search = FindFirstFileA(pattern, &found);
    }
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        snprintf(path, sizeof path, "%s" SETTINGS_FOLDER "\\%s", g_mac_root, found.cFileName);
        adjust_settings_file(path, has_weak_graphics, is_first_start);
    } while (FindNextFileA(search, &found));
    FindClose(search);
}

static int place_file(const char *path) {
    const char *ext = strrchr(path, '.');
    return ext && (!_stricmp(ext, ".rbxl") || !_stricmp(ext, ".rbxlx"));
}

void prepare_studio_place(const char *path, wchar_t *guest, int capacity) {
    char source[1024], documents[MAX_PATH * 2], destination[1024], *name = NULL;
    DWORD length = GetFullPathNameA(path, sizeof source, source, &name);
    DWORD attributes = length && length < sizeof source ? GetFileAttributesA(source) : INVALID_FILE_ATTRIBUTES;
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) || !name ||
        !place_file(name) || strchr(name, ':')) {
        stop_with_error("Cannot open the local Studio place: %s", path);
    }
    snprintf(documents, sizeof documents, "%s\\Users\\player\\Documents\\", g_mac_root);
    if (!_strnicmp(source, documents, strlen(documents))) {
        name = source + strlen(documents);
    } else {
        const char *ext = strrchr(name, '.');
        char imported[MAX_PATH];
        create_folders(documents);
        for (unsigned copy = 1;; copy++) {
            int n = copy == 1 ? snprintf(imported, sizeof imported, "%s", name)
                              : snprintf(imported, sizeof imported, "%.*s (%u)%s", (int)(ext - name), name, copy, ext);
            if (n < 0 || n >= (int)sizeof imported) {
                stop_with_error("The Studio place name is too long: %s", name);
            }
            snprintf(destination, sizeof destination, "%s%s", documents, imported);
            if (CopyFileA(source, destination, TRUE)) {
                break;
            }
            DWORD error = GetLastError();
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) {
                stop_with_error("Cannot import %s into %s (error %lu)", name, documents, error);
            }
        }
        name = destination + strlen(documents);
    }
    static const wchar_t prefix[] = L"/Users/player/Documents/";
    int offset = (int)wcslen(prefix);
    if (capacity <= offset ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, guest + offset, capacity - offset)) {
        stop_with_error("The Studio place path is too long");
    }
    wmemcpy(guest, prefix, offset);
    for (wchar_t *p = guest + offset; *p; p++) {
        if (*p == L'\\') {
            *p = L'/';
        }
    }
}

static int prepare_double_click_start(StartOptions *options, char *place) {
    static char program[128], *arguments[] = {program, NULL, NULL};
    snprintf(program, sizeof program, "/Applications/%s/Contents/MacOS/%s", g_app->bundle, g_app->binary);
    g_quiet = !is_background_test();
    prepare_data_folder();
    start_launcher(place);
    if (!find_mac_files()) {
        char message[300];
        snprintf(message, sizeof message,
                 "The macOS system files were not found.\n\nPut a \"%s\" folder (with \"root\" and \"dyld\" "
                 "inside) from your own Mac next to this program.",
                 g_app->macdata);
        if (is_background_test()) {
            stop_with_error("%s", message);
        }
        MessageBoxA(NULL, message, g_app->name, MB_ICONINFORMATION);
        return 0;
    }
    g_quiet = 1;
    if (g_app == &player) {
        prepare_roblox_settings();
    } else {
        static const char *const folders[] = {"Users\\player\\Documents", "Users\\player\\Desktop",
                                              "Users\\player\\Library", "tmp"};
        for (size_t i = 0; i < sizeof folders / sizeof *folders; i++) {
            char path[MAX_PATH * 2];
            snprintf(path, sizeof path, "%s\\%s\\", g_mac_root, folders[i]);
            create_folders(path);
        }
        arguments[1] = place;
    }
    *options = (StartOptions){.cache_path = g_cache_path,
                              .data_folder = g_data_folder,
                              .program = program,
                              .argument_count = place ? 2 : 1,
                              .arguments = arguments};
    return 1;
}

static void read_command_line(StartOptions *options, int argc, char **argv) {
    memset(options, 0, sizeof *options);
    for (int i = 1; i < argc; i++) {
        int has_value = i + 1 < argc;
        if (!strcmp(argv[i], "--root") && has_value) {
            snprintf(g_mac_root, sizeof g_mac_root, "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--cache") && has_value) {
            options->cache_path = argv[++i];
        } else if (!strcmp(argv[i], "--data") && has_value) {
            options->data_folder = argv[++i];
        } else if (!strcmp(argv[i], "--bind-only")) {
            options->check_imports_only = 1;
        } else if (!strcmp(argv[i], "-v")) {
            g_log_level = LEVEL_TRACE;
        } else {
            options->program = argv[i];
            options->argument_count = argc - i;
            options->arguments = argv + i;
            break;
        }
    }
    if (!g_mac_root[0] || !options->cache_path || !options->data_folder || !options->program) {
        print_usage();
    }
    const char *leaf = strrchr(options->program, '/');
    if (!strcmp(leaf ? leaf + 1 : options->program, studio.binary)) {
        g_app = &studio;
    }
    snprintf(g_data_folder, sizeof g_data_folder, "%s", options->data_folder);
}

static void findbeside(char *path, size_t size, const char *cache_path, const char *name) {
    int length = (int)strlen(cache_path);
    while (length > 0 && cache_path[length - 1] != '\\' && cache_path[length - 1] != '/') {
        length--;
    }
    snprintf(path, size, "%.*s%s", length, cache_path, name);
}

static MacImage *load_program_and_libraries(const StartOptions *options) {
    char path[MAX_PATH * 2], host_path[MAX_PATH];
    findbeside(path, sizeof path, options->cache_path, "commpage.bin");
    if (!file_exists(path)) {
        findbeside(path, sizeof path, options->cache_path, "..\\commpage.bin");
    }
    if (!file_exists(path)) {
        snprintf(path, sizeof path, "%s\\commpage.bin", options->data_folder);
    }
    map_commpage(path);

    mac_path_to_host(options->program, host_path, sizeof host_path);
    report_loading_file(options->program);
    MacImage *program = load_macho(options->program, host_path, 1);
    if (!program) {
        stop_with_error("cannot load %s (%s)", options->program, host_path);
    }
    report_loading_file("System/Library/dyld/dyld_shared_cache_x86_64h");
    map_shared_cache(options->cache_path);
    findbeside(path, sizeof path, options->cache_path, "kernel_patches.bin");
    cache_apply_patches(path);
    return program;
}

static int check_imports(MacImage *program, uint64_t started) {
    fix_up_macho(program);
    LOG_INFO("bind complete in %llu ms: %d images loaded, %d unresolved imports",
             (unsigned long long)(GetTickCount64() - started), g_loaded_count, g_unresolved_count);
    return g_unresolved_count ? 1 : 0;
}

static void addplayer(void) {
    char path[MAX_PATH * 2], text[65536];
    snprintf(path, sizeof path, "%s\\etc\\passwd", g_mac_root);
    create_folders(path);
    FILE *file = fopen(path, "rb");
    size_t length = file ? fread(text, 1, sizeof text - 1, file) : 0;
    text[length] = 0;
    if (file) {
        fclose(file);
    }
    if (!strncmp(text, "player:", 7) || strstr(text, "\nplayer:")) {
        return;
    }
    file = fopen(path, "ab");
    if (file) {
        fprintf(file, "%splayer:*:501:20:Player:/Users/player:/bin/zsh\n",
                length && text[length - 1] != '\n' ? "\n" : "");
        fclose(file);
    }
}

static void start_mac_kernel(void) {
    char path[MAX_PATH * 2];
    record_used_cache_pages();
    load_links();
    addplayer();
    snprintf(path, sizeof path, "%s\\etc\\resolv.conf", g_mac_root);
    write_resolv_conf(path);
    start_memory();
    start_mach();
    start_kernel();
    install_hooks();
}

static int runtool(int argc, char **argv) {
    if (!strcmp(argv[1], "--pack") && argc >= 5 && argc <= 7) {
        g_app = program_product(argv[3]);
        if (!g_app) {
            return 1;
        }
        return preparepack(argv[2], argv[3], argv[4], argc > 5 ? argv[5] : "", argc > 6 ? argv[6] : "live") ? 0 : 1;
    }
    if (!strcmp(argv[1], "--replace") && argc == 5) {
        const Product *old = program_product(argv[2]), *replacement = program_product(argv[3]);
        if (!old || !replacement || old != replacement) {
            LOG_ERROR("replace: use a launcher for the same product as the packed program");
            return 1;
        }
        return replaceprogram(argv[3], argv[2], argv[4]) ? 0 : 1;
    }
    if (!strcmp(argv[1], "--test") && (argc == 3 || argc == 4)) {
        const Product *packed = program_product(argv[2]);
        if (!packed) {
            return 1;
        }
        if (packed == &studio) {
            g_app = packed;
        }
        return selftest(argv[2], argc == 4 ? argv[3] : NULL, packed != g_app);
    }
    return -1;
}

int main(int argc, char **argv) {
    StartOptions options;
    char log_path[MAX_PATH * 2];
    g_app = program_product(NULL);
    if (!g_app) {
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--studio")) {
        g_app = &studio;
        argc--;
        argv++;
        if (argc > 1 && strcmp(argv[1], "--test") && !(argc == 2 && place_file(argv[1]))) {
            print_usage();
        }
    }
    int code = argc > 1 ? runtool(argc, argv) : -1;
    if (code >= 0) {
        return code;
    }
    char *place = argc == 2 && place_file(argv[1]) ? argv[1] : NULL;
    if (place) {
        g_app = &studio;
    }
    if (argc > 1 && !place) {
        read_command_line(&options, argc, argv);
    } else if (!prepare_double_click_start(&options, place)) {
        return 1;
    }
    snprintf(log_path, sizeof log_path, "%s\\macload.log", options.data_folder);
    if (getenv("ROBLOX_VERBOSE")) {
        g_log_level = LEVEL_TRACE;
    }
    open_log_file(log_path);
    start_timing();
    choose_graphics_card();

    uint64_t started = GetTickCount64();
    MacImage *program = load_program_and_libraries(&options);
    if (options.check_imports_only) {
        return check_imports(program, started);
    }
    load_software_graphics();
    start_mac_kernel();
    if (g_quiet && g_app == &player) {
        start_discord_status();
    }
    LOG_INFO("ready in %llu ms", (unsigned long long)(GetTickCount64() - started));
    start_dyld(program, options.argument_count, options.arguments);
}
