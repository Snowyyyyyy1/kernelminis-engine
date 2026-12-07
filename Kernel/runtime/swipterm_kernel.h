#ifndef SWIPTERM_KERNEL_H
#define SWIPTERM_KERNEL_H

#include <stdint.h>

// run, poll and wait return a set of these. After SWIPTERM_KERNEL_STOP the CPU must return from
// swipterm_kernel.run on its original stack, making no further host calls.
#define SWIPTERM_KERNEL_TRAP (1U << 0)
#define SWIPTERM_KERNEL_INTERRUPT (1U << 1)
#define SWIPTERM_KERNEL_STOP (1U << 2)

typedef struct swipterm_kernel_cpu swipterm_kernel_cpu;

// Same layout as the arm64 struct user_pt_regs. Only NZCV and SS of pstate are interpreted.
// With SS set, run executes at most one instruction, then traps with EC 0x32 and clears SS;
// any other return leaves SS unchanged, including SVC.
typedef struct swipterm_kernel_regs {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
} swipterm_kernel_regs;

// v, fpsr and fpcr have the layout of the arm64 struct user_fpsimd_state.
typedef struct swipterm_kernel_thread {
    uint64_t v[64];
    uint32_t fpsr;
    uint32_t fpcr;
    uint32_t reserved[2];
    uint64_t tpidr_el0;
    uint64_t tpidrro_el0;
} swipterm_kernel_thread;

typedef struct swipterm_kernel_trap {
    uint64_t esr;
    uint64_t far;
} swipterm_kernel_trap;

// Every function must be called on the host thread that entered swipterm_kernel.run for cpu.
// run, poll and wait also block while the machine is suspended. A signal handler may call poll if it
// did not interrupt another host call.
typedef struct swipterm_kernel_host {
    uint32_t (*run)(swipterm_kernel_cpu *cpu, swipterm_kernel_regs *regs, swipterm_kernel_trap *trap);
    uint32_t (*poll)(swipterm_kernel_cpu *cpu);
    uint32_t (*wait)(swipterm_kernel_cpu *cpu);

    void (*load_thread)(swipterm_kernel_cpu *cpu, const swipterm_kernel_thread *thread);
    void (*save_thread)(swipterm_kernel_cpu *cpu, swipterm_kernel_thread *thread);

    // Page tables use guest physical addresses. Switching does not invalidate the TLB.
    void (*set_ttbr0)(swipterm_kernel_cpu *cpu, uint64_t ttbr0);
    // TLB invalidation only affects the calling CPU. Faults are never cached, so granting access needs none.
    void (*flush_tlb_all)(swipterm_kernel_cpu *cpu);
    void (*flush_tlb_asid)(swipterm_kernel_cpu *cpu, uint64_t asid);
    void (*flush_tlb_range)(swipterm_kernel_cpu *cpu, uint64_t asid, uint64_t start, uint64_t size);
    // Affects every CPU and is complete on return.
    void (*flush_icache)(swipterm_kernel_cpu *cpu, uint64_t pa, uint64_t size);

    uint64_t (*read_mmio)(swipterm_kernel_cpu *cpu, uint64_t pa, uint32_t size);
    void (*write_mmio)(swipterm_kernel_cpu *cpu, uint64_t pa, uint32_t size, uint64_t value);

    // Matches CNTVCT_EL0 as read by EL0.
    uint64_t (*read_counter)(swipterm_kernel_cpu *cpu);
    // Asserts the "swipterm,timer" interrupt from the device tree while counter >= deadline.
    // UINT64_MAX disarms it.
    void (*set_timer)(swipterm_kernel_cpu *cpu, uint64_t deadline);

    // encoding is the arm64 sys_reg() value of an EL1 ID register, CTR_EL0 or DCZID_EL0.
    uint64_t (*read_id_register)(swipterm_kernel_cpu *cpu, uint32_t encoding);

    // Enters swipterm_kernel.run for an offline CPU on a new thread. Returns 0 or a negative Linux errno.
    int32_t (*start_cpu)(swipterm_kernel_cpu *cpu, uint32_t cpu_id);
    // Every CPU, including the caller, subsequently receives SWIPTERM_KERNEL_STOP.
    void (*power_off)(swipterm_kernel_cpu *cpu);
    void (*reboot)(swipterm_kernel_cpu *cpu);
} swipterm_kernel_host;

typedef struct swipterm_kernel_machine {
    const swipterm_kernel_host *host;
    void *ram;
    uint64_t ram_pa;
    uint64_t ram_size;
    uint64_t fdt_pa;
    uint64_t counter_frequency;
    // GICv2 registers for read_mmio and write_mmio, and the INTID of the timer.
    uint64_t gic_distributor_pa;
    uint64_t gic_cpu_interface_pa;
    uint32_t timer_interrupt;
    uint32_t cpu_count;
} swipterm_kernel_machine;

typedef struct swipterm_kernel {
    // TTBR1 walks are always disabled. TG0 must select 4 KiB or 16 KiB pages.
    uint64_t tcr_el1;
    uint64_t mair_el1;

    // machine stays valid until destroy. Returns NULL on failure, in which case destroy is not called.
    void *(*create)(const swipterm_kernel_machine *machine);
    // CPU 0 starts first. Returning takes the CPU offline; the machine powers off with the last one.
    void (*run)(void *kernel, swipterm_kernel_cpu *cpu, uint32_t cpu_id);
    // Called on arbitrary threads, possibly with machine locks held, when a CPU has to call
    // poll. It must not block or make host calls.
    void (*interrupt)(void *kernel, uint32_t cpu_id);
    // Called on arbitrary threads, possibly repeatedly and with machine locks held, when the machine is
    // suspended or has stopped. Every CPU must then call poll, including those that have not entered run
    // yet and those executing code that never does. It must not block or make host calls.
    void (*preempt)(void *kernel);
    // Called after every CPU has returned from run.
    void (*destroy)(void *kernel);

    // A newc cpio archive appended to the initramfs.
    const uint8_t *modules_start;
    const uint8_t *modules_end;
} swipterm_kernel;

#endif
