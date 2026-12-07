#include "swiptermd.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

enum {
    PROBE_INTERVAL_MS = 250,
    PROBE_LIMIT = 2 * 60 * 1000 / PROBE_INTERVAL_MS,
    PROBE_CONFIRMATIONS = 2,
    UTMP_RECORD_SIZE = 400,
    UTMP_TYPE_OFFSET = 0,
    UTMP_PID_OFFSET = 4,
    UTMP_ID_OFFSET = 40,
    UTMP_ID_SIZE = 4,
    UTMP_RUN_LVL = 1,
    UTMP_DEAD_PROCESS = 8,
};

static ev_node_t g_timer_ev;
static int g_timer_fd = -1;
static unsigned g_probe_count;
static unsigned g_probe_hits;

static bool exists_in_root(const char *rel) {
    int fd = fs_open_in_root(rel, O_PATH | O_NOFOLLOW, 0);
    if (fd < 0)
        return false;
    close(fd);
    return true;
}

static bool openrc_settled(void) {
    struct stat st;
    char *level = fs_read_root_file(fs_container_root(), "run/openrc/softlevel", &st);
    if (!level)
        return false;
    level[strcspn(level, "\n")] = '\0';
    static const char *const transitional[] = {"", "sysinit", "boot", "single", "shutdown", "reboot"};
    bool settled = true;
    for (size_t i = 0; i < sizeof(transitional) / sizeof(transitional[0]); i++) {
        if (strcmp(level, transitional[i]) == 0)
            settled = false;
    }
    free(level);
    return settled && !exists_in_root("run/openrc/rc.starting") && !exists_in_root("run/openrc/rc.stopping");
}

static bool exe_named(long pid, const char *name) {
    char path[64];
    char exe[PATH_MAX];
    snprintf(path, sizeof(path), "/proc/%ld/exe", pid);
    ssize_t len = readlink(path, exe, sizeof(exe) - 1);
    if (len <= 0)
        return false;
    exe[len] = '\0';
    const char *base = strrchr(exe, '/');
    return base && strcmp(base + 1, name) == 0;
}

static bool cmdline_has(long pid, bool (*match)(const char *arg)) {
    char path[64];
    char cmdline[4096];
    snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, cmdline, sizeof(cmdline) - 1);
    close(fd);
    if (n <= 0)
        return false;
    cmdline[n] = '\0';
    for (const char *arg = cmdline; arg < cmdline + n; arg += strlen(arg) + 1) {
        if (match(arg))
            return true;
    }
    return false;
}

static bool init_has_child(bool (*match)(long pid)) {
    DIR *proc = opendir("/proc");
    if (!proc)
        return false;
    bool found = false;
    for (struct dirent *entry; !found && (entry = readdir(proc));) {
        char *end = NULL;
        long pid = strtol(entry->d_name, &end, 10);
        if (pid <= 0 || *end != '\0')
            continue;
        char path[64];
        char stat_line[512];
        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, stat_line, sizeof(stat_line) - 1);
        close(fd);
        if (n <= 0)
            continue;
        stat_line[n] = '\0';
        const char *fields = strrchr(stat_line, ')');
        int parent = 0;
        if (!fields || sscanf(fields + 1, " %*c %d", &parent) != 1 || parent != g_daemon.container_init_pid)
            continue;
        found = match(pid);
    }
    closedir(proc);
    return found;
}

static bool is_runsvdir(long pid) {
    return exe_named(pid, "runsvdir");
}

static bool is_rc_script_arg(const char *arg) {
    return strncmp(arg, "/etc/rc.d/", strlen("/etc/rc.d/")) == 0;
}

static bool is_rc_script(long pid) {
    return cmdline_has(pid, is_rc_script_arg);
}

static bool is_s6_stage2_arg(const char *arg) {
    static const char *const scripts[] = {"/rc.init", "/runlevel"};
    size_t len = strlen(arg);
    for (size_t i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++) {
        size_t script_len = strlen(scripts[i]);
        if (len >= script_len && strcmp(arg + len - script_len, scripts[i]) == 0)
            return true;
    }
    return false;
}

static bool is_s6_stage2(long pid) {
    return exe_named(pid, "s6-linux-init") || exe_named(pid, "s6-rc") || cmdline_has(pid, is_s6_stage2_arg);
}

static int connect_root_socket(const char *rel) {
    int path_fd = fs_open_in_root(rel, O_PATH | O_NOFOLLOW, 0);
    if (path_fd < 0)
        return -1;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d", path_fd);
    struct timeval timeout = {.tv_usec = PROBE_INTERVAL_MS * 1000};
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
                    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 ||
                    connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)) {
        close(fd);
        fd = -1;
    }
    close(path_fd);
    return fd;
}

