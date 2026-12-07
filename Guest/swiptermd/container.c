#include "swiptermd.h"
#include "sock_addr_bpf.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/bpf.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <unistd.h>

#define CGROUP_ROOT "/sys/fs/cgroup"
#define CGROUP_HOST CGROUP_ROOT "/host"
#define CGROUP_MACHINE CGROUP_ROOT "/machine"
#define CGROUP_DISKS CGROUP_ROOT "/disks"
#define CGROUP_PLAIN_SESSIONS CGROUP_MACHINE "/swipterm-sessions"
#define SESSIONS_UNIT "swipterm-sessions.service"
#define SYSTEMD_CONTROL GUEST_ROOT "/run/systemd/system.control"
#define KERNEL_MODULES "/swipterm/lib/modules"
#define STRINGIFY_VALUE(value) #value
#define STRINGIFY(value) STRINGIFY_VALUE(value)

static const unsigned long api_mount_flags = MS_NOSUID | MS_NODEV | MS_NOEXEC;

static int g_device_map = -1;
static int g_sessions_dir = -1;
static char g_sessions_group[PATH_MAX];
static int g_bind_events = -1;
static char g_modules_target[PATH_MAX];
static bool g_modules_base_created;
static bool g_modules_target_created;

typedef struct device_key {
    uint32_t type;
    uint32_t major_number;
    uint32_t minor_number;
} device_key_t;

enum {
    DEVICE_ANY_MINOR = UINT32_MAX,
    PTS_MAJOR_FIRST = 136,
    PTS_MAJOR_LAST = 143,
    LOOP_MAJOR = 7,
    LOOP_NODE_COUNT = 8,
};

static const device_key_t default_devices[] = {
    {BPF_DEVCG_DEV_CHAR, 1, 3}, {BPF_DEVCG_DEV_CHAR, 1, 5}, {BPF_DEVCG_DEV_CHAR, 1, 7},
    {BPF_DEVCG_DEV_CHAR, 1, 8}, {BPF_DEVCG_DEV_CHAR, 1, 9},
    {BPF_DEVCG_DEV_CHAR, 5, 0}, {BPF_DEVCG_DEV_CHAR, 5, 1}, {BPF_DEVCG_DEV_CHAR, 5, 2},
    {BPF_DEVCG_DEV_CHAR, 10, 200}, {BPF_DEVCG_DEV_CHAR, 10, 229}, {BPF_DEVCG_DEV_CHAR, 10, 203},
    {BPF_DEVCG_DEV_CHAR, 10, 232}, {BPF_DEVCG_DEV_CHAR, 10, 235}, {BPF_DEVCG_DEV_CHAR, 10, 237},
    {BPF_DEVCG_DEV_CHAR, 0, 0},
    {BPF_DEVCG_DEV_BLOCK, LOOP_MAJOR, DEVICE_ANY_MINOR},
};

static int device_allow(const device_key_t *key) {
    uint32_t allowed = 1;
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)g_device_map;
    attr.key = (uint64_t)(uintptr_t)key;
    attr.value = (uint64_t)(uintptr_t)&allowed;
    attr.flags = BPF_ANY;
    return syscall(SYS_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof(attr)) < 0 ? -errno : 0;
}

int device_permit(unsigned major_number, unsigned minor_number) {
    device_key_t key = {BPF_DEVCG_DEV_CHAR, major_number, minor_number};
    return device_allow(&key);
}

void device_revoke(unsigned major_number, unsigned minor_number) {
    device_key_t key = {BPF_DEVCG_DEV_CHAR, major_number, minor_number};
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)g_device_map;
    attr.key = (uint64_t)(uintptr_t)&key;
    (void)syscall(SYS_bpf, BPF_MAP_DELETE_ELEM, &attr, sizeof(attr));
}

#define BPF_INSN(code_, dst_, src_, off_, imm_) \
    ((struct bpf_insn){.code = (code_), .dst_reg = (dst_), .src_reg = (src_), .off = (off_), .imm = (imm_)})
