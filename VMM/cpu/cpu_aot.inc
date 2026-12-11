/*
 * Ahead-of-time translated blocks (AOT).
 *
 * The runtime JIT needs executable memory, which iOS grants only to a process with a
 * debugger attached. Code linked into the signed image needs no such grant. This file
 * lets the JIT emitter run offline (record -> generate) and binds its output at run time.
 *
 *   record:   SWIPTERM_AOT_RECORD=<file> logs each page and block the runtime JIT compiled.
 *   generate: swipterm_aot_generate() re-runs the emitter on those pages in AOT mode and
 *             writes build/generated/aot_blocks.inc and aot_table.inc.
 *   bind:     decode_page() looks the page up by content hash and points the matching
 *             instructions' fast_offset at the linked blocks, as pool_relink does for JIT blocks.
 *             A page with no exact match is searched block by block (family match): a block
 *             binds wherever its own instructions recur, so code that a package update moved
 *             inside the page or to another page still runs natively. SWIPTERM_AOT_FAMILY=0
 *             turns the family match off.
 *
 * AOT blocks are position-independent (jit_ir_at, jit_pc_rel in cpu_jit.inc): they address IR
 * entries and guest PCs relative to their entry, link to no other block and use no 16K sibling
 * link. A block therefore depends only on its own instruction words and (el, world, traps), and
 * on its in-page branch targets staying inside the page, which bounds how far it may move.
 *
 * [PROTOCOL]: Update this header on change, then check CLAUDE.md
 */

#include <pthread.h>
#include <stdio.h>

static void decode_page(ir_page_t *pg, bool jit);

typedef struct cpu_aot_page {
    uint64_t hash;
    uint8_t el;
    uint8_t world;
    uint16_t quarter;
    uint32_t traps;
    uint32_t first;
    uint32_t count;
} cpu_aot_page_t;

typedef struct cpu_aot_block {
    uint32_t index;
    uint32_t offset;
} cpu_aot_block_t;

/* One block for the family match, sorted by (head, traps, el_world, start). */
typedef struct cpu_aot_family {
    uint32_t head;      /* aot_head_hash of the first AOT_FAMILY_HEAD words */
    uint32_t traps;
    uint64_t body;      /* aot_body_hash of all `len` words */
    uint32_t offset;    /* code, relative to cpu_fast_base() */
    uint16_t start;     /* recorded index */
    uint8_t len;        /* guest instructions the block covers */
    uint8_t el_world;   /* el | world << 4 */
    int16_t dmin;       /* allowed moves, in instructions */
    int16_t dmax;
    uint32_t reserved;
} cpu_aot_family_t;

static_assert(sizeof(cpu_aot_page_t) == 24);
static_assert(sizeof(cpu_aot_block_t) == 8);
static_assert(sizeof(cpu_aot_family_t) == 32);

extern const cpu_aot_page_t cpu_aot_pages[];
extern const cpu_aot_block_t cpu_aot_blocks[];
extern const uint32_t cpu_aot_page_count;
extern const uint32_t cpu_aot_block_count;
extern const uint32_t cpu_aot_abi;   /* aot_abi() of the emitter that made the table; 0 when there is none */
extern const cpu_aot_family_t cpu_aot_family[];
extern const uint32_t cpu_aot_family_count;
extern const uint8_t cpu_aot_family_bits[];   /* AOT_FAMILY_BITS-bit filter over head hashes */

enum : uint32_t {
    AOT_RECORD_PAGE = 1,
    AOT_RECORD_BLOCK = 2,
    AOT_CODE_LIMIT = 100U << 20,
    AOT_FAMILY_HEAD = 4,          /* a block shorter than this has no family entry */
    AOT_FAMILY_BITS = 1U << 20,
};

static const char aot_record_magic[8] = {'S', 'W', 'A', 'O', 'T', '0', '0', '1'};

typedef struct aot_key {
    uint64_t hash;
    uint8_t el;
    uint8_t world;
    uint16_t quarter;
    uint32_t traps;
} aot_key_t;

static_assert(sizeof(aot_key_t) == 16);

static int aot_key_cmp(const aot_key_t *a, const aot_key_t *b) {
    if (a->hash != b->hash) {
        return a->hash < b->hash ? -1 : 1;
    }
    if (a->el != b->el) {
        return a->el < b->el ? -1 : 1;
    }
    if (a->world != b->world) {
        return a->world < b->world ? -1 : 1;
    }
    if (a->traps != b->traps) {
        return a->traps < b->traps ? -1 : 1;
    }
    if (a->quarter != b->quarter) {
        return a->quarter < b->quarter ? -1 : 1;
    }
    return 0;
}

/* AOT code does not depend on the page's position inside a 16K page, so the quarter is always 0.
 * The field stays so that records made before that change still parse; aot_gen_read clears it. */