static bool dinit_settled(void) {
    enum {
        DINIT_CP_FINDSERVICE = 1,
        DINIT_RPLY_SERVICERECORD = 59,
        DINIT_SERVICE_STARTED = 2,
    };
    static const char service[] = "boot";
    int fd = connect_root_socket("run/dinitctl");
    if (fd < 0)
        return false;
    uint8_t request[3 + sizeof(service) - 1] = {DINIT_CP_FINDSERVICE};
    uint16_t service_len = sizeof(service) - 1;
    memcpy(request + 1, &service_len, sizeof(service_len));
    memcpy(request + 3, service, service_len);
    uint8_t reply[7];
    bool settled = send(fd, request, sizeof(request), MSG_NOSIGNAL) == (ssize_t)sizeof(request) &&
                   recv(fd, reply, sizeof(reply), MSG_WAITALL) == (ssize_t)sizeof(reply) &&
                   reply[0] == DINIT_RPLY_SERVICERECORD && reply[1] == DINIT_SERVICE_STARTED;
    close(fd);
    return settled;
}

static bool procd_service_registered(void) {
    enum {
        UBUS_HEADER_SIZE = 8,
        BLOB_HEADER_SIZE = 4,
        BLOB_LEN_MASK = 0xffffff,
        UBUS_MSG_STATUS = 1,
        UBUS_MSG_LOOKUP = 4,
        UBUS_ATTR_STATUS = 1,
        UBUS_ATTR_OBJPATH = 2,
    };
    static const char *const sockets[] = {"var/run/ubus/ubus.sock", "var/run/ubus.sock"};
    static const char object[] = "service";
    int fd = -1;
    for (size_t i = 0; fd < 0 && i < sizeof(sockets) / sizeof(sockets[0]); i++)
        fd = connect_root_socket(sockets[i]);
    if (fd < 0)
        return false;
    uint8_t request[UBUS_HEADER_SIZE + 2 * BLOB_HEADER_SIZE + sizeof(object)] = {0, UBUS_MSG_LOOKUP};
    uint32_t root = htonl(sizeof(request) - UBUS_HEADER_SIZE);
    uint32_t path = htonl(UBUS_ATTR_OBJPATH << 24 | (BLOB_HEADER_SIZE + sizeof(object)));
    memcpy(request + UBUS_HEADER_SIZE, &root, sizeof(root));
    memcpy(request + UBUS_HEADER_SIZE + BLOB_HEADER_SIZE, &path, sizeof(path));
    memcpy(request + UBUS_HEADER_SIZE + 2 * BLOB_HEADER_SIZE, object, sizeof(object));
    bool registered = false;
    bool replied = send(fd, request, sizeof(request), MSG_NOSIGNAL) == (ssize_t)sizeof(request);
    while (replied) {
        uint8_t header[UBUS_HEADER_SIZE + BLOB_HEADER_SIZE];
        uint8_t body[4096];
        uint32_t len;
        if (recv(fd, header, sizeof(header), MSG_WAITALL) != (ssize_t)sizeof(header))
            break;
        memcpy(&len, header + UBUS_HEADER_SIZE, sizeof(len));
        len = (ntohl(len) & BLOB_LEN_MASK) - BLOB_HEADER_SIZE;
        if (header[1] == UBUS_MSG_STATUS) {
            uint32_t attr[2];
            registered = recv(fd, attr, sizeof(attr), MSG_WAITALL) == (ssize_t)sizeof(attr) &&
                         (ntohl(attr[0]) >> 24 & 0x7f) == UBUS_ATTR_STATUS && attr[1] == 0;
            break;
        }
        for (ssize_t n = 0; replied && len > 0; len -= (uint32_t)n) {
            n = recv(fd, body, len < sizeof(body) ? len : sizeof(body), MSG_WAITALL);
            replied = n > 0;
        }
    }
    close(fd);
    return registered;
}

static bool procd_settled(void) {
    return procd_service_registered() && !init_has_child(is_rc_script);
}

static const uint8_t *utmp_find_id(const uint8_t *utmp, size_t len, const char *id) {
    char key[UTMP_ID_SIZE] = {0};
    memcpy(key, id, strnlen(id, UTMP_ID_SIZE));
    for (size_t off = 0; off + UTMP_RECORD_SIZE <= len; off += UTMP_RECORD_SIZE) {
        const uint8_t *record = utmp + off;
        int16_t type;
        memcpy(&type, record + UTMP_TYPE_OFFSET, sizeof(type));
        if (type != UTMP_RUN_LVL && memcmp(record + UTMP_ID_OFFSET, key, UTMP_ID_SIZE) == 0)
            return record;
    }
    return NULL;
}

