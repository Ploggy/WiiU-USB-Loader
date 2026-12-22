// WiiU USB Loader launcher (phase 5).
// Lists the games in usb:/wiiu/games (FAT32 USB drive, read with libfat over Mocha's raw USB access), shows their
// name and icon from meta/, and launches the chosen one:
//   1. empty sd:/wiiu/usbloader/cache, then copy its code/ folder to cache/<ID>/code; with an update/ folder,
//      update/code is merged over it into cache/<ID>/code-v<update version>
//   2. tell the Mocha fork (IPC 0xE0) to serve that code dir to the next host launch
//   3. write sd:/wiiu/usbloader/pending.txt for the WiiU USB Loader plugin (content + save redirection)
//   4. launch Daily Log as the host
// Needs: the Mocha fork in Aroma's setup modules and WiiUUSBLoader.wps loaded.
#include "forwarder_create.h"
#include "carousel.h"
#include "usb_disc.h"
#include "usb_partition.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <coreinit/ios.h>
#include <coreinit/memory.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <fat.h>
#include <mocha/mocha.h>
#include <padscore/kpad.h>
#include <sysapp/args.h>
#include <sysapp/launch.h>
#include <sysapp/title.h>
#include <vpad/input.h>
#include <whb/log.h>
#include <whb/log_udp.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define APP_VERSION "v0.7.2" // keep in step with the plugin and the release tag
#define USB_GAMES "usb:/wiiu/games"
#define SD_ROOT   "fs:/vol/external01/"
#define CACHE_DIR "wiiu/usbloader/cache" // relative to SD root (Mocha takes SD-relative paths)
#define PENDING   SD_ROOT "wiiu/usbloader/pending.txt"

#define SCREEN_W 1280
#define SCREEN_H 720

#define IPC_CUSTOM_USBLDR_SET_CODE_DIR 0xE0
typedef struct __attribute((packed)) {
    char codeDir[256];
    char rpxName[64];
} USBLDRCodeDirInfo;

// Sent after USBLDRCodeDirInfo: the game's cos.xml memory values, which the Mocha fork gives the host instead of the
// homebrew boost (Donkey Kong and Mario Kart 8 ran out of memory with the boost).
#define USBLDR_COS_MAGIC 0x434F5331 // "COS1"
typedef struct __attribute((packed)) {
    uint32_t magic;
    uint32_t max_size, avail_size, codegen_size, codegen_core, max_codesize, overlay_arena;
    uint32_t num_workarea_heap_blocks, num_codearea_heap_blocks;
    uint32_t default_stack_size[3], default_redzone_size[3], exception_stack_size[3];
    uint32_t sdk_version; // app.xml <sdk_version> (decimal)
} USBLDRCosValues;

#define LOG(FMT, ...) WHBLogPrintf("[usbloadiine] " FMT, ##__VA_ARGS__)

// ---------------------------------------------------------------- rendering

static SDL_Renderer *gRen;
static TTF_Font *gFontBig, *gFont, *gFontSmall;

static const SDL_Color WHITE = {255, 255, 255, 255};
static const SDL_Color GREY  = {150, 160, 175, 255};
static const SDL_Color DIM   = {95, 100, 110, 255};
static const SDL_Color RED   = {255, 110, 110, 255};
static const SDL_Color GREEN = {120, 220, 140, 255};

// Text textures are cached by (font, colour, string) so each frame doesn't re-render them.
typedef struct {
    TTF_Font *font;
    SDL_Color color;
    char text[256];
    SDL_Texture *tex;
    int w, h;
} TextCache;
static TextCache gCache[96];
static int gCacheCount;

static void clearTextCache(void) {
    for (int i = 0; i < gCacheCount; i++) SDL_DestroyTexture(gCache[i].tex);
    gCacheCount = 0;
}

static TextCache *textTex(TTF_Font *font, SDL_Color c, const char *text) {
    for (int i = 0; i < gCacheCount; i++) {
        TextCache *t = &gCache[i];
        if (t->font == font && t->color.r == c.r && t->color.g == c.g && t->color.b == c.b && strcmp(t->text, text) == 0)
            return t;
    }
    if (gCacheCount == (int) (sizeof gCache / sizeof gCache[0])) clearTextCache();
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, text[0] ? text : " ", c);
    if (!s) return NULL;
    TextCache *t = &gCache[gCacheCount];
    t->tex       = SDL_CreateTextureFromSurface(gRen, s);
    t->w         = s->w;
    t->h         = s->h;
    SDL_FreeSurface(s);
    if (!t->tex) return NULL;
    t->font  = font;
    t->color = c;
    snprintf(t->text, sizeof t->text, "%s", text);
    gCacheCount++;
    return t;
}

// align: 0 left, 1 centre, 2 right. Text wider than maxW (if > 0) is clipped.
static void drawText(TTF_Font *font, SDL_Color c, int x, int y, int align, int maxW, const char *fmt, ...) {
    char buf[256];
    va_list va;
    va_start(va, fmt);
    vsnprintf(buf, sizeof buf, fmt, va);
    va_end(va);
    TextCache *t = textTex(font, c, buf);
    if (!t) return;
    int w = (maxW > 0 && t->w > maxW) ? maxW : t->w;
    if (align == 1) x -= w / 2;
    if (align == 2) x -= w;
    SDL_Rect src = {0, 0, w, t->h}, dst = {x, y, w, t->h};
    SDL_RenderCopy(gRen, t->tex, &src, &dst);
}

static void fillRect(int x, int y, int w, int h, Uint8 r, Uint8 g, Uint8 b) {
    SDL_SetRenderDrawColor(gRen, r, g, b, 255);
    SDL_Rect rc = {x, y, w, h};
    SDL_RenderFillRect(gRen, &rc);
}

// ---- button icons for the hint bar, drawn from shapes

