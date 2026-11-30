#include "calderadb/cold/coldTier.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <stdatomic.h>
#include <sys/file.h>

#ifdef __APPLE__
#define fdatasync(fd) fcntl(fd, F_FULLFSYNC)
#endif

/* Index entry */
typedef struct {
    uint64_t offset;
    uint64_t compacted_offset;
    uint64_t expires_at;
    uint32_t payload_len;
    uint32_t version;
    timestamp_t modified_at;
} index_entry_t;

struct cold_tier {
    char data_path[256];
    char index_path[256];
    int fd;
    FILE* data_fp;
    FILE* index_fp;
    hashtable_t* index;
    _Atomic size_t total_bytes;
    _Atomic size_t doc_count;
    _Atomic uint64_t current_offset;
    sync_policy_t sync_policy;
    _Atomic uint64_t bytes_since_sync;
    _Atomic uint64_t last_sync_time;
    pthread_t sync_thread;
    _Atomic bool sync_thread_running;
    _Atomic bool healthy;
    pthread_mutex_t write_lock;
};

// ponytail: real xxHash64 in ~30 lines
#define XXH_PRIME64_1 0x9E3779B185EBCA87ULL
#define XXH_PRIME64_2 0xC2B2AE3D27D4EB4FULL
#define XXH_PRIME64_3 0x165667B19E3779F9ULL
#define XXH_PRIME64_4 0x85EBCA77C2B2AE63ULL
#define XXH_PRIME64_5 0x27D4EB2F165667C5ULL

static inline uint64_t xxh_rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static inline uint64_t xxh_round(uint64_t acc, uint64_t input) {
    return xxh_rotl64(acc + input * XXH_PRIME64_2, 31) * XXH_PRIME64_1;
}

static uint64_t xxhash64(const uint8_t* data, size_t len) {
    const uint8_t* p = data;
    const uint8_t* const bEnd = data + len;
    uint64_t h64;

    if (len >= 32) {
        const uint8_t* const limit = bEnd - 32;
        uint64_t v1 = XXH_PRIME64_1 + XXH_PRIME64_2;
        uint64_t v2 = XXH_PRIME64_2;
        uint64_t v3 = 0;
        uint64_t v4 = (uint64_t)0 - XXH_PRIME64_1;
        do {
            uint64_t k1, k2, k3, k4;
            memcpy(&k1, p, 8); memcpy(&k2, p + 8, 8);
            memcpy(&k3, p + 16, 8); memcpy(&k4, p + 24, 8);
            v1 = xxh_round(v1, k1); v2 = xxh_round(v2, k2);
            v3 = xxh_round(v3, k3); v4 = xxh_round(v4, k4);
            p += 32;
        } while (p <= limit);
        h64 = xxh_rotl64(v1, 1) + xxh_rotl64(v2, 7) + xxh_rotl64(v3, 12) + xxh_rotl64(v4, 18);
        h64 = (h64 ^ xxh_round(0, v1)) * XXH_PRIME64_1 + XXH_PRIME64_4;
        h64 = (h64 ^ xxh_round(0, v2)) * XXH_PRIME64_1 + XXH_PRIME64_4;
        h64 = (h64 ^ xxh_round(0, v3)) * XXH_PRIME64_1 + XXH_PRIME64_4;
        h64 = (h64 ^ xxh_round(0, v4)) * XXH_PRIME64_1 + XXH_PRIME64_4;
    } else {
        h64 = XXH_PRIME64_5;
    }
    h64 += (uint64_t)len;

    while ((size_t)(bEnd - p) >= 8) {
        uint64_t k1;
        memcpy(&k1, p, 8);
        h64 ^= xxh_round(0, k1);
        h64 = xxh_rotl64(h64, 27) * XXH_PRIME64_1 + XXH_PRIME64_4;
        p += 8;
    }
    if ((size_t)(bEnd - p) >= 4) {
        uint32_t k1;
        memcpy(&k1, p, 4);
        h64 ^= (uint64_t)(k1) * XXH_PRIME64_1;
        h64 = xxh_rotl64(h64, 23) * XXH_PRIME64_2 + XXH_PRIME64_3;
        p += 4;
    }
    while (p < bEnd) {
        h64 ^= (*p) * XXH_PRIME64_5;
        h64 = xxh_rotl64(h64, 11) * XXH_PRIME64_1;
        p++;
    }

    h64 ^= h64 >> 33;
    h64 *= XXH_PRIME64_2;
    h64 ^= h64 >> 29;
    h64 *= XXH_PRIME64_3;
    h64 ^= h64 >> 32;
    return h64;
}