#define BPF_LOAD_CTX(dst, offset) BPF_INSN(BPF_LDX | BPF_MEM | BPF_W, dst, BPF_REG_1, offset, 0)
#define BPF_RETURN(value) BPF_INSN(BPF_ALU64 | BPF_MOV | BPF_K, BPF_REG_0, 0, 0, value), \
    BPF_INSN(BPF_JMP | BPF_EXIT, 0, 0, 0, 0)
#define BPF_LOOKUP_KEY(map_fd)                                                     \
    BPF_INSN(BPF_LD | BPF_DW | BPF_IMM, BPF_REG_1, BPF_PSEUDO_MAP_FD, 0, map_fd), \
    BPF_INSN(0, 0, 0, 0, 0),                                                       \
    BPF_INSN(BPF_ALU64 | BPF_MOV | BPF_X, BPF_REG_2, BPF_REG_10, 0, 0),           \
    BPF_INSN(BPF_ALU64 | BPF_ADD | BPF_K, BPF_REG_2, 0, 0, -12),                  \
    BPF_INSN(BPF_JMP | BPF_CALL, 0, 0, 0, BPF_FUNC_map_lookup_elem)

static int device_policy_attach(void) {
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_type = BPF_MAP_TYPE_HASH;
    attr.key_size = sizeof(device_key_t);
    attr.value_size = sizeof(uint32_t);
    attr.max_entries = 1024;
    g_device_map = (int)syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
    if (g_device_map < 0)
        return -errno;
    (void)fcntl(g_device_map, F_SETFD, FD_CLOEXEC);
    for (size_t i = 0; i < sizeof(default_devices) / sizeof(default_devices[0]); i++) {
        int rc = device_allow(&default_devices[i]);
        if (rc < 0)
            return rc;
    }
    for (unsigned major_number = PTS_MAJOR_FIRST; major_number <= PTS_MAJOR_LAST; major_number++) {
        int rc = device_permit(major_number, DEVICE_ANY_MINOR);
        if (rc < 0)
            return rc;
    }

    const struct bpf_insn program[] = {
        BPF_LOAD_CTX(BPF_REG_2, 0),
        BPF_INSN(BPF_ALU | BPF_AND | BPF_K, BPF_REG_2, 0, 0, 0xFFFF),
        BPF_LOAD_CTX(BPF_REG_3, 4),
        BPF_LOAD_CTX(BPF_REG_4, 8),
        BPF_INSN(BPF_STX | BPF_MEM | BPF_W, BPF_REG_10, BPF_REG_2, -12, 0),
        BPF_INSN(BPF_STX | BPF_MEM | BPF_W, BPF_REG_10, BPF_REG_3, -8, 0),
        BPF_INSN(BPF_STX | BPF_MEM | BPF_W, BPF_REG_10, BPF_REG_4, -4, 0),
        BPF_LOOKUP_KEY(g_device_map),
        BPF_INSN(BPF_JMP | BPF_JEQ | BPF_K, BPF_REG_0, 0, 2, 0),
        BPF_RETURN(1),
        BPF_INSN(BPF_ST | BPF_MEM | BPF_W, BPF_REG_10, 0, -4, (int32_t)DEVICE_ANY_MINOR),
        BPF_LOOKUP_KEY(g_device_map),
        BPF_INSN(BPF_JMP | BPF_JEQ | BPF_K, BPF_REG_0, 0, 2, 0),
        BPF_RETURN(1),
        BPF_RETURN(0),
    };
    static const char license[] = "GPL";
    memset(&attr, 0, sizeof(attr));
    attr.prog_type = BPF_PROG_TYPE_CGROUP_DEVICE;
    attr.expected_attach_type = BPF_CGROUP_DEVICE;
    attr.insns = (uint64_t)(uintptr_t)program;
    attr.insn_cnt = sizeof(program) / sizeof(program[0]);
    attr.license = (uint64_t)(uintptr_t)license;
    int prog = (int)syscall(SYS_bpf, BPF_PROG_LOAD, &attr, sizeof(attr));
    if (prog < 0)
        return -errno;
    static const char *const groups[] = {CGROUP_MACHINE, CGROUP_DISKS};
    int rc = 0;
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]) && rc == 0; i++) {
        int cgroup = open(groups[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cgroup < 0) {
            rc = -errno;
            break;
        }
        memset(&attr, 0, sizeof(attr));
        attr.target_fd = (uint32_t)cgroup;
        attr.attach_bpf_fd = (uint32_t)prog;
        attr.attach_type = BPF_CGROUP_DEVICE;
        attr.attach_flags = BPF_F_ALLOW_MULTI;
        rc = syscall(SYS_bpf, BPF_PROG_ATTACH, &attr, sizeof(attr)) < 0 ? -errno : 0;
        close(cgroup);
    }
    close(prog);
    return rc;
}

