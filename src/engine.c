#include "calderadb/engine/engine.h"
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <string.h>
#include <pthread.h>

struct calderadb_engine {
    hot_tier_t* hot;
    cold_tier_t* cold;
    engine_stats_t stats;
    pthread_rwlock_t lock; 
};

static calderadb_engine_t* open_engine(size_t hot_capacity, const char* data_dir,
                                      sync_policy_t sync_policy, bool promote, bool create,
                                      const cold_tier_limits_t* limits) {
    calderadb_engine_t* engine = calloc(1, sizeof(calderadb_engine_t));
    if (!engine) return NULL;
    
    engine->hot = hot_tier_create(hot_capacity);
    if (!engine->hot) {
        free(engine);
        return NULL;
    }
    
    engine->cold = create ? cold_tier_create(data_dir, sync_policy) :
                            cold_tier_open_with_limits(data_dir, sync_policy, promote, limits);
    if (!engine->cold) {
        int error = errno;
        hot_tier_destroy(engine->hot);
        free(engine);
        errno = error;
        return NULL;
    }
    
    pthread_rwlock_init(&engine->lock, NULL);
    return engine;
}

calderadb_engine_t* engine_open(size_t hot_capacity, const char* data_dir,
                               sync_policy_t sync_policy, bool promote) {
    return engine_open_with_limits(hot_capacity, data_dir, sync_policy, promote, NULL);
}

calderadb_engine_t* engine_open_with_limits(size_t hot_capacity, const char* data_dir,
                                           sync_policy_t sync_policy, bool promote,
                                           const cold_tier_limits_t* limits) {
    return open_engine(hot_capacity, data_dir, sync_policy, promote, false, limits);
}

calderadb_engine_t* engine_create_with_sync_policy(size_t capacity, const char* directory,
                                                    sync_policy_t policy) {
    return open_engine(capacity, directory, policy, false, true, NULL);
}

calderadb_engine_t* engine_create(size_t hot_capacity, const char* data_dir) {
    return engine_create_with_sync_policy(hot_capacity, data_dir, SYNC_EVERYSEC);
}

bool engine_close(calderadb_engine_t* engine) {
    if (!engine) return true;
    hot_tier_destroy(engine->hot);
    bool ok = cold_tier_close(engine->cold);
    int error = errno;
    pthread_rwlock_destroy(&engine->lock);
    free(engine);
    if (!ok) errno = error;
    return ok;
}

void engine_destroy(calderadb_engine_t* engine) {
    engine_close(engine);
}

document_t* engine_get(calderadb_engine_t* engine, const char* key) {
    if (!engine || !key) return NULL;
    
    doc_id_t doc_id = {.data = (char*)key, .len = strlen(key)};
    
    // Fast path: try hot tier under read lock
    pthread_rwlock_rdlock(&engine->lock);
    __atomic_fetch_add(&engine->stats.total_gets, 1, __ATOMIC_RELAXED);
    
    document_t* doc = hot_tier_get(engine->hot, &doc_id);
    if (doc) {
        __atomic_fetch_add(&engine->stats.hot_hits, 1, __ATOMIC_RELAXED);
        pthread_rwlock_unlock(&engine->lock);
        return doc;
    }
    pthread_rwlock_unlock(&engine->lock);
    
    // Slow path: acquire write lock to access cold tier and promote
    pthread_rwlock_wrlock(&engine->lock);
    
    // Double check hot tier
    doc = hot_tier_get(engine->hot, &doc_id);
    if (doc) {
        __atomic_fetch_add(&engine->stats.hot_hits, 1, __ATOMIC_RELAXED);
        pthread_rwlock_unlock(&engine->lock);
        return doc;
    }
    
    doc = cold_tier_read(engine->cold, &doc_id);
    if (doc) {
        __atomic_fetch_add(&engine->stats.cold_hits, 1, __ATOMIC_RELAXED);
        
        size_t doc_size = hot_tier_document_bytes(doc);
        if (!doc->expires_at && doc_size <= hot_tier_capacity_bytes(engine->hot)) {
            while (hot_tier_used_bytes(engine->hot) > hot_tier_capacity_bytes(engine->hot) - doc_size) {
                document_t* evicted = hot_tier_evict_one(engine->hot);
                if (!evicted) break;
                document_free(evicted);
            }
            hot_tier_insert(engine->hot, doc);
        }
    } else {
        __atomic_fetch_add(&engine->stats.misses, 1, __ATOMIC_RELAXED);
    }
    
    pthread_rwlock_unlock(&engine->lock);
    return doc;
}

