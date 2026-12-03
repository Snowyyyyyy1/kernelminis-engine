#include "swiptermd.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <linux/bpf.h>
#include <linux/filter.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/perf_event.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define MIRROR_BUF_CAP 32768
#define UDP_FRAME_HEADER 2
#define UDP_FRAME_CAP (UDP_FRAME_HEADER + 65535)
#define TRACEFS_DIR "/sys/kernel/tracing"
#define LISTEN_EVENT_FORMAT TRACEFS_DIR "/events/sock/inet_sock_set_state/format"
#define LISTEN_EVENT_FILTER "protocol == 6 && (oldstate == 10 || newstate == 10)"

enum {
    MIRROR_POLL_NS = 500 * 1000 * 1000,
    MIRROR_SETTLE_NS = 2 * 1000 * 1000,
    MIRROR_SETTLE_ATTEMPTS = 8,
    MIRROR_PENDING_CAP = 64,
    TRACE_DATA_PAGES = 2,
    TRACE_RECORD_CAP = 256,
    TRACE_RAW_OFFSET = sizeof(struct perf_event_header) + 3 * sizeof(uint32_t),
};

enum {
    TRACE_SKADDR,
    TRACE_NEWSTATE,
    TRACE_SPORT,
    TRACE_FAMILY,
    TRACE_FIELD_COUNT,
};

static const struct {
    const char *name;
    unsigned size;
} trace_fields[TRACE_FIELD_COUNT] = {
    [TRACE_SKADDR] = {"skaddr", sizeof(uint64_t)},
    [TRACE_NEWSTATE] = {"newstate", sizeof(int32_t)},
    [TRACE_SPORT] = {"sport", sizeof(uint16_t)},
    [TRACE_FAMILY] = {"family", sizeof(uint16_t)},
};

typedef struct listener_key {
    uint8_t family;
    uint8_t protocol;
    uint16_t port;
    uint8_t addr[16];
    uint32_t inode;
} listener_key_t;

typedef struct listener_set {
    listener_key_t *items;
    size_t count;
    size_t cap;
} listener_set_t;

typedef struct listen_start {
    uint64_t skaddr;
    uint16_t family;
    uint16_t port;
    uint8_t protocol;
} listen_start_t;

typedef struct bind_event {
    uint32_t pid;
    uint32_t tid;
    uint16_t family;
    uint16_t port;
} bind_event_t;

typedef union mirror_addr {
    struct sockaddr sa;
    struct sockaddr_in in;
    struct sockaddr_in6 in6;
} mirror_addr_t;

typedef struct trace_cpu {
    int fd;
    struct perf_event_mmap_page *meta;
    ev_node_t ev;
} trace_cpu_t;

typedef struct tcp_proxy {
    int vsock_fd;
    int tcp_fd;
    ev_node_t vsock_ev;
    ev_node_t tcp_ev;
    bool connecting;
    bool vsock_eof;
    bool tcp_eof;

    uint8_t v2t_buf[MIRROR_BUF_CAP];
    size_t v2t_off;
    size_t v2t_len;

    uint8_t t2v_buf[MIRROR_BUF_CAP];
    size_t t2v_off;
    size_t t2v_len;
} tcp_proxy_t;

typedef struct udp_proxy {
    int vsock_fd;
    int udp_fd;
    ev_node_t vsock_ev;
    ev_node_t udp_ev;
    size_t v2u_len;
    size_t u2v_off;
    size_t u2v_len;
    uint8_t v2u_buf[UDP_FRAME_CAP];
    uint8_t u2v_buf[UDP_FRAME_CAP];
} udp_proxy_t;

static int g_diag_nl_fd = -1;
static int g_scan_timer_fd = -1;
static ev_node_t g_scan_timer_ev;
static listener_set_t g_listeners;
static bool g_polling;
static bool g_udp_diag = true;

static int g_destroy_nl_fd = -1;
static ev_node_t g_destroy_ev;
static ev_node_t g_bind_ev;
static unsigned long *g_bind_consumer;
static const unsigned long *g_bind_producer;
static size_t g_bind_mask;

static trace_cpu_t *g_trace_cpus;
static size_t g_trace_count;
static unsigned g_trace_offsets[TRACE_FIELD_COUNT];
static struct stat g_guest_net_stat;
static listen_start_t g_pending[MIRROR_PENDING_CAP];
static size_t g_pending_count;
static int g_settle_attempt = -1;

