typedef unsigned char __u8;
typedef unsigned short __u16;
typedef unsigned int __u32;
typedef unsigned long long __u64;

enum {
    AF_INET = 2,
    AF_INET6 = 10,
    SOCK_STREAM = 1,
    SOCK_DGRAM = 2,
    IPPROTO_UDP = 17,
    BPF_FUNC_map_lookup_elem = 1,
    BPF_FUNC_map_update_elem = 2,
    BPF_FUNC_get_current_pid_tgid = 14,
    BPF_FUNC_get_socket_cookie = 46,
    BPF_FUNC_sk_lookup_tcp = 84,
    BPF_FUNC_sk_lookup_udp = 85,
    BPF_FUNC_sk_release = 86,
    BPF_FUNC_ringbuf_output = 130,
};

#define BPF_F_CURRENT_NETNS (-1L)
#define LOOPBACK4 __builtin_bswap32(0x7f000001U)
#define GATEWAY4 __builtin_bswap32(0x64735c01U)
#define MAPPED4 __builtin_bswap32(0x0000ffffU)
#define GATEWAY6_0 __builtin_bswap32(0xfd537769U)
#define GATEWAY6_1 __builtin_bswap32(0x70740000U)
#define LOW6_1 __builtin_bswap32(1U)

struct bpf_sock {
    __u32 bound_dev_if;
    __u32 family;
    __u32 type;
    __u32 protocol;
    __u32 mark;
    __u32 priority;
    __u32 src_ip4;
    __u32 src_ip6[4];
    __u32 src_port;
};

struct bpf_sock_addr {
    __u32 user_family;
    __u32 user_ip4;
    __u32 user_ip6[4];
    __u32 user_port;
    __u32 family;
    __u32 type;
    __u32 protocol;
    __u32 msg_src_ip4;
    __u32 msg_src_ip6[4];
    struct bpf_sock *sk;
};

struct bpf_sock_tuple {
    union {
        struct {
            __u32 saddr;
            __u32 daddr;
            __u16 sport;
            __u16 dport;
        } ipv4;
        struct {
            __u32 saddr[4];
            __u32 daddr[4];
            __u16 sport;
            __u16 dport;
        } ipv6;
    };
};

struct redirect_key {
    __u64 cookie;
    __u32 port;
    __u32 family;
};

struct bind_event {
    __u32 pid;
    __u32 tid;
    __u16 family;
    __u16 port;
};

__attribute__((section("maps"), used)) char redirects;
__attribute__((section("maps"), used)) char binds;

static void *(*const bpf_map_lookup_elem)(void *map, const void *key) = (void *)BPF_FUNC_map_lookup_elem;
static long (*const bpf_map_update_elem)(void *map, const void *key, const void *value, __u64 flags) =
    (void *)BPF_FUNC_map_update_elem;
static __u64 (*const bpf_get_current_pid_tgid)(void) = (void *)BPF_FUNC_get_current_pid_tgid;
static __u64 (*const bpf_get_socket_cookie)(void *ctx) = (void *)BPF_FUNC_get_socket_cookie;
static struct bpf_sock *(*const bpf_sk_lookup_tcp)(
    void *ctx, struct bpf_sock_tuple *tuple, __u32 tuple_size, __u64 netns, __u64 flags) =
    (void *)BPF_FUNC_sk_lookup_tcp;
static struct bpf_sock *(*const bpf_sk_lookup_udp)(
    void *ctx, struct bpf_sock_tuple *tuple, __u32 tuple_size, __u64 netns, __u64 flags) =
    (void *)BPF_FUNC_sk_lookup_udp;
static long (*const bpf_sk_release)(void *sock) = (void *)BPF_FUNC_sk_release;
static long (*const bpf_ringbuf_output)(void *ringbuf, void *data, __u64 size, __u64 flags) =
    (void *)BPF_FUNC_ringbuf_output;

static __attribute__((always_inline)) int has_ipv4_listener(struct bpf_sock_addr *ctx, __u32 daddr, __u16 dport) {
    struct bpf_sock_tuple tuple = {};
    tuple.ipv4.daddr = daddr;
    tuple.ipv4.dport = dport;
    struct bpf_sock *sk = bpf_sk_lookup_tcp(ctx, &tuple, sizeof(tuple.ipv4), BPF_F_CURRENT_NETNS, 0);
    if (sk) {
        bpf_sk_release(sk);
        return 1;
    }
    __builtin_memset(&tuple, 0, sizeof(tuple));
    tuple.ipv6.daddr[2] = MAPPED4;
    tuple.ipv6.daddr[3] = daddr;
    tuple.ipv6.dport = dport;
    sk = bpf_sk_lookup_tcp(ctx, &tuple, sizeof(tuple.ipv6), BPF_F_CURRENT_NETNS, 0);
    if (sk) {
        bpf_sk_release(sk);
        return 1;
    }
    return 0;
}

