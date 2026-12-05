#ifndef CALDERADB_SERVER_H
#define CALDERADB_SERVER_H

#include <stdbool.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include "calderadb/core/types.h"

#define CALDERADB_SCAN_HEADER_LIMIT (4 * 65536 + 32)
#define CALDERADB_BINARY_LIMIT (1024 * 1024)
#define CALDERADB_MAX_CONNECTIONS 128
#define CALDERADB_UPLOAD_BUDGET (16 * 1024 * 1024)

typedef struct {
    int auth_ms;
    int frame_ms;
    int idle_ms;
    int reply_ms;
} tcp_server_timeouts_t;

#define CALDERADB_DEFAULT_TIMEOUTS ((tcp_server_timeouts_t){5000, 10000, 60000, 5000})

/* Opaque type */
typedef struct tcp_server tcp_server_t;

/* Request handler callback */
typedef uint8_t* (*request_handler_fn)(void* ctx, const uint8_t* req, size_t req_len, size_t* resp_len);

/* Create/destroy */
tcp_server_t* tcp_server_create(int port, int max_connections, request_handler_fn handler, void* ctx);
/* Token strings must outlive the running server. Configure before starting. */
void tcp_server_set_tokens(tcp_server_t* server, const char* client, const char* admin);
/* Call before starting to allow token-free access on loopback. */
void tcp_server_allow_unauthenticated(tcp_server_t* server);
/* Configure positive millisecond timeouts before starting. */
void tcp_server_set_timeouts(tcp_server_t* server, tcp_server_timeouts_t timeouts);
void tcp_server_destroy(tcp_server_t* server);

/* Run (blocking) */
void tcp_server_run(tcp_server_t* server);

void tcp_server_run_until(tcp_server_t* server, const volatile sig_atomic_t* stop);

/* Stop */
void tcp_server_stop(tcp_server_t* server);

/* Statistics */
int tcp_server_connections(tcp_server_t* server);

#endif /* CALDERADB_SERVER_H */
