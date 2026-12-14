#include <linux/errno.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/types.h>

#include "../../arm64_reg.h"
#include "../../break_point.h"
#include "../../arm64_dptdbg.h"

static struct break_point g_dptbp_test_info;
static atomic64_t g_dptbp_test_hits = ATOMIC64_INIT(0);

static void dptbp_test_on_hit(void *regs, void *fp_regs, void *hit_point)
{
    struct pt_regs *user_regs = regs;
    struct fp_regs *user_fp_regs = fp_regs;
    const struct bp_point *point = hit_point;
    if (!point || point->hit_addr != user_regs->pc) return;

    user_regs->regs[15] = 0x1234;
    user_fp_regs->q[8] = ((__uint128_t)0x99aabbccddeeff00ULL << 64) | 0x1122334455667788ULL;
    user_fp_regs->q[31] = ((__uint128_t)0x0123456789abcdefULL << 64) | 0xfedcba9876543210ULL;
    user_fp_regs->fpcr = 0x00400000;
    user_fp_regs->fpsr = 1;
    atomic64_inc(&g_dptbp_test_hits);
}

static bool dptbp_test_state_empty(void)
{
    if (g_dptbp_current.mm || g_dptbp_current.info || g_dptbp_current.on_hit || g_dptbp_current.shadow_pgd || g_dptbp_current.mmu_notifier.ops || g_dptbp_current.register_notifier || g_dptbp_current.unregister_notifier) return false;
    if (g_dptbp_current.mapping_updates || g_dptbp_current.table_page_count || g_dptbp_current.page_count) return false;
    for (size_t index = 0; index < ARRAY_SIZE(g_dptbp_current.refs); index++)
    {
        if (g_dptbp_current.refs[index]) return false;
    }
    for (size_t index = 0; index < ARRAY_SIZE(g_dptbp_current.pages); index++)
    {
        const struct dptbp_page *page = &g_dptbp_current.pages[index];
        if (page->page_vaddr || page->shadow_page || page->orig_pfn || page->slot_count) return false;
        for (size_t slot_index = 0; slot_index < ARRAY_SIZE(page->slots); slot_index++)
        {
            const struct dptbp_slot *slot = &page->slots[slot_index];
            if (slot->offset || slot->point_index || slot->orig_inst) return false;
        }
    }
    for (size_t index = 0; index < ARRAY_SIZE(g_dptbp_current.table_pages); index++)
    {
        const struct dptbp_table_page *table = &g_dptbp_current.table_pages[index];
        if (table->entries || table->parent || table->source || table->leaf) return false;
    }
    for (size_t index = 0; index < ARRAY_SIZE(g_dptbp_hooks); index++)
    {
        if (g_dptbp_hooks[index][0].installed) return false;
    }
    return true;
}

static int dptbp_test_stop_worker(void *data)
{
    stop_dptbp_monitor(false);
    complete(data);
    return 0;
}

static bool dptbp_test_wait_hook_removed(size_t index)
{
    unsigned long deadline = jiffies + 5 * HZ;

    while (READ_ONCE(g_dptbp_hooks[index][0].installed))
    {
        if (time_after(jiffies, deadline)) return false;
        cond_resched();
    }
    return true;
}

static int dptbp_test_drain_refs(void)
{
    int status = start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit);
    if (status) return status;

    size_t sync_hook = g_dptbp_hooks[0][0].installed ? 0 : 1;
    DECLARE_COMPLETION_ONSTACK(stopped);
    for (enum dptbp_ref_type ref_type = DPTBP_REF_SYNC; ref_type < DPTBP_REF_COUNT; ref_type++) dptbp_get_ref(ref_type);

    struct task_struct *worker = kthread_create(dptbp_test_stop_worker, &stopped, "dptbp-stop-test");
    if (IS_ERR(worker))
    {
        for (enum dptbp_ref_type ref_type = DPTBP_REF_SYNC; ref_type < DPTBP_REF_COUNT; ref_type++) dptbp_put_ref(ref_type);
        stop_dptbp_monitor(false);
        return PTR_ERR(worker);
    }
    get_task_struct(worker);
    wake_up_process(worker);

    if (!dptbp_test_wait_hook_removed(2)) status = -ETIMEDOUT;
    if (!READ_ONCE(g_dptbp_hooks[sync_hook][0].installed) || completion_done(&stopped)) status = -EINVAL;
    dptbp_put_ref(DPTBP_REF_SWITCH);

    if (!dptbp_test_wait_hook_removed(sync_hook)) status = -ETIMEDOUT;
    if (completion_done(&stopped) || !READ_ONCE(g_dptbp_current.mm) || READ_ONCE(g_dptbp_current.info) != &g_dptbp_test_info || !READ_ONCE(g_dptbp_current.shadow_pgd)) status = -EINVAL;
    dptbp_put_ref(DPTBP_REF_SYNC);
    if (completion_done(&stopped) || !READ_ONCE(g_dptbp_current.mm) || READ_ONCE(g_dptbp_current.info) != &g_dptbp_test_info || READ_ONCE(g_dptbp_current.on_hit) != dptbp_test_on_hit) status = -EINVAL;
    dptbp_put_ref(DPTBP_REF_NOTIFIER);

    wait_for_completion(&stopped);
    kthread_stop(worker);
    put_task_struct(worker);
    if (!dptbp_test_state_empty()) status = -EINVAL;
    if (!status) pr_info("DPTDBG_TEST_DRAIN_PASS refs=3\n");
    return status;
}

