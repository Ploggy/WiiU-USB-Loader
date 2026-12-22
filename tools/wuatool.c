// PC test tool for the WUA reader (wua/wua.c), built with any C compiler:
//   gcc -O2 -I../common wuatool.c ../wua/wua.c ../wua/wua_source.c ../wua/zstddeclib.c -o wuatool
// Usage:
//   wuatool info  <Game.wua | Game.wua folder>            titles in the archive, file counts, sizes
//   wuatool ls    <wua> [path]                             list a folder
//   wuatool cat   <wua> <path> <outfile>                   extract one file
//   wuatool crc   <wua> <log>                             compare "CRC" lines from wuabench's console log
//   wuatool check <wua> [samples]                          decompress every file, then compare random small reads
//                                                          with whole-file reads
#include "wua.h"
#include "wua_source.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static WuaSource gSrc;

static Wua *openWua(const char *path) {
    char err[128];
    if (wuaSourceOpen(&gSrc, path, err, sizeof err) != 0) { fprintf(stderr, "%s: %s\n", path, err); exit(1); }
    Wua *w = wuaOpen(wuaSourceRead, &gSrc, gSrc.total, 16, 1 << 20, err, sizeof err);
    if (!w) { fprintf(stderr, "%s: %s\n", path, err); exit(1); }
    return w;
}

static void count(Wua *w, int32_t dir, uint64_t *files, uint64_t *dirs, uint64_t *bytes) {
    for (uint32_t i = 0; i < wuaDirCount(w, dir); i++) {
        int32_t c = wuaDirChild(w, dir, i);
        if (wuaIsDir(w, c)) { (*dirs)++; count(w, c, files, dirs, bytes); }
        else { (*files)++; *bytes += wuaFileSize(w, c); }
    }
}

static int cmdInfo(Wua *w) {
    printf("chunks: %d, total %llu bytes, %u nodes\n", gSrc.count, (unsigned long long) gSrc.total, wuaNodeCount(w));
    for (uint32_t i = 0; i < wuaDirCount(w, WUA_ROOT); i++) {
        int32_t t = wuaDirChild(w, WUA_ROOT, i);
        char name[256];
        wuaName(w, t, name, sizeof name);
        uint64_t f = 0, d = 0, b = 0;
        if (wuaIsDir(w, t)) count(w, t, &f, &d, &b);
        printf("  %-28s %8llu files %6llu dirs %14llu bytes\n", name, (unsigned long long) f, (unsigned long long) d, (unsigned long long) b);
        char p[300];
        snprintf(p, sizeof p, "%s/meta/meta.xml", name);
        char *xml = wuaReadAll(w, p, 1 << 20, NULL);
        if (xml) {
            char *a = strstr(xml, "<longname_en"), *e;
            if (a && (a = strchr(a, '>')) && (e = strstr(a, "</"))) printf("    longname_en: %.*s\n", (int) (e - a - 1), a + 1);
            free(xml);
        }
    }
    return 0;
}

static int cmdLs(Wua *w, const char *path) {
    int32_t d = wuaLookup(w, path);
    if (d < 0) { fprintf(stderr, "not found\n"); return 1; }
    if (!wuaIsDir(w, d)) { printf("file, %llu bytes\n", (unsigned long long) wuaFileSize(w, d)); return 0; }
    for (uint32_t i = 0; i < wuaDirCount(w, d); i++) {
        int32_t c = wuaDirChild(w, d, i);
        char name[256];
        wuaName(w, c, name, sizeof name);
        if (wuaIsDir(w, c)) printf("  %s/\n", name);
        else printf("  %-40s %llu\n", name, (unsigned long long) wuaFileSize(w, c));
    }
    return 0;
}

static int cmdCat(Wua *w, const char *path, const char *out) {
    int32_t n = wuaLookup(w, path);
    if (n < 0 || wuaIsDir(w, n)) { fprintf(stderr, "not a file\n"); return 1; }
    FILE *f = fopen(out, "wb");
    if (!f) return 1;
    static uint8_t buf[1 << 20];
    uint64_t size = wuaFileSize(w, n);
    for (uint64_t o = 0; o < size;) {
        int64_t r = wuaRead(w, n, o, buf, sizeof buf);
        if (r <= 0) { fprintf(stderr, "read error at %llu\n", (unsigned long long) o); return 1; }
        fwrite(buf, 1, (size_t) r, f);
        o += (uint64_t) r;
    }
    fclose(f);
    return 0;
}

typedef struct { int32_t node; uint64_t size; } FileRef;
static FileRef *gFiles;
static size_t gFileCount, gFileCap;

static void collect(Wua *w, int32_t dir) {
    for (uint32_t i = 0; i < wuaDirCount(w, dir); i++) {
        int32_t c = wuaDirChild(w, dir, i);
        if (wuaIsDir(w, c)) { collect(w, c); continue; }
        if (gFileCount == gFileCap) {
            gFileCap = gFileCap ? gFileCap * 2 : 1024;
            gFiles   = realloc(gFiles, gFileCap * sizeof *gFiles);
        }
        gFiles[gFileCount].node = c;
        gFiles[gFileCount].size = wuaFileSize(w, c);
        gFileCount++;
    }
}

static uint64_t rnd(void) {
    static uint64_t x = 0x9E3779B97F4A7C15ull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return x;
}

