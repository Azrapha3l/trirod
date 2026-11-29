// A stand-in for RecompLauncher's side of the Recomp Achievements channel, for scripted game runs (Windows):
// serves the pipe named in RL_SESSION, logs every line the game sends (with the time), and with --quiet tells the game
// that the launcher shows the toasts. Serves one connection after another until --seconds pass.
//   clang tools/fake_recomplauncher.c -o build/fake_recomplauncher.exe
//   build/fake_recomplauncher.exe <pipe name> <log file> [--quiet] [--seconds N]
// then start the game with RL_SESSION=<pipe name>.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>

static void stamp(FILE *f, const char *what) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_s(&tm, &t);
    fprintf(f, "%02d:%02d:%02d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, what);
    fflush(f);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <pipe name> <log> [--quiet] [--seconds N]\n", argv[0]); return 2; }
    bool quiet = false;
    int seconds = 600;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--quiet")) quiet = true;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
    }
    FILE *log = fopen(argv[2], "w");
    if (!log) return 1;
    char path[300];
    snprintf(path, sizeof path, "\\\\.\\pipe\\%s", argv[1]);
    ULONGLONG end = GetTickCount64() + (ULONGLONG)seconds * 1000;
    while (GetTickCount64() < end) {
        HANDLE h = CreateNamedPipeA(path, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE,
                                    4, 65536, 65536, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) { stamp(log, "CreateNamedPipe failed"); return 1; }
        OVERLAPPED ov = {0};
        ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
        BOOL ok = ConnectNamedPipe(h, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            while (WaitForSingleObject(ov.hEvent, 200) == WAIT_TIMEOUT && GetTickCount64() < end) {}
            DWORD dummy;
            ok = GetOverlappedResult(h, &ov, &dummy, FALSE);
        } else if (!ok && GetLastError() == ERROR_PIPE_CONNECTED) ok = TRUE;
        if (!ok) { CloseHandle(h); break; }
        stamp(log, "connected");
        if (quiet) {
            OVERLAPPED wo = {0};
            wo.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            DWORD w;
            if (!WriteFile(h, "{\"t\":\"quiet\"}\n", 14, NULL, &wo)) GetOverlappedResult(h, &wo, &w, TRUE);
            CloseHandle(wo.hEvent);
            stamp(log, "sent quiet");
        }
        char buf[65536];
        size_t have = 0;
        for (;;) {
            OVERLAPPED ro = {0};
            ro.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
            DWORD r = 0;
            if (!ReadFile(h, buf + have, (DWORD)(sizeof buf - 1 - have), NULL, &ro) && GetLastError() != ERROR_IO_PENDING) {
                CloseHandle(ro.hEvent);
                break;
            }
            while (WaitForSingleObject(ro.hEvent, 200) == WAIT_TIMEOUT && GetTickCount64() < end) {}
            BOOL got = GetOverlappedResult(h, &ro, &r, FALSE);
            CloseHandle(ro.hEvent);
            if (!got || !r) break;
            have += r;
            buf[have] = 0;
            char *nl;
            while ((nl = strchr(buf, '\n'))) {
                *nl = 0;
                stamp(log, buf);
                size_t used = (size_t)(nl + 1 - buf);
                memmove(buf, nl + 1, have - used + 1), have -= used;
            }
        }
        stamp(log, "disconnected");
        CloseHandle(h);
    }
    fclose(log);
    return 0;
}
