#include "common.h"
#include "functions.h"

char g_mac_root[MAX_PATH];

void mac_path_to_host(const char *mac_path, char *out, size_t size) {
    size_t length = (size_t)snprintf(out, size, "%s%s", g_mac_root, mac_path[0] == '/' ? "" : "\\");
    for (; *mac_path && length + 3 < size; mac_path++) {
        if (*mac_path == '\\' || *mac_path == ':') {
            memcpy(out + length, *mac_path == ':' ? "\xEF\x80\xBA" : "\xEF\x81\x9C", 3);
            length += 3;
        } else {
            out[length++] = *mac_path == '/' ? '\\' : *mac_path;
        }
    }
    out[*mac_path || length >= size ? 0 : length] = 0;
}

typedef struct {
    const char *path, *target;
    uint64_t path_hash, folder_hash;
    size_t folder_length;
} SymbolicLink;

static SymbolicLink *g_links;
static int g_link_count;
static uint32_t *g_link_table;
static uint32_t g_link_mask;

static uint64_t hash_path(const char *text, size_t size) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; i++) {
        h = (h ^ (uint8_t)text[i]) * 1099511628211ull;
    }
    return h;
}

static int compare_by_folder(const void *data, const void *context) {
    uint64_t x = ((const SymbolicLink *)data)->folder_hash, y = ((const SymbolicLink *)context)->folder_hash;
    return x < y ? -1 : x > y;
}

static void add_link(const char *path, const char *target) {
    static int capacity;
    if (g_link_count == capacity) {
        capacity = capacity ? capacity * 2 : 256;
        g_links = realloc(g_links, (size_t)capacity * sizeof *g_links);
        if (!g_links) {
            stop_with_error("out of memory for symbolic links");
        }
    }
    SymbolicLink *link = &g_links[g_link_count++];
    link->path = path;
    link->target = target;
    link->folder_length = strlen(path);
    link->path_hash = hash_path(path, link->folder_length);
    link->folder_hash = hash_path(path, (size_t)(strrchr(path, '/') - path));
}

static void load_system_links(void) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\.links.tsv", g_mac_root);
    FILE *file = fopen(path, "rb");
    if (!file) {
        LOG_WARNING("no symlink table (%s)", path);
        return;
    }
    fseek(file, 0, SEEK_END);
    long count = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = malloc(count + 1);
    count = (long)fread(text, 1, count, file);
    text[count] = 0;
    fclose(file);
    for (char *cursor = text; cursor && *cursor;) {
        char *position = strchr(cursor, '\n');
        if (position) {
            *position = 0;
        }
        char *end_text = strchr(cursor, '\t');
        if (end_text && *cursor == '/') {
            *end_text = 0;
            add_link(cursor, end_text + 1);
        }
        cursor = position ? position + 1 : NULL;
    }
}

static void load_studio_links(void) {
    char pattern[MAX_PATH * 2];
    app_path(pattern, sizeof pattern, "\\Contents\\Frameworks\\Qt*.framework");
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        LOG_WARNING("no Studio Qt frameworks in %s", pattern);
        return;
    }
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            continue;
        }
        char folder[512], path[1024], target[512];
        const char *name = found.cFileName;
        int length = (int)strcspn(name, ".");
        snprintf(folder, sizeof folder, "/Applications/%s/Contents/Frameworks/%s", g_app->bundle, name);
        snprintf(path, sizeof path, "%s/Versions/Current", folder);
        add_link(copy_string(path), "5");
        snprintf(path, sizeof path, "%s/Resources", folder);
        add_link(copy_string(path), "Versions/Current/Resources");
        snprintf(path, sizeof path, "%s/%.*s", folder, length, name);
        snprintf(target, sizeof target, "Versions/Current/%.*s", length, name);
        add_link(copy_string(path), copy_string(target));
    } while (FindNextFileA(search, &found));
    FindClose(search);
}

