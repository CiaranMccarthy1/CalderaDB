#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "calderadb/network/server.h"
#include <sys/socket.h>
#include <poll.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <time.h>

struct tcp_server {
    int listen_fd;
    int port;
    int max_connections;
    atomic_bool running;
    request_handler_fn handler;
    void* ctx;
    const char* client_token;
    const char* admin_token;
    bool allow_unauthenticated;
    tcp_server_timeouts_t timeouts;
    pthread_cond_t drained;
    const volatile sig_atomic_t* stop_requested;
    int* client_fds;
    size_t client_count;
    atomic_size_t upload_bytes;
    pthread_mutex_t client_mutex;
};

static void* accept_loop(void* arg);
static void* client_thread(void* arg);

struct client_args {
    int fd;
    tcp_server_t* server;
    int slot;
    uint64_t accepted_at;
};

static uint64_t monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static ssize_t try_send(int fd, const uint8_t* data, size_t len) {
    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    return send(fd, data, len, flags);
}

tcp_server_t* tcp_server_create(int port, int max_connections, request_handler_fn handler, void* ctx) {
    if (max_connections <= 0 || !handler) return NULL;
    tcp_server_t* server = calloc(1, sizeof(tcp_server_t));
    if (!server) return NULL;
    
    server->port = port;
    server->max_connections = max_connections;
    server->handler = handler;
    server->ctx = ctx;
    server->running = false;
    server->timeouts = CALDERADB_DEFAULT_TIMEOUTS;
    atomic_init(&server->upload_bytes, 0);
    

    
    server->client_fds = calloc(max_connections, sizeof(int));
    if (!server->client_fds) {
        free(server);
        return NULL;
    }
    
    /* Create socket */
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server->listen_fd < 0) {
        free(server->client_fds);
        free(server);
        return NULL;
    }
    
    /* Set SO_REUSEADDR */
    int opt = 1;
    setsockopt(server->listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    
    /* Bind */
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    
    if (bind(server->listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(server->listen_fd);
        free(server->client_fds);
        free(server);
        return NULL;
    }
    
    /* Listen */
    if (fcntl(server->listen_fd, F_SETFL, O_NONBLOCK) < 0 || listen(server->listen_fd, 128) < 0) {
        close(server->listen_fd);
        free(server->client_fds);
        free(server);
        return NULL;
    }
    
    for (int i = 0; i < max_connections; i++) server->client_fds[i] = -1;
    pthread_mutex_init(&server->client_mutex, NULL);
    pthread_cond_init(&server->drained, NULL);
    return server;
}

void tcp_server_set_tokens(tcp_server_t* server, const char* client, const char* admin) {
    server->client_token = client;
    server->admin_token = admin;
}

void tcp_server_allow_unauthenticated(tcp_server_t* server) {
    server->allow_unauthenticated = true;
}

void tcp_server_set_timeouts(tcp_server_t* server, tcp_server_timeouts_t timeouts) {
    if (timeouts.auth_ms > 0 && timeouts.frame_ms > 0 &&
        timeouts.idle_ms > 0 && timeouts.reply_ms > 0)
        server->timeouts = timeouts;
}

static bool token_matches(const char* token, const uint8_t* input, size_t len) {
    if (!token || !len || strlen(token) != len) return false;
    unsigned difference = 0;
    for (size_t i = 0; i < len; i++) difference |= (uint8_t)token[i] ^ input[i];
    return difference == 0;
}

void tcp_server_destroy(tcp_server_t* server) {
    if (!server) return;
    
    tcp_server_stop(server);
    pthread_cond_destroy(&server->drained);
    pthread_mutex_destroy(&server->client_mutex);
    close(server->listen_fd);
    free(server->client_fds);
    free(server);
}

void tcp_server_run(tcp_server_t* server) {
    tcp_server_run_until(server, NULL);
}

void tcp_server_run_until(tcp_server_t* server, const volatile sig_atomic_t* stop) {
    if (!server) return;
    server->stop_requested = stop;
    server->running = true;
    accept_loop(server);
    tcp_server_stop(server);
    pthread_mutex_lock(&server->client_mutex);
    while (server->client_count)
        pthread_cond_wait(&server->drained, &server->client_mutex);
    pthread_mutex_unlock(&server->client_mutex);
}

void tcp_server_stop(tcp_server_t* server) {
    if (!server) return;
    server->running = false;
    pthread_mutex_lock(&server->client_mutex);
    for (int i = 0; i < server->max_connections; i++) {
        if (server->client_fds[i] >= 0) shutdown(server->client_fds[i], SHUT_RDWR);
    }
    pthread_mutex_unlock(&server->client_mutex);
}

static void* accept_loop(void* arg) {
    tcp_server_t* server = arg;
    struct pollfd listener = { .fd = server->listen_fd, .events = POLLIN };
    while (server->running && !(server->stop_requested && *server->stop_requested)) {
        int ready = poll(&listener, 1, 100);
        if (ready < 0 && errno != EINTR) break;
        if (ready <= 0) continue;
        if (!(listener.revents & POLLIN)) break;

        int fd = accept(server->listen_fd, NULL, NULL);
        if (fd < 0) continue;
#ifdef SO_NOSIGPIPE
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif

        pthread_mutex_lock(&server->client_mutex);
        int slot = 0;
        while (slot < server->max_connections && server->client_fds[slot] >= 0) slot++;
        if (server->running && slot < server->max_connections) {
            struct client_args* args = malloc(sizeof(*args));
            if (args) {
                *args = (struct client_args){fd, server, slot, monotonic_ms()};
                pthread_t thread;
                if (pthread_create(&thread, NULL, client_thread, args) == 0) {
                    server->client_fds[slot] = fd;
                    server->client_count++;
                    pthread_detach(thread);
                    fd = -1;
                } else {
                    free(args);
                }
            }
        }
        pthread_mutex_unlock(&server->client_mutex);
        if (fd >= 0) {
            static const uint8_t busy[] = "-ERR server busy\r\n";
            try_send(fd, busy, sizeof(busy) - 1);
            close(fd);
        }
    }
    return NULL;
}

static uint64_t earlier_deadline(uint64_t deadline, uint64_t auth_deadline) {
    return auth_deadline && auth_deadline < deadline ? auth_deadline : deadline;
}

static bool wait_for_io(int fd, short events, uint64_t deadline) {
    struct pollfd socket = {.fd = fd, .events = events};
    for (;;) {
        uint64_t now = monotonic_ms();
        if (!now || now >= deadline) return false;
        int result = poll(&socket, 1, (int)(deadline - now));
        if (result < 0 && errno == EINTR) continue;
        return result > 0 && (socket.revents & (events | POLLHUP));
    }
}

static bool send_response(int fd, const uint8_t* data, size_t len, int timeout, uint64_t auth_deadline) {
    uint64_t deadline = earlier_deadline(monotonic_ms() + timeout, auth_deadline);
    while (len) {
        uint64_t now = monotonic_ms();
        if (!now || now >= deadline) return false;
        ssize_t n = try_send(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!wait_for_io(fd, POLLOUT, deadline)) return false;
                continue;
            }
        }
        if (n <= 0) return false;
        data += n;
        len -= n;
    }
    return true;
}