static pte_t *dptbp_test_shadow_pte(unsigned long addr)
{
    pgd_t *pgd = g_dptbp_current.shadow_pgd + pgd_index(addr);
    return dptbp_table_write_address(pte_offset_kernel(pmd_offset(pud_offset(p4d_offset(pgd, addr), addr), addr), addr));
}

static unsigned int g_dptbp_test_register_mode;
static unsigned int g_dptbp_test_register_calls;

static int dptbp_test_register_entry(struct pt_regs *regs)
{
    struct mmu_notifier *notifier = (struct mmu_notifier *)regs->regs[0];
    struct mm_struct *mm = (struct mm_struct *)regs->regs[1];
    if (notifier != &g_dptbp_current.mmu_notifier) return 0;
    g_dptbp_test_register_calls++;
    if (!mmap_write_trylock(mm))
    {
        regs->regs[0] = -EBUSY;
        return 1;
    }
    if (g_dptbp_test_register_mode < 2)
    {
        pte_t *entry = get_user_pte(mm, g_dptbp_test_register_mode ? 0x40000000 : 0x40001000);
        set_pte(entry, g_dptbp_test_register_mode ? __pte(0) : __pte(pte_val(*entry) ^ PTE_UXN));
    }
    else
    {
        struct mmu_notifier_range range = {
            .mm = mm,
            .start = 0x40000000,
            .end = 0x40002000,
            .event = MMU_NOTIFY_CLEAR,
            .flags = MMU_NOTIFIER_RANGE_BLOCKABLE,
        };
        dptbp_mmu_notifier_invalidate_range_start(notifier, &range);
    }
    mmap_write_unlock(mm);
    return 0;
}

static int dptbp_test_register_window(void)
{
    struct hook_entry hooks[] = {HOOK_ENTRY("mmu_notifier_register", dptbp_test_register_entry)};
    int status = inline_hook_install(hooks);
    if (status) return status;

    struct mm_struct *mm = current->mm;
    for (unsigned int mode = 0; mode < 3; mode++)
    {
        mmap_read_lock(mm);
        pte_t *entry = get_user_pte(mm, mode ? 0x40000000 : 0x40001000);
        pte_t original = READ_ONCE(*entry);
        mmap_read_unlock(mm);
        g_dptbp_test_register_mode = mode;
        int result = start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit);
        int expected = mode == 0 ? 0 : mode == 1 ? -EFAULT : -EAGAIN;
        if (result != expected)
        {
            pr_err("DPTDBG_TEST_REGISTER_FAILED mode=%u result=%d expected=%d\n", mode, result, expected);
            status = -EINVAL;
        }
        if (!result && !mode)
        {
            if (pte_val(*dptbp_test_shadow_pte(0x40001000)) != (pte_val(original) ^ PTE_UXN) || !dptbp_task_uses_shadow(current)) status = -EINVAL;
        }
        if (mode && !dptbp_test_state_empty()) status = -EINVAL;
        stop_dptbp_monitor(false);
        mmap_write_lock(mm);
        set_pte(entry, original);
        flush_tlb_all();
        mmap_write_unlock(mm);
        if (!dptbp_test_state_empty()) status = -EINVAL;
        if (status) break;
    }
    inline_hook_remove(hooks);
    if (g_dptbp_test_register_calls != 3) status = -EINVAL;
    if (!status) pr_info("DPTDBG_TEST_REGISTER_WINDOW_PASS cases=3\n");
    return status;
}

