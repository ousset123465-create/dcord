// SPDX-License-Identifier: AGPL-3.0-or-later
// A payload file streamed to a connected socket (elfldr, port 9021), in chunks: no size limit (ovl36).
//
// Before ovl36 the core's overlay launcher (overlay.c send_elf) read the whole file into a static
// 1 MiB buffer and sent nothing when the file filled it. The ovl35 overlay service grew to 1,065,744
// bytes, so the core logged "sent .../dcord-overlay.elf to elfldr (0 of 1048576 bytes)", the overlay
// never loaded, and each reload only restarted the home screen. Nothing on the host sent a real
// overlay ELF through that path, so no test saw it. elf-send-test (tests/elf_send.c) now sends files
// around and past the old limit and, in the build, the real overlay ELFs.
//
// Pure C, inline (as utf8_safe.h): the core uses it on the PS5 and the host test includes it directly.
#pragma once
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>

#define ELF_SEND_CHUNK (64 * 1024)

// The size of the payload at path (0 when it is missing, empty or not a regular file).
static inline size_t elf_send_size(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 ? (size_t)st.st_size : 0;
}

// Sends the whole file at path to fd. 0 when every byte of the file went out; -1 otherwise (missing
// or empty file, read error, a send that failed, or the file changed size while it was read).
// *size is the file's size when it was opened (0 when it could not be), *sent the bytes that reached
// the socket. The caller connects and closes fd.
static inline int elf_send_file(const char *path, int fd, size_t *size, size_t *sent)
{
    *size = 0;
    *sent = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        fclose(f);
        return -1;
    }
    *size = (size_t)st.st_size;
    char *chunk = malloc(ELF_SEND_CHUNK); // threads with small stacks call this
    int rc = chunk ? 0 : -1;
    for (size_t n; rc == 0 && (n = fread(chunk, 1, ELF_SEND_CHUNK, f)) > 0;)
        for (size_t off = 0; off < n;) {
            const ssize_t w = send(fd, chunk + off, n - off, 0);
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0) {
                rc = -1;
                break;
            }
            off += (size_t)w;
            *sent += (size_t)w;
        }
    if (ferror(f) || *sent != *size)
        rc = -1;
    fclose(f);
    free(chunk);
    return rc;
}
