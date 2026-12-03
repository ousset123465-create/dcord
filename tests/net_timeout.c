// SPDX-License-Identifier: AGPL-3.0-or-later
// A network that stops answering must not hold a caller past tls.c's deadlines (src/tls.c,
// included for connect_list and its statics). Loopback only, nothing leaves the machine:
// - every address times out (a full listen queue drops the SYN): the total deadline ends the
//   attempt, not one wait per address;
// - a server that accepts and then says nothing (the link died after the connect): the TLS
//   handshake fails within the read timeout;
// - a server that hangs up at once: an error, at once.
#include "../src/tls.c"

#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>

// main.c's, which this test does not link (web.c refers to them).
int core_sign_out(void) { return -1; }
void core_quit(int forget_token) { (void)forget_token; }
void core_end_calls(void) {}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

static int listener(int backlog, struct sockaddr_in *at)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    assert(fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof a) == 0 && listen(fd, backlog) == 0);
    assert(getsockname(fd, (struct sockaddr *)&a, &n) == 0);
    *at = a;
    return fd;
}

static _Atomic int hang_up;
static void *accept_one(void *arg)
{
    int fd = accept(*(int *)arg, NULL, NULL);
    if (fd >= 0 && hang_up)
        close(fd);
    else if (fd >= 0)
        sleep(5); // silent: never answers the ClientHello (closed with the process)
    return NULL;
}

static long long timed_connect(const char *port, int *rc)
{
    tls_conn c;
    const int64_t t0 = tls_mono_ms();
    *rc = tls_connect(&c, "127.0.0.1", port);
    const long long took = tls_mono_ms() - t0;
    tls_close(&c);
    return took;
}

int main(void)
{
    assert(tls_global_init() == 0);

    // 1. Five addresses, each one silent: 300 ms each, 700 ms in all.
    struct sockaddr_in full;
    int lfd = listener(0, &full), fillers[8], filled = 0;
    // Fill the accept queue (nobody accepts): later SYNs are dropped and their connects hang.
    for (; filled < 8; filled++) {
        fillers[filled] = socket(AF_INET, SOCK_STREAM, 0);
        fcntl(fillers[filled], F_SETFL, O_NONBLOCK);
        connect(fillers[filled], (struct sockaddr *)&full, sizeof full);
    }
    usleep(200000);
    {
        struct sockaddr_storage addrs[5];
        socklen_t lens[5];
        for (int i = 0; i < 5; i++) {
            memset(&addrs[i], 0, sizeof addrs[i]);
            memcpy(&addrs[i], &full, sizeof full);
            lens[i] = sizeof full;
        }
        mbedtls_net_context net;
        mbedtls_net_init(&net);
        tls_set_timeouts(300, 700, 500);
        const int64_t t0 = tls_mono_ms();
        const int rc = connect_list(&net, "blackhole", addrs, lens, 5);
        const long long took = tls_mono_ms() - t0;
        printf("all addresses silent: rc %d after %lld ms (per address 300, total 700; without the total 1500)\n", rc, took);
        assert(rc == MBEDTLS_ERR_NET_CONNECT_FAILED);
        assert(took >= 600 && took < 1100);
        // The same, as the console has it before this change: the total no longer cuts it short.
        tls_set_timeouts(300, 100000, 500);
        const int64_t t1 = tls_mono_ms();
        assert(connect_list(&net, "blackhole", addrs, lens, 5) == MBEDTLS_ERR_NET_CONNECT_FAILED);
        const long long old = tls_mono_ms() - t1;
        printf("without the total deadline: %lld ms\n", old);
        assert(old >= 1400);
    }
    for (int i = 0; i < filled; i++)
        close(fillers[i]);
    close(lfd);

    // 2. Accepts, then silence: the handshake gives up within the read timeout.
    char port[8];
    struct sockaddr_in quiet;
    int qfd = listener(4, &quiet);
    snprintf(port, sizeof port, "%u", ntohs(quiet.sin_port));
    pthread_t t;
    pthread_create(&t, NULL, accept_one, &qfd);
    tls_set_timeouts(1000, 2000, 500);
    int rc;
    long long took = timed_connect(port, &rc);
    printf("silent server: handshake rc %d after %lld ms (read timeout 500)\n", rc, took);
    assert(rc != 0 && took >= 400 && took < 2000);
    pthread_join(t, NULL);
    close(qfd);

    // 3. Accepts and hangs up: an error at once.
    hang_up = 1;
    qfd = listener(4, &quiet);
    snprintf(port, sizeof port, "%u", ntohs(quiet.sin_port));
    pthread_create(&t, NULL, accept_one, &qfd);
    took = timed_connect(port, &rc);
    printf("server hangs up: rc %d after %lld ms\n", rc, took);
    assert(rc != 0 && took < 400);
    pthread_join(t, NULL);
    close(qfd);

    puts("net timeouts: connect total deadline, silent peer, hang-up: passed");
    return 0;
}
