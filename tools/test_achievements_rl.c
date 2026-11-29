// RecompLauncher's achievement channel (runtime/achievements_rl.c) against a pipe server standing in for the launcher
// (Windows). Checks: hello arrives first, queued lines (casual before the connection, event, save_loaded) arrive in
// order, "quiet" from the launcher is seen, and the game's calls never wait on the pipe (a launcher that doesn't read).
//   clang -Iruntime tools/test_achievements_rl.c runtime/achievements_rl.c -o build/test_achievements_rl.exe
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "achievements.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static HANDLE server(const char *name, DWORD buf) {
    char path[256];
    snprintf(path, sizeof path, "\\\\.\\pipe\\%s", name);
    return CreateNamedPipeA(path, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 4, buf, buf, 0, NULL);
}

// read until n newlines arrived or timeout_ms passed
static int read_lines(HANDLE h, char *out, size_t cap, int n, int timeout_ms) {
    size_t have = 0;
    int lines = 0;
    for (int t = 0; t < timeout_ms && lines < n; t += 10) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL)) break;
        if (!avail) { Sleep(10); continue; }
        DWORD r = 0;
        if (!ReadFile(h, out + have, (DWORD)(cap - 1 - have), &r, NULL)) break;
        have += r;
        out[have] = 0;
        lines = 0;
        for (char *p = out; (p = strchr(p, '\n')); p++) lines++;
    }
    out[have] = 0;
    return lines;
}

int main(void) {
    char name[64];
    snprintf(name, sizeof name, "trirod-test-%lu", GetCurrentProcessId());
    HANDLE h = server(name, 65536);
    CHECK(h != INVALID_HANDLE_VALUE, "CreateNamedPipe %lu", GetLastError());
    char env[128];
    snprintf(env, sizeof env, "RL_SESSION=%s", name);
    _putenv(env);

    rl_casual("cheats");  // (before the channel is up: queued)
    rl_init("trirod");
    CHECK(ConnectNamedPipe(h, NULL) || GetLastError() == ERROR_PIPE_CONNECTED, "ConnectNamedPipe %lu", GetLastError());
    DWORD w;
    WriteFile(h, "{\"t\":\"quiet\"}\n", 14, &w, NULL);  // (the launcher always sends it while achievements are on)
    rl_save_loaded(100);
    rl_event("first_echo", 200);

    char buf[4096];
    int n = read_lines(h, buf, sizeof buf, 4, 5000);
    printf("%s", buf);
    CHECK(n == 4, "got %d lines, want 4", n);
    CHECK(!strncmp(buf, "{\"t\":\"hello\",\"sdk\":1,", 21), "hello first");
    const char *c = strstr(buf, "casual"), *s = strstr(buf, "save_loaded"), *e = strstr(buf, "first_echo");
    CHECK(c && s && e && c < s && s < e, "casual, save_loaded, event in order");
    for (int t = 0; t < 2000 && !rl_quiet(); t += 10) Sleep(10);
    CHECK(rl_quiet(), "quiet seen");
    CHECK(rl_connected(), "connected");

    // the launcher stops reading: the game's calls must still return at once
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    for (int i = 0; i < 2000; i++) rl_event("flood_with_a_long_name_to_fill_the_pipe_buffer_quickly", (uint64_t)i);
    QueryPerformanceCounter(&b);
    double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
    CHECK(ms < 200, "2000 calls took %.1f ms", ms);
    printf("%s (2000 queued calls: %.2f ms)\n", fails ? "FAILED" : "PASS", ms);
    return fails ? 1 : 0;
}