static aot_key_t aot_page_key(const ir_page_t *pg) {
    return (aot_key_t){.hash = pg->hash, .el = pg->el, .world = pg->world, .quarter = 0, .traps = pg->traps};
}

static uint64_t aot_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h *= 0xFF51AFD7ED558CCDULL;
    return h ^ (h >> 32);
}

static uint32_t aot_head_hash(const uint32_t *words) {
    uint64_t h = 0x243F6A8885A308D3ULL;
    for (uint32_t i = 0; i < AOT_FAMILY_HEAD; ++i) {
        h = aot_mix(h, words[i]);
    }
    return (uint32_t)(h ^ (h >> 32));
}

static uint64_t aot_body_hash(const uint32_t *words, uint32_t len) {
    uint64_t h = aot_mix(0x13198A2E03707344ULL, len);
    for (uint32_t i = 0; i < len; ++i) {
        h = aot_mix(h, words[i]);
    }
    return h;
}

/* ---- ABI ---- */

/* Bump when the emitter's output for the same guest words changes without a layout change (a new
 * instruction sequence, another register convention). The table records the ABI it was generated
 * with; a build whose emitter disagrees ignores the table instead of running stale code. */
#define AOT_CODE_VERSION 2U   /* 2: position-independent blocks, no block links, family table */

/* Fingerprint of everything the emitted code bakes in: the version above, the guest-state layout
 * macros of cpu_fast_layout.h (offsets into vcpu, icache, page, IR), the block size and the host
 * feature set the emitter saw. cpu_host_features() is pinned to CPU_FEATURE_BASELINE, so a host that
 * lacks one of those features (and could crash on a block that uses it) gets another value and
 * rejects the table. */
static uint32_t aot_abi(void) {
    const uint64_t values[] = {
        AOT_CODE_VERSION, JIT_BLOCK_INSNS, sizeof(ir_insn_t), sizeof(ir_page_t), cpu_host_features(),
        IR_SIZE,
        IR_IMM,
        IR_IMM_HI,
        IR_OP,
        IR_FLAGS,
        IR_HEAT,
        IR_OFFSET,
        IR_RD,
        IR_RN,
        IR_RM,
        IR_RA,
        REG_ZR,
        REG_SINK,
        REG_SP,
        CPU_FAST_SP,
        CPU_SP,
        CPU_PC,
        CPU_NZCV,
        CPU_DAIF,
        CPU_EL,
        CPU_SPSEL,
        CPU_EXCL_SIZE,
        CPU_EXCL_VALID,
        CPU_FP_ACTIVE,
        CPU_BUDGET,
        CPU_FPCR,
        CPU_FPSR,
        CPU_IRQ,
        CPU_STOP,
        CPU_SHOOTDOWN,
        CPU_IRQ_MASK,
        CPU_SALT,
        CPU_ICACHE_SHOOTDOWN,
        CPU_VM,
        CPU_ICACHE,
        CPU_EXEC_EPOCH,
        CPU_RAS_EPOCH,
        CPU_V,
        V_SLOT,
        CPU_EXCL_VAL,
        CPU_SCTLR,
        CPU_CNTKCTL,
        CPU_EXCL_HVA,
        CPU_TPIDR_EL0,
        CPU_TPIDRRO_EL0,
        CPU_TPIDR_EL1,
        CPU_TPIDR_EL2,
        CPU_CNTP_BASE,
        CPU_CNTV_BASE,
        CPU_TLB,
        CPU_EXEC_CACHE,
        TLB_BANK_SHIFT,
        SOFTTLB_BANKS,
        EXEC_BANK_SHIFT,
        SALT_MMU_OFF,
        SALT_ALIGN,
        SALT_FP_TRAP,
        SALT_GRANULE_16K,
        PAGE_GEN,
        PAGE_REF,
        PAGE_PA,
        PAGE_SIB,
        PAGE_INSNS,
        IC_CUR_PAGE,
        IC_CUR_EXEC_EPOCH,
        IC_CUR_VA,
        IC_CUR_GEN,
        IC_RAS_SP,
        IC_RAS,
    };
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        h = (h ^ values[i]) * 0x100000001B3ULL;
        h ^= h >> 29;
    }
    uint32_t abi = (uint32_t)(h ^ (h >> 32));
    return abi != 0 ? abi : 1U;
}

/* ---- bind ---- */

static _Atomic bool cpu_aot_enabled = true;
static _Atomic uint64_t cpu_aot_decoded_pages;
static _Atomic uint64_t cpu_aot_bound_pages;
static _Atomic uint64_t cpu_aot_bound_blocks;
static _Atomic uint64_t cpu_aot_jit_blocks;   /* blocks the run-time JIT had to compile */
static _Atomic uint64_t cpu_aot_family_pages;  /* pages with no exact match that bound blocks by content */
static _Atomic uint64_t cpu_aot_family_blocks;
static bool cpu_aot_family_enabled = true;      /* SWIPTERM_AOT_FAMILY=0: exact page matches only */
static pthread_once_t cpu_aot_env_once = PTHREAD_ONCE_INIT;

