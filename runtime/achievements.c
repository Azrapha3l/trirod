// Achievements: read from the game's own save data while it plays, reported to RecompLauncher (achievements_rl.c).
//
// The game keeps its save data in an object laid out exactly like a save file's main.bin: the header ("S4", version,
// size), then chunks (2-character tag, version, CRC32 of the chunk's name, size): Lc, Pl, Cp (echoes), Fg (flags), ...
// The object's constructor reports it (tools/patches.py _save_image -> rt_save_image). Saving writes that image to
// main.bin; loading a save reads main.bin into it.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "achievements.h"
#include "hle.h"
#include "rt.h"

#define MAX_IMAGES 16
static _Atomic uint64_t images[MAX_IMAGES];  // every save-data object constructed so far
static pthread_mutex_t images_lock = PTHREAD_MUTEX_INITIALIZER;

void rt_save_image(uint64_t obj) {
    pthread_mutex_lock(&images_lock);
    int i = 0;
    while (i < MAX_IMAGES && images[i] && images[i] != obj) i++;
    if (i < MAX_IMAGES && !images[i]) {
        images[i] = obj;
        LOG_VERBOSE("[ach] save-data object %d at %llx\n", i, (unsigned long long)obj);
    }
    pthread_mutex_unlock(&images_lock);
}

// ---- the game's tables (RomFS datasheets/*.gsheet), read from the player's own copy
// Layout (measured): "gsht", u32 2; +0x18 u32 field count; +0x20 u64 rows offset, u32 row count, u32 row size; field
// descriptors from +0x30, 0x30 bytes each: u64 name offset, u64 type-name offset, u8 kind, u8, u16, u16 offset in the
// row (+0x14), u16 size, u16 struct size, u16 sub-field count (+0x1a, inline structs), u64 sub-field descriptors (+0x20). Strings in a
// row are u64 offsets from the start of the file.
typedef struct {
    uint8_t *d;
    uint64_t size, rows;
    uint32_t nrows, rsize;
} Sheet;

static bool sheet_load(Sheet *s, const char *path) {
    uint64_t off, size;
    memset(s, 0, sizeof *s);
    if (!romfs_file_info(path, &off, &size) || size < 0x60) return false;
    uint8_t *d = malloc(size + 1);
    if (!d || romfs_read_bytes(off, d, size) != (ssize_t)size) { free(d); return false; }
    d[size] = 0;
    memcpy(&s->rows, d + 0x20, 8), memcpy(&s->nrows, d + 0x28, 4), memcpy(&s->rsize, d + 0x2c, 4);
    if (memcmp(d, "gsht", 4) || s->rsize < 8 || s->rows + (uint64_t)s->nrows * s->rsize > size) {
        free(d);
        return false;
    }
    s->d = d, s->size = size;
    return true;
}
static const char *sheet_cstr(const Sheet *s, uint64_t p) { return p && p < s->size ? (const char *)s->d + p : ""; }
// a field's offset in the row: "name" or "struct.name" (one level of inline struct); -1 if missing
static int sheet_field(const Sheet *s, const char *path) {
    uint32_t nf;
    memcpy(&nf, s->d + 0x18, 4);
    uint64_t at = 0x30;
    int base = 0;
    const char *dot = strchr(path, '.');
    for (int level = 0; level < 2; level++) {
        size_t len = dot && level == 0 ? (size_t)(dot - path) : strlen(path);
        int found = -1;
        for (uint32_t i = 0; i < nf && at + (i + 1) * 0x30ull <= s->size; i++) {
            const uint8_t *f = s->d + at + i * 0x30ull;
            uint64_t nm, sub;
            uint16_t off, nsub;
            memcpy(&nm, f, 8), memcpy(&off, f + 0x14, 2), memcpy(&nsub, f + 0x1a, 2), memcpy(&sub, f + 0x20, 8);
            const char *n = sheet_cstr(s, nm);
            if (strlen(n) != len || strncmp(n, path, len)) continue;
            if (level == 1 || !dot) return base + off;
            base += off, at = sub, nf = nsub, found = 1;
            break;
        }
        if (found < 0) return -1;
        path = dot + 1;
    }
    return -1;
}
static const char *sheet_str(const Sheet *s, uint32_t row, int field) {
    uint64_t p;
    memcpy(&p, s->d + s->rows + (uint64_t)row * s->rsize + field, 8);
    return sheet_cstr(s, p);
}
static int32_t sheet_int(const Sheet *s, uint32_t row, int field) {
    int32_t v;
    memcpy(&v, s->d + s->rows + (uint64_t)row * s->rsize + field, 4);
    return v;
}

