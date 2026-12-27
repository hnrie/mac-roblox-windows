#include "app.h"

typedef struct {
    const void *data;
    uint32_t size;
    uint8_t side;
} picture;

static uint32_t bigend(const uint8_t *at) {
    return (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3];
}

static BOOL CALLBACK firstlanguage(HMODULE module, LPCWSTR type, LPCWSTR name, WORD language, LONG_PTR out) {
    (void)module;
    (void)type;
    (void)name;
    *(WORD *)out = language;
    return FALSE;
}

static int writeicon(const char *program, const picture *list, int count) {
    WORD language = 0;
    HMODULE module = LoadLibraryExA(program, NULL, LOAD_LIBRARY_AS_DATAFILE);
    if (module) {
        EnumResourceLanguagesW(module, MAKEINTRESOURCEW(14), MAKEINTRESOURCEW(1), firstlanguage, (LONG_PTR)&language);
        FreeLibrary(module);
    }
    HANDLE update = count ? BeginUpdateResourceA(program, FALSE) : NULL;
    if (!update) {
        return 0;
    }
    uint8_t group[6 + 8 * 14] = {0, 0, 1, 0, (uint8_t)count, 0};
    int done = 1;
    for (int i = 0; i < count; i++) {
        uint8_t *entry = group + 6 + i * 14;
        uint16_t planes = 1, bits = 32, number = (uint16_t)(i + 1);
        entry[0] = entry[1] = list[i].side;
        memcpy(entry + 4, &planes, 2);
        memcpy(entry + 6, &bits, 2);
        memcpy(entry + 8, &list[i].size, 4);
        memcpy(entry + 12, &number, 2);
        done = done && UpdateResourceA(update, MAKEINTRESOURCEA(3), MAKEINTRESOURCEA(number), language,
                                       (void *)list[i].data, list[i].size);
    }
    done = done && UpdateResourceA(update, MAKEINTRESOURCEA(14), MAKEINTRESOURCEA(1), language, group, 6 + count * 14);
    return EndUpdateResourceA(update, !done) && done;
}

int seticon(const char *program, const char *icns) {
    FILE *file = fopen(icns, "rb");
    uint8_t *data = file ? malloc(1 << 22) : NULL;
    size_t length = data ? fread(data, 1, 1 << 22, file) : 0;
    if (file) {
        fclose(file);
    }
    picture list[8] = {0};
    int count = 0;
    for (size_t at = 8; length > 8 && !memcmp(data, "icns", 4) && at + 8 <= length && count < 8;) {
        uint32_t block = bigend(data + at + 4);
        if (block < 8 || block > length - at) {
            break;
        }
        if (block >= 32 && !memcmp(data + at + 8, "\x89PNG", 4) && bigend(data + at + 24) <= 256) {
            list[count++] = (picture){data + at + 8, block - 8, (uint8_t)bigend(data + at + 24)};
        }
        at += block;
    }
    int done = writeicon(program, list, count);
    free(data);
    return done;
}

int keepicon(const char *old, const char *program) {
    HMODULE module = LoadLibraryExA(program, NULL, LOAD_LIBRARY_AS_DATAFILE);
    int own = module && FindResourceA(module, MAKEINTRESOURCEA(1), MAKEINTRESOURCEA(14));
    if (module) {
        FreeLibrary(module);
    }
    if (own) {
        return 1;
    }
    module = LoadLibraryExA(old, NULL, LOAD_LIBRARY_AS_DATAFILE);
    HRSRC found = module ? FindResourceA(module, MAKEINTRESOURCEA(1), MAKEINTRESOURCEA(14)) : NULL;
    const uint8_t *group = found ? LockResource(LoadResource(module, found)) : NULL;
    picture list[8] = {0};
    int count = 0;
    for (int i = 0; group && i < group[4] && count < 8; i++) {
        uint16_t number;
        memcpy(&number, group + 6 + i * 14 + 12, 2);
        HRSRC image = FindResourceA(module, MAKEINTRESOURCEA(number), MAKEINTRESOURCEA(3));
        if (image) {
            list[count++] = (picture){LockResource(LoadResource(module, image)), SizeofResource(module, image),
                                      group[6 + i * 14]};
        }
    }
    int done = writeicon(program, list, count);
    if (module) {
        FreeLibrary(module);
    }
    return done;
}
