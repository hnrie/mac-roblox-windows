#pragma once
#include "common.h"

#define CACHEFILES 64
#define CACHEMAPS 256

typedef struct {
    uint64_t address, size, offset, slideoffset, slidesize;
    uint32_t maxprot, initprot;
    int file;
} cachemap;

typedef struct {
    char path[MAX_PATH];
    const uint8_t *data;
    uint64_t size;
    HANDLE handle, section;
} cachepart;

typedef struct {
    cachepart files[CACHEFILES];
    int filecount;
    cachemap maps[CACHEMAPS];
    int mapcount;
    uint64_t *images;
    const char **paths;
    int imagecount;
    uint8_t uuid[16];
} cache;

typedef struct {
    const uint8_t *data;
    uint32_t cmd, size;
} cachecommand;

int opencache(cache *c, const char *path);
void closecache(cache *c);
const cachemap *findmap(const cache *c, uint64_t address);
const uint8_t *readcache(const cache *c, uint64_t address, uint64_t size);
int findimage(const cache *c, const char *path);
int readcommands(const cache *c, int image, cachecommand *out, int capacity);
