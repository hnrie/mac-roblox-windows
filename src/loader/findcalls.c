#include "findcalls.h"

typedef struct {
    patch *list;
    size_t count, capacity;
} finds;

typedef struct {
    uint64_t start, end;
} span;

typedef struct {
    const cachemap *map;
    uint64_t from;
    int image;
} job;

typedef struct {
    const cache *c;
    job *jobs;
    finds out[64];
    LONG total, next, workers, broken;
} scan;

static void addfind(finds *f, uint64_t address, int kind) {
    if (f->count == f->capacity) {
        f->capacity = f->capacity * 2 + 64;
        f->list = realloc(f->list, f->capacity * sizeof *f->list);
        if (!f->list) {
            stop_with_error("out of memory");
        }
    }
    f->list[f->count++] = (patch){address, (uint8_t)kind, {0}};
}

static int decode(const uint8_t *code, size_t size, int *gs, int *flags) {
    static const char first[] = "mmmmbzxxmmmmbzxx"
                                "mmmmbzxxmmmmbzxx"
                                "mmmmbzxxmmmmbzxx"
                                "mmmmbzxxmmmmbzxx"
                                "xxxxxxxxxxxxxxxx"
                                "................"
                                "xxxmxxxxzZbB...."
                                "bbbbbbbbbbbbbbbb"
                                "BZxBmmmmmmmmmmmm"
                                "..........x....."
                                "oooo....bz......"
                                "bbbbbbbbvvvvvvvv"
                                "BBw.xxBZe.w..bx."
                                "mmmmxxx.mmmmmmmm"
                                "bbbbbbbbrrxb...."
                                "x.xx..GH......mm";
    static const char second[] = "mmmmx.....x.xm.B"
                                 "mmmmmmmmmmmmmmmm"
                                 "ccccxxxxmmmmmmmm"
                                 "......x.xxxxxxxx"
                                 "mmmmmmmmmmmmmmmm"
                                 "mmmmmmmmmmmmmmmm"
                                 "mmmmmmmmmmmmmmmm"
                                 "BBBBmmm.mmxxmmmm"
                                 "rrrrrrrrrrrrrrrr"
                                 "mmmmmmmmmmmmmmmm"
                                 "...mBmxx...mBmmm"
                                 "mmmmmmmmmmBmmmmm"
                                 "mmBmBBBm........"
                                 "mmmmmmmmmmmmmmmm"
                                 "mmmmmmmmmmmmmmmm"
                                 "mmmmmmmmmmmmmmmm";
    size_t limit = size < 15 ? size : 15, at = 0;
    int seg = -1, opsize = 0, addrsize = 0, repeat = 0, lock = 0, rex = 0, vex = 0, map = 0;
    uint8_t op;
    char form;
    for (;;) {
        if (at >= limit) {
            return 0;
        }
        op = code[at++];
        if (op >= 0x40 && op <= 0x4F) {
            rex = op;
            continue;
        }
        if (op == 0x65) {
            seg = (int)at - 1;
        } else if (op == 0x64) {
            seg = -1;
        } else if (op == 0x66) {
            opsize = 1;
        } else if (op == 0x67) {
            addrsize = 1;
        } else if (op == 0xF0) {
            lock = 1;
        } else if (op == 0xF2 || op == 0xF3) {
            repeat = op;
        } else if (op != 0x26 && op != 0x2E && op != 0x36 && op != 0x3E) {
            break;
        }
        rex = 0;
    }
    if (op == 0xC4 || op == 0xC5 || op == 0x62) {
        size_t payload = op == 0xC5 ? 1 : op == 0xC4 ? 2 : 3;
        if (rex || opsize || repeat || lock || at + payload >= limit) {
            return 0;
        }
        vex = op;
        map = op == 0xC5 ? 1 : op == 0xC4 ? code[at] & 0x1F : code[at] & 7;
        if (op == 0xC4 && (map < 1 || map > 3)) {
            return 0;
        }
        if (op == 0x62 && ((code[at] & 8) || !(code[at + 1] & 4) || map == 0 || map == 4 || map == 7)) {
            return 0;
        }
        at += payload;
        op = code[at++];
        if (map == 3 || (map == 1 && ((op >= 0x70 && op <= 0x73) || op == 0xC2 || (op >= 0xC4 && op <= 0xC6)))) {
            form = 'B';
        } else {
            form = map == 1 && op == 0x77 && vex != 0x62 ? '.' : 'm';
        }
    } else if (op == 0x0F) {
        if (at >= limit) {
            return 0;
        }
        op = code[at++];
        map = 1;
        if (op == 0x38 || op == 0x3A) {
            map = op == 0x38 ? 2 : 3;
            if (at >= limit) {
                return 0;
            }
            op = code[at++];
        }
        form = map == 1 ? second[op] : map == 2 ? 'm' : 'B';
    } else {
        form = first[op];
    }
    if (form == 'x') {
        return 0;
    }
    int modrm = 0, mod = 3, reg = 0;
    if (form == 'm' || form == 'B' || form == 'Z' || form == 'c' || form == 'G' || form == 'H') {
        if (at >= limit) {
            return 0;
        }
        modrm = code[at++];
        mod = form == 'c' ? 3 : modrm >> 6;
        reg = (modrm >> 3) & 7;
        if (mod != 3) {
            if ((modrm & 7) == 4) {
                if (at >= limit) {
                    return 0;
                }
                if (mod == 0 && (code[at] & 7) == 5) {
                    at += 4;
                }
                at++;
            } else if (mod == 0 && (modrm & 7) == 5) {
                at += 4;
            }
            at += mod == 1 ? 1 : mod == 2 ? 4 : 0;
        }
    }
    if (!vex && map == 0 &&
        ((op == 0x8C && reg > 5) || (op == 0x8D && mod == 3) || (op == 0x8E && (reg == 1 || reg > 5)) ||
         (op == 0x8F && reg) || ((op == 0xC6 || op == 0xC7) && reg && modrm != 0xF8) || (op == 0xFE && reg > 1) ||
         (op == 0xFF && (reg == 7 || (mod == 3 && (reg == 3 || reg == 5)))))) {
        return 0;
    }
    if (!vex && map == 1 && ((op == 0x00 && reg > 5) || (op == 0xBA && reg < 4) || (op == 0xB8 && repeat != 0xF3))) {
        return 0;
    }
    int word = (rex & 8) || !opsize ? 4 : 2;
    switch (form) {
        case 'b':
        case 'B':
            at += 1;
            break;
        case 'z':
        case 'Z':
            at += word;
            break;
        case 'v':
            at += rex & 8 ? 8 : word;
            break;
        case 'w':
            at += 2;
            break;
        case 'e':
            at += 3;
            break;
        case 'r':
            at += 4;
            break;
        case 'o':
            at += addrsize ? 4 : 8;
            break;
        case 'G':
            at += reg < 2 ? 1 : 0;
            break;
        case 'H':
            at += reg < 2 ? word : 0;
            break;
    }
    if (!vex && map == 1 && op == 0x78 && mod == 3 && (opsize || repeat == 0xF2)) {
        at += 2;
    }
    if (at > limit) {
        return 0;
    }
    int memory = mod != 3;
    if (!vex && map == 0) {
        if (op == 0x8D) {
            memory = 0;
        }
        if ((op >= 0xA0 && op <= 0xA7) || op == 0xAC || op == 0xAD || op == 0x6E || op == 0x6F || op == 0xD7) {
            memory = 1;
        }
    }
    if (!vex && map == 1 && ((op >= 0x19 && op <= 0x1F) || (op == 0x18 && reg >= 4))) {
        memory = 0;
    }
    if (map == 1 && op == 0xF7 && mod == 3) {
        memory = 1;
    }
    *gs = memory ? seg : -1;
    *flags = !vex && map == 1 && op == 0x05 && at == 2;
    if (!vex && ((map == 0 && (op == 0xC2 || op == 0xC3 || op == 0xCA || op == 0xCB || op == 0xCC || op == 0xCF ||
                               op == 0xE9 || op == 0xEB || op == 0xF4 || (op == 0xFF && (reg == 4 || reg == 5)))) ||
                 (map == 1 && (op == 0x07 || op == 0x0B || op == 0xB9 || op == 0xFF)))) {
        *flags |= 2;
    }
    return (int)at;
}

