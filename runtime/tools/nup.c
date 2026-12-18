// The .nup reader (nup.h). Layout from the format's SPEC.md v1: a 0x80-byte superblock, the table of contents (package
// records, directories, files, the children array and a string pool, all checked against the superblock's SHA-256
// before any of it is used), then the blob region with one extent per file. Every offset and size is checked against
// the file before it is read, and file names are only labels: one that could leave the output folder is refused.
#include "nup.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define nup_mkdir(p) _mkdir(p)
#define nup_seek _fseeki64
#define nup_tell _ftelli64
#else
#define nup_mkdir(p) mkdir(p, 0755)
#define nup_seek fseeko
#define nup_tell ftello
#endif

// Zstandard's decoder (third_party/zstd, BSD): its own translation unit here, so its macros stay out of trbuild.c
#include "../../third_party/zstd/zstddeclib.c"

#define NONE 0xFFFFFFFFu
#define CHUNK (1u << 20)

struct Nup {
    FILE *f;
    uint64_t file_size;
    uint8_t *toc;
    uint64_t toc_size;
    uint32_t npkg;
    uint64_t ndirs, nfiles, nchildren;
    const uint8_t *dirs, *files, *children, *pool;
    uint64_t pool_size;
    NupPackage *pkgs;
    uint8_t *seen;  // (one tree walk: a directory reached twice means a malformed table)
};

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

// ---------------------------------------------------------------- SHA-256 (FIPS 180-4)
typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    size_t n;
} Sha256;

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha_block(Sha256 *s, const uint8_t *p) {
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, s->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K256[i] + w[i];
        uint32_t t2 = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof *v);
        v[4] += t1, v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s->h[i] += v[i];
}
static void sha_init(Sha256 *s) {
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h0, sizeof h0);
    s->len = 0, s->n = 0;
}
static void sha_update(Sha256 *s, const void *data, size_t len) {
    const uint8_t *p = data;
    s->len += len;
    if (s->n) {
        size_t take = 64 - s->n < len ? 64 - s->n : len;
        memcpy(s->buf + s->n, p, take);
        s->n += take, p += take, len -= take;
        if (s->n < 64) return;
        sha_block(s, s->buf), s->n = 0;
    }
    for (; len >= 64; p += 64, len -= 64) sha_block(s, p);
    memcpy(s->buf, p, len), s->n = len;
}
static void sha_final(Sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad[72] = {0x80};
    size_t padlen = (s->n < 56 ? 56 : 120) - s->n;
    for (int i = 0; i < 8; i++) pad[padlen + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, pad, padlen + 8);
    for (int i = 0; i < 8; i++) out[4 * i] = (uint8_t)(s->h[i] >> 24), out[4 * i + 1] = (uint8_t)(s->h[i] >> 16),
                                 out[4 * i + 2] = (uint8_t)(s->h[i] >> 8), out[4 * i + 3] = (uint8_t)s->h[i];
}
void nup_sha256(const void *data, size_t len, uint8_t out[32]) {
    Sha256 s;
    sha_init(&s);
    sha_update(&s, data, len);
    sha_final(&s, out);
}

// ---------------------------------------------------------------- the table of contents
static bool read_at(Nup *n, void *dst, size_t len, uint64_t off) {
    return off <= n->file_size && len <= n->file_size - off && !nup_seek(n->f, (int64_t)off, SEEK_SET) &&
           fread(dst, 1, len, n->f) == len;
}

static const uint8_t *dir_rec(const Nup *n, uint32_t i) { return n->dirs + (uint64_t)i * 0x18; }
static const uint8_t *file_rec(const Nup *n, uint64_t i) { return n->files + i * 0x50; }
static uint32_t child(const Nup *n, uint64_t slot) { return rd32(n->children + slot * 4); }

// A node's name, if it is one a file can have here: not empty, not "." or "..", no separators, drive colons or
// characters Windows can't name a file with
static bool node_name(const Nup *n, const uint8_t *rec, char *out, size_t cap) {
    uint32_t off = rd32(rec), len = rd32(rec + 4);
    if (!len || len >= cap || off > n->pool_size || len > n->pool_size - off) return false;
    memcpy(out, n->pool + off, len);
    out[len] = 0;
    if (!strcmp(out, ".") || !strcmp(out, "..")) return false;
    for (uint32_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)out[i];
        if (c < 0x20 || strchr("/\\:*?\"<>|", c)) return false;
    }
    return true;
}