void cgroup_enable_controllers(int dir_fd) {
    int fd = openat(dir_fd, "cgroup.controllers", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    char controllers[512];
    ssize_t n = read(fd, controllers, sizeof(controllers) - 1);
    close(fd);
    if (n <= 0)
        return;
    controllers[n] = '\0';
    char *save = NULL;
    for (char *name = strtok_r(controllers, " \n", &save); name; name = strtok_r(NULL, " \n", &save)) {
        char request[64];
        if (snprintf(request, sizeof(request), "+%s", name) < (int)sizeof(request))
            (void)write_file(dir_fd, "cgroup.subtree_control", request, 0, 0);
    }
}

bool cgroup_membership(const char *proc_cgroup, char *group, size_t cap) {
    int fd = open(proc_cgroup, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char membership[PATH_MAX];
    ssize_t n = read(fd, membership, sizeof(membership) - 1);
    close(fd);
    if (n <= 0)
        return false;
    membership[n] = '\0';
    char *line = strstr(membership, "0::");
    if (!line || (line != membership && line[-1] != '\n'))
        return false;
    line += 3;
    line[strcspn(line, "\n")] = '\0';
    return snprintf(group, cap, "%s", line) < (int)cap;
}

static int bpf_map_create(uint32_t type, uint32_t key_size, uint32_t value_size, uint32_t max_entries) {
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_type = type;
    attr.key_size = key_size;
    attr.value_size = value_size;
    attr.max_entries = max_entries;
    int fd = (int)syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
    if (fd >= 0)
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

static bool sock_addr_attach(int cgroup, const int *maps, const uint64_t *prog, size_t size, uint32_t attach_type) {
    static const char license[] = "GPL";
    struct bpf_insn insns[size / sizeof(struct bpf_insn)];
    memcpy(insns, prog, size);
    size_t count = size / sizeof(insns[0]);
    for (size_t i = 0; i < count; i++) {
        if (insns[i].code != (BPF_LD | BPF_IMM | BPF_DW))
            continue;
        if (insns[i].src_reg == BPF_PSEUDO_MAP_FD)
            insns[i].imm = maps[insns[i].imm];
        i++;
    }
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.prog_type = BPF_PROG_TYPE_CGROUP_SOCK_ADDR;
    attr.expected_attach_type = attach_type;
    attr.insns = (uint64_t)(uintptr_t)insns;
    attr.insn_cnt = (uint32_t)count;
    attr.license = (uint64_t)(uintptr_t)license;
    int prog_fd = (int)syscall(SYS_bpf, BPF_PROG_LOAD, &attr, sizeof(attr));
    if (prog_fd < 0)
        return false;
    memset(&attr, 0, sizeof(attr));
    attr.target_fd = (uint32_t)cgroup;
    attr.attach_bpf_fd = (uint32_t)prog_fd;
    attr.attach_type = attach_type;
    attr.attach_flags = BPF_F_ALLOW_MULTI;
    bool attached = syscall(SYS_bpf, BPF_PROG_ATTACH, &attr, sizeof(attr)) == 0;
    close(prog_fd);
    return attached;
}

#define SOCK_ADDR_ATTACH(name, attach_type) sock_addr_attach(cgroup, maps, name##_prog, sizeof(name##_prog), attach_type)

static void sock_addr_policy_attach(void) {
    int cgroup = open(CGROUP_MACHINE, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cgroup < 0)
        return;
    int maps[SOCK_ADDR_MAP_COUNT] = {
        [SOCK_ADDR_MAP_REDIRECTS] =
            bpf_map_create(BPF_MAP_TYPE_LRU_HASH, sizeof(uint64_t) + 2 * sizeof(uint32_t), sizeof(uint32_t), 4096),
        [SOCK_ADDR_MAP_BINDS] = bpf_map_create(BPF_MAP_TYPE_RINGBUF, 0, 0, (uint32_t)sysconf(_SC_PAGESIZE)),
    };
    (void)SOCK_ADDR_ATTACH(connect4, BPF_CGROUP_INET4_CONNECT);
    (void)SOCK_ADDR_ATTACH(connect6, BPF_CGROUP_INET6_CONNECT);
    if (SOCK_ADDR_ATTACH(udp_recvmsg4, BPF_CGROUP_UDP4_RECVMSG)) {
        (void)SOCK_ADDR_ATTACH(udp_sendmsg4, BPF_CGROUP_UDP4_SENDMSG);
        (void)SOCK_ADDR_ATTACH(udp_connect4, BPF_CGROUP_INET4_CONNECT);
    }
    if (SOCK_ADDR_ATTACH(udp_recvmsg6, BPF_CGROUP_UDP6_RECVMSG)) {
        (void)SOCK_ADDR_ATTACH(udp_sendmsg6, BPF_CGROUP_UDP6_SENDMSG);
        (void)SOCK_ADDR_ATTACH(udp_connect6, BPF_CGROUP_INET6_CONNECT);
    }
    if (SOCK_ADDR_ATTACH(udp_bind4, BPF_CGROUP_INET4_BIND) && SOCK_ADDR_ATTACH(udp_bind6, BPF_CGROUP_INET6_BIND)) {
        g_bind_events = maps[SOCK_ADDR_MAP_BINDS];
        maps[SOCK_ADDR_MAP_BINDS] = -1;
    }
    for (size_t i = 0; i < SOCK_ADDR_MAP_COUNT; i++) {
        if (maps[i] >= 0)
            close(maps[i]);
    }
    close(cgroup);
}

int sock_addr_bind_events(void) {
    return g_bind_events;
}

int cgroup_setup(void) {
    if (mount("cgroup2", CGROUP_ROOT, "cgroup2", api_mount_flags, "nsdelegate") < 0)
        return -errno;
    if ((mkdir(CGROUP_HOST, 0755) < 0 && errno != EEXIST) || (mkdir(CGROUP_MACHINE, 0755) < 0 && errno != EEXIST) ||
        (mkdir(CGROUP_DISKS, 0755) < 0 && errno != EEXIST))
        return -errno;
    int rc = write_file(AT_FDCWD, CGROUP_HOST "/cgroup.procs", "0", 0, 0);
    if (rc < 0)
        return rc;
    int root = open(CGROUP_ROOT, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root >= 0) {
        cgroup_enable_controllers(root);
        close(root);
    }
    rc = device_policy_attach();
    if (rc == 0)
        sock_addr_policy_attach();
    return rc;
}

static int make_device(const char *path, mode_t mode, unsigned major_number, unsigned minor_number) {
    return mknod(path, mode, makedev(major_number, minor_number)) < 0 ? -errno : 0;
}

int sysfs_devnum(const char *path, dev_t *devnum) {
    FILE *f = fopen(path, "re");
    if (!f)
        return -errno;
    unsigned major_number;
    unsigned minor_number;
    bool ok = fscanf(f, "%u:%u", &major_number, &minor_number) == 2;
    fclose(f);
    if (!ok)
        return -EINVAL;
    *devnum = makedev(major_number, minor_number);
    return 0;
}

int dev_block_node(const char *node) {
    if (access(node, F_OK) == 0)
        return 0;
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "/sys/class/block/%s/dev", strrchr(node, '/') + 1) >= (int)sizeof(path))
        return -ENAMETOOLONG;
    dev_t devnum;
    int rc = sysfs_devnum(path, &devnum);
    if (rc < 0)
        return rc;
    return mknod(node, S_IFBLK | 0600, devnum) < 0 && errno != EEXIST ? -errno : 0;
}

void dev_populate_static(void) {
    static const struct {
        const char *path;
        mode_t mode;
        unsigned major_number;
        unsigned minor_number;
    } nodes[] = {
        {"/dev/console", S_IFCHR | 0600, 5, 1},
        {"/dev/hwrng", S_IFCHR | 0600, 10, 183},
        {"/dev/cuse", S_IFCHR | 0600, 10, 203},
    };
    int rc = dev_populate("/dev");
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]) && rc == 0; i++)
        rc = make_device(nodes[i].path, nodes[i].mode, nodes[i].major_number, nodes[i].minor_number);
    if (rc < 0)
        boot_err_log("populate /dev", rc);
}

