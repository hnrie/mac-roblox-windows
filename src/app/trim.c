#include "cachefile.h"
#include "modes.h"
#include <winioctl.h>

static const char *const usedlibs[] = {
#include "usedlibs.inc"
};

typedef struct {
    int64_t start, end;
} span;

typedef struct {
    span *items;
    size_t count, capacity;
} spans;

typedef struct {
    const char *path;
    int image;
} named;

typedef struct {
    cache c;
    named *sorted;
    uint8_t *keep;
    int *queue;
    int pending, kept;
    spans drop, need, holes, syms, tries;
} trimjob;

static uint32_t read32(const uint8_t *data) {
    uint32_t value;
    memcpy(&value, data, 4);
    return value;
}

static uint64_t read64(const uint8_t *data) {
    uint64_t value;
    memcpy(&value, data, 8);
    return value;
}

static int64_t alignup(int64_t value, int64_t unit) {
    return (value + unit - 1) & -unit;
}

static void addspan(spans *list, int64_t start, int64_t end) {
    if (list->count == list->capacity) {
        list->capacity = list->capacity * 2 + 64;
        list->items = realloc(list->items, list->capacity * sizeof *list->items);
        if (!list->items) {
            stop_with_error("out of memory");
        }
    }
    list->items[list->count++] = (span){start, end};
}

static int comparespans(const void *a, const void *b) {
    const span *x = a, *y = b;
    if (x->start != y->start) {
        return x->start < y->start ? -1 : 1;
    }
    return x->end < y->end ? -1 : x->end > y->end;
}

static void mergespans(spans *list) {
    if (!list->count) {
        return;
    }
    qsort(list->items, list->count, sizeof *list->items, comparespans);
    size_t last = 0;
    for (size_t i = 1; i < list->count; i++) {
        if (list->items[i].start > list->items[last].end) {
            list->items[++last] = list->items[i];
        } else if (list->items[i].end > list->items[last].end) {
            list->items[last].end = list->items[i].end;
        }
    }
    list->count = last + 1;
}

static void cutspan(spans *out, int64_t start, int64_t end, const spans *cut, int64_t shift) {
    for (size_t i = 0; i < cut->count && cut->items[i].start < end; i++) {
        if (cut->items[i].end <= start) {
            continue;
        }
        if (cut->items[i].start > start) {
            addspan(out, start + shift, cut->items[i].start + shift);
        }
        start = cut->items[i].end;
    }
    if (start < end) {
        addspan(out, start + shift, end + shift);
    }
}

static wchar_t *widen(const char *text) {
    int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    wchar_t *wide = allocate(length, sizeof *wide);
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, length);
    return wide;
}

static wchar_t *joinpath(const wchar_t *folder, const wchar_t *name) {
    size_t length = wcslen(folder);
    wchar_t *path = allocate(length + wcslen(name) + 2, sizeof *path);
    wcscpy(path, folder);
    if (length && folder[length - 1] != L'\\') {
        wcscat(path, L"\\");
    }
    wcscat(path, name);
    return path;
}

static wchar_t *longpath(const char *text) {
    wchar_t *given = widen(text);
    DWORD length = GetFullPathNameW(given, 0, NULL, NULL);
    wchar_t *full = allocate((size_t)length + 1, sizeof *full);
    GetFullPathNameW(given, length + 1, full, NULL);
    const wchar_t *prefix = L"\\\\?\\";
    size_t skip = 0;
    if (!wcsncmp(full, L"\\\\?\\", 4) || !wcsncmp(full, L"\\\\.\\", 4)) {
        prefix = L"";
    } else if (!wcsncmp(full, L"\\\\", 2)) {
        prefix = L"\\\\?\\UNC";
        skip = 1;
    }
    wchar_t *path = allocate(wcslen(prefix) + wcslen(full) + 1, sizeof *path);
    wcscpy(path, prefix);
    wcscat(path, full + skip);
    for (size_t end = wcslen(path); end > 1 && path[end - 1] == L'\\' && path[end - 2] != L':'; end--) {
        path[end - 1] = 0;
    }
    free(given);
    free(full);
    return path;
}