static void cpu_aot_read_env(void) {
    const char *value = getenv("SWIPTERM_AOT");
    if (value != NULL && value[0] == '0') {
        atomic_store_explicit(&cpu_aot_enabled, false, memory_order_relaxed);
    }
    value = getenv("SWIPTERM_AOT_FAMILY");
    cpu_aot_family_enabled = value == NULL || value[0] != '0';
}

bool swipterm_aot_is_enabled(void) {
    pthread_once(&cpu_aot_env_once, cpu_aot_read_env);
    return atomic_load_explicit(&cpu_aot_enabled, memory_order_relaxed);
}

void swipterm_aot_set_enabled(bool enabled) {
    pthread_once(&cpu_aot_env_once, cpu_aot_read_env);
    atomic_store_explicit(&cpu_aot_enabled, enabled, memory_order_relaxed);
}

void swipterm_aot_get_stats(uint64_t *table_pages, uint64_t *table_blocks, uint64_t *decoded_pages,
                            uint64_t *bound_pages, uint64_t *bound_blocks, uint64_t *jit_blocks) {
    if (jit_blocks != NULL) {
        *jit_blocks = atomic_load_explicit(&cpu_aot_jit_blocks, memory_order_relaxed);
    }
    if (decoded_pages != NULL) {
        *decoded_pages = atomic_load_explicit(&cpu_aot_decoded_pages, memory_order_relaxed);
    }
    if (table_pages != NULL) {
        *table_pages = cpu_aot_page_count;
    }
    if (table_blocks != NULL) {
        *table_blocks = cpu_aot_block_count;
    }
    if (bound_pages != NULL) {
        *bound_pages = atomic_load_explicit(&cpu_aot_bound_pages, memory_order_relaxed);
    }
    if (bound_blocks != NULL) {
        *bound_blocks = atomic_load_explicit(&cpu_aot_bound_blocks, memory_order_relaxed);
    }
}

void swipterm_aot_get_family_stats(uint64_t *pages, uint64_t *blocks) {
    if (pages != NULL) {
        *pages = atomic_load_explicit(&cpu_aot_family_pages, memory_order_relaxed);
    }
    if (blocks != NULL) {
        *blocks = atomic_load_explicit(&cpu_aot_family_blocks, memory_order_relaxed);
    }
}

/* 0 = no table, 1 = usable, 2 = made by another emitter (ignored) */
static _Atomic int cpu_aot_state_value;

int swipterm_aot_table_state(void) {
    int state = atomic_load_explicit(&cpu_aot_state_value, memory_order_relaxed);
    if (state == 0 && cpu_aot_page_count != 0) {
        state = cpu_aot_abi == aot_abi() ? 1 : 2;
        atomic_store_explicit(&cpu_aot_state_value, state, memory_order_relaxed);
    }
    return state;
}

static bool cpu_aot_table_usable(void) {
    return swipterm_aot_table_state() == 1;
}

/* Family match: bind each recorded block wherever its exact instruction words occur in this page,
 * within the move its in-page branches allow. The filter rejects almost every index with one
 * bit test; a candidate is confirmed by the hash of all its words. */
static void cpu_aot_bind_family(ir_page_t *pg) {
    uint32_t count = cpu_aot_family_count;
    if (count == 0 || !cpu_aot_family_enabled) {
        return;
    }
    uint8_t el_world = (uint8_t)(pg->el | (pg->world << 4));
    uint64_t bound = 0;
    for (uint32_t i = 0; i + AOT_FAMILY_HEAD <= IR_PAGE_INSNS; ++i) {
        uint32_t head = aot_head_hash(&pg->words[i]);
        uint32_t bit = head & (AOT_FAMILY_BITS - 1U);
        if ((cpu_aot_family_bits[bit >> 3] & (1U << (bit & 7U))) == 0) {
            continue;
        }
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2U;
            if (cpu_aot_family[mid].head < head) {
                lo = mid + 1U;
            } else {
                hi = mid;
            }
        }
        for (uint32_t e = lo; e < count && cpu_aot_family[e].head == head; ++e) {
            const cpu_aot_family_t *f = &cpu_aot_family[e];
            int32_t move = (int32_t)i - (int32_t)f->start;
            if (f->traps != pg->traps || f->el_world != el_world || move < f->dmin || move > f->dmax ||
                i + f->len > IR_PAGE_INSNS || aot_body_hash(&pg->words[i], f->len) != f->body) {
                continue;
            }
            pg->insns[i].fast_offset = f->offset;
            pg->insns[i].heat = 0;
            ++bound;
            break;
        }
    }
    if (bound != 0) {
        atomic_fetch_add_explicit(&cpu_aot_family_pages, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&cpu_aot_family_blocks, bound, memory_order_relaxed);
    }
}