// an array field: its elements (u64 offset, u64 count in the row) and their size (the field's struct size, +0x18)
static uint64_t sheet_array(const Sheet *s, uint32_t row, const char *name, uint32_t *count, uint32_t *elem) {
    uint32_t nf;
    memcpy(&nf, s->d + 0x18, 4);
    for (uint32_t i = 0; i < nf && 0x30 + (i + 1) * 0x30ull <= s->size; i++) {
        const uint8_t *f = s->d + 0x30 + i * 0x30ull;
        uint64_t nm, p, n;
        uint16_t off, esz;
        memcpy(&nm, f, 8), memcpy(&off, f + 0x14, 2), memcpy(&esz, f + 0x18, 2);
        if (strcmp(sheet_cstr(s, nm), name)) continue;
        memcpy(&p, s->d + s->rows + (uint64_t)row * s->rsize + off, 8);
        memcpy(&n, s->d + s->rows + (uint64_t)row * s->rsize + off + 8, 8);
        if (!esz || p + n * esz > s->size) return 0;
        *count = (uint32_t)n, *elem = esz;
        return p;
    }
    return 0;
}

// GlobalFlags.gsheet: the flag names, in row order
static Sheet flags_sheet;
static const char **flag_names;
static uint32_t nflags;

static bool load_flag_names(void) {
    if (!sheet_load(&flags_sheet, "region_common/datasheets/GlobalFlags.gsheet")) return false;
    int f = sheet_field(&flags_sheet, "mLabel");
    if (f < 0) return false;
    nflags = flags_sheet.nrows;
    flag_names = calloc(nflags, sizeof *flag_names);
    for (uint32_t i = 0; i < nflags; i++) flag_names[i] = sheet_str(&flags_sheet, i, f);
    LOG("[ach] %u global flags\n", nflags);
    return true;
}

// ---- save image access
static bool image_ok(uint64_t img) {
    return img && LD16(img) == 0x3453 && LD32(img + 8) > 0x60 && LD32(img + 8) < 0x100000;
}
// the chunk with this tag (offset from the image), or 0
static uint32_t chunk(uint64_t img, const char tag[2]) {
    uint32_t size = LD32(img + 8);
    for (uint32_t o = 0x50; o + 16 <= size;) {
        uint32_t sz = LD32(img + o + 8);
        if (LD8(img + o) == (uint8_t)tag[0] && LD8(img + o + 1) == (uint8_t)tag[1]) return o;
        if (!sz) break;
        o += sz;
    }
    return 0;
}

// ---- EOWRECOMP_ACH_TRACE=1: every change in any save-data object (by chunk and offset: Fg bits by flag name), and
// every main.bin read / write with the game's buffer
static bool trace;
static uint8_t *snap[MAX_IMAGES];
static uint32_t snap_size[MAX_IMAGES];