static bool is_binary_header(const uint8_t* line, size_t len) {
    return len >= 4 && memcmp(line, "BSET", 4) == 0 &&
           (len == 4 || line[4] == ' ' || line[4] == '\t' || line[4] == '\r');
}

static bool binary_set_size(const uint8_t* header, size_t len, size_t* size) {
    const uint8_t* space = memchr(header + 5, ' ', len - 5);
    if (!space || space == header + 5 || space + 1 == header + len) return false;
    *size = 0;
    for (const uint8_t* p = space + 1; p < header + len; p++) {
        if (*p < '0' || *p > '9') return false;
        *size = *size * 10 + (*p - '0');
        if (*size > CALDERADB_BINARY_LIMIT) return false;
    }
    return true;
}

static uint8_t* allocate_frame(tcp_server_t* server, size_t size) {
    size_t before = atomic_fetch_add_explicit(&server->upload_bytes, size, memory_order_relaxed);
    uint8_t* frame = before <= CALDERADB_UPLOAD_BUDGET - size ? malloc(size) : NULL;
    if (!frame) atomic_fetch_sub_explicit(&server->upload_bytes, size, memory_order_relaxed);
    return frame;
}

static void release_frame(tcp_server_t* server, uint8_t* frame, size_t size) {
    if (!frame) return;
    free(frame);
    atomic_fetch_sub_explicit(&server->upload_bytes, size, memory_order_relaxed);
}

