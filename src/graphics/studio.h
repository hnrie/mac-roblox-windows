#pragma once
#include "common.h"

#define WM_STUDIO_QUIT (WM_APP + 11)

void install_studio_surface_hooks(void);
void present_studio_view(uint64_t view, const void *pixels, int width, int height, int stride);
void hide_studio_window(uint64_t window);
HWND studio_host(void);
void select_studio_window(HWND window, uint64_t guest, uint32_t number, int width, int height);
LRESULT studio_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
LRESULT studio_input(HWND window, uint32_t number, UINT message, WPARAM wparam, LPARAM lparam);
HDC attach_studio_viewport(uint32_t number, uint32_t surface, int pixel_format);
void release_studio_viewport(HDC dc);
