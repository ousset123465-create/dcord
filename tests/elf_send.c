// SPDX-License-Identifier: AGPL-3.0-or-later
// elf-send-test: the core's payload upload (src/elf_send.h) sends every byte of a file of any size.
// ovl35's overlay service (1,065,744 bytes) was refused by the old 1 MiB buffer in overlay.c and
// never loaded. Usage: elf-send-test [payload.elf ...]: generated files around and past the old
// limit, then each named file (the build passes the real overlay ELFs) through a socket pair.
#include "../src/elf_send.h"

#include <assert.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define OLD_LIMIT (1u << 20) // overlay.c's buffer before ovl36

struct sink {
    int fd, close_early;
    unsigned char *got;
    size_t n, cap;
};

static void *drain(void *arg)
{
    struct sink *s = arg;
    if (s->close_early) { // elfldr going away mid-upload
        unsigned char b[1000];
        if (read(s->fd, b, sizeof b) < 0)
            perror("read");
        close(s->fd);
        return NULL;
    }
    for (;;) {
        if (s->n == s->cap) {
            s->cap = s->cap ? s->cap * 2 : 1 << 16;
            s->got = realloc(s->got, s->cap);
            assert(s->got);
        }
        const ssize_t r = read(s->fd, s->got + s->n, s->cap - s->n);
        if (r <= 0)
            break;
        s->n += (size_t)r;
    }
    close(s->fd);
    return NULL;
}

// Sends path through a socket pair; the receiver's bytes in *got (caller frees), their count in *got_n.
static int send_through(const char *path, int close_early, size_t *size, size_t *sent, unsigned char **got, size_t *got_n)
{
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct sink s = {.fd = sv[1], .close_early = close_early};
    pthread_t t;
    assert(pthread_create(&t, NULL, drain, &s) == 0);
    const int rc = elf_send_file(path, sv[0], size, sent);
    close(sv[0]);
    pthread_join(t, NULL);
    *got = s.got;
    *got_n = s.n;
    return rc;
}

static unsigned char *read_all(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    unsigned char *b = NULL;
    size_t cap = 0;
    *n = 0;
    for (;;) {
        if (*n == cap) {
            cap = cap ? cap * 2 : 1 << 16;
            b = realloc(b, cap);
            assert(b);
        }
        const size_t r = fread(b + *n, 1, cap - *n, f);
        if (!r)
            break;
        *n += r;
    }
    fclose(f);
    return b;
}

static void write_pattern(const char *path, size_t n, uint32_t seed)
{
    FILE *f = fopen(path, "wb");
    assert(f);
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        fputc((int)(seed >> 24), f);
    }
    assert(fclose(f) == 0);
}

// One file end to end: every byte arrives, in order, and the counts agree.
static void check_file(const char *path, const char *label)
{
    size_t want_n;
    unsigned char *want = read_all(path, &want_n);
    assert(elf_send_size(path) == want_n);
    size_t size, sent, got_n;
    unsigned char *got;
    const int rc = send_through(path, 0, &size, &sent, &got, &got_n);
    printf("  %s: %zu bytes%s: rc=%d sent=%zu received=%zu\n", label, want_n,
           want_n >= OLD_LIMIT ? " (refused by the pre-ovl36 1 MiB buffer)" : "", rc, sent, got_n);
    assert(rc == 0 && size == want_n && sent == want_n && got_n == want_n);
    assert(!memcmp(got, want, want_n));
    free(got);
    free(want);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN); // a closed receiver must be a failed send, not a dead test
    char dir[] = "/tmp/elf-send-test-XXXXXX";
    assert(mkdtemp(dir));
    char path[256];

    // Sizes around the chunk and around the old limit, the ovl35 service's exact size, and a 3 MiB payload.
    const size_t sizes[] = {1, 4096, ELF_SEND_CHUNK - 1, ELF_SEND_CHUNK, ELF_SEND_CHUNK + 1, OLD_LIMIT - 1, OLD_LIMIT,
                            OLD_LIMIT + 1, 1065744, 3 * OLD_LIMIT + 7};
    printf("generated payloads:\n");
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        snprintf(path, sizeof path, "%s/p%zu.elf", dir, i);
        write_pattern(path, sizes[i], (uint32_t)(i + 1));
        char label[48];
        snprintf(label, sizeof label, "pattern %zu", i);
        check_file(path, label);
        unlink(path);
    }

    // A missing file and an empty one: nothing sent, an error, size 0.
    size_t size = 99, sent = 99, got_n;
    unsigned char *got;
    snprintf(path, sizeof path, "%s/missing.elf", dir);
    assert(elf_send_size(path) == 0);
    assert(send_through(path, 0, &size, &sent, &got, &got_n) == -1 && size == 0 && sent == 0 && got_n == 0);
    free(got);
    snprintf(path, sizeof path, "%s/empty.elf", dir);
    write_pattern(path, 0, 1);
    assert(elf_send_size(path) == 0);
    assert(send_through(path, 0, &size, &sent, &got, &got_n) == -1 && size == 0 && sent == 0 && got_n == 0);
    free(got);
    unlink(path);
    // A directory is not a payload.
    assert(elf_send_size(dir) == 0);
    printf("missing, empty and directory paths: refused, nothing sent\n");

    // The receiver goes away early: the upload reports failure and fewer bytes than the file.
    snprintf(path, sizeof path, "%s/big.elf", dir);
    write_pattern(path, 4 * OLD_LIMIT, 7);
    assert(send_through(path, 1, &size, &sent, &got, &got_n) == -1);
    printf("receiver closed early: rc=-1, sent %zu of %zu\n", sent, size);
    assert(size == 4 * OLD_LIMIT && sent < size);
    free(got);
    unlink(path);
    rmdir(dir);

    // The real payloads (the build passes overlay/build/*.elf and the other assets elfldr receives).
    if (argc > 1)
        printf("payloads from the build:\n");
    for (int i = 1; i < argc; i++)
        check_file(argv[i], argv[i]);
    printf("elf-send-test ok\n");
    return 0;
}
