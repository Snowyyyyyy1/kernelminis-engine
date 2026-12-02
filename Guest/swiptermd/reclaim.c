#include "swiptermd.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

enum {
    RECLAIM_FLOOR_BYTES = 128ULL << 20,
    RECLAIM_AGGRESSIVE_FLOOR_BYTES = 64ULL << 20,
    RECLAIM_MIN_STEP_BYTES = 256ULL << 20,
    RECLAIM_MAX_STEP_BYTES = 1024ULL << 20,
    RECLAIM_MIN_PROGRESS_BYTES = 16ULL << 20,
};

static int g_reclaim_efd = -1;
static ev_node_t g_reclaim_ev;
static pthread_mutex_t g_reclaim_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_reclaim_busy;
static bool g_reclaim_compacted;
static uint32_t g_reclaim_req_id;
static uint32_t g_reclaim_flags;
static int32_t g_reclaim_result;

static bool read_meminfo(uint64_t *total_out, uint64_t *cache_out) {
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';

    uint64_t total_kb = 0, active_file_kb = 0, inactive_file_kb = 0, sreclaimable_kb = 0;
    unsigned found = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned long long val = 0;
        if (sscanf(line, "MemTotal: %llu kB", &val) == 1) {
            total_kb = val;
            found |= 1U;
        } else if (sscanf(line, "Active(file): %llu kB", &val) == 1) {
            active_file_kb = val;
            found |= 2U;
        } else if (sscanf(line, "Inactive(file): %llu kB", &val) == 1) {
            inactive_file_kb = val;
            found |= 4U;
        } else if (sscanf(line, "SReclaimable: %llu kB", &val) == 1) {
            sreclaimable_kb = val;
            found |= 8U;
        }
    }
    if (found != 0xfU)
        return false;
    *total_out = total_kb * 1024ULL;
    *cache_out = (active_file_kb + inactive_file_kb + sreclaimable_kb) * 1024ULL;
    return true;
}

static bool write_cgroup_reclaim(const char *path, uint64_t bytes) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char req[64];
    int len = snprintf(req, sizeof(req), "%llu swappiness=0", (unsigned long long)bytes);
    ssize_t rc = write(fd, req, (size_t)len);
    if (rc < 0 && errno == EINVAL) {
        len = snprintf(req, sizeof(req), "%llu", (unsigned long long)bytes);
        rc = write(fd, req, (size_t)len);
    }
    int err = errno;
    close(fd);
    // memory.reclaim returns EAGAIN when it reclaims fewer pages than requested.
    return rc == len || (rc < 0 && err == EAGAIN);
}

static int32_t run_reclaim_pass(uint32_t flags, bool *compacted_io) {
    bool aggressive = (flags & SWIPTERMD_RECLAIM_AGGRESSIVE) != 0;
    bool idle = !aggressive && (flags & SWIPTERMD_RECLAIM_IDLE) != 0;
    uint64_t total = 0, before = 0;
    if (!read_meminfo(&total, &before))
        return 0;

    uint64_t floor = aggressive ? RECLAIM_AGGRESSIVE_FLOOR_BYTES : RECLAIM_FLOOR_BYTES;
    if (before <= floor) {
        if ((aggressive || idle) && !*compacted_io) {
            (void)write_file(AT_FDCWD, "/proc/sys/vm/compact_memory", "1\n", 0, 0);
            *compacted_io = true;
        }
        return 0;
    }

    uint64_t bytes = before - floor;
    if (!aggressive) {
        uint64_t step = total / 32U;
        if (step < RECLAIM_MIN_STEP_BYTES)
            step = RECLAIM_MIN_STEP_BYTES;
        else if (step > RECLAIM_MAX_STEP_BYTES)
            step = RECLAIM_MAX_STEP_BYTES;
        if (bytes > step)
            bytes = step;
    }

    bool used_cgroup = write_cgroup_reclaim("/sys/fs/cgroup/memory.reclaim", bytes) ||
                       write_cgroup_reclaim("/sys/fs/cgroup/machine/memory.reclaim", bytes);
    if (!used_cgroup) {
        if (aggressive || (idle && !*compacted_io)) {
            if (!aggressive)
                sync();
            (void)write_file(AT_FDCWD, "/proc/sys/vm/drop_caches", "3\n", 0, 0);
            (void)write_file(AT_FDCWD, "/proc/sys/vm/compact_memory", "1\n", 0, 0);
            *compacted_io = true;
        }
        return 0;
    }

    uint64_t after = 0;
    bool more = idle && read_meminfo(&total, &after) && after > floor && before > after &&
                (before - after) >= RECLAIM_MIN_PROGRESS_BYTES;
    if (aggressive || (idle && !more && !*compacted_io)) {
        (void)write_file(AT_FDCWD, "/proc/sys/vm/compact_memory", "1\n", 0, 0);
        *compacted_io = true;
    }
    return more ? 1 : 0;
}