__attribute__((section("connect4"), used)) int swipterm_connect4(struct bpf_sock_addr *ctx) {
    if (ctx->type != SOCK_STREAM || ctx->user_ip4 != LOOPBACK4)
        return 1;
    if (has_ipv4_listener(ctx, ctx->user_ip4, (__u16)ctx->user_port))
        return 1;
    ctx->user_ip4 = GATEWAY4;
    return 1;
}

__attribute__((section("connect6"), used)) int swipterm_connect6(struct bpf_sock_addr *ctx) {
    if (ctx->type != SOCK_STREAM)
        return 1;
    __u32 w0 = ctx->user_ip6[0];
    __u32 w1 = ctx->user_ip6[1];
    __u32 w2 = ctx->user_ip6[2];
    __u32 w3 = ctx->user_ip6[3];
    if (w0 == 0 && w1 == 0 && w2 == 0 && w3 == LOW6_1) {
        struct bpf_sock_tuple tuple = {};
        tuple.ipv6.daddr[3] = w3;
        tuple.ipv6.dport = (__u16)ctx->user_port;
        struct bpf_sock *sk = bpf_sk_lookup_tcp(ctx, &tuple, sizeof(tuple.ipv6), BPF_F_CURRENT_NETNS, 0);
        if (sk) {
            bpf_sk_release(sk);
            return 1;
        }
        *(volatile __u32 *)&ctx->user_ip6[0] = GATEWAY6_0;
        *(volatile __u32 *)&ctx->user_ip6[1] = GATEWAY6_1;
        *(volatile __u32 *)&ctx->user_ip6[2] = 0;
        *(volatile __u32 *)&ctx->user_ip6[3] = LOW6_1;
        return 1;
    }
    if (w0 == 0 && w1 == 0 && w2 == MAPPED4 && w3 == LOOPBACK4) {
        if (has_ipv4_listener(ctx, w3, (__u16)ctx->user_port))
            return 1;
        *(volatile __u32 *)&ctx->user_ip6[3] = GATEWAY4;
    }
    return 1;
}

static __attribute__((always_inline)) int udp_redirect(struct bpf_sock_addr *ctx, struct bpf_sock_tuple *tuple,
                                                       __u32 tuple_size, __u32 family) {
    struct bpf_sock *sk = bpf_sk_lookup_udp(ctx, tuple, tuple_size, BPF_F_CURRENT_NETNS, 0);
    if (sk) {
        bpf_sk_release(sk);
        return 0;
    }
    struct redirect_key key = {};
    key.cookie = bpf_get_socket_cookie(ctx);
    key.port = ctx->user_port;
    key.family = family;
    __u32 value = 1;
    return bpf_map_update_elem(&redirects, &key, &value, 0) == 0;
}

static __attribute__((always_inline)) int udp_redirected(struct bpf_sock_addr *ctx, __u32 family) {
    struct redirect_key key = {};
    key.cookie = bpf_get_socket_cookie(ctx);
    key.port = ctx->user_port;
    key.family = family;
    return bpf_map_lookup_elem(&redirects, &key) != 0;
}

static __attribute__((always_inline)) int udp_send4(struct bpf_sock_addr *ctx) {
    if (ctx->protocol != IPPROTO_UDP || ctx->user_ip4 != LOOPBACK4)
        return 1;
    struct bpf_sock *sk = ctx->sk;
    if (!sk)
        return 1;
    struct bpf_sock_tuple tuple = {};
    tuple.ipv4.saddr = sk->src_ip4 ?: LOOPBACK4;
    tuple.ipv4.sport = __builtin_bswap16((__u16)sk->src_port);
    tuple.ipv4.daddr = LOOPBACK4;
    tuple.ipv4.dport = (__u16)ctx->user_port;
    if (udp_redirect(ctx, &tuple, sizeof(tuple.ipv4), AF_INET))
        ctx->user_ip4 = GATEWAY4;
    return 1;
}

