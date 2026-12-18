// Tests for runtime/tools/nup.c (the .nup reader): SHA-256 (FIPS 180-2 vectors), and with a .nup packed by the
// official tool: its packages, and each package's trees written out (tools/test_nup.sh compares them with the folders
// it was packed from). Two .nup files made here are damaged on purpose: a looping folder tree, and a small file whose
// zstd frame asks for a 1 GB window. Build and run: tools/test_nup.sh
//
//   test_nup                         SHA-256 vectors
//   test_nup info <nup>              one line per package: index kind title-id main-build-id(8 bytes, hex or -)
//   test_nup extract <nup> <i> <out> package i into <out>/exefs and <out>/romfs (over what is there)
#include <stdint.h>
#include <stdlib.h>

// zstd's allocations, through these: the largest one asked for (a window the decoder accepted shows up here)
static size_t zstd_biggest;
static void *zstd_count(size_t n) {
    if (n > zstd_biggest) zstd_biggest = n;
    return malloc(n);
}
static void *zstd_count_n(size_t n, size_t s) {
    if (s && n > SIZE_MAX / s) return NULL;
    if (n * s > zstd_biggest) zstd_biggest = n * s;
    return calloc(n, s);
}
#define ZSTD_DEPS_MALLOC
#define ZSTD_malloc(s) zstd_count(s)
#define ZSTD_calloc(n, s) zstd_count_n((n), (s))
#define ZSTD_free(p) free((p))

#include "../runtime/tools/nup.c"

static int fails;
static void ok_if(const char *what, bool ok) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

static void sha_case(const char *what, const void *data, size_t len, const char *want) {
    uint8_t h[32];
    char hex[65];
    nup_sha256(data, len, h);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    ok_if(what, !strcmp(hex, want));
}

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v), put32(p + 4, (uint32_t)(v >> 32)); }

// A .nup whose table is well formed but whose RomFS tree isn't one: each of 64 directories lists the next one twice,
// so a walk that doesn't stop at a directory it has seen visits about 2^64 of them (a damaged or crafted file)
static bool write_repeat_nup(const char *path) {
    enum { NDIRS = 66, NCHILD = 1 + 64 * 2 };
    uint64_t pkgs = 0x30, dirs = pkgs + 0x40, children = dirs + NDIRS * 0x18, pool = children + NCHILD * 4;
    uint64_t toc_size = pool + 1, blob = (0x80 + toc_size + 15) & ~15ull;
    uint8_t *f = calloc(1, blob), *t = f + 0x80;
    memcpy(t, "TOC\x01", 4);
    put32(t + 4, 1), put64(t + 8, NDIRS), put64(t + 16, 0), put64(t + 0x18, pool), put64(t + 0x20, 1);
    put64(t + pkgs, 0x01008CF01BAAC000ull), put32(t + pkgs + 8, 0), put32(t + pkgs + 12, NONE), put32(t + pkgs + 16, 1);
    uint32_t slot = 0;
    for (uint32_t d = 0; d < NDIRS; d++) {  // (0: the package root, holding romfs = 1; 1..64 list d+1 twice; 65 is empty)
        uint8_t *dr = t + dirs + d * 0x18;
        uint32_t count = d == 0 ? 1 : d < NDIRS - 1 ? 2 : 0;
        put32(dr, 0), put32(dr + 4, 1), put32(dr + 8, slot), put32(dr + 12, count);
        for (uint32_t k = 0; k < count; k++) put32(t + children + 4 * slot++, d + 1);
    }
    t[pool] = 'd';
    memcpy(f, "NUP\x01", 4);
    f[4] = 0x80;
    put64(f + 8, 0x80), put64(f + 16, toc_size), put64(f + 0x38, blob), put64(f + 0x40, blob), put32(f + 0x48, 1);
    nup_sha256(t, toc_size, f + 0x18);
    FILE *o = fopen(path, "wb");
    bool ok = o && fwrite(f, 1, blob, o) == blob;
    if (o && fclose(o)) ok = false;
    free(f);
    return ok;
}

