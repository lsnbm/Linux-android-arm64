#ifndef LSDRIVER_ARM64_HWDBG_LIMIT_H
#define LSDRIVER_ARM64_HWDBG_LIMIT_H

#include <linux/hw_breakpoint.h>
#include <linux/percpu-rwsem.h>
#include <linux/stop_machine.h>
#include "export_fun.h"

#define HWBP_SYSTEM_BRPS 4
#define HWBP_SYSTEM_WRPS 2

struct breakpoint_limit_update
{
    uint32_t *addresses[5];
    uint32_t values[5];
};

static int apply_breakpoint_limits(void *data)
{
    struct breakpoint_limit_update *update = data;
    for (int index = 0; index < ARRAY_SIZE(update->addresses); index++) WRITE_ONCE(*update->addresses[index], update->values[index]);
    return 0;
}

__attribute__((no_sanitize("cfi", "kcfi"))) static int limit_breakpoints(void)
{
    int *core_brps = (void *)generic_kallsyms_lookup_name("core_num_brps");
    int *core_wrps = (void *)generic_kallsyms_lookup_name("core_num_wrps");
    struct arm64_ftr_reg *(*get_ftr)(uint32_t) = (void *)generic_kallsyms_lookup_name("get_arm64_ftr_reg");
    struct percpu_rw_semaphore *semaphore = (void *)generic_kallsyms_lookup_name("bp_cpuinfo_sem");
    void (*lock_semaphore)(struct percpu_rw_semaphore *) = semaphore ? (void *)generic_kallsyms_lookup_name("percpu_down_write") : NULL;
    void (*unlock_semaphore)(struct percpu_rw_semaphore *) = semaphore ? (void *)generic_kallsyms_lookup_name("percpu_up_write") : NULL;
    struct mutex *mutex = semaphore ? NULL : (void *)generic_kallsyms_lookup_name("nr_bp_mutex");
    int *slots = (void *)generic_kallsyms_lookup_name(semaphore ? "__nr_bp_slots" : "nr_slots");
    bool (*is_used)(void) = (void *)generic_kallsyms_lookup_name("hw_breakpoint_is_used");
    struct list_head *task_breakpoints = semaphore ? NULL : (void *)generic_kallsyms_lookup_name("bp_task_head");
    struct legacy_bp_cpuinfo
    {
        unsigned int cpu_pinned;
        unsigned int *tsk_pinned;
        unsigned int flexible;
    };
    struct legacy_bp_cpuinfo __percpu *cpu_info = semaphore ? NULL : (void *)generic_kallsyms_lookup_name("bp_cpuinfo");
    int (*stop_cpus)(int (*)(void *), void *, const struct cpumask *) = (void *)generic_kallsyms_lookup_name("stop_machine");
    if (!core_brps || !core_wrps || !slots || !stop_cpus) return -ENOENT;
    if (semaphore ? (!is_used || !lock_semaphore || !unlock_semaphore) : (!mutex || !task_breakpoints || !cpu_info)) return -ENOENT;

    struct arm64_ftr_reg *feature = NULL;
    if (get_ftr)
    {
        feature = get_ftr(SYS_ID_AA64DFR0_EL1);
    }
    else
    {
        struct ftr_entry
        {
            uint32_t sys_id;
            struct arm64_ftr_reg *reg;
        };
        const struct ftr_entry *entries = (void *)generic_kallsyms_lookup_name("arm64_ftr_regs");
        int (*lookup_size)(unsigned long, unsigned long *, unsigned long *) = (void *)generic_kallsyms_lookup_name("kallsyms_lookup_size_offset");
        unsigned long size = 0, offset = 0;
        if (!entries || !lookup_size || !lookup_size((unsigned long)entries, &size, &offset) || offset) return -ENOENT;
        for (size_t index = 0; index < size / sizeof(*entries); index++)
        {
            if (entries[index].sys_id < SYS_ID_AA64DFR0_EL1) continue;
            if (entries[index].sys_id == SYS_ID_AA64DFR0_EL1) feature = entries[index].reg;
            break;
        }
    }
    if (!feature) return -ENOENT;

    if (semaphore) lock_semaphore(semaphore);
    else mutex_lock(mutex);

    int status = 0;
    uint32_t dfr0 = READ_ONCE(feature->sys_val);
    uint32_t limited_dfr0 = (dfr0 & ~(GENMASK(15, 12) | GENMASK(23, 20))) | ((HWBP_SYSTEM_BRPS - 1) << 12) | ((HWBP_SYSTEM_WRPS - 1) << 20);
    if (READ_ONCE(*core_brps) == HWBP_SYSTEM_BRPS && READ_ONCE(*core_wrps) == HWBP_SYSTEM_WRPS && READ_ONCE(slots[TYPE_INST]) == HWBP_SYSTEM_BRPS && READ_ONCE(slots[TYPE_DATA]) == HWBP_SYSTEM_WRPS && dfr0 == limited_dfr0) goto out;
    if (READ_ONCE(*core_brps) < HWBP_SYSTEM_BRPS + 2 || READ_ONCE(*core_wrps) < HWBP_SYSTEM_WRPS + 2)
    {
        status = -EOPNOTSUPP;
        goto out;
    }
    if (semaphore)
    {
        if (is_used()) status = -EBUSY;
    }
    else
    {
        if (!list_empty(task_breakpoints)) status = -EBUSY;
        int cpu;
        for_each_possible_cpu(cpu)
        {
            struct legacy_bp_cpuinfo *info = per_cpu_ptr(cpu_info, cpu);
            for (int type = 0; type < TYPE_MAX; type++)
                if (info[type].cpu_pinned || info[type].flexible) status = -EBUSY;
        }
    }
    if (status) goto out;

    void *addresses[] = {core_brps, core_wrps, &slots[TYPE_INST], &slots[TYPE_DATA], &feature->sys_val};
    struct page *pages[ARRAY_SIZE(addresses)];
    for (int index = 0; index < ARRAY_SIZE(addresses); index++) pages[index] = pfn_to_page(__pa_symbol(addresses[index]) >> PAGE_SHIFT);
    void *mapping = vmap(pages, ARRAY_SIZE(pages), VM_MAP, PAGE_KERNEL);
    if (!mapping)
    {
        status = -ENOMEM;
        goto out;
    }
    struct breakpoint_limit_update update = {.values = {HWBP_SYSTEM_BRPS, HWBP_SYSTEM_WRPS, HWBP_SYSTEM_BRPS, HWBP_SYSTEM_WRPS, limited_dfr0}};
    for (int index = 0; index < ARRAY_SIZE(addresses); index++) update.addresses[index] = (void *)((char *)mapping + index * PAGE_SIZE + ((unsigned long)addresses[index] & ~PAGE_MASK));
    status = stop_cpus(apply_breakpoint_limits, &update, NULL);
    vunmap(mapping);
out:
    if (semaphore) unlock_semaphore(semaphore);
    else mutex_unlock(mutex);
    return status;
}

#endif