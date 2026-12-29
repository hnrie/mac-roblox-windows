#include "kernel.h"
#include "functions.h"

extern char g_mac_root[MAX_PATH];

static MacImage *g_app_images[64];
static int g_app_image_count;
MacImage *g_main_image;
static char g_app_folder[1024];

extern void missing_common(void);
static uint8_t *g_missing_stubs;
static int g_missing_stub_count;
const char *g_missing_names[8192];
const char *g_missing_from[8192];

static uint64_t make_missing_import_stub(const char *name, MacImage *from) {
    for (int i = 0; i < g_missing_stub_count; i++) {
        if (!strcmp(g_missing_names[i], name)) {
            return (uint64_t)(g_missing_stubs + i * 32);
        }
    }
    if (!g_missing_stubs) {
        g_missing_stubs = VirtualAlloc(0, 8192 * 32, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    }
    if (g_missing_stub_count >= 8192) {
        stop_with_error("too many unresolved imports");
    }
    int i = g_missing_stub_count++;
    g_missing_names[i] = name;
    g_missing_from[i] = from->path;
    uint8_t *bytes = g_missing_stubs + i * 32;
    bytes[0] = 0x41;
    bytes[1] = 0xBB;
    memcpy(bytes + 2, &i, 4);
    bytes[6] = 0xFF;
    bytes[7] = 0x25;
    memset(bytes + 8, 0, 4);
    uint64_t stub_address = (uint64_t)missing_common;
    memcpy(bytes + 12, &stub_address, 8);
    return (uint64_t)bytes;
}

MAC uint64_t report_missing_import(uint64_t index, uint64_t *regs) {
    uint64_t result = regs[6];
    char text[512];
    LOG_ERROR("UNIMPLEMENTED import called: %s (bound in %s) args=%#llx,%#llx,%#llx from %s", g_missing_names[index],
              g_missing_from[index], (unsigned long long)regs[5], (unsigned long long)regs[4],
              (unsigned long long)regs[3], describe_address(result, text, sizeof text));
    return 0;
}

int g_unresolved_count;

typedef struct {
    uint8_t *address[32];
    uint64_t size[32];
    int count;
} SegmentTable;

static void build_segment_table(MacImage *image, SegmentTable *segment_table) {
    mach_header_64 *mach_header = (mach_header_64 *)image->header;
    uint8_t *bytes = image->header + sizeof *mach_header;
    segment_table->count = 0;
    for (uint32_t i = 0; i < mach_header->ncmds; i++) {
        load_command *command = (load_command *)bytes;
        if (command->cmd == LC_SEGMENT_64 && segment_table->count < 32) {
            segment_command_64 *segment = (void *)command;
            segment_table->address[segment_table->count] = (uint8_t *)(segment->vmaddr + image->offset);
            segment_table->size[segment_table->count] = segment->vmsize;
            segment_table->count++;
        }
        bytes += command->cmdsize;
    }
}

static uint64_t find_import(MacImage *image, int64_t ordinal, const char *name, int flags) {
    uint64_t value = 0;
    MacImage *where = NULL;
    if (ordinal > 0) {
        value = find_symbol(get_image_dependency(image, (int)ordinal), name, 0, &where);
    } else if (ordinal == 0) {
        value = find_symbol(image, name, 0, &where);
    } else if (ordinal == -1) {
        value = find_symbol(g_main_image, name, 0, &where);
    } else {
        for (MacImage *other_image = g_loaded_head; other_image && !value; other_image = other_image->next_loaded) {
            value = find_symbol(other_image, name, 0, &where);
        }
        if (!value) {
            for (int i = 0; i < image->dependency_count && !value; i++) {
                value = find_symbol(get_image_dependency(image, i + 1), name, 0, &where);
            }
        }
    }
    if (!value && !(flags & 1)) {
        g_unresolved_count++;
        const char *library =
            ordinal > 0 && ordinal <= image->dependency_count ? image->dependency_paths[ordinal - 1] : "(special)";
        LOG_WARNING("unresolved %s (from %s, lib %s)", name, image->path, library);
        value = make_missing_import_stub(name, image);
    }
    return value;
}

static void run_bind_opcodes(MacImage *image, const uint8_t *bytes, const uint8_t *end, int lazy,
                             SegmentTable *segments, int *count) {
    int64_t ordinal = 0;
    const char *name = "";
    int flags = 0;
    int type = 1;
    int64_t addend = 0;
    int segment_index = 0;
    uint64_t offset = 0;
    uint64_t cached_v = 0;
    const char *cached_name = NULL;
    int64_t cached_ord = 99999;
#define BIND_POINTER()                                                                     \
    do {                                                                                   \
        if (segment_index >= segments->count || offset >= segments->size[segment_index])   \
            stop_with_error("bind out of range in %s", image->path);                       \
        uint64_t v;                                                                        \
        if (cached_name == name && cached_ord == ordinal)                                  \
            v = cached_v;                                                                  \
        else {                                                                             \
            v = find_import(image, ordinal, name, flags);                                  \
            cached_v = v;                                                                  \
            cached_name = name;                                                            \
            cached_ord = ordinal;                                                          \
        }                                                                                  \
        if (type == 1)                                                                     \
            *(uint64_t *)(segments->address[segment_index] + offset) = v ? v + addend : 0; \
        else                                                                               \
            stop_with_error("bind type %d unsupported", type);                             \
        (*count)++;                                                                        \
    } while (0)
    while (bytes < end) {
        uint8_t opcode_byte = *bytes++, opcode = opcode_byte & 0xF0, immediate = opcode_byte & 0x0F;
        switch (opcode) {
            case 0x00:
                if (!lazy) {
                    return;
                }
                break;
            case 0x10:
                ordinal = immediate;
                break;
            case 0x20:
                ordinal = (int64_t)read_unsigned_leb(&bytes, end);
                break;
            case 0x30:
                ordinal = immediate ? (int8_t)(0xF0 | immediate) : 0;
                break;
            case 0x40:
                name = (const char *)bytes;
                flags = immediate;
                bytes += strlen(name) + 1;
                break;
            case 0x50:
                type = immediate;
                break;
            case 0x60:
                addend = read_signed_leb(&bytes, end);
                break;
            case 0x70:
                segment_index = immediate;
                offset = read_unsigned_leb(&bytes, end);
                break;
            case 0x80:
                offset += read_unsigned_leb(&bytes, end);
                break;
            case 0x90:
                BIND_POINTER();
                offset += 8;
                break;
            case 0xA0:
                BIND_POINTER();
                offset += read_unsigned_leb(&bytes, end) + 8;
                break;
            case 0xB0:
                BIND_POINTER();
                offset += (uint64_t)immediate * 8 + 8;
                break;
            case 0xC0: {
                uint64_t counts = read_unsigned_leb(&bytes, end), skip = read_unsigned_leb(&bytes, end);
                for (uint64_t i = 0; i < counts; i++) {
                    BIND_POINTER();
                    offset += skip + 8;
                }
                break;
            }
            default:
                stop_with_error("bad bind opcode %#x in %s", opcode_byte, image->path);
        }
    }
#undef BIND_POINTER
}

static void run_rebase_opcodes(MacImage *image, const uint8_t *bytes, const uint8_t *end, SegmentTable *segments) {
    int segment_index = 0;
    uint64_t offset = 0;
    int64_t slide = image->offset;
#define REBASE_POINTER()                                                   \
    do {                                                                   \
        *(uint64_t *)(segments->address[segment_index] + offset) += slide; \
        offset += 8;                                                       \
    } while (0)
    while (bytes < end) {
        uint8_t opcode_byte = *bytes++, opcode = opcode_byte & 0xF0, immediate = opcode_byte & 0x0F;
        switch (opcode) {
            case 0x00:
                return;
            case 0x10:
                break;
            case 0x20:
                segment_index = immediate;
                offset = read_unsigned_leb(&bytes, end);
                break;
            case 0x30:
                offset += read_unsigned_leb(&bytes, end);
                break;
            case 0x40:
                offset += (uint64_t)immediate * 8;
                break;
            case 0x50:
                for (int i = 0; i < immediate; i++) {
                    REBASE_POINTER();
                }
                break;
            case 0x60: {
                uint64_t size = read_unsigned_leb(&bytes, end);
                for (uint64_t i = 0; i < size; i++) {
                    REBASE_POINTER();
                }
                break;
            }
            case 0x70:
                REBASE_POINTER();
                offset += read_unsigned_leb(&bytes, end);
                break;
            case 0x80: {
                uint64_t size = read_unsigned_leb(&bytes, end), skip = read_unsigned_leb(&bytes, end);
                for (uint64_t i = 0; i < size; i++) {
                    REBASE_POINTER();
                    offset += skip;
                }
                break;
            }
            default:
                stop_with_error("bad rebase opcode %#x in %s", opcode_byte, image->path);
        }
    }
#undef REBASE_POINTER
}

const mach_header_64 *x86_macho(const uint8_t *data, uint64_t *size) {
    if (*size < sizeof(mach_header_64)) {
        return NULL;
    }
    const uint32_t *words = (const uint32_t *)data;
    if (words[0] == FAT_CIGAM) {
        uint32_t count = __builtin_bswap32(words[1]);
        if (count > (*size - 8) / 20) {
            return NULL;
        }
        uint64_t start = 0, length = 0;
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t *entry = words + 2 + (uint64_t)i * 5;
            if (__builtin_bswap32(entry[0]) == GUEST_CPU) {
                start = __builtin_bswap32(entry[2]);
                length = __builtin_bswap32(entry[3]);
                break;
            }
        }
        if (start > *size || length < sizeof(mach_header_64) || length > *size - start) {
            return NULL;
        }
        data += start;
        *size = length;
    }
    const mach_header_64 *header = (const void *)data;
    if (header->magic != MH_MAGIC_64 || header->cputype != GUEST_CPU || header->sizeofcmds > *size - sizeof *header ||
        !header->ncmds || header->ncmds > header->sizeofcmds / sizeof(load_command)) {
        return NULL;
    }
    return header;
}

