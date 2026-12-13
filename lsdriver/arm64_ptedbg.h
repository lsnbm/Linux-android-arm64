#ifndef ARM64_PTEDBG_H
#define ARM64_PTEDBG_H

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <asm/esr.h>
#include <asm/memory.h>
#include <asm/ptrace.h>
#include <asm/sysreg.h>

#include "inline_hook_frame.h"
#include "io_version/io_struct.h"
#include "arm64_emulate/emulate_inst.h"
#include "klog/lsdriver_log.h"

/*
控制路径串行管理资源生命周期，只持有一份目标 mm 引用。
安装时先准备全部页面和原始 PTE，发布 info，再安装异常 hook，最后逐页设置 UXN。
异常路径只持有资源使用引用；模拟失败时恢复 PTE，不卸载 hook、不清理资源或释放 mm。
卸载先恢复 PTE，再移除全部 hook，等待已有异常引用归零后清理 context 并释放 mm。
PTE 恢复失败时保留 hook 和资源，供后续控制路径重试。
*/

/*
单次取指异常中连续模拟的最大指令数量，避免页内循环长期占用异常上下文。
也不建议改小，定义为0x1或其他小范围

原因就是，这种类似的典型指令
retry:
    ldxr x14, [x9]        // 读取，并建立 CPU 本地独占监视
    eor  x14, x14, x11
    stxr w15, x14, [x9]   // 使用前面的独占监视尝试写入
    cbnz w15, retry
LDXR 本身只执行一次，STXR 也只执行一次；但二者需要尽量在同一段连续执行流中完成。
CPU在执行 LDXR 后保存的 reservation 不在 pt_regs 里，异常进入/返回可能清除它。
因此，
为0x1时的整体错误处理异常流程
    用户态准备执行 LDXR
        | UXN取指异常
    EL1模拟 LDXR，PC推进到 EOR
        | ERET返回用户态
    用户态准备取 EOR，还没执行
        | UXN取指异常
    EL1模拟 EOR，PC推进到 STXR
        | ERET返回用户态
    用户态准备取 STXR，还没执行
        | UXN取指异常
    EL1模拟 STXR，但独占监视已经失效，CPU在执行 LDXR 后保存的 reservation 不在 pt_regs 里，异常边界导致独占监视失效(异常进入/返回可能清除它)，会使 STXR 反复返回失败状态。
        |
    w15 = 1，PC推进到 CBNZ
        | ERET返回用户态
    用户态准备取 CBNZ
        | UXN取指异常
    EL1模拟 CBNZ，因为 w15 != 0(是STXR失败状态导致)，跳回 LDXR
*/
#define PTEBP_BATCH_INST_LIMIT 0x10000

// 保存页面的原始 PTE，以便撤销 UXN 监控时准确恢复。
struct ptebp_page
{
    pte_t orig_pte;
    uint64_t page_vaddr;
};

struct ptebp_context
{
    struct mm_struct *mm;
    struct break_point *info;
    struct ptebp_page pages[BP_CONFIG_MAX];
    int exec_fault_refs;
};

static struct ptebp_context g_ptebp_current;
static DEFINE_MUTEX(g_ptebp_control_lock);

static inline void ptebp_get_ref(void)
{
    __atomic_add_fetch(&g_ptebp_current.exec_fault_refs, 1, __ATOMIC_SEQ_CST);
}

static inline void ptebp_put_ref(void)
{
    __atomic_sub_fetch(&g_ptebp_current.exec_fault_refs, 1, __ATOMIC_SEQ_CST);
}

static inline void ptebp_wait_refs(void)
{
    while (__atomic_load_n(&g_ptebp_current.exec_fault_refs, __ATOMIC_SEQ_CST))
    {
        cpu_relax();
        cond_resched();
    }
}

// 根据任意虚拟地址，查找它所在页面对应的 PTE 断点页面记录。
static struct ptebp_page *ptebp_find_page(struct ptebp_page *pages, uint64_t addr)
{
    addr &= PAGE_MASK;
    for (size_t index = 0; index < BP_CONFIG_MAX; index++)
        if (pages[index].page_vaddr && pages[index].page_vaddr == addr) return &pages[index];
    return NULL;
}