static void* sync_thread_func(void* arg) {
    cold_tier_t* tier = (cold_tier_t*)arg;
    while (tier->sync_thread_running) {
        sleep(1);
        if (!tier->sync_thread_running) break;

        pthread_mutex_lock(&tier->write_lock);
        if (tier->fd >= 0) {
            int ret = fdatasync(tier->fd);
            if (ret == 0) {
                atomic_store_explicit(&tier->bytes_since_sync, 0, memory_order_relaxed);
                atomic_store_explicit(&tier->last_sync_time, (uint64_t)time(NULL), memory_order_relaxed);
            } else {
                perror("CalderaDB background sync");
                tier->healthy = false;
            }
        }
        pthread_mutex_unlock(&tier->write_lock);
    }
    return NULL;
}

static bool sync_directory(const char* path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

static bool mark_promoted(cold_tier_t* tier, const char* directory);

cold_tier_t* cold_tier_open(const char* data_dir, sync_policy_t sync_policy, bool promote) {
    if (!data_dir || !*data_dir || strlen(data_dir) + sizeof("/index.flux") > 256) return NULL;
    
    cold_tier_t* tier = calloc(1, sizeof(cold_tier_t));
    if (!tier) return NULL;
    
    tier->sync_policy = sync_policy;
    atomic_init(&tier->bytes_since_sync, 0);
    atomic_init(&tier->last_sync_time, (uint64_t)time(NULL));
    atomic_init(&tier->healthy, true);
    pthread_mutex_init(&tier->write_lock, NULL);
    
    snprintf(tier->data_path, sizeof(tier->data_path), "%s/data.flux", data_dir);
    snprintf(tier->index_path, sizeof(tier->index_path), "%s/index.flux", data_dir);
    
    /* Create directory if it doesn't exist */
    struct stat st;
    if (stat(data_dir, &st) != 0) {
        char parent[sizeof(tier->data_path)];
        strcpy(parent, data_dir);
        size_t len = strlen(parent);
        while (len > 1 && parent[len - 1] == '/') parent[--len] = '\0';
        char* slash = strrchr(parent, '/');
        if (slash) *slash = '\0';
        if (mkdir(data_dir, 0750) != 0 ||
            !sync_directory(slash ? (*parent ? parent : "/") : ".")) {
            pthread_mutex_destroy(&tier->write_lock);
            free(tier);
            return NULL;
        }
    }
    
    /* Lock before opening the log because snapshot publication can replace it. */
    tier->index_fp = fopen(tier->index_path, "ab+");
    if (!tier->index_fp || flock(fileno(tier->index_fp), LOCK_EX | LOCK_NB) != 0) goto failed;

    char marker_path[sizeof(tier->data_path)];
    struct stat marker;
    snprintf(marker_path, sizeof(marker_path), "%s/promoted", data_dir);
    bool promoted = lstat(marker_path, &marker) == 0;
    if (!promoted && errno != ENOENT) goto failed;
    snprintf(marker_path, sizeof(marker_path), "%s/standby", data_dir);
    bool standby = lstat(marker_path, &marker) == 0;
    if ((!standby && errno != ENOENT) || (standby && !promoted && !promote) ||
        (promote && (!standby || stat(tier->data_path, &marker) != 0))) goto failed;

    tier->data_fp = fopen(tier->data_path, "ab+");
    if (!tier->data_fp) goto failed;
    tier->fd = fileno(tier->data_fp);
    if (setvbuf(tier->data_fp, NULL, _IONBF, 0) != 0) goto failed;

    tier->index = hashtable_create(1024);
    if (!tier->index) {
        fclose(tier->data_fp);
        fclose(tier->index_fp);
        pthread_mutex_destroy(&tier->write_lock);
        free(tier);
        return NULL;
    }
    
    tier->total_bytes = 0;
    tier->doc_count = 0;
    tier->current_offset = 0;
    
    /* Recover index from data file */
    if (!sync_directory(data_dir) || !cold_tier_recover(tier) ||
        (promote && !mark_promoted(tier, data_dir))) {
        cold_tier_destroy(tier);
        return NULL;
    }
    
    /* Spawn background sync thread for SYNC_EVERYSEC */
    if (tier->sync_policy == SYNC_EVERYSEC) {
        tier->sync_thread_running = 1;
        if (pthread_create(&tier->sync_thread, NULL, sync_thread_func, tier) != 0) {
            tier->sync_thread_running = false;
            cold_tier_destroy(tier);
            return NULL;
        }
    }
    
    return tier;

failed:
    cold_tier_destroy(tier);
    return NULL;
}

cold_tier_t* cold_tier_create(const char* directory, sync_policy_t policy) {
    return cold_tier_open(directory, policy, false);
}

void cold_tier_destroy(cold_tier_t* tier) {
    if (!tier) return;
    
    if (tier->sync_policy == SYNC_EVERYSEC && tier->sync_thread_running) {
        tier->sync_thread_running = 0;
        pthread_join(tier->sync_thread, NULL);
    }
    
    if (tier->data_fp) {
        if (fflush(tier->data_fp) != 0 || fdatasync(tier->fd) != 0)
            perror("CalderaDB shutdown sync");
    }
    
    if (tier->index) {
        ht_iter_t* iter = hashtable_iter_create(tier->index);
        if (iter) {
            doc_id_t key;
            document_t* val;
            while (hashtable_iter_next(iter, &key, &val)) {
                free(val); // index_entry_t
            }
            hashtable_iter_destroy(iter);
        }
        hashtable_destroy(tier->index);
    }
    if (tier->data_fp) fclose(tier->data_fp);
    if (tier->index_fp) fclose(tier->index_fp);
    pthread_mutex_destroy(&tier->write_lock);
    free(tier);
}

#define EXPIRATION_RECORD (UINT32_MAX - 1)

static bool write_record(FILE* fp, const doc_id_t* id, const uint8_t* payload,
                         uint32_t len, size_t bytes) {
    uint32_t id_len = id->len;
    uint64_t checksum = bytes || len != UINT32_MAX ? xxhash64(payload, bytes) : 0;
    return fwrite(&id_len, 1, 4, fp) == 4 &&
           fwrite(id->data, 1, id_len, fp) == id_len &&
           fwrite(&len, 1, 4, fp) == 4 &&
           (!bytes || fwrite(payload, 1, bytes, fp) == bytes) &&
           fwrite(&checksum, 1, 8, fp) == 8;
}

/* The caller holds write_lock. */
static bool append_record(cold_tier_t* tier, const doc_id_t* id,
                          const uint8_t* payload, uint32_t len) {
    if (!tier->healthy) return false;

    size_t bytes = len == UINT32_MAX ? 0 : len == EXPIRATION_RECORD ? 8 : len;
    FILE* fp = tier->data_fp;
    if (!write_record(fp, id, payload, len, bytes) || fflush(fp) != 0 ||
        (tier->sync_policy == SYNC_ALWAYS && fdatasync(tier->fd) != 0)) {
        perror("CalderaDB append");
        tier->healthy = false;
        clearerr(fp);
        if (ftruncate(tier->fd, tier->current_offset) != 0 || fdatasync(tier->fd) != 0)
            perror("CalderaDB append rollback");
        return false;
    }

    size_t record_len = 16 + id->len + bytes;
    tier->current_offset += record_len;
    if (tier->sync_policy == SYNC_ALWAYS)
        tier->last_sync_time = time(NULL);
    else
        tier->bytes_since_sync += record_len;
    return true;
}

bool cold_tier_append(cold_tier_t* tier, document_t* doc) {
    if (!tier || !doc || !doc->id.len || doc->id.len > 65536 ||
        doc->payload.len >= EXPIRATION_RECORD) return false;

    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, &doc->id);
    bool added = entry == NULL;
    if (added) {
        entry = calloc(1, sizeof(*entry));
        if (!entry || !hashtable_insert(tier->index, &doc->id, (document_t*)entry)) {
            free(entry);
            pthread_mutex_unlock(&tier->write_lock);
            return false;
        }
    }

    uint64_t offset = tier->current_offset;
    bool ok = append_record(tier, &doc->id, doc->payload.data, doc->payload.len);
    if (ok) {
        tier->doc_count += added;
        tier->total_bytes -= entry->payload_len;
        *entry = (index_entry_t){.offset = offset, .payload_len = doc->payload.len,
                                 .version = doc->version, .modified_at = doc->modified_at};
        tier->total_bytes += entry->payload_len;
    } else if (added) {
        hashtable_remove(tier->index, &doc->id);
        free(entry);
    }
    pthread_mutex_unlock(&tier->write_lock);
    return ok;
}