int dev_populate(const char *dev) {
    static const struct {
        const char *name;
        unsigned major_number;
        unsigned minor_number;
    } nodes[] = {
        {"null", 1, 3}, {"zero", 1, 5}, {"full", 1, 7}, {"random", 1, 8}, {"urandom", 1, 9}, {"tty", 5, 0},
    };
    static const struct {
        const char *target;
        const char *name;
    } links[] = {
        {"pts/ptmx", "ptmx"},
        {"/proc/self/fd", "fd"},
        {"/proc/self/fd/0", "stdin"},
        {"/proc/self/fd/1", "stdout"},
        {"/proc/self/fd/2", "stderr"},
    };
    char path[PATH_MAX];
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dev, nodes[i].name);
        int rc = make_device(path, S_IFCHR | 0666, nodes[i].major_number, nodes[i].minor_number);
        if (rc < 0)
            return rc;
    }
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dev, links[i].name);
        if (symlink(links[i].target, path) < 0)
            return -errno;
    }
    return 0;
}

static int assemble_dev(void) {
    static const struct {
        const char *path;
        mode_t mode;
        unsigned major_number;
        unsigned minor_number;
    } nodes[] = {
        {GUEST_ROOT "/dev/console", S_IFCHR | 0600, 5, 1},
        {GUEST_ROOT "/dev/fuse", S_IFCHR | 0666, 10, 229},
        {GUEST_ROOT "/dev/cuse", S_IFCHR | 0600, 10, 203},
        {GUEST_ROOT "/dev/autofs", S_IFCHR | 0600, 10, 235},
        {GUEST_ROOT "/dev/loop-control", S_IFCHR | 0660, 10, 237},
        {GUEST_ROOT "/dev/net/tun", S_IFCHR | 0666, 10, 200},
    };
    if (mount("tmpfs", GUEST_ROOT "/dev", "tmpfs", MS_NOSUID, "mode=0755,size=4m") < 0)
        return -errno;
    static const char *const dirs[] = {
        GUEST_ROOT "/dev/pts", GUEST_ROOT "/dev/shm", GUEST_ROOT "/dev/net", GUEST_ROOT "/dev/mqueue",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (mkdir(dirs[i], i == 1 ? 01777 : 0755) < 0)
            return -errno;
    }
    int rc = dev_populate(GUEST_ROOT "/dev");
    for (size_t i = 0; i < sizeof(nodes) / sizeof(nodes[0]) && rc == 0; i++)
        rc = make_device(nodes[i].path, nodes[i].mode, nodes[i].major_number, nodes[i].minor_number);
    if (rc < 0)
        return rc;
    if (access("/sys/class/misc/kvm", F_OK) == 0)
        rc = make_device(GUEST_ROOT "/dev/kvm", S_IFCHR | 0666, 10, 232);
    for (unsigned i = 0; i < LOOP_NODE_COUNT && rc == 0; i++) {
        char path[64];
        snprintf(path, sizeof(path), GUEST_ROOT "/dev/loop%u", i);
        rc = make_device(path, S_IFBLK | 0660, LOOP_MAJOR, i);
    }
    if (rc < 0)
        return rc;
    if (mount("devpts", GUEST_ROOT "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC,
              "newinstance,ptmxmode=0666,mode=0620,gid=5") < 0 ||
        mount("tmpfs", GUEST_ROOT "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") < 0)
        return -errno;
    return 0;
}

