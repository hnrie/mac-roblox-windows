#ifndef _WIN32

#ifndef __x86_64__
#error collect has to be built for x86_64
#endif

#include <copyfile.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

typedef struct {
    char **keys, **values;
    size_t count, size;
} table;

typedef struct {
    char *root;
    table seen, links;
    long long total;
} copier;

static _Noreturn void fail(const char *what) {
    fprintf(stderr, "%s: %s\n", what, strerror(errno));
    exit(1);
}

static char *join(const char *folder, const char *name) {
    char *path;
    if (asprintf(&path, "%s/%s", folder, name) < 0) {
        fail(name);
    }
    return path;
}

static int begins(const char *text, const char *start) {
    return !strncmp(text, start, strlen(start));
}

static int ends(const char *text, const char *end) {
    size_t size = strlen(text), length = strlen(end);
    return size >= length && !strcmp(text + size - length, end);
}

static int exists(const char *path) {
    struct stat info;
    return !stat(path, &info);
}

static int isfile(const char *path) {
    struct stat info;
    return !stat(path, &info) && S_ISREG(info.st_mode);
}

static int isdir(const char *path) {
    struct stat info;
    return !stat(path, &info) && S_ISDIR(info.st_mode);
}

static int islink(const char *path) {
    struct stat info;
    return !lstat(path, &info) && S_ISLNK(info.st_mode);
}

static int makedirs(const char *path) {
    char *part = strdup(path);
    int failed = 0;
    for (char *slash = strchr(part + 1, '/'); slash && !failed; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        failed = !isdir(part) && mkdir(part, 0777);
        *slash = '/';
    }
    free(part);
    return failed || (!isdir(path) && mkdir(path, 0777)) ? -1 : 0;
}

static size_t slot(const table *t, const char *key) {
    uint64_t hash = 14695981039346656037ull;
    for (const char *at = key; *at; at++) {
        hash = (hash ^ (unsigned char)*at) * 1099511628211ull;
    }
    size_t i = hash & (t->size - 1);
    while (t->keys[i] && strcmp(t->keys[i], key)) {
        i = (i + 1) & (t->size - 1);
    }
    return i;
}

static int has(const table *t, const char *key) {
    return t->size && t->keys[slot(t, key)];
}

static void put(table *t, const char *key, const char *value) {
    if (t->count * 2 >= t->size) {
        table old = *t;
        t->size = old.size ? old.size * 2 : 1024;
        t->keys = calloc(t->size, sizeof *t->keys);
        t->values = calloc(t->size, sizeof *t->values);
        if (!t->keys || !t->values) {
            fail(key);
        }
        for (size_t i = 0; i < old.size; i++) {
            if (old.keys[i]) {
                size_t at = slot(t, old.keys[i]);
                t->keys[at] = old.keys[i];
                t->values[at] = old.values[i];
            }
        }
        free(old.keys);
        free(old.values);
    }
    size_t at = slot(t, key);
    if (!t->keys[at]) {
        t->keys[at] = strdup(key);
        t->count++;
    }
    free(t->values[at]);
    t->values[at] = value ? strdup(value) : NULL;
}

static int reserved(const char *part, size_t size) {
    const char *dot = memchr(part, '.', size);
    size_t length = dot ? (size_t)(dot - part) : size;
    if (length == 4) {
        return (!strncasecmp(part, "com", 3) || !strncasecmp(part, "lpt", 3)) && isdigit((unsigned char)part[3]);
    }
    return length == 3 && (!strncasecmp(part, "con", 3) || !strncasecmp(part, "prn", 3) ||
                           !strncasecmp(part, "aux", 3) || !strncasecmp(part, "nul", 3));
}

static int usable(const char *path) {
    size_t length = 0;
    const char *part = path;
    for (const char *at = path;; at++) {
        unsigned char byte = (unsigned char)*at;
        if (byte == '/' || !byte) {
            size_t size = (size_t)(at - part);
            if ((size && (at[-1] == ' ' || at[-1] == '.')) || reserved(part, size)) {
                return 0;
            }
            if (!byte) {
                return length < 200;
            }
            part = at + 1;
        } else if (byte < 32 || strchr("<>:\"|?*", byte)) {
            return 0;
        }
        length += (byte & 0xC0) != 0x80;
    }
}