static void trace_change(int i, uint64_t img, uint32_t at, uint32_t len) {
    uint32_t o = 0x50, size = LD32(img + 8);  // the chunk holding it
    while (o + 16 <= size && LD32(img + o + 8) && o + LD32(img + o + 8) <= at) o += LD32(img + o + 8);
    char tag[3] = {(char)LD8(img + o), (char)LD8(img + o + 1), 0};
    if (at < 0x50) tag[0] = 'h', tag[1] = 'd', o = 0;
    const uint8_t *cur = (const uint8_t *)(uintptr_t)(img + at), *old = snap[i] + at;
    if (tag[0] == 'F' && tag[1] == 'g' && at >= o + 20) {
        uint32_t n = LD32(img + o + 16);
        for (uint32_t b = 0; b < len; b++)
            for (int k = 0; k < 8; k++)
                if ((cur[b] ^ old[b]) >> k & 1) {
                    uint32_t idx = (at + b - o - 20) * 8 + k;
                    if (idx < n)
                        LOG("[ach] trace: object %d Fg flag %u (%s) -> %d\n", i, idx, idx < nflags ? flag_names[idx] : "?",
                            cur[b] >> k & 1);
                    else LOG("[ach] trace: object %d Fg+%#x bit %d -> %d\n", i, at + b - o, k, cur[b] >> k & 1);
                }
        return;
    }
    char hex[3 * 32 + 1] = "", was[3 * 32 + 1] = "";
    for (uint32_t b = 0; b < len && b < 32; b++)
        snprintf(hex + 3 * b, 4, "%02x ", cur[b]), snprintf(was + 3 * b, 4, "%02x ", old[b]);
    LOG("[ach] trace: object %d %s+%#x (%u bytes): %s<- %s\n", i, tag, at - o, len, hex, was);
}

static void trace_frame(void) {
    for (int i = 0; i < MAX_IMAGES && images[i]; i++) {
        uint64_t img = images[i];
        if (!image_ok(img)) continue;
        uint32_t size = LD32(img + 8);
        const uint8_t *cur = (const uint8_t *)(uintptr_t)img;
        if (!snap[i] || snap_size[i] != size) {
            free(snap[i]);
            snap[i] = malloc(size), snap_size[i] = size;
            memcpy(snap[i], cur, size);
            LOG("[ach] trace: object %d %llx, %u bytes\n", i, (unsigned long long)img, size);
            continue;
        }
        for (uint32_t a = 0; a < size;) {  // changed runs (gaps under 8 bytes joined)
            if (cur[a] == snap[i][a]) { a++; continue; }
            uint32_t e = a + 1, last = a;
            while (e < size && e - last < 8) { if (cur[e] != snap[i][e]) last = e; e++; }
            trace_change(i, img, a, last + 1 - a);
            memcpy(snap[i] + a, cur + a, last + 1 - a);
            a = last + 1;
        }
    }
}

