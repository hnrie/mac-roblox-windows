#include "common.h"
#include "functions.h"
#include "findcalls.h"

uint8_t *g_cache_base;
uint64_t g_cache_original_base;
int64_t g_cache_offset;
uint64_t g_cache_size;

typedef struct {
    uint64_t address, size, file_offset, rebase_offset, rebase_size, flags;
    uint32_t max_protection, protection;
    int file;
} CacheMapping;

typedef struct {
    HANDLE handle, section;
    uint64_t size;
    char path[MAX_PATH];
} CacheFile;

typedef struct {
    uint64_t address, size;
} CacheGap;

static CacheFile g_cache_files[16];

static int g_file_count;
static CacheMapping g_mappings[128];
static int g_mapping_count;
static uint8_t *g_cache_header;
static uint64_t g_dynamic_offset, g_dynamic_size;
static uint8_t g_cache_uuid[16];

static uint64_t *g_image_addresses;
static char **g_image_paths;
static MacImage **g_images;
static int g_image_count;
static const uint8_t *g_path_trie;
static uint64_t g_path_trie_size;

static CacheGap *g_gaps;
static int g_gap_count;
static HANDLE g_full_cache_files[16];
static char fullpath[MAX_PATH * 2];
static int fullcopy;

static void *(WINAPI *alloc2)(HANDLE, void *, SIZE_T, ULONG, ULONG, void *, ULONG);
static void *(WINAPI *mapview3)(HANDLE, HANDLE, void *, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);

static void load_gap_list(void);

static void read_cache_file(int file_index, uint64_t offset, void *destination, uint64_t size) {
    uint8_t *bytes = destination;
    while (size) {
        DWORD chunk = size > (64u << 20) ? (64u << 20) : (DWORD)size, bytes_read = 0;
        OVERLAPPED overlapped = {0};
        overlapped.Offset = (DWORD)offset;
        overlapped.OffsetHigh = (DWORD)(offset >> 32);
        if (!ReadFile(g_cache_files[file_index].handle, bytes, chunk, &bytes_read, &overlapped) ||
            bytes_read != chunk) {
            stop_with_error("read %s @%llx failed (%lu)", g_cache_files[file_index].path, (unsigned long long)offset,
                            GetLastError());
        }
        bytes += chunk;
        offset += chunk;
        size -= chunk;
    }
}

static int open_cache_file(const char *path) {
    CacheFile *cache_file = &g_cache_files[g_file_count];
    cache_file->handle = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ, 0, OPEN_EXISTING,
                                     FILE_FLAG_RANDOM_ACCESS, 0);
    if (cache_file->handle == INVALID_HANDLE_VALUE) {
        stop_with_error("cannot open cache file %s", path);
    }
    LARGE_INTEGER file_size;
    GetFileSizeEx(cache_file->handle, &file_size);
    cache_file->size = file_size.QuadPart;
    cache_file->section = CreateFileMappingA(cache_file->handle, 0, PAGE_EXECUTE_WRITECOPY, 0, 0, 0);
    if (!cache_file->section) {
        stop_with_error("CreateFileMapping %s failed (%lu)", path, GetLastError());
    }
    snprintf(cache_file->path, sizeof cache_file->path, "%s", path);
    return g_file_count++;
}

static void read_mappings(int file_index, const uint8_t *header) {
    uint32_t moff = *(uint32_t *)(header + 0x10), mcount = *(uint32_t *)(header + 0x14);
    uint32_t wsoff = *(uint32_t *)(header + 0x138), wscount = *(uint32_t *)(header + 0x13C);
    if (wscount) {
        for (uint32_t i = 0; i < wscount; i++) {
            const uint8_t *bytes = header + wsoff + i * 56;
            CacheMapping *mapping = &g_mappings[g_mapping_count++];
            memcpy(&mapping->address, bytes, 48);
            memcpy(&mapping->max_protection, bytes + 48, 8);
            mapping->file = file_index;
        }
    } else {
        for (uint32_t i = 0; i < mcount; i++) {
            const uint8_t *bytes = header + moff + i * 32;
            CacheMapping *mapping = &g_mappings[g_mapping_count++];
            memset(mapping, 0, sizeof *mapping);
            memcpy(&mapping->address, bytes, 24);
            memcpy(&mapping->max_protection, bytes + 24, 8);
            mapping->file = file_index;
        }
    }
}

typedef struct {
    uint32_t version, page_size, page_starts_offset, page_starts_count, page_extras_offset, page_extras_count;
    uint64_t delta_mask, value_add;
} RebaseInfo;

static uint64_t apply_rebase_info(uint8_t *mapping_rt, const uint8_t *info) {
    const RebaseInfo *rebase = (const RebaseInfo *)info;
    if (rebase->version != 2) {
        stop_with_error("unsupported slide info version %u", rebase->version);
    }
    const uint16_t *starts = (const uint16_t *)(info + rebase->page_starts_offset);
    const uint16_t *extras = (const uint16_t *)(info + rebase->page_extras_offset);
    uint64_t delta_mask = rebase->delta_mask, value_mask = ~delta_mask;
    int delta_shift = __builtin_ctzll(delta_mask) - 2;
    uint64_t fixed = 0;
    for (uint32_t i = 0; i < rebase->page_starts_count; i++) {
        uint16_t page_start = starts[i];
        if (page_start == 0x4000) {
            continue;
        }
        uint8_t *page = mapping_rt + (uint64_t)i * rebase->page_size;
        for (int error = 0;; error++) {
            uint16_t start_entry = (page_start & 0x8000) ? extras[(page_start & 0x3FFF) + error] : page_start;
            uint32_t offset = (uint32_t)(start_entry & 0x3FFF) * 4;
            uint64_t delta = 1;
            while (delta) {
                uint64_t *location = (uint64_t *)(page + offset);
                uint64_t raw_value = *location;
                delta = (raw_value & delta_mask) >> delta_shift;
                uint64_t value = raw_value & value_mask;
                if (value) {
                    value += rebase->value_add + (uint64_t)g_cache_offset;
                }
                *location = value;
                offset += (uint32_t)delta;
                fixed++;
            }
            if (!(page_start & 0x8000) || (start_entry & 0x8000)) {
                break;
            }
        }
    }
    return fixed;
}