static int makefolders(wchar_t *path) {
    for (size_t i = 0; path[i]; i++) {
        if (i >= 7 && path[i] == L'\\') {
            path[i] = 0;
            CreateDirectoryW(path, NULL);
            path[i] = L'\\';
        }
    }
    CreateDirectoryW(path, NULL);
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static int folderid(const wchar_t *path, BY_HANDLE_FILE_INFORMATION *info) {
    HANDLE folder = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (folder == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int ok = GetFileInformationByHandle(folder, info);
    CloseHandle(folder);
    return ok;
}

static int samefolder(const wchar_t *first, const wchar_t *second) {
    BY_HANDLE_FILE_INFORMATION one, two;
    return folderid(first, &one) && folderid(second, &two) && one.dwVolumeSerialNumber == two.dwVolumeSerialNumber &&
           one.nFileIndexHigh == two.nFileIndexHigh && one.nFileIndexLow == two.nFileIndexLow;
}

static int comparenames(const void *a, const void *b) {
    const named *x = a, *y = b;
    int order = strcmp(x->path, y->path);
    return order ? order : x->image - y->image;
}

static int findnamed(const trimjob *job, const char *path) {
    int low = 0, high = job->c.imagecount;
    while (low < high) {
        int middle = (low + high) / 2;
        if (strcmp(job->sorted[middle].path, path) <= 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low && !strcmp(job->sorted[low - 1].path, path) ? low - 1 : -1;
}

static void keeppath(trimjob *job, const char *path) {
    int found = findnamed(job, path);
    if (found < 0 || job->keep[job->sorted[found].image]) {
        return;
    }
    job->queue[job->pending++] = job->sorted[found].image;
    job->kept++;
    for (int i = found; i >= 0 && !strcmp(job->sorted[i].path, path); i--) {
        job->keep[job->sorted[i].image] = 1;
    }
}

static int keepdependency(trimjob *job, const uint8_t *command, uint32_t cmd, uint32_t size) {
    if (cmd != LC_LOAD_DYLIB && cmd != LC_LOAD_WEAK_DYLIB && cmd != LC_REEXPORT_DYLIB && cmd != LC_LAZY_LOAD_DYLIB &&
        cmd != LC_LOAD_UPWARD_DYLIB) {
        return 1;
    }
    uint32_t name = size < 12 ? size : read32(command + 8);
    if (name >= size || !memchr(command + name, 0, size - name)) {
        return 0;
    }
    keeppath(job, (const char *)command + name);
    return 1;
}

static cachecommand *imagecommands(const cache *c, int image, int *count) {
    const uint8_t *header = readcache(c, c->images[image], 32);
    uint32_t total = header ? read32(header + 20) : 0;
    const uint8_t *body = header ? readcache(c, c->images[image] + 32, total) : NULL;
    if (body && read32(header) == MH_MAGIC_64 && read32(header + 16) <= total / 8) {
        *count = (int)read32(header + 16);
        cachecommand *list = allocate(*count, sizeof *list);
        int good = readcommands(c, image, list, *count) == *count;
        for (int i = 0; good && i < *count; i++) {
            good = list[i].size <= total - (list[i].data - body);
        }
        if (good) {
            return list;
        }
        free(list);
    }
    LOG_ERROR("trim: broken header of %s", c->paths[image]);
    return NULL;
}

static int scanprogram(trimjob *job, const uint8_t *data, uint64_t size) {
    if (size >= 8 && read32(data) == 0xBEBAFECAu) {
        uint32_t slices = __builtin_bswap32(read32(data + 4));
        uint64_t start = 0, length = 0;
        for (uint32_t i = 0; i < slices && 28 + (uint64_t)i * 20 <= size; i++) {
            const uint8_t *entry = data + 8 + (uint64_t)i * 20;
            if (__builtin_bswap32(read32(entry)) == 0x01000007u) {
                start = __builtin_bswap32(read32(entry + 8));
                length = __builtin_bswap32(read32(entry + 12));
            }
        }
        if (start > size || length > size - start) {
            return 0;
        }
        data += start;
        size = length;
    }
    if (size < 32 || read32(data) != MH_MAGIC_64 || read32(data + 20) > size - 32) {
        return 0;
    }
    const uint8_t *command = data + 32;
    uint32_t left = read32(data + 20);
    for (uint32_t i = 0; i < read32(data + 16); i++) {
        uint32_t length = left < 8 ? 0 : read32(command + 4);
        if (length < 8 || length > left || !keepdependency(job, command, read32(command), length)) {
            return 0;
        }
        command += length;
        left -= length;
    }
    return 1;
}

static int readprogram(trimjob *job, const char *program) {
    wchar_t *path = longpath(program);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    free(path);
    if (file == INVALID_HANDLE_VALUE) {
        LOG_ERROR("trim: cannot open %s (%lu)", program, GetLastError());
        return 0;
    }
    LARGE_INTEGER size = {0};
    HANDLE section = GetFileSizeEx(file, &size) ? CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    const uint8_t *data = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : NULL;
    int ok = data && scanprogram(job, data, (uint64_t)size.QuadPart);
    if (!ok) {
        LOG_ERROR("trim: %s is not a readable Mach-O program", program);
    }
    if (data) {
        UnmapViewOfFile(data);
    }
    if (section) {
        CloseHandle(section);
    }
    CloseHandle(file);
    return ok;
}

static int openinput(trimjob *job, const char *cachepath) {
    if (!opencache(&job->c, cachepath)) {
        LOG_ERROR("trim: cannot read the cache %s", cachepath);
        return 0;
    }
    for (int i = 0; i < job->c.mapcount; i++) {
        if (job->c.maps[i].address >> 60) {
            LOG_ERROR("trim: %s has a mapping at an impossible address", cachepath);
            return 0;
        }
    }
    job->sorted = allocate(job->c.imagecount, sizeof *job->sorted);
    job->keep = allocate(job->c.imagecount, sizeof *job->keep);
    job->queue = allocate(job->c.imagecount, sizeof *job->queue);
    for (int i = 0; i < job->c.imagecount; i++) {
        job->sorted[i] = (named){job->c.paths[i], i};
    }
    qsort(job->sorted, job->c.imagecount, sizeof *job->sorted, comparenames);
    return 1;
}

static int choosekept(trimjob *job, const char *const *programs, int count) {
    keeppath(job, "/usr/lib/dyld");
    for (size_t i = 0; i < sizeof usedlibs / sizeof *usedlibs; i++) {
        keeppath(job, usedlibs[i]);
    }
    for (int i = 0; i < count; i++) {
        if (programs[i][0] == '/') {
            keeppath(job, programs[i]);
        } else if (!readprogram(job, programs[i])) {
            return 0;
        }
    }
    while (job->pending) {
        int image = job->queue[--job->pending], commands;
        cachecommand *list = imagecommands(&job->c, image, &commands);
        int ok = list != NULL;
        for (int i = 0; ok && i < commands; i++) {
            ok = keepdependency(job, list[i].data, list[i].cmd, list[i].size);
            if (!ok) {
                LOG_ERROR("trim: broken library name in %s", job->c.paths[image]);
            }
        }
        free(list);
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

static int collectimage(trimjob *job, int image, const cachecommand *list, int count) {
    int64_t header = (int64_t)job->c.images[image];
    int kept = job->keep[image];
    int last = job->sorted[findnamed(job, job->c.paths[image])].image == image;
    int64_t headersize = 32 + (int64_t)read32(readcache(&job->c, job->c.images[image], 32) + 20);
    addspan(&job->need, header & -4096, alignup(header + headersize, 4096));
    job->syms.count = job->tries.count = 0;
    int linked = 0;
    int64_t shift = 0;
    for (int i = 0; i < count; i++) {
        const uint8_t *command = list[i].data;
        uint32_t cmd = list[i].cmd, size = list[i].size;
        if (cmd == LC_SEGMENT_64) {
            if (size < 72 || read32(command + 64) > (size - 72) / 80) {
                return 0;
            }
            uint64_t address = read64(command + 24), length = read64(command + 32), offset = read64(command + 40);
            if (address >> 60 || length >> 60 || offset >> 60) {
                return 0;
            }
            if (!strncmp((const char *)command + 8, "__LINKEDIT", 16)) {
                shift = (int64_t)(address - offset);
                linked = 1;
            } else if (length && !kept) {
                addspan(&job->drop, (int64_t)address, (int64_t)(address + length));
            } else if (length && last) {
                addspan(&job->need, (int64_t)address & -4096, alignup((int64_t)(address + length), 4096));
            }
            for (uint32_t k = 0; last && k < read32(command + 64); k++) {
                const uint8_t *section = command + 72 + 80 * (size_t)k;
                if (memcmp(section, "__objc_classname", 16)) {
                    continue;
                }
                uint64_t start = read64(section + 32), names = read64(section + 40);
                if (start >> 60 || names >> 60) {
                    return 0;
                }
                if (names) {
                    addspan(&job->need, (int64_t)start & -4096, alignup((int64_t)(start + names), 4096));
                }
            }
        } else if (cmd == LC_SYMTAB) {
            if (size < 24) {
                return 0;
            }
            int64_t symbols = read32(command + 8), strings = read32(command + 16);
            addspan(&job->syms, symbols, symbols + read32(command + 12) * 16LL);
            addspan(&job->syms, strings, strings + read32(command + 20));
        } else if (cmd == LC_DYSYMTAB) {
            if (size < 80) {
                return 0;
            }
            int64_t indirect = read32(command + 56);
            addspan(&job->syms, indirect, indirect + read32(command + 60) * 4LL);
        } else if (cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) {
            if (size < 48) {
                return 0;
            }
            int64_t exports = read32(command + 40);
            addspan(&job->tries, exports, exports + read32(command + 44));
        } else if (cmd == LC_DYLD_EXPORTS_TRIE) {
            if (size < 16) {
                return 0;
            }
            int64_t exports = read32(command + 8);
            addspan(&job->tries, exports, exports + read32(command + 12));
        }
    }
    for (size_t i = 0; linked && i < job->syms.count; i++) {
        int64_t start = job->syms.items[i].start + shift, end = job->syms.items[i].end + shift;
        if (start < end) {
            addspan(&job->drop, start, end);
        }
    }
    for (size_t i = 0; linked && i < job->tries.count; i++) {
        int64_t start = job->tries.items[i].start + shift, end = job->tries.items[i].end + shift;
        if (start < end && kept) {
            addspan(&job->need, start & -4096, alignup(end, 4096));
        } else if (start < end) {
            addspan(&job->drop, start, end);
        }
    }
    return 1;
}

static int collectall(trimjob *job) {
    for (int image = 0; image < job->c.imagecount; image++) {
        int commands;
        cachecommand *list = imagecommands(&job->c, image, &commands);
        int ok = list && collectimage(job, image, list, commands);
        if (list && !ok) {
            LOG_ERROR("trim: broken load command in %s", job->c.paths[image]);
        }
        free(list);
        if (!ok) {
            return 0;
        }
    }
    for (size_t i = 0; i < job->drop.count; i++) {
        job->drop.items[i].end += 7;
    }
    mergespans(&job->drop);
    size_t pages = 0;
    for (size_t i = 0; i < job->drop.count; i++) {
        span inside = {alignup(job->drop.items[i].start, 4096), job->drop.items[i].end & -4096};
        if (inside.start < inside.end) {
            job->drop.items[pages++] = inside;
        }
    }
    job->drop.count = pages;
    mergespans(&job->need);
    return 1;
}

static int writesparse(const wchar_t *path, const uint8_t *data, int64_t size, const spans *parts) {
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    LARGE_INTEGER position = {.QuadPart = size};
    DWORD done = 0;
    int ok = DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &done, NULL) &&
             SetFilePointerEx(file, position, NULL, FILE_BEGIN) && SetEndOfFile(file);
    for (size_t i = 0; ok && i < parts->count; i++) {
        position.QuadPart = parts->items[i].start;
        ok = SetFilePointerEx(file, position, NULL, FILE_BEGIN);
        for (int64_t at = parts->items[i].start; ok && at < parts->items[i].end; at += done) {
            int64_t left = parts->items[i].end - at;
            DWORD want = left < (1 << 24) ? (DWORD)left : 1 << 24;
            ok = WriteFile(file, data + at, want, &done, NULL) && done == want;
        }
    }
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(file);
    SetLastError(error);
    return ok;
}

static int compareoffsets(const void *a, const void *b) {
    uint64_t x = (*(const cachemap *const *)a)->offset, y = (*(const cachemap *const *)b)->offset;
    return x < y ? -1 : x > y;
}

static int trimfile(trimjob *job, int file, const wchar_t *path, int64_t *written) {
    const cachepart *part = &job->c.files[file];
    const cachemap *maps[CACHEMAPS];
    int count = 0;
    for (int i = 0; i < job->c.mapcount; i++) {
        if (job->c.maps[i].file == file) {
            maps[count++] = &job->c.maps[i];
        }
    }
    qsort(maps, count, sizeof *maps, compareoffsets);
    spans ranges = {0}, parts = {0}, signature = {0};
    int64_t size = (int64_t)part->size, cursor = 0;
    for (int i = 0; i < count; i++) {
        int64_t start = (int64_t)maps[i]->address, end = start + (int64_t)maps[i]->size;
        int64_t offset = (int64_t)maps[i]->offset, shift = offset - start;
        if (offset > cursor) {
            addspan(&ranges, cursor, offset);
        }
        cutspan(&ranges, start, end, &job->drop, shift);
        for (size_t k = 0; k < job->need.count; k++) {
            int64_t from = job->need.items[k].start > start ? job->need.items[k].start : start;
            int64_t to = job->need.items[k].end < end ? job->need.items[k].end : end;
            if (from < to) {
                addspan(&ranges, from + shift, to + shift);
            }
        }
        cursor = end + shift > cursor ? end + shift : cursor;
    }
    if (cursor < size) {
        addspan(&ranges, cursor, size);
    }
    uint64_t signedat = read64(part->data + 40), signedsize = read64(part->data + 48);
    if (signedsize && signedat <= part->size && signedsize <= part->size - signedat) {
        addspan(&signature, (int64_t)signedat, (int64_t)(signedat + signedsize));
    }
    for (size_t i = 0; i < ranges.count; i++) {
        cutspan(&parts, ranges.items[i].start, ranges.items[i].end, &signature, 0);
    }
    for (size_t i = 0; i < parts.count; i++) {
        int64_t end = alignup(parts.items[i].end, 65536);
        parts.items[i].start &= -65536;
        parts.items[i].end = end < size ? end : size;
    }
    mergespans(&parts);
    int ok = writesparse(path, part->data, size, &parts);
    DWORD error = ok ? 0 : GetLastError();
    for (int i = 0; i < count; i++) {
        if (maps[i]->initprot & 4) {
            int64_t offset = (int64_t)maps[i]->offset;
            cutspan(&job->holes, offset, offset + (int64_t)maps[i]->size, &parts, (int64_t)maps[i]->address - offset);
        }
    }
    *written = 0;
    for (size_t i = 0; i < parts.count; i++) {
        *written += parts.items[i].end - parts.items[i].start;
    }
    free(ranges.items);
    free(parts.items);
    free(signature.items);
    SetLastError(error);
    return ok;
}

static int writeholes(const wchar_t *path, spans *holes) {
    if (holes->count) {
        qsort(holes->items, holes->count, sizeof *holes->items, comparespans);
    }
    for (size_t i = 0; i < holes->count; i++) {
        holes->items[i].end -= holes->items[i].start;
    }
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD want = (DWORD)(holes->count * sizeof *holes->items), done = 0;
    int ok = WriteFile(file, holes->items, want, &done, NULL) && done == want;
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path);
    }
    SetLastError(error);
    return ok;
}

static int writekept(const trimjob *job, const wchar_t *path) {
    FILE *file = _wfopen(path, L"wb");
    if (!file) {
        return 0;
    }
    for (int i = 0; i < job->c.imagecount; i++) {
        if (job->keep[i]) {
            fprintf(file, "%s\n", job->c.paths[i]);
        }
    }
    int failed = ferror(file);
    return !fclose(file) && !failed;
}

static int writeall(trimjob *job, const char *cachepath, const wchar_t *input, wchar_t *output) {
    if (!makefolders(output)) {
        LOG_ERROR("trim: cannot make the output folder (%lu)", GetLastError());
        return 0;
    }
    if (samefolder(input, output)) {
        LOG_ERROR("trim: the output folder must not be the folder of the cache");
        return 0;
    }
    const char *base = cachepath;
    for (const char *at = cachepath; *at; at++) {
        if (*at == '\\' || *at == '/' || *at == ':') {
            base = at + 1;
        }
    }
    wchar_t *holes = joinpath(output, L"holes.bin");
    DeleteFileW(holes);
    const uint8_t *header = job->c.files[0].data;
    int64_t total = 0, full = 0, gaps = 0;
    int ok = 1;
    for (int i = 0; ok && i < job->c.filecount; i++) {
        const char *suffix = i ? (const char *)header + read32(header + 0x188) + (i - 1) * 56 + 24 : "";
        char name[MAX_PATH * 2];
        snprintf(name, sizeof name, "%s%.32s", base, suffix);
        if (strpbrk(name, "\\/:")) {
            LOG_ERROR("trim: the cache names a file %s, which is not a plain file name", name);
            ok = 0;
            break;
        }
        wchar_t *wide = widen(name), *path = joinpath(output, wide);
        int64_t written = 0, size = (int64_t)job->c.files[i].size;
        ok = trimfile(job, i, path, &written);
        if (ok) {
            LOG_INFO("%-34s %7.0f of %.0f MB", name, written / 1e6, size / 1e6);
        } else {
            LOG_ERROR("trim: cannot write %s (%lu)", name, GetLastError());
        }
        total += written;
        full += size;
        free(wide);
        free(path);
    }
    for (size_t i = 0; i < job->holes.count; i++) {
        gaps += job->holes.items[i].end - job->holes.items[i].start;
    }
    wchar_t *kept = joinpath(output, L"kept.txt");
    if (ok && !writekept(job, kept)) {
        LOG_ERROR("trim: cannot write kept.txt (%lu)", GetLastError());
        ok = 0;
    }
    free(kept);
    if (ok) {
        ok = writeholes(holes, &job->holes);
        if (ok) {
            LOG_INFO("%d libraries kept: %.2f of %.2f GB", job->kept, total / 1e9, full / 1e9);
            LOG_INFO("%llu gaps in code, %.2f GB", (unsigned long long)job->holes.count, gaps / 1e9);
        } else {
            LOG_ERROR("trim: cannot write holes.bin (%lu)", GetLastError());
        }
    }
    free(holes);
    return ok;
}

int trimcache(const char *cachepath, const char *outfolder, const char *const *programs, int count) {
    trimjob *job = allocate(1, sizeof *job);
    wchar_t *input = longpath(cachepath), *output = longpath(outfolder);
    wcsrchr(input, L'\\')[1] = 0;
    wchar_t *trimmed = joinpath(input, L"holes.bin");
    int ok = 0;
    if (GetFileAttributesW(trimmed) != INVALID_FILE_ATTRIBUTES) {
        LOG_ERROR("trim: %s is already trimmed (holes.bin is next to it), use the full cache", cachepath);
    } else {
        ok = openinput(job, cachepath) && choosekept(job, programs, count) && collectall(job) &&
             writeall(job, cachepath, input, output);
    }
    closecache(&job->c);
    free(job->sorted);
    free(job->keep);
    free(job->queue);
    free(job->drop.items);
    free(job->need.items);
    free(job->holes.items);
    free(job->syms.items);
    free(job->tries.items);
    free(job);
    free(input);
    free(output);
    free(trimmed);
    return ok;
}