/*
恢复全部受管页的原始 PTE，保留 context、hook 和 mm 引用。
控制路径持有控制锁并获取 mmap 读锁；异常回退只尝试获取 mmap 读锁，失败交回原异常处理。
每个受管页直接写回保存的原始 PTE，写入失败时保留资源供后续控制路径重试。
*/
static int ptebp_drop_all_monitors(bool lock_mm)
{
    struct mm_struct *mm = READ_ONCE(g_ptebp_current.mm);
    if (!mm) return 0;

    if (lock_mm) mmap_read_lock(mm);
    else if (!mmap_read_trylock(mm)) return -EAGAIN;

    for (size_t point_slot = 0; point_slot < ARRAY_SIZE(g_ptebp_current.pages); point_slot++)
    {
        const struct ptebp_page *page = &g_ptebp_current.pages[point_slot];
        if (!page->page_vaddr) continue;

        int status = write_user_pte_value(mm, page->page_vaddr, pte_val(page->orig_pte));
        if (status)
        {
            mmap_read_unlock(mm);
            ls_log_always_tag("ptebp", "stop failed source=%s page=0x%llx status=%d\n", lock_mm ? "control" : "exception", (unsigned long long)page->page_vaddr, status);
            return status;
        }
    }

    mmap_read_unlock(mm);
    return 0;
}

/*

hook工作函数，挂接内核提供的 EL0 同步异常入口
接管用户态三级指令(L3)权限异常；不同内核版本的入口符号名不同

TTBRx
  |
  硬件MMU层级           Linux内核命名
L0 条目：512GiB 块          PGD
L1 条目：1GiB   块          PUD
L2 条目：2MiB   块          PMD
L3 条目：4KiB   页          PTE
  |
物理页

*/
// 处理受管 UXN 页的用户态取指异常，并在一次异常中批量模拟当前页指令。
static int ptebp_handle_exec_fault(struct pt_regs *hook_regs)
{
    ptebp_get_ref();
    // 用户态软件寄存器现场是 el0t_64_sync_handler(regs) 的唯一参数，保存在 hook 入口 x0 中。
    struct pt_regs *regs = (struct pt_regs *)hook_regs->regs[0];
    struct mm_struct *mm = current->mm;

    // info 是本次异常批量模拟使用的无锁配置快照。
    struct break_point *info;
    struct ptebp_page *page;
    struct bp_point *primary_point;
    struct fp_regs fp_regs;
    uint64_t page_start;
    uint64_t page_end;
    uint64_t esr = read_sysreg(esr_el1);
    bool batch_ok = true;

    // IABT_LOW 已确认异常来自 EL0；非 L3 指令权限异常直接交回原处理函数。
    if (ESR_ELx_EC(esr) != ESR_ELx_EC_IABT_LOW || (esr & ESR_ELx_FSC) != (ESR_ELx_FSC_PERM | ESR_ELx_FSC_LEVEL)) goto exec_unhandled;

    // 即使虚拟地址相同，不同 mm 中也可能对应完全不同的映射，必须精确匹配目标地址空间。
    if (!mm || READ_ONCE(g_ptebp_current.mm) != mm) goto exec_unhandled;
    info = READ_ONCE(g_ptebp_current.info);

    // PTE_UXN 按页安装，因此故障 PC 所在页必须属于受管页面表。
    page = ptebp_find_page(g_ptebp_current.pages, regs->pc);
    if (!page) goto exec_unhandled;

    // 页面记录位于首个断点对应槽位；同页其他断点仍可通过配置表查找。C中 两个指向同一数组元素的同类型会自动除以元素大小，结果是它们之间相隔的元素数量
    primary_point = &info->points[page - g_ptebp_current.pages];

    // 以已确认的受管页记录固定本批模拟区间；FP/SIMD 现场整批只读取一次。
    page_start = READ_ONCE(page->page_vaddr);
    page_end = page_start + PAGE_SIZE;
    read_all_q_regs(&fp_regs);

    // 每条指令前主动确认 PC 仍在受管页 [page_start, page_end)；达到上限后返回 EL0，由 UXN 触发下一批。
    for (uint32_t executed = 0; executed < PTEBP_BATCH_INST_LIMIT && regs->pc >= page_start && regs->pc < page_end; executed++)
    {
        // 常见的单断点页直接命中页面所属槽位；同页其他断点才扫描配置表。
        struct bp_point *hit_point = READ_ONCE(primary_point->hit_addr) == regs->pc ? primary_point : bp_info_find_point_by_pc(info, regs->pc);
        if (hit_point && hit_point->on_hit)
        {
            // 回调直接修改本批使用的 GPR 和 FP/SIMD 软件现场，后续模拟继承修改结果。
            hit_point->on_hit(regs, &fp_regs, hit_point);
        }

        // 回调若把 PC 改出当前受管页区间，本批立即结束并从新 PC 返回用户态。
        if (regs->pc < page_start || regs->pc >= page_end) break;

        // 模拟器负责更新现场和 PC；无法模拟时撤销监控，让当前指令原生重试。
        if (!emulate_inst(regs, &fp_regs, 0))
        {
            batch_ok = false;
            break;
        }
    }

    // 将本批最终 FP/SIMD 软件现场提交回 CPU。模拟到中途失败用当前模拟的最终软件现场让cpu原生重试
    write_all_q_regs(&fp_regs);

    // 模拟失败时恢复受管页执行权限，避免同一条 UXN 指令持续重入异常。
    if (!batch_ok && ptebp_drop_all_monitors(false)) goto exec_unhandled;

    // 返回 1 让 hook 跳板跳过原 EL0 同步异常处理函数，直接进入 ret_to_user。
    ptebp_put_ref();
    return 1;

exec_unhandled:
    ptebp_put_ref();
    return 0;
}

