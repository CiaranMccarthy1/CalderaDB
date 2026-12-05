#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include "calderadb/calderadb.h"

static volatile sig_atomic_t stop_requested;

void signal_handler(int sig) {
    (void)sig;
    stop_requested = 1;
}

/* Thread-local buffer for responses to avoid malloc/free since server doesn't free */
static __thread char resp_buf[CALDERADB_BINARY_LIMIT + 64];
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;

static const char* mutation_error(const char* fallback) {
    if (errno == ENOSPC) return "-ERR disk capacity reached\r\n";
    if (errno == ENOBUFS) return "-ERR index capacity reached\r\n";
    return fallback;
}

static int hex_digit(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    return -1;
}

static bool parse_hex_id(char* text, doc_id_t* id) {
    size_t len = strlen(text);
    *id = (doc_id_t){.data = text};
    if (strcmp(text, "-") == 0) return true;
    if (!len || len % 2) return false;
    for (size_t i = 0; i < len; i += 2) {
        int high = hex_digit(text[i]);
        int low = hex_digit(text[i + 1]);
        if (high < 0 || low < 0) return false;
        text[i / 2] = (char)((high << 4) | low);
    }
    id->len = len / 2;
    return true;
}

static void scan_response(cold_tier_t* tier, char* args) {
    char* save;
    char* limit_text = strtok_r(args, " ", &save);
    char* prefix_text = strtok_r(NULL, " ", &save);
    char* after_text = strtok_r(NULL, " ", &save);
    doc_id_t prefix, after;
    enum { MAX_SCAN_KEYS = 100 };
    int limit;
    if (!limit_text || !prefix_text || !after_text || strtok_r(NULL, " ", &save) ||
        !config_parse_number(limit_text, MAX_SCAN_KEYS, &limit) ||
        !parse_hex_id(prefix_text, &prefix) || !parse_hex_id(after_text, &after)) {
        snprintf(resp_buf, sizeof(resp_buf), "-ERR invalid SCAN syntax\r\n");
        return;
    }

    doc_id_t keys[MAX_SCAN_KEYS];
    size_t count;
    bool more;
    if (!cold_tier_scan(tier, &prefix, &after, keys, limit, &count, &more)) {
        snprintf(resp_buf, sizeof(resp_buf), "-ERR scan failed\r\n");
        return;
    }

    /* Reduce the page when long keys would exceed the response limit. */
    size_t bytes = 64;
    size_t page = 0;
    while (page < count && keys[page].len * 2 + 2 < sizeof(resp_buf) - bytes) {
        bytes += keys[page].len * 2 + 2;
        page++;
    }
    size_t offset = snprintf(resp_buf, sizeof(resp_buf), "+%zu %d\r\n", page, more || page < count);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < count; i++) {
        if (i < page) {
            for (size_t j = 0; j < keys[i].len; j++) {
                uint8_t byte = keys[i].data[j];
                resp_buf[offset++] = hex[byte >> 4];
                resp_buf[offset++] = hex[byte & 15];
            }
            resp_buf[offset++] = '\r';
            resp_buf[offset++] = '\n';
        }
        doc_id_free(&keys[i]);
    }
    resp_buf[offset] = '\0';
}

