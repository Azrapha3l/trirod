// Tests for runtime/tools/nup.c (the .nup reader): SHA-256 (FIPS 180-2 vectors), and with a .nup packed by the
// official tool: its packages, and each package's trees written out (tools/test_nup.sh compares them with the folders
// it was packed from). Build and run: tools/test_nup.sh
//
//   test_nup                         SHA-256 vectors
//   test_nup info <nup>              one line per package: index kind title-id main-build-id(8 bytes, hex or -)
//   test_nup extract <nup> <i> <out> package i into <out>/exefs and <out>/romfs (over what is there)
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
    printf("%s\n", fails ? "FAILED" : "all passed");
    return fails != 0;
}
