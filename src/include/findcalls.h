#pragma once
#include "cachefile.h"

typedef struct {
    uint64_t address;
    uint8_t kind, pad[7];
} patch;

enum { PATCHGS = 1, PATCHSYSCALL = 2, PATCHCPU = 3 };

int decode(const uint8_t *code, size_t size, int *gs, int *flags);
patch *findpatches(const cache *c, size_t *count);
int writepatches(const char *path, const uint8_t uuid[16], const patch *list, size_t count);
patch *readpatches(const char *path, const uint8_t uuid[16], size_t *count);
