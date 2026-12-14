#ifndef ARM64_STEPDBG_H
#define ARM64_STEPDBG_H

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/thread_info.h>
#include <linux/wait.h>

#include <asm/debug-monitors.h>
#include <asm/ptrace.h>
#include <asm/sysreg.h>
#include <asm/thread_info.h>

#include "inline_hook_frame.h"
#include "io_version/io_struct.h"
#include "klog/lsdriver_log.h"

struct stepbp_return_frame
{
    unsigned long return_addr;
    unsigned long generation;
    struct pt_regs *regs;
};

static struct
{
    pid_t tgid;
    struct break_point *info;
    void (*on_hit)(void *, void *, void *);
} g_stepbp_target;

static bool g_stepbp_stopping;
static unsigned long g_stepbp_generation;

static atomic_t g_stepbp_returns_inflight = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(g_stepbp_return_wait);

static DEFINE_MUTEX(g_stepbp_mutex);
static DEFINE_SPINLOCK(g_stepbp_lock);
static DEFINE_SPINLOCK(g_stepbp_hit_lock);

static bool stepbp_targets_task(struct task_struct *task)
{
    return task && g_stepbp_target.tgid > 0 && READ_ONCE(task->tgid) == g_stepbp_target.tgid;
}

static struct bp_point *stepbp_find_point(struct task_struct *task, const uint64_t *pc)
{
    if (!stepbp_targets_task(task)) return NULL;

    for (size_t index = 0; index < BP_CONFIG_MAX; index++)
    {
        struct bp_point *point = &g_stepbp_target.info->points[index];
        if (!bp_point_type_matches_task(point, BP_BREAKPOINT_X, task)) continue;
        if (pc && (untagged_addr(READ_ONCE(point->hit_addr)) & ~0x3ULL) != *pc) continue;
        return point;
    }
    return NULL;
}

// 设置返回现场的 SPSR.SS 位，配合 ret_to_user 中的 TIF_SINGLESTEP 打开 MDSCR.SS。
static inline void stepbp_set_regs_single_step(struct pt_regs *regs)
{
    if (regs) regs->pstate |= DBG_SPSR_SS;
}

// 清理返回现场的 SPSR.SS 位，停用后不再续发单步异常。
static inline void stepbp_clear_regs_single_step(struct pt_regs *regs)
{
    if (regs) regs->pstate &= ~DBG_SPSR_SS;
}

static inline void stepbp_enable_task_single_step(struct task_struct *task)
{
    if (!task) return;

    // 逐线程设置 TIF_SINGLESTEP，返回用户态时由 ret_to_user 打开当前 CPU 的 MDSCR.SS。
    set_ti_thread_flag(task_thread_info(task), TIF_SINGLESTEP);
    stepbp_set_regs_single_step(task_pt_regs(task));
}

static inline void stepbp_disable_task_single_step(struct task_struct *task)
{
    if (!task) return;

    clear_ti_thread_flag(task_thread_info(task), TIF_SINGLESTEP);
    stepbp_clear_regs_single_step(task_pt_regs(task));
}

static inline void stepbp_disable_current_hardware_step(struct pt_regs *regs)
{
    clear_thread_flag(TIF_SINGLESTEP);
    stepbp_clear_regs_single_step(regs);
    write_sysreg(read_sysreg(mdscr_el1) & ~DBG_MDSCR_SS, mdscr_el1);
    isb();
}

static inline void stepbp_apply_task_single_step(struct task_struct *task, bool enable)
{
    if (enable) stepbp_enable_task_single_step(task);
    else stepbp_disable_task_single_step(task);
}

static void stepbp_update_current_cpu(void *data)
{
    bool enable = *(bool *)data;
    if (!stepbp_targets_task(current)) return;

    if (enable && stepbp_find_point(current, NULL)) stepbp_enable_task_single_step(current);
    else stepbp_disable_current_hardware_step(task_pt_regs(current));
}

