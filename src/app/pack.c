#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include "app.h"
#include "modes.h"
#include <bcrypt.h>
#ifndef BCRYPT_SHA256_ALG_HANDLE
#define BCRYPT_SHA256_ALG_HANDLE ((BCRYPT_ALG_HANDLE)0x00000041)
#endif
#include <compressapi.h>

#pragma pack(push, 1)

typedef struct {
    char magic[8];
    uint64_t offset;
    uint32_t packedsize, rawsize, chunks, files;
    uint64_t total, version;
} packtrailer;

typedef struct {
    uint64_t offset;
    uint32_t packedsize, rawsize;
} packchunk;

typedef struct {
    uint32_t pieces;
    uint64_t size;
    uint16_t length;
} packfile;

typedef struct {
    uint64_t offset;
    uint32_t chunk, start, length;
} packpiece;

#pragma pack(pop)

typedef struct {
    uint8_t *data;
    size_t size, capacity;
} packbytes;

typedef struct {
    uint8_t *raw, *packed;
    uint32_t size;
    SIZE_T packedsize;
    DWORD error;
    HANDLE thread;
    const wchar_t *cache;
    wchar_t name[65];
    int reused;
} packjob;

typedef struct {
    wchar_t *program, *folder, *target, *temp, path[32768];
    HANDLE source, out;
    BCRYPT_HASH_HANDLE hash;
    packbytes names, chunks, records, kept;
    packjob jobs[16];
    wchar_t *cache;
    uint32_t threads, started, done, used, files, reused;
    uint64_t offset, total;
    uint8_t *index;
} packer;

typedef struct {
    wchar_t *program, *packed, *target, *temp;
    HANDLE source, old, out;
    uint8_t *small, *index, *next;
} swapper;

__attribute__((format(printf, 1, 2))) static int fail(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
    fflush(stderr);
    return 0;
}

static wchar_t *widepath(const char *path) {
    int count = (int)strlen(path) + 1;
    wchar_t *given = malloc(count * sizeof *given), *full = NULL;
    DWORD size = 0;
    if (given && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, given, count)) {
        size = GetFullPathNameW(given, 0, NULL, NULL);
    }
    if (size) {
        full = malloc((size + 8) * sizeof *full);
    }
    if (full && GetFullPathNameW(given, size, full + 8, NULL)) {
        const wchar_t *prefix = L"\\\\?\\", *rest = full + 8;
        if (!wcsncmp(rest, L"\\\\?\\", 4) || !wcsncmp(rest, L"\\\\.\\", 4)) {
            prefix = L"";
        } else if (!wcsncmp(rest, L"\\\\", 2)) {
            prefix = L"\\\\?\\UNC";
            rest++;
        }
        size_t start = wcslen(prefix), length = wcslen(rest);
        memmove(full + start, rest, (length + 1) * sizeof *full);
        memcpy(full, prefix, start * sizeof *full);
        for (length += start; length && full[length - 1] == L'\\'; length--) {
            full[length - 1] = 0;
        }
    } else {
        free(full);
        full = NULL;
    }
    free(given);
    return full;
}

static int addbytes(packbytes *list, const void *data, size_t size) {
    if (list->size + size > list->capacity) {
        size_t capacity = (list->size + size) * 2 + 4096;
        uint8_t *grown = realloc(list->data, capacity);
        if (!grown) {
            return 0;
        }
        list->data = grown;
        list->capacity = capacity;
    }
    memcpy(list->data + list->size, data, size);
    list->size += size;
    return 1;
}

static int readbytes(HANDLE file, void *data, DWORD size, DWORD *got) {
    DWORD part = 1;
    for (*got = 0; *got < size && part; *got += part) {
        if (!ReadFile(file, (uint8_t *)data + *got, size - *got, &part, NULL)) {
            return 0;
        }
    }
    return 1;
}

