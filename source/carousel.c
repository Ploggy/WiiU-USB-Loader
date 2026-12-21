#include "carousel.h"
#include <SDL2/SDL_image.h>
#include <curl/curl.h>
#include <whb/log.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

#define COVERS "fs:/vol/external01/wiiu/usbloader/covers"
#define NEAR 4    // cases drawn either side of the selection
#define KEEP 75   // covers kept loaded either side, so scrolling back doesn't reload them

typedef struct {
    char id[8];
    SDL_Texture *icon, *cover;
    SDL_Surface *ready; // decoded by the download thread, waiting to become a texture
    int front;          // the art is the front cover only
    SDL_atomic_t state; // 0 waiting, 1 decoded, 2 no art, 3 loaded
    int errors;         // failed attempts, used by the download thread only
} Case;

static Case *gCase;
static int gCount;
static SDL_atomic_t gSel, gQuit;
static SDL_Thread *gThread;

static void start(void);
void carouselInit(int count) {
    gCase  = calloc(count ? count : 1, sizeof(Case));
    gCount = gCase ? count : 0;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1"); // smooth scaling for textures made from now on
}

void carouselSetGame(int i, const char *id6, SDL_Texture *icon) {
    if (i >= gCount) return;
    snprintf(gCase[i].id, sizeof gCase[i].id, "%s", id6);
    gCase[i].icon = icon;
    if (i == gCount - 1) start();
}

static int quitting(void *p, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    return SDL_AtomicGet(&gQuit);
}

// Returns 0 on success, 1 if the server has no such file, -1 on any other failure
static int fetch(const char *url, const char *path) {
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    CURL *c = f ? curl_easy_init() : NULL;
    if (!c) { if (f) fclose(f); return -1; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "WiiU-USB-Loader");
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, quitting);
    CURLcode res = curl_easy_perform(c);
    long code    = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    int closed = fclose(f);
    if (res == CURLE_OK && !closed && !rename(tmp, path)) return 0;
    remove(tmp);
    return code == 404 ? 1 : -1;
}

static void ready(Case *g, SDL_Surface *img) {
    g->ready = img;
    g->front = img->w < img->h; // a full wrap is wider than it is tall
    SDL_AtomicSet(&g->state, 1);
}