static const uint8_t any_addr[16];
static const uint8_t loopback4[4] = {127, 0, 0, 1};
static const uint8_t loopback6[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

static int listener_cmp(const void *a, const void *b) {
    const listener_key_t *x = a;
    const listener_key_t *y = b;
    if (x->family != y->family)
        return x->family < y->family ? -1 : 1;
    if (x->protocol != y->protocol)
        return x->protocol < y->protocol ? -1 : 1;
    if (x->port != y->port)
        return x->port < y->port ? -1 : 1;
    return memcmp(x->addr, y->addr, 16);
}

static bool is_mirrorable_addr(uint8_t family, const uint8_t addr[16]) {
    if (family == SWIPTERMD_MIRROR_AF_INET)
        return memcmp(addr, any_addr, 4) == 0 || memcmp(addr, loopback4, 4) == 0;
    if (family == SWIPTERMD_MIRROR_AF_INET6)
        return memcmp(addr, any_addr, 16) == 0 || memcmp(addr, loopback6, 16) == 0;
    return false;
}

static int scan_sockets(int af, uint8_t protocol, listener_set_t *out) {
    uint8_t wire_family = af == AF_INET ? SWIPTERMD_MIRROR_AF_INET : SWIPTERMD_MIRROR_AF_INET6;
    struct {
        struct nlmsghdr nlh;
        struct inet_diag_req_v2 req;
        struct nlattr attr;
        struct inet_diag_bc_op explicit_port[2];
    } msg;
    memset(&msg, 0, sizeof(msg));
    msg.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(msg.req));
    msg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
    msg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    msg.req.sdiag_family = (uint8_t)af;
    msg.req.sdiag_protocol = protocol;
    msg.req.idiag_states = 1U << TCP_LISTEN;
    if (protocol == SWIPTERMD_MIRROR_UDP) {
        msg.nlh.nlmsg_len = sizeof(msg);
        msg.req.idiag_states = 1U << TCP_CLOSE;
        msg.attr.nla_type = INET_DIAG_REQ_BYTECODE;
        msg.attr.nla_len = NLA_HDRLEN + sizeof(msg.explicit_port);
        msg.explicit_port[0] = (struct inet_diag_bc_op){INET_DIAG_BC_AUTO, 4, 8};
        msg.explicit_port[1] = (struct inet_diag_bc_op){INET_DIAG_BC_JMP, 4, 8};
    }

    if (send(g_diag_nl_fd, &msg, msg.nlh.nlmsg_len, 0) < 0)
        return -errno;

    uint8_t buf[16384];
    for (;;) {
        ssize_t n = recv(g_diag_nl_fd, buf, sizeof(buf), 0);
        if (n <= 0)
            return -EIO;

        for (struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
             NLMSG_OK(nlh, (unsigned int)n);
             nlh = NLMSG_NEXT(nlh, n)) {
            if (nlh->nlmsg_type == NLMSG_DONE)
                return 0;
            if (nlh->nlmsg_type == NLMSG_ERROR)
                return -ENOTSUP;
            if (nlh->nlmsg_len < NLMSG_LENGTH(sizeof(struct inet_diag_msg)))
                continue;

            const struct inet_diag_msg *dm = NLMSG_DATA(nlh);
            uint16_t port = ntohs(dm->id.idiag_sport);
            if (port == 0)
                continue;

            for (size_t i = g_pending_count; i-- > 0;) {
                if (g_pending[i].family == af && g_pending[i].protocol == protocol && g_pending[i].port == port)
                    g_pending[i] = g_pending[--g_pending_count];
            }

            listener_key_t key;
            memset(&key, 0, sizeof(key));
            key.family = wire_family;
            key.protocol = protocol;
            key.port = port;
            key.inode = dm->idiag_inode;
            if (af == AF_INET)
                memcpy(key.addr, dm->id.idiag_src, 4);
            else
                memcpy(key.addr, dm->id.idiag_src, 16);

            if (!is_mirrorable_addr(wire_family, key.addr))
                continue;

            if (out->count == out->cap) {
                size_t cap = out->cap ? out->cap * 2 : 64;
                listener_key_t *items = realloc(out->items, cap * sizeof(*items));
                if (!items)
                    return -ENOMEM;
                out->items = items;
                out->cap = cap;
            }
            out->items[out->count++] = key;
        }
    }
}