uint8_t* request_handler(void* ctx, const uint8_t* req, size_t req_len, size_t* resp_len) {
    calderadb_engine_t* engine = (calderadb_engine_t*)ctx;
    
    if (req_len >= 5 && memcmp(req, "BSET ", 5) == 0) {
        const char* reply = "-ERR binary SET failed\r\n";
        const uint8_t* newline = memchr(req, '\n', req_len);
        const uint8_t* space = newline ? memchr(req + 5, ' ', newline - req - 5) : NULL;
        if (space && space > req + 5 && space - req - 5 < 4096) {
            char key[4096];
            size_t key_len = space - req - 5;
            memcpy(key, req + 5, key_len);
            key[key_len] = '\0';
            size_t payload_len = req_len - (newline - req) - 1;
            if (engine_set(engine, key, newline + 1, payload_len)) {
                *resp_len = 5;
                return (uint8_t*)"+OK\r\n";
            }
            reply = mutation_error(reply);
        }
        *resp_len = strlen(reply);
        return (uint8_t*)reply;
    }

    if (req_len >= 5 && memcmp(req, "SCAN ", 5) == 0) {
        /* Bound concurrent copies of long keys while responses are assembled. */
        pthread_mutex_lock(&scan_lock);
        size_t args_len = req_len - 5;
        char* args = malloc(args_len + 1);
        if (args) {
            memcpy(args, req + 5, args_len);
            args[args_len] = '\0';
            scan_response(engine_cold_tier(engine), args);
            free(args);
        } else {
            snprintf(resp_buf, sizeof(resp_buf), "-ERR scan failed\r\n");
        }
        pthread_mutex_unlock(&scan_lock);
        *resp_len = strlen(resp_buf);
        return (uint8_t*)resp_buf;
    }

    // Copy request to a null-terminated string for easy parsing
    char cmd_buf[4096];
    size_t copy_len = req_len < sizeof(cmd_buf) - 1 ? req_len : sizeof(cmd_buf) - 1;
    memcpy(cmd_buf, req, copy_len);
    cmd_buf[copy_len] = '\0';

    // Strip trailing \r\n
    for (size_t i = copy_len; i > 0; ) {
        --i;
        if (cmd_buf[i] == '\r' || cmd_buf[i] == '\n') {
            cmd_buf[i] = '\0';
        } else {
            break;
        }
    }

    if (strcmp(cmd_buf, "PING") == 0) {
        snprintf(resp_buf, sizeof(resp_buf), "+PONG\r\n");
    } else if (strncmp(cmd_buf, "SET ", 4) == 0) {
        char* key = cmd_buf + 4;
        char* space = strchr(key, ' ');
        if (space) {
            *space = '\0';
            char* value = space + 1;
            if (engine_set(engine, key, (const uint8_t*)value, strlen(value))) {
                snprintf(resp_buf, sizeof(resp_buf), "+OK\r\n");
            } else {
                snprintf(resp_buf, sizeof(resp_buf), "%s", mutation_error("-ERR internal error\r\n"));
            }
        } else {
            snprintf(resp_buf, sizeof(resp_buf), "-ERR invalid SET syntax\r\n");
        }
    } else if (strncmp(cmd_buf, "CAS ", 4) == 0) {
        char* key = cmd_buf + 4;
        char* expected = strchr(key, ' ');
        char* value = expected ? strchr(expected + 1, ' ') : NULL;
        const char* reply = "-ERR invalid CAS syntax\r\n";
        if (expected && expected != key && value) {
            *expected++ = '\0';
            *value++ = '\0';
            engine_cas_result_t result = engine_cas(engine, key,
                (const uint8_t*)expected, strlen(expected),
                (const uint8_t*)value, strlen(value));
            reply = result == ENGINE_CAS_UPDATED ? "+OK\r\n" :
                    result == ENGINE_CAS_MISMATCH ? "-MISMATCH\r\n" :
                    mutation_error("-ERR storage failure\r\n");
        }
        snprintf(resp_buf, sizeof(resp_buf), "%s", reply);
    } else if (strncmp(cmd_buf, "BGET ", 5) == 0) {
        document_t* doc = engine_get(engine, cmd_buf + 5);
        if (doc && doc->payload.len <= CALDERADB_BINARY_LIMIT) {
            size_t header = snprintf(resp_buf, sizeof(resp_buf), "$%zu\r\n", doc->payload.len);
            memcpy(resp_buf + header, doc->payload.data, doc->payload.len);
            *resp_len = header + doc->payload.len;
            document_free(doc);
            return (uint8_t*)resp_buf;
        }
        snprintf(resp_buf, sizeof(resp_buf), "%s", !doc && errno == ENOENT ?
                 "-NOT_FOUND\r\n" : "-ERR binary GET failed\r\n");
        document_free(doc);
    } else if (strncmp(cmd_buf, "GET ", 4) == 0) {
        char* key = cmd_buf + 4;
        document_t* doc = engine_get(engine, key);
        if (doc) {
            if (doc->payload.len > 8190 || memchr(doc->payload.data, '\0', doc->payload.len) ||
                memchr(doc->payload.data, '\n', doc->payload.len) ||
                memchr(doc->payload.data, '\r', doc->payload.len)) {
                snprintf(resp_buf, sizeof(resp_buf), "-ERR use BGET\r\n");
            } else {
                snprintf(resp_buf, sizeof(resp_buf), "+%.*s\r\n", (int)doc->payload.len, doc->payload.data);
            }
            document_free(doc);
        } else {
            snprintf(resp_buf, sizeof(resp_buf), "%s", errno == ENOENT ?
                     "-NOT_FOUND\r\n" : "-ERR storage failure\r\n");
        }
    } else if (strncmp(cmd_buf, "EXPIRE ", 7) == 0) {
        char* key = cmd_buf + 7;
        char* arg = strchr(key, ' ');
        int seconds;
        const char* reply = "-ERR invalid EXPIRE syntax\r\n";
        if (arg && arg != key && (strcmp(arg + 1, "0") == 0 ||
                                    config_parse_number(arg + 1, INT_MAX, &seconds))) {
            *arg++ = '\0';
            if (arg[0] == '0' && !arg[1]) seconds = 0;
            reply = engine_expire(engine, key, seconds) ? "+OK\r\n" :
                    errno == ENOENT ? "-NOT_FOUND\r\n" : mutation_error("-ERR storage failure\r\n");
        }
        snprintf(resp_buf, sizeof(resp_buf), "%s", reply);
    } else if (strncmp(cmd_buf, "DEL ", 4) == 0) {
        char* key = cmd_buf + 4;
        if (engine_del(engine, key)) {
            snprintf(resp_buf, sizeof(resp_buf), "+OK\r\n");
        } else {
            snprintf(resp_buf, sizeof(resp_buf), "%s", errno == ENOENT ?
                     "-NOT_FOUND\r\n" : mutation_error("-ERR storage failure\r\n"));
        }
    } else if (strcmp(cmd_buf, "COMPACT") == 0) {
        bool ok = cold_tier_compact(engine_cold_tier(engine));
        snprintf(resp_buf, sizeof(resp_buf), "%s", ok ? "+OK\r\n" : "-ERR maintenance failed\r\n");
    } else if (strcmp(cmd_buf, "BACKUP") == 0 || strncmp(cmd_buf, "BACKUP ", 7) == 0) {
        cold_tier_t* tier = engine_cold_tier(engine);
        const char* directory = getenv("CALDERADB_BACKUP_DIR");
        bool ok = cmd_buf[6] ? cold_tier_backup_named(tier, directory, cmd_buf + 7) :
                               cold_tier_backup(tier, directory);
        const char* reply = ok ? "+OK\r\n" :
            directory && errno == EEXIST ? "-ERR backup already exists\r\n" : "-ERR maintenance failed\r\n";
        snprintf(resp_buf, sizeof(resp_buf), "%s", reply);
    } else if (strcmp(cmd_buf, "READY") == 0) {
        snprintf(resp_buf, sizeof(resp_buf), "%s", cold_tier_healthy(engine_cold_tier(engine)) ?
                 "+READY\r\n" : "-ERR storage unhealthy\r\n");
    } else if (strcmp(cmd_buf, "STATS") == 0) {
        engine_stats_t s = engine_stats(engine);
        hot_tier_t* hot = engine_hot_tier(engine);
        cold_tier_t* cold = engine_cold_tier(engine);
        
        sync_policy_t pol = cold_tier_sync_policy(cold);
        const char* pol_str = config_sync_policy_to_string(pol);
        uint64_t unsynced = cold_tier_unsynced_bytes(cold);
        uint64_t last_sync = cold_tier_last_sync_time(cold);
        
        snprintf(resp_buf, sizeof(resp_buf), 
            "+gets:%zu sets:%zu dels:%zu hot_hits:%zu cold_hits:%zu misses:%zu hot_docs:%zu hot_bytes:%zu cold_docs:%zu cold_bytes:%zu index_bytes:%zu sync_policy:%s unsynced_bytes:%lu last_sync:%lu log_bytes:%llu writable:%d\r\n",
            s.total_gets, s.total_sets, s.total_dels, s.hot_hits, s.cold_hits, s.misses,
            hot_tier_doc_count(hot), hot_tier_used_bytes(hot),
            cold_tier_doc_count(cold), cold_tier_total_bytes(cold), cold_tier_index_bytes(cold),
            pol_str, (unsigned long)unsynced, (unsigned long)last_sync,
            (unsigned long long)cold_tier_log_bytes(cold), cold_tier_healthy(cold));
    } else {
        snprintf(resp_buf, sizeof(resp_buf), "-ERR unknown command\r\n");
    }

    *resp_len = strlen(resp_buf);
    return (uint8_t*)resp_buf;
}