static int writebytes(HANDLE file, const void *data, size_t size) {
    const uint8_t *cursor = data;
    while (size) {
        DWORD part = size < (1 << 30) ? (DWORD)size : 1 << 30, written = 0;
        if (!WriteFile(file, cursor, part, &written, NULL) || !written) {
            return 0;
        }
        cursor += written;
        size -= written;
    }
    return 1;
}

static int copybytes(HANDLE from, HANDLE to, uint64_t count) {
    uint8_t *block = malloc(1 << 20);
    int ok = block != NULL;
    while (ok && count) {
        DWORD part = count < (1 << 20) ? (DWORD)count : 1 << 20, got = 0;
        ok = readbytes(from, block, part, &got) && got == part && writebytes(to, block, part);
        count -= part;
    }
    free(block);
    return ok;
}

static int seekto(HANDLE file, uint64_t offset) {
    LARGE_INTEGER position = {.QuadPart = (LONGLONG)offset};
    return SetFilePointerEx(file, position, NULL, FILE_BEGIN);
}

static HANDLE openinput(const wchar_t *path, uint64_t *size) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                              FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    LARGE_INTEGER length = {0};
    if (file != INVALID_HANDLE_VALUE && !GetFileSizeEx(file, &length)) {
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }
    *size = (uint64_t)length.QuadPart;
    return file;
}

static HANDLE createoutput(const wchar_t *target, wchar_t **temp, const char *mode, const char *out) {
    size_t length = wcslen(target) + 5;
    wchar_t *name = malloc(length * sizeof *name);
    HANDLE file = INVALID_HANDLE_VALUE;
    if (name) {
        swprintf(name, length, L"%ls.new", target);
        file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (file == INVALID_HANDLE_VALUE) {
        fail("%s: cannot create %s.new (error %lu)", mode, out, GetLastError());
        free(name);
        name = NULL;
    }
    *temp = name;
    return file;
}

static int finishoutput(HANDLE *file, wchar_t **temp, const wchar_t *target, DWORD flags, const char *mode,
                        const char *out) {
    int closed = CloseHandle(*file);
    *file = INVALID_HANDLE_VALUE;
    if (!closed) {
        return fail("%s: cannot write %s (error %lu)", mode, out, GetLastError());
    }
    int ok = MoveFileExW(*temp, target, flags);
    if (!ok) {
        fail("%s: cannot put %s in place (error %lu), the finished file is %s.new", mode, out, GetLastError(), out);
    }
    free(*temp);
    *temp = NULL;
    return ok;
}

static void closefiles(HANDLE source, HANDLE out, wchar_t *temp) {
    if (source != INVALID_HANDLE_VALUE) {
        CloseHandle(source);
    }
    if (out != INVALID_HANDLE_VALUE) {
        CloseHandle(out);
    }
    if (temp) {
        DeleteFileW(temp);
        free(temp);
    }
}

static DWORD squeeze(const void *data, size_t size, DWORD block, void *out, SIZE_T *got) {
    COMPRESSOR_HANDLE compressor;
    if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, NULL, &compressor)) {
        return GetLastError();
    }
    memset(out, 0, size + 65536);
    int ok =
        (!block || SetCompressorInformation(compressor, COMPRESS_INFORMATION_CLASS_BLOCK_SIZE, &block, sizeof block)) &&
        Compress(compressor, (PVOID)data, size, out, size + 65536, got);
    DWORD error = ok ? 0 : GetLastError();
    CloseCompressor(compressor);
    return error;
}

static int loadchunk(const wchar_t *path, packjob *job) {
    uint64_t size;
    HANDLE file = openinput(path, &size);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD got = 0;
    int ok = size && size <= (64 << 20) + 65536 && readbytes(file, job->packed, (DWORD)size, &got) && got == size;
    CloseHandle(file);
    uint8_t *check = ok ? malloc(job->size) : NULL;
    ok = check && decompress_chunk(job->packed, got, check, job->size) && !memcmp(check, job->raw, job->size);
    free(check);
    job->packedsize = got;
    return ok;
}

