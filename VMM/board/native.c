#include "board_internal.h"

#include "../common/linux_errno.h"
#include "../cpu/cpu_internal.h"
#include "../mmu/mmu.h"

#include <errno.h>
#include <string.h>

enum : uint64_t {
    PSTATE_NZCV = 0xF0000000ULL,
    PSTATE_SS = 1ULL << 21,
    TCR_EPD1 = 1ULL << 23,
    CNTKCTL_EL0_COUNTERS = 3ULL,
    CPACR_FPEN = 3ULL << 20,
    // RES1 | MSCEn | UCI | SPAN | nTWE | nTWI | UCT | DZE | I | SA0 | SA | C | M
    SCTLR_USER = 0x30D00800ULL | (1ULL << 33) | (1ULL << 26) | (1ULL << 23) | (1ULL << 18) | (1ULL << 16) | (1ULL << 15) |
                 (1ULL << 14) | (1ULL << 12) | (1ULL << 4) | (1ULL << 3) | (1ULL << 2) | (1ULL << 0),
};

static_assert(sizeof(swipterm_kernel_regs) == 272);
static_assert(sizeof(((swipterm_kernel_thread *)0)->v) == sizeof(((vcpu_t *)0)->v));

static vcpu_t *native_cpu(swipterm_kernel_cpu *cpu) {
    return (vcpu_t *)cpu;
}

static uint32_t pending_events(vcpu_t *cpu) {
    return vcpu_irq_deliverable(cpu) != 0 ? SWIPTERM_KERNEL_INTERRUPT : 0;
}

static uint32_t host_run(swipterm_kernel_cpu *handle, swipterm_kernel_regs *regs, swipterm_kernel_trap *trap) {
    vcpu_t *cpu = native_cpu(handle);
    memcpy(cpu->x, regs->x, sizeof(regs->x));
    cpu->sp_el[0] = regs->sp;
    cpu->pc = regs->pc;
    cpu->nzcv = (uint32_t)(regs->pstate & PSTATE_NZCV);
    cpu->excl_valid = false;
    cpu->excl_hva = 0;
    cpu->exit.kind = VCPU_EXIT_NONE;

    bool running;
    while ((running = vmm_vcpu_checkpoint(cpu)) && cpu->exit.kind == VCPU_EXIT_NONE) {
        if ((regs->pstate & PSTATE_SS) != 0) {
            vcpu_step(cpu);
        } else {
            vcpu_run(cpu);
        }
    }

    memcpy(regs->x, cpu->x, sizeof(regs->x));
    regs->sp = cpu->sp_el[0];
    regs->pc = cpu->pc;
    regs->pstate = (regs->pstate & ~PSTATE_NZCV) | (cpu->nzcv & PSTATE_NZCV);
    if (!running) {
        return SWIPTERM_KERNEL_STOP;
    }
    if (cpu->exit.kind == VCPU_EXIT_IRQ) {
        return SWIPTERM_KERNEL_INTERRUPT;
    }
    if (cpu->exit.esr >> 26 == 0x32U) {
        regs->pstate &= ~PSTATE_SS;
    }
    *trap = (swipterm_kernel_trap){.esr = cpu->exit.esr, .far = cpu->exit.far};
    return SWIPTERM_KERNEL_TRAP;
}

static uint32_t host_poll(swipterm_kernel_cpu *handle) {
    vcpu_t *cpu = native_cpu(handle);
    return vmm_vcpu_checkpoint_ext(cpu, true) ? pending_events(cpu) : SWIPTERM_KERNEL_STOP;
}

static uint32_t host_wait(swipterm_kernel_cpu *handle) {
    vcpu_t *cpu = native_cpu(handle);
    cpu_pool_trim(cpu_pool(cpu), cpu);
    while (vmm_vcpu_checkpoint(cpu)) {
        uint32_t events = pending_events(cpu);
        if (events != 0) {
            return events;
        }
        vmm_vcpu_wfi(cpu);
    }
    return SWIPTERM_KERNEL_STOP;
}