uint32_t macho_file_type(const wchar_t *path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return 0;
    }
    uint32_t magic, type = 0;
    DWORD read;
    LARGE_INTEGER length;
    if (ReadFile(file, &magic, sizeof magic, &read, NULL) && read == sizeof magic &&
        (magic == MH_MAGIC_64 || magic == FAT_CIGAM) && GetFileSizeEx(file, &length)) {
        HANDLE section = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
        const uint8_t *data = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : NULL;
        if (data) {
            uint64_t size = length.QuadPart;
            const mach_header_64 *header = x86_macho(data, &size);
            type = header ? header->filetype : 0;
            UnmapViewOfFile(data);
        }
        if (section) {
            CloseHandle(section);
        }
    }
    CloseHandle(file);
    return type;
}

static uint8_t *read_whole_file(const char *host, size_t *length) {
    HANDLE handle = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    if (handle == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    LARGE_INTEGER file_size;
    GetFileSizeEx(handle, &file_size);
    uint8_t *buffer = malloc(file_size.QuadPart);
    DWORD bytes_read;
    uint64_t done = 0;
    while (done < (uint64_t)file_size.QuadPart) {
        DWORD want = (DWORD)((file_size.QuadPart - done) > (64 << 20) ? (64 << 20) : (file_size.QuadPart - done));
        if (!ReadFile(handle, buffer + done, want, &bytes_read, 0) || !bytes_read) {
            break;
        }
        done += bytes_read;
    }
    CloseHandle(handle);
    *length = done;
    return buffer;
}

MacImage *load_macho(const char *mac_path, const char *host, int is_main) {
    for (int i = 0; i < g_app_image_count; i++) {
        if (!strcmp(g_app_images[i]->path, mac_path)) {
            return g_app_images[i];
        }
    }
    size_t length;
    uint8_t *file = read_whole_file(host, &length);
    if (!file) {
        return NULL;
    }
    uint64_t molen = length;
    const mach_header_64 *mach_header = x86_macho(file, &molen);
    if (!mach_header) {
        stop_with_error("%s is not an x86_64 Mach-O", mac_path);
    }
    const uint8_t *file_data = (const uint8_t *)mach_header;
    uint64_t low = ~0ull, high = 0;
    const uint8_t *bytes = file_data + sizeof *mach_header;
    for (uint32_t i = 0; i < mach_header->ncmds; i++) {
        const load_command *command = (const void *)bytes;
        if (command->cmd == LC_SEGMENT_64) {
            const segment_command_64 *segment = (const void *)command;
            if (strncmp(segment->segname, "__PAGEZERO", 16)) {
                if (segment->vmaddr < low) {
                    low = segment->vmaddr;
                }
                if (segment->vmaddr + segment->vmsize > high) {
                    high = segment->vmaddr + segment->vmsize;
                }
            }
        }
        bytes += command->cmdsize;
    }
    uint8_t *base = NULL;
    if (low >= 0x10000) {
        base = VirtualAlloc((void *)low, high - low, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (!base) {
        base = VirtualAlloc(0, high - low, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if (!base) {
        stop_with_error("cannot allocate %#llx bytes for %s", (unsigned long long)(high - low), mac_path);
    }
    MacImage *image = allocate(1, sizeof *image);
    image->path = copy_string(mac_path);
    image->offset = (int64_t)((uint64_t)base - low);
    bytes = file_data + sizeof *mach_header;
    for (uint32_t i = 0; i < mach_header->ncmds; i++) {
        const load_command *command = (const void *)bytes;
        if (command->cmd == LC_SEGMENT_64) {
            const segment_command_64 *segment = (const void *)command;
            if (segment->filesize) {
                if (segment->fileoff + segment->filesize > molen) {
                    stop_with_error("%s segment past end of file", mac_path);
                }
                memcpy((uint8_t *)(segment->vmaddr + image->offset), file_data + segment->fileoff, segment->filesize);
                if (segment->fileoff == 0) {
                    image->header = (uint8_t *)(segment->vmaddr + image->offset);
                }
            }
        }
        bytes += command->cmdsize;
    }
    free(file);
    if (!image->header) {
        stop_with_error("%s: no segment maps the header", mac_path);
    }
    parse_image(image);
    g_app_images[g_app_image_count++] = image;
    if (is_main) {
        g_main_image = image;
        snprintf(g_app_folder, sizeof g_app_folder, "%s", mac_path);
        char *slash = strrchr(g_app_folder, '/');
        if (slash) {
            *slash = 0;
        }
        mark_image_loaded(image);
    }
    LOG_INFO("loaded %s at %p (slide %+lld, %llu MB)", mac_path, image->header, (long long)image->offset,
             (unsigned long long)((high - low) >> 20));
    return image;
}

void fix_up_macho(MacImage *image) {
    SegmentTable segment_table;
    build_segment_table(image, &segment_table);
    mach_header_64 *mach_header = (mach_header_64 *)image->header;
    uint8_t *bytes = image->header + sizeof *mach_header;
    dyld_info_command *dyld_info = NULL;
    for (uint32_t i = 0; i < mach_header->ncmds; i++) {
        load_command *command = (load_command *)bytes;
        if (command->cmd == LC_DYLD_INFO || command->cmd == LC_DYLD_INFO_ONLY) {
            dyld_info = (void *)command;
        }
        if (command->cmd == LC_DYLD_CHAINED_FIXUPS) {
            stop_with_error("%s uses chained fixups (not implemented yet)", image->path);
        }
        bytes += command->cmdsize;
    }
    if (!dyld_info) {
        stop_with_error("%s has no dyld info", image->path);
    }
    uint8_t *linkedit = image->linkedit_base;
    if (image->offset && dyld_info->rebase_size) {
        run_rebase_opcodes(image, linkedit + dyld_info->rebase_off,
                           linkedit + dyld_info->rebase_off + dyld_info->rebase_size, &segment_table);
    }
    int bind_count = 0, count = 0;
    if (dyld_info->bind_size) {
        run_bind_opcodes(image, linkedit + dyld_info->bind_off, linkedit + dyld_info->bind_off + dyld_info->bind_size,
                         0, &segment_table, &bind_count);
    }
    if (dyld_info->lazy_bind_size) {
        run_bind_opcodes(image, linkedit + dyld_info->lazy_bind_off,
                         linkedit + dyld_info->lazy_bind_off + dyld_info->lazy_bind_size, 1, &segment_table, &count);
    }
    LOG_INFO("%s: %d binds, %d lazy binds, weak-bind info %u bytes (coalescing not needed: no overrides)", image->path,
             bind_count, count, dyld_info->weak_bind_size);

    bytes = image->header + sizeof *mach_header;
    for (uint32_t i = 0; i < mach_header->ncmds; i++) {
        load_command *command = (load_command *)bytes;
        if (command->cmd == LC_SEGMENT_64) {
            segment_command_64 *segment = (void *)command;
            if (segment->initprot & 4) {
                DWORD old_protection;
                VirtualProtect((void *)(segment->vmaddr + image->offset), segment->vmsize, PAGE_EXECUTE_READ,
                               &old_protection);
            }
        }
        bytes += command->cmdsize;
    }
}

uint64_t find_macho_entry(MacImage *image) {
    mach_header_64 *mach_header = (mach_header_64 *)image->header;
    uint8_t *bytes = image->header + sizeof *mach_header;
    for (uint32_t i = 0; i < mach_header->ncmds; i++) {
        load_command *command = (load_command *)bytes;
        if (command->cmd == LC_MAIN) {
            return (uint64_t)image->header + ((entry_point_command *)command)->entryoff;
        }
        bytes += command->cmdsize;
    }
    return 0;
}

static void expand_library_path(char *out, size_t size, const char *path, MacImage *from) {
    char loader_dir[1024];
    snprintf(loader_dir, sizeof loader_dir, "%s", from->path);
    char *slash = strrchr(loader_dir, '/');
    if (slash) {
        *slash = 0;
    }
    if (!strncmp(path, "@executable_path", 16)) {
        snprintf(out, size, "%s%s", g_app_folder, path + 16);
    } else if (!strncmp(path, "@loader_path", 12)) {
        snprintf(out, size, "%s%s", loader_dir, path + 12);
    } else {
        snprintf(out, size, "%s", path);
    }
}

static MacImage *load_disk_library(char *path) {
    char host[2048];
    resolve_links(path, 1024, 0);
    mac_path_to_host(path, host, sizeof host);
    MacImage *image = load_macho(path, host, 0);
    if (image && !image->loaded) {
        mark_image_loaded(image);
        fix_up_macho(image);
    }
    return image;
}

static MacImage *search_rpaths(MacImage *from, const char *suffix) {
    const mach_header_64 *header = (const void *)from->header;
    const uint8_t *bytes = from->header + sizeof *header;
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const load_command *command = (const void *)bytes;
        if (command->cmd == LC_RPATH) {
            char folder[1024], path[1024];
            expand_library_path(folder, sizeof folder, (const char *)bytes + ((const uint32_t *)bytes)[2], from);
            if (snprintf(path, sizeof path, "%s/%s", folder, suffix) < (int)sizeof path) {
                MacImage *image = load_disk_library(path);
                if (image) {
                    return image;
                }
            }
        }
        bytes += command->cmdsize;
    }
    return NULL;
}

MacImage *find_disk_library(MacImage *from, const char *path) {
    if (!strncmp(path, "@rpath/", 7)) {
        MacImage *image = search_rpaths(from, path + 7);
        if (!image && from != g_main_image && g_main_image) {
            image = search_rpaths(g_main_image, path + 7);
        }
        return image;
    }
    char candidate[1024];
    expand_library_path(candidate, sizeof candidate, path, from);
    return load_disk_library(candidate);
}