// A circle, or a pill when cx0 and cx1 differ, with a soft one-pixel edge so it doesn't look jagged
static void fillStadium(float cx0, float cx1, float cy, float r, SDL_Color c) {
    enum { N = 24, P = 2 * (N + 1) };
    SDL_Vertex v[1 + 2 * P];
    int idx[P * 9];
    int n = 0;
    SDL_Color clear = c;
    clear.a = 0;
    v[0] = (SDL_Vertex){{(cx0 + cx1) / 2, cy}, c, {0, 0}};
    for (int i = 0; i < P; i++) {
        int k    = i % (N + 1);
        float a  = (i <= N ? -1.5707963f : 1.5707963f) + 3.1415927f * k / N;
        float cx = i <= N ? cx1 : cx0, co = cosf(a), si = sinf(a);
        v[1 + i]     = (SDL_Vertex){{cx + (r - 0.7f) * co, cy + (r - 0.7f) * si}, c, {0, 0}};
        v[1 + P + i] = (SDL_Vertex){{cx + (r + 0.7f) * co, cy + (r + 0.7f) * si}, clear, {0, 0}};
    }
    for (int i = 0; i < P; i++) {
        int j = (i + 1) % P, in0 = 1 + i, in1 = 1 + j, out0 = 1 + P + i, out1 = 1 + P + j;
        int q[] = {0, in0, in1, in0, out0, in1, in1, out0, out1};
        for (int k = 0; k < 9; k++) idx[n++] = q[k];
    }
    SDL_BlendMode old;
    SDL_GetRenderDrawBlendMode(gRen, &old);
    SDL_SetRenderDrawBlendMode(gRen, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(gRen, NULL, v, 1 + 2 * P, idx, n);
    SDL_SetRenderDrawBlendMode(gRen, old);
}

static void fillCircle(float cx, float cy, float r, SDL_Color c) { fillStadium(cx, cx, cy, r, c); }

static void fillTriangle(SDL_FPoint a, SDL_FPoint b, SDL_FPoint c, SDL_Color col) {
    SDL_Vertex v[3] = {{a, col, {0, 0}}, {b, col, {0, 0}}, {c, col, {0, 0}}};
    SDL_RenderGeometry(gRen, NULL, v, 3, NULL, 0);
}

static void rect(int x, int y, int w, int h, SDL_Color c) { fillRect(x, y, w, h, c.r, c.g, c.b); }

// Draws the icon named between { } at x, centred on cy. Returns its width.
static int drawIcon(const char *name, int x, int cy) {
    const SDL_Color face = {222, 228, 238, 255}, ink = {30, 38, 52, 255};
    if (!strcmp(name, "-") || !strcmp(name, "+")) {
        fillStadium(x + 11, x + 29, cy, 11, face);
        rect(x + 13, cy - 2, 14, 4, ink);
        if (name[0] == '+') rect(x + 18, cy - 7, 4, 14, ink);
        return 40;
    }
    if (!strcmp(name, "HOME")) {
        fillCircle(x + 15, cy, 15, face);
        fillTriangle((SDL_FPoint){x + 15, cy - 10}, (SDL_FPoint){x + 5, cy}, (SDL_FPoint){x + 25, cy}, ink);
        rect(x + 9, cy, 12, 9, ink);
        rect(x + 13, cy + 3, 4, 6, face);
        return 30;
    }
    if (!strcmp(name, "DPAD") || !strcmp(name, "LR")) {
        SDL_Color on = face, off = {95, 100, 110, 255};
        rect(x + 10, cy - 15, 10, 30, name[0] == 'D' ? on : off);
        rect(x, cy - 5, 30, 10, on);
        return 30;
    }
    char letter[2] = {name[0], 0}; // A, B, X or Y
    fillCircle(x + 15, cy, 15, face);
    drawText(gFontSmall, ink, x + 15, cy - TTF_FontHeight(gFontSmall) / 2, 1, 0, "%s", letter);
    return 30;
}

// Hint text with icons: "{A} Start    {-} Change view". Names: A B X Y + - HOME DPAD LR
static void drawHint(const char *hint) {
    int x = 40, cy = SCREEN_H - 28;
    while (*hint) {
        if (*hint == '{') {
            char name[8] = {0};
            const char *end = strchr(hint, '}');
            if (end && end - hint - 1 < (int) sizeof name) {
                memcpy(name, hint + 1, end - hint - 1);
                x += drawIcon(name, x, cy) + 10;
                hint = end + 1;
                continue;
            }
        }
        char part[128];
        size_t n = strcspn(hint + 1, "{") + 1;
        if (n >= sizeof part) n = sizeof part - 1;
        memcpy(part, hint, n);
        part[n] = 0;
        drawText(gFontSmall, GREY, x, SCREEN_H - 44, 0, 0, "%s", part);
        int w = 0;
        TTF_SizeUTF8(gFontSmall, part, &w, NULL);
        x += w;
        hint += n;
    }
}

static void drawFrame(const char *hint) {
    fillRect(0, 0, SCREEN_W, SCREEN_H, 18, 22, 30);
    fillRect(0, 0, SCREEN_W, 80, 30, 38, 52);
    drawText(gFontBig, WHITE, 40, 16, 0, 0, "WiiU USB Loader");
    drawText(gFontSmall, GREY, SCREEN_W - 40, 30, 2, 0, "games from usb:/wiiu/games  -  " APP_VERSION);
    fillRect(0, SCREEN_H - 56, SCREEN_W, 56, 30, 38, 52);
    if (hint) drawHint(hint);
}

// ---------------------------------------------------------------- input (VPAD + Wii Remote/Pro/Classic via KPAD)

enum { BTN_UP = 1, BTN_DOWN = 2, BTN_LEFT = 4, BTN_RIGHT = 8, BTN_A = 16, BTN_B = 32, BTN_PLUS = 64, BTN_MINUS = 1 << 13, BTN_Y = 1 << 12 };

static uint32_t gHeld, gPressed;
static int gTouching, gTouchX, gTouchY; // GamePad touchscreen, in 1280x720
static int gRepeatTimer;

static void pollInput(void) {
    static uint32_t vpadHeld;
    uint32_t held = 0;
    VPADStatus v;
    VPADReadError verr;
    if (VPADRead(VPAD_CHAN_0, &v, 1, &verr) > 0 && verr == VPAD_READ_SUCCESS) {
        vpadHeld = 0;
        if (v.hold & VPAD_BUTTON_UP) vpadHeld |= BTN_UP;
        if (v.hold & VPAD_BUTTON_DOWN) vpadHeld |= BTN_DOWN;
        if (v.hold & VPAD_BUTTON_LEFT) vpadHeld |= BTN_LEFT;
        if (v.hold & VPAD_BUTTON_RIGHT) vpadHeld |= BTN_RIGHT;
        if (v.hold & VPAD_BUTTON_A) vpadHeld |= BTN_A;
        VPADTouchData tp;
        VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_1280X720, &tp, &v.tpNormal);
        if (!tp.touched) gTouching = 0;
        else if (tp.validity == VPAD_VALID) { gTouching = 1; gTouchX = tp.x; gTouchY = tp.y; }
        if (v.hold & VPAD_BUTTON_B) vpadHeld |= BTN_B;
        if (v.hold & VPAD_BUTTON_PLUS) vpadHeld |= BTN_PLUS;
        if (v.hold & VPAD_BUTTON_Y) vpadHeld |= BTN_Y;
            if (v.hold & VPAD_BUTTON_MINUS) vpadHeld |= BTN_MINUS;
        if (v.leftStick.x < -0.6f) vpadHeld |= BTN_LEFT;
        if (v.leftStick.x > 0.6f) vpadHeld |= BTN_RIGHT;
        if (v.leftStick.y > 0.6f) vpadHeld |= BTN_UP;
        if (v.leftStick.y < -0.6f) vpadHeld |= BTN_DOWN;
    } else if (verr == VPAD_READ_INVALID_CONTROLLER) {
        vpadHeld = 0;
    }
    held |= vpadHeld;

    for (int ch = 0; ch < 4; ch++) {
        KPADStatus k;
        KPADError kerr;
        memset(&k, 0, sizeof k);
        if (KPADReadEx((KPADChan) ch, &k, 1, &kerr) <= 0 || kerr != KPAD_ERROR_OK) continue;
        if (k.extensionType == WPAD_EXT_PRO_CONTROLLER) {
            uint32_t h = k.pro.hold;
            if (h & WPAD_PRO_BUTTON_UP) held |= BTN_UP;
            if (h & WPAD_PRO_BUTTON_DOWN) held |= BTN_DOWN;
            if (h & WPAD_PRO_BUTTON_LEFT) held |= BTN_LEFT;
            if (h & WPAD_PRO_STICK_L_EMULATION_LEFT) held |= BTN_LEFT;
            if (h & WPAD_PRO_BUTTON_RIGHT) held |= BTN_RIGHT;
            if (h & WPAD_PRO_STICK_L_EMULATION_RIGHT) held |= BTN_RIGHT;
            if (h & WPAD_PRO_BUTTON_A) held |= BTN_A;
            if (h & WPAD_PRO_BUTTON_B) held |= BTN_B;
            if (h & WPAD_PRO_BUTTON_PLUS) held |= BTN_PLUS;
            if (h & WPAD_PRO_BUTTON_Y) held |= BTN_Y;
            if (h & WPAD_PRO_BUTTON_MINUS) held |= BTN_MINUS;
        } else {
            uint32_t h = k.hold;
            if (h & WPAD_BUTTON_UP) held |= BTN_UP;
            if (h & WPAD_BUTTON_DOWN) held |= BTN_DOWN;
            if (h & WPAD_BUTTON_LEFT) held |= BTN_LEFT;
            if (h & WPAD_BUTTON_RIGHT) held |= BTN_RIGHT;
            if (h & WPAD_BUTTON_A) held |= BTN_A;
            if (h & WPAD_BUTTON_B) held |= BTN_B;
            if (h & WPAD_BUTTON_PLUS) held |= BTN_PLUS;
            if (h & WPAD_BUTTON_1) held |= BTN_Y;
            if (h & WPAD_BUTTON_MINUS) held |= BTN_MINUS;
            if (k.extensionType == WPAD_EXT_CLASSIC || k.extensionType == WPAD_EXT_MPLUS_CLASSIC) {
                uint32_t c = k.classic.hold;
                if (c & WPAD_CLASSIC_BUTTON_UP) held |= BTN_UP;
                if (c & (WPAD_CLASSIC_BUTTON_LEFT | WPAD_CLASSIC_STICK_L_EMULATION_LEFT)) held |= BTN_LEFT;
                if (c & (WPAD_CLASSIC_BUTTON_RIGHT | WPAD_CLASSIC_STICK_L_EMULATION_RIGHT)) held |= BTN_RIGHT;
                if (c & WPAD_CLASSIC_BUTTON_DOWN) held |= BTN_DOWN;
                if (c & WPAD_CLASSIC_BUTTON_A) held |= BTN_A;
                if (c & WPAD_CLASSIC_BUTTON_B) held |= BTN_B;
                if (c & WPAD_CLASSIC_BUTTON_PLUS) held |= BTN_PLUS;
                if (c & WPAD_CLASSIC_BUTTON_Y) held |= BTN_Y;
            if (c & WPAD_CLASSIC_BUTTON_MINUS) held |= BTN_MINUS;
            }
        }
    }

    gPressed = held & ~gHeld;
    // Held up/down repeats after 0.4 s, every 0.1 s (at 60 fps).
    if (held & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) {
        if (gPressed & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT)) gRepeatTimer = 24;
        else if (--gRepeatTimer <= 0) { gPressed |= held & (BTN_UP | BTN_DOWN | BTN_LEFT | BTN_RIGHT); gRepeatTimer = 6; }
    }
    gHeld = held;
}