static void *reclaim_worker_main(void *arg) {
    (void)arg;
    struct sched_param param = {.sched_priority = 0};
    (void)pthread_setschedparam(pthread_self(), SCHED_IDLE, &param);

    pthread_mutex_lock(&g_reclaim_lock);
    uint32_t flags = g_reclaim_flags;
    bool compacted = g_reclaim_compacted;
    pthread_mutex_unlock(&g_reclaim_lock);

    if ((flags & SWIPTERMD_RECLAIM_AGGRESSIVE) != 0)
        sync();
    int32_t res = run_reclaim_pass(flags, &compacted);

    pthread_mutex_lock(&g_reclaim_lock);
    g_reclaim_compacted = compacted;
    g_reclaim_result = res;
    int efd = g_reclaim_efd;
    pthread_mutex_unlock(&g_reclaim_lock);

    if (efd >= 0) {
        uint64_t val = 1;
        (void)write(efd, &val, sizeof(val));
    }
    return NULL;
}

static void on_reclaim_done(ev_node_t *node, uint32_t events) {
    (void)events;
    uint64_t val = 0;
    while (read(node->fd, &val, sizeof(val)) > 0) {
    }
    pthread_mutex_lock(&g_reclaim_lock);
    bool was_busy = g_reclaim_busy;
    uint32_t req_id = g_reclaim_req_id;
    int32_t res = g_reclaim_result;
    g_reclaim_busy = false;
    pthread_mutex_unlock(&g_reclaim_lock);

    if (was_busy)
        ctrl_send_err_reply(SWIPTERMD_OP_RECLAIM, req_id, res);
}

void reclaim_setup(void) {
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0)
        return;
    if (ev_add(&g_reclaim_ev, fd, EPOLLIN, on_reclaim_done, NULL) < 0) {
        close(fd);
        return;
    }
    g_reclaim_efd = fd;
}

void reclaim_shutdown(void) {
    pthread_mutex_lock(&g_reclaim_lock);
    int fd = g_reclaim_efd;
    g_reclaim_efd = -1;
    pthread_mutex_unlock(&g_reclaim_lock);
    if (fd >= 0) {
        ev_del(&g_reclaim_ev);
        close(fd);
    }
}

void reclaim_for_suspend(void) {
    bool compacted = false;
    (void)run_reclaim_pass(SWIPTERMD_RECLAIM_AGGRESSIVE, &compacted);
}

void reclaim_handle_req(uint32_t req_id, const uint8_t *body, uint32_t len) {
    uint32_t flags = 0;
    if (len >= SWIPTERMD_U32_MSG_SIZE)
        (void)swiptermd_dec_u32(body, len, &flags);

    if ((flags & SWIPTERMD_RECLAIM_RESET_COMPACT) != 0) {
        pthread_mutex_lock(&g_reclaim_lock);
        g_reclaim_compacted = false;
        pthread_mutex_unlock(&g_reclaim_lock);
    }

    pthread_mutex_lock(&g_reclaim_lock);
    if (g_reclaim_efd < 0) {
        bool compacted = g_reclaim_compacted;
        pthread_mutex_unlock(&g_reclaim_lock);
        if ((flags & SWIPTERMD_RECLAIM_AGGRESSIVE) != 0)
            sync();
        int32_t res = run_reclaim_pass(flags, &compacted);
        pthread_mutex_lock(&g_reclaim_lock);
        g_reclaim_compacted = compacted;
        pthread_mutex_unlock(&g_reclaim_lock);
        ctrl_send_err_reply(SWIPTERMD_OP_RECLAIM, req_id, res);
        return;
    }
    if (g_reclaim_busy) {
        pthread_mutex_unlock(&g_reclaim_lock);
        ctrl_send_err_reply(SWIPTERMD_OP_RECLAIM, req_id, 0);
        return;
    }
    g_reclaim_busy = true;
    g_reclaim_req_id = req_id;
    g_reclaim_flags = flags;
    pthread_mutex_unlock(&g_reclaim_lock);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 128U << 10);
    if (pthread_create(&th, &attr, reclaim_worker_main, NULL) != 0) {
        pthread_attr_destroy(&attr);
        pthread_mutex_lock(&g_reclaim_lock);
        g_reclaim_busy = false;
        pthread_mutex_unlock(&g_reclaim_lock);
        ctrl_send_err_reply(SWIPTERMD_OP_RECLAIM, req_id, -EAGAIN);
        return;
    }
    pthread_attr_destroy(&attr);
}