static void carve(uint8_t *at, uint64_t size) {
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery(at, &info, sizeof info) || info.State != MEM_RESERVE ||
        ((info.AllocationBase != at || info.RegionSize != size) &&
         !VirtualFree(at, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))) {
        stop_with_error("cannot split the shared cache region at %p (%lu)", (void *)at, GetLastError());
    }
}

static uint8_t *claim(uint64_t *cursor, uint64_t address, uint64_t size) {
    uint8_t *runtime = g_cache_base + (address - g_cache_original_base);
    if (address > *cursor) {
        uint8_t *unused = g_cache_base + (*cursor - g_cache_original_base);
        carve(unused, address - *cursor);
        VirtualFree(unused, 0, MEM_RELEASE);
    }
    carve(runtime, size);
    *cursor = address + size;
    return runtime;
}

static void mapview(const CacheMapping *mapping, uint64_t address, uint64_t size, DWORD protection) {
    uint8_t *runtime = g_cache_base + (address - g_cache_original_base);
    carve(runtime, size);
    if (mapview3(g_cache_files[mapping->file].section, GetCurrentProcess(), runtime,
                 mapping->file_offset + (address - mapping->address), size, MEM_REPLACE_PLACEHOLDER, protection, NULL,
                 0) != runtime) {
        stop_with_error("MapViewOfFile3 %#llx failed (%lu)", (unsigned long long)address, GetLastError());
    }
}

static void mapcode(const CacheMapping *mapping) {
    uint64_t at = mapping->address, end = at + mapping->size;
    for (int i = 0; i < g_gap_count && at < end; i++) {
        uint64_t hole = g_gaps[i].address, after = hole + g_gaps[i].size;
        if (after <= at || hole >= end) {
            continue;
        }
        if (hole > at) {
            mapview(mapping, at, hole - at, PAGE_EXECUTE_WRITECOPY);
        }
        at = after;
    }
    if (at < end) {
        mapview(mapping, at, end - at, PAGE_EXECUTE_WRITECOPY);
    }
}

static void commit(uint8_t *runtime, uint64_t size) {
    if (alloc2(GetCurrentProcess(), runtime, size, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
               NULL, 0) != runtime) {
        stop_with_error("VirtualAlloc2 cache group %p+%#llx failed (%lu)", (void *)runtime, (unsigned long long)size,
                        GetLastError());
    }
}

typedef struct {
    char magic[8];
    uint8_t uuid[16];
    uint64_t base, stamp;
    uint32_t n, pad;

    struct {
        uint64_t addr, size, off;
    } g[64];
} RebasedHeader;

static void get_rebased_path(char *text, size_t size) {
    snprintf(text, size, "%s.rebased", g_cache_files[0].path);
}

static void fill_rebased_header(RebasedHeader *header, void *grp_, int group_count) {
    struct {
        int i, j;
        uint64_t addr, size, end;
    } *groups = grp_;

    memset(header, 0, sizeof *header);
    memcpy(header->magic, "MACREB2", 8);
    memcpy(header->uuid, g_cache_uuid, 16);
    header->base = (uint64_t)g_cache_base;
    header->n = (uint32_t)group_count;
    FILETIME file_time;
    if (GetFileTime(g_cache_files[0].handle, NULL, NULL, &file_time)) {
        header->stamp = (uint64_t)file_time.dwHighDateTime << 32 | file_time.dwLowDateTime;
    }
    uint64_t offset = 0x10000;
    for (int group = 0; group < group_count; group++) {
        header->g[group].addr = groups[group].addr;
        header->g[group].size = groups[group].size;
        header->g[group].off = offset;
        offset += (groups[group].size + 0xFFFF) & ~0xFFFFull;
    }
}

static int map_rebased_views(HANDLE file, const RebasedHeader *header) {
    HANDLE snapshot = CreateFileMappingA(file, 0, PAGE_WRITECOPY, 0, 0, 0);
    if (!snapshot) {
        return 0;
    }
    uint32_t group = 0;
    for (; group < header->n; group++) {
        uint8_t *runtime = g_cache_base + (header->g[group].addr - g_cache_original_base);
        if (mapview3(snapshot, GetCurrentProcess(), runtime, header->g[group].off, header->g[group].size,
                     MEM_REPLACE_PLACEHOLDER, PAGE_WRITECOPY, NULL, 0) != runtime) {
            LOG_ERROR("rebased cache: mapping %#llx failed (%lu)", (unsigned long long)header->g[group].addr,
                      GetLastError());
            break;
        }
    }
    CloseHandle(snapshot);
    return (int)group;
}

static int map_rebased_file(void *groups, int group_count) {
    char path[MAX_PATH + 16];
    get_rebased_path(path, sizeof path);
    RebasedHeader want, have;
    fill_rebased_header(&want, groups, group_count);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, 0, OPEN_EXISTING,
                              FILE_FLAG_RANDOM_ACCESS, 0);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD bytes_read = 0;
    LARGE_INTEGER file_size;
    int mapped = 0;
    if (ReadFile(file, &have, sizeof have, &bytes_read, 0) && bytes_read == sizeof have &&
        !memcmp(&have, &want, sizeof have) && GetFileSizeEx(file, &file_size) &&
        (uint64_t)file_size.QuadPart >= want.g[group_count - 1].off + want.g[group_count - 1].size) {
        mapped = map_rebased_views(file, &have);
    }
    CloseHandle(file);
    return mapped;
}

