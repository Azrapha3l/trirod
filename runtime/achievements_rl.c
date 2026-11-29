// RecompLauncher's achievement channel (Recomp Achievements, docs/SPEC.md version 1 of
// https://github.com/elripalda/RecompAchievements): RecompLauncher starts the game with RL_SESSION naming a pipe
// (Windows: \\.\pipe\RecompLauncher-<session>) or a Unix socket; both sides send one JSON object per line.
//
// This is an "events" port: the runtime decides when an achievement is earned (achievements.c) and sends its event name.
// The SDK's rl_achievements.c also runs rcheevos memory rules, which an events port never receives, so the few messages
// used here are written directly, the way the SDK writes them: hello, event, save_loaded, casual. From the launcher only
// "quiet" matters (it shows the toasts: the game's own stay hidden).
//
// All pipe / socket I/O runs on a thread of its own (rl_thread): the frame thread only queues lines. A blocking write
// on the render thread froze the game when the other end wasn't reading (a test launcher that wrote "quiet" into a
// pipe without buffers and waited for it to be read: both sides waited).
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "achievements.h"
#include "rt.h"

#ifdef _WIN32
#include <windows.h>
static HANDLE pipe_h = INVALID_HANDLE_VALUE;
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
static int sock = -1;
#endif

static _Atomic bool connected;
static _Atomic bool quiet;
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
enum { QMAX = 64 };
static char *queue[QMAX];  // lines waiting for the thread (a full queue drops the newest: the launcher is gone)
static int q_head, q_len;
static char session[512], game_id[128];

bool rl_connected(void) { return connected; }
bool rl_quiet(void) { return quiet; }

static void rl_close(void) {
#ifdef _WIN32
    if (pipe_h != INVALID_HANDLE_VALUE) CloseHandle(pipe_h);
    pipe_h = INVALID_HANDLE_VALUE;
#else
    if (sock >= 0) close(sock);
    sock = -1;
#endif
    if (connected) LOG("[ach] RecompLauncher channel closed\n");
    connected = false;
}

static bool write_line(const char *line) {  // (rl_thread)
    size_t n = strlen(line);
#ifdef _WIN32
    DWORD w = 0;
    return WriteFile(pipe_h, line, (DWORD)n, &w, NULL) && w == n;
#else
    return send(sock, line, n, MSG_NOSIGNAL) == (ssize_t)n;
#endif
}

static void rl_send(const char *line) {  // line: one JSON object, no newline
    static int rl;  // (lines before rl_init are queued too, when RecompLauncher started the game)
    if (!rl) rl = getenv("RL_SESSION") && *getenv("RL_SESSION") ? 1 : -1;
    if (rl < 0) return;
    size_t n = strlen(line);
    char *buf = malloc(n + 2);
    memcpy(buf, line, n), buf[n] = '\n', buf[n + 1] = 0;
    pthread_mutex_lock(&q_lock);
    if (q_len < QMAX) queue[(q_head + q_len++) % QMAX] = buf, buf = NULL;
    pthread_cond_signal(&q_cond);
    pthread_mutex_unlock(&q_lock);
    free(buf);
}

// JSON string body (quotes and control characters escaped)
static void json_str(char *out, size_t cap, const char *s) {
    size_t o = 0;
    for (; *s && o + 7 < cap; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') out[o++] = '\\', out[o++] = (char)ch;
        else if (ch < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", ch);
        else out[o++] = (char)ch;
    }
    out[o] = 0;
}

#ifndef TRIROD_VERSION
#define TRIROD_VERSION ""
#endif

static bool rl_connect(void) {  // (rl_thread)
    const char *name = session;
#ifdef _WIN32
    char path[600];
    if (!strncmp(name, "\\\\.\\pipe\\", 9)) snprintf(path, sizeof path, "%s", name);
    else snprintf(path, sizeof path, "\\\\.\\pipe\\%s", name);
    for (int tries = 0; tries < 4; tries++) {  // (the launcher keeps a spare instance: busy means wait briefly)
        pipe_h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (pipe_h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
        WaitNamedPipeA(path, 1000);
    }
    if (pipe_h == INVALID_HANDLE_VALUE) {
        LOG("[ach] RL_SESSION %s: can't open the pipe (error %lu)\n", path, GetLastError());
        return false;
    }
    DWORD mode = PIPE_READMODE_BYTE;
    SetNamedPipeHandleState(pipe_h, &mode, NULL, NULL);
#else
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(name) >= sizeof a.sun_path) { LOG("[ach] RL_SESSION path too long\n"); return false; }
    strcpy(a.sun_path, name);
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&a, sizeof a) < 0) {
        LOG("[ach] RL_SESSION %s: can't connect (%s)\n", name, strerror(errno));
        if (sock >= 0) close(sock);
        sock = -1;
        return false;
    }
    fcntl(sock, F_SETFL, fcntl(sock, F_GETFL) | O_NONBLOCK);
