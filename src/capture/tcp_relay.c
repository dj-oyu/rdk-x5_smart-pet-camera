#include "tcp_relay.h"
#include "logger.h"
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { MAX_PENDING_BYTES = 2 * 1024 * 1024, MAX_BACKLOG_MS = 250, POLL_TIMEOUT_MS = 100 };

struct TcpRelay {
    int listen_fd;
    int wake_fd;
    uint8_t* pending;
    size_t pending_offset;
    size_t pending_end;
    int64_t backlog_since_ms;
    atomic_int client_fd; // Lifetime and I/O are protected by client_mutex.
    pthread_mutex_t client_mutex;
    atomic_bool active;
    pthread_t accept_thread;
};

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void wake_worker(TcpRelay* relay) {
    const uint64_t one = 1;
    ssize_t ret;
    do {
        ret = write(relay->wake_fd, &one, sizeof(one));
    } while (ret < 0 && errno == EINTR);
}

static void close_client(TcpRelay* relay) {
    close(relay->client_fd);
    relay->client_fd = -1;
    relay->pending_offset = relay->pending_end = 0;
}

// Must be called with client_mutex held. The receiver sends no requests.
static void check_client_alive(TcpRelay* relay) {
    if (relay->client_fd < 0) {
        return;
    }

    char byte;
    ssize_t size = recv(relay->client_fd, &byte, sizeof(byte), MSG_DONTWAIT);
    if (size == 0 || (size < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        LOG_INFO("TcpRelay", "Client closed connection");
        close_client(relay);
    }
}

// Called with client_mutex held. Keep the direct-send path allocation-free.
static ssize_t send_bytes(TcpRelay* relay, const void* data, size_t size) {
    const ssize_t sent = send(relay->client_fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent >= 0) {
        return sent;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return 0;
    }
    LOG_INFO("TcpRelay", "Client disconnected: %s", strerror(errno));
    close_client(relay);
    return -1;
}

static void flush_pending(TcpRelay* relay) {
    if (relay->pending_end == 0) {
        return;
    }
    if (monotonic_ms() - relay->backlog_since_ms >= MAX_BACKLOG_MS) {
        LOG_WARN("TcpRelay", "Client send backlog timed out");
        close_client(relay);
        return;
    }
    const ssize_t sent = send_bytes(relay, relay->pending + relay->pending_offset,
                                    relay->pending_end - relay->pending_offset);
    if (sent > 0) {
        relay->pending_offset += (size_t)sent;
        if (relay->pending_offset == relay->pending_end) {
            relay->pending_offset = relay->pending_end = 0;
        }
    }
}

static void queue_pending(TcpRelay* relay, const uint8_t* data, size_t size) {
    const size_t pending_size = relay->pending_end - relay->pending_offset;
    if (size > MAX_PENDING_BYTES - pending_size) {
        LOG_WARN("TcpRelay", "Client send backlog exceeded %d bytes", MAX_PENDING_BYTES);
        close_client(relay);
        return;
    }
    if (!relay->pending) {
        relay->pending = malloc(MAX_PENDING_BYTES);
        if (!relay->pending) {
            close_client(relay);
            return;
        }
    }
    if (size > MAX_PENDING_BYTES - relay->pending_end) {
        memmove(relay->pending, relay->pending + relay->pending_offset, pending_size);
        relay->pending_offset = 0;
        relay->pending_end = pending_size;
    }
    memcpy(relay->pending + relay->pending_end, data, size);
    relay->pending_end += size;
    if (pending_size == 0) {
        relay->backlog_since_ms = monotonic_ms();
        wake_worker(relay);
    }
}

static void accept_client(TcpRelay* relay) {
    int client = accept4(relay->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (client < 0) {
        return;
    }
    if (relay->client_fd >= 0) {
        LOG_INFO("TcpRelay", "Rejecting extra client (fd=%d, already have fd=%d)", client,
                 relay->client_fd);
        close(client);
        return;
    }
    int opt = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
    relay->client_fd = client;
    LOG_INFO("TcpRelay", "Client connected (fd=%d)", client);
}

static void* accept_thread_fn(void* arg) {
    TcpRelay* relay = arg;
    pthread_mutex_lock(&relay->client_mutex);
    while (atomic_load_explicit(&relay->active, memory_order_relaxed)) {
        struct pollfd fds[] = {
            {.fd = relay->listen_fd, .events = POLLIN},
            {.fd = relay->wake_fd, .events = POLLIN},
            {.fd = relay->client_fd, .events = POLLIN | (relay->pending_end ? POLLOUT : 0)},
        };
        pthread_mutex_unlock(&relay->client_mutex);
        const int ready = poll(fds, 3, POLL_TIMEOUT_MS);
        if (ready > 0 && (fds[1].revents & POLLIN)) {
            uint64_t count;
            if (read(relay->wake_fd, &count, sizeof(count)) < 0 && errno != EAGAIN &&
                errno != EINTR) {
                LOG_WARN("TcpRelay", "Wake notification read failed: %s", strerror(errno));
            }
        }
        pthread_mutex_lock(&relay->client_mutex);
        if (relay->client_fd >= 0) {
            check_client_alive(relay);
        }
        if (ready > 0 && (fds[0].revents & POLLIN)) {
            accept_client(relay);
        }
        flush_pending(relay);
    }
    pthread_mutex_unlock(&relay->client_mutex);
    return NULL;
}

TcpRelay* tcp_relay_create(int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return NULL;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = INADDR_ANY,
    };

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 || listen(fd, 4) < 0) {
        LOG_WARN("TcpRelay", "Failed to listen on port %d: %s", port, strerror(errno));
        close(fd);
        return NULL;
    }

    TcpRelay* relay = calloc(1, sizeof(*relay));
    if (!relay) {
        close(fd);
        return NULL;
    }
    relay->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (relay->wake_fd < 0) {
        close(fd);
        free(relay);
        return NULL;
    }
    relay->listen_fd = fd;
    atomic_init(&relay->client_fd, -1);
    atomic_init(&relay->active, true);

    int ret = pthread_mutex_init(&relay->client_mutex, NULL);
    if (ret != 0) {
        LOG_WARN("TcpRelay", "Failed to initialize client mutex: %s", strerror(ret));
        close(relay->wake_fd);
        close(fd);
        free(relay);
        return NULL;
    }

    ret = pthread_create(&relay->accept_thread, NULL, accept_thread_fn, relay);
    if (ret != 0) {
        LOG_WARN("TcpRelay", "Failed to start accept thread: %s", strerror(ret));
        pthread_mutex_destroy(&relay->client_mutex);
        close(relay->wake_fd);
        close(fd);
        free(relay);
        return NULL;
    }

    LOG_INFO("TcpRelay", "Listening on port %d", port);
    return relay;
}

void tcp_relay_destroy(TcpRelay* relay) {
    if (!relay) {
        return;
    }

    atomic_store_explicit(&relay->active, false, memory_order_relaxed);
    wake_worker(relay);
    pthread_join(relay->accept_thread, NULL);
    close(relay->wake_fd);
    close(relay->listen_fd);
    if (relay->client_fd >= 0) {
        close_client(relay);
    }
    pthread_mutex_destroy(&relay->client_mutex);
    free(relay->pending);
    free(relay);
}

void tcp_relay_send(TcpRelay* relay, const void* data, uint32_t size) {
    if (!relay || !data || size == 0 ||
        atomic_load_explicit(&relay->client_fd, memory_order_relaxed) < 0) {
        return;
    }

    pthread_mutex_lock(&relay->client_mutex);
    if (relay->client_fd >= 0) {
        flush_pending(relay);
        if (relay->client_fd >= 0) {
            const ssize_t sent = relay->pending_end ? 0 : send_bytes(relay, data, size);
            if (sent >= 0 && (size_t)sent < size) {
                queue_pending(relay, (const uint8_t*)data + sent, size - (size_t)sent);
            }
        }
    }
    pthread_mutex_unlock(&relay->client_mutex);
}