void load_links(void) {
    load_system_links();
    if (g_app == &studio) {
        load_studio_links();
    }
    if (!g_link_count) {
        return;
    }
    qsort(g_links, g_link_count, sizeof *g_links, compare_by_folder);
    g_link_mask = 1;
    while (g_link_mask < (uint32_t)g_link_count * 2) {
        g_link_mask *= 2;
    }
    g_link_table = allocate(g_link_mask, 4);
    g_link_mask--;
    for (int i = 0; i < g_link_count; i++) {
        uint32_t slot = (uint32_t)g_links[i].path_hash & g_link_mask;
        while (g_link_table[slot]) {
            slot = (slot + 1) & g_link_mask;
        }
        g_link_table[slot] = (uint32_t)i + 1;
    }
    LOG_INFO("%d symbolic links", g_link_count);
}

static const SymbolicLink *find_link(const char *text, size_t size, uint64_t h) {
    if (!g_link_count) {
        return NULL;
    }
    for (uint32_t slot = (uint32_t)h & g_link_mask; g_link_table[slot]; slot = (slot + 1) & g_link_mask) {
        const SymbolicLink *k = &g_links[g_link_table[slot] - 1];
        if (k->path_hash == h && k->folder_length == size && !memcmp(k->path, text, size)) {
            return k;
        }
    }
    return NULL;
}

const char *link_target(const char *path) {
    size_t size = strlen(path);
    const SymbolicLink *k = find_link(path, size, hash_path(path, size));
    return k ? k->target : NULL;
}

const char *next_link_in_folder(const char *folder, int *position) {
    size_t size = strlen(folder);
    if (size == 1) {
        size = 0;
    }
    uint64_t h = hash_path(folder, size);
    int low = 0, high = g_link_count;
    while (low < high) {
        int middle = (low + high) / 2;
        if (g_links[middle].folder_hash < h) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    low += (*position)++;
    return low < g_link_count && g_links[low].folder_hash == h ? g_links[low].path + size + 1 : NULL;
}

static void clean_path(char *out) {
    char *text = out;
    const char *name = out;
    while (*name) {
        while (*name == '/') {
            name++;
        }
        const char *part = name;
        while (*part && *part != '/') {
            part++;
        }
        size_t size = (size_t)(part - name);
        if (size == 0) {
            break;
        }
        if (size == 1 && name[0] == '.') {
            name = part;
            continue;
        }
        if (size == 2 && name[0] == '.' && name[1] == '.') {
            while (text > out && *--text != '/')
                ;
            name = part;
            continue;
        }
        *text++ = '/';
        memmove(text, name, size);
        text += size;
        name = part;
    }
    if (text == out) {
        *text++ = '/';
    }
    *text = 0;
}

void resolve_links(char *path, size_t capacity, int keep_last) {
    clean_path(path);
    for (int hops = 0; hops < 40; hops++) {
        uint64_t h = 1469598103934665603ull;
        const SymbolicLink *k = NULL;
        size_t i;
        for (i = 0; path[i]; i++) {
            h = (h ^ (uint8_t)path[i]) * 1099511628211ull;
            if (path[i + 1] == '/' || (!path[i + 1] && !keep_last)) {
                if ((k = find_link(path, i + 1, h))) {
                    break;
                }
            }
        }
        if (!k) {
            return;
        }
        char combined[2048];
        const char *rest = path + i + 1;
        if (k->target[0] == '/') {
            snprintf(combined, sizeof combined, "%s%s", k->target, rest);
        } else {
            const char *slash = strrchr(k->path, '/');
            snprintf(combined, sizeof combined, "%.*s%s%s", (int)(slash - k->path + 1), k->path, k->target, rest);
        }
        snprintf(path, capacity, "%s", combined);
        if (!strncmp(path, "/private/", 9)) {
            memmove(path, path + 8, strlen(path + 8) + 1);
        }
        clean_path(path);
    }
}