static void savechunk(const wchar_t *path, packjob *job) {
    wchar_t part[1100];
    swprintf(part, 1100, L"%ls.%lu.part", path, GetCurrentThreadId());
    HANDLE file = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    int ok = writebytes(file, job->packed, job->packedsize);
    CloseHandle(file);
    if (!ok || !MoveFileExW(part, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(part);
    }
}

static DWORD WINAPI runjob(LPVOID context) {
    packjob *job = context;
    if (!job->packed) {
        job->packed = malloc((64 << 20) + 65536);
    }
    wchar_t path[1024];
    uint8_t digest[32];
    job->reused = 0;
    job->name[0] = 0;
    if (job->packed && job->cache && !BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, job->raw, job->size, digest, 32)) {
        for (int i = 0; i < 32; i++) {
            swprintf(job->name + i * 2, 3, L"%02x", digest[i]);
        }
        swprintf(path, 1024, L"%ls\\%ls", job->cache, job->name);
        job->reused = loadchunk(path, job);
    }
    job->error = !job->packed ? ERROR_OUTOFMEMORY
                 : job->reused ? 0
                               : squeeze(job->raw, job->size, 64 << 20, job->packed, &job->packedsize);
    if (!job->error && !job->reused && job->name[0]) {
        savechunk(path, job);
    }
    return 0;
}

static void waitjob(packjob *job) {
    if (job->thread) {
        WaitForSingleObject(job->thread, INFINITE);
        CloseHandle(job->thread);
        job->thread = NULL;
    }
}

static void startchunk(packer *p) {
    packjob *job = &p->jobs[p->started++ % p->threads];
    job->size = p->used;
    job->cache = p->cache;
    p->used = 0;
    job->thread = CreateThread(NULL, 0, runjob, job, 0, NULL);
    if (!job->thread) {
        runjob(job);
    }
}

static int finishchunk(packer *p) {
    packjob *job = &p->jobs[p->done % p->threads];
    waitjob(job);
    if (job->error) {
        for (int i = 0; i < 16; i++) {
            waitjob(&p->jobs[i]);
        }
        runjob(job);
    }
    if (job->error) {
        return fail("pack: compression failed (error %lu)", job->error);
    }
    packchunk entry = {p->offset, (uint32_t)job->packedsize, job->size};
    if (!writebytes(p->out, job->packed, job->packedsize)) {
        return fail("pack: cannot write, is the disk full? (error %lu)", GetLastError());
    }
    if (BCryptHashData(p->hash, job->packed, (ULONG)job->packedsize, 0) ||
        !addbytes(&p->chunks, &entry, sizeof entry) || !addbytes(&p->kept, job->name, sizeof job->name)) {
        return fail("pack: out of memory");
    }
    p->offset += job->packedsize;
    p->done++;
    p->reused += job->reused;
    fprintf(stderr, "pack: chunk %u %s, %.0f MB packed into %.0f MB\n", p->done, job->reused ? "reused" : "written",
            job->size / 1e6, job->packedsize / 1e6);
    fflush(stderr);
    return 1;
}

static int adddata(packer *p, const uint8_t *data, uint32_t size, uint64_t offset, size_t first) {
    while (size) {
        if (!p->used && p->started - p->done == p->threads && !finishchunk(p)) {
            return 0;
        }
        packjob *job = &p->jobs[p->started % p->threads];
        if (!job->raw && !(job->raw = malloc(64 << 20))) {
            return fail("pack: out of memory");
        }
        uint32_t room = (64 << 20) - p->used, part = size < room ? size : room;
        packpiece *last = p->records.size > first ? (packpiece *)(p->records.data + p->records.size) - 1 : NULL;
        if (last && last->chunk == p->started && last->offset + last->length == offset &&
            last->start + last->length == p->used) {
            last->length += part;
        } else {
            packpiece next = {offset, p->started, p->used, part};
            if (!addbytes(&p->records, &next, sizeof next)) {
                return fail("pack: out of memory");
            }
        }
        memcpy(job->raw + p->used, data, part);
        p->used += part;
        p->total += part;
        data += part;
        offset += part;
        size -= part;
        if (p->used == 64 << 20) {
            startchunk(p);
        }
    }
    return 1;
}