static __attribute__((always_inline)) int udp_send6(struct bpf_sock_addr *ctx) {
    if (ctx->protocol != IPPROTO_UDP)
        return 1;
    struct bpf_sock *sk = ctx->sk;
    if (!sk)
        return 1;
    __u32 w0 = ctx->user_ip6[0];
    __u32 w1 = ctx->user_ip6[1];
    __u32 w2 = ctx->user_ip6[2];
    __u32 w3 = ctx->user_ip6[3];
    __u16 sport = __builtin_bswap16((__u16)sk->src_port);
    struct bpf_sock_tuple tuple = {};
    if (w0 == 0 && w1 == 0 && w2 == 0 && w3 == LOW6_1) {
        tuple.ipv6.saddr[0] = sk->src_ip6[0];
        tuple.ipv6.saddr[1] = sk->src_ip6[1];
        tuple.ipv6.saddr[2] = sk->src_ip6[2];
        tuple.ipv6.saddr[3] = sk->src_ip6[3];
        if ((tuple.ipv6.saddr[0] | tuple.ipv6.saddr[1] | tuple.ipv6.saddr[2] | tuple.ipv6.saddr[3]) == 0)
            tuple.ipv6.saddr[3] = LOW6_1;
        tuple.ipv6.sport = sport;
        tuple.ipv6.daddr[3] = w3;
        tuple.ipv6.dport = (__u16)ctx->user_port;
        if (udp_redirect(ctx, &tuple, sizeof(tuple.ipv6), AF_INET6)) {
            *(volatile __u32 *)&ctx->user_ip6[0] = GATEWAY6_0;
            *(volatile __u32 *)&ctx->user_ip6[1] = GATEWAY6_1;
            *(volatile __u32 *)&ctx->user_ip6[2] = 0;
            *(volatile __u32 *)&ctx->user_ip6[3] = LOW6_1;
        }
        return 1;
    }
    if (w0 == 0 && w1 == 0 && w2 == MAPPED4 && w3 == LOOPBACK4) {
        tuple.ipv4.saddr = sk->src_ip4 ?: LOOPBACK4;
        tuple.ipv4.sport = sport;
        tuple.ipv4.daddr = w3;
        tuple.ipv4.dport = (__u16)ctx->user_port;
        if (udp_redirect(ctx, &tuple, sizeof(tuple.ipv4), AF_INET))
            *(volatile __u32 *)&ctx->user_ip6[3] = GATEWAY4;
    }
    return 1;
}

__attribute__((section("udp_connect4"), used)) int swipterm_udp_connect4(struct bpf_sock_addr *ctx) {
    return udp_send4(ctx);
}

__attribute__((section("udp_sendmsg4"), used)) int swipterm_udp_sendmsg4(struct bpf_sock_addr *ctx) {
    return udp_send4(ctx);
}

__attribute__((section("udp_recvmsg4"), used)) int swipterm_udp_recvmsg4(struct bpf_sock_addr *ctx) {
    if (ctx->user_ip4 == GATEWAY4 && udp_redirected(ctx, AF_INET))
        ctx->user_ip4 = LOOPBACK4;
    return 1;
}

__attribute__((section("udp_connect6"), used)) int swipterm_udp_connect6(struct bpf_sock_addr *ctx) {
    return udp_send6(ctx);
}

__attribute__((section("udp_sendmsg6"), used)) int swipterm_udp_sendmsg6(struct bpf_sock_addr *ctx) {
    return udp_send6(ctx);
}

__attribute__((section("udp_recvmsg6"), used)) int swipterm_udp_recvmsg6(struct bpf_sock_addr *ctx) {
    __u32 w0 = ctx->user_ip6[0];
    __u32 w1 = ctx->user_ip6[1];
    __u32 w2 = ctx->user_ip6[2];
    __u32 w3 = ctx->user_ip6[3];
    if (w0 == GATEWAY6_0 && w1 == GATEWAY6_1 && w2 == 0 && w3 == LOW6_1) {
        if (udp_redirected(ctx, AF_INET6)) {
            *(volatile __u32 *)&ctx->user_ip6[0] = 0;
            *(volatile __u32 *)&ctx->user_ip6[1] = 0;
        }
        return 1;
    }
    if (w0 == 0 && w1 == 0 && w2 == MAPPED4 && w3 == GATEWAY4 && udp_redirected(ctx, AF_INET))
        *(volatile __u32 *)&ctx->user_ip6[3] = LOOPBACK4;
    return 1;
}

static __attribute__((always_inline)) int udp_bind(struct bpf_sock_addr *ctx, __u16 family) {
    __u16 port = (__u16)ctx->user_port;
    if (ctx->protocol != IPPROTO_UDP || port == 0)
        return 1;
    __u64 task = bpf_get_current_pid_tgid();
    struct bind_event event = {};
    event.pid = (__u32)(task >> 32);
    event.tid = (__u32)task;
    event.family = family;
    event.port = __builtin_bswap16(port);
    bpf_ringbuf_output(&binds, &event, sizeof(event), 0);
    return 1;
}

__attribute__((section("udp_bind4"), used)) int swipterm_udp_bind4(struct bpf_sock_addr *ctx) {
    return udp_bind(ctx, AF_INET);
}

__attribute__((section("udp_bind6"), used)) int swipterm_udp_bind6(struct bpf_sock_addr *ctx) {
    return udp_bind(ctx, AF_INET6);
}