static void cpu_aot_bind(ir_page_t *pg) {
    atomic_fetch_add_explicit(&cpu_aot_decoded_pages, 1, memory_order_relaxed);
    if (cpu_aot_page_count == 0 || !swipterm_aot_is_enabled() || !cpu_aot_table_usable()) {
        return;
    }
    aot_key_t key = aot_page_key(pg);
    uint32_t lo = 0, hi = cpu_aot_page_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        const cpu_aot_page_t *entry = &cpu_aot_pages[mid];
        aot_key_t probe = {.hash = entry->hash, .el = entry->el, .world = entry->world,
                           .quarter = entry->quarter, .traps = entry->traps};
        int order = aot_key_cmp(&probe, &key);
        if (order == 0) {
            for (uint32_t b = 0; b < entry->count; ++b) {
                const cpu_aot_block_t *block = &cpu_aot_blocks[entry->first + b];
                if (block->index < IR_PAGE_INSNS) {
                    pg->insns[block->index].fast_offset = block->offset;
                    pg->insns[block->index].heat = 0;
                }
            }
            atomic_fetch_add_explicit(&cpu_aot_bound_pages, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&cpu_aot_bound_blocks, entry->count, memory_order_relaxed);
            return;
        }
        if (order < 0) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    cpu_aot_bind_family(pg);
}

/* ---- heat ---- */

/* Executions before the JIT compiles an entry (default JIT_HEAT). A recording run sets
 * SWIPTERM_JIT_HEAT=<1..255> higher so that only code that runs often enters the corpus: the table
 * is capped at AOT_CODE_LIMIT, and lukewarm blocks use that room for little speed. */
static uint8_t cpu_aot_heat(void) {
    static uint8_t heat;
    if (heat == 0) {
        const char *value = getenv("SWIPTERM_JIT_HEAT");
        long parsed = value != NULL ? strtol(value, NULL, 10) : 0;
        heat = parsed >= 1 && parsed <= 255 ? (uint8_t)parsed : (uint8_t)JIT_HEAT;
    }
    return heat;
}

/* ---- record ---- */

static struct {
    pthread_mutex_t lock;
    pthread_once_t once;
    _Atomic bool on;
    FILE *fp;
    uint64_t *seen;
    size_t capacity;
    size_t count;
} aot_rec = {.lock = PTHREAD_MUTEX_INITIALIZER, .once = PTHREAD_ONCE_INIT};

static void aot_record_close(void) {
    pthread_mutex_lock(&aot_rec.lock);
    if (aot_rec.fp != NULL) {
        fclose(aot_rec.fp);
        aot_rec.fp = NULL;
    }
    atomic_store_explicit(&aot_rec.on, false, memory_order_relaxed);
    pthread_mutex_unlock(&aot_rec.lock);
}

static void aot_record_init(void) {
    const char *path = getenv("SWIPTERM_AOT_RECORD");
    if (path == NULL || path[0] == '\0') {
        return;
    }
    FILE *fp = fopen(path, "ab");
    if (fp == NULL) {
        return;
    }
    if (ftell(fp) == 0) {
        fwrite(aot_record_magic, sizeof(aot_record_magic), 1, fp);
    }
    aot_rec.fp = fp;
    atomic_store_explicit(&aot_rec.on, true, memory_order_relaxed);
    atexit(aot_record_close);
}

static uint64_t aot_key_id(const aot_key_t *key, uint64_t tag) {
    uint64_t h = aot_mix(key->hash, ((uint64_t)key->el << 8) | key->world | ((uint64_t)key->quarter << 16) |
                                         ((uint64_t)key->traps << 24));
    return aot_mix(h, tag) | 1ULL;
}

/* Returns true when the id was new. Caller holds aot_rec.lock. */
static bool aot_seen_insert(uint64_t id) {
    if (aot_rec.count * 2U >= aot_rec.capacity) {
        size_t capacity = aot_rec.capacity == 0 ? 4096 : aot_rec.capacity * 2U;
        uint64_t *grown = calloc(capacity, sizeof(*grown));
        for (size_t i = 0; i < aot_rec.capacity; ++i) {
            uint64_t v = aot_rec.seen[i];
            for (size_t s = v & (capacity - 1U); v != 0; s = (s + 1U) & (capacity - 1U)) {
                if (grown[s] == 0) {
                    grown[s] = v;
                    break;
                }
            }
        }
        free(aot_rec.seen);
        aot_rec.seen = grown;
        aot_rec.capacity = capacity;
    }
    for (size_t s = id & (aot_rec.capacity - 1U);; s = (s + 1U) & (aot_rec.capacity - 1U)) {
        if (aot_rec.seen[s] == id) {
            return false;
        }
        if (aot_rec.seen[s] == 0) {
            aot_rec.seen[s] = id;
            ++aot_rec.count;
            return true;
        }
    }
}

