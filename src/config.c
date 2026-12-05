#include "calderadb/config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>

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

bool config_load(const char* filename, calderadb_config_t* cfg) {
    FILE* fp = fopen(filename, "r");
    if (!fp) return false;
    
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char* newline = strchr(line, '\n');
        if (newline) *newline = '\0';
        
        char* eq = strchr(line, '=');
        if (!eq) continue;
        
        *eq = '\0';
        char* key = line;
        char* value = eq + 1;
        
        /* Trim whitespace */
        while (*key == ' ') key++;
        while (*value == ' ') value++;
        
        if (strcmp(key, "port") == 0) {
            if (!config_parse_number(value, 65535, &cfg->port)) goto invalid;
        } else if (strcmp(key, "hot_capacity_mb") == 0) {
            if (!config_parse_mib(value, 1048576, &cfg->hot_capacity_bytes)) goto invalid;
        } else if (strcmp(key, "disk_budget_mb") == 0) {
            int mb;
            if (!config_parse_number(value, INT32_MAX, &mb)) goto invalid;
            cfg->storage_limits.disk_bytes = (uint64_t)mb * 1024 * 1024;
        } else if (strcmp(key, "index_budget_mb") == 0) {
            if (!config_parse_mib(value, INT32_MAX, &cfg->storage_limits.index_bytes))
                goto invalid;
        } else if (strcmp(key, "max_record_mb") == 0) {
            if (!config_parse_mib(value, 4095, &cfg->storage_limits.max_value_bytes))
                goto invalid;
        } else if (strcmp(key, "max_connections") == 0) {
            if (!config_parse_number(value, CALDERADB_MAX_CONNECTIONS, &cfg->max_connections))
                goto invalid;
        } else if (strcmp(key, "auth_timeout_ms") == 0) {
            if (!config_parse_number(value, INT_MAX, &cfg->timeouts.auth_ms)) goto invalid;
        } else if (strcmp(key, "frame_timeout_ms") == 0) {
            if (!config_parse_number(value, INT_MAX, &cfg->timeouts.frame_ms)) goto invalid;
        } else if (strcmp(key, "idle_timeout_ms") == 0) {
            if (!config_parse_number(value, INT_MAX, &cfg->timeouts.idle_ms)) goto invalid;
        } else if (strcmp(key, "reply_timeout_ms") == 0) {
            if (!config_parse_number(value, INT_MAX, &cfg->timeouts.reply_ms)) goto invalid;
        } else if (strcmp(key, "eviction_x") == 0) {
            cfg->eviction_x = atoi(value);
        } else if (strcmp(key, "eviction_y") == 0) {
            cfg->eviction_y = atoi(value);
        } else if (strcmp(key, "data_dir") == 0) {
            if (!*value || strlen(value) >= sizeof(cfg->data_dir)) goto invalid;
            strcpy(cfg->data_dir, value);
        } else if (strcmp(key, "sync_policy") == 0) {
            cfg->sync_policy = config_parse_sync_policy(value);
            if (cfg->sync_policy == (sync_policy_t)-1) goto invalid;
        }
    }
    
    if (ferror(fp)) goto invalid;
    fclose(fp);
    return true;

invalid:
    fclose(fp);
    return false;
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