static int sweep(const uint8_t *code, uint64_t address, uint64_t size, const span *data, size_t spans, finds *f) {
    int wanted = memchr(code, 0x65, size) != NULL;
    for (uint64_t i = 1; !wanted && i < size; i++) {
        wanted = code[i - 1] == 0x0F && code[i] == 0x05;
    }
    if (!wanted) {
        return 1;
    }
    size_t next = 0, high = spans, safe = f->count;
    while (next < high) {
        size_t middle = (next + high) / 2;
        if (data[middle].end <= address) {
            next = middle + 1;
        } else {
            high = middle;
        }
    }
    for (uint64_t at = 0; at < size;) {
        uint64_t here = address + at, end = size;
        while (next < spans && data[next].end <= here) {
            next++;
        }
        if (next < spans) {
            if (data[next].start <= here) {
                at = data[next].end - address;
                safe = f->count;
                continue;
            }
            if (data[next].start - address < size) {
                end = data[next].start - address;
            }
        }
        int gs, flags, length = decode(code + at, end - at, &gs, &flags);
        if (!length) {
            while (at < end && !code[at]) {
                at++;
            }
            if (at < end) {
                f->count = safe;
                return 0;
            }
            continue;
        }
        if (flags & 1) {
            addfind(f, here, PATCHSYSCALL);
        }
        if (gs >= 0) {
            addfind(f, here + gs, PATCHGS);
        }
        if (flags & 2) {
            safe = f->count;
        }
        at += length;
    }
    return 1;
}

