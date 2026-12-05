#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>
#include "calderadb/cold/coldTier.h"
#include "calderadb/core/types.h"

#define TEST_DIR "/tmp/calderadb_test_cold"

static void cleanup_test_dir() {
    system("rm -rf " TEST_DIR);
}

void test_cold_tier_append_and_read() {
    printf("test_cold_tier_append_and_read... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier != NULL);
    
    document_t* doc = document_create("doc_1", (const uint8_t*)"payload_data", 12);
    assert(doc != NULL);
    
    assert(cold_tier_append(tier, doc));
    
    doc_id_t id = doc_id_from_string("doc_1");
    document_t* retrieved = cold_tier_read(tier, &id);
    assert(retrieved != NULL);
    
    assert(retrieved->payload.len == 12);
    assert(memcmp(retrieved->payload.data, "payload_data", 12) == 0);
    
    document_free(retrieved);
    document_free(doc);
    doc_id_free(&id);
    cold_tier_destroy(tier);
    printf("PASSED\n");
}

void test_cold_tier_checksum_verification() {
    printf("test_cold_tier_checksum_verification... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier != NULL);
    
    document_t* doc = document_create("doc_chk", (const uint8_t*)"check_data", 10);
    assert(doc != NULL);
    
    assert(cold_tier_append(tier, doc));
    
    doc_id_t id = doc_id_from_string("doc_chk");
    document_t* retrieved = cold_tier_read(tier, &id);
    assert(retrieved != NULL);
    
    assert(retrieved->payload.len == 10);
    assert(memcmp(retrieved->payload.data, "check_data", 10) == 0);
    
    document_free(retrieved);
    document_free(doc);
    doc_id_free(&id);
    cold_tier_destroy(tier);
    printf("PASSED\n");
}

void test_cold_tier_crash_recovery() {
    printf("test_cold_tier_crash_recovery... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier != NULL);
    
    document_t* doc1 = document_create("rec_1", (const uint8_t*)"data1", 5);
    document_t* doc2 = document_create("rec_2", (const uint8_t*)"data2", 5);
    document_t* doc3 = document_create("rec_3", (const uint8_t*)"data3", 5);
    
    assert(cold_tier_append(tier, doc1));
    assert(cold_tier_append(tier, doc2));
    assert(cold_tier_append(tier, doc3));
    
    cold_tier_destroy(tier); // "crash"
    
    // Recover
    cold_tier_t* tier_recovered = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier_recovered != NULL);
    
    doc_id_t id1 = doc_id_from_string("rec_1");
    doc_id_t id2 = doc_id_from_string("rec_2");
    doc_id_t id3 = doc_id_from_string("rec_3");
    
    document_t* r1 = cold_tier_read(tier_recovered, &id1);
    document_t* r2 = cold_tier_read(tier_recovered, &id2);
    document_t* r3 = cold_tier_read(tier_recovered, &id3);
    
    assert(r1 != NULL && memcmp(r1->payload.data, "data1", 5) == 0);
    assert(r2 != NULL && memcmp(r2->payload.data, "data2", 5) == 0);
    assert(r3 != NULL && memcmp(r3->payload.data, "data3", 5) == 0);
    
    document_free(r1);
    document_free(r2);
    document_free(r3);
    document_free(doc1);
    document_free(doc2);
    document_free(doc3);
    doc_id_free(&id1);
    doc_id_free(&id2);
    doc_id_free(&id3);
    
    cold_tier_destroy(tier_recovered);
    printf("PASSED\n");
}

void test_cold_tier_tombstone_persistence() {
    printf("test_cold_tier_tombstone_persistence... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier != NULL);
    
    document_t* doc1 = document_create("del_1", (const uint8_t*)"data1", 5);
    document_t* doc2 = document_create("del_2", (const uint8_t*)"data2", 5);
    assert(cold_tier_append(tier, doc1));
    assert(cold_tier_append(tier, doc2));
    
    doc_id_t id1 = doc_id_from_string("del_1");
    doc_id_t id2 = doc_id_from_string("del_2");
    
    // Delete del_1 (writes tombstone)
    assert(cold_tier_mark_deleted(tier, &id1));
    
    cold_tier_destroy(tier); // Crash
    
    // Recover
    cold_tier_t* tier_recovered = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier_recovered != NULL);
    
    // del_1 must NOT be found (tombstone was persisted)
    document_t* r1 = cold_tier_read(tier_recovered, &id1);
    assert(r1 == NULL);
    
    // del_2 must be found
    document_t* r2 = cold_tier_read(tier_recovered, &id2);
    assert(r2 != NULL && memcmp(r2->payload.data, "data2", 5) == 0);
    
    document_free(r2);
    document_free(doc1);
    document_free(doc2);
    doc_id_free(&id1);
    doc_id_free(&id2);
    cold_tier_destroy(tier_recovered);
    printf("PASSED\n");
}

void test_cold_tier_sync_always() {
    printf("test_cold_tier_sync_always... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_ALWAYS);
    assert(tier != NULL);
    assert(cold_tier_sync_policy(tier) == SYNC_ALWAYS);
    
    document_t* doc = document_create("doc_always", (const uint8_t*)"durable_data", 12);
    assert(doc != NULL);
    
    assert(cold_tier_append(tier, doc));
    // In SYNC_ALWAYS, bytes_since_sync must be 0 immediately after append
    assert(cold_tier_unsynced_bytes(tier) == 0);
    
    doc_id_t id = doc_id_from_string("doc_always");
    document_t* retrieved = cold_tier_read(tier, &id);
    assert(retrieved != NULL);
    assert(memcmp(retrieved->payload.data, "durable_data", 12) == 0);
    
    document_free(retrieved);
    document_free(doc);
    doc_id_free(&id);
    cold_tier_destroy(tier);
    printf("PASSED\n");
}

void test_cold_tier_sync_everysec() {
    printf("test_cold_tier_sync_everysec... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_EVERYSEC);
    assert(tier != NULL);
    assert(cold_tier_sync_policy(tier) == SYNC_EVERYSEC);
    
    document_t* doc = document_create("doc_sec", (const uint8_t*)"async_data", 10);
    assert(doc != NULL);
    
    assert(cold_tier_append(tier, doc));
    // Immediately after write, unsynced bytes should be > 0
    assert(cold_tier_unsynced_bytes(tier) > 0);
    
    // Sleep 1.5 seconds to allow background thread to flush
    usleep(1500000);
    
    // Background thread must have flushed unsynced bytes
    assert(cold_tier_unsynced_bytes(tier) == 0);
    
    document_free(doc);
    cold_tier_destroy(tier);
    printf("PASSED\n");
}

void test_cold_tier_sync_no_and_partial_recovery() {
    printf("test_cold_tier_sync_no_and_partial_recovery... ");
    cleanup_test_dir();
    
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_NO);
    assert(tier != NULL);
    assert(cold_tier_sync_policy(tier) == SYNC_NO);
    
    document_t* doc1 = document_create("full_doc_1", (const uint8_t*)"hello world", 11);
    document_t* doc2 = document_create("full_doc_2", (const uint8_t*)"calderadb", 9);
    assert(cold_tier_append(tier, doc1));
    assert(cold_tier_append(tier, doc2));
    uint64_t committed_size = cold_tier_log_bytes(tier);
    document_t* trailing = document_create("partial_trailing", (const uint8_t*)"short", 5);
    assert(trailing && cold_tier_append(tier, trailing));
    document_free(trailing);
    uint64_t complete_size = cold_tier_log_bytes(tier);
    cold_tier_destroy(tier);

    assert(truncate(TEST_DIR "/data.flux", complete_size - 10) == 0);

    cold_tier_t* tier_recovered = cold_tier_open(TEST_DIR, SYNC_NO, false);
    assert(tier_recovered != NULL);
    assert(cold_tier_log_bytes(tier_recovered) == committed_size);
    
    doc_id_t id1 = doc_id_from_string("full_doc_1");
    doc_id_t id2 = doc_id_from_string("full_doc_2");
    doc_id_t id_bogus = doc_id_from_string("partial_trailing");
    
    document_t* r1 = cold_tier_read(tier_recovered, &id1);
    document_t* r2 = cold_tier_read(tier_recovered, &id2);
    document_t* r_bogus = cold_tier_read(tier_recovered, &id_bogus);
    
    assert(r1 != NULL && memcmp(r1->payload.data, "hello world", 11) == 0);
    assert(r2 != NULL && memcmp(r2->payload.data, "calderadb", 9) == 0);
    assert(r_bogus == NULL);
    
    // Append a new doc to ensure data file was cleanly truncated at valid boundary
    document_t* doc3 = document_create("full_doc_3", (const uint8_t*)"new_data", 8);
    assert(cold_tier_append(tier_recovered, doc3));
    
    doc_id_t id3 = doc_id_from_string("full_doc_3");
    document_t* r3 = cold_tier_read(tier_recovered, &id3);
    assert(r3 != NULL && memcmp(r3->payload.data, "new_data", 8) == 0);
    
    document_free(r1);
    document_free(r2);
    document_free(r3);
    document_free(doc1);
    document_free(doc2);
    document_free(doc3);
    doc_id_free(&id1);
    doc_id_free(&id2);
    doc_id_free(&id3);
    doc_id_free(&id_bogus);
    
    cold_tier_destroy(tier_recovered);
    printf("PASSED\n");
}

void test_replica_primary_binding(void) {
    printf("test_replica_primary_binding... ");
    cleanup_test_dir();
    assert(mkdir(TEST_DIR, 0700) == 0);
    assert(mkdir(TEST_DIR "/replica", 0700) == 0);
    cold_tier_t* first = cold_tier_create(TEST_DIR "/first", SYNC_ALWAYS);
    cold_tier_t* other = cold_tier_create(TEST_DIR "/other", SYNC_ALWAYS);
    assert(first && other);

    document_t* original = document_create("key", (const uint8_t*)"first", 5);
    document_t* replacement = document_create("key", (const uint8_t*)"other", 5);
    assert(original && replacement);
    assert(cold_tier_append(first, original) && cold_tier_append(other, replacement));
    FILE* legacy_marker = fopen(TEST_DIR "/replica/standby", "wb");
    assert(legacy_marker && fchmod(fileno(legacy_marker), 0600) == 0 && fclose(legacy_marker) == 0);
    assert(!cold_tier_replicate(first, TEST_DIR "/replica"));
    assert(!cold_tier_backup(other, TEST_DIR "/replica"));
    assert(access(TEST_DIR "/replica/data.flux", F_OK) == -1);
    assert(unlink(TEST_DIR "/replica/standby") == 0);

    assert(cold_tier_replicate(first, TEST_DIR "/replica"));
    struct stat published, unchanged;
    assert(stat(TEST_DIR "/replica/data.flux", &published) == 0);
    assert(!cold_tier_replicate(other, TEST_DIR "/replica"));
    assert(stat(TEST_DIR "/replica/data.flux", &unchanged) == 0);
    assert(published.st_ino == unchanged.st_ino);
    cold_tier_destroy(other);
    assert(unlink(TEST_DIR "/other/data.flux") == 0);
    assert(!cold_tier_initialize(TEST_DIR "/other"));
    assert(access(TEST_DIR "/other/data.flux", F_OK) == -1);
    cold_tier_destroy(first);

    first = cold_tier_open(TEST_DIR "/first", SYNC_ALWAYS, false);
    assert(first && cold_tier_replicate(first, TEST_DIR "/replica"));
    cold_tier_t* replica = cold_tier_open(TEST_DIR "/replica", SYNC_ALWAYS, true);
    assert(replica && !cold_tier_replicate(first, TEST_DIR "/replica"));
    document_t* restored = cold_tier_read(replica, &original->id);
    assert(restored && restored->payload.len == 5 && memcmp(restored->payload.data, "first", 5) == 0);
    document_free(restored);
    document_free(original);
    document_free(replacement);
    cold_tier_destroy(replica);
    assert(!cold_tier_replicate(first, TEST_DIR "/replica"));
    cold_tier_destroy(first);
    cleanup_test_dir();
    printf("PASSED\n");
}

static void test_disk_budget_compacts_before_rejection(void) {
    cleanup_test_dir();
    assert(cold_tier_initialize(TEST_DIR));
    cold_tier_limits_t limits = {256, CALDERADB_DEFAULT_INDEX_BUDGET, 0};
    cold_tier_t* tier = cold_tier_open_with_limits(TEST_DIR, SYNC_ALWAYS, false, &limits);
    uint8_t bytes[50] = {0};
    document_t* first = document_create("one", bytes, sizeof(bytes));
    document_t* second = document_create("two", bytes, sizeof(bytes));
    assert(tier && first && second);
    assert(cold_tier_append(tier, first) && cold_tier_append(tier, first));
    uint64_t before = cold_tier_log_bytes(tier);
    first->payload.data[0] = 'a';
    assert(cold_tier_append(tier, first));
    assert(cold_tier_log_bytes(tier) == before);
    assert(!cold_tier_append(tier, second) && errno == ENOSPC);
    assert(cold_tier_healthy(tier) && cold_tier_doc_count(tier) == 1);
    document_t* found = cold_tier_read(tier, &first->id);
    assert(found && found->payload.data[0] == 'a');
    document_free(found);
    assert(cold_tier_mark_deleted(tier, &first->id));
    assert(cold_tier_append(tier, second));
    cold_tier_destroy(tier);
    document_free(second);
    document_free(first);
    printf("test_disk_budget_compacts_before_rejection... PASSED\n");
}

static void test_index_budget_applies_to_admission_and_recovery(void) {
    cleanup_test_dir();
    cold_tier_t* tier = cold_tier_create(TEST_DIR, SYNC_ALWAYS);
    assert(tier);
    cold_tier_limits_t limits = {
        CALDERADB_DEFAULT_DISK_BUDGET, cold_tier_index_bytes(tier) + 512, 1,
    };
    cold_tier_destroy(tier);

    char key[257];
    memset(key, 'a', sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    document_t* first = document_create(key, (const uint8_t*)"a", 1);
    key[0] = 'b';
    document_t* second = document_create(key, (const uint8_t*)"b", 1);
    assert(first && second);

    tier = cold_tier_open_with_limits(TEST_DIR, SYNC_ALWAYS, false, &limits);
    assert(tier && cold_tier_append(tier, first));
    assert(!cold_tier_append(tier, second) && errno == ENOBUFS);
    assert(cold_tier_append(tier, first));
    assert(cold_tier_expire(tier, &first->id, time(NULL)));
    assert(cold_tier_append(tier, second));
    assert(cold_tier_doc_count(tier) == 1);
    cold_tier_destroy(tier);

    tier = cold_tier_open_with_limits(TEST_DIR, SYNC_ALWAYS, false, &limits);
    assert(tier && cold_tier_doc_count(tier) == 1);
    cold_tier_destroy(tier);
    tier = cold_tier_open(TEST_DIR, SYNC_ALWAYS, false);
    assert(tier && cold_tier_append(tier, first));
    struct stat original, unchanged;
    assert(stat(TEST_DIR "/data.flux", &original) == 0);
    cold_tier_destroy(tier);
    assert(!cold_tier_open_with_limits(TEST_DIR, SYNC_ALWAYS, false, &limits) && errno == ENOBUFS);
    assert(stat(TEST_DIR "/data.flux", &unchanged) == 0 && unchanged.st_size == original.st_size);

    tier = cold_tier_open(TEST_DIR, SYNC_ALWAYS, false);
    document_t* larger = document_create(key, (const uint8_t*)"bb", 2);
    assert(tier && larger && cold_tier_append(tier, larger));
    cold_tier_destroy(tier);
    limits.index_bytes = CALDERADB_DEFAULT_INDEX_BUDGET;
    assert(!cold_tier_open_with_limits(TEST_DIR, SYNC_ALWAYS, false, &limits) && errno == EFBIG);
    limits.max_value_bytes++;
    tier = cold_tier_open_with_limits(TEST_DIR, SYNC_ALWAYS, false, &limits);
    assert(tier);
    cold_tier_destroy(tier);
    document_free(larger);
    document_free(second);
    document_free(first);
    printf("test_index_budget_applies_to_admission_and_recovery... PASSED\n");
}

int main() {
    test_cold_tier_append_and_read();
    test_cold_tier_checksum_verification();
    test_cold_tier_crash_recovery();
    test_cold_tier_tombstone_persistence();
    test_cold_tier_sync_always();
    test_cold_tier_sync_everysec();
    test_cold_tier_sync_no_and_partial_recovery();
    test_replica_primary_binding();
    test_disk_budget_compacts_before_rejection();
    test_index_budget_applies_to_admission_and_recovery();
    printf("All cold tier tests passed!\n");
    return 0;
}
