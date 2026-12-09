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
#include <sys/socket.h>
#include <unistd.h>

struct TcpRelay {
    int listen_fd;
    atomic_int client_fd; // Lifetime and I/O are protected by client_mutex.
    pthread_mutex_t client_mutex;
    atomic_bool active;
    pthread_t accept_thread;
};

static void close_client(TcpRelay* relay) {
    close(relay->client_fd);
    relay->client_fd = -1;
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

static void* accept_thread_fn(void* arg) {
    TcpRelay* relay = arg;
    while (atomic_load_explicit(&relay->active, memory_order_relaxed)) {
        struct pollfd listener = {.fd = relay->listen_fd, .events = POLLIN};
        const int ready = poll(&listener, 1, 100);
        const bool incoming = ready > 0 && (listener.revents & POLLIN);
        if (!incoming && atomic_load_explicit(&relay->client_fd, memory_order_relaxed) < 0) {
            continue;
        }

        pthread_mutex_lock(&relay->client_mutex);
        check_client_alive(relay);

        if (incoming) {
            int client = accept4(relay->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (client >= 0 && relay->client_fd >= 0) {
                LOG_INFO("TcpRelay", "Rejecting extra client (fd=%d, already have fd=%d)", client,
                         relay->client_fd);
                close(client);
            } else if (client >= 0) {
                int opt = 1;
                setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
                relay->client_fd = client;
                LOG_INFO("TcpRelay", "Client connected (fd=%d)", client);
            }
        }
        pthread_mutex_unlock(&relay->client_mutex);
    }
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
    relay->listen_fd = fd;
    atomic_init(&relay->client_fd, -1);
    atomic_init(&relay->active, true);

    int ret = pthread_mutex_init(&relay->client_mutex, NULL);
    if (ret != 0) {
        LOG_WARN("TcpRelay", "Failed to initialize client mutex: %s", strerror(ret));
        close(fd);
        free(relay);
        return NULL;
    }

    ret = pthread_create(&relay->accept_thread, NULL, accept_thread_fn, relay);
    if (ret != 0) {
        LOG_WARN("TcpRelay", "Failed to start accept thread: %s", strerror(ret));
        pthread_mutex_destroy(&relay->client_mutex);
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
    pthread_join(relay->accept_thread, NULL);
    close(relay->listen_fd);
    if (relay->client_fd >= 0) {
        close_client(relay);
    }
    pthread_mutex_destroy(&relay->client_mutex);
    free(relay);
}

void tcp_relay_send(TcpRelay* relay, const void* data, uint32_t size) {
    if (!relay || !data || size == 0 ||
        atomic_load_explicit(&relay->client_fd, memory_order_relaxed) < 0) {
        return;
    }

    pthread_mutex_lock(&relay->client_mutex);
    if (relay->client_fd >= 0) {
        const ssize_t sent = send(relay->client_fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent >= 0 && sent < (ssize_t)size) {
            // An incomplete H.265 payload cannot be followed by another frame on this stream.
            LOG_WARN("TcpRelay", "Partial frame (%zd/%u bytes); closing client", sent, size);
            close_client(relay);
        } else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            LOG_INFO("TcpRelay", "Client disconnected: %s", strerror(errno));
            close_client(relay);
        }
    }
    pthread_mutex_unlock(&relay->client_mutex);
}