struct replica_job {
    cold_tier_t* tier;
    const char* directory;
    atomic_bool stop;
};

static void* replicate(void* arg) {
    struct replica_job* job = arg;
    while (!job->stop) {
        if (!cold_tier_replicate(job->tier, job->directory))
            fprintf(stderr, "CalderaDB replica snapshot failed\n");
        for (int i = 0; i < 5 && !job->stop; i++) sleep(1);
    }
    return NULL;
}

static void print_usage(const char* prog) {
    printf("Usage: %s [options]\n", prog);
    printf("Options:\n");
    printf("  --port <port>                 TCP port for incoming client connections (default: 9090)\n");
    printf("  --data-dir <path>             Filesystem directory for cold tier storage (default: ./calderadb-data)\n");
    printf("  --hot-capacity <MB>           Maximum RAM capacity allocated for hot tier (in MB) (default: 1024)\n");
    printf("  --disk-budget <MiB>           Budget for the log plus compaction copy (default: 65536)\n");
    printf("  --index-budget <MiB>          Cold index memory budget (default: 128)\n");
    printf("  --max-record-size <MiB>       Stored value size limit (default: 1)\n");
    printf("  --max-connections <count>     Active connection limit (default and maximum: 128)\n");
    printf("  --sync-policy <always|everysec|no>  Durability sync policy for cold tier (default: everysec)\n");
    printf("  --sync-policy=<val>           Durability sync policy for cold tier\n");
    printf("  --promote                     Fence snapshot updates and serve the replica\n");
    printf("  --compact                     Compact the data directory and exit\n");
    printf("  --init                        Initialize a new data directory and exit\n");
    printf("  --migrate                     Upgrade an offline legacy log to v2 and exit\n");
    printf("  --verify-backup <path>        Check a snapshot without modifying it and exit\n");
    printf("  --allow-unauthenticated       Allow token-free access for local development\n");
    printf("  --config <path>               Load configuration file\n");
    printf("  --help, -h                    Show this help message\n");
}

