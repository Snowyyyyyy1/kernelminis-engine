#ifndef SWIPTERM_HOST_FUNCTIONS_H
#define SWIPTERM_HOST_FUNCTIONS_H

#define HOST_FUNCTIONS(X)                                                      \
    X(console_write) X(counter) X(realtime_ns) X(random) X(map) X(unmap)       \
    X(cpu_start) X(cpu_kick) X(cpu_wait) X(cpu_exit) X(timer_set)              \
    X(halt) X(restart)                                                         \
    X(mmio_read) X(mmio_write)                                                 \
    X(irq_poll) X(irq_unmask) X(irq_eoi) X(irq_set_target)                     \
    X(set_ttbr0) X(tlb_flush_all) X(tlb_flush_asid) X(tlb_flush_range)         \
    X(icache_flush) X(el0_run) X(el0_load) X(el0_save) X(id_register)

#endif