static void cpu_aot_record(const ir_page_t *pg, uint32_t index) {
    atomic_fetch_add_explicit(&cpu_aot_jit_blocks, 1, memory_order_relaxed);
    pthread_once(&aot_rec.once, aot_record_init);
    if (!atomic_load_explicit(&aot_rec.on, memory_order_relaxed)) {
        return;
    }
    aot_key_t key = aot_page_key(pg);
    pthread_mutex_lock(&aot_rec.lock);
    if (aot_rec.fp != NULL) {
        if (aot_seen_insert(aot_key_id(&key, 0))) {
            uint32_t tag = AOT_RECORD_PAGE;
            fwrite(&tag, sizeof(tag), 1, aot_rec.fp);
            fwrite(&key, sizeof(key), 1, aot_rec.fp);
            fwrite(pg->words, sizeof(pg->words[0]), IR_PAGE_INSNS, aot_rec.fp);
        }
        if (aot_seen_insert(aot_key_id(&key, 1ULL + index))) {
            uint32_t tag = AOT_RECORD_BLOCK;
            fwrite(&tag, sizeof(tag), 1, aot_rec.fp);
            fwrite(&key, sizeof(key), 1, aot_rec.fp);
            fwrite(&index, sizeof(index), 1, aot_rec.fp);
        }
        fflush(aot_rec.fp);
    }
    pthread_mutex_unlock(&aot_rec.lock);
}

/* ---- generate ---- */

typedef struct aot_gen_page {
    aot_key_t key;
    uint32_t words[IR_PAGE_INSNS];
} aot_gen_page_t;

typedef struct aot_gen_wanted {
    aot_key_t key;
    uint32_t index;
} aot_gen_wanted_t;

typedef struct aot_gen_block {
    uint32_t index;
    uint32_t end;
    int16_t dmin, dmax;
    uint32_t nwords;
    uint32_t *words;
    jit_reloc_t *relocs;
    uint32_t nrelocs;
} aot_gen_block_t;

typedef struct aot_gen {
    aot_gen_page_t *pages;
    size_t npages, cap_pages;
    aot_gen_wanted_t *wanted;
    size_t nwanted, cap_wanted;
} aot_gen_t;

static int aot_page_sort(const void *a, const void *b) {
    return aot_key_cmp(&((const aot_gen_page_t *)a)->key, &((const aot_gen_page_t *)b)->key);
}

static int aot_wanted_sort(const void *a, const void *b) {
    const aot_gen_wanted_t *x = a, *y = b;
    int order = aot_key_cmp(&x->key, &y->key);
    if (order != 0) {
        return order;
    }
    return x->index < y->index ? -1 : (x->index > y->index ? 1 : 0);
}

static int aot_reloc_sort(const void *a, const void *b) {
    const jit_reloc_t *x = a, *y = b;
    return x->word < y->word ? -1 : (x->word > y->word ? 1 : 0);
}

typedef struct aot_gen_family {
    cpu_aot_family_t f;
    uint32_t id;   /* label of the block's code */
} aot_gen_family_t;

static int aot_family_sort(const void *a, const void *b) {
    const cpu_aot_family_t *x = &((const aot_gen_family_t *)a)->f, *y = &((const aot_gen_family_t *)b)->f;
    if (x->head != y->head) {
        return x->head < y->head ? -1 : 1;
    }
    if (x->traps != y->traps) {
        return x->traps < y->traps ? -1 : 1;
    }
    if (x->el_world != y->el_world) {
        return x->el_world < y->el_world ? -1 : 1;
    }
    return x->start < y->start ? -1 : (x->start > y->start ? 1 : 0);
}

/* How far a block may move: it must stay inside the page, and every branch target it compiled as
 * in-page (an IR index) must stay inside the page too. Targets it compiled as out-of-page go
 * through cross_probe, which also handles a target that lands in the same page. */
static void aot_gen_moves(const jit_t *j, int16_t *dmin, int16_t *dmax) {
    int32_t lo = -(int32_t)j->start;
    int32_t hi = (int32_t)IR_PAGE_INSNS - (int32_t)j->end;
    if (j->inpage_hi >= 0) {
        lo = lo > -(j->inpage_lo / 4) ? lo : -(j->inpage_lo / 4);
        int32_t up = (VMM_PAGE_SIZE - 4 - j->inpage_hi) / 4;
        hi = hi < up ? hi : up;
    }
    *dmin = (int16_t)lo;
    *dmax = (int16_t)hi;
}

