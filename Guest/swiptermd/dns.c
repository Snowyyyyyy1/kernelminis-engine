#include "swiptermd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/vm_sockets.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    DNS_PORT = 53,
    DNS_FRAME_HEADER = 2,
    DNS_QUERIES_MAX = 256,
};

typedef struct dns_listener {
    int fd;
    bool udp;
    ev_node_t ev;
} dns_listener_t;

typedef struct dns_query {
    int server_fd;
    int vsock_fd;
    ev_node_t ev;
    struct sockaddr_storage client;
    socklen_t client_len;
    uint8_t header[DNS_FRAME_HEADER];
    size_t received;
    uint8_t *response;
} dns_query_t;

static dns_listener_t g_dns_listeners[4];
static size_t g_dns_queries;

static int dns_connect_host(uint32_t port) {
    int fd = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_vm addr = {.svm_family = AF_VSOCK, .svm_cid = SWIPTERMD_HOST_CID, .svm_port = port};
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void dns_query_destroy(dns_query_t *q) {
    ev_del(&q->ev);
    close(q->vsock_fd);
    free(q->response);
    free(q);
    g_dns_queries--;
}

static void on_dns_query_event(ev_node_t *node, uint32_t events) {
    (void)events;
    dns_query_t *q = node->ctx;
    for (;;) {
        size_t length = swiptermd_get_be16(q->header);
        uint8_t *dst;
        size_t want;
        if (q->received < DNS_FRAME_HEADER) {
            dst = q->header + q->received;
            want = DNS_FRAME_HEADER - q->received;
        } else {
            if (!q->response && !(q->response = malloc(length ? length : 1)))
                break;
            dst = q->response + q->received - DNS_FRAME_HEADER;
            want = DNS_FRAME_HEADER + length - q->received;
            if (want == 0) {
                (void)sendto(q->server_fd, q->response, length, MSG_NOSIGNAL, (struct sockaddr *)&q->client,
                             q->client_len);
                break;
            }
        }
        ssize_t n = recv(q->vsock_fd, dst, want, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n <= 0)
            break;
        q->received += (size_t)n;
    }
    dns_query_destroy(q);
}

static void dns_forward_udp(dns_listener_t *l) {
    static uint8_t frame[DNS_FRAME_HEADER + 65535];
    for (;;) {
        struct sockaddr_storage client;
        socklen_t client_len = sizeof(client);
        ssize_t n = recvfrom(l->fd, frame + DNS_FRAME_HEADER, sizeof(frame) - DNS_FRAME_HEADER, 0,
                             (struct sockaddr *)&client, &client_len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return;
        if (g_dns_queries >= DNS_QUERIES_MAX)
            continue;
        int vsock_fd = dns_connect_host(SWIPTERMD_DNS_UDP_PORT);
        if (vsock_fd < 0)
            continue;
        swiptermd_put_be16(frame, (uint16_t)n);
        dns_query_t *q = calloc(1, sizeof(*q));
        if (!q || send(vsock_fd, frame, DNS_FRAME_HEADER + (size_t)n, MSG_NOSIGNAL) != DNS_FRAME_HEADER + n ||
            set_nonblock(vsock_fd, true) < 0) {
            free(q);
            close(vsock_fd);
            continue;
        }
        q->server_fd = l->fd;
        q->vsock_fd = vsock_fd;
        q->client = client;
        q->client_len = client_len;
        g_dns_queries++;
        if (ev_add(&q->ev, vsock_fd, EPOLLIN, on_dns_query_event, q) < 0)
            dns_query_destroy(q);
    }
}

static void dns_accept_tcp(dns_listener_t *l) {
    for (;;) {
        int client = accept4(l->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client < 0 && (errno == EINTR || errno == ECONNABORTED))
            continue;
        if (client < 0)
            return;
        int vsock_fd = dns_connect_host(SWIPTERMD_DNS_TCP_PORT);
        if (vsock_fd < 0 || set_nonblock(vsock_fd, true) < 0) {
            if (vsock_fd >= 0)
                close(vsock_fd);
            close(client);
            continue;
        }
        stream_proxy_start(vsock_fd, client, false);
    }
}

static void on_dns_listener_event(ev_node_t *node, uint32_t events) {
    (void)events;
    dns_listener_t *l = node->ctx;
    if (l->udp)
        dns_forward_udp(l);
    else
        dns_accept_tcp(l);
}

static int dns_listen(int family, const char *address, bool udp) {
    int fd = guest_socket(family, (udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return fd;
    union {
        struct sockaddr sa;
        struct sockaddr_in in;
        struct sockaddr_in6 in6;
    } addr;
    memset(&addr, 0, sizeof(addr));
    socklen_t addr_len;
    if (family == AF_INET6) {
        addr.in6.sin6_family = AF_INET6;
        addr.in6.sin6_port = htons(DNS_PORT);
        inet_pton(AF_INET6, address, &addr.in6.sin6_addr);
        addr_len = sizeof(addr.in6);
    } else {
        addr.in.sin_family = AF_INET;
        addr.in.sin_port = htons(DNS_PORT);
        inet_pton(AF_INET, address, &addr.in.sin_addr);
        addr_len = sizeof(addr.in);
    }
    int on = 1;
    if (setsockopt(fd, SOL_IP, IP_FREEBIND, &on, sizeof(on)) < 0 ||
        (!udp && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) ||
        bind(fd, &addr.sa, addr_len) < 0 || (!udp && listen(fd, SOMAXCONN) < 0)) {
        int rc = -errno;
        close(fd);
        return rc;
    }
    return fd;
}

void dns_init(void) {
    static const struct {
        int family;
        const char *address;
        bool udp;
    } specs[] = {
        {AF_INET, GUEST_IPV4_ADDR, true},
        {AF_INET, GUEST_IPV4_ADDR, false},
        {AF_INET6, GUEST_IPV6_ADDR, true},
        {AF_INET6, GUEST_IPV6_ADDR, false},
    };
    for (size_t i = 0; i < sizeof(specs) / sizeof(specs[0]); i++) {
        int fd = dns_listen(specs[i].family, specs[i].address, specs[i].udp);
        if (fd < 0) {
            boot_err_log("listen for DNS", fd);
            continue;
        }
        dns_listener_t *l = &g_dns_listeners[i];
        l->fd = fd;
        l->udp = specs[i].udp;
        if (ev_add(&l->ev, fd, EPOLLIN, on_dns_listener_event, l) < 0)
            close(fd);
    }
}