static struct hook_entry g_ptebp_fault_hooks[][1] = {
    {HOOK_ENTRY("el0t_64_sync_handler", ptebp_handle_exec_fault)},
    {HOOK_ENTRY("el0_sync_handler", ptebp_handle_exec_fault)},
};

static int ptebp_stop_locked(void)
{
    int status = ptebp_drop_all_monitors(true);
    if (status) return status;

    for (size_t index = ARRAY_SIZE(g_ptebp_fault_hooks); index > 0; index--) inline_hook_remove(g_ptebp_fault_hooks[index - 1]);
    ptebp_wait_refs();

    WRITE_ONCE(g_ptebp_current.info, NULL);
    __builtin_memset(g_ptebp_current.pages, 0, sizeof(g_ptebp_current.pages));
    if (g_ptebp_current.mm) mmput(__atomic_exchange_n(&g_ptebp_current.mm, NULL, __ATOMIC_SEQ_CST));
    return 0;
}

// 串行恢复 PTE、卸载 hook，排空异常引用后释放本文件持有的 mm 引用。
static inline void stop_ptebp_monitor(void)
{
    mutex_lock(&g_ptebp_control_lock);
    (void)ptebp_stop_locked();
    mutex_unlock(&g_ptebp_control_lock);
}

// 按地址顺序输出受管页的全部 ARM64 指令，每行 1 条。
static void ptebp_log_page_instructions(uint64_t page_vaddr, pte_t pte)
{
    const uint32_t *instructions = page_address(pfn_to_page(pte_pfn(pte)));

    if (!instructions)
    {
        ls_log_always_tag("ptebp", "managed page instructions unavailable page=0x%llx pfn=0x%llx\n", (unsigned long long)page_vaddr, (unsigned long long)pte_pfn(pte));
        return;
    }

    ls_log_always_tag("ptebp", "managed page instructions begin page=0x%llx count=%zu\n", (unsigned long long)page_vaddr, PAGE_SIZE / sizeof(*instructions));
    for (size_t instruction_index = 0; instruction_index < PAGE_SIZE / sizeof(*instructions); instruction_index++)
    {
        ls_log_always_tag("ptebp", "0x%010llX        %08X\n", (unsigned long long)(page_vaddr + instruction_index * sizeof(*instructions)), instructions[instruction_index]);
    }
    ls_log_always_tag("ptebp", "managed page instructions end page=0x%llx\n", (unsigned long long)page_vaddr);
}

