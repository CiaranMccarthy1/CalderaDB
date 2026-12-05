#ifndef CALDERADB_COLD_TIER_H
#define CALDERADB_COLD_TIER_H

#include <stdbool.h>
#include <stddef.h>
#include "calderadb/core/types.h"
#include "calderadb/util/hashTable.h"

/* Sync policies */
typedef enum {
    SYNC_ALWAYS,
    SYNC_EVERYSEC,
    SYNC_NO
} sync_policy_t;

/* Opaque type */
typedef struct cold_tier cold_tier_t;

#define CALDERADB_DEFAULT_DISK_BUDGET (UINT64_C(65536) * 1024 * 1024)
#define CALDERADB_DEFAULT_INDEX_BUDGET (128 * 1024 * 1024)
#define CALDERADB_DATA_DIR_MAX 244
typedef struct {
    uint64_t disk_bytes;
    size_t index_bytes;
    size_t max_value_bytes; /* Zero uses the on-disk format limit. */
} cold_tier_limits_t;

/* Create/destroy */
cold_tier_t* cold_tier_create(const char* data_dir, sync_policy_t sync_policy);
cold_tier_t* cold_tier_open(const char* directory, sync_policy_t policy, bool promote);
cold_tier_t* cold_tier_open_with_limits(const char* directory, sync_policy_t policy, bool promote,
                                       const cold_tier_limits_t* limits);
bool cold_tier_initialize(const char* directory);
bool cold_tier_migrate(const char* directory);
bool cold_tier_migrate_with_limits(const char* directory, const cold_tier_limits_t* limits);
/* Releases the tier and reports whether its data was synced and closed successfully. */
bool cold_tier_close(cold_tier_t* tier);
void cold_tier_destroy(cold_tier_t* tier);

/* Core operations */
bool cold_tier_append(cold_tier_t* tier, document_t* doc);
document_t* cold_tier_read(cold_tier_t* tier, const doc_id_t* id);
bool cold_tier_mark_deleted(cold_tier_t* tier, const doc_id_t* id);
bool cold_tier_scan(cold_tier_t* tier, const doc_id_t* prefix, const doc_id_t* after,
                    doc_id_t* keys, size_t limit, size_t* count, bool* more);
bool cold_tier_expire(cold_tier_t* tier, const doc_id_t* id, uint64_t deadline);
bool cold_tier_replicate(cold_tier_t* tier, const char* directory);
bool cold_tier_backup(cold_tier_t* tier, const char* directory);
bool cold_tier_backup_named(cold_tier_t* tier, const char* directory, const char* name);
bool cold_tier_verify_backup(const char* path, const cold_tier_limits_t* limits);
bool cold_tier_compact(cold_tier_t* tier);

/* Statistics and monitoring */
size_t cold_tier_total_bytes(const cold_tier_t* tier);
size_t cold_tier_doc_count(const cold_tier_t* tier);
size_t cold_tier_index_bytes(cold_tier_t* tier);
sync_policy_t cold_tier_sync_policy(const cold_tier_t* tier);
uint64_t cold_tier_unsynced_bytes(const cold_tier_t* tier);
uint64_t cold_tier_last_sync_time(const cold_tier_t* tier);

/* Recovery */
bool cold_tier_recover(cold_tier_t* tier);

bool cold_tier_healthy(const cold_tier_t* tier);
uint64_t cold_tier_log_bytes(const cold_tier_t* tier);

#endif /* CALDERADB_COLD_TIER_H */
