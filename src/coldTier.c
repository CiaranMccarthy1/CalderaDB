#include "calderadb/cold/coldTier.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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
    int index_fd;
    hashtable_t* index;
    _Atomic size_t total_bytes;
    _Atomic size_t doc_count;
    _Atomic uint64_t current_offset;
    cold_tier_limits_t limits;
    size_t index_entry_bytes;
    uint64_t live_log_bytes;
    uint64_t earliest_expiration;
    sync_policy_t sync_policy;
    _Atomic uint64_t bytes_since_sync;
    _Atomic uint64_t last_sync_time;
    pthread_t sync_thread;
    _Atomic bool sync_thread_running;
    _Atomic bool healthy;
    bool legacy;
    pthread_mutex_t write_lock;
};

static const uint8_t log_magic[] = "CALDERA2";
#define LOG_HEADER_SIZE (sizeof(log_magic) - 1)
#define EXPIRATION_RECORD (UINT32_MAX - 1)
enum { RECORD_HEADER_SIZE = 16, RECORD_OVERHEAD = 24 };
enum { INITIAL_BUCKETS = 1024, DISK_HEADROOM = 4 * 1024 * 1024 };

static bool rewrite_log_locked(cold_tier_t* tier, const char* backup_dir, bool replace_backup,
                               const char* filename);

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

static bool check_directory(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0022)) return true;
    fprintf(stderr, "CalderaDB directory must be owned by the service user and privately writable: %s\n", path);
    errno = EACCES;
    return false;
}

static bool private_file(const char* path, const struct stat* st) {
    if (S_ISREG(st->st_mode) && st->st_uid == geteuid() && !(st->st_mode & 0077)) return true;
    fprintf(stderr, "CalderaDB file must be regular and accessible only to its service owner: %s\n", path);
    errno = EACCES;
    return false;
}