// ---------------------------------------------------------------- small helpers

static int mkdirs(const char *path) { // mkdir -p, for paths under SD_ROOT
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + strlen(SD_ROOT); *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    return (mkdir(tmp, 0777) == 0 || errno == EEXIST) ? 0 : -1;
}

// rm -rf, for our own folders on the SD card. Returns the number of files removed.
static int rmTree(const char *path) {
    int n  = 0;
    DIR *d = opendir(path);
    if (!d) return 0;
    struct dirent *e;
    char sub[768];
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
        if (e->d_type == DT_DIR) {
            n += rmTree(sub);
            rmdir(sub);
        } else if (remove(sub) == 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

static int isDir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// Reads a whole (small) file into a NUL-terminated heap buffer.
static char *readFile(const char *path, size_t maxSize, size_t *outSize) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || (size_t) size > maxSize) { fclose(f); return NULL; }
    char *buf = malloc(size + 1);
    if (buf && fread(buf, 1, size, f) != (size_t) size) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) buf[size] = 0;
    if (buf && outSize) *outSize = size;
    return buf;
}

// Text of the first <tag ...>text</tag> in an XML buffer, with whitespace runs collapsed and basic entities decoded.
static int xmlValue(const char *xml, const char *tag, char *out, size_t outSize) {
    char open[64], close[64];
    snprintf(open, sizeof open, "<%s", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char *a = xml;
    while ((a = strstr(a, open)) && a[strlen(open)] != '>' && a[strlen(open)] != ' ') a++;
    if (!a) return 0;
    a = strchr(a, '>');
    const char *b = a ? strstr(a, close) : NULL;
    if (!b) return 0;
    a++;
    size_t n = 0;
    int space = 0;
    while (a < b && n + 1 < outSize) {
        char ch = *a;
        if (ch == '&') {
            const char *ents[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
            int hit = 0;
            for (unsigned i = 0; i < 5; i++) {
                size_t l = strlen(ents[i][0]);
                if ((size_t) (b - a) >= l && strncmp(a, ents[i][0], l) == 0) { ch = ents[i][1][0]; a += l - 1; hit = 1; break; }
            }
            (void) hit;
        }
        a++;
        if (isspace((unsigned char) ch)) { space = n > 0; continue; }
        if (space) { out[n++] = ' '; space = 0; if (n + 1 >= outSize) break; }
        out[n++] = ch;
    }
    out[n] = 0;
    return n > 0;
}

// ---------------------------------------------------------------- TGA icons (meta/iconTex.tga: 128x128, 24/32 bpp)

static SDL_Texture *loadTga(const char *path) {
    size_t size = 0;
    unsigned char *d = (unsigned char *) readFile(path, 512 * 1024, &size);
    if (!d || size < 18) { free(d); return NULL; }
    int idLen = d[0], type = d[2], w = d[12] | d[13] << 8, h = d[14] | d[15] << 8, bpp = d[16], desc = d[17];
    if ((type != 2 && type != 10) || (bpp != 24 && bpp != 32) || w <= 0 || h <= 0 || w > 512 || h > 512) { free(d); return NULL; }
    int px         = bpp / 8;
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s) { free(d); return NULL; }
    const unsigned char *p = d + 18 + idLen, *end = d + size;
    int topDown            = (desc & 0x20) != 0;
    int i = 0, total = w * h;
    while (i < total && p < end) {
        int count = 1, raw = 1;
        if (type == 10) {
            count = (*p & 0x7F) + 1;
            raw   = !(*p & 0x80);
            p++;
        }
        for (int k = 0; k < count && i < total; k++, i++) {
            if (p + px > end) break;
            int y         = topDown ? i / w : h - 1 - i / w;
            Uint8 *dst    = (Uint8 *) s->pixels + y * s->pitch + (i % w) * 4;
            dst[0]        = p[2];
            dst[1]        = p[1];
            dst[2]        = p[0];
            dst[3]        = px == 4 ? p[3] : 255;
            if (raw || k == count - 1) p += px; // RLE packets reuse one pixel
        }
    }
    free(d);
    SDL_Texture *t = SDL_CreateTextureFromSurface(gRen, s);
    SDL_FreeSurface(s);
    return t;
}

// ---------------------------------------------------------------- game list

typedef struct {
    char folder[256]; // folder name in usb:/wiiu/games
    char id[32];      // "[AKBE01]" in the folder name, or the title id
    char id6[8];      // GameTDB ID, from meta.xml
    char name[256];   // meta.xml longname_en, or the folder name
    char problem[128];// why it can't be launched (empty if fine)
    int hasUpdate;    // update/ (0005000E title) present and matching: its code and content are used
    char updVer[16];  // update title_version, decimal (update/code/app.xml, else update/meta/meta.xml)
    int hasDlc;       // dlc/ (0005000C title) present and matching: the plugin serves it to the game's DLC calls
    char dlcTid[20], dlcVer[16], dlcGroup[12];
    SDL_Texture *icon;
} Game;

static Game *gGames;
static int gGameCount;

static void gameIdFromFolder(const char *folder, char *out, size_t outSize) {
    const char *a = strrchr(folder, '['), *b = a ? strchr(a, ']') : NULL;
    if (a && b && b - a - 1 > 0 && (size_t) (b - a - 1) < outSize) {
        memcpy(out, a + 1, b - a - 1);
        out[b - a - 1] = 0;
    } else {
        out[0] = 0;
    }
}

// update/ and dlc/ must be this game's update (0005000E) and DLC (0005000C) titles: a wrong one would mix
// mismatched code and content. Title id and version come from code/app.xml first: it comes with that title's own
// files, while a dump's meta/ can be a copy of the base game's (MK8's update/meta was).
// Returns 1 if usable; *tidOut / *verOut (decimal) / *groupOut (8 hex digits) are filled in.
static int checkAddon(Game *g, const char *baseTid, const char *sub, const char *needDir, const char *prefix, const char *kind,
                      char *tidOut, size_t tidSize, char *verOut, size_t verSize, char *groupOut, size_t groupSize) {
    char path[512], v[64];
    snprintf(path, sizeof path, USB_GAMES "/%s/%s/%s", g->folder, sub, needDir);
    if (!isDir(path)) { snprintf(g->problem, sizeof g->problem, "%s/ has no %s/ folder", sub, needDir); return 0; }
    snprintf(path, sizeof path, USB_GAMES "/%s/%s/code/app.xml", g->folder, sub);
    char *xml = readFile(path, 64 * 1024, NULL);
    if (!xml) {
        snprintf(path, sizeof path, USB_GAMES "/%s/%s/meta/meta.xml", g->folder, sub);
        xml = readFile(path, 256 * 1024, NULL);
    }
    if (!xml) { snprintf(g->problem, sizeof g->problem, "%s/ has no code/app.xml or meta/meta.xml", sub); return 0; }
    int ok = xmlValue(xml, "title_id", v, sizeof v), usable = 0;
    if (!ok || strlen(v) != 16 || strncasecmp(v, prefix, 8) != 0) {
        snprintf(g->problem, sizeof g->problem, "%s/ isn't %s (title id %s)", sub, kind, ok ? v : "missing");
    } else if (strlen(baseTid) == 16 && strcasecmp(v + 8, baseTid + 8) != 0) {
        snprintf(g->problem, sizeof g->problem, "%s/ is for another game (%s)", sub, v);
    } else {
        usable = 1;
        snprintf(tidOut, tidSize, "%s", v);
        // app.xml has title_version as hexBinary ("00000040"), meta.xml as a decimal number ("64").
        int fromApp = strstr(path, "/code/app.xml") != NULL;
        if (xmlValue(xml, "title_version", v, sizeof v)) snprintf(verOut, verSize, "%lu", strtoul(v, NULL, fromApp ? 16 : 10));
        else snprintf(verOut, verSize, "0");
        if (groupOut) {
            if (xmlValue(xml, "group_id", v, sizeof v)) snprintf(groupOut, groupSize, "%08lX", strtoul(v, NULL, 16));
            else snprintf(groupOut, groupSize, "%08lX", strtoul(tidOut + 8, NULL, 16) >> 8 & 0xFFFF);
        }
    }
    free(xml);
    return usable;
}

static void checkUpdate(Game *g, const char *baseTid) {
    char tid[32];
    g->hasUpdate = checkAddon(g, baseTid, "update", "code", "0005000E", "an update", tid, sizeof tid, g->updVer, sizeof g->updVer, NULL, 0);
}

static void checkDlc(Game *g, const char *baseTid) {
    g->hasDlc = checkAddon(g, baseTid, "dlc", "content", "0005000C", "DLC", g->dlcTid, sizeof g->dlcTid, g->dlcVer, sizeof g->dlcVer,
                           g->dlcGroup, sizeof g->dlcGroup);
}

static int cmpGames(const void *a, const void *b) { return strcasecmp(((const Game *) a)->name, ((const Game *) b)->name); }

static void scanGames(void) {
    DIR *d = opendir(USB_GAMES);
    if (!d) return;
    struct dirent *e;
    int cap = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || e->d_type != DT_DIR) continue;
        if (gGameCount == cap) {
            cap = cap ? cap * 2 : 16;
            Game *g = realloc(gGames, cap * sizeof(Game));
            if (!g) break;
            gGames = g;
        }
        Game *g = &gGames[gGameCount++];
        memset(g, 0, sizeof *g);
        snprintf(g->folder, sizeof g->folder, "%s", e->d_name);
        snprintf(g->name, sizeof g->name, "%s", e->d_name);
        gameIdFromFolder(g->folder, g->id, sizeof g->id);

        char path[512], tid[32] = "";
        snprintf(path, sizeof path, USB_GAMES "/%s/meta/meta.xml", g->folder);
        char *xml = readFile(path, 256 * 1024, NULL);
        if (xml) {
            char v[256];
            if (xmlValue(xml, "longname_en", v, sizeof v)) snprintf(g->name, sizeof g->name, "%s", v);
            if (xmlValue(xml, "title_id", v, sizeof v)) {
                snprintf(tid, sizeof tid, "%s", v);
                if (!g->id[0]) snprintf(g->id, sizeof g->id, "%s", v);
            }
            char code[32], company[16];
            if (xmlValue(xml, "product_code", code, sizeof code) && xmlValue(xml, "company_code", company, sizeof company) &&
                strlen(code) >= 4 && strlen(company) >= 2)
                snprintf(g->id6, sizeof g->id6, "%.4s%.2s", code + strlen(code) - 4, company + strlen(company) - 2);
            free(xml);
        }
        if (!g->id[0]) snprintf(g->id, sizeof g->id, "game%d", gGameCount);

        snprintf(path, sizeof path, USB_GAMES "/%s/code", g->folder);
        if (!isDir(path)) snprintf(g->problem, sizeof g->problem, "no code/ folder");
        snprintf(path, sizeof path, USB_GAMES "/%s/content", g->folder);
        if (!g->problem[0] && !isDir(path)) snprintf(g->problem, sizeof g->problem, "no content/ folder");
        snprintf(path, sizeof path, USB_GAMES "/%s/update", g->folder);
        if (!g->problem[0] && isDir(path)) checkUpdate(g, tid);
        snprintf(path, sizeof path, USB_GAMES "/%s/dlc", g->folder);
        if (!g->problem[0] && isDir(path)) checkDlc(g, tid);

        snprintf(path, sizeof path, USB_GAMES "/%s/meta/iconTex.tga", g->folder);
        g->icon = loadTga(path);
    }
    closedir(d);
    if (gGameCount > 1) qsort(gGames, gGameCount, sizeof(Game), cmpGames);
}