static uint64_t dptbp_test_ttbr0(void)
{
#ifdef CONFIG_ARM64_SW_TTBR0_PAN
    if (system_uses_ttbr0_pan()) return READ_ONCE(task_thread_info(current)->ttbr0);
#endif
    return read_sysreg(ttbr0_el1);
}

static int dptbp_test_sync_fault(unsigned long addr)
{
    struct pt_regs user_regs = {.pstate = PSR_MODE_EL0t};
    struct pt_regs hook_regs = {};
    hook_regs.regs[0] = addr;
    hook_regs.regs[1] = ((unsigned long)ESR_ELx_EC_DABT_LOW << ESR_ELx_EC_SHIFT) | ESR_ELx_FSC_FAULT | 3;
    hook_regs.regs[2] = (unsigned long)&user_regs;
    return dptbp_handle_mem_abort(&hook_regs) == 1 ? 0 : -EINVAL;
}

static int dptbp_test_sync_mappings(void)
{
    struct mm_struct *mm = current->mm;
    struct mmu_notifier_range range = {
        .mm = mm,
        .start = 0x40000000,
        .end = 0x40002000,
        .event = MMU_NOTIFY_PROTECTION_VMA,
        .flags = MMU_NOTIFIER_RANGE_BLOCKABLE,
    };
    pte_t *normal_pte = get_user_pte(mm, range.start);
    pte_t original = READ_ONCE(*normal_pte);
    size_t table_count = g_dptbp_current.table_page_count;
    uint64_t *first_table = g_dptbp_current.table_pages[0].entries;
    dptbp_write_task_view(current, true);
    dptbp_flush_local_view(current);
    uint64_t original_ttbr = dptbp_test_ttbr0();
    int status = 0;

    for (unsigned int cycle = 0; cycle < 8; cycle++)
    {
        mmap_write_lock(mm);
        dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &range);
        dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &range);
        if (!dptbp_task_uses_shadow(current) || g_dptbp_current.restoring || g_dptbp_current.mapping_updates != 2 || dptbp_test_ttbr0() != original_ttbr) status = -EINVAL;
        pte_t expected = __pte(pte_val(original) | ((cycle & 1) ? 0 : PTE_UXN));
        set_pte(normal_pte, expected);
        pte_t *neighbor = get_user_pte(mm, range.start + PAGE_SIZE);
        pte_t saved_neighbor = READ_ONCE(*neighbor);
        set_pte(dptbp_test_shadow_pte(range.start + PAGE_SIZE), __pte(0));
        size_t empty_index = 0;
        size_t root_entries = PGD_SIZE / sizeof(pgd_t);
        while (empty_index < root_entries && !pgd_none(mm->pgd[empty_index])) empty_index++;
        dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &range);
        if (g_dptbp_current.mapping_updates != 1 || !dptbp_task_uses_shadow(current) || dptbp_test_ttbr0() != original_ttbr) status = -EINVAL;
        dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &range);
        mmap_write_unlock(mm);
        if (dptbp_test_sync_fault(range.start) || dptbp_test_sync_fault(range.start + PAGE_SIZE)) status = -EINVAL;
        mmap_write_lock(mm);

        if (!dptbp_task_uses_shadow(current) || g_dptbp_current.mapping_updates || dptbp_test_ttbr0() != original_ttbr) status = -EINVAL;
        pteval_t value = pte_val(READ_ONCE(*dptbp_test_shadow_pte(range.start)));
        pteval_t pfn_mask = __phys_to_pte_val(PHYS_MASK & PAGE_MASK);
        if ((value & pfn_mask) != __phys_to_pte_val(virt_to_phys(g_dptbp_current.pages[0].shadow_page)) || (value & ~pfn_mask) != (pte_val(expected) & ~pfn_mask)) status = -EINVAL;
        if (pte_val(READ_ONCE(*dptbp_test_shadow_pte(range.start + PAGE_SIZE))) != pte_val(saved_neighbor)) status = -EINVAL;
        if (empty_index < root_entries && !pgd_none(g_dptbp_current.shadow_pgd[empty_index])) status = -EINVAL;
        if (g_dptbp_current.table_page_count != table_count || g_dptbp_current.table_pages[0].entries != first_table) status = -EINVAL;
        if (READ_ONCE(((uint32_t *)g_dptbp_current.pages[0].shadow_page)[0]) || READ_ONCE(((uint32_t *)g_dptbp_current.pages[0].shadow_page)[1])) status = -EINVAL;
        mmap_write_unlock(mm);
    }

    mmap_write_lock(mm);
    dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &range);
    set_pte(normal_pte, __pte(0));
    dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &range);
    if (!dptbp_task_uses_shadow(current) || g_dptbp_current.restoring || g_dptbp_current.mapping_updates || !g_dptbp_current.mm || !g_dptbp_current.mmu_notifier.ops || !pte_none(*dptbp_test_shadow_pte(range.start)) || dptbp_test_ttbr0() != original_ttbr) status = -EINVAL;
    mmap_write_unlock(mm);
    mmap_write_lock(mm);
    dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &range);
    set_pte(normal_pte, original);
    dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &range);
    if (!dptbp_task_uses_shadow(current) || g_dptbp_current.mapping_updates || dptbp_test_ttbr0() != original_ttbr) status = -EINVAL;
    mmap_write_unlock(mm);
    if (!status) pr_info("DPTDBG_TEST_SYNC_PASS cycles=8 missing-page-retry=1 inplace=1 ttbr-unchanged=1\n");
    return status;
}