static int mount_optional_sysfs(const char *type, const char *path) {
    if (mount(type, path, type, api_mount_flags | MS_RDONLY, NULL) < 0 && errno != ENOENT && errno != ENODEV)
        return -errno;
    return 0;
}

static int assemble_sys(void) {
    int rc = network_enter_guest();
    if (rc < 0)
        return rc;
    rc = mount("sysfs", GUEST_ROOT "/sys", "sysfs", api_mount_flags | MS_RDONLY, NULL) < 0 ? -errno : 0;
    network_leave_guest();
    if (rc < 0)
        return rc;
    rc = mount_optional_sysfs("securityfs", GUEST_ROOT "/sys/kernel/security");
    if (rc < 0)
        return rc;
    return mount_optional_sysfs("fusectl", GUEST_ROOT "/sys/fs/fuse/connections");
}

static int assemble_run(void) {
    if (mount("tmpfs", GUEST_ROOT "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") < 0)
        return -errno;
    static const struct {
        const char *path;
        mode_t mode;
    } dirs[] = {
        {GUEST_ROOT "/run/lock", 01777},
        {GUEST_ROOT "/run/user", 0755},
        {GUEST_ROOT "/run/user/0", 0700},
        {GUEST_ROOT GUEST_RUN_HOST, 0755},
        {GUEST_ROOT "/run/systemd", 0755},
        {GUEST_ROOT "/run/systemd/network", 0755},
        {SYSTEMD_CONTROL, 0755},
        {SYSTEMD_CONTROL "/multi-user.target.wants", 0755},
        {SYSTEMD_CONTROL "/rescue.target.wants", 0755},
        {SYSTEMD_CONTROL "/emergency.target.wants", 0755},
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (mkdir(dirs[i].path, dirs[i].mode) < 0)
            return -errno;
    }
    static const char sessions_unit[] =
        "[Unit]\n"
        "Description=Swipterm terminal sessions\n"
        "DefaultDependencies=no\n"
        "Conflicts=shutdown.target\n"
        "Before=shutdown.target\n"
        "After=sysinit.target systemd-tmpfiles-setup.service systemd-user-sessions.service\n"
        "\n"
        "[Service]\n"
        "ExecStart=" GUEST_TOOL_PATH " " SESSIONS_ANCHOR_COMMAND "\n"
        "Delegate=yes\n";
    static const char guest_network[] =
        "[Match]\n"
        "Name=eth0\n"
        "\n"
        "[Network]\n"
        "DHCP=no\n"
        "IPv6AcceptRA=no\n"
        "KeepConfiguration=static\n"
        "Address=" GUEST_IPV4_ADDR "/" STRINGIFY(GUEST_IPV4_PREFIXLEN) "\n"
        "Gateway=" GUEST_IPV4_GATEWAY "\n"
        "Address=" GUEST_IPV6_ADDR "/" STRINGIFY(GUEST_IPV6_PREFIXLEN) "\n"
        "Gateway=" GUEST_IPV6_GATEWAY "\n"
        "DNS=" GUEST_IPV4_ADDR "\n"
        "DNS=" GUEST_IPV6_ADDR "\n";
    const int create = O_CREAT | O_EXCL;
    int rc = write_file(AT_FDCWD, GUEST_ROOT GUEST_RUN_HOST "/container-manager", "lxc\n", create, 0444);
    if (rc == 0)
        rc = write_file(AT_FDCWD, GUEST_ROOT GUEST_RUN_HOST "/resolv.conf", GUEST_DEFAULT_RESOLV_CONF, create, 0644);
    if (rc == 0)
        rc = write_file(AT_FDCWD, GUEST_ROOT GUEST_RUN_HOST "/swiptermd", "", create, 0755);
    if (rc == 0)
        rc = write_file(AT_FDCWD, SYSTEMD_CONTROL "/" SESSIONS_UNIT, sessions_unit, create, 0644);
    if (rc == 0)
        rc = write_file(AT_FDCWD, GUEST_ROOT "/run/systemd/network/00-swipterm-eth0.network", guest_network,
                        create, 0644);
    if (rc < 0)
        return rc;
    if (symlink("../" SESSIONS_UNIT, SYSTEMD_CONTROL "/multi-user.target.wants/" SESSIONS_UNIT) < 0 ||
        symlink("../" SESSIONS_UNIT, SYSTEMD_CONTROL "/rescue.target.wants/" SESSIONS_UNIT) < 0 ||
        symlink("../" SESSIONS_UNIT, SYSTEMD_CONTROL "/emergency.target.wants/" SESSIONS_UNIT) < 0)
        return -errno;
    if (mount("/init", GUEST_ROOT GUEST_TOOL_PATH, NULL, MS_BIND, NULL) < 0 ||
        mount(NULL, GUEST_ROOT GUEST_TOOL_PATH, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NODEV, NULL) < 0)
        return -errno;
    return 0;
}

