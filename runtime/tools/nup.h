// The player's .nup package (NUP v1, https://github.com/a55uka/nup SPEC.md): one unencrypted file with a Switch
// game's ExeFS and RomFS trees - the base game, its updates and DLC, each a package of its own. Files are stored raw
// or as one zstd frame each (third_party/zstd). No keys are involved anywhere: trbuild reads the package in place and
// writes the chosen packages' trees into the same exefs/ and romfs/ folders an extracted copy of the game has.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { NUP_BASE = 0, NUP_UPDATE = 1, NUP_ADDON = 2 };

typedef struct {
    uint64_t title_id;      // as the dump has it (an update: the base program's ID, or that ID | 0x800)
    uint32_t version;       // NCM title version (opaque: only for logs)
    uint8_t kind;           // NUP_BASE / NUP_UPDATE / NUP_ADDON (reserved kinds are refused by nup_open)
    bool standalone;        // an update packed without its base
    bool has_main;          // exefs/main is there: main_build_id is its NSO module ID (bytes 0x40..0x60)
    uint8_t main_build_id[32];
    uint32_t exefs, romfs;  // (directory indexes, or 0xFFFFFFFF)
} NupPackage;

typedef struct Nup Nup;

// Whether the file starts with the NUP v1 magic (any extension).
bool nup_is(const char *path);
// Reads and checks the superblock and table of contents (SHA-256, every offset and size, codecs, kinds) and each
// package's main build ID; reads no file data beyond main's first bytes. NULL = not a usable .nup (why).
Nup *nup_open(const char *path, char *why, size_t why_size);
int nup_count(const Nup *n);
const NupPackage *nup_package(const Nup *n, int i);
// Bytes of file data in a package's exefs and romfs trees (for progress).
uint64_t nup_bytes(const Nup *n, int i);
// Writes package i's exefs tree into <out_dir>/exefs and its romfs tree into <out_dir>/romfs, over what is there
// (an update after its base: each of its files replaces the base's). Every file is checked against its SHA-256.
// progress (may be NULL): bytes written so far and nup_bytes. false = failed (why).
typedef void (*NupProgress)(uint64_t done, uint64_t total);
bool nup_extract(Nup *n, int i, const char *out_dir, NupProgress progress, char *why, size_t why_size);
void nup_close(Nup *n);

// (tests) SHA-256 of a buffer
void nup_sha256(const void *data, size_t len, uint8_t out[32]);

#ifdef __cplusplus
}
#endif