// Decodes and shrinks an image once, and saves the result so later launches only have to read it
static int decode(Case *g, const char *path) {
    SDL_Surface *img = IMG_Load(path);
    if (!img) return 0;
    SDL_Surface *src = SDL_ConvertSurfaceFormat(img, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(img);
    if (!src) return 0;
    int maxW = src->w < src->h ? 512 : 1024;
    if (src->w > maxW) {
        SDL_Surface *out = SDL_CreateRGBSurfaceWithFormat(0, maxW, src->h * maxW / src->w, 32, SDL_PIXELFORMAT_RGBA32);
        if (out && !SDL_SoftStretchLinear(src, NULL, out, NULL)) { SDL_FreeSurface(src); src = out; }
        else SDL_FreeSurface(out);
    }
    SDL_Surface *small = SDL_ConvertSurfaceFormat(src, SDL_PIXELFORMAT_RGB24, 0);
    SDL_FreeSurface(src);
    if (!small) return 0;
    char bmp[200], tmp[210];
    snprintf(bmp, sizeof bmp, COVERS "/%s.bmp", g->id);
    snprintf(tmp, sizeof tmp, "%s.tmp", bmp);
    if (SDL_SaveBMP(small, tmp) || rename(tmp, bmp)) remove(tmp);
    ready(g, small);
    return 1;
}

static void getCover(Case *g) {
    char path[200], front[200], url[200], alt[8], four[8], alt4[8], none[200];
    struct stat st;
    snprintf(path, sizeof path, COVERS "/%s.bmp", g->id);
    SDL_Surface *saved = SDL_LoadBMP(path);
    if (saved) { ready(g, saved); return; }
    snprintf(four, sizeof four, "%.4s", g->id);
    // Art already on the card, including files added by hand under the 6 or 4 character ID
    const char *names[] = {g->id, four}, *ends[] = {"-hq", "-f2", ""};
    for (int n = 0; n < 2 && g->id[0]; n++)
        for (int e = 0; e < 3; e++) {
            snprintf(path, sizeof path, COVERS "/%s%s.jpg", names[n], ends[e]);
            if (!stat(path, &st) && decode(g, path)) return;
        }
    snprintf(none, sizeof none, COVERS "/%s.none", g->id);
    if (!stat(none, &st)) { SDL_AtomicSet(&g->state, 2); return; } // searched before, nothing there
    snprintf(path, sizeof path, COVERS "/%s-hq.jpg", g->id);
    snprintf(front, sizeof front, COVERS "/%s-f2.jpg", g->id);
    const char *region = "EN";
    switch (g->id[0] ? g->id[3] : 0) {
        case 'E': region = "US"; break;
        case 'J': region = "JA"; break;
        case 'D': region = "DE"; break;
        case 'F': region = "FR"; break;
        case 'S': region = "ES"; break;
        case 'I': region = "IT"; break;
    }
    // The same game's ID in the other main region, in case only that one has art
    snprintf(alt, sizeof alt, "%s", g->id);
    if (alt[0]) alt[3] = alt[3] == 'E' ? 'P' : 'E';
    snprintf(alt4, sizeof alt4, "%.4s", alt);
    // eShop games are listed under 4 characters
    const char *ids[] = {g->id, alt, four, alt4};
    const char *try[] = {region, "US", "EN", "JA", "FR", "DE", "ES", "IT", "AU"};
    const char *size[] = {"coverfullHQ", "coverfull", "coverHQ", "coverM", "cover"};
    for (int full = 1; full >= 0; full--)
        for (int n = 0; n < 4 && g->id[0]; n++)
            for (int i = 0; i < (n < 2 ? 9 : 3); i++)
                for (int k = full ? 0 : 2; k < (full ? 2 : 5); k++) {
                    if (SDL_AtomicGet(&gQuit)) return;
                    snprintf(url, sizeof url, "http://art.gametdb.com/wiiu/%s/%s/%s.jpg", size[k], try[i], ids[n]);
                    const char *file = full ? path : front;
                    int r = fetch(url, file);
                    if (r == 0) {
                        if (decode(g, file)) return;
                        WHBLogPrintf("[covers] couldn't decode %s", url);
                        remove(file);
                    } else if (r < 0) {
                        WHBLogPrintf("[covers] %s failed, attempt %d: %s", g->id, g->errors + 1, url);
                        if (++g->errors >= 3) SDL_AtomicSet(&g->state, 2);
                        SDL_Delay(500);
                        return;
                    }
                }
    WHBLogPrintf("[covers] no art found for '%s'", g->id);
    FILE *mark = g->id[0] ? fopen(none, "wb") : NULL;
    if (mark) fclose(mark);
    SDL_AtomicSet(&g->state, 2);
}

static int worker(void *unused);
static void start(void) {
    if (gThread) return;
    SDL_AtomicSet(&gQuit, 0);
    gThread = SDL_CreateThread(worker, "covers", NULL);
}

static int worker(void *unused) {
    mkdir("fs:/vol/external01/wiiu/usbloader", 0777);
    mkdir(COVERS, 0777);
    while (!SDL_AtomicGet(&gQuit)) {
        Case *next = NULL;
        int sel    = SDL_AtomicGet(&gSel);
        for (int d = 0; d <= KEEP && !next; d++)
            for (int s = -1; s <= 1 && !next; s += 2) {
                int i = sel + s * d;
                if (i >= 0 && i < gCount && !SDL_AtomicGet(&gCase[i].state)) next = &gCase[i];
            }
        if (next) getCover(next);
        else SDL_Delay(50);
    }
    return 0;
}

void carouselStop(void) {
    if (!gThread) return;
    SDL_AtomicSet(&gQuit, 1);
    SDL_WaitThread(gThread, NULL);
    gThread = NULL;
}

// One face from its top-left corner, r across and h down. round0/round1 round the left/right corners.
static void face(SDL_Renderer *ren, SDL_Texture *tex, float u0, float u1, const float o[3], const float r[3],
                 float h, float yaw, float cx, float cz, SDL_Color col, float round0, float round1) {
    enum { N = 8, M = 13 };
    static const float row[M + 1] = {0, .004f, .012f, .025f, .045f, .2f, .4f, .6f, .8f, .955f, .975f, .988f, .996f, 1};
    SDL_Vertex v[(N + 1) * (M + 1)];
    int idx[N * M * 6], n = 0;
    float c = cosf(yaw), s = sinf(yaw), w = hypotf(r[0], r[2]);
    for (int j = 0; j <= M; j++) {
        float b = row[j], dist = (b < 0.5f ? b : 1 - b) * h;
        float in0 = dist < round0 ? round0 - sqrtf(dist * (2 * round0 - dist)) : 0;
        float in1 = dist < round1 ? round1 - sqrtf(dist * (2 * round1 - dist)) : 0;
        for (int i = 0; i <= N; i++) {
            float a = (in0 + (w - in0 - in1) * i / N) / w;
            float x = o[0] + r[0] * a, y = o[1] - h * b, z = o[2] + r[2] * a;
            float X = x * c + z * s + cx, Z = -x * s + z * c + cz;
            SDL_Vertex *p  = &v[j * (N + 1) + i];
            p->position.x  = 2 * (640 + 1000 * X / Z); // drawn at twice the size, then shrunk
            p->position.y  = 2 * (350 - 1000 * y / Z);
            p->color       = col;
            p->tex_coord.x = u0 + (u1 - u0) * a;
            p->tex_coord.y = b;
        }
    }
    SDL_FPoint tl = v[0].position, tr = v[N].position, bl = v[M * (N + 1)].position;
    SDL_FPoint br = v[(M + 1) * (N + 1) - 1].position;
    if ((br.x - tl.x) * (bl.y - tr.y) - (br.y - tl.y) * (bl.x - tr.x) <= 0) return; // facing away
    for (int j = 0; j < M; j++)
        for (int i = 0; i < N; i++) {
            int a = j * (N + 1) + i, q[] = {a, a + 1, a + N + 1, a + 1, a + N + 2, a + N + 1};
            for (int k = 0; k < 6; k++) idx[n++] = q[k];
        }
    SDL_RenderGeometry(ren, tex, v, (N + 1) * (M + 1), idx, n);
}

// A band round the opening side, following the rounded corners of the front and back
static void rimBand(SDL_Renderer *ren, float W, float H, float R, float z0, float z1,
                    float yaw, float cx, float cz, SDL_Color col) {
    enum { K = 12, ROWS = 2 * K + 2 };
    SDL_Vertex v[ROWS * 2];
    int idx[(ROWS - 1) * 6], n = 0;
    float c = cosf(yaw), s = sinf(yaw);
    if (c * (W * c + cx) - s * (-W * s + cz) >= 0) return; // facing away
    for (int j = 0; j < ROWS; j++) {
        // evenly spaced angles round each corner, so the curve stays smooth
        int top     = j <= K;
        float a     = 1.5707963f * (top ? j : ROWS - 1 - j) / K;
        float x     = W - R + R * sinf(a);
        float y     = (top ? 1 : -1) * (H / 2 - R + R * cosf(a));
        for (int i = 0; i < 2; i++) {
            float z = i ? z1 : z0;
            float X = x * c + z * s + cx, Z = -x * s + z * c + cz;
            SDL_Vertex *p = &v[j * 2 + i];
            p->position.x = 2 * (640 + 1000 * X / Z);
            p->position.y = 2 * (350 - 1000 * y / Z);
            p->color      = col;
            p->tex_coord.x = p->tex_coord.y = 0;
        }
    }
    for (int j = 0; j < ROWS - 1; j++) {
        int a = j * 2, q[] = {a, a + 1, a + 2, a + 1, a + 3, a + 2};
        for (int k = 0; k < 6; k++) idx[n++] = q[k];
    }
    SDL_RenderGeometry(ren, NULL, v, ROWS * 2, idx, n);
}

// A translucent blue Wii U case with the paper sleeve set into it
static void drawCase(SDL_Renderer *ren, const Case *g, float yaw, float x, float z) {
    const float W = 0.36f, H = 1.02f, D = 0.038f, S = 0.025f, R = 0.035f, M = 0.012f;
    const float front[] = {-W, H / 2, -D}, fr[] = {2 * W, 0, 0};
    const float spine[] = {-W, H / 2, D}, sr[] = {0, 0, -2 * D};
    const float back[] = {W, H / 2, D}, br[] = {-2 * W, 0, 0};
    const float fa[] = {-W + M / 2, H / 2 - M, -D}, ar[] = {2 * W - M * 1.5f, 0, 0};
    const float ba[] = {W - M, H / 2 - M, D}, bar[] = {-2 * W + M * 1.5f, 0, 0};
    const float sa[] = {-W, H / 2 - M, D};
    SDL_Texture *full = g->cover && !g->front ? g->cover : NULL;
    SDL_Color lit = {255, 255, 255, 255}, side = {200, 200, 200, 255};
    SDL_Color shell = {70, 180, 232, 255}, rim = {45, 140, 200, 255}, seam = {20, 80, 130, 255};

    face(ren, NULL, 0, 1, front, fr, H, yaw, x, z, shell, 0, R);
    face(ren, NULL, 0, 1, spine, sr, H, yaw, x, z, rim, 0, 0);
    face(ren, NULL, 0, 1, back, br, H, yaw, x, z, shell, R, 0);
    rimBand(ren, W, H, R, -D, D, yaw, x, z, rim);
    rimBand(ren, W, H, R, -0.004f, 0.004f, yaw, x, z, seam); // where the case opens

    // The recess in the middle of that side: shadowed walls, a floor, and a lit lower lip
    SDL_Color shadow = {18, 72, 122, 255}, hollow = {32, 108, 168, 255}, lip = {140, 216, 250, 255};
    const float top = H * 0.32f, len = H * 0.64f, half = D * 0.62f;
    const float o0[] = {W, top, -half}, r0[] = {0, 0, 2 * half};
    const float o1[] = {W, top - 0.014f, -half + 0.004f}, r1[] = {0, 0, 2 * half - 0.008f};
    const float o2[] = {W, top - len, -half}, o3[] = {W, top, -0.003f}, r3[] = {0, 0, 0.006f};
    face(ren, NULL, 0, 1, o0, r0, len, yaw, x, z, shadow, 0.012f, 0.012f);
    face(ren, NULL, 0, 1, o1, r1, len - 0.018f, yaw, x, z, hollow, 0.008f, 0.008f);
    face(ren, NULL, 0, 1, o2, r0, 0.006f, yaw, x, z, lip, 0, 0);
    face(ren, NULL, 0, 1, o3, r3, len, yaw, x, z, seam, 0, 0);

    if (full) {
        face(ren, full, 0.5f + S, 1, fa, ar, H - 2 * M, yaw, x, z, lit, 0, R / 2);
        face(ren, full, 0.5f - S, 0.5f + S, sa, sr, H - 2 * M, yaw, x, z, side, 0, 0);
        face(ren, full, 0, 0.5f - S, ba, bar, H - 2 * M, yaw, x, z, lit, R / 2, 0);
    } else if (g->cover) {
        face(ren, g->cover, 0, 1, fa, ar, H - 2 * M, yaw, x, z, lit, 0, R / 2);
    } else if (g->icon) {
        const float o[] = {-0.25f, 0.25f, -D}, r[] = {0.5f, 0, 0};
        face(ren, g->icon, 0, 1, o, r, 0.5f, yaw, x, z, lit, 0, 0);
    }
    // Gloss: a soft band of light that slides as the case turns
    float at = -0.15f + yaw * 0.5f;
    SDL_Color glint = {255, 255, 255, 30};
    const float g1[] = {at, H / 2, -D}, g2[] = {at + 0.05f, H / 2, -D}, gr[] = {0.14f, 0, 0}, gr2[] = {0.04f, 0, 0};
    if (fabsf(at) < W - 0.14f) {
        face(ren, NULL, 0, 1, g1, gr, H, yaw, x, z, glint, 0, 0);
        face(ren, NULL, 0, 1, g2, gr2, H, yaw, x, z, glint, 0, 0);
    }
}

// Turns at most one decoded cover into a texture per frame, nearest first
static void upload(SDL_Renderer *ren, int sel) {
    for (int i = 0; i < gCount; i++) {
        Case *g = &gCase[i];
        if (abs(i - sel) > KEEP && SDL_AtomicGet(&g->state) == 3) {
            SDL_DestroyTexture(g->cover);
            g->cover = NULL;
            SDL_AtomicSet(&g->state, 0);
        }
    }
    for (int d = 0; d <= KEEP; d++)
        for (int s = -1; s <= 1; s += 2) {
            int i = sel + s * d;
            if (i < 0 || i >= gCount || SDL_AtomicGet(&gCase[i].state) != 1) continue;
            Case *g  = &gCase[i];
            g->cover = SDL_CreateTextureFromSurface(ren, g->ready);
            SDL_FreeSurface(g->ready);
            g->ready = NULL;
            SDL_AtomicSet(&g->state, g->cover ? 3 : 2);
            return;
        }
}

void carouselDraw(SDL_Renderer *ren, int sel) {
    static float pos;
    static SDL_Texture *big;
    if (!gCount) return;
    SDL_AtomicSet(&gSel, sel);
    start();
    upload(ren, sel);
    if (!big) big = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, 2560, 1440);
    if (!big) return;
    SDL_SetTextureBlendMode(big, SDL_BLENDMODE_BLEND);
    SDL_Texture *screen = SDL_GetRenderTarget(ren);
    SDL_SetRenderTarget(ren, big);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 0);
    SDL_RenderClear(ren);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    if (fabsf(sel - pos) > NEAR) pos = sel;
    pos += (sel - pos) * 0.18f;
    for (int d = 3; d >= 0; d--)
        for (int s = -1; s <= 1; s += 2) {
            int i = sel + s * d;
            if ((!d && s > 0) || i < 0 || i >= gCount) continue;
            float off = i - pos, k = off < -1 ? -1 : off > 1 ? 1 : off;
            float sway = 0.5f * sinf(SDL_GetTicks() / 1100.0f) * (1 - fabsf(k));
            drawCase(ren, &gCase[i], sway - 0.7f * k, off * 0.55f + k * 0.3f, 2.0f + fabsf(k) * 0.8f);
        }
    SDL_SetRenderTarget(ren, screen);
    SDL_RenderCopy(ren, big, NULL, NULL);
}