static int comparespan(const void *a, const void *b) {
    const span *x = a, *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

static void scanimage(scan *s, int image, cachecommand *commands, finds *f) {
    const cache *c = s->c;
    int count = readcommands(c, image, commands, 4096);
    const mach_header_64 *header = (const void *)readcache(c, c->images[image], sizeof *header);
    uint64_t base = 0, link = 0, linkoffset = 0;
    linkedit_data_command starts = {0}, blocks = {0};
    for (int i = 0; i < count; i++) {
        if (commands[i].size > header->sizeofcmds) {
            count = i;
        } else if (commands[i].cmd == LC_SEGMENT_64 && commands[i].size >= sizeof(segment_command_64)) {
            const segment_command_64 *segment = (const void *)commands[i].data;
            if (!strncmp(segment->segname, "__TEXT", 16)) {
                base = segment->vmaddr;
            }
            if (!strncmp(segment->segname, "__LINKEDIT", 16)) {
                link = segment->vmaddr;
                linkoffset = segment->fileoff;
            }
        } else if (commands[i].cmd == LC_FUNCTION_STARTS && commands[i].size >= sizeof starts) {
            memcpy(&starts, commands[i].data, sizeof starts);
        } else if (commands[i].cmd == 0x29 && commands[i].size >= sizeof blocks) {
            memcpy(&blocks, commands[i].data, sizeof blocks);
        }
    }
    const uint8_t *list = link ? readcache(c, link + starts.dataoff - linkoffset, starts.datasize) : NULL;
    const uint8_t *marks = link ? readcache(c, link + blocks.dataoff - linkoffset, blocks.datasize) : NULL;
    size_t spans = marks ? blocks.datasize / 8 : 0;
    span *data = allocate(spans, sizeof *data);
    for (size_t i = 0; i < spans; i++) {
        uint32_t offset;
        uint16_t length;
        memcpy(&offset, marks + i * 8, 4);
        memcpy(&length, marks + i * 8 + 4, 2);
        data[i] = (span){base + offset, base + offset + length};
    }
    qsort(data, spans, sizeof *data, comparespan);
    for (int i = 0; i < count; i++) {
        const segment_command_64 *segment = (const void *)commands[i].data;
        if (commands[i].cmd != LC_SEGMENT_64 || commands[i].size < sizeof *segment ||
            strncmp(segment->segname, "__TEXT", 16)) {
            continue;
        }
        const section_64 *section = (const void *)(segment + 1);
        uint32_t sections = (commands[i].size - sizeof *segment) / sizeof *section;
        for (uint32_t j = 0; j < segment->nsects && j < sections; j++) {
            uint64_t start = section[j].addr, size = section[j].size;
            const cachemap *map = findmap(c, start);
            if (!(section[j].flags & 0x80000400) || !map) {
                continue;
            }
            if (size > map->address + map->size - start) {
                size = map->address + map->size - start;
            }
            uint64_t end = start + size;
            const uint8_t *code = readcache(c, start, size);
            uint64_t from = start, function = base;
            const uint8_t *cursor = list, *stop = list ? list + starts.datasize : NULL;
            while (cursor < stop && *cursor) {
                function += read_unsigned_leb(&cursor, stop);
                if (function >= end) {
                    break;
                }
                if (function > from) {
                    if (!sweep(code + (from - start), from, function - from, data, spans, f)) {
                        InterlockedIncrement(&s->broken);
                    }
                    from = function;
                }
            }
            if (!sweep(code + (from - start), from, end - from, data, spans, f)) {
                InterlockedIncrement(&s->broken);
            }
        }
    }
    free(data);
}

static void scancpu(const cache *c, const cachemap *map, uint64_t from, finds *f) {
    const uint8_t *code = c->files[map->file].data + map->offset;
    for (uint64_t i = from; i < from + 0x400000 && i + 10 <= map->size; i++) {
        const uint8_t *p = code + i;
        if (p[0] != 0x0F || p[1] != 0x01 || (p[2] != 0x4C && p[2] != 0x4D)) {
            continue;
        }
        uint64_t left = map->size - i;
        int match = p[2] == 0x4C && p[3] == 0x24 && p[4] == 0xF0 && (p[5] == 0x48 || p[5] == 0x4C) && p[6] == 0x8B &&
                    p[7] >= 0x04 && p[7] <= 0x7C && p[8] == 0x24 && p[9] == 0xF0;
        if (p[2] == 0x4D && left >= 12) {
            match = !memcmp(p + 4, "\xB8\xFF\x0F\0\0\x23\x45", 7) && p[11] == p[3];
        }
        if (p[2] == 0x4D && left >= 13 && !match) {
            match = !memcmp(p + 4, "\x48\x8B\x45", 3) && p[7] == p[3] && !memcmp(p + 8, "\x25\xFF\x0F\0\0", 5);
        }
        int mask = 0;
        for (uint64_t k = 0; match && k + 4 <= left && k + 4 <= 40; k++) {
            mask |= !memcmp(p + k, "\xFF\x0F\0\0", 4);
        }
        int chain = 0;
        for (uint64_t k = i; k >= 2 && code[k - 2] == 0x0F && code[k - 1] == 0x01 && code[k] == 0x0F; k -= 2) {
            chain++;
        }
        if (mask && !(chain & 1)) {
            addfind(f, map->address + i, PATCHCPU);
        }
    }
}

static DWORD WINAPI worker(LPVOID argument) {
    scan *s = argument;
    finds *f = &s->out[InterlockedIncrement(&s->workers) - 1];
    cachecommand *commands = allocate(4096, sizeof *commands);
    for (LONG i; (i = InterlockedIncrement(&s->next) - 1) < s->total;) {
        if (s->jobs[i].map) {
            scancpu(s->c, s->jobs[i].map, s->jobs[i].from, f);
        } else {
            scanimage(s, s->jobs[i].image, commands, f);
        }
    }
    free(commands);
    return 0;
}

static int comparepatch(const void *a, const void *b) {
    const patch *x = a, *y = b;
    if (x->address != y->address) {
        return x->address < y->address ? -1 : 1;
    }
    return x->kind - y->kind;
}

patch *findpatches(const cache *c, size_t *count) {
    scan *s = allocate(1, sizeof *s);
    s->c = c;
    size_t room = c->imagecount;
    for (int i = 0; i < c->mapcount; i++) {
        room += c->maps[i].initprot & 4 ? (c->maps[i].size >> 22) + 1 : 0;
    }
    s->jobs = allocate(room, sizeof *s->jobs);
    for (int i = 0; i < c->mapcount; i++) {
        for (uint64_t from = 0; (c->maps[i].initprot & 4) && from < c->maps[i].size; from += 0x400000) {
            s->jobs[s->total++] = (job){&c->maps[i], from, 0};
        }
    }
    for (int i = 0; i < c->imagecount; i++) {
        s->jobs[s->total++] = (job){NULL, 0, i};
    }
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    HANDLE threads[63];
    DWORD started = 0;
    while (started + 1 < info.dwNumberOfProcessors && started < 63) {
        threads[started] = CreateThread(NULL, 0, worker, s, 0, NULL);
        if (!threads[started]) {
            break;
        }
        started++;
    }
    worker(s);
    if (started) {
        WaitForMultipleObjects(started, threads, TRUE, INFINITE);
    }
    for (DWORD i = 0; i < started; i++) {
        CloseHandle(threads[i]);
    }
    size_t total = 0, filled = 0, kept = 0, kinds[4] = {0};
    for (int i = 0; i < 64; i++) {
        total += s->out[i].count;
    }
    patch *list = allocate(total, sizeof *list);
    for (int i = 0; i < 64; i++) {
        if (s->out[i].count) {
            memcpy(list + filled, s->out[i].list, s->out[i].count * sizeof *list);
        }
        filled += s->out[i].count;
        free(s->out[i].list);
    }
    qsort(list, total, sizeof *list, comparepatch);
    for (size_t i = 0; i < total; i++) {
        if (!kept || comparepatch(&list[kept - 1], &list[i])) {
            list[kept++] = list[i];
            kinds[list[i].kind]++;
        }
    }
    LOG_INFO("kernel calls found: %llu gs, %llu syscall, %llu cpu number, %ld functions not fully decoded",
             (unsigned long long)kinds[PATCHGS], (unsigned long long)kinds[PATCHSYSCALL],
             (unsigned long long)kinds[PATCHCPU], s->broken);
    free(s->jobs);
    free(s);
    *count = kept;
    return list;
}

static wchar_t *widepath(const char *path) {
    int length = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *name = allocate(length + 1, sizeof *name);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, name, length);
    DWORD size = GetFullPathNameW(name, 0, NULL, NULL);
    wchar_t *plain = allocate(size + 1, sizeof *plain), *full = allocate(size + 8, sizeof *full);
    GetFullPathNameW(name, size + 1, plain, NULL);
    if (!wcsncmp(plain, L"\\\\?\\", 4) || !wcsncmp(plain, L"\\\\.\\", 4)) {
        wcscpy(full, plain);
    } else if (!wcsncmp(plain, L"\\\\", 2)) {
        wcscat(wcscpy(full, L"\\\\?\\UNC"), plain + 1);
    } else {
        wcscat(wcscpy(full, L"\\\\?\\"), plain);
    }
    free(plain);
    free(name);
    return full;
}