static int mount_kernel_modules(const char *source, const char *release, int base_parent, int *base, int *target) {
    g_modules_base_created = mkdirat(base_parent, "modules", 0755) == 0;
    if (!g_modules_base_created && errno != EEXIST)
        return -errno;
    *base = fs_open_at_root(g_daemon.root_fd, "lib/modules", O_PATH | O_DIRECTORY, 0);
    if (*base < 0)
        return *base;
    g_modules_target_created = mkdirat(*base, release, 0755) == 0;
    if (!g_modules_target_created && errno != EEXIST)
        return -errno;
    char guest_path[PATH_MAX];
    snprintf(guest_path, sizeof(guest_path), "lib/modules/%s", release);
    *target = fs_open_at_root(g_daemon.root_fd, guest_path, O_PATH | O_DIRECTORY, 0);
    if (*target < 0)
        return *target;
    char fd_path[32];
    snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", *target);
    ssize_t n = readlink(fd_path, g_modules_target, sizeof(g_modules_target) - 1);
    if (n < 0)
        return -errno;
    g_modules_target[n] = '\0';
    return mount(source, fd_path, NULL, MS_BIND, NULL) < 0 ? -errno : 0;
}

static void assemble_kernel_modules(void) {
    struct utsname name;
    (void)uname(&name);
    char source[PATH_MAX];
    snprintf(source, sizeof(source), KERNEL_MODULES "/%s", name.release);
    if (access(source, F_OK) < 0)
        return;
    int base_parent = fs_open_at_root(g_daemon.root_fd, "lib", O_PATH | O_DIRECTORY, 0);
    if (base_parent == -ENOENT)
        return;
    int base = -1;
    int target = -1;
    int rc = base_parent < 0 ? base_parent : mount_kernel_modules(source, name.release, base_parent, &base, &target);
    if (rc < 0) {
        boot_err_log("mount kernel modules", rc);
        if (g_modules_target_created)
            (void)unlinkat(base, name.release, AT_REMOVEDIR);
        if (g_modules_base_created)
            (void)unlinkat(base_parent, "modules", AT_REMOVEDIR);
        g_modules_target[0] = '\0';
    }
    if (target >= 0)
        close(target);
    if (base >= 0)
        close(base);
    if (base_parent >= 0)
        close(base_parent);
}