static void host_load_thread(swipterm_kernel_cpu *handle, const swipterm_kernel_thread *thread) {
    vcpu_t *cpu = native_cpu(handle);
    memcpy(cpu->v, thread->v, sizeof(cpu->v));
    cpu->fpsr = thread->fpsr & CPU_FPSR_MASK;
    cpu->fpcr = thread->fpcr & CPU_FPCR_MASK;
    cpu->tpidr_el0 = thread->tpidr_el0;
    cpu->tpidrro_el0 = thread->tpidrro_el0;
}

static void host_save_thread(swipterm_kernel_cpu *handle, swipterm_kernel_thread *thread) {
    const vcpu_t *cpu = native_cpu(handle);
    memcpy(thread->v, cpu->v, sizeof(cpu->v));
    thread->fpsr = cpu->fpsr;
    thread->fpcr = cpu->fpcr;
    thread->tpidr_el0 = cpu->tpidr_el0;
    thread->tpidrro_el0 = cpu->tpidrro_el0;
}

static void host_set_ttbr0(swipterm_kernel_cpu *handle, uint64_t ttbr0) {
    vcpu_t *cpu = native_cpu(handle);
    cpu->ttbr0_el1 = ttbr0;
    mmu_update_asid_salt(cpu);
}

static void host_flush_tlb_all(swipterm_kernel_cpu *handle) {
    mmu_tlbi(native_cpu(handle), (vmm_tlbi_t){.all_asids = true, .target = VMM_TLBI_GUEST}, false);
}

static void host_flush_tlb_asid(swipterm_kernel_cpu *handle, uint64_t asid) {
    mmu_tlbi(native_cpu(handle), (vmm_tlbi_t){.asid = (uint16_t)asid, .target = VMM_TLBI_GUEST}, false);
}

static void host_flush_tlb_range(swipterm_kernel_cpu *handle, uint64_t asid, uint64_t start, uint64_t size) {
    if (size == 0) {
        return;
    }
    uint64_t first = start >> VMM_PAGE_SHIFT;
    uint64_t last = (start + size - 1U) >> VMM_PAGE_SHIFT;
    mmu_tlbi(native_cpu(handle),
             (vmm_tlbi_t){.va = start, .pages = last - first + 1U, .asid = (uint16_t)asid, .target = VMM_TLBI_GUEST},
             false);
}

static void host_flush_icache(swipterm_kernel_cpu *handle, uint64_t pa, uint64_t size) {
    vcpu_t *cpu = native_cpu(handle);
    if (size == 0 || !mmu_gpa_to_hva(cpu->vm, pa, size)) {
        return;
    }
    cpu_pool_t *pool = cpu_pool(cpu);
    uint64_t epoch = 0;
    for (uint64_t page = pa & ~(uint64_t)VMM_PAGE_MASK; page < pa + size; page += VMM_PAGE_SIZE) {
        uint64_t retired = cpu_pool_retire_pa(pool, page);
        if (retired > epoch) {
            epoch = retired;
        }
    }
    if (epoch != 0) {
        cpu_qs_wait(pool, cpu, epoch);
    }
}

static uint64_t host_read_mmio(swipterm_kernel_cpu *handle, uint64_t pa, uint32_t size) {
    return vmm_mmio_read(native_cpu(handle), pa, size);
}

static void host_write_mmio(swipterm_kernel_cpu *handle, uint64_t pa, uint32_t size, uint64_t value) {
    vmm_mmio_write(native_cpu(handle), pa, size, value);
}

static uint64_t host_read_counter(swipterm_kernel_cpu *handle) {
    return vmm_timer_cntvct(native_cpu(handle)->vm);
}

static void host_set_timer(swipterm_kernel_cpu *handle, uint64_t deadline) {
    vcpu_t *cpu = native_cpu(handle);
    vmm_timer_write(cpu, &cpu->timers[VCPU_TIMER_VIRT].cval, deadline);
}