// The file node named `name` directly in directory d (an index into files[]), or -1
static int64_t find_file(const Nup *n, uint32_t d, const char *name) {
    const uint8_t *dr = dir_rec(n, d);
    uint64_t first = rd32(dr + 8), count = rd32(dr + 12);
    for (uint64_t s = first; s < first + count; s++) {
        uint32_t id = child(n, s);
        char nm[512];
        if (id >= n->ndirs && node_name(n, file_rec(n, id - n->ndirs), nm, sizeof nm) && !strcmp(nm, name))
            return (int64_t)(id - n->ndirs);
    }
    return -1;
}

// Streams file fi through sink (raw extent, or its one zstd frame), stopping once `limit` bytes came out (limit:
// the file's size for all of it). false = an I/O error or a corrupt extent (why).
typedef bool (*Sink)(void *ctx, const uint8_t *data, size_t len);
static bool file_stream(Nup *n, uint64_t fi, uint64_t limit, Sink sink, void *ctx, char *why, size_t why_size) {
    const uint8_t *fr = file_rec(n, fi);
    uint64_t size = rd64(fr + 8), off = rd64(fr + 16), stored = rd64(fr + 24);
    uint8_t codec = fr[0x40];
    if (limit > size) limit = size;
    if (!limit) return true;
    uint8_t *in = malloc(CHUNK), *out = codec ? malloc(CHUNK) : NULL;
    ZSTD_DCtx *z = codec ? ZSTD_createDCtx() : NULL;
    // A window up to the file's size (from the table), rounded up to a power of two, and never under zstd's default 2^27
    // (128 MB). A frame holding a whole file whose window covers it (single segment) declares the file's size as its
    // window: a packer with a big window or long-distance matching writes those for the game's large files. The official
    // tool (level 3, up to 22: window 2^27 at most) stays within the default; other packers needn't. The limit is per
    // file because a frame without a content size may declare any window, up to 2 GB, and the decoder allocates it before
    // the first byte: a damaged or crafted small file is refused instead.
    int window_log = 27;
    while (window_log < ZSTD_WINDOWLOG_MAX && (1ull << window_log) < size) window_log++;
    bool ok = in && (!codec || (out && z && !ZSTD_isError(ZSTD_DCtx_setParameter(z, ZSTD_d_windowLogMax, window_log))));
    uint64_t done = 0, read = 0;
    while (ok && done < limit) {
        size_t want = stored - read < CHUNK ? (size_t)(stored - read) : CHUNK;
        if (!codec && want > limit - done) want = (size_t)(limit - done);
        if (!want || !read_at(n, in, want, off + read)) { ok = false; break; }
        read += want;
        if (!codec) {
            ok = sink(ctx, in, want), done += want;
            continue;
        }
        ZSTD_inBuffer ib = {in, want, 0};
        bool full = false;  // (a full output buffer may leave decoded bytes inside the decoder: drain them too)
        while (ok && done < limit && (ib.pos < ib.size || full)) {
            ZSTD_outBuffer ob = {out, CHUNK, 0};
            size_t r = ZSTD_decompressStream(z, &ob, &ib);
            if (ZSTD_isError(r) || ob.pos > size - done) {
                snprintf(why, why_size, "a compressed file in the .nup is damaged (%s)", ZSTD_isError(r) ? ZSTD_getErrorName(r) : "too long");
                ok = false;
                break;
            }
            full = ob.pos == ob.size;
            size_t give = ob.pos < limit - done ? ob.pos : (size_t)(limit - done);
            ok = sink(ctx, out, give), done += give;
            if (!r && done < limit) {  // (the frame ended before the size the table gives)
                snprintf(why, why_size, "a compressed file in the .nup is shorter than its table says");
                ok = false;
            }
        }
    }
    if (ok && done < limit) ok = false;
    if (!ok && why[0] == 0) snprintf(why, why_size, "the .nup couldn't be read (damaged or cut short)");
    ZSTD_freeDCtx(z);
    free(in), free(out);
    return ok;
}

