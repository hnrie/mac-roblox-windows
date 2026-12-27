#define COBJMACROS
#include "app.h"
#include "functions.h"
#include "kernel.h"
#include <wincodec.h>
#include <GL/gl.h>
#include <GL/glext.h>
#define SIGNATURE_SIZE 16
#define SIGNATURE_BYTES (SIGNATURE_SIZE * SIGNATURE_SIZE * 4)
#define MAX_OWN_TEXTURES 1024

typedef struct {
    uint16_t width, height;
    char path[248];
    uint8_t signature[SIGNATURE_BYTES];
} Picture;

typedef struct {
    GLuint texture;
    LONG version;
    int picture, width, height;
    GLenum format;
    double off;
    uint8_t *pixels;
    uint8_t small[];
} job;

extern char g_data_folder[MAX_PATH];
static Picture *g_pictures;
static int g_picture_count;
static volatile LONG g_pictures_ready;
static IWICImagingFactory *g_image_factory;
static GLuint g_replaced_textures[1 << 16];
static GLuint g_own_textures[MAX_OWN_TEXTURES];
static GLuint sources[MAX_OWN_TEXTURES];
static volatile LONG g_own_texture_count;
static job *volatile readyjobs[1 << 16];
static volatile LONG versions[1 << 16];
static const GLenum parameter_names[] = {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S,
                                         GL_TEXTURE_WRAP_T};
static void(APIENTRY *real_bind_texture)(GLenum, GLuint), (APIENTRY * real_delete_textures)(GLsizei, const GLuint *);
static void(APIENTRY *real_tex_sub_image_2d)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum,
                                             const void *);
static void(APIENTRY *real_tex_image_2d)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static void(APIENTRY *real_generate_mipmap)(GLenum);
static PFNGLCOMPRESSEDTEXIMAGE2DPROC oldcompressed;
static PFNGLCOMPRESSEDTEXSUBIMAGE2DPROC oldcompressedsub;
static void(APIENTRY *oldcopy)(GLenum, GLint, GLenum, GLint, GLint, GLsizei, GLsizei, GLint);
static void(APIENTRY *oldcopysub)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
static PFNGLTEXSTORAGE2DPROC oldstorage;
static PFNGLFRAMEBUFFERTEXTURE2DPROC oldattach;
static PFNGLACTIVETEXTUREPROC activetexture;
static PFNGLBINDBUFFERPROC bindbuffer;

static void picture_signature(const uint8_t *pixels, int w, int h, uint8_t *signature) {
    for (int y = 0; y < SIGNATURE_SIZE; y++) {
        for (int x = 0; x < SIGNATURE_SIZE; x++) {
            int left = x * w / SIGNATURE_SIZE, right = (x + 1) * w / SIGNATURE_SIZE, top_edge = y * h / SIGNATURE_SIZE,
                bottom_edge = (y + 1) * h / SIGNATURE_SIZE;
            unsigned sums[4] = {0}, pixel_count = (unsigned)((right - left) * (bottom_edge - top_edge));
            for (int j = top_edge; j < bottom_edge; j++) {
                for (int i = left; i < right; i++) {
                    const uint8_t *bytes = pixels + (j * w + i) * 4;
                    for (int k = 0; k < 3; k++) {
                        sums[k] += bytes[k] * bytes[3] / 255;
                    }
                    sums[3] += bytes[3];
                }
            }
            for (int k = 0; k < 4; k++) {
                signature[(y * SIGNATURE_SIZE + x) * 4 + k] = (uint8_t)(pixel_count ? sums[k] / pixel_count : 0);
            }
        }
    }
}

static uint8_t *decode_picture(Picture *picture) {
    char text[512], host_file[1024];
    wchar_t path[1024];
    snprintf(text, sizeof text, "/Applications/Roblox.app/Contents/Resources/%s", picture->path);
    mac_path_to_host(text, host_file, sizeof host_file);
    MultiByteToWideChar(CP_UTF8, 0, host_file, -1, path, 1024);
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *picture_frame = NULL;
    IWICBitmapSource *source = NULL;
    UINT w = 0, h = 0;
    uint8_t *pixels = NULL;
    if (SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(g_image_factory, path, NULL, GENERIC_READ,
                                                               WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &picture_frame)) &&
        SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppRGBA, (IWICBitmapSource *)picture_frame, &source))) {
        IWICBitmapSource_GetSize(source, &w, &h);
        if (!picture->width && (w > h ? w : h) >= 128 && (w < h ? w : h) >= 32 && w <= 4096 && h <= 4096) {
            picture->width = (uint16_t)w;
            picture->height = (uint16_t)h;
        }
        if (w == picture->width && h == picture->height) {
            pixels = malloc((size_t)w * h * 4);
            if (FAILED(IWICBitmapSource_CopyPixels(source, NULL, w * 4, w * h * 4, pixels))) {
                free(pixels);
                pixels = NULL;
            }
        }
    }
    if (source) {
        IWICBitmapSource_Release(source);
    }
    if (picture_frame) {
        IWICBitmapFrameDecode_Release(picture_frame);
    }
    if (decoder) {
        IWICBitmapDecoder_Release(decoder);
    }
    return pixels;
}

