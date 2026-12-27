#include "cachefile.h"

static int openpart(cache *c, const char *path) {
    if (c->filecount >= CACHEFILES) {
        return -1;
    }
    cachepart *part = &c->files[c->filecount];
    if ((size_t)snprintf(part->path, sizeof part->path, "%s", path) >= sizeof part->path) {
        return -1;
    }
    part->handle = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, 0);
    if (part->handle == INVALID_HANDLE_VALUE) {
        return -1;
    }
    LARGE_INTEGER size;
    part->section = GetFileSizeEx(part->handle, &size) ? CreateFileMappingA(part->handle, 0, PAGE_READONLY, 0, 0, 0) : NULL;
    part->data = part->section ? MapViewOfFile(part->section, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!part->data || size.QuadPart < 0x200) {
        if (part->data) {
            UnmapViewOfFile(part->data);
        }
        if (part->section) {
            CloseHandle(part->section);
        }
        CloseHandle(part->handle);
        return -1;
    }
    part->size = (uint64_t)size.QuadPart;
    return c->filecount++;
}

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

static int addmaps(cache *c, int file) {
    const cachepart *part = &c->files[file];
    const uint8_t *header = part->data;
    uint32_t offset = read32(header + 0x10), count = read32(header + 0x14);
    uint32_t slidoffset = read32(header + 0x138), slidcount = read32(header + 0x13C);
    int width = slidcount ? 56 : 32;
    if (slidcount) {
        offset = slidoffset;
        count = slidcount;
    }
    if (offset > part->size || (uint64_t)count * width > part->size - offset) {
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *entry = header + offset + (uint64_t)i * width;
        if (c->mapcount >= CACHEMAPS) {
            return 0;
        }
        cachemap *map = &c->maps[c->mapcount++];
        map->address = read64(entry);
        map->size = read64(entry + 8);
        map->offset = read64(entry + 16);
        map->slideoffset = slidcount ? read64(entry + 24) : 0;
        map->slidesize = slidcount ? read64(entry + 32) : 0;
        map->maxprot = read32(entry + (slidcount ? 48 : 24));
        map->initprot = read32(entry + (slidcount ? 52 : 28));
        map->file = file;
        if (map->offset > part->size || map->size > part->size - map->offset) {
            return 0;
        }
    }
    return 1;
}

static int comparemaps(const void *a, const void *b) {
    uint64_t x = ((const cachemap *)a)->address, y = ((const cachemap *)b)->address;
    return x < y ? -1 : x > y;
}

int opencache(cache *c, const char *path) {
    memset(c, 0, sizeof *c);
    if (openpart(c, path) < 0) {
        return 0;
    }
    const uint8_t *header = c->files[0].data;
    uint64_t size = c->files[0].size;
    if (memcmp(header, "dyld_v1", 7) || !addmaps(c, 0)) {
        closecache(c);
        return 0;
    }
    memcpy(c->uuid, header + 0x58, 16);
    uint32_t suboffset = read32(header + 0x188), subcount = read32(header + 0x18C);
    size_t room = strlen(path) + 40;
    char *other = allocate(room, 1);
    for (uint32_t i = 0; i < subcount; i++) {
        uint64_t entry = suboffset + (uint64_t)i * 56;
        int file = -1;
        if (entry + 56 <= size) {
            snprintf(other, room, "%s%.32s", path, (const char *)header + entry + 24);
            file = openpart(c, other);
        }
        if (file < 0 || !addmaps(c, file)) {
            free(other);
            closecache(c);
            return 0;
        }
    }
    free(other);
    qsort(c->maps, c->mapcount, sizeof *c->maps, comparemaps);
    uint32_t imageoffset = read32(header + 0x1C0), imagecount = read32(header + 0x1C4);
    if (imageoffset + (uint64_t)imagecount * 32 > size) {
        closecache(c);
        return 0;
    }
    c->images = allocate(imagecount, sizeof *c->images);
    c->paths = allocate(imagecount, sizeof *c->paths);
    for (uint32_t i = 0; i < imagecount; i++) {
        const uint8_t *entry = header + imageoffset + (uint64_t)i * 32;
        uint32_t name = read32(entry + 24);
        if (name >= size || !memchr(header + name, 0, size - name)) {
            closecache(c);
            return 0;
        }
        c->images[i] = read64(entry);
        c->paths[i] = (const char *)header + name;
    }
    c->imagecount = (int)imagecount;
    return 1;
}

void closecache(cache *c) {
    for (int i = 0; i < c->filecount; i++) {
        UnmapViewOfFile(c->files[i].data);
        CloseHandle(c->files[i].section);
        CloseHandle(c->files[i].handle);
    }
    free(c->images);
    free((void *)c->paths);
    memset(c, 0, sizeof *c);
}

const cachemap *findmap(const cache *c, uint64_t address) {
    int low = 0, high = c->mapcount;
    while (low < high) {
        int middle = (low + high) / 2;
        if (c->maps[middle].address + c->maps[middle].size <= address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < c->mapcount && c->maps[low].address <= address ? &c->maps[low] : NULL;
}

const uint8_t *readcache(const cache *c, uint64_t address, uint64_t size) {
    const cachemap *map = findmap(c, address);
    if (!map || size > map->size - (address - map->address)) {
        return NULL;
    }
    return c->files[map->file].data + map->offset + (address - map->address);
}

int findimage(const cache *c, const char *path) {
    for (int i = 0; i < c->imagecount; i++) {
        if (!strcmp(c->paths[i], path)) {
            return i;
        }
    }
    return -1;
}

int readcommands(const cache *c, int image, cachecommand *out, int capacity) {
    const uint8_t *header = readcache(c, c->images[image], 32);
    if (!header || read32(header) != MH_MAGIC_64) {
        return 0;
    }
    uint32_t count = read32(header + 16), size = read32(header + 20);
    const uint8_t *commands = readcache(c, c->images[image] + 32, size);
    if (!commands) {
        return 0;
    }
    int found = 0;
    for (uint32_t i = 0, offset = 0; i < count && offset + 8 <= size && found < capacity; i++) {
        uint32_t length = read32(commands + offset + 4);
        if (length < 8 || length > size - offset) {
            break;
        }
        out[found++] = (cachecommand){commands + offset, read32(commands + offset), length};
        offset += length;
    }
    return found;
}