static int isapp(const char *name) {
    return !strncmp(name, "root/Applications/", 18);
}

static int addfile(packer *p, const char *name) {
    uint64_t size, offset = 0;
    HANDLE file = openinput(p->path, &size);
    if (file == INVALID_HANDLE_VALUE) {
        return fail("pack: cannot open %s (error %lu)", name, GetLastError());
    }
    packfile record = {0, size, (uint16_t)strlen(name)};
    size_t at = p->records.size;
    if (!addbytes(&p->records, &record, sizeof record) || !addbytes(&p->records, name, record.length)) {
        CloseHandle(file);
        return fail("pack: out of memory");
    }
    size_t first = p->records.size;
    uint8_t block[65536];
    DWORD got = 1;
    int ok = 1;
    while (ok && got) {
        if (size > 64 << 20 && !(offset % (64 << 20)) && p->used) {
            startchunk(p);
        }
        if (!readbytes(file, block, sizeof block, &got)) {
            ok = fail("pack: cannot read %s (error %lu)", name, GetLastError());
        } else if (got && (size <= 64 << 20 || block[0] || memcmp(block, block + 1, got - 1))) {
            ok = adddata(p, block, got, offset, first);
        }
        offset += got;
    }
    CloseHandle(file);
    if (!ok) {
        return 0;
    }
    if (offset != size) {
        return fail("pack: %s changed while it was read", name);
    }
    if (size > 64 << 20 && p->used) {
        startchunk(p);
    }
    record.pieces = (uint32_t)((p->records.size - first) / sizeof(packpiece));
    memcpy(p->records.data + at, &record, sizeof record);
    p->files++;
    return 1;
}

static int endswith(const char *name, const char *end) {
    size_t length = strlen(name), size = strlen(end);
    return length >= size && !strcmp(name + length - size, end);
}

static int excluded(const char *name) {
    static const char *const hidden[] = {"root/Users", "root/tmp", "root/Library/Caches", "root/etc/resolv.conf"};
    static const char *const looks[] = {"Dark", "AX", "Graphite", "VisibleBezels"};
    const char *slash = strrchr(name, '/'), *leaf = slash ? slash + 1 : name;
    const char *sky = strstr(name, "SkyLight.framework/");
    if (endswith(name, "shaders_metal_osx.pack") || endswith(name, ".rebased") ||
        strstr(name, "RobloxPlayerInstaller.app/") || strstr(name, "RobloxStudioInstaller.app/") ||
        (sky && strstr(sky + 19, "/CursorAsset"))) {
        return 1;
    }
    int appearance = strstr(name, "SystemAppearance.bundle/") && endswith(name, ".car");
    for (int i = 0; i < 4; i++) {
        if ((appearance && strstr(leaf, looks[i])) || !strncmp(name, hidden[i], strlen(hidden[i]))) {
            return 1;
        }
    }
    if (endswith(name, ".tmp")) {
        const char *end = name + strlen(name) - 4, *digit = end;
        while (digit > name && digit[-1] >= '0' && digit[-1] <= '9') {
            digit--;
        }
        if (digit < end && digit - name >= 9 && !memcmp(digit - 9, ".rebased.", 9)) {
            return 1;
        }
    }
    const char *part = name;
    for (int depth = 0; part; depth++) {
        size_t size = strcspn(part, "/");
        if ((size >= 13 && !memcmp(part + size - 13, ".app.previous", 13)) ||
            (size >= 11 && !memcmp(part + size - 11, ".app.failed", 11)) ||
            (depth < 3 && size == 6 && !memcmp(part, "player", 6))) {
            return 1;
        }
        part = part[size] ? part + size + 1 : NULL;
    }
    return 0;
}

