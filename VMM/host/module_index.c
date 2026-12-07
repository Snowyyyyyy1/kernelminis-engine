#define _DARWIN_C_SOURCE

#include "host_internal.h"
#include "host_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define INDEX_MAGIC 0xB007F457U
#define INDEX_VERSION 0x00020001U
#define INDEX_NODE_PREFIX 0x80000000U
#define INDEX_NODE_VALUES 0x40000000U
#define INDEX_NODE_CHILDS 0x20000000U
#define UNORDERED UINT32_MAX

enum {
    MODULE_TREE_DEPTH = 32,
    ALIAS_MAX = 4096,
    ELF64_SYM_SIZE = 24,
};

typedef struct text {
    char *data;
    size_t len;
    size_t cap;
} text_t;

typedef struct module {
    char *path;
    char name[MODULE_NAME_MAX + 1];
    char *depends;
    char *softdeps;
    char *weakdeps;
    char *aliases;
    text_t symbols;
    char *dep_line;
    size_t *deps;
    size_t dep_count;
    uint32_t priority;
    uint8_t state;
} module_t;

typedef struct module_set {
    module_t *items;
    size_t count;
    size_t cap;
    size_t *order;
    size_t order_count;
} module_set_t;

typedef struct symbol {
    const char *name;
    const module_t *owner;
} symbol_t;

typedef struct release {
    module_set_t set;
    symbol_t *symbols;
    size_t symbol_count;
    char *builtin;
    size_t builtin_size;
    char *builtin_modinfo;
    size_t builtin_modinfo_size;
} release_t;

typedef struct index_entry {
    size_t key_offset;
    size_t value_offset;
    const char *key;
    const char *value;
    uint32_t priority;
} index_entry_t;

typedef struct kmod_index {
    text_t pool;
    index_entry_t *entries;
    size_t count;
    size_t cap;
} kmod_index_t;

typedef enum output_kind {
    OUTPUT_DEP,
    OUTPUT_DEP_BIN,
    OUTPUT_ALIAS,
    OUTPUT_ALIAS_BIN,
    OUTPUT_SOFTDEP,
    OUTPUT_WEAKDEP,
    OUTPUT_SYMBOLS,
    OUTPUT_SYMBOLS_BIN,
    OUTPUT_BUILTIN_BIN,
    OUTPUT_BUILTIN_ALIAS_BIN,
    OUTPUT_DEVNAME,
    OUTPUT_COUNT,
} output_kind_t;

static const char *const OUTPUT_NAMES[OUTPUT_COUNT] = {
    [OUTPUT_DEP] = "modules.dep",
    [OUTPUT_DEP_BIN] = "modules.dep.bin",
    [OUTPUT_ALIAS] = "modules.alias",
    [OUTPUT_ALIAS_BIN] = "modules.alias.bin",
    [OUTPUT_SOFTDEP] = "modules.softdep",
    [OUTPUT_WEAKDEP] = "modules.weakdep",
    [OUTPUT_SYMBOLS] = "modules.symbols",
    [OUTPUT_SYMBOLS_BIN] = "modules.symbols.bin",
    [OUTPUT_BUILTIN_BIN] = "modules.builtin.bin",
    [OUTPUT_BUILTIN_ALIAS_BIN] = "modules.builtin.alias.bin",
    [OUTPUT_DEVNAME] = "modules.devname",
};

static int text_append(text_t *t, const void *s, size_t len) {
    if (t->len + len + 1 > t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 1024;
        while (cap < t->len + len + 1) {
            cap *= 2;
        }
        char *data = realloc(t->data, cap);
        if (!data) {
            return -ENOMEM;
        }
        t->data = data;
        t->cap = cap;
    }
    memcpy(t->data + t->len, s, len);
    t->len += len;
    t->data[t->len] = '\0';
    return 0;
}

static int text_append_be32(text_t *t, uint32_t value) {
    uint8_t bytes[4];
    put_be32(bytes, value);
    return text_append(t, bytes, sizeof(bytes));
}

