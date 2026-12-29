#pragma once
#include "common.h"

#define CREDIT_TEXT                                 \
    L"made by pibbly (@credential_ on discord)\r\n" \
    L"actively maintained by .hailey!! (@hailey.moonlio on discord)"

#define LOADING_WINDOW_HEIGHT 175

typedef struct {
    const char *name, *profile, *macdata, *bundle, *binary, *archive, *first_frame;
    const wchar_t *title, *version_path;
} Product;

extern const Product player, studio;
extern const Product *g_app;
const Product *program_product(const char *program);
void app_path(char *path, size_t size, const char *suffix);

extern char g_files_dir[MAX_PATH];
extern char g_mac_root[MAX_PATH];
extern char g_data_folder[MAX_PATH];
extern int g_is_packed;

int find_mac_files(void);
int open_packed_files(char *folder, size_t size);
int decompress_chunk(const void *source, size_t size, void *destination, size_t length);

void start_launcher(const char *place);
void prepare_studio_place(const char *path, wchar_t *guest, int capacity);
void show_launcher(int visible);
void set_status(const wchar_t *text, int progress);
void signal_launcher(int closing);
int is_background_test(void);
void add_credit_label(HWND window);
void show_file_name(HWND label, const wchar_t *before, const wchar_t *path);

void create_loading_status(const char *run_id);
void read_loading_file(wchar_t *text, size_t size);
void report_loading_file(const char *path);
void stop_loading_reports(void);

void start_graphics_check(void);
int prepare_graphics(void);
int is_software_graphics(void);
void load_software_graphics(void);
const char *fetchdrivers(const char *folder);

void update_roblox(void);
int app_installed(void);
int undo_roblox_update(void);
void keep_roblox_update(void);
int read_roblox_version(char *version, size_t size);
int latestupload(char *upload, size_t size);
int installroblox(const char *upload);
void clearpending(void);
int stopped(void);
int downloadfile(const wchar_t *const *hosts, int count, const wchar_t *url_path, const char *target,
                 const wchar_t *label);

int file_exists(const char *path);
void create_folders(const char *path);
void delete_folder(const char *path);

int ask_player(const wchar_t *title, const wchar_t *text, int button_count, const wchar_t *const *buttons);
