/*
 * aot_gen: turn JIT recordings into AOT assembler inputs.
 *
 *   aot_gen <out_dir> <record>...
 *
 * Writes <out_dir>/aot_blocks.inc and <out_dir>/aot_table.inc. Point <out_dir> at build/generated,
 * delete build/macosx|iphoneos|iphonesimulator/VMM/cpu/cpu_fast_arm64.S.o, then rebuild the library.
 *
 * [PROTOCOL]: Update this header on change, then check CLAUDE.md
 */

#include <stdio.h>
#include <stdlib.h>

#include "swipterm.h"

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <out_dir> <record>...\n", argv[0]);
        return 2;
    }
    swipterm_aot_gen_stats_t stats = {0};
    int status = swipterm_aot_generate((const char *const *)&argv[2], (size_t)argc - 2, argv[1], &stats);
    if (status != 0) {
        return status;
    }
    printf("pages recorded %llu, blocks recorded %llu\n", (unsigned long long)stats.pages_recorded,
           (unsigned long long)stats.blocks_recorded);
    printf("pages emitted %llu, blocks emitted %llu, blocks skipped %llu, code %.2f MiB, family entries %llu\n",
           (unsigned long long)stats.pages_emitted, (unsigned long long)stats.blocks_emitted,
           (unsigned long long)stats.blocks_skipped, (double)stats.code_bytes / (1024.0 * 1024.0),
           (unsigned long long)stats.family_blocks);
    return 0;
}