#define PICTURES_FOLDER "/Applications/Roblox.app/Contents/Resources"

static int is_picture_name(const char *name) {
    const char *ending = strrchr(name, '.');
    return ending && (!_stricmp(ending, ".png") || !_stricmp(ending, ".jpg"));
}

static void add_picture(const char *relative_path, Picture **pictures, int *count, int *capacity) {
    Picture picture = {0};
    if (strlen(relative_path) >= sizeof picture.path) {
        return;
    }
    strcpy(picture.path, relative_path);
    uint8_t *pixels = decode_picture(&picture);
    if (!pixels) {
        return;
    }
    picture_signature(pixels, picture.width, picture.height, picture.signature);
    free(pixels);
    for (int i = 0; i < *count; i++) {
        const Picture *other = &(*pictures)[i];
        if (other->width == picture.width && other->height == picture.height &&
            !memcmp(other->signature, picture.signature, SIGNATURE_BYTES)) {
            return;
        }
    }
    if (*count == *capacity) {
        *capacity = *capacity ? *capacity * 2 : 512;
        *pictures = realloc(*pictures, *capacity * sizeof(Picture));
    }
    (*pictures)[(*count)++] = picture;
}

static void add_pictures_in_folder(const char *relative_folder, Picture **pictures, int *count, int *capacity) {
    char mac_path[1024], host_path[1024], relative_path[1024];
    snprintf(mac_path, sizeof mac_path, PICTURES_FOLDER "%s%s", relative_folder[0] ? "/" : "", relative_folder);
    mac_path_to_host(mac_path, host_path, sizeof host_path - 2);
    strcat(host_path, "\\*");
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(host_path, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (found.cFileName[0] == '.') {
            continue;
        }
        snprintf(relative_path, sizeof relative_path, "%s%s%s", relative_folder, relative_folder[0] ? "/" : "",
                 found.cFileName);
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            add_pictures_in_folder(relative_path, pictures, count, capacity);
        } else if (is_picture_name(found.cFileName)) {
            add_picture(relative_path, pictures, count, capacity);
        }
    } while (FindNextFileA(search, &found));
    FindClose(search);
}

static void delete_old_lists(void) {
    char pattern[MAX_PATH * 2], path[MAX_PATH * 3];
    WIN32_FIND_DATAA found;
    snprintf(pattern, sizeof pattern, "%s\\pictures-*.bin", g_data_folder);
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        snprintf(path, sizeof path, "%s\\%s", g_data_folder, found.cFileName);
        DeleteFileA(path);
    } while (FindNextFileA(search, &found));
    FindClose(search);
}

static void make_picture_list(const char *list_path) {
    int capacity = 0;
    ULONGLONG started = GetTickCount64();
    add_pictures_in_folder("", &g_pictures, &g_picture_count, &capacity);
    delete_old_lists();
    FILE *file = fopen(list_path, "wb");
    if (file) {
        fwrite(g_pictures, sizeof(Picture), g_picture_count, file);
        fclose(file);
    }
    LOG_INFO("pictures: made the list for this version of Roblox in %llu ms", GetTickCount64() - started);
}

static int read_picture_list(const char *list_path) {
    FILE *file = fopen(list_path, "rb");
    if (!file) {
        return 0;
    }
    fseek(file, 0, SEEK_END);
    long count = ftell(file) / (long)sizeof(Picture);
    fseek(file, 0, SEEK_SET);
    g_pictures = malloc(count * sizeof(Picture) + 1);
    g_picture_count = (int)fread(g_pictures, sizeof(Picture), count, file);
    fclose(file);
    return 1;
}