static void removetemps(void) {
    const char *path = g_cache_files[0].path, *name = path;
    for (const char *at = path; *at; at++) {
        if (*at == '/' || *at == '\\') {
            name = at + 1;
        }
    }
    char pattern[MAX_PATH + 32];
    snprintf(pattern, sizeof pattern, "%s.rebased.*.tmp", path);
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        char old[MAX_PATH * 2];
        snprintf(old, sizeof old, "%.*s%s", (int)(name - path), path, found.cFileName);
        DeleteFileA(old);
    } while (FindNextFileA(search, &found));
    FindClose(search);
}

static int write_rebased_file(void *groups, int group_count) {
    char path[MAX_PATH + 16], other_path[MAX_PATH + 32];
    get_rebased_path(path, sizeof path);
    snprintf(other_path, sizeof other_path, "%s.0.tmp", path);
    RebasedHeader header;
    fill_rebased_header(&header, groups, group_count);
    int ok = 1;
    HANDLE file = CreateFileA(other_path, GENERIC_READ | GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    uint8_t *header_bytes = calloc(1, 0x10000);
    memcpy(header_bytes, &header, sizeof header);
    DWORD bytes_written;
    ok = WriteFile(file, header_bytes, 0x10000, &bytes_written, 0) && bytes_written == 0x10000;
    free(header_bytes);
    for (int group = 0; ok && group < group_count; group++) {
        LARGE_INTEGER position;
        position.QuadPart = (LONGLONG)header.g[group].off;
        ok = SetFilePointerEx(file, position, 0, FILE_BEGIN);
        for (uint64_t object = 0; ok && object < header.g[group].size; object += 0x1000000) {
            DWORD length =
                (DWORD)(header.g[group].size - object < 0x1000000 ? header.g[group].size - object : 0x1000000);
            ok = WriteFile(file, g_cache_base + (header.g[group].addr - g_cache_original_base) + object, length,
                           &bytes_written, 0) &&
                 bytes_written == length;
        }
    }
    CloseHandle(file);
    if (ok) {
        ok = MoveFileExA(other_path, path, MOVEFILE_REPLACE_EXISTING);
    }
    if (!ok) {
        LOG_WARNING("rebased cache: could not save %s (%lu); data stays in memory", path, GetLastError());
        DeleteFileA(other_path);
        return 0;
    }
    for (int group = 0; group < group_count; group++) {
        VirtualFree(g_cache_base + (header.g[group].addr - g_cache_original_base), header.g[group].size,
                    MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    }
    if (map_rebased_file(groups, group_count) != group_count) {
        stop_with_error("The rebased Mac files beside the cache could not be mapped. Try \"Repair\".");
    }
    return 1;
}

void map_shared_cache(const char *main_path) {
    HMODULE kernel = GetModuleHandleA("kernelbase.dll");
    alloc2 = (void *)GetProcAddress(kernel, "VirtualAlloc2");
    mapview3 = (void *)GetProcAddress(kernel, "MapViewOfFile3");
    if (!alloc2 || !mapview3) {
        stop_with_error("Windows 10 version 1803 or newer is needed.");
    }
    int main_file = open_cache_file(main_path);

    enum { HDRLEN = 0x100000 };

    uint8_t *hdrbuf = malloc(HDRLEN);
    read_cache_file(main_file, 0, hdrbuf, HDRLEN);
    if (memcmp(hdrbuf, "dyld_v1", 7)) {
        stop_with_error("%s is not a dyld shared cache", main_path);
    }
    g_cache_header = hdrbuf;
    memcpy(g_cache_uuid, hdrbuf + 0x58, 16);
    g_cache_original_base = *(uint64_t *)(hdrbuf + 0xE0);
    g_cache_size = *(uint64_t *)(hdrbuf + 0xE8);
    g_dynamic_offset = *(uint64_t *)(hdrbuf + 0x1F0);
    g_dynamic_size = *(uint64_t *)(hdrbuf + 0x1F8);
    read_mappings(main_file, hdrbuf);
    uint32_t sc_off = *(uint32_t *)(hdrbuf + 0x188), sc_count = *(uint32_t *)(hdrbuf + 0x18C);
    for (uint32_t i = 0; i < sc_count; i++) {
        const char *suffix = (const char *)hdrbuf + sc_off + i * 56 + 24;
        char path[MAX_PATH];
        snprintf(path, sizeof path, "%s%s", main_path, suffix);
        int file_index = open_cache_file(path);
        uint8_t subcache_header[0x4000];
        read_cache_file(file_index, 0, subcache_header, sizeof subcache_header);
        read_mappings(file_index, subcache_header);
    }

    for (int i = 0; i < g_mapping_count; i++) {
        for (int j = i + 1; j < g_mapping_count; j++) {
            if (g_mappings[j].address < g_mappings[i].address) {
                CacheMapping swapped = g_mappings[i];
                g_mappings[i] = g_mappings[j];
                g_mappings[j] = swapped;
            }
        }
    }
    load_gap_list();

    uint64_t span = g_cache_size;
    for (int i = 0; i < g_mapping_count; i++) {
        uint64_t reach = g_mappings[i].address + g_mappings[i].size - g_cache_original_base;
        span = reach > span ? reach : span;
    }
    if (g_dynamic_offset && g_dynamic_offset + g_dynamic_size > span) {
        span = g_dynamic_offset + g_dynamic_size;
    }
    span = (span + 0xFFFF) & ~0xFFFFull;
    uint64_t cands[] = {g_cache_original_base, 0x7E0000000000ull, 0x7D0000000000ull, 0x7C0000000000ull,
                        0x6E0000000000ull,     0x5E0000000000ull, 0x4E0000000000ull};
    for (size_t i = 0; !g_cache_base && i < sizeof cands / sizeof *cands; i++) {
        g_cache_base = alloc2(GetCurrentProcess(), (void *)cands[i], span, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                              PAGE_NOACCESS, NULL, 0);
    }
    if (!g_cache_base) {
        stop_with_error("no free %llu GB region for the shared cache", (unsigned long long)(span >> 30));
    }
    uint64_t base = (uint64_t)g_cache_base;
    g_cache_offset = (int64_t)(base - g_cache_original_base);
    LOG_INFO("shared cache: %d files, %d mappings, region %#llx+%#llx mapped at %#llx (slide %+lld)", g_file_count,
             g_mapping_count, (unsigned long long)g_cache_original_base, (unsigned long long)span,
             (unsigned long long)base, (long long)g_cache_offset);

    uint64_t started = GetTickCount64(), slid = 0, paged = 0, cursor = g_cache_original_base;

    struct {
        int i, j;
        uint64_t addr, size, end;
    } groups[64];

    int group_count = 0, nslid = 0;
    for (int i = 0; i < g_mapping_count;) {
        CacheMapping *mapping = &g_mappings[i];
        if (mapping->protection & 4) {
            claim(&cursor, mapping->address, mapping->size);
            mapcode(mapping);
            i++;
            continue;
        }
        int j = i;
        uint64_t end = mapping->address + mapping->size;
        while (j + 1 < g_mapping_count && g_mappings[j + 1].address == end && !(g_mappings[j + 1].protection & 4)) {
            j++;
            end += g_mappings[j].size;
        }
        uint64_t extra = (g_dynamic_offset && g_cache_original_base + g_dynamic_offset == end)
                             ? (g_dynamic_size + 0xFFF) & ~0xFFFull
                             : 0;
        uint64_t gsize = end - mapping->address + extra;

        int readonly = 1;
        for (int k = i; k <= j && readonly; k++) {
            readonly = !g_mappings[k].rebase_size && (g_mappings[k].protection & 7) == 1;
        }
        if (readonly) {
            for (int k = i; k <= j; k++) {
                claim(&cursor, g_mappings[k].address, g_mappings[k].size);
                mapview(&g_mappings[k], g_mappings[k].address, g_mappings[k].size, PAGE_READONLY);
                paged += g_mappings[k].size;
            }
            if (extra) {
                commit(claim(&cursor, end, extra), extra);
            }
            i = j + 1;
            continue;
        }
        if (group_count < 64) {
            claim(&cursor, mapping->address, gsize);
            groups[group_count].i = i;
            groups[group_count].j = j;
            groups[group_count].addr = mapping->address;
            groups[group_count].size = gsize;
            groups[group_count].end = end;
            nslid += extra == 0;
            group_count++;
        } else {
            stop_with_error("too many cache data groups");
        }
        i = j + 1;
    }
    if (cursor < g_cache_original_base + span) {
        VirtualFree(g_cache_base + (cursor - g_cache_original_base), 0, MEM_RELEASE);
    }

    removetemps();
    int usable = group_count && nslid == group_count && !getenv("ROBLOX_LOAD_ALL_LIBRARIES");
    int mapped = usable ? map_rebased_file(groups, group_count) : 0;
    for (int group = mapped; group < group_count; group++) {
        commit(g_cache_base + (groups[group].addr - g_cache_original_base), groups[group].size);
        for (int k = groups[group].i; k <= groups[group].j; k++) {
            CacheMapping *member = &g_mappings[k];
            uint8_t *member_runtime = g_cache_base + (member->address - g_cache_original_base);
            read_cache_file(member->file, member->file_offset, member_runtime, member->size);
            if (member->rebase_size) {
                uint8_t *rebase_info = malloc(member->rebase_size);
                read_cache_file(member->file, member->rebase_offset, rebase_info, member->rebase_size);
                slid += apply_rebase_info(member_runtime, rebase_info);
                free(rebase_info);
            }
        }
    }
    if (usable && !mapped && write_rebased_file(groups, group_count)) {
        LOG_INFO("shared cache data rebased and saved beside the cache; mapped from there");
    } else if (usable && mapped == group_count) {
        LOG_INFO("shared cache data mapped from the rebased copy");
    }
    LOG_INFO("shared cache mapped in %llu ms, %llu pointers rebased, %llu MB paged in when first used",
             (unsigned long long)(GetTickCount64() - started), (unsigned long long)slid,
             (unsigned long long)(paged >> 20));

    uint32_t img_off = *(uint32_t *)(hdrbuf + 0x1C0), img_count = *(uint32_t *)(hdrbuf + 0x1C4);
    g_image_count = (int)img_count;
    g_image_addresses = allocate(g_image_count, 8);
    g_image_paths = allocate(g_image_count, sizeof(char *));
    g_images = allocate(g_image_count, sizeof(MacImage *));
    uint8_t *table = malloc((size_t)img_count * 32);
    read_cache_file(main_file, img_off, table, (uint64_t)img_count * 32);
    for (int i = 0; i < g_image_count; i++) {
        uint64_t address;
        uint32_t path_offset;
        memcpy(&address, table + i * 32, 8);
        memcpy(&path_offset, table + i * 32 + 24, 4);
        g_image_addresses[i] = address;
        char text[1024];
        read_cache_file(main_file, path_offset, text, sizeof text);
        text[1023] = 0;
        g_image_paths[i] = copy_string(text);
    }
    free(table);
    uint64_t trie_addr = *(uint64_t *)(hdrbuf + 0x108);
    g_path_trie_size = *(uint64_t *)(hdrbuf + 0x110);
    g_path_trie = g_cache_base + (trie_addr - g_cache_original_base);
}

int cache_contains(const void *data) {
    return (const uint8_t *)data >= g_cache_base && (const uint8_t *)data < g_cache_base + g_cache_size;
}

void get_cache_info(uint64_t *base, uint64_t *size, uint8_t uuid[16]) {
    if (base) {
        *base = (uint64_t)g_cache_base;
    }
    if (size) {
        *size = g_cache_size;
    }
    if (uuid) {
        memcpy(uuid, g_cache_uuid, 16);
    }
}

int cache_image_count(void) {
    return g_image_count;
}

const char *cache_image_path(int index) {
    return g_image_paths[index];
}

MacImage *cache_image_by_index(int index) {
    if (index < 0 || index >= g_image_count) {
        return NULL;
    }
    MacImage *image = __atomic_load_n(&g_images[index], __ATOMIC_ACQUIRE);
    if (image) {
        return image;
    }
    image = allocate(1, sizeof *image);
    image->path = g_image_paths[index];
    image->header = g_cache_base + (g_image_addresses[index] - g_cache_original_base);
    image->offset = g_cache_offset;
    image->in_cache = 1;
    image->cache_index = index;
    parse_image(image);
    MacImage *first = InterlockedCompareExchangePointer((void *volatile *)&g_images[index], image, NULL);
    if (first) {
        free(image->dependency_paths);
        free(image->dependencies);
        free(image->dependency_kinds);
        free(image);
        return first;
    }
    return image;
}

const uint8_t *find_in_trie(const uint8_t *start, const uint8_t *end, const char *text) {
    const uint8_t *bytes = start;
    while (bytes < end) {
        const uint8_t *cursor = bytes;
        uint64_t term = read_unsigned_leb(&cursor, end);
        if (*text == 0 && term) {
            return cursor;
        }
        const uint8_t *children = cursor + term;
        if (children >= end) {
            return NULL;
        }
        uint8_t edge_count = *children++;
        const uint8_t *next = NULL;
        for (uint8_t i = 0; i < edge_count; i++) {
            const char *edge = (const char *)children;
            size_t length = strlen(edge);
            children += length + 1;
            uint64_t offset = read_unsigned_leb(&children, end);
            if (!next && strncmp(edge, text, length) == 0) {
                next = start + offset;
                text += length;
            }
        }
        if (!next) {
            return NULL;
        }
        bytes = next;
    }
    return NULL;
}

MacImage *cache_image_by_path(const char *path) {
    const uint8_t *bytes = find_in_trie(g_path_trie, g_path_trie + g_path_trie_size, path);
    if (bytes) {
        uint64_t index = read_unsigned_leb(&bytes, g_path_trie + g_path_trie_size);
        return cache_image_by_index((int)index);
    }
    for (int i = 0; i < g_image_count; i++) {
        if (!strcmp(g_image_paths[i], path)) {
            return cache_image_by_index(i);
        }
    }
    return NULL;
}

uint8_t *g_syscall_sites;
uint64_t *g_syscall_addresses;
size_t g_syscall_address_count;

static int cpu_has_rdpid(void) {
    static int value = -1;
    if (value < 0) {
        unsigned cpuid_a, cpuid_b, cpuid_c, cpuid_d;
        __asm__ volatile("cpuid" : "=a"(cpuid_a), "=b"(cpuid_b), "=c"(cpuid_c), "=d"(cpuid_d) : "a"(7), "c"(0));
        value = (cpuid_c >> 22) & 1;
        if (getenv("ROBLOX_NO_RDPID")) {
            value = 0;
        }
        LOG_INFO("processor: rdpid %s", value ? "available" : "not available, using the segment-limit method");
    }
    return value;
}

static int patch_cpu_number_stub(uint8_t *bytes, uint8_t *run) {
    int length = bytes[2] == 0x4C                       ? 10
                 : bytes[2] == 0x4D && bytes[4] == 0xB8 ? 12
                 : bytes[2] == 0x4D && bytes[4] == 0x48 ? 8
                                                        : 0,
        result = 0;
    if (!length || bytes[0] != 0x0F || bytes[1] != 0x01) {
        return 0;
    }
    if (length == 10) {
        result = ((bytes[7] >> 3) & 7) | (bytes[5] == 0x4C ? 8 : 0);
    }
    uint8_t *code = newthunk((uint64_t)run, 16), *cursor = newthunk((uint64_t)run, 16);
    if (!code || !cursor) {
        stop_with_error("no room for hook trampolines near %p", (void *)run);
    }
    int high_register = result >> 3, low_register = result & 7, k = 0;
    int32_t displacement;
    if (high_register) {
        code[k++] = 0x41;
    }
    code[k++] = (uint8_t)(0xB8 | low_register);
    code[k++] = 0x53;
    code[k] = code[k + 1] = code[k + 2] = 0;
    k += 3;
    if (high_register) {
        code[k++] = 0x45;
    }
    code[k++] = 0x0F;
    code[k++] = 0x03;
    code[k++] = (uint8_t)(0xC0 | low_register << 3 | low_register);
    code[k++] = 0xE9;
    displacement = (int32_t)(cursor - (code + k + 4));
    memcpy(code + k, &displacement, 4);
    k = 0;
    if (high_register) {
        cursor[k++] = 0x41;
    }
    cursor[k++] = 0xC1;
    cursor[k++] = (uint8_t)(0xE8 | low_register);
    cursor[k++] = 14;
    cursor[k++] = 0xE9;
    displacement = (int32_t)(run + length - (cursor + k + 4));
    memcpy(cursor + k, &displacement, 4);
    bytes[0] = 0xE9;
    displacement = (int32_t)(code - (run + 5));
    memcpy(bytes + 1, &displacement, 4);
    return 1;
}

static int patch_cpu_number(uint8_t *bytes, uint8_t *run) {
    if (!cpu_has_rdpid()) {
        return patch_cpu_number_stub(bytes, run);
    }
    static const uint8_t rdpid_rax[4] = {0xF3, 0x0F, 0xC7, 0xF8};
    if (bytes[0] != 0x0F || bytes[1] != 0x01) {
        return 0;
    }
    if (bytes[2] == 0x4C) {
        int result = (bytes[7] >> 3) & 7;
        uint8_t data_bytes[10], k = 0;
        data_bytes[k++] = 0xF3;
        if (bytes[5] == 0x4C) {
            data_bytes[k++] = 0x41;
        }
        data_bytes[k++] = 0x0F;
        data_bytes[k++] = 0xC7;
        data_bytes[k++] = (uint8_t)(0xF8 | result);
        while (k < 10) {
            data_bytes[k++] = 0x90;
        }
        memcpy(bytes, data_bytes, 10);
        return 1;
    }
    if (bytes[2] == 0x4D && bytes[4] == 0xB8) {
        static const uint8_t and_nop[8] = {0x25, 0xFF, 0x0F, 0, 0, 0x0F, 0x1F, 0x00};
        memcpy(bytes, rdpid_rax, 4);
        memcpy(bytes + 4, and_nop, 8);
        return 1;
    }
    if (bytes[2] == 0x4D && bytes[4] == 0x48) {
        static const uint8_t nop4[4] = {0x0F, 0x1F, 0x40, 0x00};
        memcpy(bytes, rdpid_rax, 4);
        memcpy(bytes + 4, nop4, 4);
        return 1;
    }
    return 0;
}

static patch *g_patches;
static size_t g_patch_count;

static int find_gap(uint64_t unslid) {
    int low = 0, high = g_gap_count;
    while (low < high) {
        int middle = (low + high) / 2;
        if (g_gaps[middle].address + g_gaps[middle].size <= unslid) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < g_gap_count && g_gaps[low].address <= unslid ? low : -1;
}

static uint64_t patchsize(const patch *record, const uint8_t *bytes) {
    if (record->kind != PATCHCPU) {
        return record->kind == PATCHGS ? 1 : 2;
    }
    return bytes[2] == 0x4C ? 10 : bytes[4] == 0xB8 ? 12 : 8;
}

static int intact(uint64_t unslid) {
    for (int i = 0; i < g_mapping_count; i++) {
        if (unslid >= g_mappings[i].address + 16 && unslid + 64 <= g_mappings[i].address + g_mappings[i].size) {
            return find_gap(unslid - 16) < 0 && find_gap(unslid + 63) < 0;
        }
    }
    return 0;
}

static void apply_patch(const patch *record, uint8_t *bytes, int direct, long *counts) {
    uint8_t *run = g_cache_base + (record->address - g_cache_original_base);
    int ok = 0;
    if (record->kind == PATCHGS) {
        if ((ok = *bytes == 0x65)) {
            if (direct && jumpgs(bytes, run, 15)) {
                counts[4]++;
            } else {
                *bytes = 0x64;
            }
        }
    } else if (record->kind == PATCHSYSCALL) {
        if ((ok = bytes[0] == 0x0F && bytes[1] == 0x05)) {
            if (direct && jumpsyscall(bytes, run)) {
                counts[5]++;
            } else {
                bytes[1] = 0x0B;
            }
        }
    } else if (record->kind == PATCHCPU) {
        ok = patch_cpu_number(bytes, run);
    }
    counts[ok ? record->kind : 0]++;
}

void cache_apply_patches(const char *patch_file) {
    size_t count = 0;
    patch *list = readpatches(patch_file, g_cache_uuid, &count);
    if (!list) {
        const char *source = fullcopy ? fullpath : g_cache_files[0].path;
        cache *opened = allocate(1, sizeof *opened);
        if (!opencache(opened, source)) {
            stop_with_error("cannot read the shared cache %s", source);
        }
        list = findpatches(opened, &count);
        if (!count) {
            stop_with_error("no kernel calls found in %s", source);
        }
        if ((!g_gap_count || fullcopy) && !writepatches(patch_file, opened->uuid, list, count)) {
            LOG_WARNING("cannot save %s (%lu)", patch_file, GetLastError());
        }
        closecache(opened);
        free(opened);
    }
    g_syscall_addresses = malloc(count * 8 + 8);
    g_patches = list;
    g_patch_count = count;
    long counts[6] = {0};
    for (size_t i = 0; i < count; i++) {
        uint64_t start = list[i].address;
        uint8_t *bytes = g_cache_base + (start - g_cache_original_base);
        if (list[i].kind == PATCHSYSCALL) {
            g_syscall_addresses[g_syscall_address_count++] = (uint64_t)bytes;
        }
        if (find_gap(start) >= 0) {
            continue;
        }
        uint64_t stop =
            start + (list[i].kind == PATCHCPU && find_gap(start + 4) >= 0 ? 12 : patchsize(&list[i], bytes));
        if (find_gap(stop - 1) < 0) {
            apply_patch(&list[i], bytes, intact(start), counts);
        } else if (fullcopy) {
            load_cache_piece((uint64_t)g_cache_base + (stop - 1 - g_cache_original_base));
        }
    }

    FlushInstructionCache(GetCurrentProcess(), 0, 0);
    LOG_INFO("kernel boundary patched: %ld gs (%ld direct), %ld syscalls (%ld direct), %ld cpu-number reads, "
             "%ld mismatched",
             counts[1], counts[4], counts[2], counts[5], counts[3], counts[0]);
}

int is_cache_syscall(uint64_t rip) {
    size_t low = 0, high = g_syscall_address_count;
    while (low < high) {
        size_t middle = (low + high) / 2;
        if (g_syscall_addresses[middle] < rip) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < g_syscall_address_count && g_syscall_addresses[low] == rip;
}

#include <psapi.h>
#define PIECE_SIZE 0x10000ull

static SRWLOCK g_gap_lock = SRWLOCK_INIT;
static volatile LONG g_gaps_filled;

static void load_gap_list(void) {
    char path[MAX_PATH + 16];
    snprintf(path, sizeof path, "%s", g_cache_files[0].path);
    for (char *text = path; *text; text++) {
        if (*text == '/') {
            *text = '\\';
        }
    }
    char *cursor = strrchr(path, '\\');
    if (!cursor) {
        return;
    }
    strcpy(cursor, "\\holes.bin");
    FILE *file = fopen(path, "rb");
    if (!file) {
        return;
    }
    fseek(file, 0, SEEK_END);
    long count = ftell(file) / 16;
    fseek(file, 0, SEEK_SET);
    g_gaps = malloc(count * 16 + 16);
    g_gap_count = (int)fread(g_gaps, 16, count, file);
    fclose(file);
    uint64_t total = 0;
    for (int i = 0; i < g_gap_count; i++) {
        uint64_t end = (g_gaps[i].address + g_gaps[i].size + 0xFFF) & ~0xFFFull;
        g_gaps[i].address &= ~0xFFFull;
        g_gaps[i].size = end - g_gaps[i].address;
        total += g_gaps[i].size;
    }
    int have = 0;
    *cursor = 0;
    char *position = strrchr(path, '\\');
    if (position) {
        for (int i = 0; i < g_file_count; i++) {
            const char *character = g_cache_files[i].path, *base_name = character;
            for (; *character; character++) {
                if (*character == '/' || *character == '\\') {
                    base_name = character + 1;
                }
            }
            char other_path[MAX_PATH * 2];
            snprintf(other_path, sizeof other_path, "%.*s\\dyld\\%s", (int)(position - path), path, base_name);
            g_full_cache_files[i] = CreateFileA(other_path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
            if (g_full_cache_files[i] == INVALID_HANDLE_VALUE) {
                continue;
            }
            uint8_t own[16], other[16];
            DWORD got = 0;
            OVERLAPPED overlapped = {.Offset = 0x58};
            read_cache_file(i, 0x58, own, 16);
            if (!ReadFile(g_full_cache_files[i], other, 16, &got, &overlapped) || got != 16 || memcmp(own, other, 16)) {
                LOG_WARNING("%s is from another macOS build, not used", other_path);
                CloseHandle(g_full_cache_files[i]);
                g_full_cache_files[i] = INVALID_HANDLE_VALUE;
                continue;
            }
            if (!i) {
                snprintf(fullpath, sizeof fullpath, "%s", other_path);
            }
            have++;
        }
    }
    fullcopy = have == g_file_count;
    LOG_INFO("trimmed cache: %d gaps, %llu MB left out, full copy %s", g_gap_count, (unsigned long long)(total >> 20),
             fullcopy ? "available" : "not present");
}

static const char *find_gap_owner(uint64_t unslid) {
    uint64_t best = 0;
    const char *text = "?";
    for (int i = 0; i < g_image_count; i++) {
        if (g_image_addresses[i] <= unslid && g_image_addresses[i] > best) {
            best = g_image_addresses[i];
            text = g_image_paths[i];
        }
    }
    const char *name = strrchr(text, '/');
    return name ? name + 1 : text;
}

static int fillgap(const CacheMapping *mapping, uint64_t low, uint64_t high) {
    HANDLE full = g_full_cache_files[mapping->file];
    uint64_t end = mapping->address + mapping->size, from = low > mapping->address + 16 ? low - 16 : mapping->address,
             to = high + 16 < end ? high + 16 : end;
    uint8_t *piece = calloc(1, to - from + 16);
    uint8_t *runtime = g_cache_base + (low - g_cache_original_base);
    DWORD got = 0;
    OVERLAPPED overlapped = {0};
    uint64_t offset = mapping->file_offset + (from - mapping->address);
    overlapped.Offset = (DWORD)offset;
    overlapped.OffsetHigh = (DWORD)(offset >> 32);
    int ok = full && full != INVALID_HANDLE_VALUE && ReadFile(full, piece, (DWORD)(to - from), &got, &overlapped) &&
             got == to - from;
    if (ok) {
        size_t first = 0, last = g_patch_count;
        while (first < last) {
            size_t middle = (first + last) / 2;
            if (g_patches[middle].address < from) {
                first = middle + 1;
            } else {
                last = middle;
            }
        }
        long counts[6] = {0};
        for (; first < g_patch_count && g_patches[first].address < high; first++) {
            uint64_t start = g_patches[first].address,
                     stop = start + patchsize(&g_patches[first], piece + (start - from));
            uint8_t *site = g_cache_base + (start - g_cache_original_base);
            MEMORY_BASIC_INFORMATION info;
            if (stop <= low || (start + 5 <= low && VirtualQuery(site, &info, sizeof info) &&
                                info.State == MEM_COMMIT && *site == 0xE9)) {
                continue;
            }
            apply_patch(&g_patches[first], piece + (start - from), 0, counts);
            for (uint64_t at = start; at < stop && at < to; at++) {
                uint8_t *outside = g_cache_base + (at - g_cache_original_base);
                if ((at < low || at >= high) && VirtualQuery(outside, &info, sizeof info) &&
                    (info.Protect & (PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
                    *outside = piece[at - from];
                }
            }
        }
        HANDLE section =
            CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, (DWORD)(high - low), NULL);
        uint8_t *staging = section ? MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0) : NULL;
        ok = staging != NULL;
        if (ok) {
            memcpy(staging, piece + (low - from), high - low);
            UnmapViewOfFile(staging);
            carve(runtime, high - low);
            ok = mapview3(section, GetCurrentProcess(), runtime, 0, high - low, MEM_REPLACE_PLACEHOLDER,
                          PAGE_EXECUTE_READWRITE, NULL, 0) == runtime;
        }
        if (section) {
            CloseHandle(section);
        }
    }
    if (ok) {
        FlushInstructionCache(GetCurrentProcess(), runtime, high - low);
    }
    free(piece);
    return ok;
}

int load_cache_piece(uint64_t addr) {
    if (!g_gap_count || addr < (uint64_t)g_cache_base || addr >= (uint64_t)g_cache_base + g_cache_size) {
        return 0;
    }
    uint64_t original_address = addr - (uint64_t)g_cache_base + g_cache_original_base,
             block = original_address & ~(PIECE_SIZE - 1);
    int hole = find_gap(original_address);
    if (hole < 0) {
        return 0;
    }
    const CacheMapping *mapping = NULL;
    for (int i = 0; i < g_mapping_count; i++) {
        if ((g_mappings[i].protection & 4) && original_address >= g_mappings[i].address &&
            original_address < g_mappings[i].address + g_mappings[i].size) {
            mapping = &g_mappings[i];
        }
    }
    if (!mapping) {
        return 0;
    }
    int ok = 1;
    LONG fresh = 0;
    AcquireSRWLockExclusive(&g_gap_lock);
    MEMORY_BASIC_INFORMATION info;
    VirtualQuery((void *)addr, &info, sizeof info);
    if (info.State == MEM_COMMIT) {
        ReleaseSRWLockExclusive(&g_gap_lock);
        return (info.Protect & (PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    }
    uint64_t low = block, high = block + PIECE_SIZE;
    low = low < g_gaps[hole].address ? g_gaps[hole].address : low;
    low = low < mapping->address ? mapping->address : low;
    high = high > g_gaps[hole].address + g_gaps[hole].size ? g_gaps[hole].address + g_gaps[hole].size : high;
    high = high > mapping->address + mapping->size ? mapping->address + mapping->size : high;
    ok = fillgap(mapping, low, high);
    if (ok) {
        fresh = InterlockedIncrement(&g_gaps_filled);
        char path[MAX_PATH];
        if (GetEnvironmentVariableA("ROBLOX_LIST_FETCHED_CODE", path, sizeof path)) {
            FILE *file = fopen(path, "a");
            if (file) {
                fprintf(file, "%#llx\n", (unsigned long long)block);
                fclose(file);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_gap_lock);
    if (fresh && fresh <= 400) {
        LOG_INFO("trimmed cache: fetched %#llx (%s)", (unsigned long long)block, find_gap_owner(original_address));
    }
    if (!ok) {
        stop_with_error(
            "A piece of the Mac files that was left out to save space is needed:\n%s, %#llx\n\nPut the full \"dyld\" "
            "folder back next to the small one.",
            find_gap_owner(original_address), (unsigned long long)original_address);
    }
    return 1;
}

static DWORD WINAPI used_pages_thread(LPVOID context) {
    K32EmptyWorkingSet(GetCurrentProcess());
    uint8_t *seen = calloc(g_cache_size / PIECE_SIZE + 1, 1);
    PSAPI_WORKING_SET_EX_INFORMATION *page_info = malloc(16384 * sizeof *page_info);
    int known = 0;
    for (;;) {
        Sleep(4000);
        int total = 0;
        for (int i = 0; i < g_mapping_count; i++) {
            if (g_mappings[i].protection & 4) {
                for (uint64_t object = 0; object < g_mappings[i].size;) {
                    int count = 0;
                    uint64_t start_offset = g_mappings[i].address - g_cache_original_base + object;
                    for (; count < 16384 && object < g_mappings[i].size; count++, object += 4096) {
                        page_info[count].VirtualAddress = g_cache_base + start_offset + count * 4096ull;
                    }
                    if (K32QueryWorkingSetEx(GetCurrentProcess(), page_info, count * sizeof *page_info)) {
                        for (int k = 0; k < count; k++) {
                            if (page_info[k].VirtualAttributes.Valid) {
                                seen[(start_offset + k * 4096ull) / PIECE_SIZE] = 1;
                            }
                        }
                    }
                }
            }
        }
        for (uint64_t i = 0; i < g_cache_size / PIECE_SIZE; i++) {
            total += seen[i];
        }
        if (total == known) {
            continue;
        }
        known = total;
        FILE *file = fopen((char *)context, "w");
        if (file) {
            for (uint64_t i = 0; i < g_cache_size / PIECE_SIZE; i++) {
                if (seen[i]) {
                    fprintf(file, "%#llx\n", (unsigned long long)(g_cache_original_base + i * PIECE_SIZE));
                }
            }
            fclose(file);
        }
        LOG_INFO("pages: %d pieces of code used (%d MB)", total, total / 16);
    }
    return 0;
}

void record_used_cache_pages(void) {
    static char path[MAX_PATH];
    if (GetEnvironmentVariableA("ROBLOX_LIST_USED_CODE", path, sizeof path)) {
        CloseHandle(CreateThread(0, 0, used_pages_thread, path, 0, 0));
    }
}
