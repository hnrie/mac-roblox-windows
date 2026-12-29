#include "app.h"
#include "findcalls.h"
#include "modes.h"

static void towide(const char *path, wchar_t *wide, size_t size) {
    wchar_t text[1024], full[1024];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, text, 1024);
    GetFullPathNameW(text, 1024, full, NULL);
    int shared = !wcsncmp(full, L"\\\\", 2) && wcsncmp(full, L"\\\\?\\", 4);
    const wchar_t *prefix = shared ? L"\\\\?\\UNC" : !wcsncmp(full, L"\\\\?\\", 4) ? L"" : L"\\\\?\\";
    swprintf(wide, size, L"%ls%ls", prefix, full + shared);
}

static int copytree(const wchar_t *from, const wchar_t *to) {
    wchar_t pattern[1100], source[1100], target[1100];
    WIN32_FIND_DATAW found;
    CreateDirectoryW(to, NULL);
    swprintf(pattern, 1100, L"%ls\\*", from);
    HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int is_good = 1;
    do {
        if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) {
            continue;
        }
        swprintf(source, 1100, L"%ls\\%ls", from, found.cFileName);
        swprintf(target, 1100, L"%ls\\%ls", to, found.cFileName);
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            is_good = copytree(source, target);
        } else {
            is_good = CopyFileW(source, target, FALSE);
        }
    } while (is_good && FindNextFileW(search, &found));
    FindClose(search);
    return is_good;
}

static void findprograms(const wchar_t *folder, char ***list, int *count) {
    wchar_t pattern[1100], path[1100];
    WIN32_FIND_DATAW found;
    swprintf(pattern, 1100, L"%ls\\*", folder);
    HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) {
            continue;
        }
        swprintf(path, 1100, L"%ls\\%ls", folder, found.cFileName);
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            findprograms(path, list, count);
        } else {
            char text[1100];
            if (macho_file_type(path) && WideCharToMultiByte(CP_UTF8, 0, path, -1, text, sizeof text, 0, 0)) {
                char *plain = text + 4;
                if (!strncmp(text, "\\\\?\\UNC\\", 8)) {
                    plain = text + 6;
                    *plain = '\\';
                }
                *list = realloc(*list, (*count + 1) * sizeof **list);
                (*list)[(*count)++] = copy_string(plain);
            }
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

static int copyone(const char *folder, const char *name, const char *target) {
    char source[MAX_PATH * 2], destination[MAX_PATH * 2];
    snprintf(source, sizeof source, "%s\\%s", folder, name);
    snprintf(destination, sizeof destination, "%s\\%s", target, name);
    if (!CopyFileA(source, destination, FALSE)) {
        LOG_ERROR("cannot copy %s (%lu)", source, GetLastError());
        return 0;
    }
    return 1;
}

static int makepatches(const char *path, const char *mini) {
    char target[MAX_PATH * 2];
    snprintf(target, sizeof target, "%s\\kernel_patches.bin", mini);
    static cache opened;
    if (!opencache(&opened, path)) {
        LOG_ERROR("cannot read the cache %s", path);
        return 0;
    }
    size_t count = 0;
    patch *list = findpatches(&opened, &count);
    int is_good = list && count && writepatches(target, opened.uuid, list, count);
    free(list);
    closecache(&opened);
    if (!is_good) {
        LOG_ERROR("cannot find the kernel calls in the cache");
    } else {
        LOG_INFO("%llu places to patch", (unsigned long long)count);
    }
    return is_good;
}

static int junction(const char *link, const char *target) {
    char system[MAX_PATH], command[MAX_PATH * 5];
    GetSystemDirectoryA(system, sizeof system);
    snprintf(command, sizeof command, "\"%s\\cmd.exe\" /c mklink /J \"%s\" \"%s\"", system, link, target);
    STARTUPINFOA startup_info = {.cb = sizeof startup_info};
    PROCESS_INFORMATION process_info;
    DWORD code = 1;
    if (!CreateProcessA(NULL, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &startup_info, &process_info)) {
        return 0;
    }
    WaitForSingleObject(process_info.hProcess, 60000);
    GetExitCodeProcess(process_info.hProcess, &code);
    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
    return code == 0;
}

static char *readtext(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) {
        return copy_string("");
    }
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = allocate((size_t)size + 1, 1);
    text[fread(text, 1, (size_t)size, file)] = 0;
    fclose(file);
    return text;
}