document_t* cold_tier_read(cold_tier_t* tier, const doc_id_t* id) {
    errno = EINVAL;
    if (!tier || !id) return NULL;
    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, id);
    document_t* doc = NULL;
    int error = ENOENT;
    if (entry && (!entry->expires_at || entry->expires_at > (uint64_t)time(NULL))) {
        size_t len = 16 + id->len + entry->payload_len;
        uint8_t* record = malloc(len);
        error = ENOMEM;
        if (record) {
            uint32_t id_len, payload_len;
            uint64_t checksum;
            error = EIO;
            if (fseeko(tier->data_fp, entry->offset, SEEK_SET) == 0 &&
                fread(record, 1, len, tier->data_fp) == len) {
                memcpy(&id_len, record, 4);
                memcpy(&payload_len, record + 4 + id->len, 4);
                memcpy(&checksum, record + len - 8, 8);
                if (id_len == id->len && payload_len == entry->payload_len &&
                    memcmp(record + 4, id->data, id->len) == 0 &&
                    checksum == xxhash64(record + 8 + id->len, payload_len)) {
                    doc = document_create(id->data, record + 8 + id->len, payload_len);
                    error = doc ? 0 : ENOMEM;
                    if (doc) {
                        doc->version = entry->version;
                        doc->modified_at = entry->modified_at;
                        doc->location = TIER_COLD;
                        doc->expires_at = entry->expires_at;
                    }
                }
            }
            free(record);
            if (error == EIO) {
                fprintf(stderr, "CalderaDB read failed at offset %llu\n",
                        (unsigned long long)entry->offset);
                tier->healthy = false;
            }
        }
    }
    pthread_mutex_unlock(&tier->write_lock);
    errno = error;
    return doc;
}