static DWORD WINAPI load_pictures_thread(LPVOID context) {
    (void)context;
    {
        static void *com_cookie;
        HRESULT(WINAPI * increment)(void **) =
            (void *)GetProcAddress(LoadLibraryA("ole32.dll"), "CoIncrementMTAUsage");
        if (increment) {
            increment(&com_cookie);
        }
    }
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                (void **)&g_image_factory))) {
        return 0;
    }
    char version[64] = "unknown", list_path[MAX_PATH * 2];
    read_roblox_version(version, sizeof version);
    snprintf(list_path, sizeof list_path, "%s\\pictures-%s.bin", g_data_folder, version);
    if (!read_picture_list(list_path)) {
        make_picture_list(list_path);
    }
    InterlockedExchange(&g_pictures_ready, 1);
    LOG_INFO("pictures: %d of the app's own indexed", g_picture_count);
    return 0;
}

static GLuint is_replaced_texture(GLuint texture) {
    for (LONG i = 0; i < g_own_texture_count; i++) {
        if (g_own_textures[i] == texture) {
            return sources[i];
        }
    }
    return 0;
}

static void freejob(job *work) {
    if (work) {
        free(work->pixels);
        free(work);
    }
}

static void cancel(GLuint texture) {
    InterlockedIncrement(&versions[texture]);
    freejob(InterlockedExchangePointer((void *volatile *)&readyjobs[texture], NULL));
}

static void removecopy(GLuint texture) {
    GLuint copy = g_replaced_textures[texture];
    g_replaced_textures[texture] = 0;
    for (LONG k = 0; k < g_own_texture_count; k++) {
        if (g_own_textures[k] == copy) {
            g_own_textures[k] = g_own_textures[g_own_texture_count - 1];
            sources[k] = sources[g_own_texture_count - 1];
            g_own_texture_count--;
            break;
        }
    }
    real_delete_textures(1, &copy);
}

static void dropcopy(GLuint texture) {
    GLuint copy = g_replaced_textures[texture];
    GLint parameter_values[4], unit = 0, units = 0, was = 0, bound = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &was);
    real_bind_texture(GL_TEXTURE_2D, copy);
    for (int i = 0; i < 4; i++) {
        glGetTexParameteriv(GL_TEXTURE_2D, parameter_names[i], &parameter_values[i]);
    }
    real_bind_texture(GL_TEXTURE_2D, texture);
    for (int i = 0; i < 4; i++) {
        glTexParameteri(GL_TEXTURE_2D, parameter_names[i], parameter_values[i]);
    }
    real_bind_texture(GL_TEXTURE_2D, (GLuint)was == copy ? texture : (GLuint)was);
    glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
    for (int i = 0; i < units; i++) {
        activetexture(GL_TEXTURE0 + i);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        if ((GLuint)bound == copy) {
            real_bind_texture(GL_TEXTURE_2D, texture);
        }
    }
    activetexture((GLenum)unit);
    removecopy(texture);
}

static void changed(GLuint texture) {
    if (texture && texture < (1 << 16)) {
        cancel(texture);
        if (g_replaced_textures[texture]) {
            dropcopy(texture);
        }
    }
}

static GLuint beforewrite(GLenum target, GLint level) {
    GLint bound = 0;
    if (target != GL_TEXTURE_2D || !g_pictures_ready) {
        return 0;
    }
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    GLuint original = is_replaced_texture((GLuint)bound);
    if (!level) {
        changed(original ? original : (GLuint)bound);
    } else if (original) {
        real_bind_texture(target, original);
        return (GLuint)bound;
    }
    return 0;
}

static void afterwrite(GLuint copy) {
    if (copy) {
        real_bind_texture(GL_TEXTURE_2D, copy);
    }
}

static DWORD WINAPI decodejob(LPVOID context) {
    job *work = context;
    Picture *picture = &g_pictures[work->picture];
    if (work->version != versions[work->texture] || !(work->pixels = decode_picture(picture))) {
        freejob(work);
        return 0;
    }
    int wide = picture->width, tall = picture->height;
    for (int j = 0; j < tall; j++) {
        for (int i = 0; i < wide; i++) {
            uint8_t *pixel = work->pixels + (j * wide + i) * 4;
            if (!pixel[3]) {
                memcpy(pixel, work->small + ((j * work->height / tall) * work->width + i * work->width / wide) * 4, 3);
            }
        }
    }
    if (work->version != versions[work->texture]) {
        freejob(work);
        return 0;
    }
    freejob(InterlockedExchangePointer((void *volatile *)&readyjobs[work->texture], work));
    return 0;
}