// ---- what the conditions read (offsets from the chunk's start: the 16-byte chunk header included)
// Pl (the save-load init v1.0.0 f_70020d5aa0 copies it into the player): +0x10 u32 rupees, +0x14 i16 life (quarter
// hearts), +0x16 u16 heart containers (one bit each), +0x18 u64 Pieces of Heart (one bit each), +0x20 u32 upgrade
// bits (f_70021d5070, the Might Crystals left: 0x20/0x40 sword Lv. 2/3, 0x100/0x200 bow, 0x800/0x1000 bombs,
// 0x2000/0x4000/0x8000 energy gauge levels).
// Cp: +0x10 u32 echoes learned, +0x14 the selected one, +0x20 the learned ones' CRC32s (newest first).
// Sr: a "C*" sub-chunk header (+0x1c: stamps so far), then one "St" sub-chunk (0x20 bytes) per Stamp Stand slot, its
// +0x10 the CRC32 of the stamped stand's key (Stamp.gsheet), 0 while empty.
static uint32_t popcount64(uint64_t v) { return (uint32_t)__builtin_popcountll(v); }
// the game's name hash: zlib's CRC32 of the name (matches its save's echo and stamp entries)
static uint32_t crc32_str(const char *s) {
    uint32_t c = 0xffffffffu;
    for (; *s; s++) {
        c ^= (uint8_t)*s;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

// CopyableActor.gsheet: every echo (mSymbol) and whether it's a monster (mUi.mCategory 0) or an object (1). Rows
// without a glossary name (v1.1.0's RollingPoleSide: the side view of the Spiked Roller) aren't echoes of their own.
typedef struct { uint32_t crc; bool monster; } Echo;
static Echo *echo_table;
static uint32_t nechoes;

static void load_echoes(void) {
    Sheet s;
    if (!sheet_load(&s, "region_common/datasheets/CopyableActor.gsheet")) return;
    int sym = sheet_field(&s, "mSymbol"), cat = sheet_field(&s, "mUi.mCategory"), name = sheet_field(&s, "mUi.mNameLabel");
    if (sym < 0 || cat < 0 || name < 0) return;
    echo_table = calloc(s.nrows, sizeof *echo_table);
    for (uint32_t i = 0; i < s.nrows; i++) {
        const char *n = sheet_str(&s, i, name), *colon = strchr(n, ':');
        if (!colon || !colon[1]) continue;
        const char *sy = sheet_str(&s, i, sym);
        echo_table[nechoes].crc = crc32_str(sy);
        echo_table[nechoes++].monster = sheet_int(&s, i, cat) == 0;
    }
    free(s.d);
    LOG("[ach] %u echoes\n", nechoes);
}
// ui/UiWarpSet.gsheet: the waypoints. Row "Field" lists the overworld's (mWarpDestInfo: level, location, mGameFlag
// = the flag set when it's activated); entries whose flag starts with "Test" are the developers' (a duplicate of a
// real one, or in a test level), not in the game's map.
static int32_t *waypoint_flags;
static uint32_t nwaypoints;
static int32_t flag_index(const char *name);

static void load_waypoints(void) {
    Sheet s;
    if (!sheet_load(&s, "region_common/datasheets/ui/UiWarpSet.gsheet")) return;
    int key = sheet_field(&s, "mKey");
    for (uint32_t r = 0; key >= 0 && r < s.nrows; r++) {
        if (strcmp(sheet_str(&s, r, key), "Field")) continue;
        uint32_t n = 0, esz = 0;
        uint64_t p = sheet_array(&s, r, "mWarpDestInfo", &n, &esz);
        if (!p || esz < 48) break;
        waypoint_flags = calloc(n, sizeof *waypoint_flags);
        for (uint32_t k = 0; k < n; k++) {
            uint64_t fl;
            memcpy(&fl, s.d + p + (uint64_t)k * esz + 32, 8);  // (mGameFlag)
            const char *name = sheet_cstr(&s, fl);
            if (!*name || !strncmp(name, "Test", 4)) continue;
            int32_t i = flag_index(name);
            if (i >= 0) waypoint_flags[nwaypoints++] = i;
        }
    }
    free(s.d);
    LOG("[ach] %u overworld waypoints\n", nwaypoints);
}

static const Echo *echo_find(uint32_t crc) {
    for (uint32_t i = 0; i < nechoes; i++)
        if (echo_table[i].crc == crc) return &echo_table[i];
    return NULL;
}

// ---- conditions (tools/achievements.csv, "condition"): terms joined by '&', all of them true; a term can be several
// alternatives joined by '|', any of them true ('|' binds tighter: "a|b&c" is (a or b) and c)
//   flag:<GlobalFlags name>   echo:<CopyableActor symbol>   all_echoes   all_waypoints
//   all_others (every other achievement here)
//   echoes>=N   monster_echoes>=N   rupees>=N   heart_pieces>=N   max_hearts>=N   stamps>=N   upgrades:<mask>
enum { T_FLAG, T_ECHO, T_ALL_ECHOES, T_ALL_WAYPOINTS, T_ALL_OTHERS, T_ECHOES, T_MONSTER_ECHOES, T_RUPEES, T_PIECES, T_MAX_HEARTS,
       T_STAMPS, T_UPGRADES };
typedef struct { int kind; uint32_t arg; bool or_next; } Term;  // (or_next: this one or the next term)
typedef struct {
    uint32_t id;
    const char *event, *title, *description;
    int points;
    const char *condition;
    Term terms[12];
    int nterms;
    bool ok;            // the condition parsed (and its names exist in this copy of the game)
    uint16_t seen_false;  // per save-data object: false at least once since the last save load (the false -> true rule)
    int64_t unlocked;   // when (Unix time), 0 = not yet (achievements.txt)
    bool sent;          // earned in this session: its event went to RecompLauncher
} Ach;
static Ach achs[] = {
#define ACH(id, ev, ti, de, pts, cond) {id, ev, ti, de, pts, cond},
#include "achievements_table.h"
#undef ACH
    // EOWRECOMP_ACH_TEST=<condition>: one more achievement (id 0, event "test", not in the menu), to see the whole path
    // fire in a scripted run on something the run can reach (achievements_frame fills in the condition)
    {0, "test", "Test achievement", "EOWRECOMP_ACH_TEST", 5, ""},
};
enum { NALL = sizeof achs / sizeof *achs, NACH = NALL - 1 };  // (NACH: without the test one)

static int32_t flag_index(const char *name) {
    for (uint32_t i = 0; i < nflags; i++)
        if (!strcmp(flag_names[i], name)) return (int32_t)i;
    return -1;
}

static void parse_conditions(void) {
    const char *test = getenv("EOWRECOMP_ACH_TEST");
    achs[NACH].condition = test ? test : "";
    for (int a = 0; a < NALL; a++) {
        Ach *h = &achs[a];
        char buf[512];
        snprintf(buf, sizeof buf, "%s", h->condition);
        h->ok = true;
        for (char *t = buf, *end; t && *t && h->nterms < 12; t = end) {
            end = t + strcspn(t, "&|");
            bool or_next = *end == '|';
            if (*end) *end++ = 0;
            else end = NULL;
            Term *m = &h->terms[h->nterms++];
            m->or_next = or_next;
            unsigned long v = 0;
            const char *ge = strstr(t, ">=");
            if (ge) v = strtoul(ge + 2, NULL, 10);
            if (!strncmp(t, "flag:", 5)) {
                int32_t i = flag_index(t + 5);
                m->kind = T_FLAG, m->arg = (uint32_t)i;
                if (i < 0) LOG("[ach] %u: no flag %s in this game\n", h->id, t + 5), h->ok = false;
            } else if (!strncmp(t, "echo:", 5)) {
                m->kind = T_ECHO, m->arg = crc32_str(t + 5);
                if (!echo_find(m->arg)) LOG("[ach] %u: no echo %s in this game\n", h->id, t + 5), h->ok = false;
            } else if (!strcmp(t, "all_echoes")) m->kind = T_ALL_ECHOES;
            else if (!strcmp(t, "all_waypoints")) {
                m->kind = T_ALL_WAYPOINTS;
                if (!nwaypoints) LOG("[ach] %u: no waypoint list in this game\n", h->id), h->ok = false;
            }
            else if (!strcmp(t, "all_others")) m->kind = T_ALL_OTHERS;
            else if (!strncmp(t, "echoes>=", 8)) m->kind = T_ECHOES, m->arg = (uint32_t)v;
            else if (!strncmp(t, "monster_echoes>=", 16)) m->kind = T_MONSTER_ECHOES, m->arg = (uint32_t)v;
            else if (!strncmp(t, "rupees>=", 8)) m->kind = T_RUPEES, m->arg = (uint32_t)v;
            else if (!strncmp(t, "heart_pieces>=", 14)) m->kind = T_PIECES, m->arg = (uint32_t)v;
            else if (!strncmp(t, "max_hearts>=", 12)) m->kind = T_MAX_HEARTS, m->arg = (uint32_t)v;
            else if (!strncmp(t, "stamps>=", 8)) m->kind = T_STAMPS, m->arg = (uint32_t)v;
            else if (!strncmp(t, "upgrades:", 9)) m->kind = T_UPGRADES, m->arg = (uint32_t)strtoul(t + 9, NULL, 16);
            else LOG("[ach] %u: unknown condition %s\n", h->id, t), h->ok = false;
        }
    }
}

// one save image's facts, read once per check
typedef struct {
    uint32_t fg, pl, cp, sr;  // chunk offsets (0: missing)
    uint32_t echoes, monster_echoes, known_echoes;
} Facts;

static bool flag_set(uint64_t img, const Facts *f, uint32_t i) {
    if (!f->fg || i >= LD32(img + f->fg + 0x10)) return false;
    return LD8(img + f->fg + 0x14 + i / 8) >> (i % 8) & 1;
}

static bool read_facts(uint64_t img, Facts *f) {
    memset(f, 0, sizeof *f);
    f->fg = chunk(img, "Fg"), f->pl = chunk(img, "Pl"), f->cp = chunk(img, "Cp"), f->sr = chunk(img, "Sr");
    if (!f->fg || !f->pl || !f->cp) return false;
    uint32_t n = LD32(img + f->cp + 0x10), cap = (LD32(img + f->cp + 8) - 0x20) / 4;
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++) {  // (distinct echoes of this game's table)
        uint32_t crc = LD32(img + f->cp + 0x20 + 4 * i);
        const Echo *e = echo_find(crc);
        bool dup = false;
        for (uint32_t j = 0; j < i && !dup; j++) dup = LD32(img + f->cp + 0x20 + 4 * j) == crc;
        if (!e || dup) continue;
        f->echoes++;
        if (e->monster) f->monster_echoes++;
    }
    f->known_echoes = nechoes;
    return true;
}

static bool has_echo(uint64_t img, const Facts *f, uint32_t crc) {
    uint32_t n = LD32(img + f->cp + 0x10), cap = (LD32(img + f->cp + 8) - 0x20) / 4;
    for (uint32_t i = 0; i < n && i < cap; i++)
        if (LD32(img + f->cp + 0x20 + 4 * i) == crc) return true;
    return false;
}

static uint32_t stamps(uint64_t img, const Facts *f) {
    if (!f->sr) return 0;
    uint32_t n = 0, end = f->sr + LD32(img + f->sr + 8);
    for (uint32_t o = f->sr + 0x20; o + 0x20 <= end; o += 0x20)  // (Sr header, a "C*" header (+0x1c: count), "St"s)
        if (LD8(img + o) == 'S' && LD8(img + o + 1) == 't' && LD32(img + o + 0x10)) n++;
    return n;
}

static bool eval(const Ach *h, uint64_t img, const Facts *f, int depth) {
    if (!h->ok || !h->nterms) return false;
    bool any = false;  // (a run of alternatives: one true is enough)
    for (int t = 0; t < h->nterms; t++) {
        const Term *m = &h->terms[t];
        uint32_t pl = f->pl;
        bool v = false;
        switch (m->kind) {
        case T_FLAG: v = flag_set(img, f, m->arg); break;
        case T_ECHO: v = has_echo(img, f, m->arg); break;
        case T_ALL_ECHOES: v = f->known_echoes && f->echoes >= f->known_echoes; break;
        case T_ALL_WAYPOINTS:
            v = nwaypoints > 0;
            for (uint32_t k = 0; k < nwaypoints && v; k++) v = flag_set(img, f, (uint32_t)waypoint_flags[k]);
            break;
        case T_ECHOES: v = f->echoes >= m->arg; break;
        case T_MONSTER_ECHOES: v = f->monster_echoes >= m->arg; break;
        case T_RUPEES: v = LD32(img + pl + 0x10) >= m->arg; break;
        case T_PIECES: v = popcount64(LD64(img + pl + 0x18)) >= m->arg; break;
        case T_MAX_HEARTS: {  // (the save-load init's own formula: 3 + containers + pieces / 4, at most 20)
            uint32_t q = 12 + 4 * (uint32_t)__builtin_popcount(LD16(img + pl + 0x16)) + 4 * (popcount64(LD64(img + pl + 0x18)) / 4);
            v = (q > 0x50 ? 0x50 : q) / 4 >= m->arg;
            break;
        }
        case T_STAMPS: v = stamps(img, f) >= m->arg; break;
        case T_UPGRADES: v = (LD32(img + pl + 0x20) & m->arg) == m->arg; break;
        case T_ALL_OTHERS:
            v = depth == 0;
            for (int a = 0; a < NACH && v; a++)
                if (&achs[a] != h && achs[a].ok && achs[a].nterms) v = eval(&achs[a], img, f, depth + 1);
            break;
        }
        any |= v;
        if (h->terms[t].or_next) continue;
        if (!any) return false;
        any = false;
    }
    return true;
}

// ---- unlocks kept for the F1 menu's Achievements tab: <save folder>/achievements.txt, "<id> <unix time>" per line
// (the save folder: RecompLauncher backs it up with the saves)
extern const char *g_save_dir;  // (runtime/services/fs.c)
static void store_path(char *out, size_t n) {
    const char *dir = getenv("EOWRECOMP_SAVE_DIR");  // (as runtime/services/fs.c mounts it: test runs use a scratch copy)
    snprintf(out, n, "%s/achievements.txt", dir ? dir : g_save_dir);
}

static void store_load(void) {
    char p[1100];
    store_path(p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    unsigned id;
    long long t;
    while (fscanf(f, "%u %lld", &id, &t) == 2)  // (a hand-written "0 <time>" marks the test one: a test of "earned again")
        for (int a = 0; a < NALL; a++)
            if (achs[a].id == id && !achs[a].unlocked) achs[a].unlocked = t > 0 ? t : 1;
    fclose(f);
}

static void store_add(const Ach *h) {
    char p[1100];
    store_path(p, sizeof p);
    FILE *f = fopen(p, "ab");
    if (!f) { LOG("[ach] can't write %s\n", p); return; }
    fprintf(f, "%u %lld\n", h->id, (long long)h->unlocked);
    fclose(f);
}

// ---- the false -> true rule
// The game keeps several save-data objects (measured, v1.1.0: four at boot; a loaded save is copied into objects 0
// and 1, and object 1 is the one it plays on: its position and play time change every few frames). Each check reads
// every object that holds a whole save of this game (an object can also be a leftover the game reused for something
// else: those fail the check), and an achievement unlocks when its condition turns true in an object where it was
// seen false before. A save load (a main.bin read) starts over: every object must show the achievement false again,
// so loading a save that already has it never unlocks it (Recomp Achievements: "Memory rules can't fire from a loaded
// save"). The game copies the file into its objects a little after the read: for LOAD_GRACE frames nothing counts.
enum { LOAD_GRACE = 180 };
static _Atomic bool loaded;           // a save was just read: start over at the next check
static uint64_t frame_now, grace_until;
// toasts: unlocks waiting to be shown in turn (the menu draws the first one for TOAST_SECONDS)
enum { TOAST_MAX = 16 };
static const double TOAST_SECONDS = 6.0;
static int toast_q[TOAST_MAX], toast_head, toast_len;  // achs[] indices
static double toast_start;                             // when the first one began showing (0: not yet)
static pthread_mutex_t toast_lock = PTHREAD_MUTEX_INITIALIZER;
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}
static bool started, casual_sent;

void achievements_save_io(const char *path, uint64_t guest, uint64_t size, bool write) {
    const char *b = strrchr(path, '/');
    if (!strstr(b ? b : path, "main.bin")) return;
    if (trace) {
        int which = -1;
        for (int i = 0; i < MAX_IMAGES && images[i]; i++)
            if (guest == images[i]) which = i;
        LOG("[ach] trace: %s %s size %llu %s guest %llx (object %d)\n", write ? "write" : "read", path,
            (unsigned long long)size, write ? "from" : "into", (unsigned long long)guest, which);
    }
    if (!write) loaded = true;
}

// Earned (false -> true seen in this session). RecompLauncher gets the event every time, also for an achievement
// already in achievements.txt: one earned while playing without it (or on another account) then reaches it, and it
// ignores the ones it has ("Firing an event twice is fine; an achievement unlocks once"). The local record and the
// game's toast are for the first time only. Once per session: the launcher already has it after that.
static void earn(Ach *h) {
    h->sent = true;
    rl_event(h->event, frame_now);
    if (h->unlocked) {
        LOG("[ach] earned again %u \"%s\" (%s): sent to RecompLauncher, already unlocked here\n", h->id, h->title, h->event);
        return;
    }
    h->unlocked = (int64_t)time(NULL);
    if (h->id) store_add(h);  // (the test one isn't kept)
    LOG("[ach] unlocked %u \"%s\" (%s)\n", h->id, h->title, h->event);
    pthread_mutex_lock(&toast_lock);
    if (toast_len < TOAST_MAX) toast_q[(toast_head + toast_len++) % TOAST_MAX] = (int)(h - achs);
    pthread_mutex_unlock(&toast_lock);
}

// a whole save of this game: the flag count is this copy's GlobalFlags rows, and the echo list fits its chunk
static bool image_whole(uint64_t img, Facts *f) {
    if (!image_ok(img) || !read_facts(img, f)) return false;
    return LD32(img + f->fg + 0x10) == nflags && LD32(img + f->cp + 0x10) <= (LD32(img + f->cp + 8) - 0x20) / 4;
}

static void check(void) {
    if (loaded) {
        loaded = false;
        rl_save_loaded(frame_now);
        grace_until = frame_now + LOAD_GRACE;
        for (int a = 0; a < NALL; a++) achs[a].seen_false = 0;
    }
    if (frame_now < grace_until) return;
    static uint64_t traced;  // (EOWRECOMP_ACH_TRACE: every condition's value, once after a load or at the start)
    bool show = trace && traced != grace_until + 1;
    traced = grace_until + 1;
    for (int i = 0; i < MAX_IMAGES && images[i]; i++) {
        Facts f;
        uint64_t img = images[i];
        if (!image_whole(img, &f)) continue;
        if (show) {
            char line[1024];
            int o = snprintf(line, sizeof line, "[ach] trace: object %d (%u echoes, %u monsters, %u rupees):", i,
                             f.echoes, f.monster_echoes, LD32(img + f.pl + 0x10));
            for (int a = 0; a < NACH && o < (int)sizeof line - 8; a++)
                if (achs[a].ok) o += snprintf(line + o, sizeof line - o, " %u=%d", achs[a].id, eval(&achs[a], img, &f, 0));
            LOG("%s\n", line);
        }
        for (int a = 0; a < NALL; a++) {
            Ach *h = &achs[a];
            if (!h->ok || h->sent) continue;
            if (!eval(h, img, &f, 0)) h->seen_false |= (uint16_t)(1u << i);
            else if (h->seen_false >> i & 1) earn(h);
        }
    }
}

void achievements_frame(uint64_t frame) {
    frame_now = frame;
    if (!started) {
        trace = getenv("EOWRECOMP_ACH_TRACE") && atoi(getenv("EOWRECOMP_ACH_TRACE"));
        if (!load_flag_names()) return;  // (the RomFS opens a few frames in)
        load_echoes();
        load_waypoints();
        parse_conditions();
        store_load();
        int n = 0;
        for (int a = 0; a < NACH; a++) n += achs[a].ok;
        LOG("[ach] %d achievements tracked\n", n);
        rl_init("trirod");
        started = true;
    }
    rl_poll();
    if (!casual_sent && g_cheats & (CHEAT_RUPEES | CHEAT_HEALTH | CHEAT_ENERGY | CHEAT_MIGHT)) {
        rl_casual("cheats");  // (unlocks from now on can't be Ranked; they still unlock)
        casual_sent = true;
    }
    if (trace && frame % 10 == 0) trace_frame();
    if (frame % 30 == 0) check();
}

// ---- the F1 menu's Achievements tab and the unlock toast (runtime/ui/menu.mm)
int achievements_count(void) { return NACH; }
bool achievements_get(int i, AchInfo *out) {
    if (i < 0 || i >= NACH) return false;
    const Ach *h = &achs[i];
    out->id = h->id, out->title = h->title, out->description = h->description, out->points = h->points;
    out->tracked = h->ok, out->unlocked = h->unlocked;
    return true;
}
// the toast to draw now (render thread): false when none, or when RecompLauncher shows its own ("quiet")
bool achievements_toast(AchInfo *out, float *age) {
    pthread_mutex_lock(&toast_lock);
    double t = now_s();
    if (toast_len && toast_start && t - toast_start >= TOAST_SECONDS)  // (this one is done: the next)
        toast_head = (toast_head + 1) % TOAST_MAX, toast_len--, toast_start = 0;
    bool on = toast_len > 0;
    if (on) {
        if (!toast_start) toast_start = t;
        const Ach *h = &achs[toast_q[toast_head]];
        out->id = h->id, out->title = h->title, out->description = h->description, out->points = h->points;
        out->tracked = h->ok, out->unlocked = h->unlocked;
        *age = (float)(t - toast_start);
    }
    pthread_mutex_unlock(&toast_lock);
    return on && !rl_quiet();
}

RT_ON_RESET(achievements_reset) {  // (reboot: the objects were guest memory)
    for (int i = 0; i < MAX_IMAGES; i++) images[i] = 0, free(snap[i]), snap[i] = NULL;
    loaded = false;
    for (int a = 0; a < NALL; a++) achs[a].seen_false = 0;
}