void container_teardown(void) {
    if (g_modules_target[0] == '\0')
        return;
    if (umount2(g_modules_target, 0) < 0)
        (void)umount2(g_modules_target, MNT_DETACH);
    if (g_modules_target_created)
        (void)rmdir(g_modules_target);
    if (g_modules_base_created) {
        *strrchr(g_modules_target, '/') = '\0';
        (void)rmdir(g_modules_target);
    }
    g_modules_target[0] = '\0';
}

int container_assemble(void) {
    static const struct {
        const char *path;
        mode_t mode;
    } mountpoints[] = {
        {GUEST_ROOT "/proc", 0555},
        {GUEST_ROOT "/sys", 0555},
        {GUEST_ROOT "/dev", 0755},
        {GUEST_ROOT "/run", 0755},
        {GUEST_ROOT "/tmp", 01777},
    };
    for (size_t i = 0; i < sizeof(mountpoints) / sizeof(mountpoints[0]); i++) {
        if (mkdir(mountpoints[i].path, mountpoints[i].mode) < 0 && errno != EEXIST)
            return -errno;
    }
    int rc = assemble_dev();
    if (rc == 0)
        rc = assemble_sys();
    if (rc == 0 && mount("tmpfs", GUEST_ROOT "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") < 0)
        rc = -errno;
    if (rc == 0)
        rc = assemble_run();
    if (rc == 0)
        assemble_kernel_modules();
    return rc;
}