struct dptbp_test_notifiers
{
    struct completion begin;
    struct completion done;
    struct mmu_notifier_range range;
};

static int dptbp_test_notifier_worker(void *data)
{
    struct dptbp_test_notifiers *test = data;
    wait_for_completion(&test->begin);
    for (unsigned int cycle = 0; cycle < 32; cycle++)
    {
        dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &test->range);
        cond_resched();
        dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &test->range);
    }
    complete(&test->done);
    return 0;
}

static int dptbp_test_parallel_notifiers(void)
{
    struct dptbp_test_notifiers test = {
        .range = {
            .mm = current->mm,
            .start = 0x40000000,
            .end = 0x40002000,
            .event = MMU_NOTIFY_PROTECTION_VMA,
            .flags = MMU_NOTIFIER_RANGE_BLOCKABLE,
        },
    };
    init_completion(&test.begin);
    init_completion(&test.done);
    struct task_struct *workers[2];
    size_t count = 0;
    int status = 0;
    mmap_write_lock(current->mm);
    for (size_t index = 0; index < ARRAY_SIZE(workers); index++)
    {
        workers[index] = kthread_create(dptbp_test_notifier_worker, &test, "dptbp-notify-test");
        if (IS_ERR(workers[index]))
        {
            status = PTR_ERR(workers[index]);
            break;
        }
        get_task_struct(workers[index]);
        count++;
        wake_up_process(workers[index]);
    }
    complete_all(&test.begin);
    for (size_t index = 0; index < count; index++)
    {
        wait_for_completion(&test.done);
        kthread_stop(workers[index]);
        put_task_struct(workers[index]);
    }
    if (g_dptbp_current.mapping_updates || !dptbp_task_uses_shadow(current)) status = -EINVAL;
    mmap_write_unlock(current->mm);
    if (!status) pr_info("DPTDBG_TEST_PARALLEL_PASS threads=2 rounds=32\n");
    return status;
}