static void read_owner(uint32_t pid, swiptermd_mirror_entry_t *entry) {
    entry->pid = pid;
    entry->session = sessions_contains((pid_t)pid);
    char path[48];
    snprintf(path, sizeof(path), "/proc/%" PRIu32 "/comm", pid);
    FILE *fp = fopen(path, "re");
    if (fp) {
        char comm[sizeof(entry->comm) + 1] = {0};
        if (fgets(comm, sizeof(comm), fp))
            memcpy(entry->comm, comm, strcspn(comm, "\n"));
        fclose(fp);
    }
    snprintf(path, sizeof(path), "/proc/%" PRIu32 "/status", pid);
    fp = fopen(path, "re");
    if (!fp)
        return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "NSpid:", 6) != 0)
            continue;
        char *last = strrchr(line, '\t');
        if (last)
            entry->pid = (uint32_t)strtoul(last + 1, NULL, 10);
        break;
    }
    fclose(fp);
}

static void resolve_owners(swiptermd_mirror_entry_t *entries, const uint32_t *inodes, size_t count, size_t pending) {
    DIR *proc = opendir("/proc");
    if (!proc)
        return;
    struct dirent *process;
    while (pending > 0 && (process = readdir(proc))) {
        char *end;
        uint32_t pid = (uint32_t)strtoul(process->d_name, &end, 10);
        if (*end != '\0' || pid == 0)
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%" PRIu32 "/fd", pid);
        DIR *fds = opendir(path);
        if (!fds)
            continue;
        struct dirent *fd;
        while (pending > 0 && (fd = readdir(fds))) {
            char link[32];
            ssize_t len = readlinkat(dirfd(fds), fd->d_name, link, sizeof(link) - 1);
            if (len <= 0)
                continue;
            link[len] = '\0';
            uint32_t inode;
            if (sscanf(link, "socket:[%" SCNu32 "]", &inode) != 1)
                continue;
            for (size_t i = 0; i < count; i++) {
                if (inodes[i] == inode && entries[i].pid == 0) {
                    read_owner(pid, &entries[i]);
                    pending--;
                }
            }
        }
        closedir(fds);
    }
    closedir(proc);
}

static void destroy_filter_update(void) {
    if (g_destroy_nl_fd < 0)
        return;
    struct sock_filter *code = malloc((2 + 2 * (g_listeners.count + g_pending_count)) * sizeof(*code));
    if (!code)
        return;
    size_t len = 0;
    code[len++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_H | BPF_ABS,
                                               NLMSG_HDRLEN + offsetof(struct inet_diag_msg, id.idiag_sport));
    for (size_t i = 0; i < g_listeners.count + g_pending_count; i++) {
        bool listener = i < g_listeners.count;
        uint8_t protocol = listener ? g_listeners.items[i].protocol : g_pending[i - g_listeners.count].protocol;
        if (protocol != SWIPTERMD_MIRROR_UDP)
            continue;
        uint16_t port = listener ? g_listeners.items[i].port : g_pending[i - g_listeners.count].port;
        code[len++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, port, 0, 1);
        code[len++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, UINT32_MAX);
    }
    code[len++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, 0);
    if (len > BPF_MAXINSNS) {
        code[0] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, UINT32_MAX);
        len = 1;
    }
    struct sock_fprog prog = {.len = (unsigned short)len, .filter = code};
    setsockopt(g_destroy_nl_fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog));
    free(code);
}