static int edge(const char *at) {
    return !*at || *at == '/';
}

static int english(const char *name, size_t length) {
    const char *const known[] = {"en", "English", "Base", "en_US"};
    for (int i = 0; i < 4; i++) {
        if (strlen(known[i]) == length && !memcmp(known[i], name, length)) {
            return 1;
        }
    }
    return 0;
}

static int wanted(const char *path, off_t size) {
    if (strstr(path, "/_CodeSignature")) {
        return 0;
    }
    for (const char *dot = strchr(path, '.'); dot; dot = strchr(dot + 1, '.')) {
        const char *name = dot + 1;
        if ((begins(name, "mlmodelc") && edge(name + 8)) || (begins(name, "mlpackage") && edge(name + 9)) ||
            (begins(name, "mlmodel") && edge(name + 7))) {
            return 0;
        }
        if (begins(name, "espresso.")) {
            const char *end = name + 9;
            while (isalnum((unsigned char)*end) || *end == '_' || (unsigned char)*end > 127) {
                end++;
            }
            if (end > name + 9 && edge(end)) {
                return 0;
            }
        }
    }
    if (ends(path, ".mov") || ends(path, ".mp4") || ends(path, ".m4v") || ends(path, ".heic") ||
        (ends(path, ".icns") && size > 1 << 20) ||
        (strstr(path, "/CoreTypes.bundle/") && (ends(path, ".icns") || ends(path, ".png") || ends(path, ".car")))) {
        return 0;
    }
    for (const char *slash = strchr(path, '/'); slash; slash = strchr(slash + 1, '/')) {
        const char *name = slash + 1, *next = strchr(name, '/');
        if (next && next - name > 6 && !memcmp(next - 6, ".lproj", 6)) {
            if (!english(name, (size_t)(next - name - 6))) {
                return 0;
            }
            break;
        }
    }
    if (begins(path, "/System/Library/Fonts/Supplemental/")) {
        return size < 8 << 20;
    }
    int large = begins(path, "/System/Library/Fonts/") || begins(path, "/usr/share/icu/") ||
                begins(path, "/System/Library/CoreServices/CoreGlyphs");
    return size < (large ? 256 << 20 : 48 << 20);
}

static int visible(const struct dirent *entry) {
    return strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..");
}

static char **names(const char *path, int report) {
    struct dirent **found = NULL;
    int count = scandir(path, &found, visible, NULL);
    if (count < 0 && report) {
        printf("skipped %s %s\n", path, strerror(errno));
    }
    char **items = calloc(count < 0 ? 1 : (size_t)count + 1, sizeof *items);
    if (!items) {
        fail(path);
    }
    for (int i = 0; i < count; i++) {
        items[i] = join(path, found[i]->d_name);
        free(found[i]);
    }
    if (count >= 0) {
        free(found);
    }
    return items;
}

static void drop(char **items) {
    for (char **item = items; *item; item++) {
        free(*item);
    }
    free(items);
}

static void addlink(copier *c, const char *path, const char *source) {
    char target[PATH_MAX];
    ssize_t length = readlink(source, target, sizeof target - 1);
    if (length < 0) {
        fail(source);
    }
    target[length] = 0;
    put(&c->links, path, target);
}

