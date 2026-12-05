#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#ifndef CALDERADB_ENGINE_H
#define CALDERADB_ENGINE_H

#include <pthread.h>
#include <stddef.h>
#include <stdbool.h>
#include "calderadb/core/types.h"
#include "calderadb/hot/hotTier.h"
#include "calderadb/cold/coldTier.h"

typedef struct calderadb_engine calderadb_engine_t;

typedef struct {
    size_t total_gets;
    size_t total_sets;
    size_t total_dels;
    size_t hot_hits;
    size_t cold_hits;
    size_t misses;
} engine_stats_t;

calderadb_engine_t* engine_create(size_t hot_capacity, const char* data_dir);
calderadb_engine_t* engine_create_with_sync_policy(size_t hot_capacity, const char* data_dir, sync_policy_t sync_policy);
calderadb_engine_t* engine_open(size_t capacity, const char* directory, sync_policy_t policy, bool promote);
calderadb_engine_t* engine_open_with_limits(size_t capacity, const char* directory, sync_policy_t policy,
                                           bool promote, const cold_tier_limits_t* limits);
/* Releases the engine and reports the result of closing its storage. */
bool engine_close(calderadb_engine_t* engine);
void engine_destroy(calderadb_engine_t* engine);

// Core operations
document_t* engine_get(calderadb_engine_t* engine, const char* key);
bool engine_set(calderadb_engine_t* engine, const char* key, const uint8_t* value, size_t value_len);
typedef enum {
    ENGINE_CAS_UPDATED,
    ENGINE_CAS_MISMATCH,
    ENGINE_CAS_ERROR
} engine_cas_result_t;

engine_cas_result_t engine_cas(calderadb_engine_t* engine, const char* key,
                               const uint8_t* expected, size_t expected_len,
                               const uint8_t* value, size_t value_len);
bool engine_expire(calderadb_engine_t* engine, const char* key, uint64_t seconds);
bool engine_del(calderadb_engine_t* engine, const char* key);

engine_stats_t engine_stats(calderadb_engine_t* engine);
hot_tier_t* engine_hot_tier(calderadb_engine_t* engine);
cold_tier_t* engine_cold_tier(calderadb_engine_t* engine);

#endif
