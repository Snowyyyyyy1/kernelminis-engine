#include "runtime.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

extern uint8_t image_data_start[] __asm("section$start$__KERNEL$__data");
extern uint8_t image_data_end[] __asm("section$end$__KERNEL$__data");
extern uint8_t image_bss_start[] __asm("section$start$__KERNEL$__bss");
extern uint8_t image_bss_end[] __asm("section$end$__KERNEL$__bss");

static void *image_snapshot;

int image_reset(void) {
    size_t data_size = (size_t)(image_data_end - image_data_start);
    size_t bss_size = (size_t)(image_bss_end - image_bss_start);
    if (image_snapshot == NULL) {
        image_snapshot = malloc(data_size);
        if (image_snapshot == NULL) {
            return ENOMEM;
        }
        memcpy(image_snapshot, image_data_start, data_size);
        return 0;
    }
    memcpy(image_data_start, image_snapshot, data_size);
    memset(image_bss_start, 0, bss_size);
    return 0;
}
