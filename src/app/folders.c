#include "app.h"
#include "functions.h"

int file_exists(const char *path) {
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

void create_folders(const char *path) {
    char folder[MAX_PATH * 2];
    snprintf(folder, sizeof folder, "%s", path);
    for (char *slash = strchr(folder, '\\'); slash; slash = strchr(slash + 1, '\\')) {
        *slash = 0;
        CreateDirectoryA(folder, NULL);
        *slash = '\\';
    }
}

static void deletewide(const wchar_t *path) {
    wchar_t pattern[1100], item[1100];
    WIN32_FIND_DATAW found;
    swprintf(pattern, 1100, L"%ls\\*", path);
    HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) {
            continue;
        }
        swprintf(item, 1100, L"%ls\\%ls", path, found.cFileName);
        int is_folder = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        int is_link = (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (is_folder && !is_link) {
            deletewide(item);
        } else if (is_folder) {
            RemoveDirectoryW(item);
        } else {
            SetFileAttributesW(item, FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(item);
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
    RemoveDirectoryW(path);
}

void delete_folder(const char *path) {
    wchar_t text[1024], full[1024], wide[1100];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, text, 1024);
    DWORD length = GetFullPathNameW(text, 1024, full, NULL);
    if (!length || length >= 1024) {
        return;
    }
    int shared = !wcsncmp(full, L"\\\\", 2) && wcsncmp(full, L"\\\\?\\", 4);
    const wchar_t *prefix = shared ? L"\\\\?\\UNC" : !wcsncmp(full, L"\\\\?\\", 4) ? L"" : L"\\\\?\\";
    swprintf(wide, 1100, L"%ls%ls", prefix, full + shared);
    deletewide(wide);
}