// ---------------------------------------------------------------- environment checks

static int gMochaOk, gUsbMounted, gPluginLoaded = -1; // -1: couldn't check

// The plugin loads at boot from Aroma's plugins folder. (Asking Aroma which plugins are loaded needs the
// homebrew_wupsbackend module, which this Aroma doesn't have: linking it made the launcher fail to load, 160-2203.)
static void checkPlugin(void) {
    struct stat st;
    gPluginLoaded = stat(SD_ROOT "wiiu/environments/aroma/plugins/WiiUUSBLoader.wps", &st) == 0;
}

static void unmountUsb(void) {
    if (!gUsbMounted) return;
    fatUnmount("usb");
    UsbLdr_usb_disc_interface.shutdown(); // fatUnmount doesn't release the USB handles
    gUsbMounted = 0;
}

// ---------------------------------------------------------------- launching

#define COS_UNSET 0xFFFFFFFFu // field not in the game's cos.xml: the host keeps its own value
static USBLDRCosValues gCos;

static uint32_t cosHex(const char *xml, const char *tag) {
    char v[32];
    if (!xmlValue(xml, tag, v, sizeof v)) return COS_UNSET;
    return (uint32_t) strtoul(v, NULL, 16);
}

static void parseCos(const char *xml) {
    gCos.magic                    = USBLDR_COS_MAGIC;
    gCos.max_size                 = cosHex(xml, "max_size");
    gCos.avail_size               = cosHex(xml, "avail_size");
    gCos.codegen_size             = cosHex(xml, "codegen_size");
    gCos.codegen_core             = cosHex(xml, "codegen_core");
    gCos.max_codesize             = cosHex(xml, "max_codesize");
    gCos.overlay_arena            = cosHex(xml, "overlay_arena");
    gCos.num_workarea_heap_blocks = cosHex(xml, "num_workarea_heap_blocks");
    gCos.num_codearea_heap_blocks = cosHex(xml, "num_codearea_heap_blocks");
    static const char *stack[3] = {"default_stack0_size", "default_stack1_size", "default_stack2_size"};
    static const char *red[3]   = {"default_redzone0_size", "default_redzone1_size", "default_redzone2_size"};
    static const char *exc[3]   = {"exception_stack0_size", "exception_stack1_size", "exception_stack2_size"};
    for (int i = 0; i < 3; i++) {
        gCos.default_stack_size[i]   = cosHex(xml, stack[i]);
        gCos.default_redzone_size[i] = cosHex(xml, red[i]);
        gCos.exception_stack_size[i] = cosHex(xml, exc[i]);
    }
    gCos.sdk_version = COS_UNSET; // set from app.xml by prepareCode
    LOG("cos: max_size %08lX codesize %08lX codegen %08lX/%08lX overlay %08lX", (unsigned long) gCos.max_size,
        (unsigned long) gCos.max_codesize, (unsigned long) gCos.codegen_size, (unsigned long) gCos.codegen_core,
        (unsigned long) gCos.overlay_arena);
}