static void printlog(const char *log) {
    char *text = readtext(log);
    size_t length = strlen(text), from = length > 6000 ? length - 6000 : 0;
    LOG_WARNING("%s stopped before drawing, the log ends with:", g_app->name);
    fwrite(text + from, 1, length - from, stderr);
    fflush(stderr);
    free(text);
}

static void addprinted(const char *log, const char *loaded) {
    char *text = readtext(log);
    FILE *file = fopen(loaded, "ab");
    for (char *at = file ? strstr(text, "dyld[") : NULL; at; at = strstr(at + 1, "dyld[")) {
        char *path = strstr(at, "> /");
        char *end = path ? path + strcspn(path, "\r\n") : NULL;
        if (path && end > path + 2 && path - at < 80) {
            fprintf(file, "%.*s\n", (int)(end - path - 2), path + 2);
        }
    }
    if (file) {
        fclose(file);
    }
    free(text);
}

static int tryroblox(const char *work, const char *macfiles, const char *fetched, const char *loaded) {
    char folder[MAX_PATH * 2], program[MAX_PATH * 3], own[MAX_PATH * 2], data[MAX_PATH * 3], full[MAX_PATH * 3];
    char source[MAX_PATH * 2], local[MAX_PATH], log[MAX_PATH * 2];
    snprintf(folder, sizeof folder, "%s.probe", work);
    delete_folder(folder);
    CreateDirectoryA(folder, NULL);
    GetModuleFileNameA(NULL, own, sizeof own);
    snprintf(program, sizeof program, "%s\\probe.exe", folder);
    CopyFileA(own, program, FALSE);
    snprintf(data, sizeof data, "%s\\%s", folder, g_app->macdata);
    junction(data, work);
    snprintf(full, sizeof full, "%s\\dyld", macfiles);
    GetFullPathNameA(full, sizeof source, source, NULL);
    snprintf(full, sizeof full, "%s\\dyld", work);
    junction(full, source);
    GetEnvironmentVariableA("LOCALAPPDATA", local, sizeof local);
    snprintf(log, sizeof log, "%s\\%s\\macload.log", local, g_app->profile);
    DeleteFileA(log);
    DeleteFileA(fetched);
    DeleteFileA(loaded);
    SetEnvironmentVariableA("ROBLOX_BACKGROUND_TEST", "1");
    SetEnvironmentVariableA("ROBLOX_NO_UPDATE", "1");
    SetEnvironmentVariableA("ROBLOX_FILES_FOLDER", NULL);
    SetEnvironmentVariableA("ROBLOX_LIST_FETCHED_CODE", fetched);
    SetEnvironmentVariableA("ROBLOX_LIST_LIBRARIES", loaded);
    SetEnvironmentVariableA("ROBLOX_MAC_ENVIRONMENT", "DYLD_PRINT_LIBRARIES=1");
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {.BasicLimitInformation.LimitFlags =
                                                       JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    STARTUPINFOA startup_info = {.cb = sizeof startup_info};
    PROCESS_INFORMATION process_info;
    char command[] = "probe.exe --studio";
    int drawing = 0;
    if (CreateProcessA(program, g_app == &studio ? command : NULL, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL,
                       &startup_info, &process_info)) {
        AssignProcessToJobObject(job, process_info.hProcess);
        ResumeThread(process_info.hThread);
        ULONGLONG end = GetTickCount64() + 600000;
        while (GetTickCount64() < end && WaitForSingleObject(process_info.hProcess, 2000) == WAIT_TIMEOUT) {
            char *text = readtext(log);
            if (!drawing && strstr(text, g_app->first_frame)) {
                drawing = 1;
                end = GetTickCount64() + 60000;
            }
            free(text);
        }
        CloseHandle(process_info.hProcess);
        CloseHandle(process_info.hThread);
        if (!drawing) {
            printlog(log);
        }
    } else {
        LOG_ERROR("cannot start the %s probe (error %lu)", g_app->name, GetLastError());
    }
    CloseHandle(job);
    Sleep(3000);
    SetEnvironmentVariableA("ROBLOX_BACKGROUND_TEST", NULL);
    SetEnvironmentVariableA("ROBLOX_NO_UPDATE", NULL);
    SetEnvironmentVariableA("ROBLOX_LIST_FETCHED_CODE", NULL);
    SetEnvironmentVariableA("ROBLOX_LIST_LIBRARIES", NULL);
    SetEnvironmentVariableA("ROBLOX_MAC_ENVIRONMENT", NULL);
    addprinted(log, loaded);
    RemoveDirectoryA(data);
    RemoveDirectoryA(full);
    delete_folder(folder);
    return drawing;
}

static int listed(const char *text, const char *name) {
    size_t length = strlen(name);
    for (const char *at = strstr(text, name); at; at = strstr(at + 1, name)) {
        if ((at == text || at[-1] == '\n') && (at[length] == '\n' || at[length] == '\r' || !at[length])) {
            return 1;
        }
    }
    return 0;
}

static int addmissing(const cache *full, const char *mini, const char *fetched, const char *loaded, char ***list,
                      int *count) {
    char path[MAX_PATH * 2];
    snprintf(path, sizeof path, "%s\\kept.txt", mini);
    char *kept = readtext(path), *used = readtext(fetched), *names = readtext(loaded);
    int added = 0;
    for (int i = 0; kept[0] && i < full->imagecount; i++) {
        if (listed(kept, full->paths[i])) {
            continue;
        }
        cachecommand commands[256];
        int found = readcommands(full, i, commands, 256);
        uint64_t start = 0, size = 0;
        for (int k = 0; k < found; k++) {
            const segment_command_64 *segment = (const void *)commands[k].data;
            if (commands[k].cmd == LC_SEGMENT_64 && !strncmp(segment->segname, "__TEXT", 16)) {
                start = segment->vmaddr;
                size = segment->vmsize;
            }
        }
        int wanted = listed(names, full->paths[i]);
        for (const char *at = used; !wanted && *at; at = strchr(at, '\n') ? strchr(at, '\n') + 1 : at + strlen(at)) {
            uint64_t block = strtoull(at, NULL, 16);
            wanted = block < start + size && start < block + 0x10000;
        }
        for (int k = 0; wanted && k < *count; k++) {
            wanted = strcmp((*list)[k], full->paths[i]) != 0;
        }
        if (wanted) {
            LOG_INFO("%s also needs %s", g_app->name, full->paths[i]);
            *list = realloc(*list, (*count + 1) * sizeof **list);
            (*list)[(*count)++] = copy_string(full->paths[i]);
            added++;
        }
    }
    free(kept);
    free(used);
    free(names);
    return added;
}

static int completelibraries(const char *work, const char *macfiles, const char *cachepath, const char *mini,
                             char ***list, int *count) {
    char fetched[MAX_PATH * 2], loaded[MAX_PATH * 2];
    snprintf(fetched, sizeof fetched, "%s.fetched", work);
    snprintf(loaded, sizeof loaded, "%s.loaded", work);
    static cache full;
    if (!opencache(&full, cachepath)) {
        return 0;
    }
    int is_good = 1;
    for (int round = 0; is_good && round < 16; round++) {
        LOG_INFO("trying %s to find libraries it needs, round %d", g_app->name, round + 1);
        int drawing = tryroblox(work, macfiles, fetched, loaded);
        if (!addmissing(&full, mini, fetched, loaded, list, count)) {
            if (g_app == &studio && !drawing) {
                LOG_ERROR("Studio did not draw its main window with this set of Mac files");
                is_good = 0;
            }
            break;
        }
        is_good = trimcache(cachepath, mini, (const char *const *)*list, *count);
    }
    closecache(&full);
    DeleteFileA(fetched);
    DeleteFileA(loaded);
    snprintf(fetched, sizeof fetched, "%s\\kept.txt", mini);
    DeleteFileA(fetched);
    return is_good;
}

static int assemble(const char *macfiles, const char *work, const char *upload, const char *channel) {
    char path[MAX_PATH * 2], mini[MAX_PATH * 2], chosen[64], version[64];
    wchar_t from[1024], to[1024];
    snprintf(g_files_dir, MAX_PATH, "%s", work);
    snprintf(g_mac_root, MAX_PATH, "%s\\root", work);
    snprintf(mini, sizeof mini, "%s\\dyld-mini", work);
    snprintf(path, sizeof path, "%s\\root", macfiles);
    towide(path, from, 1024);
    towide(g_mac_root, to, 1024);
    CreateDirectoryA(work, NULL);
    snprintf(path, sizeof path, "%s\\software_graphics", mini);
    create_folders(path);
    CreateDirectoryA(path, NULL);
    const char *problem = fetchdrivers(path);
    if (problem) {
        LOG_ERROR("slow-mode graphics: %s", problem);
        return 0;
    }
    LOG_INFO("copying the Mac files");
    if (!copytree(from, to)) {
        LOG_ERROR("cannot copy %s (%lu)", path, GetLastError());
        return 0;
    }
    snprintf(path, sizeof path, "%s\\Applications", g_mac_root);
    CreateDirectoryA(path, NULL);
    snprintf(chosen, sizeof chosen, "%s", upload);
    if (!chosen[0] && !latestupload(chosen, sizeof chosen)) {
        LOG_ERROR("cannot look up the newest %s", g_app->name);
        return 0;
    }
    LOG_INFO("downloading %s %s", g_app->name, chosen);
    if (!installroblox(chosen) || !read_roblox_version(version, sizeof version)) {
        LOG_ERROR("cannot download %s %s", g_app->name, chosen);
        return 0;
    }
    char **programs = NULL;
    int count = 0;
    app_path(path, sizeof path, "");
    towide(path, from, 1024);
    findprograms(from, &programs, &count);
    snprintf(path, sizeof path, "%s\\dyld\\dyld_shared_cache_x86_64h", macfiles);
    LOG_INFO("trimming Apple's libraries for %s %s (%d programs)", g_app->name, version, count);
    int is_good = count && trimcache(path, mini, (const char *const *)programs, count) && makepatches(path, mini) &&
                  copyone(macfiles, "commpage.bin", mini) && copyone(macfiles, "macos.txt", mini);
    is_good = is_good && completelibraries(work, macfiles, path, mini, &programs, &count);
    for (int i = 0; i < count; i++) {
        free(programs[i]);
    }
    free(programs);
    if (is_good && strcmp(channel, "live")) {
        snprintf(path, sizeof path, "%s\\preview.txt", mini);
        FILE *file = fopen(path, "wb");
        is_good = file && fputs(version, file) >= 0;
        is_good = file && !fclose(file) && is_good;
    }
    return is_good;
}

int preparepack(const char *macfiles, const char *program, const char *out, const char *upload, const char *channel) {
    char target[MAX_PATH * 2], work[MAX_PATH * 2];
    DWORD length = GetFullPathNameA(out, sizeof target, target, NULL);
    if (!length || length + sizeof ".work\\root" > sizeof g_mac_root) {
        LOG_ERROR("cannot use the output path %s", out);
        return 0;
    }
    snprintf(work, sizeof work, "%s.work", target);
    delete_folder(work);
    create_folders(work);
    int is_good = assemble(macfiles, work, upload, channel);
    if (is_good) {
        char iconed[MAX_PATH * 3], icns[MAX_PATH * 3];
        snprintf(iconed, sizeof iconed, "%s.program", target);
        app_path(icns, sizeof icns, "\\Contents\\Resources\\AppIcon.icns");
        is_good = CopyFileA(program, iconed, FALSE);
        if (is_good && !seticon(iconed, icns)) {
            LOG_WARNING("%s's icon could not be put on the program, it keeps the plain one", g_app->name);
        }
        LOG_INFO("packing %s", target);
        is_good = is_good && packprogram(iconed, work, target);
        DeleteFileA(iconed);
    }
    delete_folder(work);
    return is_good;
}