bool cold_tier_mark_deleted(cold_tier_t* tier, const doc_id_t* id) {
    if (!tier || !id) return false;

    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, id);
    bool found = entry && (!entry->expires_at || entry->expires_at > (uint64_t)time(NULL));
    bool removed = found && append_record(tier, id, NULL, UINT32_MAX);
    if (removed) {
        tier->doc_count--;
        tier->total_bytes -= entry->payload_len;
        hashtable_remove(tier->index, id);
        free(entry);
    }
    pthread_mutex_unlock(&tier->write_lock);
    errno = removed ? 0 : found ? EIO : ENOENT;
    return removed;
}

bool cold_tier_expire(cold_tier_t* tier, const doc_id_t* id, uint64_t deadline) {
    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, id);
    bool found = entry && (!entry->expires_at || entry->expires_at > (uint64_t)time(NULL));
    bool ok = found && append_record(tier, id, (const uint8_t*)&deadline, EXPIRATION_RECORD);
    if (ok) entry->expires_at = deadline;
    pthread_mutex_unlock(&tier->write_lock);
    errno = ok ? 0 : found ? EIO : ENOENT;
    return ok;
}

static int compare_ids(const doc_id_t* left, const doc_id_t* right) {
    size_t common = left->len < right->len ? left->len : right->len;
    int difference = common ? memcmp(left->data, right->data, common) : 0;
    if (difference) return difference;
    return (left->len > right->len) - (left->len < right->len);
}