static int sendCodeDir(const char *codeDir, const char *rpxName) {
    int fd = IOS_Open("/dev/mcp", (IOSOpenMode) 0);
    if (fd < 0) return fd;
    static uint32_t io[(sizeof(USBLDRCodeDirInfo) + sizeof(USBLDRCosValues) + 4 + 63) / 4] __attribute__((aligned(0x40))); // IOS: 64-byte aligned
    memset(io, 0, sizeof io);
    io[0]                   = IPC_CUSTOM_USBLDR_SET_CODE_DIR;
    USBLDRCodeDirInfo *info = (USBLDRCodeDirInfo *) &io[1];
    strncpy(info->codeDir, codeDir, sizeof info->codeDir - 1);
    strncpy(info->rpxName, rpxName, sizeof info->rpxName - 1);
    size_t len = sizeof(USBLDRCodeDirInfo) + 4;
    if (gCos.magic == USBLDR_COS_MAGIC && gCos.max_size != COS_UNSET) {
        memcpy((uint8_t *) info + sizeof(USBLDRCodeDirInfo), &gCos, sizeof gCos);
        len += sizeof gCos;
    }
    int res = IOS_Ioctl(fd, 100, io, len, io, 4);
    IOS_Close(fd);
    return res;
}

static char gError[2][256];
static int gNotice; // the message screen is reporting success

static int fail(const char *line1, const char *fmt, ...) {
    gNotice = 0;
    snprintf(gError[0], sizeof gError[0], "%s", line1);
    va_list va;
    va_start(va, fmt);
    vsnprintf(gError[1], sizeof gError[1], fmt, va);
    va_end(va);
    LOG("error: %s / %s", gError[0], gError[1]);
    return -1;
}

// path = update/code/<name> if the game has an update that contains it, else code/<name>.
static void codeFile(const Game *g, const char *srcBase, const char *srcUpd, const char *name, char *path, size_t size) {
    struct stat st;
    snprintf(path, size, "%s/%s", srcUpd, name);
    if (g->hasUpdate && stat(path, &st) == 0) return;
    snprintf(path, size, "%s/%s", srcBase, name);
}

static void drawProgress(const Game *g, const char *what, uint64_t done, uint64_t total) {
    drawFrame(NULL);
    if (g->icon) {
        SDL_Rect r = {SCREEN_W / 2 - 96, 150, 192, 192};
        SDL_RenderCopy(gRen, g->icon, NULL, &r);
    }
    drawText(gFont, WHITE, SCREEN_W / 2, 370, 1, 1100, "%s", g->name);
    drawText(gFontSmall, GREY, SCREEN_W / 2, 430, 1, 1100, "%s", what);
    int bw = 800, bx = (SCREEN_W - bw) / 2, by = 480;
    fillRect(bx, by, bw, 24, 45, 55, 72);
    if (total) fillRect(bx, by, (int) (bw * (double) done / (double) total), 24, 90, 170, 255);
    SDL_RenderPresent(gRen);
}