void sock_mirror_scan_now(void) {
    if (g_diag_nl_fd < 0)
        return;

    listener_set_t cur = {0};
    int rc = scan_sockets(AF_INET, SWIPTERMD_MIRROR_TCP, &cur);
    if (rc == 0)
        rc = scan_sockets(AF_INET6, SWIPTERMD_MIRROR_TCP, &cur);
    if (rc == 0 && g_udp_diag) {
        size_t tcp_count = cur.count;
        rc = scan_sockets(AF_INET, SWIPTERMD_MIRROR_UDP, &cur);
        if (rc == 0)
            rc = scan_sockets(AF_INET6, SWIPTERMD_MIRROR_UDP, &cur);
        if (rc == -ENOTSUP) {
            g_udp_diag = false;
            cur.count = tcp_count;
            rc = 0;
        }
    }
    if (rc < 0) {
        free(cur.items);
        return;
    }
    if (cur.count > 0) {
        qsort(cur.items, cur.count, sizeof(*cur.items), listener_cmp);
        size_t unique = 1;
        for (size_t i = 1; i < cur.count; i++) {
            if (listener_cmp(&cur.items[i], &cur.items[unique - 1]) != 0)
                cur.items[unique++] = cur.items[i];
        }
        cur.count = unique;
    }

    size_t capacity = cur.count + g_listeners.count;
    swiptermd_mirror_entry_t *entries = calloc(capacity ? capacity : 1, sizeof(*entries));
    uint32_t *inodes = calloc(capacity ? capacity : 1, sizeof(*inodes));
    if (!entries || !inodes) {
        free(entries);
        free(inodes);
        free(cur.items);
        return;
    }
    size_t diff_count = 0;
    size_t added = 0;
    for (size_t i = 0, j = 0; i < cur.count || j < g_listeners.count;) {
        int order = i == cur.count            ? 1
                    : j == g_listeners.count ? -1
                                             : listener_cmp(&cur.items[i], &g_listeners.items[j]);
        if (order == 0) {
            i++;
            j++;
            continue;
        }
        const listener_key_t *key = order < 0 ? &cur.items[i++] : &g_listeners.items[j++];
        swiptermd_mirror_entry_t *e = &entries[diff_count];
        e->family = key->family;
        e->protocol = key->protocol;
        e->action = order < 0 ? SWIPTERMD_MIRROR_ADDED : SWIPTERMD_MIRROR_REMOVED;
        e->port = key->port;
        memcpy(e->addr, key->addr, 16);
        if (order < 0) {
            inodes[diff_count] = key->inode;
            added++;
        }
        diff_count++;
    }
    if (added > 0)
        resolve_owners(entries, inodes, diff_count, added);
    free(inodes);

    if (added > 0) {
        for (size_t i = g_pending_count; i-- > 0;) {
            if (g_pending[i].port == 0)
                g_pending[i] = g_pending[--g_pending_count];
        }
    }

    free(g_listeners.items);
    g_listeners = cur;
    destroy_filter_update();

    if (diff_count > 0) {
        size_t wire_cap = 4 + diff_count * SWIPTERMD_MIRROR_ENTRY_WIRE_SIZE;
        uint8_t *wire = malloc(wire_cap);
        if (wire) {
            swiptermd_buf_w_t w = {.data = wire, .cap = wire_cap};
            swiptermd_w_u32(&w, (uint32_t)diff_count);
            for (size_t i = 0; i < diff_count; i++)
                swiptermd_mirror_entry_encode(&w, &entries[i]);
            ctrl_send_frame(SWIPTERMD_OP_MIRROR_UPDATE, 0, wire, (uint32_t)w.len);
            free(wire);
        }
    }
    free(entries);
}

static void mirror_settle(int attempt) {
    g_settle_attempt = attempt;
    struct itimerspec its = {.it_value = {.tv_nsec = (long)MIRROR_SETTLE_NS << attempt}};
    if (g_polling)
        its.it_interval.tv_nsec = MIRROR_POLL_NS;
    timerfd_settime(g_scan_timer_fd, 0, &its, NULL);
}

static void on_scan_timer(ev_node_t *node, uint32_t events) {
    (void)events;
    uint64_t expirations;
    while (read(node->fd, &expirations, sizeof(expirations)) > 0) {}
    sock_mirror_scan_now();
    if (g_pending_count > 0 && g_settle_attempt + 1 < MIRROR_SETTLE_ATTEMPTS) {
        mirror_settle(g_settle_attempt + 1);
        return;
    }
    if (g_pending_count > 0) {
        g_pending_count = 0;
        destroy_filter_update();
    }
    g_settle_attempt = -1;
}

static bool task_outside_guest(uint32_t pid, uint32_t tid) {
    char path[48];
    snprintf(path, sizeof(path), "/proc/%" PRIu32 "/task/%" PRIu32 "/ns/net", pid, tid);
    struct stat st;
    return stat(path, &st) == 0 && (st.st_dev != g_guest_net_stat.st_dev || st.st_ino != g_guest_net_stat.st_ino);
}