bool cold_tier_scan(cold_tier_t* tier, const doc_id_t* prefix, const doc_id_t* after,
                    doc_id_t* keys, size_t limit, size_t* count, bool* more) {
    *count = 0;
    *more = false;
    if (!limit) return false;

    pthread_mutex_lock(&tier->write_lock);
    ht_iter_t* iter = hashtable_iter_create(tier->index);
    bool ok = iter != NULL;
    doc_id_t key;
    document_t* value;
    uint64_t now = time(NULL);
    while (ok && hashtable_iter_next(iter, &key, &value)) {
        index_entry_t* entry = (index_entry_t*)value;
        if ((entry->expires_at && entry->expires_at <= now) || key.len < prefix->len ||
            (prefix->len && memcmp(key.data, prefix->data, prefix->len)) ||
            compare_ids(&key, after) <= 0) continue;

        size_t position = *count;
        while (position && compare_ids(&key, &keys[position - 1]) < 0) position--;
        if (*count == limit) {
            *more = true;
            if (position == limit) continue;
        }
        char* copy = malloc(key.len);
        if (!copy) {
            ok = false;
            break;
        }
        memcpy(copy, key.data, key.len);
        if (*count == limit) doc_id_free(&keys[limit - 1]);
        else (*count)++;
        memmove(keys + position + 1, keys + position,
                (*count - position - 1) * sizeof(*keys));
        keys[position] = (doc_id_t){.data = copy, .len = key.len};
    }
    hashtable_iter_destroy(iter);
    pthread_mutex_unlock(&tier->write_lock);
    if (!ok) {
        while (*count) doc_id_free(&keys[--*count]);
    }
    return ok;
}

size_t cold_tier_total_bytes(const cold_tier_t* tier) {
    return tier ? tier->total_bytes : 0;
}

size_t cold_tier_doc_count(const cold_tier_t* tier) {
    return tier ? tier->doc_count : 0;
}

sync_policy_t cold_tier_sync_policy(const cold_tier_t* tier) {
    return tier ? tier->sync_policy : SYNC_EVERYSEC;
}

uint64_t cold_tier_unsynced_bytes(const cold_tier_t* tier) {
    return tier ? atomic_load_explicit(&tier->bytes_since_sync, memory_order_relaxed) : 0;
}

uint64_t cold_tier_last_sync_time(const cold_tier_t* tier) {
    return tier ? atomic_load_explicit(&tier->last_sync_time, memory_order_relaxed) : 0;
}

