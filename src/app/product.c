#include "app.h"

const Product player = {.name = "Roblox",
                        .profile = "MacRoblox",
                        .macdata = "macdata",
                        .bundle = "Roblox.app",
                        .binary = "RobloxPlayer",
                        .archive = "RobloxPlayer.zip",
                        .first_frame = "gl: first frame presented",
                        .title = L"Roblox",
                        .version_path = L"/v2/client-version/MacPlayer"};
const Product studio = {.name = "Roblox Studio",
                        .profile = "MacRobloxStudio",
                        .macdata = "studio-macdata",
                        .bundle = "RobloxStudio.app",
                        .binary = "RobloxStudio",
                        .archive = "RobloxStudioApp.zip",
                        .first_frame = "studio: first frame presented",
                        .title = L"Roblox Studio",
                        .version_path = L"/v2/client-version/MacStudio"};
const Product *g_app = &player;

const Product *program_product(const char *program) {
    HMODULE module = program ? LoadLibraryExA(program, NULL, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)
                             : GetModuleHandleW(NULL);
    if (!module) {
        LOG_ERROR("cannot read launcher %s (error %lu)", program ? program : "", GetLastError());
        return NULL;
    }
    int editor = FindResourceW(module, MAKEINTRESOURCEW(106), (LPCWSTR)RT_RCDATA) != NULL;
    if (program) {
        FreeLibrary(module);
    }
    return editor ? &studio : &player;
}

void app_path(char *path, size_t size, const char *suffix) {
    snprintf(path, size, "%s\\Applications\\%s%s", g_mac_root, g_app->bundle, suffix);
}