// 为指定执行断点所在页面准备原始 PTE，全部资源就绪后由安装路径统一设置 UXN。
static int ptebp_prepare_page(struct break_point *info, size_t point_slot, struct mm_struct *mm)
{
    struct bp_point *point = &info->points[point_slot];
    uint64_t hook_addr = untagged_addr(point->hit_addr) & ~0x3ULL;
    if (!hook_addr || hook_addr >= READ_ONCE(mm->task_size) || sizeof(uint32_t) > READ_ONCE(mm->task_size) - hook_addr) return -EFAULT;
    uint64_t page_vaddr = hook_addr & PAGE_MASK;

    struct bp_point *duplicate_point = bp_info_find_point_by_pc(info, hook_addr);
    if (duplicate_point != point) return -EEXIST;

    struct ptebp_page *page = ptebp_find_page(g_ptebp_current.pages, page_vaddr);
    if (page) return 0;

    pte_t *ptep = get_user_pte(mm, page_vaddr);
    if (!ptep) return -EFAULT;

    pte_t orig_pte = READ_ONCE(*ptep);
    if (!pte_present(orig_pte) || !pfn_valid(pte_pfn(orig_pte))) return -EFAULT;
    if (pte_val(orig_pte) & PTE_UXN) return -EACCES;

    ptebp_log_page_instructions(page_vaddr, orig_pte);

    page = &g_ptebp_current.pages[point_slot];
    *page = (struct ptebp_page){.orig_pte = orig_pte, .page_vaddr = page_vaddr};
    return 0;
}

// 停止旧监控，准备全部页面并发布配置，再安装异常钩子并逐页启用 UXN。
static inline int start_ptebp_monitor(struct break_point *info)
{
    int status;

    if (!bp_info_is_valid(info))
    {
        ls_log_always_tag("ptebp", "start failed tgid=%d phase=config status=%d\n", info ? info->tgid : -1, -EINVAL);
        return -EINVAL;
    }

    if (!bp_info_find_configured_type(info, BP_BREAKPOINT_X, NULL))
    {
        ls_log_always_tag("ptebp", "start failed tgid=%d phase=points status=%d\n", info->tgid, -EINVAL);
        return -EINVAL;
    }

    mutex_lock(&g_ptebp_control_lock);
    status = ptebp_stop_locked();
    if (status)
    {
        mutex_unlock(&g_ptebp_control_lock);
        return status;
    }

    WRITE_ONCE(g_ptebp_current.mm, get_mm_by_pid(info->tgid));
    if (!g_ptebp_current.mm)
    {
        ls_log_always_tag("ptebp", "start failed tgid=%d phase=mm status=%d\n", info->tgid, -EINVAL);
        status = -EINVAL;
        goto remove_hooks;
    }

    mmap_read_lock(g_ptebp_current.mm);
    size_t next_slot = 0;
    struct bp_point *point;
    while ((point = bp_info_find_configured_type(info, BP_BREAKPOINT_X, &next_slot)))
    {
        size_t point_slot = point - info->points;
        status = ptebp_prepare_page(info, point_slot, g_ptebp_current.mm);
        if (status)
        {
            ls_log_always_tag("ptebp", "start failed tgid=%d phase=page slot=%zu status=%d\n", info->tgid, point_slot, status);
            goto finish_install;
        }
    }

    WRITE_ONCE(g_ptebp_current.info, info);
    status = -ENOENT;
    size_t hook_index;
    for (hook_index = 0; hook_index < ARRAY_SIZE(g_ptebp_fault_hooks); hook_index++)
    {
        status = inline_hook_install(g_ptebp_fault_hooks[hook_index]);
        if (!status) break;
    }
    if (status)
    {
        ls_log_always_tag("ptebp", "start failed tgid=%d phase=hook status=%d\n", info->tgid, status);
        goto finish_install;
    }

    for (size_t page_slot = 0; page_slot < ARRAY_SIZE(g_ptebp_current.pages); page_slot++)
    {
        const struct ptebp_page *page = &g_ptebp_current.pages[page_slot];
        if (!page->page_vaddr) continue;

        status = write_user_pte_value(g_ptebp_current.mm, page->page_vaddr, pte_val(page->orig_pte) | PTE_UXN);
        if (status)
        {
            ls_log_always_tag("ptebp", "start failed tgid=%d phase=arm slot=%zu status=%d\n", info->tgid, page_slot, status);
            break;
        }
    }

finish_install:
    mmap_read_unlock(g_ptebp_current.mm);
    if (!status)
    {
        ls_log_always_tag("ptebp", "start ok tgid=%d symbol=%s target=0x%llx mm=0x%llx\n", info->tgid, g_ptebp_fault_hooks[hook_index][0].target_sym, (unsigned long long)g_ptebp_fault_hooks[hook_index][0].target_addr, (unsigned long long)g_ptebp_current.mm);
        mutex_unlock(&g_ptebp_control_lock);
        return 0;
    }

remove_hooks:
    (void)ptebp_stop_locked();
    mutex_unlock(&g_ptebp_control_lock);
    return status;
}

#endif //ARM64_PTEDBG_H