// Copies code/ to the SD card and reads cos.xml's argstr for the .rpx. The cache folder is emptied first on every
// launch, so only the game being started has code on the SD card (the files must stay while it runs: games load
// some .rpl files later, e.g. MK8's mvplayer-gui). With an update, update/code/ is merged over code/ (same file name:
// the update's wins).
static int prepareCode(const Game *g, char *rpx, size_t rpxSize, char *cacheRel, size_t cacheRelSize) {
    char srcBase[512], srcUpd[512], cacheAbs[512];
    snprintf(srcBase, sizeof srcBase, USB_GAMES "/%s/code", g->folder);
    snprintf(srcUpd, sizeof srcUpd, USB_GAMES "/%s/update/code", g->folder);
    if (g->hasUpdate) snprintf(cacheRel, cacheRelSize, CACHE_DIR "/%s/code-v%s", g->id, g->updVer);
    else snprintf(cacheRel, cacheRelSize, CACHE_DIR "/%s/code", g->id);
    snprintf(cacheAbs, sizeof cacheAbs, SD_ROOT "%s", cacheRel);
    int removed = rmTree(SD_ROOT CACHE_DIR);
    LOG("cache: removed %d old files", removed);
    if (mkdirs(cacheAbs) != 0) return fail("Can't create the code cache on the SD card", "%s (errno %d)", cacheAbs, errno);

    // cos.xml <argstr> names the main .rpx; fall back to the only/first .rpx in code/.
    // Its memory values go to the Mocha fork with the code dir.
    rpx[0] = 0;
    memset(&gCos, 0, sizeof gCos);
    char path[768];
    codeFile(g, srcBase, srcUpd, "cos.xml", path, sizeof path);
    char *cos = readFile(path, 256 * 1024, NULL);
    if (cos) {
        parseCos(cos);
        char arg[256];
        if (xmlValue(cos, "argstr", arg, sizeof arg)) {
            char *sp = strchr(arg, ' ');
            if (sp) *sp = 0;
            snprintf(rpx, rpxSize, "%s", arg);
        }
        free(cos);
    }
    // app.xml <sdk_version> (decimal): the host should report the game's SDK, not Daily Log's 20910. coreinit picks
    // per-SDK behaviour from it, e.g. whether other threads are stopped when the game exits (Minecraft, SDK 21213,
    // crashed in its server thread on every exit).
    codeFile(g, srcBase, srcUpd, "app.xml", path, sizeof path);
    char *app = gCos.magic == USBLDR_COS_MAGIC ? readFile(path, 64 * 1024, NULL) : NULL;
    if (app) {
        char v[32];
        if (gCos.magic == USBLDR_COS_MAGIC && xmlValue(app, "sdk_version", v, sizeof v)) {
            gCos.sdk_version = (uint32_t) strtoul(v, NULL, 10);
            LOG("app.xml sdk_version %lu", (unsigned long) gCos.sdk_version);
        }
        free(app);
    }

    // Collect the file list and total size first, for the progress bar.
    // Base code/ first, then update/code/: an update file replaces the base file of the same name.
    typedef struct { char name[256]; uint64_t size; const char *dir; } Entry;
    Entry *list = NULL;
    int n = 0, cap = 0, nUpd = 0;
    uint64_t total = 0;
    char firstRpx[64] = "";
    const char *dirs[2] = {srcBase, srcUpd};
    for (int pass = 0; pass < (g->hasUpdate ? 2 : 1); pass++) {
        DIR *d = opendir(dirs[pass]);
        if (!d) { free(list); return fail("Can't open the game's code/ folder", "%s (errno %d)", dirs[pass], errno); }
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.' || e->d_type == DT_DIR) continue;
            int i = 0;
            while (i < n && strcasecmp(list[i].name, e->d_name) != 0) i++;
            if (i == n) {
                if (n == cap) {
                    cap       = cap ? cap * 2 : 32;
                    Entry *nl = realloc(list, cap * sizeof(Entry));
                    if (!nl) break;
                    list = nl;
                }
                n++;
            } else {
                total -= list[i].size;
            }
            snprintf(list[i].name, sizeof list[i].name, "%s", e->d_name);
            list[i].dir = dirs[pass];
            snprintf(path, sizeof path, "%s/%s", dirs[pass], e->d_name);
            struct stat st;
            list[i].size = stat(path, &st) == 0 ? (uint64_t) st.st_size : 0;
            total += list[i].size;
            nUpd += pass;
        }
        closedir(d);
    }
    for (int i = 0; i < n && !firstRpx[0]; i++) {
        size_t l = strlen(list[i].name);
        if (l > 4 && strcasecmp(list[i].name + l - 4, ".rpx") == 0) snprintf(firstRpx, sizeof firstRpx, "%s", list[i].name);
    }

    if (!rpx[0]) snprintf(rpx, rpxSize, "%s", firstRpx);
    int found = 0;
    for (int i = 0; i < n; i++) found |= strcasecmp(list[i].name, rpx) == 0;
    if (!rpx[0] || !found) { free(list); return fail("No main .rpx in the game's code/ folder", "cos.xml names \"%s\"", rpx); }

    size_t bufSize = 1024 * 1024;
    void *buf      = memalign(0x40, bufSize);
    if (!buf) { free(list); return fail("Out of memory", "copy buffer"); }
    uint64_t done = 0;
    int copied = 0, ret = 0;
    OSTime t0 = OSGetTime();
    for (int i = 0; i < n && ret == 0; i++) {
        char src[768], dst[768];
        snprintf(src, sizeof src, "%s/%s", list[i].dir, list[i].name);
        snprintf(dst, sizeof dst, "%s/%s", cacheAbs, list[i].name);
        struct stat ds;
        if (stat(dst, &ds) == 0 && (uint64_t) ds.st_size == list[i].size) { done += list[i].size; continue; }
        FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
        if (!in || !out) {
            ret = fail("Can't copy the game's code to the SD card", "%s (errno %d)", list[i].name, errno);
        } else {
            size_t r;
            while ((r = fread(buf, 1, bufSize, in)) > 0) {
                if (fwrite(buf, 1, r, out) != r) { ret = fail("Writing to the SD card failed", "%s (errno %d) - is it full?", list[i].name, errno); break; }
                done += r;
                drawProgress(g, "Copying game code to the SD card...", done, total);
            }
            if (ret == 0 && ferror(in)) ret = fail("Reading from the USB drive failed", "%s (errno %d)", list[i].name, errno);
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0 && ret == 0) ret = fail("Writing to the SD card failed", "%s (errno %d)", list[i].name, errno);
        if (ret != 0) remove(dst); // don't leave a partial file that could pass the size check later
        copied++;
    }
    free(buf);
    free(list);
    LOG("code/: %d files (%d from update v%s), %d copied, %llu ms, rpx %s", n, nUpd, g->hasUpdate ? g->updVer : "-", copied, (unsigned long long) OSTicksToMilliseconds(OSGetTime() - t0), rpx);
    return ret;
}

static int launchGame(const Game *g) {
    if (g->problem[0]) return fail("This game folder is incomplete", "%s", g->problem);
    if (!gMochaOk) return fail("Mocha isn't running", "WiiU USB Loader needs Aroma with the WiiU USB Loader Mocha build.");
    if (gPluginLoaded == 0)
        return fail("The WiiU USB Loader plugin isn't installed", "Put WiiUUSBLoader.wps in sd:/wiiu/environments/aroma/plugins and restart the console.");
    uint64_t host = _SYSGetSystemApplicationTitleId(SYSTEM_APP_ID_DAILY_LOG);
    if (!SYSCheckTitleExists(host)) return fail("Daily Log isn't installed", "It's used as the host app for USB games.");

    char rpx[64], cacheRel[256];
    drawProgress(g, "Checking cached game code...", 0, 0);
    if (prepareCode(g, rpx, sizeof rpx, cacheRel, sizeof cacheRel) != 0) return -1;
    drawProgress(g, "Starting...", 1, 1);

    FILE *pf = fopen(PENDING, "w");
    if (!pf) return fail("Can't write to the SD card", "pending.txt (errno %d)", errno);
    // Line 3, options for the plugin: "update" (merge update/content), "dlc=<title id>,<version>,<group id>".
    fprintf(pf, "%s\n%s\n%s", g->folder, g->id, g->hasUpdate ? "update" : "");
    if (g->hasDlc) fprintf(pf, "%sdlc=%s,%s,%s", g->hasUpdate ? " " : "", g->dlcTid, g->dlcVer, g->dlcGroup);
    fprintf(pf, "\n");
    if (g->hasDlc) LOG("DLC %s v%s group %s", g->dlcTid, g->dlcVer, g->dlcGroup);
    fclose(pf);

    int ires = sendCodeDir(cacheRel, rpx);
    if (ires != 0) {
        remove(PENDING);
        return fail("The Mocha build doesn't support WiiU USB Loader", "Install the WiiU USB Loader Mocha build (IOS_Ioctl %d).", ires);
    }
    LOG("launching %s (%s), rpx %s from sd:/%s, host %016llX", g->name, g->id, rpx, cacheRel, (unsigned long long) host);
    unmountUsb(); // the plugin mounts the drive again in the game's process
    _SYSLaunchTitleWithStdArgsInNoSplash(host, NULL);
    return 0;
}