static bool store_locked(calderadb_engine_t* engine, document_t* doc) {
    __atomic_fetch_add(&engine->stats.total_sets, 1, __ATOMIC_RELAXED);
    
    bool ok = cold_tier_append(engine->cold, doc);
    if (ok) {
        hot_tier_remove(engine->hot, &doc->id);
        size_t capacity = hot_tier_capacity_bytes(engine->hot);
        size_t doc_size = hot_tier_document_bytes(doc);
        if (doc_size <= capacity) {
            while (hot_tier_used_bytes(engine->hot) > capacity - doc_size) {
                document_t* evicted = hot_tier_evict_one(engine->hot);
                if (!evicted) break;
                document_free(evicted);
            }
            hot_tier_insert(engine->hot, doc);
        }
    }
    return ok;
}

bool engine_set(calderadb_engine_t* engine, const char* key, const uint8_t* value, size_t value_len) {
    if (!engine || !key || !value) return false;
    document_t* doc = document_create(key, value, value_len);
    if (!doc) return false;

    pthread_rwlock_wrlock(&engine->lock);
    bool ok = store_locked(engine, doc);
    pthread_rwlock_unlock(&engine->lock);
    int error = errno;
    document_free(doc);
    errno = error;
    return ok;
}

engine_cas_result_t engine_cas(calderadb_engine_t* engine, const char* key,
                               const uint8_t* expected, size_t expected_len,
                               const uint8_t* value, size_t value_len) {
    if (!engine || !key || !expected || !value) return ENGINE_CAS_ERROR;
    pthread_rwlock_wrlock(&engine->lock);
    doc_id_t id = {.data = (char*)key, .len = strlen(key)};
    document_t* current = hot_tier_get(engine->hot, &id);
    if (!current) current = cold_tier_read(engine->cold, &id);
    engine_cas_result_t result = ENGINE_CAS_MISMATCH;
    int error = errno;
    if (!current && errno != ENOENT) {
        result = ENGINE_CAS_ERROR;
    } else if (current && current->payload.len == expected_len &&
               memcmp(current->payload.data, expected, expected_len) == 0) {
        document_t* replacement = document_create(key, value, value_len);
        result = replacement && store_locked(engine, replacement) ?
                 ENGINE_CAS_UPDATED : ENGINE_CAS_ERROR;
        error = errno;
        document_free(replacement);
    }
    document_free(current);
    pthread_rwlock_unlock(&engine->lock);
    errno = error;
    return result;
}

bool engine_expire(calderadb_engine_t* engine, const char* key, uint64_t seconds) {
    uint64_t now = time(NULL);
    if (!engine || !key || seconds > UINT64_MAX - now) {
        errno = EINVAL;
        return false;
    }
    doc_id_t id = {.data = (char*)key, .len = strlen(key)};
    pthread_rwlock_wrlock(&engine->lock);
    bool ok = cold_tier_expire(engine->cold, &id, now + seconds);
    if (ok) hot_tier_remove(engine->hot, &id);
    pthread_rwlock_unlock(&engine->lock);
    return ok;
}

bool engine_del(calderadb_engine_t* engine, const char* key) {
    if (!engine || !key) return false;
    
    doc_id_t doc_id = {.data = (char*)key, .len = strlen(key)};
    pthread_rwlock_wrlock(&engine->lock);
    __atomic_fetch_add(&engine->stats.total_dels, 1, __ATOMIC_RELAXED);
    
    bool removed = cold_tier_mark_deleted(engine->cold, &doc_id);
    if (removed) hot_tier_remove(engine->hot, &doc_id);

    pthread_rwlock_unlock(&engine->lock);
    return removed;
}

engine_stats_t engine_stats(calderadb_engine_t* engine) {
    engine_stats_t s = {0};
    if (engine) {
        pthread_rwlock_rdlock(&engine->lock);
        s.total_gets = __atomic_load_n(&engine->stats.total_gets, __ATOMIC_RELAXED);
        s.total_sets = __atomic_load_n(&engine->stats.total_sets, __ATOMIC_RELAXED);
        s.total_dels = __atomic_load_n(&engine->stats.total_dels, __ATOMIC_RELAXED);
        s.hot_hits = __atomic_load_n(&engine->stats.hot_hits, __ATOMIC_RELAXED);
        s.cold_hits = __atomic_load_n(&engine->stats.cold_hits, __ATOMIC_RELAXED);
        s.misses = __atomic_load_n(&engine->stats.misses, __ATOMIC_RELAXED);
        pthread_rwlock_unlock(&engine->lock);
    }
    return s;
}

hot_tier_t* engine_hot_tier(calderadb_engine_t* engine) {
    return engine ? engine->hot : NULL;
}

cold_tier_t* engine_cold_tier(calderadb_engine_t* engine) {
    return engine ? engine->cold : NULL;
}
