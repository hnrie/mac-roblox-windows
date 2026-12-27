#include "functions.h"
#include "mac_libraries.h"
#include "web.h"

static int istext(uint64_t type) {
    const char *name = type ? (const char *)objc_send(type, "UTF8String", 0, 0, 0, 0) : NULL;
    return name && (!strcmp(name, "public.utf8-plain-text") || !strcmp(name, "NSStringPboardType"));
}

static int openboard(void) {
    for (int i = 0; i < 20; i++) {
        if (OpenClipboard(get_game_window(NULL, NULL, NULL))) {
            return 1;
        }
        Sleep(5);
    }
    return 0;
}

static int puttext(uint64_t value) {
    uint64_t length = value ? objc_send(value, "length", 0, 0, 0, 0) : 0;
    if (!value || length > 1 << 24) {
        return 0;
    }
    wchar_t *text = calloc(length + 1, sizeof *text), *lines = calloc(length * 2 + 1, sizeof *lines);
    size_t count = 0;
    if (text && lines && length) {
        objc_send(value, "getCharacters:range:", (uint64_t)text, 0, length, 0);
    }
    for (size_t i = 0; text && lines && i < length; i++) {
        if (text[i] == L'\n' && (!i || text[i - 1] != L'\r')) {
            lines[count++] = L'\r';
        }
        lines[count++] = text[i];
    }
    HGLOBAL memory = lines ? GlobalAlloc(GMEM_MOVEABLE, (count + 1) * sizeof *lines) : NULL;
    int done = 0;
    if (memory) {
        memcpy(GlobalLock(memory), lines, (count + 1) * sizeof *lines);
        GlobalUnlock(memory);
        if (openboard()) {
            EmptyClipboard();
            done = SetClipboardData(CF_UNICODETEXT, memory) != NULL;
            CloseClipboard();
        }
        if (!done) {
            GlobalFree(memory);
        }
    }
    free(text);
    free(lines);
    return done;
}

static MAC uint64_t hookstring(uint64_t self, uint64_t sel, uint64_t type) {
    (void)self;
    (void)sel;
    if (!istext(type) || !openboard()) {
        return 0;
    }
    uint64_t result = 0;
    HANDLE memory = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *text = memory ? GlobalLock(memory) : NULL;
    if (text) {
        size_t length = wcsnlen(text, GlobalSize(memory) / sizeof *text), count = 0;
        wchar_t *clean = calloc(length + 1, sizeof *clean);
        for (size_t i = 0; clean && i < length; i++) {
            if (text[i] >= 32 || text[i] == L'\t' || text[i] == L'\n') {
                clean[count++] = text[i];
            }
        }
        if (clean) {
            result = objc_send(objc_class("NSString"), "stringWithCharacters:length:", (uint64_t)clean, count, 0, 0);
        }
        free(clean);
        GlobalUnlock(memory);
    }
    CloseClipboard();
    return result;
}

static MAC int hookset(uint64_t self, uint64_t sel, uint64_t value, uint64_t type) {
    (void)self;
    (void)sel;
    return istext(type) && puttext(value);
}

static MAC int hookwrite(uint64_t self, uint64_t sel, uint64_t objects) {
    (void)self;
    (void)sel;
    uint64_t first = objects ? objc_send(objects, "firstObject", 0, 0, 0, 0) : 0;
    return first &&
           (objc_send(first, "isKindOfClass:", objc_class("NSString"), 0, 0, 0) & 0xFF) && puttext(first);
}

int pastetext(uint64_t window) {
    uint64_t view = window ? objc_send(window, "firstResponder", 0, 0, 0, 0) : 0, focused = 0;
    if (!view) {
        return 0;
    }
    if (!((MacFunction3)find_mac_function(LIBRARY_OBJC, "_object_getInstanceVariable"))(
            view, (uint64_t)"_hasFocusedTextbox", (uint64_t)&focused) ||
        !(focused & 0xFF)) {
        return 0;
    }
    uint64_t board = objc_send(objc_class("NSPasteboard"), "generalPasteboard", 0, 0, 0, 0),
             type = objc_send(objc_class("NSString"), "stringWithUTF8String:", (uint64_t)"public.utf8-plain-text", 0,
                              0, 0),
             text = board ? objc_send(board, "stringForType:", type, 0, 0, 0) : 0;
    if (text) {
        objc_send(view, "insertText:replacementRange:", text, INT64_MAX, 0, 0);
    }
    return 1;
}

void installclip(void) {
    uint64_t board = objc_class("NSPasteboard"), inert = objc_class("NSInertPasteboard"),
             replace = find_mac_function(LIBRARY_OBJC, "_class_replaceMethod");
    if (!board || !inert ||
        !((MacFunction2)find_mac_function(LIBRARY_OBJC, "_class_getClassMethod"))(
            board, objc_selector("_setPasteboardDisabled:"))) {
        LOG_WARNING("clipboard: this macOS has no inert pasteboard, copy and paste stay off");
        return;
    }
    objc_send(board, "_setPasteboardDisabled:", 1, 0, 0, 0);
    ((MacFunction4)replace)(inert, objc_selector("stringForType:"), (uint64_t)hookstring, (uint64_t)"@@:@");
    ((MacFunction4)replace)(inert, objc_selector("setString:forType:"), (uint64_t)hookset,
                                   (uint64_t)"c@:@@");
    ((MacFunction4)replace)(inert, objc_selector("writeObjects:"), (uint64_t)hookwrite,
                                   (uint64_t)"c@:@");
}