// ---------------------------------------------------------------- touch and settings

// Swipe to scroll, tap a side case to move to it, tap the middle case to start it
static void carouselTouch(int *sel) {
    static int was, startX, startY, stepX, dragged;
    if (gTouching) {
        if (!was) { startX = stepX = gTouchX; startY = gTouchY; dragged = 0; }
        if (abs(gTouchX - startX) > 30 || abs(gTouchY - startY) > 30) dragged = 1;
        while (gTouchX - stepX > 110) { stepX += 110; if (*sel > 0) (*sel)--; }
        while (stepX - gTouchX > 110) { stepX -= 110; if (*sel < gGameCount - 1) (*sel)++; }
    } else if (was && !dragged && startY > 90 && startY < 590) {
        if (startX < 470) { if (*sel > 0) (*sel)--; }
        else if (startX > 810) { if (*sel < gGameCount - 1) (*sel)++; }
        else gPressed |= BTN_A;
    }
    was = gTouching;
}

#define VIEW_FILE SD_ROOT "wiiu/usbloader/view.txt"

static int loadView(void) {
    FILE *f = fopen(VIEW_FILE, "rb");
    if (!f) return 0;
    int c = fgetc(f);
    fclose(f);
    return c == '1';
}

static void saveView(int carousel) {
    mkdirs(SD_ROOT "wiiu/usbloader");
    FILE *f = fopen(VIEW_FILE, "wb");
    if (!f) return;
    fputc(carousel ? '1' : '0', f);
    fclose(f);
}

// ---------------------------------------------------------------- forwarders

static int makeForwarder(const Game *g) {
    if (g->problem[0]) return fail("This game folder is incomplete", "%s", g->problem);

    char name[101];
    size_t n = 0;
    const char *s = g->name;
    while (*s == '.' || *s == '_' || *s == ' ') s++; // the menu ignores such files
    for (; *s && n + 1 < sizeof name; s++) {
        unsigned char c = *s;
        name[n++] = (c < 0x20 || strchr("\\/:*?\"<>|", c)) ? '-' : c;
    }
    // Don't cut a UTF-8 character in half
    if (*s) while (n > 0 && ((unsigned char) *s & 0xC0) == 0x80) { n--; s--; }
    name[n] = 0;

    char target[512], metaDir[512], path[768], author[128] = "WiiU USB Loader";
    snprintf(target, sizeof target, SD_ROOT "wiiu/apps/%s - %s.wuhb", name, g->id);
    snprintf(metaDir, sizeof metaDir, USB_GAMES "/%s/meta", g->folder);
    snprintf(path, sizeof path, "%s/meta.xml", metaDir);
    char *xml = readFile(path, 256 * 1024, NULL);
    if (xml) {
        char v[128];
        if (xmlValue(xml, "publisher_en", v, sizeof v)) snprintf(author, sizeof author, "%s", v);
        free(xml);
    }
    mkdirs(SD_ROOT "wiiu/apps");
    if (forwarderCreate(target, g->folder, g->name, author, metaDir) != 0)
        return fail("Couldn't write the forwarder", "Check the SD card isn't full or locked.");
    fail("Added to the Wii U Menu", "Close the loader to see %s.", g->name);
    gNotice = 1;
    return 0;
}

// The folder name a forwarder asked for, or empty
static char gWanted[256];

static void readLaunchArg(SYSDeserializeArg *arg, void *args) {
    if (!_SYSDeserializeStandardArg(arg, (SYSStandardArgs *) args) && !strcmp(arg->argName, "sys:pack"))
        SYSDeserializeSysArgsFromBlock(arg->data, arg->size, readLaunchArg, args);
}

// The argument is the app's path, a zero, then "usbgame:<folder>"
static void readWantedGame(void) {
    SYSStandardArgs args;
    memset(&args, 0, sizeof args);
    SYSDeserializeSysArgs(readLaunchArg, &args);
    const char *data = (const char *) args.anchorData;
    size_t size      = args.anchorSize;
    if (!data || size > 0x1000) return;
    size_t start = strnlen(data, size) + 1;
    if (start + 8 >= size || strncmp(data + start, "usbgame:", 8)) return;
    start += 8;
    snprintf(gWanted, sizeof gWanted, "%.*s", (int) (size - start), data + start);
}

// ---------------------------------------------------------------- main

enum { SCREEN_LIST, SCREEN_ERROR, SCREEN_LAUNCHING };