static bool find_section(const uint8_t *elf, size_t len, const char *section, const uint8_t **data_out,
                         size_t *size_out) {
    if (len < 64 || memcmp(elf, "\177ELF", 4) != 0 || elf[4] != 2 || elf[5] != 1) {
        return false;
    }
    uint64_t shoff = get_le64(elf + 0x28);
    uint16_t shentsize = get_le16(elf + 0x3A);
    uint16_t shnum = get_le16(elf + 0x3C);
    uint16_t shstrndx = get_le16(elf + 0x3E);
    if (shentsize < 64 || shstrndx >= shnum || shoff > len || (uint64_t)shnum * shentsize > len - shoff) {
        return false;
    }
    const uint8_t *strtab = elf + shoff + (uint64_t)shstrndx * shentsize;
    uint64_t names = get_le64(strtab + 0x18);
    uint64_t names_size = get_le64(strtab + 0x20);
    if (names > len || names_size > len - names) {
        return false;
    }
    size_t section_len = strlen(section);
    for (uint16_t i = 0; i < shnum; i++) {
        const uint8_t *sh = elf + shoff + (uint64_t)i * shentsize;
        uint32_t name = get_le32(sh);
        uint64_t offset = get_le64(sh + 0x18);
        uint64_t size = get_le64(sh + 0x20);
        if (name >= names_size) {
            continue;
        }
        const char *candidate = (const char *)elf + names + name;
        if (strnlen(candidate, (size_t)(names_size - name)) != section_len ||
            memcmp(candidate, section, section_len) != 0) {
            continue;
        }
        if (offset > len || size > len - offset) {
            return false;
        }
        *data_out = elf + offset;
        *size_out = (size_t)size;
        return true;
    }
    return false;
}

static int collect_symbols(module_t *m, const uint8_t *elf, size_t len) {
    const uint8_t *strtab = NULL;
    const uint8_t *symtab = NULL;
    size_t strtab_size = 0;
    size_t symtab_size = 0;
    int rc = 0;
    if (find_section(elf, len, ".strtab", &strtab, &strtab_size) &&
        find_section(elf, len, ".symtab", &symtab, &symtab_size) && symtab_size % ELF64_SYM_SIZE == 0) {
        for (size_t off = ELF64_SYM_SIZE; off < symtab_size && rc == 0; off += ELF64_SYM_SIZE) {
            uint32_t name = get_le32(symtab + off);
            if (name >= strtab_size) {
                m->symbols.len = 0;
                break;
            }
            const char *s = (const char *)strtab + name;
            size_t n = strnlen(s, strtab_size - name);
            if (n > 6 && n < strtab_size - name && memcmp(s, "__crc_", 6) == 0) {
                rc = text_append(&m->symbols, s + 6, n - 6 + 1);
            }
        }
    }
    const uint8_t *strings = NULL;
    size_t size = 0;
    if (rc == 0 && m->symbols.len == 0 && find_section(elf, len, "__ksymtab_strings", &strings, &size)) {
        while (size > 1 && strings[0] == '\0') {
            strings++;
            size--;
        }
        if (size > 1 && strings[size - 1] == '\0') {
            rc = text_append(&m->symbols, strings, size);
        }
    }
    return rc;
}

static int append_field(char **field, const char *separator, const char *value, size_t len) {
    size_t old = *field ? strlen(*field) : 0;
    size_t sep = *field ? strlen(separator) : 0;
    char *grown = realloc(*field, old + sep + len + 1);
    if (!grown) {
        return -ENOMEM;
    }
    memcpy(grown + old, separator, sep);
    memcpy(grown + old + sep, value, len);
    grown[old + sep + len] = '\0';
    *field = grown;
    return 0;
}

static int parse_modinfo(module_t *m, const char *info, size_t size) {
    int rc = 0;
    for (size_t pos = 0; pos < size && rc == 0;) {
        const char *entry = info + pos;
        size_t len = strnlen(entry, size - pos);
        pos += len + 1;
        const char *eq = memchr(entry, '=', len);
        if (!eq) {
            continue;
        }
        size_t key = (size_t)(eq - entry);
        const char *value = eq + 1;
        size_t value_len = len - key - 1;
        if (key == 4 && memcmp(entry, "name", 4) == 0 && value_len > 0 && value_len <= MODULE_NAME_MAX) {
            memcpy(m->name, value, value_len);
            m->name[value_len] = '\0';
        } else if (key == 7 && memcmp(entry, "depends", 7) == 0 && value_len > 0) {
            rc = append_field(&m->depends, ",", value, value_len);
        } else if (key == 7 && memcmp(entry, "softdep", 7) == 0 && value_len > 0) {
            rc = append_field(&m->softdeps, "\n", value, value_len);
        } else if (key == 7 && memcmp(entry, "weakdep", 7) == 0 && value_len > 0) {
            rc = append_field(&m->weakdeps, "\n", value, value_len);
        } else if (key == 5 && memcmp(entry, "alias", 5) == 0 && value_len > 0) {
            rc = append_field(&m->aliases, "\n", value, value_len);
        }
    }
    return rc;
}

static void free_module(module_t *m) {
    free(m->path);
    free(m->depends);
    free(m->softdeps);
    free(m->weakdeps);
    free(m->aliases);
    free(m->symbols.data);
    free(m->dep_line);
    free(m->deps);
}