static int stepbp_apply_target_tasks(bool enable)
{
    pid_t target_tgid = g_stepbp_target.tgid;
    if (target_tgid <= 0) return 0;

    int touched_count = 0;
    rcu_read_lock();

    struct task_struct *target_task = find_task_by_vpid(target_tgid);
    if (!target_task)
    {
        struct task_struct *process;
        struct task_struct *task;
        for_each_process_thread(process, task)
        {
            if (!stepbp_targets_task(task)) continue;
            stepbp_apply_task_single_step(task, enable && stepbp_find_point(task, NULL));
            touched_count++;
        }
        goto out_unlock;
    }

    if (target_task->tgid == target_tgid)
    {
        stepbp_apply_task_single_step(target_task, enable && stepbp_find_point(target_task, NULL));
        touched_count++;

        struct task_struct *task;
        for_each_thread(target_task, task)
        {
            stepbp_apply_task_single_step(task, enable && stepbp_find_point(task, NULL));
            touched_count++;
        }
    }
    else
    {
        stepbp_apply_task_single_step(target_task, enable && stepbp_find_point(target_task, NULL));
        touched_count = 1;
    }

out_unlock:
    rcu_read_unlock();

    stepbp_update_current_cpu(&enable);
    smp_call_function(stepbp_update_current_cpu, &enable, 1);
    return touched_count;
}

static void __attribute__((used, __noinline__)) stepbp_finish_syscall_trace_exit(struct stepbp_return_frame *frame)
{
    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    if (frame->generation == g_stepbp_generation)
    {
        if (!g_stepbp_stopping && stepbp_find_point(current, NULL)) stepbp_enable_task_single_step(current);
        else stepbp_disable_current_hardware_step(frame->regs);
    }
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    if (atomic_dec_and_test(&g_stepbp_returns_inflight)) wake_up_all(&g_stepbp_return_wait);
}

__attribute__((naked, used)) void ret_trampoline_stepbp_syscall_trace_exit(void)
{
    asm volatile("mov x0, sp\n"
                 "bl stepbp_finish_syscall_trace_exit\n"
                 "ldp x16, xzr, [sp], #304\n"
                 "ret x16\n");
}

/*
syscall_trace_exit() 在 _TIF_SINGLESTEP 下调用 report_syscall(PTRACE_SYSCALL_EXIT)，
对用户态表现为 ptrace pseudo-step SIGTRAP。入口临时清除标志，待 audit/trace/rseq
执行完毕后由返回跳板恢复单步状态。
*/
static int work_trampoline_stepbp_syscall_trace_exit(struct pt_regs *hook_regs)
{
    if (!hook_regs) return 0;

    struct pt_regs *regs = (struct pt_regs *)hook_regs->regs[0];
    if (!regs || !user_mode(regs)) return 0;

    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    bool target_task = g_stepbp_stopping ? stepbp_targets_task(current) : !!stepbp_find_point(current, NULL);
    unsigned long generation = g_stepbp_generation;
    if (target_task && test_thread_flag(TIF_SINGLESTEP))
    {
        struct stepbp_return_frame *frame = hook_frame_metadata(hook_regs);
        frame->return_addr = hook_regs->regs[30];
        frame->generation = generation;
        frame->regs = regs;

        atomic_inc(&g_stepbp_returns_inflight);
        hook_regs->sp = (unsigned long)frame;
        hook_regs->regs[30] = (unsigned long)ret_trampoline_stepbp_syscall_trace_exit;

        stepbp_set_regs_single_step(regs);
        clear_thread_flag(TIF_SINGLESTEP);
    }
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    return 0;
}