bool cold_tier_recover(cold_tier_t* tier) {
    if (!tier) return false;
    
    pthread_mutex_lock(&tier->write_lock);
    
    uint64_t offset = 0;
    if (fseeko(tier->data_fp, 0, SEEK_END) != 0) goto failed;
    off_t end = ftello(tier->data_fp);
    if (end < 0) goto failed;
    uint64_t file_size = end;
    if (file_size == 0) {
        pthread_mutex_unlock(&tier->write_lock);
        return true;
    }
    
    if (fseeko(tier->data_fp, 0, SEEK_SET) != 0) goto failed;
    uint64_t valid_offset = 0;
    bool truncate_needed = false;
    
    while (offset < file_size) {
        uint32_t id_len;
        if (fread(&id_len, sizeof(uint32_t), 1, tier->data_fp) != 1) {
            truncate_needed = true;
            break;
        }
        
        // Sanity check on id_len
        if (id_len == 0 || id_len > 65536) goto failed;
        if (offset + sizeof(uint32_t) + id_len > file_size) {
            truncate_needed = true;
            break;
        }
        
        char* id_data = malloc(id_len + 1);
        if (!id_data) goto failed;
        if (fread(id_data, id_len, 1, tier->data_fp) != 1) {
            free(id_data);
            truncate_needed = true;
            break;
        }
        id_data[id_len] = '\0';
        doc_id_t key = {.data = id_data, .len = id_len};
        
        uint32_t payload_len;
        if (fread(&payload_len, sizeof(uint32_t), 1, tier->data_fp) != 1) {
            free(id_data);
            truncate_needed = true;
            break;
        }
        
        if (payload_len == EXPIRATION_RECORD) {
            uint64_t deadline, checksum;
            if (fread(&deadline, 1, 8, tier->data_fp) != 8 ||
                fread(&checksum, 1, 8, tier->data_fp) != 8) {
                free(id_data);
                truncate_needed = true;
                break;
            }
            index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, &key);
            free(id_data);
            if (!entry || !deadline || checksum != xxhash64((const uint8_t*)&deadline, 8))
                goto failed;
            entry->expires_at = deadline;
            offset += 24 + id_len;
            valid_offset = offset;
            tier->current_offset = offset;
            continue;
        }

        if (payload_len == 0xFFFFFFFF) {
            // Tombstone record: remove from index on recovery
            uint64_t checksum;
            if (fread(&checksum, sizeof(uint64_t), 1, tier->data_fp) != 1) {
                free(id_data);
                truncate_needed = true;
                break;
            }
            if (checksum != 0) {
                free(id_data);
                goto failed;
            }
            index_entry_t* existing = (index_entry_t*)hashtable_lookup(tier->index, &key);
            if (existing) {
                if (tier->doc_count > 0) tier->doc_count--;
                if (tier->total_bytes >= existing->payload_len) tier->total_bytes -= existing->payload_len;
                free(existing);
                hashtable_remove(tier->index, &key);
            }
            free(id_data);
            offset += 4 + id_len + 4 + 8;
            valid_offset = offset;
            tier->current_offset = offset;
            continue;
        }
        
        if (offset + 4 + id_len + 4 + (uint64_t)payload_len + 8 > file_size) {
            free(id_data);
            truncate_needed = true;
            break;
        }
        
        uint8_t* payload = malloc(payload_len ? payload_len : 1);
        if (!payload) {
            free(id_data);
            goto failed;
        }
        
        if (fread(payload, 1, payload_len, tier->data_fp) != payload_len) {
            free(id_data);
            free(payload);
            truncate_needed = true;
            break;
        }
        
        uint64_t checksum;
        if (fread(&checksum, sizeof(uint64_t), 1, tier->data_fp) != 1) {
            free(id_data);
            free(payload);
            truncate_needed = true;
            break;
        }
        
        uint64_t computed_checksum = xxhash64(payload, payload_len);
        free(payload);
        
        if (checksum != computed_checksum) {
            free(id_data);
            goto failed;
        }
        
        index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, &key);
        if (entry) {
            tier->total_bytes -= entry->payload_len;
        } else {
            entry = malloc(sizeof(*entry));
            if (!entry || !hashtable_insert(tier->index, &key, (document_t*)entry)) {
                free(entry);
                free(id_data);
                goto failed;
            }
            tier->doc_count++;
        }
        *entry = (index_entry_t){.offset = offset, .payload_len = payload_len, .version = 1};
        free(id_data);
        
        offset += 16 + id_len + (uint64_t)payload_len;
        valid_offset = offset;
        tier->total_bytes += payload_len;
        tier->current_offset = offset;
    }
    
    if (truncate_needed && valid_offset < file_size) {
        if (ferror(tier->data_fp) || ftruncate(tier->fd, valid_offset) != 0 ||
            fdatasync(tier->fd) != 0 ||
            fseeko(tier->data_fp, valid_offset, SEEK_SET) != 0) goto failed;
        tier->current_offset = valid_offset;
    }
    
    pthread_mutex_unlock(&tier->write_lock);
    return true;