static bool aot_gen_read(aot_gen_t *g, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    char magic[8];
    if (fread(magic, sizeof(magic), 1, fp) != 1 || memcmp(magic, aot_record_magic, sizeof(magic)) != 0) {
        fclose(fp);
        return false;
    }
    for (;;) {
        uint32_t tag;
        if (fread(&tag, sizeof(tag), 1, fp) != 1) {
            break;
        }
        aot_key_t key;
        if (fread(&key, sizeof(key), 1, fp) != 1) {
            break;
        }
        key.quarter = 0;
        if (tag == AOT_RECORD_PAGE) {
            if (g->npages == g->cap_pages) {
                g->cap_pages = g->cap_pages == 0 ? 1024 : g->cap_pages * 2U;
                g->pages = realloc(g->pages, g->cap_pages * sizeof(*g->pages));
            }
            aot_gen_page_t *page = &g->pages[g->npages];
            page->key = key;
            if (fread(page->words, sizeof(page->words), 1, fp) != 1) {
                break;
            }
            ++g->npages;
        } else if (tag == AOT_RECORD_BLOCK) {
            uint32_t index;
            if (fread(&index, sizeof(index), 1, fp) != 1) {
                break;
            }
            if (g->nwanted == g->cap_wanted) {
                g->cap_wanted = g->cap_wanted == 0 ? 4096 : g->cap_wanted * 2U;
                g->wanted = realloc(g->wanted, g->cap_wanted * sizeof(*g->wanted));
            }
            g->wanted[g->nwanted++] = (aot_gen_wanted_t){.key = key, .index = index};
        } else {
            break;
        }
    }
    fclose(fp);
    return true;
}

static void aot_gen_free_block(aot_gen_block_t *block) {
    free(block->words);
    free(block->relocs);
}

/* Emits one block as assembler text. Block ids are global and name the labels. */
static void aot_gen_write_block(FILE *out, uint32_t id, const aot_gen_block_t *block) {
    fprintf(out, ".p2align 4\nLaot_%u:\n", id);
    uint32_t next = 0;
    uint32_t run = 0;
    for (uint32_t w = 0; w < block->nwords; ++w) {
        if (next < block->nrelocs && block->relocs[next].word == w) {
            const jit_reloc_t *r = &block->relocs[next++];
            if (run != 0) {
                fputc('\n', out);
                run = 0;
            }
            const char *op = r->link ? "bl" : "b";
            if (r->kind == JIT_RELOC_FAST) {
                fprintf(out, "%s Lcpu_fast_base+0x%x\n", op, r->value);
            } else {
                static const char *const names[JIT_SYM_COUNT] = {
                    [JIT_SYM_TIMER_TICKS] = "_vmm_timer_ticks",
                    [JIT_SYM_WFE_NOTIFY_WRITE] = "_vmm_vcpu_wfe_notify_write",
                    [JIT_SYM_FP_ENTER_GUEST_SLOW] = "_cpu_fp_enter_guest_slow",
                };
                fprintf(out, "%s %s\n", op, names[r->value]);
            }
            continue;
        }
        fprintf(out, run == 0 ? ".word 0x%08x" : ",0x%08x", block->words[w]);
        if (++run == 8) {
            fputc('\n', out);
            run = 0;
        }
    }
    if (run != 0) {
        fputc('\n', out);
    }
}

