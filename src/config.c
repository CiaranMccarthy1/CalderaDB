#include "calderadb/config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>
#include <ctype.h>
#include <inttypes.h>
#include <sys/types.h>

sync_policy_t config_parse_sync_policy(const char* str) {
    if (!str) return SYNC_EVERYSEC;
    if (strcmp(str, "always") == 0) {
        return SYNC_ALWAYS;
    } else if (strcmp(str, "everysec") == 0) {
        return SYNC_EVERYSEC;
    } else if (strcmp(str, "no") == 0) {
        return SYNC_NO;
    }
    return (sync_policy_t)-1;
}

const char* config_sync_policy_to_string(sync_policy_t policy) {
    switch (policy) {
        case SYNC_ALWAYS: return "always";
        case SYNC_EVERYSEC: return "everysec";
        case SYNC_NO: return "no";
        default: return "unknown";
    }
}

bool config_parse_number(const char* text, int max, int* result) {
    char* end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || end == text || *end || value < 1 || value > max) return false;
    *result = (int)value;
    return true;
}

bool config_parse_mib(const char* text, int max, size_t* result) {
    int mb;
    if (!config_parse_number(text, max, &mb) || (size_t)mb > SIZE_MAX / (1024 * 1024))
        return false;
    *result = (size_t)mb * 1024 * 1024;
    return true;
}

static char* trim_space(char* text) {
    while (isspace((unsigned char)*text)) text++;
    char* end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return text;
}

static bool parse_unsigned(const char* text, uint64_t max, uint64_t* result) {
    if (*text == '-') return false;
    char* end;
    errno = 0;
    uintmax_t value = strtoumax(text, &end, 10);
    if (errno || end == text || *end || value > max) return false;
    *result = value;
    return true;
}

static const char* apply_setting(calderadb_config_t* cfg, const char* key, const char* value) {
    bool valid;
    if (strcmp(key, "port") == 0) {
        valid = config_parse_number(value, 65535, &cfg->port);
    } else if (strcmp(key, "hot_capacity_mb") == 0) {
        valid = config_parse_mib(value, 1048576, &cfg->hot_capacity_bytes);
    } else if (strcmp(key, "disk_budget_mb") == 0) {
        int mb;
        valid = config_parse_number(value, INT32_MAX, &mb);
        if (valid) cfg->storage_limits.disk_bytes = (uint64_t)mb * 1024 * 1024;
    } else if (strcmp(key, "index_budget_mb") == 0) {
        valid = config_parse_mib(value, INT32_MAX, &cfg->storage_limits.index_bytes);
    } else if (strcmp(key, "max_record_mb") == 0) {
        valid = config_parse_mib(value, 4095, &cfg->storage_limits.max_value_bytes);
    } else if (strcmp(key, "max_connections") == 0) {
        valid = config_parse_number(value, CALDERADB_MAX_CONNECTIONS, &cfg->max_connections);
    } else if (strcmp(key, "auth_timeout_ms") == 0) {
        valid = config_parse_number(value, INT_MAX, &cfg->timeouts.auth_ms);
    } else if (strcmp(key, "frame_timeout_ms") == 0) {
        valid = config_parse_number(value, INT_MAX, &cfg->timeouts.frame_ms);
    } else if (strcmp(key, "idle_timeout_ms") == 0) {
        valid = config_parse_number(value, INT_MAX, &cfg->timeouts.idle_ms);
    } else if (strcmp(key, "reply_timeout_ms") == 0) {
        valid = config_parse_number(value, INT_MAX, &cfg->timeouts.reply_ms);
    } else if (strcmp(key, "eviction_x") == 0) {
        uint64_t threshold;
        valid = parse_unsigned(value, UINT32_MAX, &threshold);
        if (valid) cfg->eviction_x = threshold;
    } else if (strcmp(key, "eviction_y") == 0) {
        valid = parse_unsigned(value, UINT64_MAX, &cfg->eviction_y);
    } else if (strcmp(key, "data_dir") == 0) {
        valid = *value && strlen(value) <= CALDERADB_DATA_DIR_MAX;
        if (valid) strcpy(cfg->data_dir, value);
    } else if (strcmp(key, "sync_policy") == 0) {
        cfg->sync_policy = config_parse_sync_policy(value);
        valid = cfg->sync_policy != (sync_policy_t)-1;
    } else {
        return "unknown setting";
    }
    return valid ? NULL : "invalid value";
}

bool config_load(const char* filename, calderadb_config_t* cfg) {
    FILE* fp = fopen(filename, "r");
    if (!fp) {
        perror(filename);
        return false;
    }

    calderadb_config_t parsed = *cfg;
    char* line = NULL;
    size_t capacity = 0;
    size_t line_number = 0;
    ssize_t length;
    const char* error = NULL;
    while ((length = getline(&line, &capacity, fp)) >= 0) {
        line_number++;
        if (memchr(line, '\0', length)) {
            error = "embedded NUL";
            break;
        }
        char* key = trim_space(line);
        if (!*key || *key == '#') continue;
        char* eq = strchr(key, '=');
        if (!eq) {
            error = "expected key=value";
            break;
        }
        *eq = '\0';
        key = trim_space(key);
        if (!*key) {
            error = "missing setting name";
            break;
        }
        error = apply_setting(&parsed, key, trim_space(eq + 1));
        if (error) break;
    }
    if (!error && (ferror(fp) || !feof(fp))) {
        line_number++;
        error = "could not read configuration";
    }
    free(line);
    int closed = fclose(fp);
    if (error) {
        fprintf(stderr, "%s:%zu: %s\n", filename, line_number, error);
        return false;
    }
    if (closed != 0) {
        perror(filename);
        return false;
    }
    *cfg = parsed;
    return true;
}

// default config values 
void config_init_default(calderadb_config_t* cfg) {
    cfg->port = 9090;
    cfg->hot_capacity_bytes = 1024 * 1024 * 1024;
    cfg->storage_limits = (cold_tier_limits_t){
        CALDERADB_DEFAULT_DISK_BUDGET, CALDERADB_DEFAULT_INDEX_BUDGET, CALDERADB_BINARY_LIMIT,
    };
    cfg->max_connections = CALDERADB_MAX_CONNECTIONS;
    cfg->timeouts = CALDERADB_DEFAULT_TIMEOUTS;
    cfg->eviction_x = 5;
    cfg->eviction_y = 60000;
    strcpy(cfg->data_dir, "./calderadb-data");
    cfg->sync_policy = SYNC_EVERYSEC;
}