#endif
    LOG("[ach] connected to RecompLauncher (%s)\n", name);
    return true;
}

static void rl_read(void);

static void *rl_thread(void *arg) {
    (void)arg;
    if (!rl_connect()) { session[0] = 0; return NULL; }
    connected = true;
    char g[160], v[64], hello[400];
    json_str(g, sizeof g, game_id), json_str(v, sizeof v, TRIROD_VERSION);
    snprintf(hello, sizeof hello,
             "{\"t\":\"hello\",\"sdk\":1,\"console\":\"\",\"memory\":false,\"game\":\"%s\",\"version\":\"%s\"}\n", g, v);
    rl_read();  // (what the launcher sent first, before anything can block)
    if (!write_line(hello)) rl_close();
    while (connected) {
        rl_read();
        pthread_mutex_lock(&q_lock);
        if (!q_len) {  // (wake for a line, or every 100 ms to read)
            struct timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_nsec += 100000000;
            if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000;
            pthread_cond_timedwait(&q_cond, &q_lock, &t);
        }
        char *line = q_len ? queue[q_head] : NULL;
        if (line) q_head = (q_head + 1) % QMAX, q_len--;
        pthread_mutex_unlock(&q_lock);
        if (line && !write_line(line)) rl_close();  // (a broken channel is dropped quietly, like the SDK)
        free(line);
    }
    return NULL;
}

void rl_init(const char *game) {
    const char *name = getenv("RL_SESSION");
    if (!name || !*name) return;  // not started by RecompLauncher: nothing is sent
    snprintf(session, sizeof session, "%s", name);
    snprintf(game_id, sizeof game_id, "%s", game);
    pthread_t t;
    if (pthread_create(&t, NULL, rl_thread, NULL) == 0) pthread_detach(t);
}

void rl_poll(void) {}  // (the thread reads)

// what the launcher sent: lines with "t":"quiet" turn the game's toasts off; "list" (memory rules) and "peek" (the
// memory viewer) are for memory ports and ignored (rl_thread)
static void rl_read(void) {
    if (!connected) return;
    static char buf[1 << 18];  // (the SDK's longest line: 256 KiB)
    static size_t have;
    for (;;) {
        size_t room = sizeof buf - 1 - have;
        long got = 0;
#ifdef _WIN32
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe_h, NULL, 0, NULL, &avail, NULL)) { rl_close(); return; }
        if (!avail) break;
        DWORD r = 0;
        if (!ReadFile(pipe_h, buf + have, avail < room ? avail : (DWORD)room, &r, NULL)) { rl_close(); return; }
        got = (long)r;
#else
        ssize_t r = recv(sock, buf + have, room, 0);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { rl_close(); return; }
        if (r < 0) break;
        got = (long)r;
#endif
        have += (size_t)got;
        buf[have] = 0;
        char *nl;
        while ((nl = memchr(buf, '\n', have))) {
            *nl = 0;
            if (strstr(buf, "\"t\":\"quiet\"") || strstr(buf, "\"t\": \"quiet\"")) {
                if (!quiet) LOG("[ach] RecompLauncher shows the achievement toasts\n");
                quiet = true;
            }
            size_t used = (size_t)(nl + 1 - buf);
            memmove(buf, nl + 1, have - used), have -= used;
        }
        if (have == sizeof buf - 1) have = 0;  // (an overlong line: dropped)
        if (!got || !room) break;
    }
}

void rl_event(const char *name, uint64_t frame) {
    char n[128], line[256];
    json_str(n, sizeof n, name);
    snprintf(line, sizeof line, "{\"t\":\"event\",\"name\":\"%s\",\"frame\":%llu}", n, (unsigned long long)frame);
    rl_send(line);
}

void rl_save_loaded(uint64_t frame) {
    char line[96];
    snprintf(line, sizeof line, "{\"t\":\"save_loaded\",\"frame\":%llu}", (unsigned long long)frame);
    rl_send(line);
}

void rl_casual(const char *reason) {
    char r[64], line[128];
    json_str(r, sizeof r, reason);
    snprintf(line, sizeof line, "{\"t\":\"casual\",\"reason\":\"%s\"}", r);
    rl_send(line);
}