failed:
    fprintf(stderr, "CalderaDB recovery failed at offset %llu\n", (unsigned long long)offset);
    tier->healthy = false;
    pthread_mutex_unlock(&tier->write_lock);
    return false;
}

static bool write_marker(const char* path, const char* directory) {
    int fd = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = fdatasync(fd) == 0;
    close(fd);
    return ok && sync_directory(directory);
}

static bool rewrite_log(cold_tier_t* tier, const char* backup_dir, bool replace_backup) {
    if (!tier) return false;
    pthread_mutex_lock(&tier->write_lock);
    bool ok = false;
    int replica_lock = -1;
    char target[sizeof(tier->data_path)];
    if (backup_dir) {
        int n = snprintf(target, sizeof(target), "%s/data.flux", backup_dir);
        if (!*backup_dir || n < 0 || (size_t)n >= sizeof(target)) goto done;
        if (replace_backup) {
            char lock_path[sizeof(target)];
            n = snprintf(lock_path, sizeof(lock_path), "%s/index.flux", backup_dir);
            if (n < 0 || (size_t)n >= sizeof(lock_path)) goto done;
            replica_lock = open(lock_path, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
            if (replica_lock < 0 || flock(replica_lock, LOCK_EX | LOCK_NB) != 0) goto done;
            n = snprintf(lock_path, sizeof(lock_path), "%s/promoted", backup_dir);
            struct stat marker;
            if (n < 0 || (size_t)n >= sizeof(lock_path) ||
                lstat(lock_path, &marker) == 0 || errno != ENOENT) goto done;
            n = snprintf(lock_path, sizeof(lock_path), "%s/standby", backup_dir);
            if (n < 0 || (size_t)n >= sizeof(lock_path)) goto done;
            if (lstat(lock_path, &marker) != 0) {
                if (errno != ENOENT || lstat(target, &marker) == 0 || errno != ENOENT ||
                    !write_marker(lock_path, backup_dir)) goto done;
            }

        }
    } else {
        strcpy(target, tier->data_path);
    }
    char tmp_path[sizeof(target) + 8];
    snprintf(tmp_path, sizeof(tmp_path), "%s.XXXXXX", target);
    int fd = mkstemp(tmp_path);
    if (fd < 0) goto done;
    FILE* replacement = fdopen(fd, "ab+");
    if (!replacement) {
        close(fd);
        unlink(tmp_path);
        goto done;
    }

    if (setvbuf(replacement, NULL, _IONBF, 0) != 0) {
        fclose(replacement);
        unlink(tmp_path);
        goto done;
    }
    ht_iter_t* iter = hashtable_iter_create(tier->index);
    ht_iter_t* publish = hashtable_iter_create(tier->index);
    if (!iter || !publish) goto cleanup_iter;
    uint64_t offset = 0;
    uint64_t now = time(NULL);
    doc_id_t key;
    document_t* value;
    while (hashtable_iter_next(iter, &key, &value)) {
        index_entry_t* entry = (index_entry_t*)value;
        if (entry->expires_at && entry->expires_at <= now) {
            entry->compacted_offset = UINT64_MAX;
            continue;
        }
        size_t len = 16 + key.len + entry->payload_len;
        uint8_t* record = malloc(len);
        if (!record) goto cleanup_iter;
        uint32_t key_len, payload_len;
        uint64_t checksum;
        bool copied = fseeko(tier->data_fp, entry->offset, SEEK_SET) == 0 &&
                      fread(record, 1, len, tier->data_fp) == len;
        if (copied) {
            memcpy(&key_len, record, 4);
            memcpy(&payload_len, record + 4 + key.len, 4);
            memcpy(&checksum, record + len - 8, 8);
            copied = key_len == key.len && payload_len == entry->payload_len &&
                     memcmp(record + 4, key.data, key.len) == 0 &&
                     checksum == xxhash64(record + 8 + key.len, payload_len) &&
                     fwrite(record, 1, len, replacement) == len;
        }
        free(record);
        if (!copied) goto cleanup_iter;
        entry->compacted_offset = offset;
        offset += len;
        if (entry->expires_at) {
            if (!write_record(replacement, &key, (const uint8_t*)&entry->expires_at,
                              EXPIRATION_RECORD, 8)) goto cleanup_iter;
            offset += 24 + key.len;
        }
    }
    if (fflush(replacement) != 0 || fdatasync(fd) != 0) goto cleanup_iter;
    char directory[sizeof(tier->data_path)];
    strcpy(directory, target);
    *strrchr(directory, '/') = '\0';
    int dir_fd = open(*directory ? directory : "/", O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) goto cleanup_iter;
    if (backup_dir) {
        int published = replace_backup ? rename(tmp_path, target) : link(tmp_path, target);
        ok = published == 0 && fsync(dir_fd) == 0;
    } else if (rename(tmp_path, target) == 0) {
        fclose(tier->data_fp);
        tier->data_fp = replacement;
        tier->fd = fd;
        replacement = NULL;
        tier->current_offset = offset;
        while (hashtable_iter_next(publish, &key, &value)) {
            index_entry_t* entry = (index_entry_t*)value;
            if (entry->compacted_offset == UINT64_MAX) {
                tier->total_bytes -= entry->payload_len;
                tier->doc_count--;
                hashtable_remove(tier->index, &key);
                free(entry);
            } else {
                entry->offset = entry->compacted_offset;
            }
        }
        ok = fsync(dir_fd) == 0;
        if (!ok) tier->healthy = false;
        tier->bytes_since_sync = 0;
        tier->last_sync_time = time(NULL);
    }
    close(dir_fd);

cleanup_iter:
    hashtable_iter_destroy(iter);
    hashtable_iter_destroy(publish);
    if (replacement) {
        fclose(replacement);
        unlink(tmp_path);
    }
done:
    if (replica_lock >= 0) close(replica_lock);
    pthread_mutex_unlock(&tier->write_lock);
    return ok;
}

bool cold_tier_compact(cold_tier_t* tier) {
    return rewrite_log(tier, NULL, false);
}

bool cold_tier_backup(cold_tier_t* tier, const char* directory) {
    return directory && rewrite_log(tier, directory, false);
}

static bool mark_promoted(cold_tier_t* tier, const char* directory) {
    if (!tier || !directory) return false;
    char path[sizeof(tier->data_path)];
    int n = snprintf(path, sizeof(path), "%s/promoted", directory);
    if (n < 0 || (size_t)n >= sizeof(path)) return false;
    return write_marker(path, directory);
}

bool cold_tier_replicate(cold_tier_t* tier, const char* directory) {
    return directory && rewrite_log(tier, directory, true);
}

bool cold_tier_healthy(const cold_tier_t* tier) {
    return tier && tier->healthy;
}

uint64_t cold_tier_log_bytes(const cold_tier_t* tier) {
    return tier ? tier->current_offset : 0;
}