typedef struct {
    uint8_t *dst;
    size_t got;
} Prefix;
static bool prefix_sink(void *ctx, const uint8_t *data, size_t len) {
    Prefix *p = ctx;
    memcpy(p->dst + p->got, data, len);
    p->got += len;
    return true;
}

static bool fail_open(Nup *n, char *why, size_t why_size, const char *msg) {
    snprintf(why, why_size, "%s", msg);
    nup_close(n);
    return false;
}

bool nup_is(const char *path) {
    FILE *f = fopen(path, "rb");
    uint8_t m[4] = {0};
    bool ok = f && fread(m, 1, 4, f) == 4 && !memcmp(m, "NUP\x01", 4);
    if (f) fclose(f);
    return ok;
}

Nup *nup_open(const char *path, char *why, size_t why_size) {
    why[0] = 0;
    Nup *n = calloc(1, sizeof *n);
    if (!n) return snprintf(why, why_size, "out of memory"), NULL;
    n->f = fopen(path, "rb");
    if (!n->f) return fail_open(n, why, why_size, "the .nup can't be opened"), NULL;
    if (nup_seek(n->f, 0, SEEK_END)) return fail_open(n, why, why_size, "the .nup can't be read"), NULL;
    n->file_size = (uint64_t)nup_tell(n->f);
    uint8_t sb[0x80];
    if (!read_at(n, sb, sizeof sb, 0) || memcmp(sb, "NUP", 3))
        return fail_open(n, why, why_size, "not a .nup package (no NUP header)"), NULL;
    if (sb[3] != 1) return fail_open(n, why, why_size, "a .nup of a newer format version than this build reads"), NULL;
    uint64_t header = rd16(sb + 4), toc_off = rd64(sb + 8), toc_size = rd64(sb + 16), blob = rd64(sb + 0x38);
    uint32_t npkg = rd32(sb + 0x48), flags = rd32(sb + 0x4c);
    if (header < 0x80 || toc_off != header || blob % 16 || toc_size > blob || blob - toc_size < toc_off ||
        rd64(sb + 0x40) != n->file_size || blob > n->file_size || !npkg || flags || toc_size < 0x30 ||
        toc_size > (256u << 20))
        return fail_open(n, why, why_size, "the .nup header is damaged, or the file is incomplete"), NULL;
    n->toc = malloc(toc_size);
    n->toc_size = toc_size;
    if (!n->toc || !read_at(n, n->toc, toc_size, toc_off)) return fail_open(n, why, why_size, "the .nup can't be read"), NULL;
    uint8_t hash[32];
    nup_sha256(n->toc, toc_size, hash);
    if (memcmp(hash, sb + 0x18, 32)) return fail_open(n, why, why_size, "the .nup's table of contents is damaged (SHA-256)"), NULL;

    const uint8_t *t = n->toc;
    n->npkg = npkg, n->ndirs = rd64(t + 8), n->nfiles = rd64(t + 16);
    uint64_t pool_off = rd64(t + 0x18), pool_size = rd64(t + 0x20);
    if (memcmp(t, "TOC\x01", 4) || rd32(t + 4) != npkg || n->ndirs > toc_size / 0x18 || n->nfiles > toc_size / 0x50 ||
        0x30 + (uint64_t)npkg * 0x40 + n->ndirs * 0x18 + n->nfiles * 0x50 > toc_size || pool_off > toc_size ||
        pool_size > toc_size - pool_off || n->ndirs + n->nfiles >= NONE)
        return fail_open(n, why, why_size, "the .nup's table of contents is malformed"), NULL;
    n->dirs = t + 0x30 + (uint64_t)npkg * 0x40;
    n->files = n->dirs + n->ndirs * 0x18;
    n->children = n->files + n->nfiles * 0x50;
    n->pool = t + pool_off, n->pool_size = pool_size;
    for (uint64_t d = 0; d < n->ndirs; d++) n->nchildren += rd32(n->dirs + d * 0x18 + 12);
    uint64_t children_off = (uint64_t)(n->children - t);
    if (n->nchildren > (toc_size - children_off) / 4) return fail_open(n, why, why_size, "the .nup's table of contents is malformed"), NULL;
    for (uint64_t d = 0; d < n->ndirs; d++) {
        const uint8_t *dr = n->dirs + d * 0x18;
        uint64_t first = rd32(dr + 8), count = rd32(dr + 12);
        if (first > n->nchildren || count > n->nchildren - first)
            return fail_open(n, why, why_size, "the .nup's table of contents is malformed"), NULL;
    }
    for (uint64_t s = 0; s < n->nchildren; s++)
        if (child(n, s) >= n->ndirs + n->nfiles) return fail_open(n, why, why_size, "the .nup's table of contents is malformed"), NULL;
    for (uint64_t i = 0; i < n->nfiles; i++) {
        const uint8_t *fr = file_rec(n, i);
        uint64_t size = rd64(fr + 8), off = rd64(fr + 16), stored = rd64(fr + 24);
        uint8_t codec = fr[0x40];
        if (codec > 1) return fail_open(n, why, why_size, "the .nup uses a compression this build can't read (only raw and zstd)"), NULL;
        bool bad = size ? off < blob || off % 16 || off > n->file_size || stored > n->file_size - off ||
                              (codec == 0 && stored != size) || !stored
                        : stored != 0;
        if (bad) return fail_open(n, why, why_size, "the .nup's file table points outside the file (damaged or cut short)"), NULL;
    }

    n->pkgs = calloc(npkg, sizeof *n->pkgs);
    n->seen = calloc(n->ndirs ? n->ndirs : 1, 1);
    if (!n->pkgs || !n->seen) return fail_open(n, why, why_size, "out of memory"), NULL;
    for (uint32_t i = 0; i < npkg; i++) {
        const uint8_t *pr = t + 0x30 + (uint64_t)i * 0x40;
        NupPackage *p = &n->pkgs[i];
        p->title_id = rd64(pr);
        uint32_t root = rd32(pr + 8);
        p->exefs = rd32(pr + 12), p->romfs = rd32(pr + 16), p->version = rd32(pr + 20), p->kind = pr[24];
        p->standalone = pr[25] & 1;
        if (root >= n->ndirs || (p->exefs != NONE && p->exefs >= n->ndirs) || (p->romfs != NONE && p->romfs >= n->ndirs) ||
            p->kind > 4 || (pr[25] & ~1))
            return fail_open(n, why, why_size, "the .nup's package table is malformed, or from a newer format"), NULL;
        int64_t main = p->exefs != NONE ? find_file(n, p->exefs, "main") : -1;
        if (main >= 0 && rd64(file_rec(n, (uint64_t)main) + 8) >= 0x60) {
            uint8_t head[0x60];
            Prefix pf = {head, 0};
            if (!file_stream(n, (uint64_t)main, sizeof head, prefix_sink, &pf, why, why_size)) return nup_close(n), NULL;
            memcpy(p->main_build_id, head + 0x40, 32);
            p->has_main = true;
        }
    }
    return n;
}