static bool trace_note(const struct perf_event_header *hdr, const uint8_t *rec) {
    listen_start_t start = {.protocol = SWIPTERMD_MIRROR_TCP};
    if (hdr->type == PERF_RECORD_SAMPLE && hdr->size <= TRACE_RECORD_CAP) {
        const uint8_t *raw = rec + TRACE_RAW_OFFSET;
        int32_t newstate;
        memcpy(&newstate, raw + g_trace_offsets[TRACE_NEWSTATE], sizeof(newstate));
        memcpy(&start.skaddr, raw + g_trace_offsets[TRACE_SKADDR], sizeof(start.skaddr));
        if (newstate != TCP_LISTEN) {
            for (size_t i = g_pending_count; i-- > 0;) {
                if (g_pending[i].skaddr == start.skaddr)
                    g_pending[i] = g_pending[--g_pending_count];
            }
            return true;
        }
        uint32_t pid;
        uint32_t tid;
        memcpy(&pid, rec + sizeof(*hdr), sizeof(pid));
        memcpy(&tid, rec + sizeof(*hdr) + sizeof(pid), sizeof(tid));
        if (task_outside_guest(pid, tid))
            return false;
        memcpy(&start.family, raw + g_trace_offsets[TRACE_FAMILY], sizeof(start.family));
        memcpy(&start.port, raw + g_trace_offsets[TRACE_SPORT], sizeof(start.port));
    }
    if (g_pending_count < MIRROR_PENDING_CAP)
        g_pending[g_pending_count++] = start;
    return true;
}

static void on_trace_ready(ev_node_t *node, uint32_t events) {
    (void)events;
    struct perf_event_mmap_page *meta = ((trace_cpu_t *)node->ctx)->meta;
    const uint8_t *ring = (const uint8_t *)meta + meta->data_offset;
    uint64_t mask = meta->data_size - 1;
    uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
    uint64_t tail = meta->data_tail;
    bool changed = false;
    while (tail < head) {
        struct perf_event_header hdr;
        memcpy(&hdr, ring + (tail & mask), sizeof(hdr));
        uint8_t rec[TRACE_RECORD_CAP];
        size_t len = hdr.size < sizeof(rec) ? hdr.size : sizeof(rec);
        size_t first = mask + 1 - (tail & mask);
        if (first > len)
            first = len;
        memcpy(rec, ring + (tail & mask), first);
        memcpy(rec + first, ring, len - first);
        changed |= trace_note(&hdr, rec);
        tail += hdr.size;
    }
    __atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
    if (changed && g_settle_attempt != 0)
        mirror_settle(0);
}

static uint64_t trace_load_format(void) {
    bool mounted = mount("tracefs", TRACEFS_DIR, "tracefs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0;
    FILE *fp = fopen(LISTEN_EVENT_FORMAT, "re");
    uint64_t id = 0;
    unsigned found = 0;
    if (fp) {
        char line[512];
        while (fgets(line, sizeof(line), fp) && strncmp(line, "print fmt:", 10) != 0) {
            if (sscanf(line, "ID: %" SCNu64, &id) == 1)
                continue;
            char *decl = strstr(line, "field:");
            char *end = decl ? strchr(decl, ';') : NULL;
            unsigned offset;
            unsigned size;
            if (!end || sscanf(end + 1, " offset:%u; size:%u;", &offset, &size) != 2)
                continue;
            *end = '\0';
            char *name = end;
            while (name > decl && name[-1] != ' ' && name[-1] != '*')
                name--;
            name[strcspn(name, "[")] = '\0';
            for (size_t i = 0; i < TRACE_FIELD_COUNT; i++) {
                if (strcmp(name, trace_fields[i].name) == 0 && size == trace_fields[i].size &&
                    offset + size <= TRACE_RECORD_CAP - TRACE_RAW_OFFSET) {
                    g_trace_offsets[i] = offset;
                    found |= 1U << i;
                }
            }
        }
        fclose(fp);
    }
    if (mounted)
        umount2(TRACEFS_DIR, 0);
    return found == (1U << TRACE_FIELD_COUNT) - 1 ? id : 0;
}

static bool trace_start(void) {
    uint64_t id = trace_load_format();
    cpu_set_t cpus;
    if (id == 0 || sched_getaffinity(0, sizeof(cpus), &cpus) < 0)
        return false;
    g_trace_cpus = calloc((size_t)CPU_COUNT(&cpus), sizeof(*g_trace_cpus));
    if (!g_trace_cpus)
        return false;

    size_t map_len = (size_t)(1 + TRACE_DATA_PAGES) * (size_t)sysconf(_SC_PAGESIZE);
    struct perf_event_attr attr = {
        .type = PERF_TYPE_TRACEPOINT,
        .size = sizeof(attr),
        .config = id,
        .sample_period = 1,
        .sample_type = PERF_SAMPLE_TID | PERF_SAMPLE_RAW,
        .wakeup_events = 1,
    };
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (!CPU_ISSET(cpu, &cpus))
            continue;
        trace_cpu_t *c = &g_trace_cpus[g_trace_count];
        c->fd = (int)syscall(SYS_perf_event_open, &attr, -1, cpu, -1, PERF_FLAG_FD_CLOEXEC);
        if (c->fd < 0)
            goto fail;
        g_trace_count++;
        if (ioctl(c->fd, PERF_EVENT_IOC_SET_FILTER, LISTEN_EVENT_FILTER) < 0)
            goto fail;
        void *meta = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, 0);
        if (meta == MAP_FAILED)
            goto fail;
        c->meta = meta;
        if (ev_add(&c->ev, c->fd, EPOLLIN, on_trace_ready, c) < 0)
            goto fail;
    }
    return true;