static void installcopy(GLuint texture) {
    job *work = InterlockedExchangePointer((void *volatile *)&readyjobs[texture], NULL);
    if (!work || work->version != versions[texture] || g_replaced_textures[texture] ||
        g_own_texture_count >= MAX_OWN_TEXTURES) {
        freejob(work);
        return;
    }
    Picture *picture = &g_pictures[work->picture];
    GLint parameter_values[4], buffer = 0, alignment, row_length, skipped_rows, skipped_pixels;
    real_bind_texture(GL_TEXTURE_2D, texture);
    for (int i = 0; i < 4; i++) {
        glGetTexParameteriv(GL_TEXTURE_2D, parameter_names[i], &parameter_values[i]);
    }
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipped_rows);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipped_pixels);
    bindbuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    GLuint new_texture;
    glGenTextures(1, &new_texture);
    real_bind_texture(GL_TEXTURE_2D, new_texture);
    real_tex_image_2d(GL_TEXTURE_2D, 0, work->format, picture->width, picture->height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                      work->pixels);
    real_generate_mipmap(GL_TEXTURE_2D);
    for (int i = 0; i < 4; i++) {
        glTexParameteri(GL_TEXTURE_2D, parameter_names[i], parameter_values[i]);
    }
    bindbuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, skipped_rows);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, skipped_pixels);
    sources[g_own_texture_count] = texture;
    g_own_textures[g_own_texture_count++] = new_texture;
    g_replaced_textures[texture] = new_texture;
    const char *file_name = strrchr(picture->path, '/');
    LOG_INFO("pictures: %s uploaded at %dx%d, drawing it at %dx%d (%.2f%% off)",
             file_name ? file_name + 1 : picture->path, work->width, work->height, picture->width, picture->height,
             work->off);
    freejob(work);
}

static void APIENTRY wrap_bind_texture(GLenum target, GLuint id) {
    if (target == GL_TEXTURE_2D && id < (1 << 16)) {
        if (readyjobs[id]) {
            installcopy(id);
        }
        if (g_replaced_textures[id]) {
            id = g_replaced_textures[id];
        }
    }
    real_bind_texture(target, id);
}

static void APIENTRY wrap_delete_textures(GLsizei size, const GLuint *textures) {
    for (GLsizei i = 0; g_pictures_ready && i < size; i++) {
        if (textures[i] && textures[i] < (1 << 16)) {
            cancel(textures[i]);
            if (g_replaced_textures[textures[i]]) {
                removecopy(textures[i]);
            }
        }
    }
    real_delete_textures(size, textures);
}

static void APIENTRY wrap_tex_sub_image_2d(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height,
                                           GLenum internal_format, GLenum type, const void *data) {
    GLuint copy = beforewrite(target, level);
    real_tex_sub_image_2d(target, level, x, y, width, height, internal_format, type, data);
    afterwrite(copy);
    if (target != GL_TEXTURE_2D || level || x || y || width < 16 || height < 8 || width > 1024 || height > 1024 ||
        internal_format != GL_RGBA || type != GL_UNSIGNED_BYTE || !data || !g_pictures_ready ||
        g_own_texture_count >= MAX_OWN_TEXTURES) {
        return;
    }
    int best_index = -1, cand = 0;
    unsigned best = ~0u, next = ~0u, mass = 0;
    uint8_t signature[SIGNATURE_BYTES];
    for (int i = 0; i < g_picture_count; i++) {
        int k = 1;
        while (k < 6 && (g_pictures[i].width >> k) > width) {
            k++;
        }
        if (g_pictures[i].width >> k != width || g_pictures[i].height >> k != height) {
            continue;
        }
        if (!cand++) {
            GLint unpack_buffer = 0;
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer);
            if (unpack_buffer) {
                return;
            }
            picture_signature(data, width, height, signature);
            for (int pixel = 0; pixel < SIGNATURE_BYTES; pixel++) {
                mass += signature[pixel];
            }
        }
        unsigned difference = 0;
        for (int pixel = 0; pixel < SIGNATURE_BYTES; pixel++) {
            difference += (unsigned)abs(signature[pixel] - g_pictures[i].signature[pixel]);
        }
        if (difference < best) {
            next = best;
            best = difference;
            best_index = i;
        } else if (difference < next) {
            next = difference;
        }
    }
    if (best_index < 0 || mass < 4000 || best > mass / 6 || (cand > 1 && next < best * 3 + mass / 50)) {
        return;
    }
    GLint current = 0, wide = 0, tall = 0, format = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &current);
    if (current <= 0 || current >= (1 << 16) || g_replaced_textures[current]) {
        return;
    }
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &wide);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &tall);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    if (wide != width || tall != height || (format != GL_RGBA && format != GL_RGBA8 && format != GL_SRGB8_ALPHA8)) {
        return;
    }
    size_t size = (size_t)width * height * 4;
    job *work = malloc(sizeof *work + size);
    if (!work) {
        return;
    }
    *work = (job){.texture = (GLuint)current,
                  .version = versions[current],
                  .picture = best_index,
                  .width = width,
                  .height = height,
                  .format = format == GL_SRGB8_ALPHA8 ? GL_SRGB8_ALPHA8 : GL_RGBA8,
                  .off = best * 100.0 / mass};
    memcpy(work->small, data, size);
    if (!QueueUserWorkItem(decodejob, work, WT_EXECUTELONGFUNCTION)) {
        free(work);
    }
}