static int add_module(ext4_writer_t *w, vfs_node_t *node, const char *path, const char *leaf, size_t suffix,
                      module_set_t *set) {
    if (node->size == 0 || node->size > MODULE_FILE_LIMIT) {
        return 0;
    }
    size_t raw_size = (size_t)node->size;
    uint8_t *raw = malloc(raw_size);
    if (!raw) {
        return -ENOMEM;
    }
    int rc = ext4_writer_read(w, node, raw);
    uint8_t *elf = NULL;
    size_t elf_size = 0;
    if (rc == 0) {
        rc = swipterm_decompress(raw, raw_size, MODULE_FILE_LIMIT, &elf, &elf_size);
    }
    free(raw);
    if (rc == -ENOMEM) {
        return rc;
    }
    const uint8_t *info = NULL;
    size_t info_size = 0;
    if (rc < 0 || !find_section(elf, elf_size, ".modinfo", &info, &info_size)) {
        free(elf);
        return 0;
    }
    if (set->count == set->cap) {
        size_t cap = set->cap ? set->cap * 2 : 1024;
        module_t *items = realloc(set->items, cap * sizeof(*items));
        if (!items) {
            free(elf);
            return -ENOMEM;
        }
        set->items = items;
        set->cap = cap;
    }
    module_t *m = &set->items[set->count];
    *m = (module_t){.path = strdup(path), .priority = UNORDERED};
    size_t stem = strlen(leaf) - suffix;
    snprintf(m->name, sizeof(m->name), "%.*s", (int)(stem < MODULE_NAME_MAX ? stem : MODULE_NAME_MAX), leaf);
    rc = m->path ? parse_modinfo(m, (const char *)info, info_size) : -ENOMEM;
    rc = rc == 0 ? collect_symbols(m, elf, elf_size) : rc;
    free(elf);
    normalize_module_name(m->name, strlen(m->name), m->name, sizeof(m->name));
    set->count++;
    return rc;
}