int main(int argc, char** argv) {
    printf("CalderaDB v0.1.0 - Access-Aware NoSQL Database\n");
    printf("Built: %s %s\n", __DATE__, __TIME__);
    
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    
    calderadb_config_t config;
    config_init_default(&config);
    
    bool compact = false;
    bool promote = false;
    bool initialize = false;
    bool migrate = false;
    const char* verify_path = NULL;
    bool allow_unauthenticated = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            if (!config_load(argv[++i], &config)) return 1;
        } else if (strcmp(argv[i], "--promote") == 0) {
            promote = true;
        } else if (strcmp(argv[i], "--compact") == 0) {
            compact = true;
        } else if (strcmp(argv[i], "--init") == 0) {
            initialize = true;
        } else if (strcmp(argv[i], "--migrate") == 0) {
            migrate = true;
        } else if (strcmp(argv[i], "--verify-backup") == 0 && i + 1 < argc) {
            verify_path = argv[++i];
        } else if (strcmp(argv[i], "--allow-unauthenticated") == 0) {
            allow_unauthenticated = true;
        } else if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            if (strlen(argv[++i]) > CALDERADB_DATA_DIR_MAX) goto invalid;
            strcpy(config.data_dir, argv[i]);
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            if (!config_parse_number(argv[++i], 65535, &config.port)) goto invalid;
        } else if (strcmp(argv[i], "--hot-capacity") == 0 && i + 1 < argc) {
            if (!config_parse_mib(argv[++i], 1048576, &config.hot_capacity_bytes)) goto invalid;
        } else if (strcmp(argv[i], "--disk-budget") == 0 && i + 1 < argc) {
            int mb;
            if (!config_parse_number(argv[++i], INT_MAX, &mb)) goto invalid;
            config.storage_limits.disk_bytes = (uint64_t)mb * 1024 * 1024;
        } else if (strcmp(argv[i], "--index-budget") == 0 && i + 1 < argc) {
            if (!config_parse_mib(argv[++i], INT_MAX, &config.storage_limits.index_bytes))
                goto invalid;
        } else if (strcmp(argv[i], "--max-record-size") == 0 && i + 1 < argc) {
            if (!config_parse_mib(argv[++i], 4095, &config.storage_limits.max_value_bytes))
                goto invalid;
        } else if (strcmp(argv[i], "--max-connections") == 0 && i + 1 < argc) {
            if (!config_parse_number(argv[++i], CALDERADB_MAX_CONNECTIONS, &config.max_connections))
                goto invalid;
        } else if (strcmp(argv[i], "--sync-policy") == 0 && i + 1 < argc) {
            config.sync_policy = config_parse_sync_policy(argv[++i]);
        } else if (strncmp(argv[i], "--sync-policy=", 14) == 0) {
            config.sync_policy = config_parse_sync_policy(argv[i] + 14);
        } else {
            goto invalid;
        }
    }
    
    if (config.sync_policy == (sync_policy_t)-1 ||
        compact + promote + initialize + migrate + (verify_path != NULL) > 1 ||
        (promote && getenv("CALDERADB_REPLICA_DIR"))) goto invalid;
    if (verify_path) {
        if (!cold_tier_verify_backup(verify_path, &config.storage_limits)) {
            perror("CalderaDB verify backup");
            return 1;
        }
        puts("Backup verified.");
        return 0;
    }
    if (initialize || migrate) {
        bool ok = initialize ? cold_tier_initialize(config.data_dir) :
                  cold_tier_migrate_with_limits(config.data_dir, &config.storage_limits);
        if (!ok) perror(initialize ? "CalderaDB initialization" : "CalderaDB migration");
        return ok ? 0 : 1;
    }
    if (compact) {
        cold_tier_t* tier = cold_tier_open_with_limits(config.data_dir, SYNC_ALWAYS, false,
                                                      &config.storage_limits);
        if (!tier) {
            perror("CalderaDB open for compaction");
            return 1;
        }
        bool ok = cold_tier_compact(tier);
        bool closed = cold_tier_close(tier);
        if (!ok) fprintf(stderr, "Compaction failed\n");
        return ok && closed ? 0 : 1;
    }

    const char* client_token = getenv("CALDERADB_CLIENT_TOKEN");
    const char* admin_token = getenv("CALDERADB_ADMIN_TOKEN");
    if ((client_token && !*client_token) || (admin_token && !*admin_token) ||
        (client_token && admin_token && strcmp(client_token, admin_token) == 0) ||
        (allow_unauthenticated && (client_token || admin_token))) goto invalid;
    if (!client_token && !admin_token && !allow_unauthenticated) {
        fprintf(stderr, "CalderaDB requires a client or admin token. Use --allow-unauthenticated for local development.\n");
        return 1;
    }

    printf("Data directory: %s\n", config.data_dir);
    printf("Port: %d\n", config.port);
    printf("Hot tier capacity: %zu MB\n", config.hot_capacity_bytes / (1024 * 1024));
    printf("Sync policy: %s\n", config_sync_policy_to_string(config.sync_policy));
    
    calderadb_engine_t* engine = engine_open_with_limits(config.hot_capacity_bytes, config.data_dir,
        config.sync_policy, promote, &config.storage_limits);
    if (!engine) {
        if (errno == ENOENT)
            fprintf(stderr, "CalderaDB store missing. Check the data path and mount. Use --init for a new store.\n");
        else
            perror("CalderaDB open store");
        return 1;
    }
    
    /* Create TCP server */
    tcp_server_t* server = tcp_server_create(config.port, config.max_connections, request_handler, engine);
    if (!server) {
        fprintf(stderr, "Failed to create server\n");
        engine_destroy(engine);
        return 1;
    }
    
    tcp_server_set_tokens(server, client_token, admin_token);
    tcp_server_set_timeouts(server, config.timeouts);
    if (allow_unauthenticated) tcp_server_allow_unauthenticated(server);

    printf("Server running on port %d\n", config.port);
    printf("Press Ctrl+C to stop\n");
    
    struct replica_job replica = {
        .tier = engine_cold_tier(engine),
        .directory = getenv("CALDERADB_REPLICA_DIR")
    };
    pthread_t replica_thread;
    if (replica.directory && pthread_create(&replica_thread, NULL, replicate, &replica) != 0) {
        fprintf(stderr, "Failed to start replica worker\n");
        tcp_server_destroy(server);
        engine_destroy(engine);
        return 1;
    }

    /* Run server (blocking) */
    tcp_server_run_until(server, &stop_requested);
    
    if (replica.directory) {
        replica.stop = true;
        pthread_join(replica_thread, NULL);
    }

    /* Cleanup */
    tcp_server_destroy(server);
    if (!engine_close(engine)) return 1;
    
    printf("Shutdown complete.\n");
    return 0;
invalid:
    fprintf(stderr, "Invalid configuration or command-line option\n");
    return 1;
}