int writepatches(const char *path, const uint8_t uuid[16], const patch *list, size_t count) {
    wchar_t *name = widepath(path);
    size_t length = wcslen(name) + 32;
    wchar_t *part = allocate(length, sizeof *part);
    _snwprintf(part, length - 1, L"%ls.%lu.part", name, GetCurrentProcessId());
    HANDLE file = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    int ok = 0;
    if (file != INVALID_HANDLE_VALUE) {
        uint8_t header[32] = "MACPATCH";
        uint64_t total = count;
        DWORD first = 0, second = 0, bytes = (DWORD)(count * sizeof *list);
        memcpy(header + 8, uuid, 16);
        memcpy(header + 24, &total, 8);
        ok = WriteFile(file, header, 32, &first, NULL) && first == 32 && WriteFile(file, list, bytes, &second, NULL) &&
             second == bytes && FlushFileBuffers(file);
        CloseHandle(file);
        ok = ok && MoveFileExW(part, name, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!ok) {
            DeleteFileW(part);
        }
    }
    free(part);
    free(name);
    return ok;
}

patch *readpatches(const char *path, const uint8_t uuid[16], size_t *count) {
    wchar_t *name = widepath(path);
    HANDLE file = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    free(name);
    *count = 0;
    if (file == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    uint8_t header[32];
    uint64_t total = 0;
    LARGE_INTEGER size;
    DWORD got = 0;
    patch *list = NULL;
    if (GetFileSizeEx(file, &size) && ReadFile(file, header, 32, &got, NULL) && got == 32 &&
        !memcmp(header, "MACPATCH", 8) && !memcmp(header + 8, uuid, 16)) {
        memcpy(&total, header + 24, 8);
        if (total < 0x10000000 && (uint64_t)size.QuadPart == 32 + total * sizeof *list) {
            list = allocate(total, sizeof *list);
            DWORD bytes = (DWORD)(total * sizeof *list);
            if (!ReadFile(file, list, bytes, &got, NULL) || got != bytes) {
                free(list);
                list = NULL;
            } else {
                *count = total;
            }
        }
    }
    CloseHandle(file);
    return list;
}