static void parents(copier *c, const char *path) {
    char *parent = strdup(path);
    for (char *slash = strchr(parent + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        if (islink(parent) && strcmp(parent, "/etc") && strcmp(parent, "/tmp") && strcmp(parent, "/var")) {
            addlink(c, parent, parent);
        }
        *slash = '/';
    }
    free(parent);
}

static int putfile(const char *source, const char *destination) {
    char real[PATH_MAX];
    unlink(destination);
    if (realpath(source, real) && !copyfile(real, destination, NULL, COPYFILE_CLONE_FORCE)) {
        return 0;
    }
    return copyfile(source, destination, NULL, COPYFILE_DATA);
}

static int macho(const char *path) {
    unsigned char head[4];
    int file = open(path, O_RDONLY);
    if (file < 0) {
        return -1;
    }
    ssize_t got = read(file, head, sizeof head);
    close(file);
    if (got < 0) {
        return -1;
    }
    return got == 4 && (!memcmp(head, "\xcf\xfa\xed\xfe", 4) || !memcmp(head, "\xce\xfa\xed\xfe", 4) ||
                        !memcmp(head, "\xca\xfe\xba\xbe", 4) || !memcmp(head, "\xca\xfe\xba\xbf", 4));
}

static void copyinto(copier *c, const char *path, const char *target, off_t size) {
    char *destination;
    if (asprintf(&destination, "%s%s", c->root, target) < 0) {
        fail(target);
    }
    char *slash = strrchr(destination, '/');
    *slash = 0;
    int made = makedirs(destination);
    *slash = '/';
    if (made || putfile(path, destination)) {
        if (errno == ENOSPC) {
            fail(destination);
        }
        printf("skipped %s %s\n", path, strerror(errno));
        unlink(destination);
    } else {
        c->total += size;
    }
    free(destination);
}

static void addfile(copier *c, const char *path, const char *target) {
    struct stat info;
    if (has(&c->seen, path) || stat(path, &info)) {
        return;
    }
    put(&c->seen, path, NULL);
    if (!S_ISREG(info.st_mode) || !usable(target) || !wanted(target, info.st_size)) {
        return;
    }
    int kind = macho(path);
    if (kind) {
        if (kind < 0) {
            printf("skipped %s %s\n", path, strerror(errno));
        }
        return;
    }
    copyinto(c, path, target, info.st_size);
}

static void addlibrary(copier *c, const char *path) {
    struct stat info;
    if (has(&c->seen, path) || lstat(path, &info) || !S_ISREG(info.st_mode) || !usable(path) ||
        info.st_size > 64 << 20 || macho(path) != 1) {
        return;
    }
    put(&c->seen, path, NULL);
    printf("library %s %lld\n", path, (long long)info.st_size);
    copyinto(c, path, path, info.st_size);
}

static void findlibraries(copier *c, const char *folder) {
    char **items = names(folder, 0);
    for (char **item = items; *item; item++) {
        struct stat info;
        if (!lstat(*item, &info) && S_ISDIR(info.st_mode)) {
            findlibraries(c, *item);
        } else {
            addlibrary(c, *item);
        }
    }
    drop(items);
}

static void walk(copier *c, const char *folder, const char *inside) {
    char **items = names(folder, 0);
    for (char **item = items; *item; item++) {
        char *into = join(inside, strrchr(*item, '/') + 1);
        struct stat info;
        if (!lstat(*item, &info)) {
            if (S_ISLNK(info.st_mode)) {
                if (usable(into)) {
                    addlink(c, into, *item);
                }
            } else if (S_ISDIR(info.st_mode)) {
                walk(c, *item, into);
            } else {
                addfile(c, *item, into);
            }
        }
        free(into);
    }
    drop(items);
}

static void tree(copier *c, const char *path, const char *target) {
    struct stat info;
    if (lstat(path, &info)) {
        printf("missing %s\n", path);
        return;
    }
    parents(c, path);
    if (S_ISLNK(info.st_mode)) {
        addlink(c, path, path);
        char resolved[PATH_MAX];
        if (realpath(path, resolved)) {
            const char *next = begins(resolved, "/private/") ? resolved + 8 : resolved;
            if (!islink(next) && exists(next)) {
                tree(c, next, next);
            }
        }
    } else if (isfile(path)) {
        addfile(c, path, target);
    } else {
        walk(c, path, target);
    }
}

static void findlinks(copier *c, const char *folder) {
    char **items = names(folder, 0);
    for (char **item = items; *item; item++) {
        struct stat info;
        if (!lstat(*item, &info)) {
            if (S_ISLNK(info.st_mode)) {
                addlink(c, *item, *item);
            } else if (S_ISDIR(info.st_mode)) {
                findlinks(c, *item);
            }
        }
    }
    drop(items);
}

static void addlinks(copier *c, const char *folder) {
    char **items = names(folder, 1);
    for (char **item = items; *item; item++) {
        if (islink(*item)) {
            addlink(c, *item, *item);
        }
    }
    drop(items);
}

static void grab(copier *c, const char *folder, const char *name) {
    char *path = join(folder, name);
    addfile(c, path, path);
    free(path);
}

static void bundle(copier *c, const char *path) {
    addlinks(c, path);
    char *versions = join(path, "Versions");
    if (isdir(versions)) {
        char **items = names(versions, 1);
        for (char **item = items; *item; item++) {
            if (islink(*item)) {
                addlink(c, *item, *item);
                continue;
            }
            if (!isdir(*item)) {
                continue;
            }
            addlinks(c, *item);
            grab(c, *item, "Resources/Info.plist");
            char *frameworks = join(*item, "Frameworks");
            if (isdir(frameworks)) {
                char **inner = names(frameworks, 1);
                for (char **one = inner; *one; one++) {
                    bundle(c, *one);
                }
                drop(inner);
            }
            free(frameworks);
        }
        drop(items);
    }
    free(versions);
    grab(c, path, "Info.plist");
    grab(c, path, "Contents/Info.plist");
}

static int ignored(const char *library) {
    const char *const skipped[] = {
        "AppleCVA", "AppleDepth", "AppleMediaServices", "AppleMediaServicesKitInternal", "AppPredictionClient",
        "AssistantServices", "AvatarKit", "AvatarKitContent", "BiomeLibrary", "BiomeStreams", "BlastDoor",
        "CalendarDaemon", "CalendarDatabase", "Calculate", "CallHistory", "ChronoServices", "CipherML", "CloudKit",
        "CloudPhotoLibrary", "CloudSubscriptionFeatures", "Coherence", "CoreAnalytics", "CoreHandwriting", "CoreML",
        "CoreParsec", "CoreSceneUnderstanding", "CoreSuggestions", "CVNLP", "DiscRecording", "DiskImages2",
        "EmbeddedAcousticRecognition", "Email", "Espresso", "EventKit", "FamilyCircle", "FinanceKit", "FindMyBase",
        "FindMyLocate", "GeoAnalytics", "GeoServices", "HealthKit", "HomeKitDaemonFoundation", "iCloudQuotaUI", "IDS",
        "IDSFoundation", "IMCore", "IMDPersistence", "IMSharedUtilities", "IntelligencePlatformLibrary", "iTunesCloud",
        "JetEngine", "LanguageModeling", "MapKit", "MediaAnalysis", "MetalPerformanceShaders",
        "MetalPerformanceShadersGraph", "MIL", "MLCompute", "ModelCatalog", "ModelIO", "ModelManagerServices",
        "Montreal", "MPSNDArray", "MPSNeuralNetwork", "MusicKit", "MusicKitInternal", "MusicLibrary", "Navigation",
        "NeutrinoCore", "NewsCore", "NewsTransport", "ODIE", "OpenCL", "Osprey", "PassKit", "PassKitCore",
        "PegasusAPI", "PegasusKit", "PeopleSuggester", "PhotoImaging", "PhotoLibraryServices", "Photos",
        "PhotosFormats", "PhotosIntelligence", "Portrait", "PromptKit", "ReplicatorEngine", "ReplicatorServices",
        "SampleAnalysis", "SAObjects", "SceneKit", "ScreenTimeCore", "SDAPI", "SensitiveContentAnalysis",
        "SensitiveContentAnalysisML", "SEService", "ShazamKit", "SiriAnalytics", "SiriInstrumentation",
        "SiriPlaybackControlIntents", "SiriTTS", "SiriTTSService", "Sleep", "SoundAnalysis", "SPOwner", "Speech",
        "Stickers", "StocksCore", "StoreKit", "TextRecognition", "TokenGeneration", "TokenGenerationCore",
        "ToneLibrary", "ToolKit", "USDKit", "VectorKit", "VFX", "Vision", "VisionCore", "VisualLookUp",
        "VisualUnderstanding", "VoiceShortcutClient", "WebInspectorUI",
    };
    for (const char *mark = strstr(library, ".framework"); mark; mark = strstr(mark + 1, ".framework")) {
        const char *start = mark;
        while (start > library && start[-1] != '/') {
            start--;
        }
        for (size_t i = 0; i < sizeof skipped / sizeof *skipped; i++) {
            if (strlen(skipped[i]) == (size_t)(mark - start) && !strncmp(start, skipped[i], mark - start)) {
                return 1;
            }
        }
    }
    return 0;
}

static void resources(copier *c, const char *library) {
    if (!begins(library, "/System/")) {
        return;
    }
    const char *end = NULL;
    for (const char *at = library + 8; *at; at++) {
        if (begins(at, ".framework/")) {
            end = at + 10;
        } else if (begins(at, ".bundle/")) {
            end = at + 7;
        }
    }
    if (!end || ignored(library)) {
        return;
    }
    if (begins(end + 1, "Versions/")) {
        const char *slash = strchr(end + 10, '/');
        if (slash && slash > end + 10) {
            end = slash;
        }
    }
    const char *const inside[] = {"Resources", "Contents/Resources", "Contents/Info.plist"};
    for (int i = 0; i < 3; i++) {
        char *path;
        if (asprintf(&path, "%.*s/%s", (int)(end - library), library, inside[i]) < 0) {
            fail(library);
        }
        if (exists(path)) {
            tree(c, path, path);
        }
        free(path);
    }
}

static int order(const void *first, const void *second) {
    return strcmp(*(char *const *)first, *(char *const *)second);
}

static void save(copier *c) {
    char **keys = calloc(c->links.count + 1, sizeof *keys);
    if (!keys) {
        fail(c->root);
    }
    size_t count = 0;
    for (size_t i = 0; i < c->links.size; i++) {
        if (c->links.keys[i]) {
            keys[count++] = c->links.keys[i];
        }
    }
    qsort(keys, count, sizeof *keys, order);
    char *path = join(c->root, ".links.tsv");
    FILE *file = fopen(path, "wb");
    if (!file) {
        fail(path);
    }
    for (size_t i = 0; i < count; i++) {
        fprintf(file, "%s\t%s\n", keys[i], c->links.values[slot(&c->links, keys[i])]);
    }
    int failed = ferror(file);
    if (fclose(file) || failed) {
        fail(path);
    }
    printf("root: %zu files seen, %lld MB, %zu links\n", c->seen.count, c->total >> 20, c->links.count);
    free(path);
    free(keys);
}

static void getsystem(const char *out) {
    copier c = {0};
    c.root = join(out, "root");
    const char *const folders[] = {"/System/Library/Frameworks", "/System/Library/PrivateFrameworks"};
    for (int i = 0; i < 2; i++) {
        char **items = names(folders[i], 1);
        for (char **item = items; *item; item++) {
            bundle(&c, *item);
        }
        drop(items);
    }
    findlinks(&c, "/usr/lib");
    findlibraries(&c, "/usr/lib");
    const char *const libraries[] = {
#include "../include/usedlibs.inc"
    };
    for (size_t i = 0; i < sizeof libraries / sizeof *libraries; i++) {
        addlibrary(&c, libraries[i]);
        resources(&c, libraries[i]);
    }
    const char *const paths[] = {
        "/System/Library/CoreServices/SystemVersion.plist",
        "/System/Library/CoreServices/SystemVersionCompat.plist",
        "/System/Library/CoreServices/SystemAppearance.bundle",
        "/System/Library/CoreServices/CoreTypes.bundle",
        "/System/Library/CoreServices/CoreGlyphs.bundle",
        "/System/Library/CoreServices/CoreGlyphsPrivate.bundle",
        "/System/Library/Fonts",
        "/System/Library/Keyboard Layouts",
        "/System/Library/ColorSync/Profiles",
        "/System/Library/Keychains",
        "/System/Library/Security",
        "/usr/share/icu",
        "/usr/share/langid",
        "/usr/share/zoneinfo",
        "/usr/share/locale",
    };
    for (size_t i = 0; i < sizeof paths / sizeof *paths; i++) {
        tree(&c, paths[i], paths[i]);
    }
    tree(&c, "/private/var/db/timezone", "/var/db/timezone");
    const char *const settings[] = {"hosts", "services", "protocols", "passwd", "group", "shells"};
    for (int i = 0; i < 6; i++) {
        char *source = join("/private/etc", settings[i]), *target = join("/etc", settings[i]);
        addfile(&c, source, target);
        free(source);
        free(target);
    }
    if (islink("/etc/localtime")) {
        put(&c.links, "/etc/localtime", "/var/db/timezone/zoneinfo/Etc/UTC");
    }
    save(&c);
}

static void getcommpage(const char *out) {
    unsigned char page[4096];
    memcpy(page, (const void *)0x7fffffe00000, sizeof page);
    char *path = join(out, "commpage.bin");
    FILE *file = fopen(path, "wb");
    if (!file || fwrite(page, 1, sizeof page, file) != sizeof page || fclose(file)) {
        fail(path);
    }
    free(path);
}

static void getcache(const char *out) {
    const char *const folders[] = {
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
        "/System/Cryptexes/OS/System/Library/dyld",
        "/System/Library/dyld",
    };
    char *cache = NULL;
    for (int i = 0; i < 3 && !cache; i++) {
        char *path = join(folders[i], "dyld_shared_cache_x86_64h");
        if (isfile(path)) {
            cache = path;
        } else {
            free(path);
        }
    }
    if (!cache) {
        fprintf(stderr, "this Mac has no x86_64h shared cache\n");
        exit(1);
    }
    unsigned char header[0x190];
    int file = open(cache, O_RDONLY);
    if (file < 0 || pread(file, header, sizeof header, 0) != (ssize_t)sizeof header || memcmp(header, "dyld_v", 6)) {
        fprintf(stderr, "%s cannot be read as a shared cache\n", cache);
        exit(1);
    }
    uint32_t offset, count;
    memcpy(&offset, header + 0x188, 4);
    memcpy(&count, header + 0x18C, 4);
    char *folder = join(out, "dyld");
    if (makedirs(folder)) {
        fail(folder);
    }
    for (uint32_t i = 0; i <= count; i++) {
        char suffix[33] = {0};
        if (i && pread(file, suffix, 32, offset + (off_t)(i - 1) * 56 + 24) != 32) {
            fprintf(stderr, "%s has a broken list of parts\n", cache);
            exit(1);
        }
        char *source, *destination;
        if (asprintf(&source, "%s%s", cache, suffix) < 0 ||
            asprintf(&destination, "%s/dyld_shared_cache_x86_64h%s", folder, suffix) < 0) {
            fail(cache);
        }
        struct stat info;
        if (stat(source, &info)) {
            fail(source);
        }
        printf("cache %s %lld\n", source, (long long)info.st_size);
        if (putfile(source, destination)) {
            fail(destination);
        }
        free(source);
        free(destination);
    }
    close(file);
    free(folder);
    free(cache);
}

static void capture(const char *command, char *out, size_t size) {
    FILE *pipe = popen(command, "r");
    if (!pipe) {
        fail(command);
    }
    out[fread(out, 1, size - 1, pipe)] = 0;
    if (pclose(pipe)) {
        fprintf(stderr, "%s failed\n", command);
        exit(1);
    }
}

static char *trim(char *text) {
    while (isspace((unsigned char)*text)) {
        text++;
    }
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) {
        *--end = 0;
    }
    return text;
}

static void getversion(const char *out) {
    char product[256], build[256];
    capture("sw_vers -productVersion", product, sizeof product);
    capture("sw_vers -buildVersion", build, sizeof build);
    struct utsname name;
    if (uname(&name)) {
        fail("uname");
    }
    char *path = join(out, "macos.txt");
    FILE *file = fopen(path, "wb");
    if (!file ||
        fprintf(file, "%s\n%s\n%s\n%s\n", trim(product), trim(build), trim(name.release), trim(name.version)) < 0 ||
        fclose(file)) {
        fail(path);
    }
    free(path);
}

int main(int argc, char **argv) {
    if (argc != 2 || !*argv[1]) {
        fprintf(stderr, "usage: collect <output folder>\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    char out[PATH_MAX];
    if (makedirs(argv[1]) || !realpath(argv[1], out)) {
        fail(argv[1]);
    }
    getversion(out);
    getcommpage(out);
    getcache(out);
    getsystem(out);
    return 0;
}

#endif