static int __attribute__((used, __noinline__)) stepbp_finish_call_step_hook(int native_result, struct stepbp_return_frame *frame)
{
    struct pt_regs *regs = frame->regs;
    struct bp_point *point = NULL;
    bool target_task = false;

    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    bool generation_matches = frame->generation == g_stepbp_generation;
    if (generation_matches)
    {
        bool stopping = g_stepbp_stopping;
        target_task = stopping ? stepbp_targets_task(current) : !!stepbp_find_point(current, NULL);
        if (target_task && !stopping && native_result != DBG_HOOK_HANDLED) point = stepbp_find_point(current, &regs->pc);
    }
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    int result = native_result;
    if (!generation_matches || target_task) result = DBG_HOOK_HANDLED;

    if (point)
    {
        spin_lock_irqsave(&g_stepbp_hit_lock, flags);
        if (!READ_ONCE(g_stepbp_stopping) && READ_ONCE(g_stepbp_generation) == frame->generation)
        {
            struct fp_regs fp_regs __attribute__((__uninitialized__));
            read_all_q_regs(&fp_regs);
            g_stepbp_target.on_hit(regs, &fp_regs, point);
            write_all_q_regs(&fp_regs);
        }
        spin_unlock_irqrestore(&g_stepbp_hit_lock, flags);
    }

    spin_lock_irqsave(&g_stepbp_lock, flags);
    if (frame->generation == g_stepbp_generation)
    {
        if (!g_stepbp_stopping && stepbp_find_point(current, NULL)) stepbp_enable_task_single_step(current);
        else stepbp_disable_current_hardware_step(frame->regs);
    }
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    if (atomic_dec_and_test(&g_stepbp_returns_inflight)) wake_up_all(&g_stepbp_return_wait);
    return result;
}

__attribute__((naked, used)) void ret_trampoline_stepbp_call_step_hook(void)
{
    asm volatile("mov x1, sp\n"
                 "bl stepbp_finish_call_step_hook\n"
                 "ldp x16, xzr, [sp], #304\n"
                 "ret x16\n");
}

// call_step_hook 入口只安装返回后处理；原生 uprobe/perf step hook 先完整执行。
static int work_trampoline_stepbp_single_step(struct pt_regs *hook_regs)
{
    if (!hook_regs) return 0;

    struct pt_regs *regs = (struct pt_regs *)hook_regs->regs[0];
    if (!regs) return 0;

    // 只处理 EL0 单步异常。
    if (!user_mode(regs)) return 0;

    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    bool target_task = g_stepbp_stopping ? stepbp_targets_task(current) : !!stepbp_find_point(current, NULL);
    unsigned long generation = g_stepbp_generation;
    if (target_task)
    {
        struct stepbp_return_frame *frame = hook_frame_metadata(hook_regs);
        frame->return_addr = hook_regs->regs[30];
        frame->generation = generation;
        frame->regs = regs;

        atomic_inc(&g_stepbp_returns_inflight);
        hook_regs->sp = (unsigned long)frame;
        hook_regs->regs[30] = (unsigned long)ret_trampoline_stepbp_call_step_hook;
    }
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    return 0;
}

// 切换时为安装后新建或切入的目标线程更新单步状态。
static int work_trampoline_stepbp_switch(struct pt_regs *hook_regs)
{
    if (!hook_regs) return 0;

    struct task_struct *next = (struct task_struct *)hook_regs->regs[1];
    pid_t target_tgid = 0;
    bool enable = false;

    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    if (!g_stepbp_stopping && stepbp_targets_task(next))
    {
        target_tgid = g_stepbp_target.tgid;
        enable = !!stepbp_find_point(next, NULL);
    }
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    if (target_tgid) stepbp_apply_task_single_step(next, enable);
    return 0;
}

static struct hook_entry g_stepbp_required_hooks[] = {
    HOOK_ENTRY("call_step_hook", work_trampoline_stepbp_single_step),
    HOOK_ENTRY("syscall_trace_exit", work_trampoline_stepbp_syscall_trace_exit),
};

static struct hook_entry g_stepbp_switch_hook[] = {
    HOOK_ENTRY("__switch_to", work_trampoline_stepbp_switch),
};