int nup_count(const Nup *n) { return (int)n->npkg; }
const NupPackage *nup_package(const Nup *n, int i) { return i >= 0 && (uint32_t)i < n->npkg ? &n->pkgs[i] : NULL; }

void nup_close(Nup *n) {
    if (!n) return;
    if (n->f) fclose(n->f);
    free(n->toc), free(n->pkgs), free(n->seen), free(n);
}

// ---------------------------------------------------------------- writing a package's trees
typedef struct {
    Nup *n;
    NupProgress progress;
    uint64_t done, total;
    char *why;
    size_t why_size;
} Walk;

// (like write_tree, each directory once: a table whose directories list the next one twice, 64 levels deep, would
// otherwise be walked about 2^64 times here, before write_tree refuses it. Such a tree is counted short; write_tree
// then fails on it.)
static uint64_t tree_bytes(const Nup *n, uint32_t d, int depth) {
    if (d == NONE || depth > 64 || n->seen[d]) return 0;
    n->seen[d] = 1;
    const uint8_t *dr = dir_rec(n, d);
    uint64_t first = rd32(dr + 8), count = rd32(dr + 12), sum = 0;
    for (uint64_t s = first; s < first + count; s++) {
        uint32_t id = child(n, s);
        sum += id < n->ndirs ? tree_bytes(n, id, depth + 1) : rd64(file_rec(n, id - n->ndirs) + 8);
    }
    return sum;
}