static int collect_modules(ext4_writer_t *w, vfs_node_t *dir, char *path, size_t path_len, unsigned depth,
                           module_set_t *set) {
    for (size_t i = 0; i < dir->child_count; i++) {
        const vfs_dirent_t *de = &dir->children[i];
        if (path_len + de->name_len + 2 > PATH_MAX) {
            continue;
        }
        memcpy(path + path_len, de->name, de->name_len);
        path[path_len + de->name_len] = '\0';
        int rc = 0;
        if (S_ISDIR(de->node->mode) && depth < MODULE_TREE_DEPTH) {
            path[path_len + de->name_len] = '/';
            rc = collect_modules(w, de->node, path, path_len + de->name_len + 1, depth + 1, set);
        } else if (S_ISREG(de->node->mode)) {
            size_t suffix = module_suffix_len(de->name, de->name_len);
            if (suffix > 0) {
                rc = add_module(w, de->node, path, de->name, suffix, set);
            }
        }
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static int compare_modules(const void *a, const void *b) {
    const module_t *ma = a;
    const module_t *mb = b;
    int c = strcmp(ma->name, mb->name);
    if (c != 0) {
        return c;
    }
    bool ua = strncmp(ma->path, "updates/", 8) == 0;
    bool ub = strncmp(mb->path, "updates/", 8) == 0;
    if (ua != ub) {
        return ua ? -1 : 1;
    }
    return strcmp(ma->path, mb->path);
}

static void dedupe_modules(module_set_t *set) {
    size_t kept = 0;
    for (size_t i = 0; i < set->count; i++) {
        if (kept > 0 && strcmp(set->items[kept - 1].name, set->items[i].name) == 0) {
            free_module(&set->items[i]);
            continue;
        }
        set->items[kept++] = set->items[i];
    }
    set->count = kept;
}

static ssize_t find_module(const module_set_t *set, const char *name) {
    size_t lo = 0;
    size_t hi = set->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(set->items[mid].name, name);
        if (c == 0) {
            return (ssize_t)mid;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return -1;
}

static int link_dependencies(module_set_t *set) {
    for (size_t i = 0; i < set->count; i++) {
        module_t *m = &set->items[i];
        if (!m->depends) {
            continue;
        }
        size_t count = 1;
        for (const char *p = m->depends; *p; p++) {
            count += *p == ',';
        }
        m->deps = malloc(count * sizeof(*m->deps));
        if (!m->deps) {
            return -ENOMEM;
        }
        char *save = NULL;
        for (char *name = strtok_r(m->depends, ",", &save); name; name = strtok_r(NULL, ",", &save)) {
            size_t len = strlen(name);
            normalize_module_name(name, len, name, len + 1);
            ssize_t index = find_module(set, name);
            if (index >= 0 && (size_t)index != i) {
                m->deps[m->dep_count++] = (size_t)index;
            }
        }
    }
    return 0;
}

static void assign_priorities(module_set_t *set, const char *order) {
    uint32_t next = 0;
    for (const char *line = order; line && *line;) {
        size_t len = strcspn(line, "\n");
        const char *base = line;
        for (size_t i = 0; i < len; i++) {
            if (line[i] == '/') {
                base = line + i + 1;
            }
        }
        size_t stem = strcspn(base, ".\n");
        if (stem > 0 && stem <= MODULE_NAME_MAX) {
            char name[MODULE_NAME_MAX + 1];
            normalize_module_name(base, stem, name, sizeof(name));
            ssize_t index = find_module(set, name);
            module_t *m = index >= 0 ? &set->items[index] : NULL;
            if (m && m->priority == UNORDERED) {
                size_t path_len = strlen(m->path);
                size_t path_stem = path_len - module_suffix_len(m->path, path_len);
                if (len == path_stem + 3 && memcmp(line, m->path, path_stem) == 0 &&
                    memcmp(line + path_stem, ".ko", 3) == 0) {
                    m->priority = next++;
                }
            }
        }
        line += len + (line[len] == '\n');
    }
    for (size_t i = 0; i < set->count; i++) {
        if (set->items[i].priority == UNORDERED) {
            set->items[i].priority = next++;
        }
    }
}

static void visit(module_set_t *set, size_t index, unsigned depth) {
    module_t *m = &set->items[index];
    if (m->state != 0 || depth > MODULE_TREE_DEPTH) {
        return;
    }
    m->state = 1;
    for (size_t i = 0; i < m->dep_count; i++) {
        visit(set, m->deps[i], depth + 1);
    }
    set->order[set->order_count++] = index;
}

static int build_dep_lines(module_set_t *set) {
    set->order = malloc((set->count > 0 ? set->count : 1) * sizeof(*set->order));
    if (!set->order) {
        return -ENOMEM;
    }
    int rc = 0;
    for (size_t i = 0; i < set->count && rc == 0; i++) {
        for (size_t k = 0; k < set->count; k++) {
            set->items[k].state = 0;
        }
        set->order_count = 0;
        visit(set, i, 0);
        text_t line = {0};
        const char *path = set->items[i].path;
        rc = text_append(&line, path, strlen(path));
        rc = rc == 0 ? text_append(&line, ":", 1) : rc;
        for (size_t k = set->order_count - 1; k > 0 && rc == 0; k--) {
            const char *dep = set->items[set->order[k - 1]].path;
            rc = text_append(&line, " ", 1);
            rc = rc == 0 ? text_append(&line, dep, strlen(dep)) : rc;
        }
        set->items[i].dep_line = line.data;
    }
    return rc;
}

static int compare_symbols(const void *a, const void *b) {
    const symbol_t *sa = a;
    const symbol_t *sb = b;
    int c = strcmp(sa->name, sb->name);
    if (c != 0) {
        return c;
    }
    return sa->owner->priority < sb->owner->priority ? -1 : sa->owner->priority > sb->owner->priority;
}

static int build_symbols(release_t *r) {
    size_t count = 0;
    for (size_t i = 0; i < r->set.count; i++) {
        const text_t *symbols = &r->set.items[i].symbols;
        for (size_t pos = 0; pos < symbols->len; pos += strlen(symbols->data + pos) + 1) {
            count += symbols->data[pos] != '\0';
        }
    }
    r->symbols = malloc((count > 0 ? count : 1) * sizeof(*r->symbols));
    if (!r->symbols) {
        return -ENOMEM;
    }
    for (size_t i = 0; i < r->set.count; i++) {
        const text_t *symbols = &r->set.items[i].symbols;
        for (size_t pos = 0; pos < symbols->len; pos += strlen(symbols->data + pos) + 1) {
            if (symbols->data[pos] != '\0') {
                r->symbols[r->symbol_count++] = (symbol_t){symbols->data + pos, &r->set.items[i]};
            }
        }
    }
    qsort(r->symbols, r->symbol_count, sizeof(*r->symbols), compare_symbols);
    size_t kept = 0;
    for (size_t i = 0; i < r->symbol_count; i++) {
        if (kept > 0 && strcmp(r->symbols[kept - 1].name, r->symbols[i].name) == 0) {
            r->symbols[kept - 1] = r->symbols[i];
        } else {
            r->symbols[kept++] = r->symbols[i];
        }
    }
    r->symbol_count = kept;
    return 0;
}

static bool is_ascii(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if ((uint8_t)s[i] >= 0x80) {
            return false;
        }
    }
    return true;
}

static int index_add(kmod_index_t *ix, const char *key, size_t key_len, const char *value, size_t value_len,
                     uint32_t priority) {
    if (!is_ascii(key, key_len) || !is_ascii(value, value_len)) {
        return 0;
    }
    if (ix->count == ix->cap) {
        size_t cap = ix->cap ? ix->cap * 2 : 1024;
        index_entry_t *entries = realloc(ix->entries, cap * sizeof(*entries));
        if (!entries) {
            return -ENOMEM;
        }
        ix->entries = entries;
        ix->cap = cap;
    }
    index_entry_t *e = &ix->entries[ix->count];
    e->key_offset = ix->pool.len;
    e->value_offset = ix->pool.len + key_len + 1;
    e->priority = priority;
    int rc = text_append(&ix->pool, key, key_len);
    rc = rc == 0 ? text_append(&ix->pool, "", 1) : rc;
    rc = rc == 0 ? text_append(&ix->pool, value, value_len) : rc;
    rc = rc == 0 ? text_append(&ix->pool, "", 1) : rc;
    ix->count += rc == 0;
    return rc;
}

static int compare_entries(const void *a, const void *b) {
    const index_entry_t *ea = a;
    const index_entry_t *eb = b;
    int c = strcmp(ea->key, eb->key);
    if (c != 0) {
        return c;
    }
    if (ea->priority != eb->priority) {
        return ea->priority < eb->priority ? -1 : 1;
    }
    return strcmp(ea->value, eb->value);
}

static int index_emit(text_t *out, const index_entry_t *entries, size_t lo, size_t hi, size_t depth, bool root,
                      uint32_t *word) {
    static const uint8_t zeros[128 * sizeof(uint32_t)];
    size_t prefix = 0;
    if (!root) {
        const char *first = entries[lo].key + depth;
        const char *last = entries[hi - 1].key + depth;
        while (first[prefix] != '\0' && first[prefix] == last[prefix]) {
            prefix++;
        }
    }
    size_t end = depth + prefix;
    size_t children = lo;
    while (children < hi && entries[children].key[end] == '\0') {
        children++;
    }
    uint32_t offset = (uint32_t)out->len;
    uint32_t mask = 0;
    int rc = 0;
    if (prefix > 0) {
        mask |= INDEX_NODE_PREFIX;
        rc = text_append(out, entries[lo].key + depth, prefix);
        rc = rc == 0 ? text_append(out, "", 1) : rc;
    }
    uint8_t first = 0;
    size_t table = 0;
    if (children < hi && rc == 0) {
        mask |= INDEX_NODE_CHILDS;
        first = (uint8_t)entries[children].key[end];
        uint8_t range[2] = {first, (uint8_t)entries[hi - 1].key[end]};
        rc = text_append(out, range, sizeof(range));
        table = out->len;
        rc = rc == 0 ? text_append(out, zeros, (size_t)(range[1] - range[0] + 1) * sizeof(uint32_t)) : rc;
    }
    if (children > lo && rc == 0) {
        mask |= INDEX_NODE_VALUES;
        rc = text_append_be32(out, (uint32_t)(children - lo));
        for (size_t i = lo; i < children && rc == 0; i++) {
            rc = text_append_be32(out, entries[i].priority);
            rc = rc == 0 ? text_append(out, entries[i].value, strlen(entries[i].value) + 1) : rc;
        }
    }
    for (size_t i = children; i < hi && rc == 0;) {
        uint8_t ch = (uint8_t)entries[i].key[end];
        size_t j = i;
        while (j < hi && (uint8_t)entries[j].key[end] == ch) {
            j++;
        }
        uint32_t child = 0;
        rc = index_emit(out, entries, i, j, end + 1, false, &child);
        if (rc == 0) {
            put_be32((uint8_t *)out->data + table + (size_t)(ch - first) * sizeof(uint32_t), child);
        }
        i = j;
    }
    *word = offset | mask;
    return rc;
}

static int index_write(kmod_index_t *ix, text_t *out) {
    for (size_t i = 0; i < ix->count; i++) {
        ix->entries[i].key = ix->pool.data + ix->entries[i].key_offset;
        ix->entries[i].value = ix->pool.data + ix->entries[i].value_offset;
    }
    qsort(ix->entries, ix->count, sizeof(*ix->entries), compare_entries);
    int rc = text_append_be32(out, INDEX_MAGIC);
    rc = rc == 0 ? text_append_be32(out, INDEX_VERSION) : rc;
    rc = rc == 0 ? text_append_be32(out, (uint32_t)out->len + 4) : rc;
    uint32_t root = 0;
    if (rc == 0 && ix->count > 0) {
        rc = index_emit(out, ix->entries, 0, ix->count, 0, true, &root);
        if (rc == 0) {
            put_be32((uint8_t *)out->data + 8, root);
        }
    }
    return rc;
}

static bool normalize_alias(const char *src, size_t len, char *out) {
    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        if (c == ']') {
            return false;
        }
        if (c == '[') {
            for (; i < len && src[i] != ']'; i++) {
                out[i] = src[i];
            }
            if (i == len) {
                return false;
            }
            out[i] = ']';
            continue;
        }
        out[i] = c == '-' ? '_' : c;
    }
    out[len] = '\0';
    return true;
}

static int write_dep(const module_set_t *set, text_t *out) {
    int rc = 0;
    for (size_t i = 0; i < set->count && rc == 0; i++) {
        const char *line = set->items[i].dep_line;
        rc = text_append(out, line, strlen(line));
        rc = rc == 0 ? text_append(out, "\n", 1) : rc;
    }
    return rc;
}

static int write_pairs(const module_set_t *set, output_kind_t kind, text_t *out) {
    const char *header = kind == OUTPUT_ALIAS     ? "# Aliases extracted from modules themselves.\n"
                         : kind == OUTPUT_SOFTDEP ? "# Soft dependencies extracted from modules themselves.\n"
                                                  : "# Weak dependencies extracted from modules themselves.\n";
    const char *keyword = kind == OUTPUT_ALIAS ? "alias " : kind == OUTPUT_SOFTDEP ? "softdep " : "weakdep ";
    int rc = text_append(out, header, strlen(header));
    for (size_t i = 0; i < set->count && rc == 0; i++) {
        const module_t *m = &set->items[i];
        const char *values = kind == OUTPUT_ALIAS ? m->aliases : kind == OUTPUT_SOFTDEP ? m->softdeps : m->weakdeps;
        for (const char *line = values; line && *line && rc == 0;) {
            size_t len = strcspn(line, "\n");
            rc = text_append(out, keyword, strlen(keyword));
            if (kind == OUTPUT_ALIAS) {
                rc = rc == 0 ? text_append(out, line, len) : rc;
                rc = rc == 0 ? text_append(out, " ", 1) : rc;
                rc = rc == 0 ? text_append(out, m->name, strlen(m->name)) : rc;
            } else {
                rc = rc == 0 ? text_append(out, m->name, strlen(m->name)) : rc;
                rc = rc == 0 ? text_append(out, " ", 1) : rc;
                rc = rc == 0 ? text_append(out, line, len) : rc;
            }
            rc = rc == 0 ? text_append(out, "\n", 1) : rc;
            line += len + (line[len] == '\n');
        }
    }
    return rc;
}

static int write_symbols(const release_t *r, text_t *out) {
    static const char header[] = "# Aliases for symbols, used by symbol_request().\n";
    int rc = text_append(out, header, sizeof(header) - 1);
    for (size_t i = 0; i < r->symbol_count && rc == 0; i++) {
        const symbol_t *s = &r->symbols[i];
        rc = text_append(out, "alias symbol:", 13);
        rc = rc == 0 ? text_append(out, s->name, strlen(s->name)) : rc;
        rc = rc == 0 ? text_append(out, " ", 1) : rc;
        rc = rc == 0 ? text_append(out, s->owner->name, strlen(s->owner->name)) : rc;
        rc = rc == 0 ? text_append(out, "\n", 1) : rc;
    }
    return rc;
}

static int write_devname(const module_set_t *set, text_t *out) {
    static const char header[] = "# Device nodes to trigger on-demand module loading.\n";
    int rc = 0;
    for (size_t i = 0; i < set->count && rc == 0; i++) {
        const module_t *m = &set->items[i];
        const char *devname = NULL;
        size_t devname_len = 0;
        char type = '\0';
        unsigned major = 0;
        unsigned minor = 0;
        for (const char *line = m->aliases; line && *line;) {
            size_t len = strcspn(line, "\n");
            unsigned maj = 0;
            unsigned min = 0;
            if (len > 8 && memcmp(line, "devname:", 8) == 0) {
                devname = line + 8;
                devname_len = len - 8;
            } else if (sscanf(line, "char-major-%u-%u", &maj, &min) == 2) {
                type = 'c';
                major = maj;
                minor = min;
            } else if (sscanf(line, "block-major-%u-%u", &maj, &min) == 2) {
                type = 'b';
                major = maj;
                minor = min;
            }
            if (type != '\0' && devname) {
                break;
            }
            line += len + (line[len] == '\n');
        }
        if (!devname || type == '\0') {
            continue;
        }
        if (out->len == 0) {
            rc = text_append(out, header, sizeof(header) - 1);
        }
        char numbers[32];
        int n = snprintf(numbers, sizeof(numbers), " %c%u:%u\n", type, major, minor);
        rc = rc == 0 ? text_append(out, m->name, strlen(m->name)) : rc;
        rc = rc == 0 ? text_append(out, " ", 1) : rc;
        rc = rc == 0 ? text_append(out, devname, devname_len) : rc;
        rc = rc == 0 ? text_append(out, numbers, (size_t)n) : rc;
    }
    return rc;
}

static int index_deps(const module_set_t *set, kmod_index_t *ix) {
    int rc = 0;
    for (size_t i = 0; i < set->count && rc == 0; i++) {
        const module_t *m = &set->items[i];
        rc = index_add(ix, m->name, strlen(m->name), m->dep_line, strlen(m->dep_line), m->priority);
    }
    return rc;
}

static int index_aliases(const module_set_t *set, kmod_index_t *ix) {
    char *alias = malloc(ALIAS_MAX);
    int rc = alias ? 0 : -ENOMEM;
    for (size_t i = 0; i < set->count && rc == 0; i++) {
        const module_t *m = &set->items[i];
        for (const char *line = m->aliases; line && *line && rc == 0;) {
            size_t len = strcspn(line, "\n");
            if (len < ALIAS_MAX && normalize_alias(line, len, alias)) {
                rc = index_add(ix, alias, len, m->name, strlen(m->name), m->priority);
            }
            line += len + (line[len] == '\n');
        }
    }
    free(alias);
    return rc;
}

static int index_symbols(const release_t *r, kmod_index_t *ix) {
    char key[ALIAS_MAX];
    memcpy(key, "symbol:", 7);
    int rc = 0;
    for (size_t i = 0; i < r->symbol_count && rc == 0; i++) {
        const symbol_t *s = &r->symbols[i];
        size_t len = strlen(s->name);
        if (len < sizeof(key) - 7) {
            memcpy(key + 7, s->name, len);
            rc = index_add(ix, key, 7 + len, s->owner->name, strlen(s->owner->name), s->owner->priority);
        }
    }
    return rc;
}

static int index_builtin(const release_t *r, kmod_index_t *ix) {
    int rc = 0;
    for (const char *line = r->builtin; line && *line && rc == 0;) {
        size_t len = strcspn(line, "\n");
        if (isalpha((unsigned char)line[0])) {
            const char *base = line;
            for (size_t i = 0; i < len; i++) {
                if (line[i] == '/') {
                    base = line + i + 1;
                }
            }
            size_t stem = strcspn(base, ".\n");
            if (stem > 0 && stem <= MODULE_NAME_MAX) {
                char name[MODULE_NAME_MAX + 1];
                normalize_module_name(base, stem, name, sizeof(name));
                rc = index_add(ix, name, stem, "", 0, 0);
            }
        }
        line += len + (line[len] == '\n');
    }
    return rc;
}

static int index_builtin_aliases(const release_t *r, kmod_index_t *ix) {
    char *alias = malloc(ALIAS_MAX);
    int rc = alias ? 0 : -ENOMEM;
    const char *info = r->builtin_modinfo;
    size_t size = r->builtin_modinfo_size;
    for (size_t pos = 0; pos < size && rc == 0;) {
        const char *entry = info + pos;
        size_t len = strnlen(entry, size - pos);
        pos += len + 1;
        const char *dot = memchr(entry, '.', len);
        if (!dot || dot == entry) {
            continue;
        }
        const char *key = dot + 1;
        const char *eq = memchr(key, '=', len - (size_t)(key - entry));
        if (!eq || eq - key != 5 || memcmp(key, "alias", 5) != 0) {
            continue;
        }
        const char *value = eq + 1;
        size_t value_len = len - (size_t)(value - entry);
        if (value_len > 0 && value_len < ALIAS_MAX && normalize_alias(value, value_len, alias)) {
            rc = index_add(ix, alias, value_len, entry, (size_t)(dot - entry), 0);
        }
    }
    free(alias);
    return rc;
}

static int render_output(const release_t *r, output_kind_t kind, text_t *out, bool *present) {
    *present = true;
    kmod_index_t ix = {0};
    int rc = 0;
    switch (kind) {
    case OUTPUT_DEP:
        return write_dep(&r->set, out);
    case OUTPUT_ALIAS:
    case OUTPUT_SOFTDEP:
    case OUTPUT_WEAKDEP:
        return write_pairs(&r->set, kind, out);
    case OUTPUT_SYMBOLS:
        return write_symbols(r, out);
    case OUTPUT_DEVNAME:
        return write_devname(&r->set, out);
    case OUTPUT_DEP_BIN:
        rc = index_deps(&r->set, &ix);
        break;
    case OUTPUT_ALIAS_BIN:
        rc = index_aliases(&r->set, &ix);
        break;
    case OUTPUT_SYMBOLS_BIN:
        rc = index_symbols(r, &ix);
        break;
    case OUTPUT_BUILTIN_BIN:
        *present = r->builtin != NULL;
        rc = *present ? index_builtin(r, &ix) : 0;
        break;
    case OUTPUT_BUILTIN_ALIAS_BIN:
        *present = r->builtin_modinfo != NULL;
        rc = *present ? index_builtin_aliases(r, &ix) : 0;
        break;
    case OUTPUT_COUNT:
        break;
    }
    if (rc == 0 && *present) {
        rc = index_write(&ix, out);
    }
    free(ix.pool.data);
    free(ix.entries);
    return rc;
}

static void free_release(release_t *r) {
    for (size_t i = 0; i < r->set.count; i++) {
        free_module(&r->set.items[i]);
    }
    free(r->set.items);
    free(r->set.order);
    free(r->symbols);
    free(r->builtin);
    free(r->builtin_modinfo);
    *r = (release_t){0};
}

static int read_release_file(ext4_writer_t *w, vfs_node_t *dir, const char *name, char **data_out,
                             size_t *size_out) {
    *data_out = NULL;
    *size_out = 0;
    vfs_dirent_t *de = vfs_dir_find(dir, name, strlen(name));
    if (!de || !S_ISREG(de->node->mode) || de->node->size > MODULE_FILE_LIMIT) {
        return 0;
    }
    size_t size = (size_t)de->node->size;
    char *data = malloc(size + 1);
    if (!data) {
        return -ENOMEM;
    }
    int rc = ext4_writer_read(w, de->node, data);
    if (rc < 0) {
        free(data);
        return rc;
    }
    data[size] = '\0';
    *data_out = data;
    *size_out = size;
    return 0;
}

static bool dep_matches_modules(vfs_node_t *root, const char *dir_path, const char *dep) {
    char path[PATH_MAX];
    for (const char *line = dep; *line;) {
        size_t len = strcspn(line, "\n");
        const char *colon = memchr(line, ':', len);
        if (colon) {
            int name_len = (int)(colon - line);
            int n = line[0] == '/' ? snprintf(path, sizeof(path), "%.*s", name_len, line)
                                   : snprintf(path, sizeof(path), "%s/%.*s", dir_path, name_len, line);
            vfs_node_t *module = n < PATH_MAX ? vfs_find(root, path) : NULL;
            if (!module || !S_ISREG(module->mode)) {
                return false;
            }
        }
        line += len + (line[len] == '\n');
    }
    return true;
}

static int prepare_release(ext4_writer_t *w, vfs_node_t *dir, release_t *r) {
    module_set_t *set = &r->set;
    qsort(set->items, set->count, sizeof(*set->items), compare_modules);
    dedupe_modules(set);
    int rc = link_dependencies(set);
    char *order = NULL;
    size_t order_size = 0;
    rc = rc == 0 ? read_release_file(w, dir, "modules.order", &order, &order_size) : rc;
    if (rc == 0) {
        assign_priorities(set, order);
        rc = build_dep_lines(set);
    }
    free(order);
    return rc == 0 ? build_symbols(r) : rc;
}

static int index_release(ext4_writer_t *w, vfs_node_t *root, vfs_node_t *dir, const char *dir_path) {
    char *dep = NULL;
    size_t dep_size = 0;
    int rc = read_release_file(w, dir, "modules.dep", &dep, &dep_size);
    bool current = rc == 0 && dep && vfs_dir_find(dir, "modules.dep.bin", 15) &&
                   dep_matches_modules(root, dir_path, dep);
    free(dep);
    if (rc < 0 || current) {
        return rc;
    }
    release_t r = {0};
    char *path = malloc(PATH_MAX);
    rc = path ? collect_modules(w, dir, path, 0, 0, &r.set) : -ENOMEM;
    free(path);
    rc = rc == 0 ? read_release_file(w, dir, "modules.builtin", &r.builtin, &r.builtin_size) : rc;
    rc = rc == 0 ? read_release_file(w, dir, "modules.builtin.modinfo", &r.builtin_modinfo,
                                     &r.builtin_modinfo_size)
                 : rc;
    if (rc == 0 && r.set.count == 0 && !r.builtin) {
        free_release(&r);
        return 0;
    }
    rc = rc == 0 ? prepare_release(w, dir, &r) : rc;
    if (rc == 0) {
        (void)vfs_dir_remove(dir, "modules.softdep.bin", 19);
    }
    for (size_t i = 0; i < OUTPUT_COUNT && rc == 0; i++) {
        text_t out = {0};
        bool present = true;
        rc = render_output(&r, (output_kind_t)i, &out, &present);
        const char *name = OUTPUT_NAMES[i];
        if (rc == 0 && present) {
            rc = vfs_write_file(w, dir, name, strlen(name), out.data, out.len, 0644);
        } else if (rc == 0) {
            (void)vfs_dir_remove(dir, name, strlen(name));
        }
        free(out.data);
    }
    free_release(&r);
    return rc;
}

int module_index_build(ext4_writer_t *w, vfs_node_t *root) {
    vfs_node_t *previous = NULL;
    for (size_t b = 0; b < 2; b++) {
        vfs_node_t *base = vfs_find(root, MODULE_BASES[b]);
        if (!base || !S_ISDIR(base->mode) || base == previous) {
            continue;
        }
        previous = base;
        for (size_t i = 0; i < base->child_count; i++) {
            const vfs_dirent_t *release = &base->children[i];
            if (!S_ISDIR(release->node->mode)) {
                continue;
            }
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", MODULE_BASES[b], release->name);
            int rc = index_release(w, root, release->node, path);
            if (rc < 0) {
                return rc;
            }
        }
    }
    return 0;
}