static int open_private(const char* path, int flags) {
    int fd = open(path, flags | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0 && private_file(path, &st)) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

static bool check_optional_file(const char* path, bool* exists) {
    struct stat st;
    *exists = lstat(path, &st) == 0;
    return *exists ? private_file(path, &st) : errno == ENOENT;
}

static bool publish_new_file(const char* path, const char* directory, const void* data, size_t size) {
    char tmp_path[264];
    snprintf(tmp_path, sizeof(tmp_path), "%s.XXXXXX", path);
    int fd = mkstemp(tmp_path);
    if (fd < 0) return false;
    ssize_t written = size ? write(fd, data, size) : 0;
    if (written >= 0 && (size_t)written != size) errno = EIO;
    bool ok = written >= 0 && (size_t)written == size && fdatasync(fd) == 0;
    int error = errno;
    if (close(fd) != 0 && ok) {
        ok = false;
        error = errno;
    }
    if (ok && link(tmp_path, path) != 0) {
        ok = false;
        error = errno;
    }
    unlink(tmp_path);
    errno = error;
    return ok && sync_directory(directory);
}

static bool initialize_log(cold_tier_t* tier, const char* directory) {
    char path[sizeof(tier->data_path)];
    snprintf(path, sizeof(path), "%s/source.id", directory);
    bool has_identity;
    if (!check_optional_file(path, &has_identity)) return false;
    if (has_identity) {
        fprintf(stderr, "CalderaDB cannot initialize a new store with an existing primary identity: %s\n",
                directory);
        errno = EEXIST;
        return false;
    }
    return publish_new_file(tier->data_path, directory, log_magic, LOG_HEADER_SIZE);
}

static bool valid_limits(const cold_tier_limits_t* limits) {
    if (limits->disk_bytes >= LOG_HEADER_SIZE * 2 &&
        limits->index_bytes >= INITIAL_BUCKETS * sizeof(ht_entry_t*)) return true;
    errno = EINVAL;
    return false;
}

static const cold_tier_limits_t default_limits = {
    CALDERADB_DEFAULT_DISK_BUDGET, CALDERADB_DEFAULT_INDEX_BUDGET, 0,
};

typedef enum { OPEN_EXISTING, CREATE_IF_MISSING, INITIALIZE, PROMOTE, MIGRATE } open_mode_t;

static cold_tier_t* open_store(const char* data_dir, sync_policy_t sync_policy, open_mode_t mode,
                               const cold_tier_limits_t* limits) {
    if (!data_dir || !*data_dir || strlen(data_dir) > CALDERADB_DATA_DIR_MAX) {
        errno = EINVAL;
        return NULL;
    }
    
    cold_tier_t* tier = calloc(1, sizeof(cold_tier_t));
    if (!tier) return NULL;
    tier->index_fd = -1;
    tier->live_log_bytes = LOG_HEADER_SIZE;
    tier->limits = limits ? *limits : default_limits;
    if (!valid_limits(&tier->limits)) {
        free(tier);
        return NULL;
    }
    
    tier->sync_policy = sync_policy;
    atomic_init(&tier->bytes_since_sync, 0);
    atomic_init(&tier->last_sync_time, (uint64_t)time(NULL));
    atomic_init(&tier->healthy, true);
    pthread_mutex_init(&tier->write_lock, NULL);
    
    snprintf(tier->data_path, sizeof(tier->data_path), "%s/data.flux", data_dir);
    snprintf(tier->index_path, sizeof(tier->index_path), "%s/index.flux", data_dir);
    
    bool create = mode == INITIALIZE || mode == CREATE_IF_MISSING;
    struct stat st;
    if (create && stat(data_dir, &st) != 0 && errno == ENOENT) {
        char parent[sizeof(tier->data_path)];
        strcpy(parent, data_dir);
        size_t len = strlen(parent);
        while (len > 1 && parent[len - 1] == '/') parent[--len] = '\0';
        char* slash = strrchr(parent, '/');
        if (slash) *slash = '\0';
        if ((mkdir(data_dir, 0750) != 0 && errno != EEXIST) ||
            !sync_directory(slash ? (*parent ? parent : "/") : ".")) goto failed;
    }
    if (!check_directory(data_dir) || (!create && stat(tier->data_path, &st) != 0)) goto failed;
    
    /* Lock before opening the log because snapshot publication can replace it. */
    tier->index_fd = open_private(tier->index_path, O_RDWR | O_CREAT);
    if (tier->index_fd < 0 || flock(tier->index_fd, LOCK_EX | LOCK_NB) != 0) goto failed;

    char marker_path[sizeof(tier->data_path)];
    bool promoted, standby;
    snprintf(marker_path, sizeof(marker_path), "%s/promoted", data_dir);
    if (!check_optional_file(marker_path, &promoted)) goto failed;
    snprintf(marker_path, sizeof(marker_path), "%s/standby", data_dir);
    if (!check_optional_file(marker_path, &standby)) goto failed;
    if ((standby && !promoted && mode != PROMOTE) || (mode == PROMOTE && !standby) ||
        (mode == INITIALIZE && promoted)) {
        errno = EINVAL;
        goto failed;
    }

    if (mode == INITIALIZE && !initialize_log(tier, data_dir)) goto failed;
    int fd = open_private(tier->data_path, O_RDWR | O_APPEND);
    if (fd < 0 && errno == ENOENT && mode == CREATE_IF_MISSING && !promoted &&
        initialize_log(tier, data_dir))
        fd = open_private(tier->data_path, O_RDWR | O_APPEND);
    if (fd < 0) goto failed;
    tier->data_fp = fdopen(fd, "ab+");
    if (!tier->data_fp) {
        int error = errno;
        close(fd);
        errno = error;
        goto failed;
    }
    tier->fd = fd;
    if (setvbuf(tier->data_fp, NULL, _IONBF, 0) != 0) goto failed;

    tier->index = hashtable_create(INITIAL_BUCKETS);
    if (!tier->index) goto failed;

    uint8_t magic[LOG_HEADER_SIZE];
    if (!sync_directory(data_dir)) goto failed;
    size_t magic_len = fread(magic, 1, sizeof(magic), tier->data_fp);
    if (ferror(tier->data_fp)) goto failed;
    if (magic_len != sizeof(magic) || memcmp(magic, log_magic, sizeof(magic)) != 0) {
        if (mode != MIGRATE || magic_len != sizeof(magic)) {
            fprintf(stderr, "CalderaDB missing v2 log header. Use --migrate for a legacy store.\n");
            errno = EINVAL;
            goto failed;
        }
        tier->legacy = true;
    }
    if (!cold_tier_recover(tier)) goto failed;
    if (mode == PROMOTE && !promoted) {
        snprintf(marker_path, sizeof(marker_path), "%s/promoted", data_dir);
        if (!publish_new_file(marker_path, data_dir, NULL, 0)) goto failed;
    }
    
    /* Spawn background sync thread for SYNC_EVERYSEC */
    if (tier->sync_policy == SYNC_EVERYSEC) {
        tier->sync_thread_running = 1;
        int error = pthread_create(&tier->sync_thread, NULL, sync_thread_func, tier);
        if (error != 0) {
            tier->sync_thread_running = false;
            errno = error;
            goto failed;
        }
    }
    
    return tier;

failed: {
    int error = errno;
    cold_tier_destroy(tier);
    errno = error;
    return NULL;
}
}

cold_tier_t* cold_tier_open(const char* directory, sync_policy_t policy, bool promote) {
    return cold_tier_open_with_limits(directory, policy, promote, NULL);
}

cold_tier_t* cold_tier_open_with_limits(const char* directory, sync_policy_t policy, bool promote,
                                       const cold_tier_limits_t* limits) {
    return open_store(directory, policy, promote ? PROMOTE : OPEN_EXISTING, limits);
}

cold_tier_t* cold_tier_create(const char* directory, sync_policy_t policy) {
    return open_store(directory, policy, CREATE_IF_MISSING, NULL);
}

bool cold_tier_initialize(const char* directory) {
    cold_tier_t* tier = open_store(directory, SYNC_ALWAYS, INITIALIZE, NULL);
    if (!tier) return false;
    return cold_tier_close(tier);
}

bool cold_tier_migrate(const char* directory) {
    return cold_tier_migrate_with_limits(directory, NULL);
}

bool cold_tier_migrate_with_limits(const char* directory, const cold_tier_limits_t* limits) {
    cold_tier_t* tier = open_store(directory, SYNC_ALWAYS, MIGRATE, limits);
    if (!tier) return false;
    bool ok = !tier->legacy || cold_tier_compact(tier);
    int error = errno;
    bool closed = cold_tier_close(tier);
    if (!ok) errno = error;
    return ok && closed;
}

static void destroy_index(hashtable_t* index) {
    if (!index) return;
    ht_iter_t* iter = hashtable_iter_create(index);
    if (iter) {
        document_t* value;
        while (hashtable_iter_next(iter, NULL, &value)) free(value);
        hashtable_iter_destroy(iter);
    }
    hashtable_destroy(index);
}

bool cold_tier_close(cold_tier_t* tier) {
    if (!tier) return true;
    
    if (tier->sync_policy == SYNC_EVERYSEC && tier->sync_thread_running) {
        tier->sync_thread_running = 0;
        pthread_join(tier->sync_thread, NULL);
    }
    
    int error = 0;
    if (tier->data_fp) {
        if (fflush(tier->data_fp) != 0) error = errno;
        int rc;
        do {
            rc = fdatasync(tier->fd);
        } while (rc != 0 && errno == EINTR);
        if (rc != 0 && !error) error = errno;
        if (error) {
            errno = error;
            perror("CalderaDB shutdown sync");
        }
        if (fclose(tier->data_fp) != 0 && !error) {
            error = errno;
            perror("CalderaDB shutdown close");
        }
    }
    
    destroy_index(tier->index);
    if (tier->index_fd >= 0) close(tier->index_fd);
    pthread_mutex_destroy(&tier->write_lock);
    free(tier);
    if (error) errno = error;
    return error == 0;
}

void cold_tier_destroy(cold_tier_t* tier) {
    cold_tier_close(tier);
}

static size_t payload_size(uint32_t length) {
    return length == UINT32_MAX ? 0 : length == EXPIRATION_RECORD ? 8 : length;
}

static bool write_record(FILE* fp, const doc_id_t* id, const uint8_t* payload, uint32_t length) {
    size_t bytes = payload_size(length);
    if (bytes > SIZE_MAX - RECORD_OVERHEAD - id->len) {
        errno = EOVERFLOW;
        return false;
    }
    size_t size = RECORD_OVERHEAD + id->len + bytes;
    uint8_t* record = malloc(size);
    if (!record) return false;

    uint32_t key_length = id->len;
    memcpy(record, &key_length, 4);
    memcpy(record + 4, &length, 4);
    uint64_t header_checksum = xxhash64(record, 8);
    memcpy(record + 8, &header_checksum, 8);
    memcpy(record + RECORD_HEADER_SIZE, id->data, id->len);
    if (bytes) memcpy(record + RECORD_HEADER_SIZE + id->len, payload, bytes);
    uint64_t checksum = xxhash64(record, size - 8);
    memcpy(record + size - 8, &checksum, 8);

    bool ok = fwrite(record, 1, size, fp) == size;
    free(record);
    return ok;
}

typedef struct {
    uint8_t* data;
    doc_id_t key;
    uint8_t* payload;
    uint32_t length;
    size_t disk_size;
} log_record_t;

/* A short v2 record is repairable only if its complete header, when present, validates. */
static bool read_record(cold_tier_t* tier, uint64_t remaining, log_record_t* record) {
    FILE* fp = tier->data_fp;
    uint8_t header[RECORD_HEADER_SIZE];
    uint32_t key_length, length;
    size_t overhead = tier->legacy ? 16 : RECORD_OVERHEAD;
    if (remaining < overhead - 8) goto short_record;
    if (tier->legacy) {
        if (fread(&key_length, 1, 4, fp) != 4) goto corrupt;
        if (!key_length || key_length > 65536 || remaining < overhead + key_length) goto corrupt;
        if (fseeko(fp, key_length, SEEK_CUR) != 0 || fread(&length, 1, 4, fp) != 4 ||
            fseeko(fp, -(off_t)(key_length + 4), SEEK_CUR) != 0) goto corrupt;
    } else {
        uint64_t header_checksum;
        if (fread(header, 1, sizeof(header), fp) != sizeof(header)) goto corrupt;
        memcpy(&header_checksum, header + 8, 8);
        if (header_checksum != xxhash64(header, 8)) goto corrupt;
        memcpy(&key_length, header, 4);
        memcpy(&length, header + 4, 4);
        if (!key_length || key_length > 65536) goto corrupt;
    }

    size_t bytes = payload_size(length);
    uint64_t size = (uint64_t)RECORD_OVERHEAD + key_length + bytes;
    if (remaining < overhead + (uint64_t)key_length + bytes) goto short_record;
    if (tier->limits.max_value_bytes && length < EXPIRATION_RECORD &&
        bytes > tier->limits.max_value_bytes) {
        errno = EFBIG;
        return false;
    }
    if (size > SIZE_MAX) goto corrupt;
    uint8_t* data = malloc(size);
    if (!data) return false;
    uint8_t* key = data + RECORD_HEADER_SIZE;
    uint8_t* payload = key + key_length;
    bool ok;
    if (tier->legacy) {
        ok = fread(key, 1, key_length, fp) == key_length && fseeko(fp, 4, SEEK_CUR) == 0 &&
             fread(payload, 1, bytes + 8, fp) == bytes + 8;
    } else {
        memcpy(data, header, sizeof(header));
        ok = fread(key, 1, key_length + bytes + 8, fp) == key_length + bytes + 8;
    }

    if (ok) {
        uint64_t checksum;
        memcpy(&checksum, payload + bytes, 8);
        uint64_t expected = tier->legacy ?
            (length == UINT32_MAX ? 0 : xxhash64(payload, bytes)) : xxhash64(data, size - 8);
        ok = checksum == expected;
    }
    if (!ok) {
        free(data);
        goto corrupt;
    }
    *record = (log_record_t){
        .data = data, .key = {(char*)key, key_length}, .payload = payload,
        .length = length, .disk_size = overhead + key_length + bytes,
    };
    return true;

short_record:
    if (!tier->legacy) {
        errno = ENODATA;
        return false;
    }
corrupt:
    errno = EIO;
    return false;
}

static bool read_value(cold_tier_t* tier, const doc_id_t* key, const index_entry_t* entry,
                       log_record_t* record) {
    uint64_t size = (tier->legacy ? 16 : RECORD_OVERHEAD) + (uint64_t)key->len + entry->payload_len;
    if (fseeko(tier->data_fp, entry->offset, SEEK_SET) != 0 ||
        !read_record(tier, size, record)) {
        if (errno != ENOMEM) errno = EIO;
        return false;
    }
    if (record->length == entry->payload_len && record->key.len == key->len &&
        memcmp(record->key.data, key->data, key->len) == 0) return true;
    free(record->data);
    errno = EIO;
    return false;
}

static size_t index_entry_cost(const doc_id_t* key) {
    /* Include storage for the copied key and an allowance for three heap allocations. */
    return sizeof(index_entry_t) + sizeof(ht_entry_t) + key->len + 48;
}

static bool index_has_space(const cold_tier_t* tier, const doc_id_t* key) {
    size_t buckets = hashtable_capacity(tier->index);
    size_t pointer_cost = sizeof(ht_entry_t*);
    if (tier->doc_count >= buckets / 4 * 3) pointer_cost *= 3; /* Old and new arrays coexist. */
    size_t remaining = tier->limits.index_bytes - tier->index_entry_bytes;
    return buckets <= remaining / pointer_cost &&
           index_entry_cost(key) <= remaining - buckets * pointer_cost;
}

static index_entry_t* index_add(cold_tier_t* tier, const doc_id_t* key) {
    if (!index_has_space(tier, key)) {
        errno = ENOBUFS;
        return NULL;
    }
    index_entry_t* entry = calloc(1, sizeof(*entry));
    if (!entry || !hashtable_insert(tier->index, key, (document_t*)entry)) {
        free(entry);
        errno = ENOMEM;
        return NULL;
    }
    tier->index_entry_bytes += index_entry_cost(key);
    tier->doc_count++;
    entry->offset = UINT64_MAX;
    return entry;
}

static uint64_t indexed_record_bytes(const doc_id_t* key, const index_entry_t* entry) {
    if (!entry || entry->offset == UINT64_MAX) return 0;
    uint64_t key_overhead = RECORD_OVERHEAD + key->len;
    return key_overhead + entry->payload_len + (entry->expires_at ? key_overhead + 8 : 0);
}

static void index_remove(cold_tier_t* tier, const doc_id_t* key, index_entry_t* entry) {
    tier->doc_count--;
    tier->index_entry_bytes -= index_entry_cost(key);
    tier->total_bytes -= entry->payload_len;
    tier->live_log_bytes -= indexed_record_bytes(key, entry);
    hashtable_remove(tier->index, key);
    free(entry);
}

static void index_set_value(cold_tier_t* tier, const doc_id_t* key, index_entry_t* entry,
                            index_entry_t replacement) {
    tier->live_log_bytes -= indexed_record_bytes(key, entry);
    tier->total_bytes -= entry->payload_len;
    *entry = replacement;
    tier->live_log_bytes += indexed_record_bytes(key, entry);
    tier->total_bytes += entry->payload_len;
}

static void index_set_expiration(cold_tier_t* tier, const doc_id_t* key,
                                 index_entry_t* entry, uint64_t deadline) {
    if (!entry->expires_at) tier->live_log_bytes += RECORD_OVERHEAD + key->len + 8;
    entry->expires_at = deadline;
    if (!tier->earliest_expiration || deadline < tier->earliest_expiration)
        tier->earliest_expiration = deadline;
}

static bool filesystem_has_space(int fd, uint64_t needed) {
    struct statvfs space;
    if (fstatvfs(fd, &space) != 0) return false;
    uint64_t block = space.f_frsize ? space.f_frsize : space.f_bsize;
    if (block && space.f_bavail >= needed / block + (needed % block != 0)) return true;
    errno = ENOSPC;
    return false;
}

static bool disk_has_space(cold_tier_t* tier, uint64_t append, uint64_t compacted) {
    uint64_t budget = tier->limits.disk_bytes;
    uint64_t current = tier->current_offset;
    if (current <= budget && append <= budget - current && compacted <= budget - current - append &&
        compacted <= UINT64_MAX - append - DISK_HEADROOM)
        return filesystem_has_space(tier->fd, append + compacted + DISK_HEADROOM);
    errno = ENOSPC;
    return false;
}

/* The caller holds write_lock. Compaction may remove the current index entry. */
static bool prepare_append(cold_tier_t* tier, const doc_id_t* id, uint32_t length,
                            index_entry_t** entry) {
    uint64_t append = RECORD_OVERHEAD + id->len + (uint64_t)payload_size(length);
    for (int attempt = 0; ; attempt++) {
        uint64_t now = time(NULL);
        *entry = (index_entry_t*)hashtable_lookup(tier->index, id);
        uint64_t compacted = tier->live_log_bytes;
        if (length >= EXPIRATION_RECORD) {
            if (!*entry || ((*entry)->expires_at && (*entry)->expires_at <= now)) {
                errno = ENOENT;
                return false;
            }
            if (length == UINT32_MAX) compacted -= indexed_record_bytes(id, *entry);
            else if (!(*entry)->expires_at) compacted += append;
        } else {
            compacted = compacted - indexed_record_bytes(id, *entry) + append;
        }
        if (!tier->healthy) {
            errno = EIO;
            return false;
        }
        bool index_full = !*entry && !index_has_space(tier, id);
        if (index_full) errno = ENOBUFS;
        else if (disk_has_space(tier, append, compacted)) return true;
        else if (errno != ENOSPC) return false;

        bool expired = tier->earliest_expiration && tier->earliest_expiration <= now;
        bool reclaimable = !index_full && tier->current_offset > tier->live_log_bytes;
        if (attempt || (!expired && !reclaimable) || !rewrite_log_locked(tier, NULL, false, NULL))
            return false;
    }
}

/* The caller holds write_lock. */
static bool append_record(cold_tier_t* tier, const doc_id_t* id,
                          const uint8_t* payload, uint32_t len) {
    if (!tier->healthy) return false;

    FILE* fp = tier->data_fp;
    if (!write_record(fp, id, payload, len) || fflush(fp) != 0 ||
        (tier->sync_policy == SYNC_ALWAYS && fdatasync(tier->fd) != 0)) {
        perror("CalderaDB append");
        tier->healthy = false;
        clearerr(fp);
        if (ftruncate(tier->fd, tier->current_offset) != 0 || fdatasync(tier->fd) != 0)
            perror("CalderaDB append rollback");
        errno = EIO;
        return false;
    }

    size_t record_len = RECORD_OVERHEAD + id->len + payload_size(len);
    tier->current_offset += record_len;
    if (tier->sync_policy == SYNC_ALWAYS)
        tier->last_sync_time = time(NULL);
    else
        tier->bytes_since_sync += record_len;
    return true;
}

bool cold_tier_append(cold_tier_t* tier, document_t* doc) {
    if (!tier || !doc || !doc->id.len || doc->id.len > 65536 ||
        doc->payload.len >= EXPIRATION_RECORD) {
        errno = EINVAL;
        return false;
    }
    if (tier->limits.max_value_bytes && doc->payload.len > tier->limits.max_value_bytes) {
        errno = EFBIG;
        return false;
    }

    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry;
    if (!prepare_append(tier, &doc->id, doc->payload.len, &entry)) {
        pthread_mutex_unlock(&tier->write_lock);
        return false;
    }
    bool added = entry == NULL;
    if (added) {
        entry = index_add(tier, &doc->id);
        if (!entry) {
            pthread_mutex_unlock(&tier->write_lock);
            return false;
        }
    }

    uint64_t offset = tier->current_offset;
    bool ok = append_record(tier, &doc->id, doc->payload.data, doc->payload.len);
    if (ok) {
        index_set_value(tier, &doc->id, entry, (index_entry_t){
            .offset = offset, .payload_len = doc->payload.len,
            .version = doc->version, .modified_at = doc->modified_at,
        });
    } else if (added) {
        index_remove(tier, &doc->id, entry);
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
        log_record_t record;
        if (read_value(tier, id, entry, &record)) {
            doc = document_create(id->data, record.payload, record.length);
            free(record.data);
            error = doc ? 0 : ENOMEM;
            if (doc) {
                doc->version = entry->version;
                doc->modified_at = entry->modified_at;
                doc->location = TIER_COLD;
                doc->expires_at = entry->expires_at;
            }
        } else {
            error = errno;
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
    if (!tier || !id) {
        errno = EINVAL;
        return false;
    }

    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry;
    bool removed = prepare_append(tier, id, UINT32_MAX, &entry) &&
                   append_record(tier, id, NULL, UINT32_MAX);
    if (removed) index_remove(tier, id, entry);
    pthread_mutex_unlock(&tier->write_lock);
    if (removed) errno = 0;
    return removed;
}

bool cold_tier_expire(cold_tier_t* tier, const doc_id_t* id, uint64_t deadline) {
    if (!tier || !id || !deadline) {
        errno = EINVAL;
        return false;
    }
    pthread_mutex_lock(&tier->write_lock);
    index_entry_t* entry;
    bool ok = prepare_append(tier, id, EXPIRATION_RECORD, &entry) &&
              append_record(tier, id, (const uint8_t*)&deadline, EXPIRATION_RECORD);
    if (ok) index_set_expiration(tier, id, entry, deadline);
    pthread_mutex_unlock(&tier->write_lock);
    if (ok) errno = 0;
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

size_t cold_tier_index_bytes(cold_tier_t* tier) {
    if (!tier) return 0;
    pthread_mutex_lock(&tier->write_lock);
    size_t bytes = tier->index_entry_bytes + hashtable_capacity(tier->index) * sizeof(ht_entry_t*);
    pthread_mutex_unlock(&tier->write_lock);
    return bytes;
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

static bool replay_record(cold_tier_t* tier, const log_record_t* record, uint64_t offset) {
    index_entry_t* entry = (index_entry_t*)hashtable_lookup(tier->index, &record->key);
    if (record->length == EXPIRATION_RECORD) {
        uint64_t deadline;
        memcpy(&deadline, record->payload, sizeof(deadline));
        if (!entry || !deadline) {
            errno = EIO;
            return false;
        }
        index_set_expiration(tier, &record->key, entry, deadline);
    } else if (record->length == UINT32_MAX) {
        if (entry) index_remove(tier, &record->key, entry);
    } else {
        if (!entry) entry = index_add(tier, &record->key);
        if (!entry) return false;
        index_set_value(tier, &record->key, entry, (index_entry_t){
            .offset = offset, .payload_len = record->length, .version = 1,
        });
    }
    return true;
}

static bool recover_log(cold_tier_t* tier, bool repair_tail) {
    if (!tier) return false;
    pthread_mutex_lock(&tier->write_lock);

    uint64_t offset = tier->legacy ? 0 : LOG_HEADER_SIZE;
    if (fseeko(tier->data_fp, 0, SEEK_END) != 0) goto failed;
    off_t end = ftello(tier->data_fp);
    if (end < 0 || fseeko(tier->data_fp, offset, SEEK_SET) != 0) goto failed;
    if ((uint64_t)end < offset) {
        errno = EIO;
        goto failed;
    }

    while (offset < (uint64_t)end) {
        log_record_t record;
        if (!read_record(tier, (uint64_t)end - offset, &record)) {
            if (!repair_tail || errno != ENODATA || ftruncate(tier->fd, offset) != 0 ||
                fdatasync(tier->fd) != 0 || fseeko(tier->data_fp, offset, SEEK_SET) != 0)
                goto failed;
            break;
        }
        bool ok = replay_record(tier, &record, offset);
        free(record.data);
        if (!ok) goto failed;
        offset += record.disk_size;
    }
    tier->current_offset = offset;
    pthread_mutex_unlock(&tier->write_lock);
    return true;

failed: {
    int error = errno;
    if (error == ENOBUFS || error == EFBIG) {
        fprintf(stderr, "%s\n", error == ENOBUFS ?
                "CalderaDB recovery exceeded the cold-index budget. Increase --index-budget." :
                "CalderaDB recovery exceeded the stored value limit. Increase --max-record-size.");
    }
    fprintf(stderr, "CalderaDB recovery failed at offset %llu\n", (unsigned long long)offset);
    tier->healthy = false;
    pthread_mutex_unlock(&tier->write_lock);
    errno = error;
    return false;
}
}

bool cold_tier_recover(cold_tier_t* tier) {
    return recover_log(tier, true);
}

bool cold_tier_verify_backup(const char* path, const cold_tier_limits_t* limits) {
    const cold_tier_limits_t* settings = limits ? limits : &default_limits;
    if (!valid_limits(settings)) return false;
    int fd = open_private(path, O_RDONLY);
    if (fd < 0) return false;
    FILE* fp = fdopen(fd, "rb");
    if (!fp) {
        int error = errno;
        close(fd);
        errno = error;
        return false;
    }

    uint8_t magic[LOG_HEADER_SIZE];
    bool ok = fread(magic, 1, sizeof(magic), fp) == sizeof(magic) &&
              memcmp(magic, log_magic, sizeof(magic)) == 0;
    if (!ok && !ferror(fp)) errno = EINVAL;
    if (ok) {
        cold_tier_t verifier = {
            .fd = fd, .data_fp = fp, .limits = *settings, .live_log_bytes = LOG_HEADER_SIZE,
            .write_lock = PTHREAD_MUTEX_INITIALIZER,
        };
        verifier.index = hashtable_create(INITIAL_BUCKETS);
        ok = verifier.index && recover_log(&verifier, false);
        int error = errno;
        destroy_index(verifier.index);
        pthread_mutex_destroy(&verifier.write_lock);
        errno = error;
    }
    int error = errno;
    bool closed = fclose(fp) == 0;
    if (!ok) errno = error;
    return ok && closed;
}

enum { SOURCE_ID_SIZE = 16 };

static bool read_source_id(const char* path, uint8_t id[SOURCE_ID_SIZE]) {
    int fd = open_private(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t data[SOURCE_ID_SIZE + 1];
    ssize_t size = read(fd, data, sizeof(data));
    int error = errno;
    close(fd);
    if (size != SOURCE_ID_SIZE) {
        errno = size < 0 ? error : EINVAL;
        return false;
    }
    memcpy(id, data, SOURCE_ID_SIZE);
    return true;
}

static bool primary_id(cold_tier_t* tier, uint8_t id[SOURCE_ID_SIZE]) {
    char directory[sizeof(tier->data_path)];
    strcpy(directory, tier->data_path);
    *strrchr(directory, '/') = '\0';
    const char* dir = *directory ? directory : "/";
    char path[sizeof(tier->data_path)];
    strcpy(path, tier->data_path);
    strcpy(strrchr(path, '/'), "/source.id");
    if (read_source_id(path, id)) return sync_directory(dir);
    return errno == ENOENT && getentropy(id, SOURCE_ID_SIZE) == 0 &&
           publish_new_file(path, dir, id, SOURCE_ID_SIZE);
}

/* Destination and primary locks cover the binding and the snapshot publication. */
static bool bind_standby(cold_tier_t* tier, const char* directory, const char* snapshot) {
    char path[sizeof(tier->data_path)];
    bool exists;
    if (!check_optional_file(snapshot, &exists)) return false;

    snprintf(path, sizeof(path), "%s/standby", directory);
    uint8_t bound[SOURCE_ID_SIZE], source[SOURCE_ID_SIZE];
    bool has_binding = read_source_id(path, bound);
    if (!has_binding && errno != EINVAL && errno != ENOENT) return false;
    if (!has_binding && (errno == EINVAL || exists)) {
        fprintf(stderr, "CalderaDB cannot verify replica ownership. Use a fresh replica directory: %s\n",
                directory);
        errno = EINVAL;
        return false;
    }
    if (!primary_id(tier, source)) return false;
    if (!has_binding) return publish_new_file(path, directory, source, sizeof(source));
    if (memcmp(bound, source, sizeof(bound)) == 0) return sync_directory(directory);

    fprintf(stderr, "CalderaDB replica is bound to another primary: %s\n", directory);
    errno = EACCES;
    return false;
}

enum { BACKUP_NAME_MAX = 64 };

static bool rewrite_log_locked(cold_tier_t* tier, const char* backup_dir, bool replace_backup,
                               const char* filename) {
    bool ok = false;
    int destination_lock = -1;
    char target[sizeof(tier->data_path) + BACKUP_NAME_MAX];
    if (backup_dir) {
        if (!*backup_dir || strlen(backup_dir) > CALDERADB_DATA_DIR_MAX) {
            errno = EINVAL;
            goto done;
        }
        snprintf(target, sizeof(target), "%s/%s", backup_dir, filename ? filename : "data.flux");
        if (!check_directory(backup_dir)) goto done;
        char path[sizeof(tier->data_path)];
        snprintf(path, sizeof(path), "%s/index.flux", backup_dir);
        destination_lock = open_private(path, O_RDWR | O_CREAT);
        if (destination_lock < 0 || flock(destination_lock, LOCK_EX | LOCK_NB) != 0) goto done;

        bool promoted;
        snprintf(path, sizeof(path), "%s/promoted", backup_dir);
        if (!check_optional_file(path, &promoted)) goto done;
        if (promoted) goto done;
        if (replace_backup) {
            if (!bind_standby(tier, backup_dir, target)) goto done;
        } else {
            bool standby, exists;
            snprintf(path, sizeof(path), "%s/standby", backup_dir);
            if (!check_optional_file(path, &standby) || standby) goto done;
            if (!check_optional_file(target, &exists)) goto done;
            if (exists) {
                errno = EEXIST;
                goto done;
            }
        }
    } else {
        strcpy(target, tier->data_path);
    }
    char tmp_path[sizeof(target) + 8];
    snprintf(tmp_path, sizeof(tmp_path), "%s.XXXXXX", target);
    int fd = mkstemp(tmp_path);
    if (fd < 0) goto done;
    if (backup_dir) {
        struct stat source, destination;
        bool space_ok = fstat(tier->fd, &source) == 0 && fstat(fd, &destination) == 0;
        if (space_ok) {
            uint64_t copies = source.st_dev == destination.st_dev ? 2 : 1;
            space_ok = tier->live_log_bytes <= (UINT64_MAX - DISK_HEADROOM) / copies &&
                       filesystem_has_space(fd, tier->live_log_bytes * copies + DISK_HEADROOM);
        }
        if (!space_ok) {
            int error = errno;
            close(fd);
            unlink(tmp_path);
            errno = error;
            goto done;
        }
    }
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
    if (!iter || !publish ||
        fwrite(log_magic, 1, LOG_HEADER_SIZE, replacement) != LOG_HEADER_SIZE) goto cleanup_iter;
    uint64_t offset = LOG_HEADER_SIZE;
    uint64_t now = time(NULL);
    uint64_t earliest_expiration = 0;
    doc_id_t key;
    document_t* value;
    while (hashtable_iter_next(iter, &key, &value)) {
        index_entry_t* entry = (index_entry_t*)value;
        if (entry->expires_at && entry->expires_at <= now) {
            entry->compacted_offset = UINT64_MAX;
            continue;
        }
        log_record_t record;
        if (!read_value(tier, &key, entry, &record)) goto cleanup_iter;
        bool copied;
        if (tier->legacy)
            copied = write_record(replacement, &key, record.payload, record.length);
        else
            copied = fwrite(record.data, 1, record.disk_size, replacement) == record.disk_size;
        free(record.data);
        if (!copied) goto cleanup_iter;
        entry->compacted_offset = offset;
        offset += RECORD_OVERHEAD + key.len + entry->payload_len;
        if (entry->expires_at) {
            if (!write_record(replacement, &key, (const uint8_t*)&entry->expires_at,
                              EXPIRATION_RECORD)) goto cleanup_iter;
            offset += RECORD_OVERHEAD + key.len + 8;
            if (!earliest_expiration || entry->expires_at < earliest_expiration)
                earliest_expiration = entry->expires_at;
        }
    }
    if (fflush(replacement) != 0 || fdatasync(fd) != 0) goto cleanup_iter;
    char directory[sizeof(target)];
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
        tier->legacy = false;
        replacement = NULL;
        tier->current_offset = offset;
        while (hashtable_iter_next(publish, &key, &value)) {
            index_entry_t* entry = (index_entry_t*)value;
            if (entry->compacted_offset == UINT64_MAX) {
                index_remove(tier, &key, entry);
            } else {
                entry->offset = entry->compacted_offset;
            }
        }
        tier->earliest_expiration = earliest_expiration;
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
    if (destination_lock >= 0) {
        int error = errno;
        close(destination_lock);
        errno = error;
    }
    return ok;
}

static bool rewrite_log(cold_tier_t* tier, const char* backup_dir, bool replace_backup,
                        const char* filename) {
    if (!tier) return false;
    pthread_mutex_lock(&tier->write_lock);
    bool ok = rewrite_log_locked(tier, backup_dir, replace_backup, filename);
    pthread_mutex_unlock(&tier->write_lock);
    return ok;
}

bool cold_tier_compact(cold_tier_t* tier) {
    return rewrite_log(tier, NULL, false, NULL);
}

bool cold_tier_backup(cold_tier_t* tier, const char* directory) {
    return directory && rewrite_log(tier, directory, false, NULL);
}

bool cold_tier_backup_named(cold_tier_t* tier, const char* directory, const char* name) {
    if (!directory || !name || !*name || strlen(name) > BACKUP_NAME_MAX ||
        strcasecmp(name, "data") == 0 || strcasecmp(name, "index") == 0 ||
        name[strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")]) {
        errno = EINVAL;
        return false;
    }
    char filename[BACKUP_NAME_MAX + sizeof(".flux")];
    snprintf(filename, sizeof(filename), "%s.flux", name);
    return rewrite_log(tier, directory, false, filename);
}

bool cold_tier_replicate(cold_tier_t* tier, const char* directory) {
    return directory && rewrite_log(tier, directory, true, NULL);
}

bool cold_tier_healthy(const cold_tier_t* tier) {
    return tier && tier->healthy;
}

uint64_t cold_tier_log_bytes(const cold_tier_t* tier) {
    return tier ? tier->current_offset : 0;
}