fail:
    while (g_trace_count > 0) {
        trace_cpu_t *c = &g_trace_cpus[--g_trace_count];
        ev_del(&c->ev);
        if (c->meta)
            munmap(c->meta, map_len);
        close(c->fd);
    }
    free(g_trace_cpus);
    g_trace_cpus = NULL;
    return false;
}

static void on_bind_ready(ev_node_t *node, uint32_t events) {
    (void)node;
    (void)events;
    const uint8_t *data = (const uint8_t *)g_bind_producer + sysconf(_SC_PAGESIZE);
    unsigned long consumer = *g_bind_consumer;
    bool noted = false;
    for (;;) {
        unsigned long producer = __atomic_load_n(g_bind_producer, __ATOMIC_ACQUIRE);
        if (consumer == producer)
            break;
        const uint8_t *record = data + (consumer & g_bind_mask);
        uint32_t len = __atomic_load_n((const uint32_t *)record, __ATOMIC_ACQUIRE);
        if (len & BPF_RINGBUF_BUSY_BIT)
            break;
        bind_event_t event;
        if (!(len & BPF_RINGBUF_DISCARD_BIT) && len == sizeof(event)) {
            memcpy(&event, record + BPF_RINGBUF_HDR_SZ, sizeof(event));
            if (!task_outside_guest(event.pid, event.tid) && g_pending_count < MIRROR_PENDING_CAP) {
                g_pending[g_pending_count++] = (listen_start_t){
                    .family = event.family,
                    .port = event.port,
                    .protocol = SWIPTERMD_MIRROR_UDP,
                };
                noted = true;
            }
        }
        len &= ~(BPF_RINGBUF_BUSY_BIT | BPF_RINGBUF_DISCARD_BIT);
        consumer += (BPF_RINGBUF_HDR_SZ + len + 7) & ~7UL;
        __atomic_store_n(g_bind_consumer, consumer, __ATOMIC_RELEASE);
    }
    if (!noted)
        return;
    destroy_filter_update();
    if (g_settle_attempt != 0)
        mirror_settle(0);
}

static void on_destroy_ready(ev_node_t *node, uint32_t events) {
    (void)events;
    uint8_t buf[4096];
    while (recv(node->fd, buf, sizeof(buf), 0) > 0) {}
    if (g_settle_attempt != 0)
        mirror_settle(0);
}

static bool udp_events_start(void) {
    int ring = sock_addr_bind_events();
    if (ring < 0)
        return false;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    void *consumer = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0);
    void *producer = mmap(NULL, 3 * page, PROT_READ, MAP_SHARED, ring, (off_t)page);
    g_destroy_nl_fd = guest_socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    struct sockaddr_nl groups = {
        .nl_family = AF_NETLINK,
        .nl_groups = 1U << (SKNLGRP_INET_UDP_DESTROY - 1) | 1U << (SKNLGRP_INET6_UDP_DESTROY - 1),
    };
    if (consumer != MAP_FAILED && producer != MAP_FAILED && g_destroy_nl_fd >= 0) {
        g_bind_consumer = consumer;
        g_bind_producer = producer;
        g_bind_mask = page - 1;
        destroy_filter_update();
        if (bind(g_destroy_nl_fd, (struct sockaddr *)&groups, sizeof(groups)) == 0 &&
            ev_add(&g_destroy_ev, g_destroy_nl_fd, EPOLLIN, on_destroy_ready, NULL) == 0) {
            if (ev_add(&g_bind_ev, ring, EPOLLIN, on_bind_ready, NULL) == 0)
                return true;
            ev_del(&g_destroy_ev);
        }
    }
    if (consumer != MAP_FAILED)
        munmap(consumer, page);
    if (producer != MAP_FAILED)
        munmap(producer, 3 * page);
    if (g_destroy_nl_fd >= 0)
        close(g_destroy_nl_fd);
    g_destroy_nl_fd = -1;
    return false;
}