uint64_t nup_bytes(const Nup *n, int i) {
    const NupPackage *p = nup_package(n, i);
    if (!p) return 0;
    memset(n->seen, 0, n->ndirs ? n->ndirs : 1);
    return tree_bytes(n, p->exefs, 0) + tree_bytes(n, p->romfs, 0);
}

typedef struct {
    FILE *out;
    Sha256 sha;
    Walk *w;
} FileOut;
static bool file_sink(void *ctx, const uint8_t *data, size_t len) {
    FileOut *o = ctx;
    if (fwrite(data, 1, len, o->out) != len) return false;
    sha_update(&o->sha, data, len);
    o->w->done += len;
    if (o->w->progress) o->w->progress(o->w->done, o->w->total);
    return true;
}

static bool write_file(Walk *w, uint64_t fi, const char *path) {
    const uint8_t *fr = file_rec(w->n, fi);
    FileOut o = {.out = fopen(path, "wb"), .w = w};
    if (!o.out) {
        snprintf(w->why, w->why_size, "couldn't write %s (is the drive full?)", path);
        return false;
    }
    sha_init(&o.sha);
    bool ok = file_stream(w->n, fi, rd64(fr + 8), file_sink, &o, w->why, w->why_size);
    if (fclose(o.out)) ok = false;
    uint8_t hash[32];
    sha_final(&o.sha, hash);
    if (ok && memcmp(hash, fr + 0x20, 32)) {
        snprintf(w->why, w->why_size, "a file in the .nup is damaged (SHA-256 of %s)", path);
        ok = false;
    }
    if (!ok && !w->why[0]) snprintf(w->why, w->why_size, "couldn't write %s (is the drive full?)", path);
    return ok;
}

static bool write_tree(Walk *w, uint32_t d, const char *dir, int depth) {
    Nup *n = w->n;
    if (depth > 64 || n->seen[d]) {
        snprintf(w->why, w->why_size, "the .nup's folder tree is malformed");
        return false;
    }
    n->seen[d] = 1;
    if (nup_mkdir(dir) && errno != EEXIST) {
        snprintf(w->why, w->why_size, "couldn't make the folder %s", dir);
        return false;
    }
    const uint8_t *dr = dir_rec(n, d);
    uint64_t first = rd32(dr + 8), count = rd32(dr + 12);
    for (uint64_t s = first; s < first + count; s++) {
        uint32_t id = child(n, s);
        const uint8_t *rec = id < n->ndirs ? dir_rec(n, id) : file_rec(n, id - n->ndirs);
        char name[512], path[1200];
        if (!node_name(n, rec, name, sizeof name)) {
            snprintf(w->why, w->why_size, "the .nup holds a file name that can't be used safely");
            return false;
        }
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, name) >= sizeof path) {
            snprintf(w->why, w->why_size, "a path in the .nup is too long for this folder");
            return false;
        }
        if (!(id < n->ndirs ? write_tree(w, id, path, depth + 1) : write_file(w, id - n->ndirs, path))) return false;
    }
    return true;
}

bool nup_extract(Nup *n, int i, const char *out_dir, NupProgress progress, char *why, size_t why_size) {
    why[0] = 0;
    const NupPackage *p = nup_package(n, i);
    if (!p) return snprintf(why, why_size, "no such package in the .nup"), false;
    Walk w = {n, progress, 0, nup_bytes(n, i), why, why_size};
    char path[1200];
    memset(n->seen, 0, n->ndirs ? n->ndirs : 1);
    if (nup_mkdir(out_dir) && errno != EEXIST) return snprintf(why, why_size, "couldn't make the folder %s", out_dir), false;
    snprintf(path, sizeof path, "%s/exefs", out_dir);
    if (p->exefs != NONE && !write_tree(&w, p->exefs, path, 0)) return false;
    snprintf(path, sizeof path, "%s/romfs", out_dir);
    if (p->romfs != NONE && !write_tree(&w, p->romfs, path, 0)) return false;
    return true;
}