static int stepbp_install_required_hooks(void)
{
    int count = ARRAY_SIZE(g_stepbp_required_hooks);
    for (int index = 0; index < count; index++)
    {
        int status = hook_entry_install(&g_stepbp_required_hooks[index]);
        if (status)
        {
            ls_log_always_tag("stepbp", "required hook failed index=%d symbol=%s status=%d target=0x%llx patch_text=0x%llx\n", index, g_stepbp_required_hooks[index].target_sym, status, (unsigned long long)g_stepbp_required_hooks[index].target_addr, (unsigned long long)fn_aarch64_insn_patch_text);
            while (--index >= 0) hook_entry_remove(&g_stepbp_required_hooks[index]);
            return status;
        }
    }
    return 0;
}

static void stepbp_remove_required_hooks(void)
{
    for (int index = (int)ARRAY_SIZE(g_stepbp_required_hooks) - 1; index >= 0; index--)
    {
        hook_entry_remove(&g_stepbp_required_hooks[index]);
    }
}

static void stepbp_install_optional_switch_hook(void)
{
    int status = inline_hook_install(g_stepbp_switch_hook);
    if (status)
    {
        ls_log_always_tag("stepbp", "optional switch hook skipped status=%d target=0x%llx\n", status, (unsigned long long)g_stepbp_switch_hook[0].target_addr);
        return;
    }
}

// 调用方持有 g_stepbp_mutex；先清理目标线程保存现场，再移除 hook。
static void stepbp_stop_monitor_locked(bool clear_config)
{
    if (!g_stepbp_target.tgid) return;

    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    g_stepbp_generation++;
    WRITE_ONCE(g_stepbp_stopping, true);
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    spin_lock_irqsave(&g_stepbp_hit_lock, flags);
    spin_unlock_irqrestore(&g_stepbp_hit_lock, flags);

    stepbp_apply_target_tasks(false);

    inline_hook_remove(g_stepbp_switch_hook);
    stepbp_remove_required_hooks();
    wait_event(g_stepbp_return_wait, atomic_read(&g_stepbp_returns_inflight) == 0);

    spin_lock_irqsave(&g_stepbp_lock, flags);
    struct break_point *info = g_stepbp_target.info;
    __builtin_memset(&g_stepbp_target, 0, sizeof(g_stepbp_target));
    g_stepbp_generation++;
    WRITE_ONCE(g_stepbp_stopping, false);
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    if (clear_config) __builtin_memset(info, 0, sizeof(*info));
}

// 安装 STEPBP：绑定配置项、hook call_step_hook，并启用目标线程单步。
static inline int start_stepbp_monitor(struct break_point *info, void (*on_hit)(void *, void *, void *))
{
    struct bp_point *first_point = bp_info_find_configured_scoped_type(info, BP_BREAKPOINT_X);
    if (!on_hit || !first_point)
    {
        ls_log_always_tag("stepbp", "start rejected tgid=%d no active execute point\n", info ? READ_ONCE(info->tgid) : -1);
        return -EINVAL;
    }

    pid_t target_tgid = READ_ONCE(info->tgid);

    mutex_lock(&g_stepbp_mutex);
    stepbp_stop_monitor_locked(false);

    int status = stepbp_install_required_hooks();
    if (status)
    {
        ls_log_always_tag("stepbp", "hook install failed tgid=%d status=%d\n", target_tgid, status);
        goto out_unlock;
    }

    stepbp_install_optional_switch_hook();

    unsigned long flags;
    spin_lock_irqsave(&g_stepbp_lock, flags);
    g_stepbp_target.tgid = target_tgid;
    g_stepbp_target.info = info;
    g_stepbp_target.on_hit = on_hit;
    g_stepbp_generation++;
    spin_unlock_irqrestore(&g_stepbp_lock, flags);

    stepbp_apply_target_tasks(true);
    status = 0;

out_unlock:
    mutex_unlock(&g_stepbp_mutex);
    return status;
}

// 停止 STEPBP：串行化安装和卸载，避免并发替换 hook 和全局配置。
static inline void stop_stepbp_monitor(bool clear_config)
{
    mutex_lock(&g_stepbp_mutex);
    stepbp_stop_monitor_locked(clear_config);
    mutex_unlock(&g_stepbp_mutex);
}

#endif // ARM64_STEPDBG_H