void sock_mirror_init(void) {
    g_diag_nl_fd = guest_socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    g_scan_timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (g_diag_nl_fd < 0 || g_scan_timer_fd < 0 || fstat(network_guest_fd(), &g_guest_net_stat) < 0 ||
        ev_add(&g_scan_timer_ev, g_scan_timer_fd, EPOLLIN, on_scan_timer, NULL) < 0)
        return;
    bool tcp_events = trace_start();
    bool udp_events = udp_events_start();
    if (!tcp_events || !udp_events) {
        g_polling = true;
        struct itimerspec its = {
            .it_interval = {.tv_nsec = MIRROR_POLL_NS},
            .it_value = {.tv_nsec = MIRROR_POLL_NS},
        };
        timerfd_settime(g_scan_timer_fd, 0, &its, NULL);
    }
    sock_mirror_scan_now();
}

static void tcp_proxy_destroy(tcp_proxy_t *p) {
    ev_del(&p->vsock_ev);
    ev_del(&p->tcp_ev);
    close(p->vsock_fd);
    close(p->tcp_fd);
    free(p);
}

static void tcp_proxy_update_events(tcp_proxy_t *p) {
    if (p->connecting) {
        ev_mod(&p->vsock_ev, 0);
        ev_mod(&p->tcp_ev, EPOLLOUT);
        return;
    }
    uint32_t vev = 0;
    if (!p->vsock_eof && p->v2t_len == 0)
        vev |= EPOLLIN;
    if (p->t2v_off < p->t2v_len)
        vev |= EPOLLOUT;

    uint32_t tev = 0;
    if (!p->tcp_eof && p->t2v_len == 0)
        tev |= EPOLLIN;
    if (p->v2t_off < p->v2t_len)
        tev |= EPOLLOUT;

    ev_mod(&p->vsock_ev, vev);
    ev_mod(&p->tcp_ev, tev);
}

static bool tcp_proxy_pump(int src_fd, int dst_fd, uint8_t *buf, size_t *off, size_t *len, bool *eof) {
    for (;;) {
        while (*off < *len) {
            ssize_t w = send(dst_fd, buf + *off, *len - *off, MSG_NOSIGNAL);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                return errno == EAGAIN || errno == EWOULDBLOCK;
            }
            *off += (size_t)w;
        }
        *off = *len = 0;
        if (*eof)
            return true;
        ssize_t n = recv(src_fd, buf, MIRROR_BUF_CAP, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (n <= 0) {
            *eof = true;
            shutdown(dst_fd, SHUT_WR);
            return true;
        }
        *len = (size_t)n;
    }
}

static void on_tcp_proxy_event(ev_node_t *node, uint32_t events) {
    tcp_proxy_t *p = node->ctx;

    if (p->connecting && node == &p->tcp_ev) {
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(p->tcp_fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
            tcp_proxy_destroy(p);
            return;
        }
        p->connecting = false;
    }

    if ((events & EPOLLERR) ||
        !tcp_proxy_pump(p->vsock_fd, p->tcp_fd, p->v2t_buf, &p->v2t_off, &p->v2t_len, &p->vsock_eof) ||
        !tcp_proxy_pump(p->tcp_fd, p->vsock_fd, p->t2v_buf, &p->t2v_off, &p->t2v_len, &p->tcp_eof) ||
        (p->vsock_eof && p->tcp_eof && p->v2t_len == 0 && p->t2v_len == 0)) {
        tcp_proxy_destroy(p);
        return;
    }

    tcp_proxy_update_events(p);
}

static void udp_proxy_destroy(udp_proxy_t *p) {
    ev_del(&p->vsock_ev);
    ev_del(&p->udp_ev);
    close(p->vsock_fd);
    close(p->udp_fd);
    free(p);
}