int swipterm_aot_generate(const char *const *record_paths, size_t record_count, const char *out_dir,
                          swipterm_aot_gen_stats_t *stats) {
    aot_gen_t g = {0};
    for (size_t i = 0; i < record_count; ++i) {
        if (!aot_gen_read(&g, record_paths[i])) {
            fprintf(stderr, "aot: cannot read record %s\n", record_paths[i]);
            return 1;
        }
    }
    qsort(g.pages, g.npages, sizeof(*g.pages), aot_page_sort);
    qsort(g.wanted, g.nwanted, sizeof(*g.wanted), aot_wanted_sort);
    size_t unique = 0;
    for (size_t i = 0; i < g.npages; ++i) {
        if (unique == 0 || aot_key_cmp(&g.pages[unique - 1].key, &g.pages[i].key) != 0) {
            g.pages[unique++] = g.pages[i];
        }
    }
    g.npages = unique;
    unique = 0;
    for (size_t i = 0; i < g.nwanted; ++i) {
        if (unique == 0 || aot_wanted_sort(&g.wanted[unique - 1], &g.wanted[i]) != 0) {
            g.wanted[unique++] = g.wanted[i];
        }
    }
    g.nwanted = unique;
    swipterm_aot_gen_stats_t local = {.pages_recorded = g.npages, .blocks_recorded = g.nwanted};

    char path[1024];
    snprintf(path, sizeof(path), "%s/aot_blocks.inc.tmp", out_dir);
    FILE *blocks_out = fopen(path, "w");
    snprintf(path, sizeof(path), "%s/aot_table.inc.tmp", out_dir);
    FILE *table_out = fopen(path, "w");
    if (blocks_out == NULL || table_out == NULL) {
        fprintf(stderr, "aot: cannot write into %s\n", out_dir);
        return 1;
    }

    jit_work_t *work = malloc(sizeof(*work));
    ir_page_t *pg = aligned_alloc(64, (sizeof(ir_page_t) + 63U) & ~63UL);
    jit_reloc_t *relocs = malloc(JIT_CODE_WORDS * sizeof(*relocs));
    uint32_t next_id = 0;
    uint32_t emitted_pages = 0;
    uint64_t code_bytes = 0;
    uint32_t total_blocks = 0;
    char *table_pages_text = NULL, *table_blocks_text = NULL;
    size_t table_pages_len = 0, table_blocks_len = 0;
    FILE *pages_mem = open_memstream(&table_pages_text, &table_pages_len);
    FILE *blocks_mem = open_memstream(&table_blocks_text, &table_blocks_len);
    aot_gen_family_t *family = NULL;
    size_t nfamily = 0, cap_family = 0;
    size_t w_start = 0;
    bool full = false;
    for (size_t p = 0; p < g.npages && !full; ++p) {
        aot_gen_page_t *src = &g.pages[p];
        while (w_start < g.nwanted && aot_key_cmp(&g.wanted[w_start].key, &src->key) < 0) {
            ++w_start;
        }
        size_t w_end = w_start;
        while (w_end < g.nwanted && aot_key_cmp(&g.wanted[w_end].key, &src->key) == 0) {
            ++w_end;
        }
        memset(pg, 0, sizeof(*pg));
        pg->el = src->key.el;
        pg->world = src->key.world;
        pg->traps = src->key.traps;
        pg->hva_page = (uintptr_t)src->words;
        pg->pa_page = (uint64_t)src->key.quarter << 12;
        decode_page(pg, false);
        if (pg->hash != src->key.hash) {
            fprintf(stderr, "aot: page hash mismatch, record is corrupt\n");
            return 1;
        }
        size_t nwant = w_end - w_start;
        aot_gen_block_t *blocks = calloc(nwant, sizeof(*blocks));
        uint32_t nblocks = 0;
        for (size_t k = w_start; k < w_end; ++k) {
            uint32_t index = g.wanted[k].index;
            if (index >= IR_PAGE_INSNS) {
                continue;
            }
            jit_t j = {.w = work, .pg = pg, .start = index, .aot = true, .rx = 0x100000000ULL,
                       .relocs = relocs, .reloc_cap = JIT_CODE_WORDS};
            uint32_t words = jit_compile(&j);
            if (words == 0) {
                ++local.blocks_skipped;
                continue;
            }
            aot_gen_block_t *b = &blocks[nblocks++];
            b->index = index;
            b->end = j.end;
            aot_gen_moves(&j, &b->dmin, &b->dmax);
            b->nwords = words;
            b->words = malloc(words * sizeof(uint32_t));
            memcpy(b->words, work->code, words * sizeof(uint32_t));
            b->nrelocs = j.nrelocs;
            b->relocs = malloc((j.nrelocs + 1U) * sizeof(jit_reloc_t));
            memcpy(b->relocs, relocs, j.nrelocs * sizeof(jit_reloc_t));
            qsort(b->relocs, b->nrelocs, sizeof(jit_reloc_t), aot_reloc_sort);
        }
        uint64_t page_bytes = 0;
        for (uint32_t b = 0; b < nblocks; ++b) {
            page_bytes += ((uint64_t)blocks[b].nwords * 4U + 15U) & ~15ULL;
        }
        if (nblocks != 0 && code_bytes + page_bytes > AOT_CODE_LIMIT) {
            full = true;
        } else if (nblocks != 0) {
            uint32_t base = next_id;
            for (uint32_t b = 0; b < nblocks; ++b) {
                aot_gen_write_block(blocks_out, base + b, &blocks[b]);
                fprintf(blocks_mem, ".long %u\n.long Laot_%u-Lcpu_fast_base\n", blocks[b].index, base + b);
                uint32_t len = blocks[b].end - blocks[b].index;
                if (len < AOT_FAMILY_HEAD) {
                    continue;
                }
                if (nfamily == cap_family) {
                    cap_family = cap_family == 0 ? 4096 : cap_family * 2U;
                    family = realloc(family, cap_family * sizeof(*family));
                }
                family[nfamily++] = (aot_gen_family_t){
                    .f = {.head = aot_head_hash(&src->words[blocks[b].index]),
                          .traps = src->key.traps,
                          .body = aot_body_hash(&src->words[blocks[b].index], len),
                          .start = (uint16_t)blocks[b].index,
                          .len = (uint8_t)len,
                          .el_world = (uint8_t)(src->key.el | (src->key.world << 4)),
                          .dmin = blocks[b].dmin,
                          .dmax = blocks[b].dmax},
                    .id = base + b};
            }
            fprintf(pages_mem, ".quad 0x%016llx\n.byte %u,%u\n.short %u\n.long %u,%u,%u\n",
                    (unsigned long long)src->key.hash, src->key.el, src->key.world, src->key.quarter,
                    src->key.traps, total_blocks, nblocks);
            next_id += nblocks;
            total_blocks += nblocks;
            code_bytes += page_bytes;
            ++emitted_pages;
        }
        for (uint32_t b = 0; b < nblocks; ++b) {
            aot_gen_free_block(&blocks[b]);
        }
        free(blocks);
        w_start = w_end;
    }
    fclose(pages_mem);
    fclose(blocks_mem);
    fprintf(table_out, ".section __TEXT,__const\n.p2align 3\n");
    fprintf(table_out, ".globl _cpu_aot_pages\n.private_extern _cpu_aot_pages\n_cpu_aot_pages:\n");
    fwrite(table_pages_text, 1, table_pages_len, table_out);
    fprintf(table_out, ".quad 0,0,0\n");
    fprintf(table_out, ".globl _cpu_aot_blocks\n.private_extern _cpu_aot_blocks\n_cpu_aot_blocks:\n");
    fwrite(table_blocks_text, 1, table_blocks_len, table_out);
    fprintf(table_out, ".long 0,0\n");
    fprintf(table_out, ".p2align 2\n.globl _cpu_aot_page_count\n.private_extern _cpu_aot_page_count\n_cpu_aot_page_count:\n.long %u\n",
            emitted_pages);
    fprintf(table_out, ".globl _cpu_aot_block_count\n.private_extern _cpu_aot_block_count\n_cpu_aot_block_count:\n.long %u\n",
            total_blocks);
    qsort(family, nfamily, sizeof(*family), aot_family_sort);
    uint8_t *bits = calloc(AOT_FAMILY_BITS / 8U, 1);
    fprintf(table_out, ".p2align 3\n.globl _cpu_aot_family\n.private_extern _cpu_aot_family\n_cpu_aot_family:\n");
    for (size_t i = 0; i < nfamily; ++i) {
        const cpu_aot_family_t *f = &family[i].f;
        uint32_t bit = f->head & (AOT_FAMILY_BITS - 1U);
        bits[bit >> 3] |= (uint8_t)(1U << (bit & 7U));
        fprintf(table_out, ".long %u,%u\n.quad 0x%016llx\n.long Laot_%u-Lcpu_fast_base\n.short %u\n.byte %u,%u\n.short %d,%d\n.long 0\n",
                f->head, f->traps, (unsigned long long)f->body, family[i].id, f->start, f->len, f->el_world, f->dmin,
                f->dmax);
    }
    fprintf(table_out, ".quad 0,0,0,0\n.p2align 2\n.globl _cpu_aot_family_count\n.private_extern _cpu_aot_family_count\n_cpu_aot_family_count:\n.long %zu\n",
            nfamily);
    fprintf(table_out, ".globl _cpu_aot_family_bits\n.private_extern _cpu_aot_family_bits\n_cpu_aot_family_bits:\n");
    for (uint32_t i = 0; i < AOT_FAMILY_BITS / 8U; i += 8U) {
        uint64_t v;
        memcpy(&v, &bits[i], sizeof(v));
        fprintf(table_out, ".quad 0x%llx\n", (unsigned long long)v);
    }
    free(bits);
    free(family);
    local.family_blocks = nfamily;
    fclose(blocks_out);
    fclose(table_out);
    char abi_path[1024];
    snprintf(abi_path, sizeof(abi_path), "%s/aot_abi.inc", out_dir);
    FILE *abi_out = fopen(abi_path, "w");
    if (abi_out != NULL) {
        fprintf(abi_out, ".section __TEXT,__const\n.p2align 2\n.globl _cpu_aot_abi\n.private_extern _cpu_aot_abi\n_cpu_aot_abi:\n.long %u\n", aot_abi());
        fclose(abi_out);
    }
    free(table_pages_text);
    free(table_blocks_text);
    free(work);
    free(pg);
    free(relocs);
    free(g.pages);
    free(g.wanted);
    char from[1024], to[1024];
    snprintf(from, sizeof(from), "%s/aot_blocks.inc.tmp", out_dir);
    snprintf(to, sizeof(to), "%s/aot_blocks.inc", out_dir);
    rename(from, to);
    snprintf(from, sizeof(from), "%s/aot_table.inc.tmp", out_dir);
    snprintf(to, sizeof(to), "%s/aot_table.inc", out_dir);
    rename(from, to);
    local.pages_emitted = emitted_pages;
    local.blocks_emitted = total_blocks;
    local.code_bytes = code_bytes;
    if (stats != NULL) {
        *stats = local;
    }
    return 0;
}
