#include "tcp_relay.c"

#include <assert.h>

// A UNIX stream with a small send buffer forces short writes deterministically.
// Keep the real relay worker and send path, without a listener or a camera.
static TcpRelay* make_relay(int* reader) {
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) == 0);
    const int send_buffer = 4096;
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer)) == 0);

    TcpRelay* relay = calloc(1, sizeof(*relay));
    assert(relay != NULL);
    relay->listen_fd = -1;
    relay->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(relay->wake_fd >= 0);
    atomic_init(&relay->active, true);
    atomic_init(&relay->client_fd, pair[0]);
    assert(pthread_mutex_init(&relay->client_mutex, NULL) == 0);
    assert(pthread_create(&relay->accept_thread, NULL, accept_thread_fn, relay) == 0);
    *reader = pair[1];
    return relay;
}

static void test_short_write_preserves_byte_order(void) {
    int reader;
    TcpRelay* relay = make_relay(&reader);
    enum { FRAME_SIZE = 180 * 1024, TAIL_SIZE = 20 * 1024 };
    uint8_t first[FRAME_SIZE];
    uint8_t second[TAIL_SIZE];
    uint8_t received[FRAME_SIZE + TAIL_SIZE];
    for (size_t i = 0; i < sizeof(first); i++) {
        first[i] = i % 251;
    }
    memset(second, 0xaf, sizeof(second));

    tcp_relay_send(relay, first, sizeof(first));
    pthread_mutex_lock(&relay->client_mutex);
    assert(relay->pending_end > relay->pending_offset);
    pthread_mutex_unlock(&relay->client_mutex);
    tcp_relay_send(relay, second, sizeof(second));

    // No more producer calls. The relay worker must flush both pieces itself.
    size_t total = 0;
    while (total < sizeof(received)) {
        struct pollfd ready = {.fd = reader, .events = POLLIN};
        assert(poll(&ready, 1, 1000) == 1);
        const ssize_t n = read(reader, received + total, sizeof(received) - total);
        assert(n > 0);
        total += (size_t)n;
    }
    assert(memcmp(received, first, sizeof(first)) == 0);
    assert(memcmp(received + sizeof(first), second, sizeof(second)) == 0);
    assert(relay->client_fd >= 0);

    tcp_relay_destroy(relay);
    close(reader);
}

static void test_stalled_client_does_not_keep_backlog(void) {
    int reader;
    TcpRelay* relay = make_relay(&reader);
    uint8_t data[64 * 1024] = {0};
    tcp_relay_send(relay, data, sizeof(data));
    const struct timespec sleep_step = {.tv_nsec = 1000000};
    const int64_t deadline = monotonic_ms() + 1500;
    while (relay->client_fd >= 0 && monotonic_ms() < deadline) {
        nanosleep(&sleep_step, NULL);
    }
    assert(relay->client_fd < 0);
    pthread_mutex_lock(&relay->client_mutex);
    assert(relay->pending_end == 0);
    pthread_mutex_unlock(&relay->client_mutex);
    tcp_relay_destroy(relay);
    close(reader);
}

int main(void) {
    test_short_write_preserves_byte_order();
    test_stalled_client_does_not_keep_backlog();
    return 0;
}
