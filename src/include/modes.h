#pragma once
#include "common.h"

int trimcache(const char *cachepath, const char *outfolder, const char *const *programs, int count);
int packprogram(const char *program, const char *folder, const char *out);
int seticon(const char *program, const char *icns);
int keepicon(const char *old, const char *program);
int replaceprogram(const char *program, const char *packed, const char *out);
int preparepack(const char *macfiles, const char *program, const char *out, const char *upload, const char *channel);
int selftest(const char *program, const char *screenshot, int install_studio);
