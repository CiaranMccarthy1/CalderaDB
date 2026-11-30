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

struct tcp_server {
    int listen_fd;
    int port;
    int max_connections;
    atomic_bool running;
    request_handler_fn handler;
    void* ctx;
    pthread_cond_t drained;
    const volatile sig_atomic_t* stop_requested;
    int* client_fds;
    size_t client_count;
    pthread_mutex_t client_mutex;
};

static void* accept_loop(void* arg);
static void* client_thread(void* arg);

struct client_args {
    int fd;
    tcp_server_t* server;
    int slot;
};

tcp_server_t* tcp_server_create(int port, int max_connections, request_handler_fn handler, void* ctx) {
    if (max_connections <= 0 || !handler) return NULL;
    tcp_server_t* server = calloc(1, sizeof(tcp_server_t));
    if (!server) return NULL;
    
    server->port = port;
    server->max_connections = max_connections;
    server->handler = handler;
    server->ctx = ctx;
    server->running = false;
    

    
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
    if (listen(server->listen_fd, 128) < 0) {
        close(server->listen_fd);
        free(server->client_fds);
        free(server);
        return NULL;
    }
    
    for (int i = 0; i < max_connections; i++) server->client_fds[i] = -1;
    pthread_mutex_init(&server->client_mutex, NULL);
    pthread_cond_init(&server->drained, NULL);
#ifdef SO_NOSIGPIPE
    setsockopt(server->listen_fd, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif
    return server;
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

        pthread_mutex_lock(&server->client_mutex);
        int slot = 0;
        while (slot < server->max_connections && server->client_fds[slot] >= 0) slot++;
        if (server->running && slot < server->max_connections) {
            struct client_args* args = malloc(sizeof(*args));
            if (args) {
                *args = (struct client_args){fd, server, slot};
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
        if (fd >= 0) close(fd);
    }
    return NULL;
}

static bool send_response(int fd, const uint8_t* data, size_t len) {
    while (len) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, data, len, 0);
#endif
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= n;
    }
    return true;
}

static void* client_thread(void* arg) {
    struct client_args args = *(struct client_args*)arg;
    free(arg);
    int fd = args.fd;
    tcp_server_t* server = args.server;

    uint8_t buffer[4096], input[4096];
    size_t used = 0;
    bool discard = false;
    for (;;) {
        ssize_t n = read(fd, input, sizeof(input));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            uint8_t byte = input[i];
            if (byte != '\n') {
                if (used == sizeof(buffer) - 1 || byte == 0) discard = true;
                if (!discard) buffer[used++] = byte;
                continue;
            }

            static const uint8_t invalid[] = "-ERR invalid request\r\n";
            const uint8_t* response = invalid;
            size_t len = sizeof(invalid) - 1;
            if (!discard) response = server->handler(server->ctx, buffer, used, &len);
            if (response && !send_response(fd, response, len)) goto done;
            used = 0;
            discard = false;
        }
    }
done:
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