int main(int argc, char **argv) {
    (void) argc;
    (void) argv;
    WHBLogUdpInit();
    SDL_Init(SDL_INIT_VIDEO);
    SDL_Window *win = SDL_CreateWindow("WiiU USB Loader", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, SCREEN_W, SCREEN_H, 0);
    gRen            = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_SetRenderDrawBlendMode(gRen, SDL_BLENDMODE_BLEND);
    TTF_Init();
    void *fontData   = NULL;
    uint32_t fontSize = 0;
    OSGetSharedData(OS_SHAREDDATATYPE_FONT_STANDARD, 0, &fontData, &fontSize);
    gFontBig   = TTF_OpenFontRW(SDL_RWFromConstMem(fontData, fontSize), 1, 44);
    gFont      = TTF_OpenFontRW(SDL_RWFromConstMem(fontData, fontSize), 1, 32);
    gFontSmall = TTF_OpenFontRW(SDL_RWFromConstMem(fontData, fontSize), 1, 24);
    VPADInit();
    KPADInit();
    WPADEnableURCC(1);

    // Startup: plugin check, Mocha, USB mount, game scan. Show something while the drive is read.
    drawFrame(NULL);
    drawText(gFont, GREY, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Reading the USB drive...");
    SDL_RenderPresent(gRen);

    int screen = SCREEN_LIST;
    checkPlugin();
    MochaUtilsStatus mres = Mocha_InitLibrary();
    gMochaOk              = mres == MOCHA_RESULT_SUCCESS;
    const DISC_INTERFACE *usb = &UsbLdr_usb_disc_interface;
    if (!gMochaOk) {
        fail("Mocha isn't running", "WiiU USB Loader needs Aroma with the WiiU USB Loader Mocha build (%s).", Mocha_GetStatusStr(mres));
        screen = SCREEN_ERROR;
    } else if (!usb->startup() || !usb->isInserted()) {
        fail("No USB drive found", "Connect a FAT32 (MBR) USB drive with games in /wiiu/games, then restart.");
        screen = SCREEN_ERROR;
    } else if (!usbMountFat("usb", usb, 8)) { // 256 KB cache: the app only lists folders
        usb->shutdown();
        fail("Can't read the USB drive", "It must be formatted FAT32 with an MBR partition table.");
        screen = SCREEN_ERROR;
    } else {
        gUsbMounted = 1;
        OSTime scanStart = OSGetTime();
        scanGames();
        LOG("%d games found in %lu ms (%lu-byte sectors), plugin loaded: %d", gGameCount,
            (unsigned long) OSTicksToMilliseconds(OSGetTime() - scanStart), (unsigned long) usbDiscSectorSize(), gPluginLoaded);
        if (!isDir(USB_GAMES)) {
            fail("No /wiiu/games folder on the USB drive", "Put each game in usb:/wiiu/games/<Name [ID]>/ with code, content and meta.");
            screen = SCREEN_ERROR;
        }
    }
    int fatalError = screen == SCREEN_ERROR; // startup errors can't be dismissed back to an empty list

    int sel = 0, top = 0;
    const int rowH = 112, listY = 100, rows = 5;
    int carousel = loadView();
    carouselInit(gGameCount);
    for (int i = 0; i < gGameCount; i++) carouselSetGame(i, gGames[i].id6, gGames[i].icon);
    // Started from a forwarder: go straight to its game
    readWantedGame();
    if (screen == SCREEN_LIST && gWanted[0]) {
        int i = 0;
        while (i < gGameCount && strcmp(gGames[i].folder, gWanted)) i++;
        if (i < gGameCount) {
            sel    = i;
            carouselStop();
            screen = launchGame(&gGames[i]) == 0 ? SCREEN_LAUNCHING : SCREEN_ERROR;
        } else {
            fail("Game not found", "%s isn't on this USB drive.", gWanted);
            screen = SCREEN_ERROR;
        }
    }

    int running = 1;
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
        }
        if (!running) break;
        pollInput();

        if (screen == SCREEN_LIST) {
            if (gGameCount) {
                if (!carousel && (gPressed & BTN_UP)) sel = (sel + gGameCount - 1) % gGameCount;
                if (!carousel && (gPressed & BTN_DOWN)) sel = (sel + 1) % gGameCount;
                int step = carousel ? 1 : rows;
                if (gPressed & BTN_LEFT) sel = sel - step < 0 ? 0 : sel - step;
                if (gPressed & BTN_RIGHT) sel = sel + step >= gGameCount ? gGameCount - 1 : sel + step;
            }
            if (sel < top) top = sel;
            if (sel >= top + rows) top = sel - rows + 1;

            if (gPressed & BTN_MINUS) {
                carousel = !carousel;
                saveView(carousel);
            }
            if (carousel && gGameCount) carouselTouch(&sel);
            if ((gPressed & BTN_A) && gGameCount) {
                carouselStop();
                if (launchGame(&gGames[sel]) == 0) screen = SCREEN_LAUNCHING;
                else screen = SCREEN_ERROR;
                continue;
            }

            if ((gPressed & BTN_Y) && gGameCount) {
                makeForwarder(&gGames[sel]);
                screen = SCREEN_ERROR; // shows either the error or the success notice
                continue;
            }

            if (carousel && gGameCount) {
                drawFrame("{LR} Choose    {A} Start    {Y} Add to Wii U Menu    {-} List view    {HOME} Exit");
                carouselDraw(gRen, sel);
                const Game *g = &gGames[sel];
                drawText(gFont, g->problem[0] ? DIM : WHITE, SCREEN_W / 2, 610, 1, 1180, "%s", g->name);
                if (!g->problem[0]) drawText(gFontSmall, DIM, SCREEN_W / 2, 650, 1, 1180, "ID: %s", g->id6);
                if (g->problem[0]) drawText(gFontSmall, RED, SCREEN_W / 2, 650, 1, 1180, "%s", g->problem);
                SDL_RenderPresent(gRen);
                continue;
            }

            drawFrame("{DPAD} Choose    {A} Start    {Y} Add to Wii U Menu    {-} Cover view    {HOME} Exit");
            if (gPluginLoaded == 0) drawText(gFontSmall, RED, SCREEN_W - 40, SCREEN_H - 44, 2, 0, "WiiU USB Loader plugin not installed");
            else if (gPluginLoaded == 1) drawText(gFontSmall, GREEN, SCREEN_W - 40, SCREEN_H - 44, 2, 0, "Plugin installed");
            if (!gGameCount) {
                drawText(gFont, WHITE, SCREEN_W / 2, 260, 1, 0, "No games found");
                drawText(gFontSmall, GREY, SCREEN_W / 2, 320, 1, 0, "Put each game in usb:/wiiu/games/<Name [ID]>/");
                drawText(gFontSmall, GREY, SCREEN_W / 2, 356, 1, 0, "with its code, content and meta folders.");
            }
            for (int i = top; i < gGameCount && i < top + rows; i++) {
                const Game *g = &gGames[i];
                int y         = listY + (i - top) * rowH;
                if (i == sel) fillRect(30, y, SCREEN_W - 60, rowH - 8, 45, 70, 115);
                if (g->icon) {
                    SDL_Rect r = {44, y + 4, 96, 96};
                    SDL_RenderCopy(gRen, g->icon, NULL, &r);
                } else {
                    fillRect(44, y + 4, 96, 96, 55, 62, 78);
                }
                drawText(gFont, g->problem[0] ? DIM : WHITE, 164, y + 14, 0, SCREEN_W - 260, "%s", g->name);
                if (g->problem[0]) drawText(gFontSmall, RED, 164, y + 60, 0, 0, "%s  -  %s", g->id, g->problem);
                else drawText(gFontSmall, GREY, 164, y + 60, 0, 0, "%s%s%s%s", g->id, g->hasUpdate ? "  -  update v" : "",
                              g->hasUpdate ? g->updVer : "", g->hasDlc ? "  -  DLC" : "");
            }
            if (gGameCount > rows) drawText(gFontSmall, GREY, SCREEN_W - 40, 100, 2, 0, "%d / %d", sel + 1, gGameCount);
        } else if (screen == SCREEN_ERROR) {
            if (!fatalError && (gPressed & (BTN_B | BTN_A))) { screen = SCREEN_LIST; continue; }
            drawFrame(fatalError ? "{HOME} Exit" : "{B} Back    {HOME} Exit");
            drawText(gFont, gNotice ? GREEN : RED, SCREEN_W / 2, 270, 1, 1180, "%s", gError[0]);
            drawText(gFontSmall, WHITE, SCREEN_W / 2, 340, 1, 1180, "%s", gError[1]);
        } else { // SCREEN_LAUNCHING: wait for the system to close this app
            drawFrame(NULL);
            drawText(gFont, WHITE, SCREEN_W / 2, SCREEN_H / 2 - 20, 1, 0, "Starting game...");
        }
        SDL_RenderPresent(gRen);
    }

    carouselStop();
    unmountUsb();
    if (gMochaOk) Mocha_DeInitLibrary();
    for (int i = 0; i < gGameCount; i++)
        if (gGames[i].icon) SDL_DestroyTexture(gGames[i].icon);
    free(gGames);
    clearTextCache();
    KPADShutdown();
    VPADShutdown();
    TTF_CloseFont(gFontSmall);
    TTF_CloseFont(gFont);
    TTF_CloseFont(gFontBig);
    TTF_Quit();
    SDL_DestroyRenderer(gRen);
    SDL_DestroyWindow(win);
    SDL_Quit();
    WHBLogUdpDeinit();
    return 0;
}