static char *relname(const wchar_t *path, int folder) {
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, NULL, 0, NULL, NULL);
    char *name = size ? malloc((size_t)size + 1) : NULL;
    if (name) {
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, name, size, NULL, NULL);
        for (char *slash = strchr(name, '\\'); slash; slash = strchr(slash, '\\')) {
            *slash = '/';
        }
        if (folder) {
            strcat(name, "/");
        }
    }
    return name;
}

static int scanfailed(const wchar_t *path, DWORD error) {
    char *name = relname(path, 0);
    fail("pack: cannot list %s (error %lu)", name ? name : "a folder", error);
    free(name);
    return 0;
}

static int scanfolder(packer *p, size_t base);

static int addentry(packer *p, size_t base, const WIN32_FIND_DATAW *found) {
    int folder = (found->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, ok = 1;
    char *name = relname(p->path + base, folder);
    if (!name) {
        return fail("pack: a file name cannot be stored");
    }
    if (!excluded(name)) {
        if (wcslen(p->path + base) > 519) {
            ok = fail("pack: the name of %s is too long to unpack", name);
        } else if (!folder) {
            if (addbytes(&p->names, &name, sizeof name)) {
                return 1;
            }
            ok = fail("pack: out of memory");
        } else if (!(found->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                   found->dwReserved0 != IO_REPARSE_TAG_SYMLINK) {
            ok = scanfolder(p, base);
        }
    }
    free(name);
    return ok;
}

static int scanfolder(packer *p, size_t base) {
    size_t length = wcslen(p->path);
    WIN32_FIND_DATAW found;
    wcscpy(p->path + length, L"\\*");
    HANDLE search =
        FindFirstFileExW(p->path, FindExInfoBasic, &found, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    p->path[length] = 0;
    if (search == INVALID_HANDLE_VALUE) {
        return scanfailed(p->path + base, GetLastError());
    }
    int ok = 1;
    do {
        if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) {
            continue;
        }
        if (length + wcslen(found.cFileName) + 4 > 32768) {
            ok = fail("pack: a path is too long");
            break;
        }
        p->path[length] = L'\\';
        wcscpy(p->path + length + 1, found.cFileName);
        ok = addentry(p, base, &found);
        p->path[length] = 0;
    } while (ok && FindNextFileW(search, &found));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES) {
        ok = scanfailed(p->path + base, GetLastError());
    }
    FindClose(search);
    return ok;
}

static const char *extension(const char *name) {
    const char *slash = strrchr(name, '/'), *leaf = slash ? slash + 1 : name, *dot = strrchr(leaf, '.');
    while (*leaf == '.') {
        leaf++;
    }
    return dot && dot > leaf ? dot : "";
}

static int order(const void *left, const void *right) {
    const char *a = *(const char *const *)left, *b = *(const char *const *)right;
    size_t x = strcspn(a, "/"), y = strcspn(b, "/");
    if (isapp(a) != isapp(b)) {
        return isapp(a) - isapp(b);
    }
    int result = memcmp(a, b, x < y ? x : y);
    if (!result) {
        result = (x > y) - (x < y);
    }
    if (!result) {
        result = strcmp(extension(a), extension(b));
    }
    return result ? result : strcmp(a, b);
}

static void prune(packer *p) {
    wchar_t path[1024];
    WIN32_FIND_DATAW found;
    swprintf(path, 1024, L"%ls\\*", p->cache);
    HANDLE search = FindFirstFileW(path, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        int used = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                   wcsspn(found.cFileName, L"0123456789abcdef") != 64;
        for (size_t at = 0; !used && at < p->kept.size; at += 65 * sizeof(wchar_t)) {
            used = !wcscmp(found.cFileName, (const wchar_t *)(p->kept.data + at));
        }
        if (!used) {
            swprintf(path, 1024, L"%ls\\%ls", p->cache, found.cFileName);
            DeleteFileW(path);
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
}

static int writepack(packer *p, const char *program, const char *folder, const char *out) {
    static const wchar_t *const tops[] = {L"root", L"dyld-mini"};
    p->program = widepath(program);
    p->folder = widepath(folder);
    p->target = widepath(out);
    if (!p->program || !p->folder || !p->target || wcslen(p->folder) > 32000) {
        return fail("pack: a path cannot be used");
    }
    DWORD attributes = GetFileAttributesW(p->target);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return fail("pack: %s is a folder", out);
    }
    size_t base = wcslen(p->folder) + 1;
    for (int i = 0; i < 2; i++) {
        swprintf(p->path, 32768, L"%ls\\%ls", p->folder, tops[i]);
        attributes = GetFileAttributesW(p->path);
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            return fail("pack: there is no %ls folder in %s", tops[i], folder);
        }
        if (!scanfolder(p, base)) {
            return 0;
        }
    }
    char **names = (char **)p->names.data;
    size_t count = p->names.size / sizeof *names;
    if (!count) {
        return fail("pack: there is nothing to pack in %s", folder);
    }
    qsort(names, count, sizeof *names, order);

    uint64_t size;
    p->source = openinput(p->program, &size);
    if (p->source == INVALID_HANDLE_VALUE) {
        return fail("pack: cannot open %s (error %lu)", program, GetLastError());
    }
    p->out = createoutput(p->target, &p->temp, "pack", out);
    if (p->out == INVALID_HANDLE_VALUE) {
        return 0;
    }
    if (!copybytes(p->source, p->out, size)) {
        return fail("pack: cannot copy %s (error %lu)", program, GetLastError());
    }
    CloseHandle(p->source);
    p->source = INVALID_HANDLE_VALUE;
    p->offset = size;
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &p->hash, NULL, 0, NULL, 0, 0)) {
        return fail("pack: SHA-256 is not available");
    }

    SYSTEM_INFO system;
    GetSystemInfo(&system);
    MEMORYSTATUSEX memory = {.dwLength = sizeof memory};
    GlobalMemoryStatusEx(&memory);
    p->threads = system.dwNumberOfProcessors < 16 ? system.dwNumberOfProcessors : 16;
    while (p->threads > 1 && p->threads * (768ull << 20) > memory.ullAvailPageFile) {
        p->threads--;
    }
    fprintf(stderr, "pack: %zu files, %u compression threads\n", count, p->threads);
    fflush(stderr);
    const char *cache = getenv("ROBLOX_PACK_CACHE");
    p->cache = cache ? widepath(cache) : NULL;
    if (p->cache) {
        CreateDirectoryW(p->cache, NULL);
    }
    for (size_t i = 0; i < count; i++) {
        if (i && isapp(names[i]) && !isapp(names[i - 1]) && p->used) {
            startchunk(p);
        }
        wcscpy(p->path, p->folder);
        p->path[base - 1] = L'\\';
        MultiByteToWideChar(CP_UTF8, 0, names[i], -1, p->path + base, (int)(32768 - base));
        for (wchar_t *character = p->path + base; *character; character++) {
            if (*character == L'/') {
                *character = L'\\';
            }
        }
        if (!addfile(p, names[i])) {
            return 0;
        }
    }
    if (p->used) {
        startchunk(p);
    }
    while (p->done < p->started) {
        if (!finishchunk(p)) {
            return 0;
        }
    }

    if (!addbytes(&p->chunks, p->records.data, p->records.size)) {
        return fail("pack: out of memory");
    }
    p->index = malloc(p->chunks.size + 65536);
    SIZE_T packedsize = 0;
    DWORD error = p->index ? squeeze(p->chunks.data, p->chunks.size, 0, p->index, &packedsize) : ERROR_OUTOFMEMORY;
    if (error) {
        return fail("pack: compression failed (error %lu)", error);
    }
    packtrailer trailer = {.offset = p->offset,
                           .packedsize = (uint32_t)packedsize,
                           .rawsize = (uint32_t)p->chunks.size,
                           .chunks = p->done,
                           .files = p->files,
                           .total = p->total};
    memcpy(trailer.magic, "MACPACK1", 8);
    uint8_t digest[32];
    if (BCryptHashData(p->hash, p->chunks.data, (ULONG)p->chunks.size, 0) ||
        BCryptFinishHash(p->hash, digest, sizeof digest, 0)) {
        return fail("pack: SHA-256 failed");
    }
    memcpy(&trailer.version, digest, 8);
    if (!writebytes(p->out, p->index, packedsize) || !writebytes(p->out, &trailer, sizeof trailer)) {
        return fail("pack: cannot write %s (error %lu)", out, GetLastError());
    }
    if (!finishoutput(&p->out, &p->temp, p->target, MOVEFILE_REPLACE_EXISTING, "pack", out)) {
        return 0;
    }
    fprintf(stderr, "pack: %s: %.0f MB, with %u files of %.0f MB in %u chunks, %u of them reused\n", out,
            (p->offset + packedsize + sizeof trailer) / 1e6, p->files, p->total / 1e6, p->done, p->reused);
    if (p->cache) {
        prune(p);
    }
    return 1;
}