static bool udp_proxy_flush(udp_proxy_t *p) {
    while (p->u2v_off < p->u2v_len) {
        ssize_t w = send(p->vsock_fd, p->u2v_buf + p->u2v_off, p->u2v_len - p->u2v_off, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
        p->u2v_off += (size_t)w;
    }
    p->u2v_off = p->u2v_len = 0;
    return true;
}

static bool udp_proxy_upload(udp_proxy_t *p) {
    for (;;) {
        ssize_t n = recv(p->vsock_fd, p->v2u_buf + p->v2u_len, sizeof(p->v2u_buf) - p->v2u_len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (n <= 0)
            return false;
        p->v2u_len += (size_t)n;
        size_t off = 0;
        while (p->v2u_len - off >= UDP_FRAME_HEADER) {
            size_t len = swiptermd_get_be16(p->v2u_buf + off);
            if (p->v2u_len - off < UDP_FRAME_HEADER + len)
                break;
            (void)send(p->udp_fd, p->v2u_buf + off + UDP_FRAME_HEADER, len, MSG_NOSIGNAL);
            off += UDP_FRAME_HEADER + len;
        }
        p->v2u_len -= off;
        memmove(p->v2u_buf, p->v2u_buf + off, p->v2u_len);
    }
}

static bool udp_proxy_download(udp_proxy_t *p) {
    while (p->u2v_len == 0) {
        ssize_t n = recv(p->udp_fd, p->u2v_buf + UDP_FRAME_HEADER, sizeof(p->u2v_buf) - UDP_FRAME_HEADER, 0);
        if (n < 0 && (errno == EINTR || errno == ECONNREFUSED))
            continue;
        if (n < 0)
            return errno == EAGAIN || errno == EWOULDBLOCK;
        swiptermd_put_be16(p->u2v_buf, (uint16_t)n);
        p->u2v_len = UDP_FRAME_HEADER + (size_t)n;
        if (!udp_proxy_flush(p))
            return false;
    }
    return true;
}

static void on_udp_proxy_event(ev_node_t *node, uint32_t events) {
    (void)events;
    udp_proxy_t *p = node->ctx;
    if ((node == &p->vsock_ev && (!udp_proxy_flush(p) || !udp_proxy_upload(p))) || !udp_proxy_download(p)) {
        udp_proxy_destroy(p);
        return;
    }
    ev_mod(&p->vsock_ev, p->u2v_len > 0 ? EPOLLIN | EPOLLOUT : EPOLLIN);
    ev_mod(&p->udp_ev, p->u2v_len > 0 ? 0 : EPOLLIN);
}

void sock_mirror_handle_incoming(int vsock_fd, uint32_t role, uint32_t resource_id) {
    uint8_t family;
    uint16_t port;
    swiptermd_mirror_unpack_resource_id(resource_id, &family, &port);
    if (port == 0) {
        close(vsock_fd);
        return;
    }
    bool udp = role == SWIPTERMD_STREAM_UDP_MIRROR;

    mirror_addr_t addr;
    memset(&addr, 0, sizeof(addr));
    socklen_t addr_len;
    if (family == SWIPTERMD_MIRROR_AF_INET6) {
        addr.in6.sin6_family = AF_INET6;
        addr.in6.sin6_port = htons(port);
        addr.in6.sin6_addr = in6addr_loopback;
        addr_len = sizeof(addr.in6);
    } else {
        addr.in.sin_family = AF_INET;
        addr.in.sin_port = htons(port);
        addr.in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr_len = sizeof(addr.in);
    }

    int tfd = guest_socket(addr.sa.sa_family, (udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (tfd < 0) {
        close(vsock_fd);
        return;
    }
    int r = connect(tfd, &addr.sa, addr_len);
    if (r < 0 && errno != EINPROGRESS) {
        close(tfd);
        close(vsock_fd);
        return;
    }

    if (udp) {
        udp_proxy_t *u = calloc(1, sizeof(*u));
        if (!u) {
            close(tfd);
            close(vsock_fd);
            return;
        }
        u->vsock_fd = vsock_fd;
        u->udp_fd = tfd;
        if (ev_add(&u->vsock_ev, vsock_fd, EPOLLIN, on_udp_proxy_event, u) < 0 ||
            ev_add(&u->udp_ev, tfd, EPOLLIN, on_udp_proxy_event, u) < 0)
            udp_proxy_destroy(u);
        return;
    }

    stream_proxy_start(vsock_fd, tfd, r < 0);
}

void stream_proxy_start(int vsock_fd, int tcp_fd, bool connecting) {
    tcp_proxy_t *p = calloc(1, sizeof(*p));
    if (!p) {
        close(tcp_fd);
        close(vsock_fd);
        return;
    }
    p->vsock_fd = vsock_fd;
    p->tcp_fd = tcp_fd;
    p->connecting = connecting;

    if (ev_add(&p->vsock_ev, vsock_fd, connecting ? 0 : EPOLLIN, on_tcp_proxy_event, p) < 0 ||
        ev_add(&p->tcp_ev, tcp_fd, connecting ? EPOLLOUT : EPOLLIN, on_tcp_proxy_event, p) < 0)
        tcp_proxy_destroy(p);
}