int container_enter(bool disk) {
    if (setns(network_guest_fd(), CLONE_NEWNET) < 0)
        return -errno;
    int rc = write_file(AT_FDCWD, disk ? CGROUP_DISKS "/cgroup.procs" : CGROUP_MACHINE "/cgroup.procs", "0", 0, 0);
    if (rc < 0)
        return rc;
    return unshare(CLONE_NEWCGROUP) < 0 ? -errno : 0;
}

int container_mount_api(void) {
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) < 0 ||
        mount("proc", "/proc", "proc", api_mount_flags, NULL) < 0 ||
        mount("cgroup2", CGROUP_ROOT, "cgroup2", api_mount_flags, NULL) < 0 ||
        mount("mqueue", "/dev/mqueue", "mqueue", api_mount_flags, NULL) < 0 ||
        mount(NULL, "/", NULL, MS_REC | MS_SHARED, NULL) < 0)
        return -errno;
    return 0;
}

int disk_procs_fd(void) {
    int fd = open(CGROUP_DISKS "/cgroup.procs", O_WRONLY | O_CLOEXEC);
    return fd < 0 ? -errno : fd;
}

int sessions_procs_fd(void) {
    int fd;
    if (g_sessions_dir >= 0) {
        fd = openat(g_sessions_dir, "cgroup.procs", O_WRONLY | O_CLOEXEC);
    } else if (g_daemon.init_mode == SWIPTERMD_INIT_PROCESS && ns_init_is_systemd()) {
        return -EAGAIN;
    } else {
        if (mkdir(CGROUP_PLAIN_SESSIONS, 0755) < 0 && errno != EEXIST)
            return -errno;
        fd = open(CGROUP_PLAIN_SESSIONS "/cgroup.procs", O_WRONLY | O_CLOEXEC);
    }
    return fd < 0 ? -errno : fd;
}

void sessions_register(pid_t sender) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)sender);
    char group[PATH_MAX];
    if (!cgroup_membership(path, group, sizeof(group)))
        return;
    size_t len = strlen(group);
    static const char agent[] = "/agent";
    if (strncmp(group, "/machine/", 9) != 0 || len < sizeof(agent) ||
        strcmp(group + len - (sizeof(agent) - 1), agent) != 0)
        return;
    group[len - (sizeof(agent) - 1)] = '\0';
    char leaf[PATH_MAX];
    if (snprintf(leaf, sizeof(leaf), CGROUP_ROOT "%s/sessions", group) >= (int)sizeof(leaf))
        return;
    int dir = open(leaf, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return;
    if (g_sessions_dir >= 0)
        close(g_sessions_dir);
    g_sessions_dir = dir;
    snprintf(g_sessions_group, sizeof(g_sessions_group), "%s", leaf + sizeof(CGROUP_ROOT) - 1);
    ready_announce(SWIPTERMD_READY_LOGIN);
}

void sessions_shutdown(void) {
    if (g_sessions_dir >= 0) {
        close(g_sessions_dir);
        g_sessions_dir = -1;
    }
    g_sessions_group[0] = '\0';
}

static bool cgroup_within(const char *group, const char *parent) {
    size_t len = strlen(parent);
    return len > 0 && strncmp(group, parent, len) == 0 && (group[len] == '\0' || group[len] == '/');
}

bool sessions_contains(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cgroup", (int)pid);
    char group[PATH_MAX];
    if (!cgroup_membership(path, group, sizeof(group)))
        return false;
    if (cgroup_within(group, g_sessions_group) ||
        cgroup_within(group, CGROUP_PLAIN_SESSIONS + sizeof(CGROUP_ROOT) - 1))
        return true;
    static const char scope[] = ".scope";
    for (const char *unit = strstr(group, "/session-"); unit; unit = strstr(unit + 1, "/session-")) {
        size_t len = strcspn(unit + 1, "/");
        if (len >= sizeof(scope) && strncmp(unit + 1 + len - (sizeof(scope) - 1), scope, sizeof(scope) - 1) == 0)
            return true;
    }
    return false;
}