int packprogram(const char *program, const char *folder, const char *out) {
    packer *p = calloc(1, sizeof *p);
    if (!p) {
        return fail("pack: out of memory");
    }
    p->source = p->out = INVALID_HANDLE_VALUE;
    int ok = writepack(p, program, folder, out);
    for (int i = 0; i < 16; i++) {
        waitjob(&p->jobs[i]);
        free(p->jobs[i].raw);
        free(p->jobs[i].packed);
    }
    closefiles(p->source, p->out, p->temp);
    if (p->hash) {
        BCryptDestroyHash(p->hash);
    }
    for (size_t i = 0; i < p->names.size / sizeof(char *); i++) {
        free(((char **)p->names.data)[i]);
    }
    free(p->names.data);
    free(p->chunks.data);
    free(p->records.data);
    free(p->kept.data);
    free(p->cache);
    free(p->index);
    free(p->program);
    free(p->folder);
    free(p->target);
    free(p);
    return ok;
}

static int writeswap(swapper *s, const char *program, const char *packed, const char *out) {
    s->program = widepath(program);
    s->packed = widepath(packed);
    s->target = widepath(out);
    if (!s->program || !s->packed || !s->target) {
        return fail("replace: a path cannot be used");
    }
    uint64_t oldsize, size;
    s->old = openinput(s->packed, &oldsize);
    if (s->old == INVALID_HANDLE_VALUE) {
        return fail("replace: cannot open %s (error %lu)", packed, GetLastError());
    }
    packtrailer trailer;
    DWORD got = 0;
    if (oldsize < sizeof trailer || !seekto(s->old, oldsize - sizeof trailer) ||
        !readbytes(s->old, &trailer, sizeof trailer, &got) || got != sizeof trailer ||
        memcmp(trailer.magic, "MACPACK1", 8)) {
        return fail("replace: %s does not carry the Mac files", packed);
    }
    if (GetFileAttributesW(s->target) != INVALID_FILE_ATTRIBUTES) {
        return fail("replace: %s already exists", out);
    }
    uint64_t end = oldsize - sizeof trailer;
    if (trailer.offset > end || trailer.packedsize > end - trailer.offset ||
        trailer.chunks > trailer.rawsize / sizeof(packchunk)) {
        return fail("replace: %s is damaged", packed);
    }
    s->small = malloc((size_t)trailer.packedsize + 1);
    s->index = malloc((size_t)trailer.rawsize + 1);
    s->next = malloc((size_t)trailer.rawsize + 65536);
    if (!s->small || !s->index || !s->next) {
        return fail("replace: out of memory");
    }
    if (!seekto(s->old, trailer.offset) || !readbytes(s->old, s->small, trailer.packedsize, &got) ||
        got != trailer.packedsize || !decompress_chunk(s->small, trailer.packedsize, s->index, trailer.rawsize)) {
        return fail("replace: %s is damaged", packed);
    }
    packchunk *chunks = (packchunk *)s->index;
    uint64_t first = trailer.chunks ? chunks[0].offset : trailer.offset;
    for (uint32_t i = 0; i < trailer.chunks; i++) {
        if (chunks[i].offset < first || chunks[i].offset > trailer.offset ||
            chunks[i].packedsize > trailer.offset - chunks[i].offset) {
            return fail("replace: %s is damaged", packed);
        }
    }
    static const char needed[] = "dyld-mini/commpage.bin";
    int present = 0;
    for (uint64_t at = (uint64_t)trailer.chunks * sizeof(packchunk); !present && at + sizeof needed - 1 <= trailer.rawsize;
         at++) {
        present = !memcmp((const uint8_t *)s->index + at, needed, sizeof needed - 1);
    }
    if (!present) {
        return fail("replace: %s was made by an older version, run --pack instead", packed);
    }
    s->source = openinput(s->program, &size);
    if (s->source == INVALID_HANDLE_VALUE) {
        return fail("replace: cannot open %s (error %lu)", program, GetLastError());
    }
    for (uint32_t i = 0; i < trailer.chunks; i++) {
        chunks[i].offset = chunks[i].offset - first + size;
    }
    SIZE_T packedsize = 0;
    DWORD error = squeeze(s->index, trailer.rawsize, 0, s->next, &packedsize);
    if (error) {
        return fail("replace: compression failed (error %lu)", error);
    }
    s->out = createoutput(s->target, &s->temp, "replace", out);
    if (s->out == INVALID_HANDLE_VALUE) {
        return 0;
    }
    uint64_t data = trailer.offset - first;
    trailer.offset = size + data;
    trailer.packedsize = (uint32_t)packedsize;
    if (!copybytes(s->source, s->out, size) || !seekto(s->old, first) || !copybytes(s->old, s->out, data) ||
        !writebytes(s->out, s->next, packedsize) || !writebytes(s->out, &trailer, sizeof trailer)) {
        return fail("replace: cannot write %s (error %lu)", out, GetLastError());
    }
    if (!finishoutput(&s->out, &s->temp, s->target, 0, "replace", out)) {
        return 0;
    }
    fprintf(stderr, "replace: %s: %.0f MB\n", out, (trailer.offset + packedsize + sizeof trailer) / 1e6);
    return 1;
}

int replaceprogram(const char *program, const char *packed, const char *out) {
    swapper s = {.source = INVALID_HANDLE_VALUE, .old = INVALID_HANDLE_VALUE, .out = INVALID_HANDLE_VALUE};
    char iconed[MAX_PATH * 3];
    snprintf(iconed, sizeof iconed, "%s.program", out);
    if (!CopyFileA(program, iconed, FALSE)) {
        return fail("replace: cannot open %s (error %lu)", program, GetLastError());
    }
    if (!keepicon(packed, iconed)) {
        fputs("replace: the new program has no icon\n", stderr);
    }
    int ok = writeswap(&s, iconed, packed, out);
    if (s.old != INVALID_HANDLE_VALUE) {
        CloseHandle(s.old);
    }
    closefiles(s.source, s.out, s.temp);
    free(s.small);
    free(s.index);
    free(s.next);
    free(s.program);
    free(s.packed);
    free(s.target);
    DeleteFileA(iconed);
    return ok;
}
