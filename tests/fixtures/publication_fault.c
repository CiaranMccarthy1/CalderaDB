#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static _Thread_local bool published;

static bool phase_is(const char* phase) {
    const char* selected = getenv("CALDERADB_TEST_PHASE");
    return selected && strcmp(selected, phase) == 0;
}

static void checkpoint(const char* phase) {
    if (phase_is(phase)) raise(SIGKILL);
}

int fdatasync(int fd) {
    int (*sync_file)(int) = dlsym(RTLD_NEXT, "fdatasync");
    const char* target = getenv("CALDERADB_TEST_TARGET");
    if (!target) return sync_file(fd);

    char descriptor[64], path[PATH_MAX];
    snprintf(descriptor, sizeof(descriptor), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(descriptor, path, sizeof(path) - 1);
    if (n < 0) return sync_file(fd);
    path[n] = '\0';
    size_t len = strlen(target);
    bool replacement = (size_t)n == len + 7 && strncmp(path, target, len) == 0 && path[len] == '.';
    if (replacement) checkpoint("before-file-sync");
    int result = sync_file(fd);
    if (replacement && result == 0) checkpoint("after-file-sync");
    return result;
}

static int publish(const char* operation, const char* source, const char* destination) {
    int (*publish_file)(const char*, const char*) = dlsym(RTLD_NEXT, operation);
    const char* target = getenv("CALDERADB_TEST_TARGET");
    bool selected = target && strcmp(destination, target) == 0;
    if (selected) checkpoint("before-publish");
    int result = publish_file(source, destination);
    if (selected && result == 0) {
        published = true;
        checkpoint("after-publish");
    }
    return result;
}

int rename(const char* source, const char* destination) {
    return publish("rename", source, destination);
}

int link(const char* source, const char* destination) {
    return publish("link", source, destination);
}

int fsync(int fd) {
    int (*sync_directory)(int) = dlsym(RTLD_NEXT, "fsync");
    if (!published) return sync_directory(fd);
    published = false;
    checkpoint("before-dir-sync");
    if (phase_is("fail-dir-sync")) {
        errno = EIO;
        return -1;
    }
    int result = sync_directory(fd);
    if (result == 0) checkpoint("after-dir-sync");
    return result;
}
