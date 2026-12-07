#include "swiptermd.h"

#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    PR_SWIPTERM_FORCE_PAGE_COMPAT = 0x53575043,
    ELF_PHDR_MAX = 64,
};

static bool elf_needs_page_compat(int fd, uint64_t page_size) {
    Elf64_Ehdr ehdr;
    if (pread(fd, &ehdr, sizeof(ehdr), 0) != (ssize_t)sizeof(ehdr) || memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr.e_ident[EI_CLASS] != ELFCLASS64 || ehdr.e_machine != EM_AARCH64 ||
        ehdr.e_phentsize != sizeof(Elf64_Phdr) || ehdr.e_phnum == 0 || ehdr.e_phnum > ELF_PHDR_MAX)
        return false;
    Elf64_Phdr phdrs[ELF_PHDR_MAX];
    size_t size = ehdr.e_phnum * sizeof(Elf64_Phdr);
    if (pread(fd, phdrs, size, (off_t)ehdr.e_phoff) != (ssize_t)size)
        return false;
    uint64_t mask = page_size - 1;
    uint64_t end = 0;
    for (size_t i = 0; i < ehdr.e_phnum; i++) {
        const Elf64_Phdr *phdr = &phdrs[i];
        if (phdr->p_type != PT_LOAD)
            continue;
        if ((phdr->p_align > 1 && phdr->p_align < page_size) || ((phdr->p_vaddr - phdr->p_offset) & mask) ||
            (phdr->p_vaddr & ~mask) < end)
            return true;
        end = (phdr->p_vaddr + phdr->p_memsz + mask) & ~mask;
    }
    return false;
}

static bool dir_needs_page_compat(int dir_fd, uint64_t page_size) {
    DIR *dir = fdopendir(dir_fd);
    if (!dir) {
        close(dir_fd);
        return false;
    }
    bool found = false;
    for (struct dirent *entry; !found && (entry = readdir(dir));) {
        if ((entry->d_type != DT_REG && entry->d_type != DT_UNKNOWN) || !strstr(entry->d_name, ".so"))
            continue;
        int fd = openat(dirfd(dir), entry->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        struct stat st;
        found = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && elf_needs_page_compat(fd, page_size);
        close(fd);
    }
    closedir(dir);
    return found;
}

bool page_compat_root(int root_fd) {
    static const char *const dirs[] = {
        "lib", "lib64", "usr/lib", "usr/lib64", "lib/aarch64-linux-gnu", "usr/lib/aarch64-linux-gnu",
    };
    uint64_t page_size = (uint64_t)sysconf(_SC_PAGESIZE);
    if (page_size <= 4096)
        return false;
    struct stat seen[sizeof(dirs) / sizeof(dirs[0])];
    size_t seen_count = 0;
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        int fd = fs_open_at_root(root_fd, dirs[i], O_RDONLY | O_DIRECTORY, 0);
        if (fd < 0)
            continue;
        struct stat st;
        bool duplicate = fstat(fd, &st) < 0;
        for (size_t j = 0; !duplicate && j < seen_count; j++)
            duplicate = seen[j].st_dev == st.st_dev && seen[j].st_ino == st.st_ino;
        if (duplicate) {
            close(fd);
            continue;
        }
        seen[seen_count++] = st;
        if (dir_needs_page_compat(fd, page_size))
            return true;
    }
    return false;
}

void page_compat_force(void) {
    (void)prctl(PR_SWIPTERM_FORCE_PAGE_COMPAT, 0, 0, 0, 0);
}