static int cmdCheck(Wua *w, int samples) {
    collect(w, WUA_ROOT);
    printf("%zu files\n", gFileCount);
    // 1. lookup of every file by its path must give the same node (tests the sorted binary search).
    // (Paths are rebuilt by walking the tree.)
    size_t bad = 0;
    {
        struct { int32_t dir; uint32_t i; char path[1024]; size_t len; } st[64];
        int sp = 0;
        st[0].dir = WUA_ROOT; st[0].i = 0; st[0].path[0] = 0; st[0].len = 0;
        while (sp >= 0) {
            if (st[sp].i >= wuaDirCount(w, st[sp].dir)) { sp--; continue; }
            int32_t c = wuaDirChild(w, st[sp].dir, st[sp].i++);
            char name[256], path[1024];
            wuaName(w, c, name, sizeof name);
            snprintf(path, sizeof path, "%s/%s", st[sp].path, name);
            if (wuaLookup(w, path) != c) { if (bad++ < 10) printf("lookup mismatch: %s\n", path); }
            if (wuaIsDir(w, c) && sp + 1 < 64) {
                sp++;
                st[sp].dir = c; st[sp].i = 0;
                snprintf(st[sp].path, sizeof st[sp].path, "%s", path);
            }
        }
    }
    printf("lookup check: %zu mismatches\n", bad);

    // 2. read every file whole (in 1 MiB pieces).
    static uint8_t buf[1 << 20];
    clock_t t0 = clock();
    uint64_t total = 0;
    for (size_t i = 0; i < gFileCount; i++) {
        for (uint64_t o = 0; o < gFiles[i].size;) {
            int64_t r = wuaRead(w, gFiles[i].node, o, buf, sizeof buf);
            if (r <= 0) { printf("READ ERROR file node %d at %llu\n", gFiles[i].node, (unsigned long long) o); return 1; }
            o += (uint64_t) r;
            total += (uint64_t) r;
        }
        if ((i & 4095) == 0) { printf("\r  %zu/%zu files, %.1f GB", i, gFileCount, total / 1e9); fflush(stdout); }
    }
    double secs = (double) (clock() - t0) / CLOCKS_PER_SEC;
    uint64_t blocks, reads, raw;
    wuaStats(w, &blocks, &reads, &raw);
    printf("\rall files read: %.2f GB in %.1f s; %llu blocks, %llu raw reads, %.2f GB compressed\n", total / 1e9, secs,
           (unsigned long long) blocks, (unsigned long long) reads, raw / 1e9);

    // 3. random small reads must match the same bytes from a whole-file read.
    static uint8_t whole[1 << 20], part[1 << 20];
    int mismatches = 0, done = 0;
    for (int s = 0; s < samples * 50 && done < samples; s++) {
        FileRef *f = &gFiles[rnd() % gFileCount];
        if (f->size == 0 || f->size > sizeof whole) continue;
        if (wuaRead(w, f->node, 0, whole, f->size) != (int64_t) f->size) { printf("whole read failed\n"); return 1; }
        for (int k = 0; k < 8; k++) {
            uint64_t o = rnd() % f->size, l = 1 + rnd() % (f->size - o);
            if (l > 70000) l = 1 + rnd() % 70000;
            if (o + l > f->size) l = f->size - o;
            if (wuaRead(w, f->node, o, part, l) != (int64_t) l || memcmp(part, whole + o, l) != 0) mismatches++;
        }
        done++;
    }
    printf("random read check: %d files, %d mismatches\n", done, mismatches);
    return bad || mismatches;
}

// Checks "CRC <crc> <size> <path>" lines (from wuabench's log on the console) against this archive.
static int cmdCrc(Wua *w, const char *logPath) {
    FILE *f = fopen(logPath, "r");
    if (!f) { fprintf(stderr, "can't open %s\n", logPath); return 1; }
    char line[1024];
    int good = 0, bad = 0;
    static uint8_t buf[1 << 20];
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "CRC ");
        unsigned crcWant;
        unsigned long long sizeWant;
        int pos = 0;
        if (!p || sscanf(p, "CRC %8x %llu %n", &crcWant, &sizeWant, &pos) < 2 || !pos) continue;
        char *path = p + pos;
        path[strcspn(path, "\r\n")] = 0;
        int32_t n = wuaLookup(w, path);
        uint32_t crc = 0;
        uint64_t size = n >= 0 ? wuaFileSize(w, n) : 0;
        for (uint64_t o = 0; n >= 0 && o < size;) {
            int64_t r = wuaRead(w, n, o, buf, sizeof buf);
            if (r <= 0) break;
            crc = wuaCrc32(crc, buf, (size_t) r);
            o += (uint64_t) r;
        }
        int ok = n >= 0 && crc == crcWant && size == sizeWant;
        printf("%s  console %08X  PC %08X  %s\n", ok ? "OK  " : "BAD ", crcWant, crc, path);
        ok ? good++ : bad++;
    }
    fclose(f);
    printf("%d match, %d differ\n", good, bad);
    return bad != 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: wuatool info|ls|cat|check <wua> ...\n"); return 2; }
    Wua *w = openWua(argv[2]);
    int r;
    if (!strcmp(argv[1], "info")) r = cmdInfo(w);
    else if (!strcmp(argv[1], "ls")) r = cmdLs(w, argc > 3 ? argv[3] : "");
    else if (!strcmp(argv[1], "cat") && argc > 4) r = cmdCat(w, argv[3], argv[4]);
    else if (!strcmp(argv[1], "crc") && argc > 3) r = cmdCrc(w, argv[3]);
    else if (!strcmp(argv[1], "check")) r = cmdCheck(w, argc > 3 ? atoi(argv[3]) : 200);
    else { fprintf(stderr, "bad command\n"); r = 2; }
    wuaClose(w);
    wuaSourceClose(&gSrc);
    return r;
}