static void APIENTRY wrapimage(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border,
                               GLenum format, GLenum type, const void *data) {
    GLuint copy = beforewrite(target, level);
    real_tex_image_2d(target, level, internal, width, height, border, format, type, data);
    afterwrite(copy);
}

static void APIENTRY wrapcompressed(GLenum target, GLint level, GLenum internal, GLsizei width, GLsizei height,
                                    GLint border, GLsizei size, const void *data) {
    GLuint copy = beforewrite(target, level);
    oldcompressed(target, level, internal, width, height, border, size, data);
    afterwrite(copy);
}

static void APIENTRY wrapcompressedsub(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height,
                                       GLenum format, GLsizei size, const void *data) {
    GLuint copy = beforewrite(target, level);
    oldcompressedsub(target, level, x, y, width, height, format, size, data);
    afterwrite(copy);
}

static void APIENTRY wrapcopy(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei width,
                              GLsizei height, GLint border) {
    GLuint copy = beforewrite(target, level);
    oldcopy(target, level, internal, x, y, width, height, border);
    afterwrite(copy);
}

static void APIENTRY wrapcopysub(GLenum target, GLint level, GLint left, GLint top, GLint x, GLint y, GLsizei width,
                                 GLsizei height) {
    GLuint copy = beforewrite(target, level);
    oldcopysub(target, level, left, top, x, y, width, height);
    afterwrite(copy);
}

static void APIENTRY wrapstorage(GLenum target, GLsizei levels, GLenum internal, GLsizei width, GLsizei height) {
    beforewrite(target, 0);
    oldstorage(target, levels, internal, width, height);
}

static void APIENTRY wrapattach(GLenum target, GLenum attachment, GLenum kind, GLuint texture, GLint level) {
    if (kind == GL_TEXTURE_2D && !level && g_pictures_ready) {
        changed(texture);
    }
    oldattach(target, attachment, kind, texture, level);
}

static void APIENTRY wrapmipmap(GLenum target) {
    GLuint copy = beforewrite(target, 1);
    real_generate_mipmap(target);
    afterwrite(copy);
}

void install_picture_hooks(void **functions, int (*find_function)(const char *)) {
    if (getenv("ROBLOX_NO_SHARP_PICTURES")) {
        return;
    }
#define WRAP_GL_FUNCTION(n, w, o)                \
    do {                                         \
        int i = find_function(n);                \
        o = (void *)functions[i];                \
        if (functions[i])                        \
            functions[i] = (void *)(uintptr_t)w; \
    } while (0)
    activetexture = (void *)functions[find_function("glActiveTexture")];
    bindbuffer = (void *)functions[find_function("glBindBuffer")];
    WRAP_GL_FUNCTION("glTexImage2D", wrapimage, real_tex_image_2d);
    WRAP_GL_FUNCTION("glGenerateMipmap", wrapmipmap, real_generate_mipmap);
    WRAP_GL_FUNCTION("glBindTexture", wrap_bind_texture, real_bind_texture);
    WRAP_GL_FUNCTION("glDeleteTextures", wrap_delete_textures, real_delete_textures);
    WRAP_GL_FUNCTION("glTexSubImage2D", wrap_tex_sub_image_2d, real_tex_sub_image_2d);
    WRAP_GL_FUNCTION("glCompressedTexImage2D", wrapcompressed, oldcompressed);
    WRAP_GL_FUNCTION("glCompressedTexSubImage2D", wrapcompressedsub, oldcompressedsub);
    WRAP_GL_FUNCTION("glCopyTexImage2D", wrapcopy, oldcopy);
    WRAP_GL_FUNCTION("glCopyTexSubImage2D", wrapcopysub, oldcopysub);
    WRAP_GL_FUNCTION("glTexStorage2D", wrapstorage, oldstorage);
    WRAP_GL_FUNCTION("glFramebufferTexture2D", wrapattach, oldattach);
    CloseHandle(CreateThread(NULL, 0, load_pictures_thread, NULL, 0, NULL));
}