static int __init arm64_dptdbg_test_init(void)
{
    uint64_t composed_ttbr;
    int status;

    bypass_cfi();

    for (enum dptbp_ref_type ref_type = DPTBP_REF_SYNC; ref_type < DPTBP_REF_COUNT; ref_type++)
    {
        dptbp_get_ref(ref_type);
        for (enum dptbp_ref_type other = DPTBP_REF_SYNC; other < DPTBP_REF_COUNT; other++)
        {
            if (g_dptbp_current.refs[other] != (other == ref_type)) return -EINVAL;
        }
        __atomic_store_n(&g_dptbp_current.restoring, 1, __ATOMIC_SEQ_CST);
        dptbp_get_ref(ref_type);
        if (g_dptbp_current.refs[ref_type] != 2) return -EINVAL;
        dptbp_put_ref(ref_type);
        dptbp_put_ref(ref_type);
        if (g_dptbp_current.refs[ref_type]) return -EINVAL;
        __atomic_store_n(&g_dptbp_current.restoring, 0, __ATOMIC_SEQ_CST);
    }
    dptbp_wait_refs();
    if (!dptbp_begin_restore() || dptbp_begin_restore()) return -EINVAL;
    __atomic_store_n(&g_dptbp_current.restoring, 0, __ATOMIC_SEQ_CST);

    composed_ttbr = dptbp_compose_ttbr0(0xffff000000123456ULL, 0xabc000, true);
    if (composed_ttbr & TTBR_CNP_BIT) return -EINVAL;
    if ((composed_ttbr & GENMASK_ULL(63, 48)) != 0xffff000000000000ULL) return -EINVAL;

    uint64_t address_mask = phys_to_ttbr(PHYS_MASK) & ~TTBR_CNP_BIT;
    phys_addr_t normal_pgd = 0x12344040;
    phys_addr_t shadow_pgd = 0x40000000;
    uint64_t original_ttbr = 0xabcd000000000000ULL | phys_to_ttbr(normal_pgd) | TTBR_CNP_BIT;
    composed_ttbr = dptbp_compose_ttbr0(original_ttbr, shadow_pgd, true);
    if ((composed_ttbr & address_mask) != phys_to_ttbr(shadow_pgd)) return -EINVAL;
    composed_ttbr = dptbp_compose_ttbr0(composed_ttbr, normal_pgd, false);
    if ((composed_ttbr & address_mask) != phys_to_ttbr(normal_pgd)) return -EINVAL;
    if ((composed_ttbr & GENMASK_ULL(63, 48)) != (original_ttbr & GENMASK_ULL(63, 48))) return -EINVAL;

    g_dptbp_test_info.tgid = current->tgid;
    g_dptbp_test_info.num_brps = 1;
    g_dptbp_test_info.points[0].bt = BP_BREAKPOINT_X;
    g_dptbp_test_info.points[0].bl = BP_BREAKPOINT_LEN_4;
    g_dptbp_test_info.points[0].bs = BP_SCOPE_MAIN_THREAD;
    g_dptbp_test_info.points[0].hit_addr = 0x40000000ULL;

    g_dptbp_test_info.points[1] = g_dptbp_test_info.points[0];
    g_dptbp_test_info.num_brps = 2;
    if (start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit) != -EEXIST || !dptbp_test_state_empty()) goto failed;
    g_dptbp_test_info.points[1].hit_addr += 2;
    if (start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit) != -EINVAL || !dptbp_test_state_empty()) goto failed;
    g_dptbp_test_info.points[1].hit_addr = 0x40000008ULL;
    if (start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit) != -ESTALE || !dptbp_test_state_empty()) goto failed;
    g_dptbp_test_info.points[1].hit_addr = 0x40001000ULL;
    if (start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit) != -ESTALE || !dptbp_test_state_empty()) goto failed;
    g_dptbp_test_info.points[1].hit_addr = 0x40000004ULL;

    for (size_t index = 1; index < ARRAY_SIZE(g_dptbp_hooks); index++)
    {
        const char *saved_symbol = g_dptbp_hooks[index][0].target_sym;
        const char *saved_sync_symbol = g_dptbp_hooks[0][0].target_sym;
        g_dptbp_hooks[index][0].target_sym = "__dptbp_test_missing_entry";
        if (index == 1) g_dptbp_hooks[0][0].target_sym = "__dptbp_test_missing_entry";
        status = start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit);
        g_dptbp_hooks[index][0].target_sym = saved_symbol;
        g_dptbp_hooks[0][0].target_sym = saved_sync_symbol;
        if (status != -ENOENT || !dptbp_test_state_empty()) goto failed;
    }
    pr_info("DPTDBG_TEST_INSTALL_ROLLBACK_PASS stages=2\n");

    if (dptbp_test_register_window()) goto failed;

    for (unsigned int cycle = 0; cycle < 2; cycle++)
    {
        status = start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit);
        if (status) goto failed;
        if (!g_dptbp_current.mmu_notifier.ops || !dptbp_task_uses_shadow(current)) goto failed;
        if (offset_in_page(g_dptbp_shadow_pgd) || virt_to_phys(g_dptbp_current.shadow_pgd) != page_to_phys(vmalloc_to_page(g_dptbp_shadow_pgd))) goto failed;
        for (size_t index = 0; index < ARRAY_SIZE(g_dptbp_current.table_pages); index++)
        {
            if (offset_in_page(g_dptbp_table_pages[index]) || virt_to_phys(g_dptbp_current.table_pages[index].entries) != page_to_phys(vmalloc_to_page(g_dptbp_table_pages[index]))) goto failed;
        }
        const struct dptbp_page *page = &g_dptbp_current.pages[0];
        if (g_dptbp_current.page_count != 1 || page->page_vaddr != 0x40000000ULL || page->slot_count != 2 || !page->shadow_page) goto failed;
        if (page->slots[0].offset != 0 || page->slots[0].point_index != 0 || page->slots[0].orig_inst != 0x91000400U) goto failed;
        if (page->slots[1].offset != 4 || page->slots[1].point_index != 1 || page->slots[1].orig_inst != 0xd65f03c0U) goto failed;
        if (g_dptbp_current.info != &g_dptbp_test_info || g_dptbp_current.on_hit != dptbp_test_on_hit) goto failed;
        if (READ_ONCE(((uint32_t *)page->shadow_page)[0]) || READ_ONCE(((uint32_t *)page->shadow_page)[1])) goto failed;
        pteval_t orig_value;
        if (read_user_pte_value(current->mm, 0x40000000ULL, &orig_value)) goto failed;
        if (pte_pfn(__pte(orig_value)) != page->orig_pfn) goto failed;

        if (dptbp_test_sync_mappings()) goto failed;
        if (dptbp_test_parallel_notifiers()) goto failed;

        struct mmu_notifier_range range = {
            .mm = current->mm,
            .start = current->mm->start_stack & PGDIR_MASK,
            .end = (current->mm->start_stack & PGDIR_MASK) + PAGE_SIZE,
            .event = MMU_NOTIFY_UNMAP,
        };
        for (unsigned int blocking = 0; blocking < 2; blocking++)
        {
            range.flags = blocking ? MMU_NOTIFIER_RANGE_BLOCKABLE : 0;
            if (dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &range)) goto failed;
            if (!dptbp_task_uses_shadow(current) || g_dptbp_current.restoring) goto failed;
            dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &range);
            if (!dptbp_task_uses_shadow(current)) goto failed;
        }
        dptbp_mmu_notifier_invalidate_range_start(&g_dptbp_current.mmu_notifier, &range);
        if (!dptbp_drop_all_monitors()) goto failed;
        dptbp_mmu_notifier_invalidate_range_end(&g_dptbp_current.mmu_notifier, &range);
        if (!g_dptbp_current.restoring || g_dptbp_current.mapping_updates || dptbp_task_uses_shadow(current) || !g_dptbp_current.mm || !g_dptbp_current.mmu_notifier.ops || !g_dptbp_current.shadow_pgd) goto failed;
        if ((dptbp_test_ttbr0() & address_mask) != (phys_to_ttbr(virt_to_phys(current->mm->pgd)) & address_mask)) goto failed;
        pr_info("DPTDBG_TEST_CANCEL_RETAINS_RESOURCES_PASS\n");
        stop_dptbp_monitor(false);
        stop_dptbp_monitor(false);
        if (!dptbp_test_state_empty()) goto failed;
    }

    status = dptbp_test_drain_refs();
    if (status) goto failed;

    g_dptbp_test_info.points[BP_CONFIG_MAX - 1] = g_dptbp_test_info.points[1];
    __builtin_memset(&g_dptbp_test_info.points[1], 0, sizeof(g_dptbp_test_info.points[1]));
    status = start_dptbp_monitor(&g_dptbp_test_info, dptbp_test_on_hit);
    if (status)
    {
        pr_err("DPTDBG_TEST_MONITOR_FAILED status=%d\n", status);
        return status;
    }

    pr_info("DPTDBG_TEST_MONITOR_STARTED tgid=%d addr=0x%llx\n", g_dptbp_test_info.tgid, g_dptbp_test_info.points[0].hit_addr);
    return 0;

failed:
    stop_dptbp_monitor(false);
    pr_err("DPTDBG_TEST_LIFECYCLE_FAILED\n");
    return -EINVAL;
}

static void __exit arm64_dptdbg_test_exit(void)
{
    int64_t hits;

    remove_process_dptbp();
    hits = atomic64_read(&g_dptbp_test_hits);
    if (hits == 6 && dptbp_test_state_empty() && !g_dptbp_test_info.tgid && !g_dptbp_test_info.points[0].hit_addr) pr_info("DPTDBG_TEST_FUNCTION_PASS hits=%lld\n", (long long)hits);
    else pr_err("DPTDBG_TEST_FUNCTION_FAILED hits=%lld\n", (long long)hits);
    pr_info("DPTDBG_TEST_UNLOAD_OK\n");
}

module_init(arm64_dptdbg_test_init);
module_exit(arm64_dptdbg_test_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Standalone compile and lifecycle test for arm64_dptdbg.h");