static uint64_t host_read_id_register(swipterm_kernel_cpu *handle, uint32_t encoding) {
    return cpu_id_register(native_cpu(handle), encoding);
}

static int32_t host_start_cpu(swipterm_kernel_cpu *handle, uint32_t cpu_id) {
    vmm_machine_t *vm = native_cpu(handle)->vm;
    if (cpu_id >= vm->cpu_count) {
        return -LINUX_EINVAL;
    }
    switch (vmm_cpu_on(vm, cpu_id, 0, 0)) {
    case VMM_CPU_ON_SUCCESS: return 0;
    case VMM_CPU_ON_ALREADY_ON: return -LINUX_EBUSY;
    case VMM_CPU_ON_FAILED: return -LINUX_EAGAIN;
    }
}

static void host_power_off(swipterm_kernel_cpu *handle) {
    vmm_power_off(native_cpu(handle)->vm, false);
}

static void host_restart(swipterm_kernel_cpu *handle) {
    vmm_power_off(native_cpu(handle)->vm, true);
}

static const swipterm_kernel_host native_host = {
    .run = host_run,
    .poll = host_poll,
    .wait = host_wait,
    .load_thread = host_load_thread,
    .save_thread = host_save_thread,
    .set_ttbr0 = host_set_ttbr0,
    .flush_tlb_all = host_flush_tlb_all,
    .flush_tlb_asid = host_flush_tlb_asid,
    .flush_tlb_range = host_flush_tlb_range,
    .flush_icache = host_flush_icache,
    .read_mmio = host_read_mmio,
    .write_mmio = host_write_mmio,
    .read_counter = host_read_counter,
    .set_timer = host_set_timer,
    .read_id_register = host_read_id_register,
    .start_cpu = host_start_cpu,
    .power_off = host_power_off,
    .reboot = host_restart,
};

int vmm_native_create(vmm_machine_t *vm) {
    vmm_machine_priv_t *priv = vmm_priv(vm);
    priv->native_machine = (swipterm_kernel_machine){
        .host = &native_host,
        .ram = vm->ram,
        .ram_pa = VMM_RAM_BASE,
        .ram_size = vm->ram_size,
        .fdt_pa = VMM_DTB_ADDR,
        .counter_frequency = VMM_TIMER_FREQ,
        .gic_distributor_pa = VMM_GICD_BASE,
        .gic_cpu_interface_pa = VMM_GICC_BASE,
        .timer_interrupt = VMM_IRQ_TIMER_VIRT,
        .cpu_count = vm->cpu_count,
    };
    priv->native_instance = vm->native_kernel->create(&priv->native_machine);
    return priv->native_instance ? 0 : -ENOEXEC;
}

void vmm_native_destroy(vmm_machine_t *vm) {
    vmm_machine_priv_t *priv = vmm_priv(vm);
    if (priv->native_instance) {
        vm->native_kernel->destroy(priv->native_instance);
        priv->native_instance = NULL;
    }
}

void vmm_native_reset(vcpu_t *cpu) {
    vcpu_reset(cpu, 0, 0);
    cpu->user_only = true;
    cpu->el = 0;
    cpu->spsel = 0;
    cpu->daif = 0;
    cpu->sctlr_el1 = SCTLR_USER;
    cpu->cpacr_el1 = CPACR_FPEN;
    cpu->cntkctl_el1 = CNTKCTL_EL0_COUNTERS;
    cpu->tcr_el1 = cpu->vm->native_kernel->tcr_el1 | TCR_EPD1;
    cpu->mair_el1 = cpu->vm->native_kernel->mair_el1;
    cpu->timers[VCPU_TIMER_VIRT] = (vcpu_timer_t){.ctl = 1, .cval = UINT64_MAX};
    mmu_update_asid_salt(cpu);
}