static char utmp_runlevel(const uint8_t *utmp, size_t len) {
    for (size_t off = 0; off + UTMP_RECORD_SIZE <= len; off += UTMP_RECORD_SIZE) {
        int16_t type;
        int32_t value;
        memcpy(&type, utmp + off + UTMP_TYPE_OFFSET, sizeof(type));
        memcpy(&value, utmp + off + UTMP_PID_OFFSET, sizeof(value));
        if (type == UTMP_RUN_LVL)
            return (char)(value & 0xff);
    }
    return '\0';
}

static bool sysvinit_settled(void) {
    struct stat st;
    uint8_t *utmp = (uint8_t *)fs_read_root_file(fs_container_root(), "var/run/utmp", &st);
    if (!utmp)
        return false;
    size_t utmp_len = (size_t)st.st_size;
    char level = utmp_runlevel(utmp, utmp_len);
    char *inittab = level >= '1' && level <= '5' ? fs_read_root_file(fs_container_root(), "etc/inittab", &st) : NULL;
    bool settled = inittab != NULL;
    char *save = NULL;
    for (char *line = inittab ? strtok_r(inittab, "\n", &save) : NULL; settled && line;
         line = strtok_r(NULL, "\n", &save)) {
        if (line[0] == '#')
            continue;
        char *fields[3];
        char *cursor = line;
        size_t count = 0;
        for (; count < 3 && cursor; count++)
            fields[count] = strsep(&cursor, ":");
        if (count < 3 || !cursor || strcmp(fields[2], "wait") != 0 || !strchr(fields[1], level))
            continue;
        const uint8_t *record = utmp_find_id(utmp, utmp_len, fields[0]);
        int16_t type = 0;
        if (record)
            memcpy(&type, record + UTMP_TYPE_OFFSET, sizeof(type));
        settled = type == UTMP_DEAD_PROCESS;
    }
    free(inittab);
    free(utmp);
    return settled;
}

static int init_settled(void) {
    char init[NAME_MAX + 1];
    if (!ns_init_executable(init, sizeof(init)))
        return 0;
    if (strcmp(init, "runit") == 0 || strcmp(init, "runit-init") == 0)
        return init_has_child(is_runsvdir);
    if (strcmp(init, "procd") == 0 || (strcmp(init, "init") == 0 && exists_in_root("sbin/procd")))
        return procd_settled();
    if (strcmp(init, "dinit") == 0)
        return dinit_settled();
    if (strcmp(init, "s6-svscan") == 0)
        return !init_has_child(is_s6_stage2);
    if (strcmp(init, "s6-linux-init") == 0 || strcmp(init, "execlineb") == 0)
        return 0;
    if (strcmp(init, "openrc-init") == 0 || exists_in_root("etc/runlevels/sysinit"))
        return openrc_settled();
    if (strcmp(init, "init") == 0 && exists_in_root("etc/inittab"))
        return sysvinit_settled();
    return -1;
}

static void announce(bool settled) {
    if (login_available())
        ready_announce(SWIPTERMD_READY_LOGIN);
    if (settled)
        ready_announce(SWIPTERMD_READY_SYSTEM);
    readiness_stop();
}

static void on_timer(ev_node_t *node, uint32_t events) {
    (void)events;
    uint64_t expirations;
    if (read(node->fd, &expirations, sizeof(expirations)) < 0)
        return;
    int settled = init_settled();
    if (settled < 0 || ++g_probe_count > PROBE_LIMIT) {
        announce(false);
        return;
    }
    g_probe_hits = settled ? g_probe_hits + 1 : 0;
    if (g_probe_hits >= PROBE_CONFIRMATIONS)
        announce(true);
}

void readiness_start(void) {
    if (ns_init_is_systemd())
        return;
    if (init_settled() < 0) {
        announce(false);
        return;
    }
    g_probe_count = 0;
    g_probe_hits = 0;
    struct itimerspec interval = {
        .it_value = {.tv_nsec = PROBE_INTERVAL_MS * 1000000L},
        .it_interval = {.tv_nsec = PROBE_INTERVAL_MS * 1000000L},
    };
    g_timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (g_timer_fd < 0 || timerfd_settime(g_timer_fd, 0, &interval, NULL) < 0 ||
        ev_add(&g_timer_ev, g_timer_fd, EPOLLIN, on_timer, NULL) < 0) {
        boot_err_log("arm the readiness probe", -errno);
        announce(false);
    }
}

void readiness_stop(void) {
    ev_del(&g_timer_ev);
    if (g_timer_fd >= 0) {
        close(g_timer_fd);
        g_timer_fd = -1;
    }
}