static void* client_thread(void* arg) {
    struct client_args args = *(struct client_args*)arg;
    free(arg);
    int fd = args.fd;
    tcp_server_t* server = args.server;

    uint8_t buffer[CALDERADB_SCAN_HEADER_LIMIT], input[4096];
    size_t used = 0;
    bool discard = false;
    bool authenticated = server->allow_unauthenticated && !server->client_token && !server->admin_token;
    bool administrator = false;
    uint8_t* frame = NULL;
    size_t frame_used = 0;
    size_t frame_size = 0;
    tcp_server_timeouts_t timeouts = server->timeouts;
    uint64_t idle_deadline = args.accepted_at + timeouts.idle_ms;
    uint64_t auth_deadline = authenticated ? 0 : args.accepted_at + timeouts.auth_ms;
    uint64_t frame_deadline = 0;
    for (;;) {
        uint64_t deadline = earlier_deadline(frame_deadline ? frame_deadline : idle_deadline, auth_deadline);
        if (!wait_for_io(fd, POLLIN, deadline)) break;
        ssize_t n = recv(fd, input, sizeof(input), MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (!frame_deadline) {
                uint64_t now = monotonic_ms();
                if (!now || now >= earlier_deadline(idle_deadline, auth_deadline)) goto done;
                frame_deadline = now + timeouts.frame_ms;
            }

            uint8_t byte = input[i];
            if (frame) {
                frame[frame_used++] = byte;
                if (frame_used != frame_size) continue;
            } else if (byte != '\n') {
                size_t limit = used >= 5 && memcmp(buffer, "SCAN ", 5) == 0 ?
                               sizeof(buffer) - 1 : 4095;
                if (used == limit || byte == 0) discard = true;
                if (!discard) buffer[used++] = byte;
                continue;
            }

            uint64_t now = monotonic_ms();
            if (!now || now >= earlier_deadline(frame_deadline, auth_deadline)) goto done;

            static const uint8_t invalid[] = "-ERR invalid request\r\n";
            const uint8_t* response = invalid;
            size_t len = sizeof(invalid) - 1;
            size_t command_len = used;
            if (!frame) {
                while (command_len && buffer[command_len - 1] == '\r') command_len--;
            }
            if (!frame && is_binary_header(buffer, used)) {
                size_t size;
                if (discard || !authenticated || command_len < 5 || buffer[4] != ' ' ||
                    !binary_set_size(buffer, command_len, &size)) {
                    static const uint8_t error[] = "-ERR invalid or unauthorized binary frame\r\n";
                    send_response(fd, error, sizeof(error) - 1, timeouts.reply_ms, auth_deadline);
                    goto done;
                }
                frame_size = command_len + 1 + size;
                frame = allocate_frame(server, frame_size);
                if (!frame) {
                    static const uint8_t busy[] = "-ERR upload capacity reached\r\n";
                    send_response(fd, busy, sizeof(busy) - 1, timeouts.reply_ms, auth_deadline);
                    goto done;
                }
                memcpy(frame, buffer, command_len);
                frame[command_len] = '\n';
                frame_used = command_len + 1;
                if (size) continue;
            }

            if (frame) {
                response = server->handler(server->ctx, frame, frame_size, &len);
                release_frame(server, frame, frame_size);
                frame = NULL;
            } else if (!discard) {
                const char* reply = NULL;
                if (command_len >= 5 && memcmp(buffer, "AUTH ", 5) == 0) {
                    administrator = token_matches(server->admin_token, buffer + 5, command_len - 5);
                    authenticated = administrator ||
                        token_matches(server->client_token, buffer + 5, command_len - 5);
                    if (authenticated) auth_deadline = 0;
                    else if (!auth_deadline) auth_deadline = now + timeouts.auth_ms;
                    reply = authenticated ? "+OK\r\n" : "-ERR authentication failed\r\n";
                } else if (!authenticated) {
                    reply = "-ERR authentication required\r\n";
                } else if (!administrator &&
                           ((command_len == 7 && memcmp(buffer, "COMPACT", 7) == 0) ||
                            (command_len >= 6 && memcmp(buffer, "BACKUP", 6) == 0 &&
                             (command_len == 6 || buffer[6] == ' ')))) {
                    reply = "-ERR admin access required\r\n";
                }
                if (reply) {
                    response = (const uint8_t*)reply;
                    len = strlen(reply);
                } else {
                    response = server->handler(server->ctx, buffer, command_len, &len);
                }
            }
            if (response && !send_response(fd, response, len, timeouts.reply_ms, auth_deadline)) goto done;
            idle_deadline = monotonic_ms() + timeouts.idle_ms;
            frame_deadline = 0;
            used = 0;
            discard = false;
        }
    }
done:
    release_frame(server, frame, frame_size);
    pthread_mutex_lock(&server->client_mutex);
    close(fd);
    server->client_fds[args.slot] = -1;
    server->client_count--;
    pthread_cond_signal(&server->drained);
    pthread_mutex_unlock(&server->client_mutex);
    return NULL;
}

int tcp_server_connections(tcp_server_t* server) {
    if (!server) return 0;
    pthread_mutex_lock(&server->client_mutex);
    int count = server->client_count;
    pthread_mutex_unlock(&server->client_mutex);
    return count;
}