// A .nup with one 16-byte file, romfs/w.bin, stored as a zstd frame that gives no content size and declares a 2^30
// window (window descriptor 0xA0: exponent 20, 2^(10+20)), then one raw block holding the 16 bytes
static bool write_window_nup(const char *path) {
    enum { NDIRS = 2, NFILES = 1, NCHILD = 2, SIZE = 16 };
    uint64_t pkgs = 0x30, dirs = pkgs + 0x40, files = dirs + NDIRS * 0x18, children = files + NFILES * 0x50;
    uint64_t pool = children + NCHILD * 4, toc_size = pool + 6, blob = (0x80 + toc_size + 15) & ~15ull;
    uint8_t frame[4 + 2 + 3 + SIZE] = {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0xa0, (SIZE << 3 | 1) & 0xff, SIZE >> 5, 0};
    memset(frame + 9, 'w', SIZE);
    uint64_t total = blob + sizeof frame;
    uint8_t *f = calloc(1, total), *t = f + 0x80;
    memcpy(t, "TOC\x01", 4);
    put32(t + 4, 1), put64(t + 8, NDIRS), put64(t + 16, NFILES), put64(t + 0x18, pool), put64(t + 0x20, 6);
    put64(t + pkgs, 0x01008CF01BAAC000ull), put32(t + pkgs + 8, 0), put32(t + pkgs + 12, NONE), put32(t + pkgs + 16, 1);
    put32(t + dirs + 8, 0), put32(t + dirs + 12, 1);              // (0: the package root, holding romfs = 1)
    put32(t + dirs + 0x18 + 8, 1), put32(t + dirs + 0x18 + 12, 1);  // (1: romfs, holding the file)
    uint8_t *fr = t + files;
    put32(fr, 1), put32(fr + 4, 5), put64(fr + 8, SIZE), put64(fr + 16, blob), put64(fr + 24, sizeof frame);
    uint8_t data[SIZE];
    memset(data, 'w', SIZE);
    nup_sha256(data, SIZE, fr + 0x20);
    fr[0x40] = 1;
    put32(t + children, 1), put32(t + children + 4, NDIRS + 0);
    memcpy(t + pool, "dw.bin", 6);
    memcpy(f + blob, frame, sizeof frame);
    memcpy(f, "NUP\x01", 4);
    f[4] = 0x80;
    put64(f + 8, 0x80), put64(f + 16, toc_size), put64(f + 0x38, blob), put64(f + 0x40, total), put32(f + 0x48, 1);
    nup_sha256(t, toc_size, f + 0x18);
    FILE *o = fopen(path, "wb");
    bool ok = o && fwrite(f, 1, total, o) == total;
    if (o && fclose(o)) ok = false;
    free(f);
    return ok;
}

int main(int argc, char **argv) {
    char why[300] = "";
    if (argc >= 3 && !strcmp(argv[1], "info")) {
        Nup *n = nup_open(argv[2], why, sizeof why);
        if (!n) return printf("open failed: %s\n", why), 1;
        for (int i = 0; i < nup_count(n); i++) {
            const NupPackage *p = nup_package(n, i);
            printf("%d %d %016llx ", i, p->kind, (unsigned long long)p->title_id);
            if (p->has_main) for (int b = 0; b < 8; b++) printf("%02x", p->main_build_id[b]);
            else printf("-");
            printf(" %llu\n", (unsigned long long)nup_bytes(n, i));
        }
        nup_close(n);
        return 0;
    }
    if (argc >= 5 && !strcmp(argv[1], "extract")) {
        Nup *n = nup_open(argv[2], why, sizeof why);
        if (!n) return printf("open failed: %s\n", why), 1;
        bool ok = nup_extract(n, atoi(argv[3]), argv[4], NULL, why, sizeof why);
        nup_close(n);
        if (!ok) return printf("extract failed: %s\n", why), 1;
        return 0;
    }
    sha_case("sha256 empty", "", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    sha_case("sha256 abc", "abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const char *two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha_case("sha256 two blocks", two, strlen(two), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    char *mil = malloc(1000000);
    memset(mil, 'a', 1000000);
    sha_case("sha256 a million a", mil, 1000000, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    // (fed in uneven pieces: the buffered path)
    Sha256 s;
    uint8_t h[32], w[32];
    sha_init(&s);
    for (size_t off = 0, step = 1; off < 1000000; off += step, step = step * 7 % 131 + 1)
        sha_update(&s, mil + off, off + step > 1000000 ? 1000000 - off : step);
    sha_final(&s, h);
    nup_sha256(mil, 1000000, w);
    ok_if("sha256 in pieces", !memcmp(h, w, 32));
    free(mil);
    ok_if("not a .nup refused", !nup_open(argv[0], why, sizeof why));

    // a directory listed twice: counted once for progress (this returns at once), then refused when written out
    char path[1100], out[1100];
    const char *tmp = getenv("TEST_NUP_DIR") ? getenv("TEST_NUP_DIR") : ".";
    snprintf(path, sizeof path, "%s/repeat.nup", tmp);
    snprintf(out, sizeof out, "%s/repeat-out", tmp);
    Nup *n = write_repeat_nup(path) ? nup_open(path, why, sizeof why) : NULL;
    ok_if("repeated directories: the table opens", n != NULL);
    if (n) {
        ok_if("repeated directories: counted once", nup_bytes(n, 0) == 0);
        ok_if("repeated directories: refused when written", !nup_extract(n, 0, out, NULL, why, sizeof why) && strstr(why, "malformed"));
        nup_close(n);
    }
    remove(path);

    // a small file whose frame asks for a 1 GB window: refused as damaged, before the decoder allocates it
    snprintf(path, sizeof path, "%s/window.nup", tmp);
    snprintf(out, sizeof out, "%s/window-out", tmp);
    n = write_window_nup(path) ? nup_open(path, why, sizeof why) : NULL;
    ok_if("2^30 window in a 16-byte file: the table opens", n != NULL);
    if (n) {
        zstd_biggest = 0;
        bool wrote = nup_extract(n, 0, out, NULL, why, sizeof why);
        printf("     (%s; zstd's biggest allocation %zu bytes)\n", wrote ? "written" : why, zstd_biggest);
        ok_if("2^30 window in a 16-byte file: refused as damaged", !wrote && strstr(why, "is damaged"));
        ok_if("2^30 window in a 16-byte file: no window allocated", zstd_biggest < (1u << 27));
        nup_close(n);
    }
    remove(path);
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
