
#ifndef INLINE_HOOK_FRAME_H
#define INLINE_HOOK_FRAME_H
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/rculist.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <asm/cacheflush.h>
#include <asm/memory.h>
#include <asm/pgtable.h>
#include <asm/pgtable-prot.h>
#include <asm/ptrace.h>
#include <asm/tlbflush.h>
#include "arm64_decode/arm64_decode.h"
#include "arm64_encode/arm64_encode.h"
#include "arm64_reg.h"
#include "export_fun.h"
#include "klog/lsdriver_log.h"

/*
inline hook框架
kprobe 被 NOKPROBE_SYMBOL 拒绝(-EINVAL)，ftrace 未开启
因此改用 inline hook 方案：
需要注意的是paciasp 指令和bti c指令，这是函数的第一条
PAC 防返回导向攻击（ROP），BTI 防跳转导向攻击（JOP）
现在paciasp全局启用，内核90%函数都有 ，这种强语义的搬到跳板执行可能有风险
bti只限制br/blr间接跳
paciasp指令包含bti功能
内核函数90%以上都包含paciasp指令，部分用bti

2026/08/05 OnePlus 13 ：
目标函数入口已经存在其他模块安装的 kprobe。ARM64 kprobe 会把被探测指令替换为 BRK #4，
并把被替换前的真实原指令保存在 struct kprobe::opcode 中。
inline hook 安装时，hook_save_orig_insts() 把目标入口现场的 BRK #4 当成普通原指令保存，
随后 trampoline_build() 又把它原样复制到跳板 replay_inst[]。执行回放时 PC 已经位于
inline_hook_trampoline_slots（本次现场为 slot 2 的 replay_inst[0]），不再是 kprobe 登记的原目标地址。
kprobe 异常处理按当前跳板 PC 调用 get_kprobe() 时找不到对应 struct kprobe，导致 BRK #4
无法作为正常 kprobe 命中处理，最终触发 kernel panic。

修复方式：hook_relocate_replay_insts() 在 relocation 阶段识别 BRK #4，按原始 source_pc
查找现有 struct kprobe，从 probe->opcode 取出真实原指令，只替换 tramp_code[] 中的回放副本；
saved_inst[] 继续保留目标入口的 BRK 现场，供卸载 inline hook 时恢复kprobe替换的brk

2026/11/17 OnePlus 16：
这里修复了我很早就想到的paciasp/pacibsp和bti安全特性问题
秉承者运行没问题就不动的原则，一直没有管，由于新hook函数越来越多导致因这个崩溃
我使用了一个极其精妙设计新思路!
把hook的函数统一patch 为bti jc +长跳转解决全部

原函数入口正常函数序言:  
    patch 为 bti: 在调用者br/blr进入下拥有合法落点，调用者b/bl进bti不会触发硬件同步异常Branch Target Exception
    hook回放区: 顺序执行会回放原始函数序言，不顺序不回放直接回上层
    所以正常序言patch bti完美运行
原函数入口bti:
    patch为 bti: 刚好符合，语义完全没变，正常运行
    hook回放区: 顺序执行会回放原入口bti,由于不是间接跳所以不触发Branch Target Exception panic,不顺序不回放直接回上层
    所以入口bti patch bti完美运行
原函数入口paciasp/pacibsp:
    patch为 bti: 刚好符合paciasp/pacibsp兼任的隐式 bti 落点,正常运行
    hook回放区: 顺序执行会回放paciasp/pacibsp生成签名，原函数结尾AUTIASP/AUTIBSP认证签名,由于不顺序执行下不签名也不认证所以不触发PAC Fail exception，不顺序不回放直接回上层
    所以入口paciasp/pacibsp patch bti完美运行，

2026/12/23 Redmi K Pad 2：
跳板槽位位于本模块代码段，与目标内核函数可能相距数百 MiB。回放区中的 PC 相对分支指令
(B/BL 为 ±128 MiB，B.cond/CBZ/CBNZ 为 ±1 MiB，TBZ/TBNZ 为 ±32 KiB) 按 replay_pc 直接重编码时，
偏移超出编码范围，arm64_encode_b() 等返回 -ERANGE(-34)，导致入口安装失败并回滚，例如：
    lsdriver: hook: branch relocation failed source=0xffffffe8cc6f0620 replay=0xffffffe8b4f45894 target=0xffffffe8cc6f064c inst=1400000b status=-34
    lsdriver: task_hide: proc PID hooks install failed: -34, TGID 10380

修复方式：模板 120 word 与回放区索引全部不变，仅在每个槽位末尾追加 32 word 远跳桩区，
桩区不参与顺序执行。重定位报 -ERANGE 且目标不在入口被覆盖的 5 word 内时，把 replay[i] 改写为
同一槽位内的短跳 b <stub>，由桩完成绝对跳转：
    B       : ldr x16, literal; ret x16; .quad target                                            (4 word)
    BL      : ldr x16, literal; adr x30, replay_next; ret x16; .quad target; nop                  (6 word)
    B.cond  : b.!cond continue; ldr x16, literal; ret x16; .quad target; continue: b replay_next  (6 word)
    CBZ 等  : 同样先按相反条件跳过桩，条件成立才落入绝对跳桩，不成立顺序落到 continue 回放后续指令    (6 word)
桩内仅用 x16(IP0) 作为暂存(与入口长跳一致)，用 ret 而非 br，避免对函数中部目标触发 BTI。
每个桩内的 b 与 ldr literal 都只相对桩自身附近寻址，必然在范围内；5 条回放最坏 5*6=30 word <= 32 word。
*/

#define HOOK_STUB_WORDS     5
#define HOOK_STUB_BYTES     (HOOK_STUB_WORDS * 4)
#define HOOK_METADATA_BYTES 32
#define HOOK_REGS_BYTES     272
#define HOOK_FRAME_BYTES    (HOOK_METADATA_BYTES + HOOK_REGS_BYTES)

#define TRAMP_TEMPLATE_WORDS    120
// 跳板末尾追加一段不参与顺序执行的远跳桩区：当跳板与目标函数相距超过分支指令范围时，
// 回放区单条分支先跳到本区内的桩，由桩用 ldr+ret 完成绝对跳转再回到回放流程。
#define TRAMP_FAR_STUB_WORDS    32
#define TRAMP_FAR_STUB_BASE     TRAMP_TEMPLATE_WORDS
#define TRAMP_WORDS             (TRAMP_TEMPLATE_WORDS + TRAMP_FAR_STUB_WORDS)
#define TRAMP_BYTES             (TRAMP_WORDS * 4)
#define TRAMP_SLOT_COUNT        50
#define TRAMP_REPLAY_INST_INDEX 57
#define TRAMP_RET_TO_ORIG_INDEX 62
#define TRAMP_RET_SLOT_INDEX    116
#define TRAMP_WORK_SLOT_INDEX   118

#define HOOK_STR_1(x) #x
#define HOOK_STR(x)   HOOK_STR_1(x)

// 用符号链接下面汇编代码段，安装hook时patch为跳板代码
extern uint32_t inline_hook_trampoline_slots[];

asm(".pushsection .text\n\t"
    ".balign 8\n\t"
    ".globl inline_hook_trampoline_slots\n\t"
    "inline_hook_trampoline_slots:\n\t"
    ".rept " HOOK_STR(TRAMP_SLOT_COUNT *TRAMP_WORDS) "\n\t"
                                                     ".word 0xD503201F\n\t"
                                                     ".endr\n\t"
                                                     ".popsection\n\t");

// 一条 hook 的描述
struct hook_entry
{
    const char *target_sym; // 目标函数符号名
    uint64_t target_addr;   // 运行时填充
    void *work_fn;          // 工作函数指针: int (*)(struct pt_regs *regs),根据arm64调用约定，参数放在x0寄存器里,下面汇编会把pt_regs结构体指针放到x0传给工作函数

    /* 框架内部 */
    uint32_t *trampoline;                 // 模块代码段预留的跳板
    uint32_t saved_inst[HOOK_STUB_WORDS]; // 目标函数入口被覆盖的原始指令
    bool installed;                       // 是否已安装
    int slot_index;                       // 分配到的槽位，-1 表示未分配
};

// 槽位指针同时记录占用状态，并供卸载全部 hook 时找到保存的原始指令。
static struct hook_entry *g_slot_entries[TRAMP_SLOT_COUNT];

// 分配并获取一个槽位
static int slot_alloc(struct hook_entry *entry, uint32_t **trampoline_out)
{
    for (int i = 0; i < TRAMP_SLOT_COUNT; i++)
    {
        if (g_slot_entries[i]) continue;
        g_slot_entries[i] = entry;
        *trampoline_out = inline_hook_trampoline_slots + i * TRAMP_WORDS;
        return i;
    }
    return -ENOSPC;
}
// 释放槽位
static void slot_free(int index)
{
    g_slot_entries[index] = NULL;
}

// patch预留代码段
__attribute__((no_sanitize("cfi", "kcfi"))) static int trampoline_patch(uint32_t *dst, const uint32_t *src)
{
    if (!fn_aarch64_insn_patch_text) return -ENOENT;

    void *addrs[TRAMP_WORDS];
    for (int i = 0; i < TRAMP_WORDS; i++) addrs[i] = (void *)&dst[i];

    return fn_aarch64_insn_patch_text(addrs, (uint32_t *)src, TRAMP_WORDS);
}
// 保存目标入口即将被覆盖的原始AArch64指令word。
static void hook_save_orig_insts(uint64_t addr, uint32_t *insts, int count)
{
    // AArch64指令天然4字节对齐，这里逐条READ_ONCE保存入口被覆盖的指令word。
    for (int i = 0; i < count; i++) insts[i] = READ_ONCE(*(uint32_t *)(addr + i * 4));
}

// 分配跳板尾部远跳桩区的空间。桩区不参与顺序执行，每个槽位各自维护游标。
static int hook_far_stub_alloc(uint64_t *cursor, uint64_t end, int words, uint64_t *stub_addr)
{
    if (!cursor || !stub_addr || words <= 0) return -EINVAL;
    uint64_t size = (uint64_t)words * sizeof(uint32_t);
    if (*cursor + size > end) return -ENOSPC;
    *stub_addr = *cursor;
    *cursor += size;
    return 0;
}

// 生成远跳桩。调用点 replay[i] 已被改写为 b <stub>，桩执行完后必须回到回放流程：
//   B       : ldr x16, literal; ret x16; .quad target                                            (4 words)
//   BL      : ldr x16, literal; adr x30, replay_next; ret x16; .quad target; nop                (6 words, 8 字节对齐)
//   B.cond  : b.!cond continue; ldr x16, literal; ret x16; .quad target; continue: b replay_next (6 words)
//   CBZ 等  : 同样先反条件跳回 continue，未跳走才经绝对桩跳到目标                                 (6 words)
// 仅使用 x16(IP0) 作为跳转暂存，与入口长跳一致；用 ret 而非 br/blr，避免对函数中部目标触发 BTI。
static int hook_emit_far_branch_stub(const struct arm64_decoded_instruction *decoded, uint64_t stub_addr, uint64_t target, uint64_t replay_next, uint32_t *stub)
{
    // B.cond 的 AL/NV(0xE/0xF) 都是恒跳转，按无条件 B 处理，避免反条件后仍恒跳回 continue。
    bool always_branch = decoded->instruction == ARM64_INST_B || (decoded->instruction == ARM64_INST_B_COND && decoded->condition >= 14);
    if (always_branch)
    {
        int status = arm64_encode_ldr_literal(ARM64_ENCODE_LS_GPR64, 16, stub_addr, stub_addr + 8, &stub[0]);
        if (status) return status;
        status = arm64_encode_ret(16, &stub[1]);
        if (status) return status;
        __builtin_memcpy(&stub[2], &target, sizeof(target));
        return 0;
    }
    switch (decoded->instruction)
    {
    case ARM64_INST_BL:
    {
        // ldr 位于 stub+0，字面量位于 stub+12；adr 先把 x30 设成回放的下一条指令，模拟 BL 的 LR 语义。
        int status = arm64_encode_ldr_literal(ARM64_ENCODE_LS_GPR64, 16, stub_addr, stub_addr + 12, &stub[0]);
        if (status) return status;
        status = arm64_encode_adr(30, stub_addr + 4, replay_next, &stub[1]);
        if (status) return status;
        status = arm64_encode_ret(16, &stub[2]);
        if (status) return status;
        __builtin_memcpy(&stub[3], &target, sizeof(target));
        return arm64_encode_nop(&stub[5]); // 对齐到 6 word，保证后续桩仍 8 字节对齐
    }
    default:
        break;
    }

    uint64_t continue_addr = stub_addr + 20;
    int status;
    switch (decoded->instruction)
    {
    case ARM64_INST_B_COND:
        status = arm64_encode_b_cond(stub_addr, continue_addr, (uint8_t)(decoded->condition ^ 1U), &stub[0]);
        break;
    case ARM64_INST_CBZ:
        status = arm64_encode_cbnz(stub_addr, continue_addr, decoded->operand_width == 64, decoded->rt, &stub[0]);
        break;
    case ARM64_INST_CBNZ:
        status = arm64_encode_cbz(stub_addr, continue_addr, decoded->operand_width == 64, decoded->rt, &stub[0]);
        break;
    case ARM64_INST_TBZ:
        status = arm64_encode_tbnz(stub_addr, continue_addr, decoded->immediate, decoded->rt, &stub[0]);
        break;
    case ARM64_INST_TBNZ:
        status = arm64_encode_tbz(stub_addr, continue_addr, decoded->immediate, decoded->rt, &stub[0]);
        break;
    default:
        return -EINVAL;
    }
    if (status) return status;
    status = arm64_encode_ldr_literal(ARM64_ENCODE_LS_GPR64, 16, stub_addr + 4, stub_addr + 12, &stub[1]);
    if (status) return status;
    status = arm64_encode_ret(16, &stub[2]);
    if (status) return status;
    __builtin_memcpy(&stub[3], &target, sizeof(target));
    return arm64_encode_b(continue_addr, replay_next, &stub[5]);
}

// ADR/ADRP、立即数分支、literal load/prefetch 按跳板 PC 原地单条重编码，超出各自范围或无法保持语义时拒绝安装。
__attribute__((no_sanitize("cfi", "kcfi"))) static int hook_relocate_replay_insts(uint64_t source_addr, uint64_t trampoline_addr, uint32_t *trampoline_code, int count)
{
    if (!trampoline_code || count <= 0 || count > HOOK_STUB_WORDS) return -EINVAL;
    uint32_t *insts = &trampoline_code[TRAMP_REPLAY_INST_INDEX];
    uint64_t replay_addr = trampoline_addr + TRAMP_REPLAY_INST_INDEX * sizeof(uint32_t);
    uint64_t stub_cursor = trampoline_addr + TRAMP_FAR_STUB_BASE * sizeof(uint32_t);
    const uint64_t stub_end = trampoline_addr + TRAMP_WORDS * sizeof(uint32_t);

    // 由统一编码器生成 BRK #4 的指令
    // ARM64 kprobe 用 BRK #4 替换被探测指令，原指令保存在 struct kprobe::opcode。
    uint32_t kprobe_brk_inst;
    {
        int ret = arm64_encode_brk(4U, &kprobe_brk_inst);
        if (ret) return ret;
    }

    for (int i = 0; i < count; i++)
    {
        uint64_t source_pc = source_addr + i * sizeof(uint32_t);

        // saved_inst[] 保留目标入口的真实现场；这里只解包 tramp_code[] 中的回放副本，
        // 避免把 kprobe 的 BRK 搬到跳板后因跳板地址不在 kprobe 表中而触发未处理异常。
        if (insts[i] == kprobe_brk_inst)
        {
            // kallsyms 解析内部会临时注册 kprobe，可能调度，不能放在下面的禁抢占区间中。
            // get_kprobe 未导出，首次需要时通过 kallsyms 解析并缓存其精确函数签名。
            static struct kprobe *(*fn_get_kprobe)(void *addr);
            if (!fn_get_kprobe) fn_get_kprobe = (void *)generic_kallsyms_lookup_name("get_kprobe");
            if (!fn_get_kprobe)
            {
                ls_log_always_tag("hook", "get_kprobe symbol not found for source=0x%llx\n", (unsigned long long)source_pc);
                return -ENOENT;
            }
            // 只用于识别同一地址的聚合 probe，不调用这个内核分发函数。
            static int (*fn_aggr_pre_handler)(struct kprobe *probe, struct pt_regs *regs);
            if (!fn_aggr_pre_handler) fn_aggr_pre_handler = (void *)generic_kallsyms_lookup_name("aggr_pre_handler");
            if (!fn_aggr_pre_handler)
            {
                //这个失败无关紧要记录输出，继续安装
                ls_log_always_tag("hook", "aggr_pre_handler symbol not found for source=0x%llx; entry handlers only\n", (unsigned long long)source_pc);
            }

            // 保存从 struct kprobe::opcode 读取的原指令，即目标地址被 BRK #4 替换前的指令。
            uint32_t original_inst = 0;
            bool resolved = false;
            preempt_disable();
            rcu_read_lock();
            {
                struct kprobe *probe = fn_get_kprobe((void *)source_pc);
                // 同时校验表项地址和目标现场仍为 BRK #4，拒绝使用已变化或不匹配的表项。
                if (probe && probe->addr == (kprobe_opcode_t *)source_pc && READ_ONCE(*(uint32_t *)source_pc) == kprobe_brk_inst)
                {
                    original_inst = READ_ONCE(probe->opcode);
                    resolved = true;
                    if (fn_aggr_pre_handler && READ_ONCE(probe->pre_handler) == fn_aggr_pre_handler)
                    {
                        // 聚合入口只是内核分发器；继续列出启用子 probe 的回调，才能看到实际处理函数及模块。
                        ls_log_always_tag("hook", "kprobe target=%ps dispatcher=%ps\n", (void *)source_pc, (void *)fn_aggr_pre_handler);
                        struct kprobe *child;
                        list_for_each_entry_rcu(child, &probe->list, list)
                        {
                            if (READ_ONCE(child->flags) & KPROBE_FLAG_DISABLED) continue;
                            ls_log_always_tag("hook", "kprobe target=%ps pre_handler=%ps post_handler=%ps\n", (void *)source_pc, (void *)READ_ONCE(child->pre_handler), (void *)READ_ONCE(child->post_handler));
                        }
                    }
                    else
                    {
                        ls_log_always_tag("hook", "kprobe target=%ps pre_handler=%ps post_handler=%ps\n", (void *)source_pc, (void *)READ_ONCE(probe->pre_handler), (void *)READ_ONCE(probe->post_handler));
                    }
                }
            }
            rcu_read_unlock();
            preempt_enable();

            if (!resolved)
            {
                ls_log_always_tag("hook", "kprobe BRK has no matching live probe source=0x%llx\n", (unsigned long long)source_pc);
                return -EBUSY;
            }
            // 防止异常或嵌套状态把另一个 BRK #4 再次复制到跳板，形成同样的崩溃路径。
            if (original_inst == kprobe_brk_inst)
            {
                ls_log_always_tag("hook", "kprobe opcode recursively contains BRK source=0x%llx\n", (unsigned long long)source_pc);
                return -ELOOP;
            }

            // 只替换回放副本；e->saved_inst[] 仍保存 BRK 现场，卸载时按原现场恢复。
            insts[i] = original_inst;
        }

        // 对解包后的真实原指令继续执行 PC 相对指令重定位和不支持指令检查。
        struct arm64_decoded_instruction decoded;
        {
            enum arm64_decode_status decode_status = arm64_decode_instruction(insts[i], &decoded);
            if (decode_status != ARM64_DECODE_OK)
            {
                ls_log_always_tag("hook", "instruction cannot be replayed status=%u addr=0x%llx inst=%08x\n", decode_status, (unsigned long long)source_pc, insts[i]);
                return -EOPNOTSUPP;
            }
        }

        uint64_t replay_pc = replay_addr + i * sizeof(uint32_t);
        switch (decoded.instruction_class)
        {
        case ARM64_INSTRUCTION_CLASS_DATA_PROCESSING_IMMEDIATE:
        {
            if (decoded.instruction != ARM64_INST_ADR && decoded.instruction != ARM64_INST_ADRP) continue;

            bool page_relative = decoded.instruction == ARM64_INST_ADRP;
            uint64_t source_base = page_relative ? source_pc & ~0xFFFULL : source_pc;
            uint64_t target = source_base + decoded.offset;
            int status = page_relative ? arm64_encode_adrp(decoded.rd, replay_pc, target, &insts[i]) : arm64_encode_adr(decoded.rd, replay_pc, target, &insts[i]);

            if (status)
            {
                ls_log_always_tag("hook", "%s relocation out of range source=0x%llx replay=0x%llx target=0x%llx inst=%08x\n", page_relative ? "adrp" : "adr", (unsigned long long)source_pc, (unsigned long long)replay_pc, (unsigned long long)target, insts[i]);
                return status;
            }
            break;
        }
        case ARM64_INSTRUCTION_CLASS_BRANCH_EXCEPTION_SYSTEM:
        {
            // B/BL/B.cond/CBZ/CBNZ/TBZ/TBNZ 等立即数分支使用当前PC计算目标，不能原样搬到跳板回放区，
            // 否则会基于 replay_pc 跳到错误地址；只有完成目标重定位后才能安全回放。
            // BR/BLR 的目标由寄存器给出，仍保留原指令；此处不修正被入口长跳覆盖的 X16 或寄存器内的目标地址。
            /*
            B 是同函数内部的跳转，也是正常尾调用，也可能被hook了
            B/BL 为 [-128 MiB, +128 MiB - 4]，B.cond/CBZ/CBNZ 为 [-1 MiB, +1 MiB - 4]，TBZ/TBNZ 为 [-32 KiB, +32 KiB - 4]。

            */
            uint64_t target = source_pc + decoded.offset;
            uint64_t target_offset = target - source_addr;
            bool in_covered = target_offset < (uint64_t)count * sizeof(uint32_t);
            // 跳入被覆盖区时改跳对应回放指令，不能落入已 patch 的入口；覆盖区末尾仍跳回原函数。
            if (in_covered) target = replay_addr + target_offset;

            int status;
            switch (decoded.instruction)
            {
            case ARM64_INST_B:
                status = arm64_encode_b(replay_pc, target, &insts[i]);
                break;
            case ARM64_INST_BL:
                status = arm64_encode_bl(replay_pc, target, &insts[i]);
                break;
            case ARM64_INST_B_COND:
                status = arm64_encode_b_cond(replay_pc, target, decoded.condition, &insts[i]);
                break;
            case ARM64_INST_CBZ:
                status = arm64_encode_cbz(replay_pc, target, decoded.operand_width == 64, decoded.rt, &insts[i]);
                break;
            case ARM64_INST_CBNZ:
                status = arm64_encode_cbnz(replay_pc, target, decoded.operand_width == 64, decoded.rt, &insts[i]);
                break;
            case ARM64_INST_TBZ:
                status = arm64_encode_tbz(replay_pc, target, decoded.immediate, decoded.rt, &insts[i]);
                break;
            case ARM64_INST_TBNZ:
                status = arm64_encode_tbnz(replay_pc, target, decoded.immediate, decoded.rt, &insts[i]);
                break;
            default:
                continue;
            }
            if (status == -ERANGE && !in_covered)
            {
                // 跳板与目标函数可能相距数百 MiB，超出 B/BL(±128 MiB)、B.cond/CBZ/CBNZ(±1 MiB)、TBZ/TBNZ(±32 KiB) 的直接寻址范围。
                // 此时把 replay[i] 改为 b <stub>，跳到本槽位尾部远跳桩，由桩装载绝对目标后再 ret 过去。
                uint64_t replay_next = replay_pc + sizeof(uint32_t);
                uint64_t stub_addr = 0;
                bool always_branch = decoded.instruction == ARM64_INST_B || (decoded.instruction == ARM64_INST_B_COND && decoded.condition >= 14);
                int stub_words = always_branch ? 4 : 6; // BL 与条件分支桩均按 6 word 对齐
                uint32_t stub_code[6];
                int stub_status = hook_far_stub_alloc(&stub_cursor, stub_end, stub_words, &stub_addr);
                if (!stub_status) stub_status = hook_emit_far_branch_stub(&decoded, stub_addr, target, replay_next, stub_code);
                if (!stub_status) stub_status = arm64_encode_b(replay_pc, stub_addr, &insts[i]);
                if (!stub_status)
                {
                    uint32_t *stub_dst = &trampoline_code[(stub_addr - trampoline_addr) / sizeof(uint32_t)];
                    __builtin_memcpy(stub_dst, stub_code, (size_t)stub_words * sizeof(uint32_t));
                    ls_log_always_tag("hook", "branch far stub source=0x%llx replay=0x%llx target=0x%llx stub=0x%llx inst=%08x\n", (unsigned long long)source_pc, (unsigned long long)replay_pc, (unsigned long long)target, (unsigned long long)stub_addr, insts[i]);
                    status = 0;
                }
                else
                {
                    status = stub_status;
                }
            }
            if (status)
            {
                ls_log_always_tag("hook", "branch relocation failed source=0x%llx replay=0x%llx target=0x%llx inst=%08x status=%d\n", (unsigned long long)source_pc, (unsigned long long)replay_pc, (unsigned long long)target, insts[i], status);
                return status;
            }
            break;
        }
        case ARM64_INSTRUCTION_CLASS_LOAD_STORE:
        {
            // 普通寄存器基址/栈基址 load/store 可以原样回放；literal load / prefetch 按原数据地址重编码。
            enum arm64_encode_load_store_kind kind = ARM64_ENCODE_LS_GPR32;
            uint32_t access_bytes = decoded.operand_width / 8;
            switch (decoded.instruction)
            {
            case ARM64_INST_LDR_GPR_LITERAL:
                kind = decoded.operand_width == 64 ? ARM64_ENCODE_LS_GPR64 : ARM64_ENCODE_LS_GPR32;
                break;
            case ARM64_INST_LDRSW_LITERAL:
                kind = ARM64_ENCODE_LS_LDRSW;
                access_bytes = sizeof(uint32_t); // LDRSW 读取 4 字节后符号扩展到 64 位，不是读取 8 字节。
                break;
            case ARM64_INST_LDR_FP_SIMD_LITERAL:
                kind = decoded.operand_width == 128 ? ARM64_ENCODE_LS_SIMD128 : decoded.operand_width == 64 ? ARM64_ENCODE_LS_FP64 : ARM64_ENCODE_LS_FP32;
                break;
            case ARM64_INST_PRFM_LITERAL:
                access_bytes = 0; // PRFM 只保留预取地址及操作字段，不读取字面量的内容。
                break;
            default:
                continue;
            }
            uint64_t target = source_pc + decoded.offset;
            /*
            literal 指向数据而不是执行位置，不能像分支那样映射到已重编码的回放指令。
            若读取范围与入口覆盖区重叠（包含从区外跨入），安装后会读到 patch 数据，直接拒绝。
            保持原数据地址并单条编码，范围为 [-1 MiB, +1 MiB - 4]
            */
            if (access_bytes && (target - source_addr < (uint64_t)count * sizeof(uint32_t) || source_addr - target < access_bytes))
            {
                ls_log_always_tag("hook", "literal load overlaps patched entry source=0x%llx target=0x%llx bytes=%u inst=%08x\n", (unsigned long long)source_pc, (unsigned long long)target, access_bytes, insts[i]);
                return -EOPNOTSUPP;
            }
            int status = decoded.instruction == ARM64_INST_PRFM_LITERAL ? arm64_encode_prfm_literal(decoded.immediate, replay_pc, target, &insts[i]) : arm64_encode_ldr_literal(kind, decoded.rt, replay_pc, target, &insts[i]);
            if (status)
            {
                ls_log_always_tag("hook", "literal relocation failed source=0x%llx replay=0x%llx target=0x%llx inst=%08x status=%d\n", (unsigned long long)source_pc, (unsigned long long)replay_pc, (unsigned long long)target, insts[i], status);
                return status;
            }
            break;
        }
        default:
            continue;
        }
    }

    return 0;
}

// 批量 patch 一段 AArch64 指令；aarch64_insn_patch_text 内部负责 stop_machine 同步。
__attribute__((no_sanitize("cfi", "kcfi"))) static int hook_patch_words(uint64_t addr, const uint32_t *insts, int count)
{
    if (!fn_aarch64_insn_patch_text) return -ENOENT;

    if (count <= 0 || count > HOOK_STUB_WORDS) return -EINVAL;

    void *addrs[HOOK_STUB_WORDS];
    for (int i = 0; i < count; i++) addrs[i] = (void *)(addr + i * 4);

    return fn_aarch64_insn_patch_text(addrs, (uint32_t *)insts, count);
}

static inline void *hook_frame_metadata(struct pt_regs *regs)
{
    return regs ? (void *)((char *)regs - HOOK_METADATA_BYTES) : NULL;
}

// 生成模板跳板汇编代码，hook 栈帧保存的是原函数的通用寄存器和异常返回现场；被调用工作函数保存它自己在被调用期间必须保留的状态。被调用函数的栈帧由被调用函数自己建立和销毁。
static void trampoline_build(uint32_t *buf, const uint32_t saved_inst[HOOK_STUB_WORDS], uint64_t work_fn, uint64_t return_addr)
{
    static const uint32_t tramp_template[TRAMP_TEMPLATE_WORDS] = {
        // 开辟304字节栈空间：前32字节供返回 hook 保存元数据，后272字节按 struct pt_regs 前缀布局。
        // synthetic pt_regs = sp + 32；regs[0..30] = 0..240，sp = 248，pc = 256，pstate = 264
        0xD104C3FF, // [0] sub sp, sp, #304

        // 所有通用寄存器入栈保存到 pt_regs.regs[0..30]
        0xA90207E0, // [1] stp x0, x1, [sp, #32]
        0xA9030FE2, // [2] stp x2, x3, [sp, #48]
        0xA90417E4, // [3] stp x4, x5, [sp, #64]
        0xA9051FE6, // [4] stp x6, x7, [sp, #80]
        0xA90627E8, // [5] stp x8, x9, [sp, #96]
        0xA9072FEA, // [6] stp x10, x11, [sp, #112]
        0xA90837EC, // [7] stp x12, x13, [sp, #128]
        0xA9093FEE, // [8] stp x14, x15, [sp, #144]
        0xA90A47F0, // [9] stp x16, x17, [sp, #160]
        0xA90B4FF2, // [10] stp x18, x19, [sp, #176]
        0xA90C57F4, // [11] stp x20, x21, [sp, #192]
        0xA90D5FF6, // [12] stp x22, x23, [sp, #208]
        0xA90E67F8, // [13] stp x24, x25, [sp, #224]
        0xA90F6FFA, // [14] stp x26, x27, [sp, #240]
        0xA91077FC, // [15] stp x28, x29, [sp, #256]
        0xF9008BFE, // [16] str x30, [sp, #272]

        // 保存进入跳板前的真实SP。当前SP已经减了304，synthetic pt_regs.sp 位于 sp + 280。
        0x9104C3E9, // [17] add x9, sp, #304
        0xF9008FE9, // [18] str x9, [sp, #280]     < pt_regs.sp

        // 保存原始PC。RET_SLOT里存 target_addr + 20，减20得到被hook覆盖的入口地址
        0x58000C29, // [19] ldr x9, [pc, #0x184]  < RET_SLOT
        0xD1005129, // [20] sub x9, x9, #20        < pt_regs.pc = target_addr
        0xF90093E9, // [21] str x9, [sp, #288]     < pt_regs.pc

        // 保存NZCV条件标志到 pt_regs.pstate。这里不是完整PSTATE，只保留本跳板能恢复的NZCV位
        0xD53B4209, // [22] mrs x9, nzcv
        0xF90097E9, // [23] str x9, [sp, #296]     < pt_regs.pstate，仅使用NZCV位

        // 给工作函数建议临时栈帧，把 struct pt_regs * 放到参数0，然后通过x9调用work_fn
        0x910003FD, // [24] mov x29, sp
        0x910083E0, // [25] add x0, sp, #32        < 参数0: struct pt_regs *
        0x58000B89, // [26] ldr x9, [pc, #0x170]  < 相对寻址到WORK_SLOT
        0xD63F0120, // [27] blr x9

        // work_fn返回值只决定后续是否继续原函数；无论返回什么，后面都会恢复保存现场
        0xF100041F, // [28] cmp x0, #1
        0x54000460, // [29] b.eq [64]

        // 返回0时，如果 work_fn 改了 pt_regs.pc，不执行原指令，直接走动态PC路径
        0x58000AC9, // [30] ldr x9, [pc, #0x158]  < RET_SLOT
        0xD1005129, // [31] sub x9, x9, #20
        0xF94093EA, // [32] ldr x10, [sp, #288]    < work_fn 修改后的 pt_regs.pc
        0xEB09015F, // [33] cmp x10, x9
        0x54000741, // [34] b.ne [92]              < pc 被修改，走动态pc路径

        // 返回0且PC没改：恢复 regs->sp / regs->pstate / regs[0..30]，回放被覆盖的5条指令，再ret跳回原函数
        // x16暂存pt_regs基址，x17暂存最终SP；切回SP后再恢复原x16/x17，避免破坏原始指令现场
        0x910083F0, // [35] add x16, sp, #32       < synthetic pt_regs 基指针
        0xF9407E11, // [36] ldr x17, [x16, #248]   < 恢复目标sp
        0xF9408609, // [37] ldr x9, [x16, #264]
        0xD51B4209, // [38] msr nzcv, x9
        0xF9407A1E, // [39] ldr x30, [x16, #240]
        0xA94E761C, // [40] ldp x28, x29, [x16, #224]
        0xA94D6E1A, // [41] ldp x26, x27, [x16, #208]
        0xA94C6618, // [42] ldp x24, x25, [x16, #192]
        0xA94B5E16, // [43] ldp x22, x23, [x16, #176]
        0xA94A5614, // [44] ldp x20, x21, [x16, #160]
        0xA9494E12, // [45] ldp x18, x19, [x16, #144]
        0xA9473E0E, // [46] ldp x14, x15, [x16, #112]
        0xA946360C, // [47] ldp x12, x13, [x16, #96]
        0xA9452E0A, // [48] ldp x10, x11, [x16, #80]
        0xA9442608, // [49] ldp x8, x9, [x16, #64]
        0xA9431E06, // [50] ldp x6, x7, [x16, #48]
        0xA9421604, // [51] ldp x4, x5, [x16, #32]
        0xA9410E02, // [52] ldp x2, x3, [x16, #16]
        0xA9400600, // [53] ldp x0, x1, [x16]
        0x9100023F, // [54] mov sp, x17
        0xF9404611, // [55] ldr x17, [x16, #136]
        0xF9404210, // [56] ldr x16, [x16, #128]
        0x00000000, // [57] replay_inst[0]  <动态填
        0x00000000, // [58] replay_inst[1]  <动态填
        0x00000000, // [59] replay_inst[2]  <动态填
        0x00000000, // [60] replay_inst[3]  <动态填
        0x00000000, // [61] replay_inst[4]  <动态填
        0x580006D0, // [62] ldr x16, [pc, #0xD8] < RET_SLOT
        0xD65F0200, // [63] ret x16              < 跳回 target_addr + 20

        // 返回1时，不继续执行原函数；但仍先检查PC是否被改，改了就按新的regs->pc跳走
        0x58000689, // [64] ldr x9, [pc, #0xD0]   < RET_SLOT
        0xD1005129, // [65] sub x9, x9, #20
        0xF94093EA, // [66] ldr x10, [sp, #288]    < work_fn 修改后的 pt_regs.pc
        0xEB09015F, // [67] cmp x10, x9
        0x54000301, // [68] b.ne [92]              < pc 被修改，走动态pc路径

        // 返回1且PC没改：恢复 regs->sp / regs->pstate / regs[0..30] 后 ret x30
        0x910083F0, // [69] add x16, sp, #32
        0xF9407E11, // [70] ldr x17, [x16, #248]
        0xF9408609, // [71] ldr x9, [x16, #264]
        0xD51B4209, // [72] msr nzcv, x9
        0xF9407A1E, // [73] ldr x30, [x16, #240]
        0xA94E761C, // [74] ldp x28, x29, [x16, #224]
        0xA94D6E1A, // [75] ldp x26, x27, [x16, #208]
        0xA94C6618, // [76] ldp x24, x25, [x16, #192]
        0xA94B5E16, // [77] ldp x22, x23, [x16, #176]
        0xA94A5614, // [78] ldp x20, x21, [x16, #160]
        0xA9494E12, // [79] ldp x18, x19, [x16, #144]
        0xA9473E0E, // [80] ldp x14, x15, [x16, #112]
        0xA946360C, // [81] ldp x12, x13, [x16, #96]
        0xA9452E0A, // [82] ldp x10, x11, [x16, #80]
        0xA9442608, // [83] ldp x8, x9, [x16, #64]
        0xA9431E06, // [84] ldp x6, x7, [x16, #48]
        0xA9421604, // [85] ldp x4, x5, [x16, #32]
        0xA9410E02, // [86] ldp x2, x3, [x16, #16]
        0xA9400600, // [87] ldp x0, x1, [x16]
        0x9100023F, // [88] mov sp, x17
        0xF9404611, // [89] ldr x17, [x16, #136]
        0xF9404210, // [90] ldr x16, [x16, #128]
        0xD65F03C0, // [91] ret x30

        // 动态PC路径：work_fn修改了 regs->pc，恢复现场后跳到新的PC
        // x17暂存pt_regs基址，x16承载最终跳转目标，x15暂存最终SP；最后使用 ret x16 兼容BTI场景
        0x910083F1, // [92] add x17, sp, #32       < synthetic pt_regs 基指针
        0xF9408230, // [93] ldr x16, [x17, #256]   < 动态pc 目标地址
        0xF9407E2F, // [94] ldr x15, [x17, #248]   < 恢复目标sp
        0xF9408629, // [95] ldr x9, [x17, #264]
        0xD51B4209, // [96] msr nzcv, x9
        0xF9407A3E, // [97] ldr x30, [x17, #240]
        0xA94E763C, // [98] ldp x28, x29, [x17, #224]
        0xA94D6E3A, // [99] ldp x26, x27, [x17, #208]
        0xA94C6638, // [100] ldp x24, x25, [x17, #192]
        0xA94B5E36, // [101] ldp x22, x23, [x17, #176]
        0xA94A5634, // [102] ldp x20, x21, [x17, #160]
        0xA9494E32, // [103] ldp x18, x19, [x17, #144]
        0xF9403A2E, // [104] ldr x14, [x17, #112]
        0xA946362C, // [105] ldp x12, x13, [x17, #96]
        0xA9452E2A, // [106] ldp x10, x11, [x17, #80]
        0xA9442628, // [107] ldp x8, x9, [x17, #64]
        0xA9431E26, // [108] ldp x6, x7, [x17, #48]
        0xA9421624, // [109] ldp x4, x5, [x17, #32]
        0xA9410E22, // [110] ldp x2, x3, [x17, #16]
        0xA9400620, // [111] ldp x0, x1, [x17]
        0x910001FF, // [112] mov sp, x15
        0xF9403E2F, // [113] ldr x15, [x17, #120]
        0xF9404631, // [114] ldr x17, [x17, #136]
        0xD65F0200, // [115] ret x16              < 跳到修改后的 pt_regs.pc

        // 数据槽统一放末尾，跳走后永远不会顺序执行到这里
        0x00000000, // [116] RET_SLOT low32       < target_addr + 20
        0x00000000, // [117] RET_SLOT high32
        0x00000000, // [118] WORK_SLOT low32      < work_fn
        0x00000000, // [119] WORK_SLOT high32
    };

    /*
    编译期断言宏BUILD_BUG_ON，编译期检查结构体偏移布局正确
    */
    // 跳板汇编里硬编码了 struct pt_regs 的字段偏移；布局不匹配时直接编译失败，避免运行时按错偏移恢复现场。
    BUILD_BUG_ON(offsetof(struct pt_regs, regs) != 0);
    BUILD_BUG_ON(offsetof(struct pt_regs, sp) != 248);
    BUILD_BUG_ON(offsetof(struct pt_regs, pc) != 256);
    BUILD_BUG_ON(offsetof(struct pt_regs, pstate) != 264);
    BUILD_BUG_ON(offsetof(struct pt_regs, orig_x0) != HOOK_REGS_BYTES);
    // 被覆盖的5个word回放完后，必须紧跟跳回原函数后续地址的ldr/ret序列。
    BUILD_BUG_ON(TRAMP_RET_TO_ORIG_INDEX != TRAMP_REPLAY_INST_INDEX + HOOK_STUB_WORDS);
    BUILD_BUG_ON(TRAMP_FAR_STUB_BASE != TRAMP_TEMPLATE_WORDS);
    BUILD_BUG_ON(TRAMP_WORDS != TRAMP_TEMPLATE_WORDS + TRAMP_FAR_STUB_WORDS);

    // 将模板数组放到可执行段，尾部远跳桩区先清零，由重定位阶段按需填充。
    __builtin_memcpy(buf, tramp_template, sizeof(tramp_template));
    __builtin_memset(&buf[TRAMP_FAR_STUB_BASE], 0, TRAMP_FAR_STUB_WORDS * sizeof(uint32_t));
    // 动态填入数据槽
    __builtin_memcpy(&buf[TRAMP_REPLAY_INST_INDEX], saved_inst, HOOK_STUB_BYTES);
    __builtin_memcpy(&buf[TRAMP_RET_SLOT_INDEX], &return_addr, sizeof(uint64_t));
    __builtin_memcpy(&buf[TRAMP_WORK_SLOT_INDEX], &work_fn, sizeof(uint64_t));

    // 内核环境里memcpy()可能被架构、内存访问检查(KASAN)，边界检查(FORTIFY)、插桩(instrumentation) 等机制包装或替换
}

// 安装单条hook
static int hook_entry_install(struct hook_entry *e)
{
    if (e->installed) return 0;

    // 查符号地址
    if (!e->target_addr && e->target_sym)
    {
        e->target_addr = generic_kallsyms_lookup_name(e->target_sym);
        if (!e->target_addr)
        {
            ls_log_always_tag("hook", "symbol not found: %s\n", e->target_sym);
            return -ENOENT;
        }
    }
    if (!e->target_addr || !e->work_fn) return -EINVAL;

    // 保存入口即将被覆盖的原始指令。
    hook_save_orig_insts(e->target_addr, e->saved_inst, HOOK_STUB_WORDS);
    const char *target_name = "<addr>";
    if (e->target_sym) target_name = e->target_sym;
    ls_log_always_tag("hook", "original %s: 0x%llx: %08x %08x %08x %08x %08x\n", target_name, e->target_addr, e->saved_inst[0], e->saved_inst[1], e->saved_inst[2], e->saved_inst[3], e->saved_inst[4]);

    // 分配并获取一个槽位
    int slot = slot_alloc(e, &e->trampoline);
    if (slot < 0) return -ENOSPC;
    e->slot_index = slot;

    // return_addr = handler + 20(跳过被我们覆盖的5条指令)
    uint64_t return_addr = e->target_addr + HOOK_STUB_BYTES;

    // 填充跳板，
    {
        uint32_t tramp_code[TRAMP_WORDS];
        trampoline_build(tramp_code, e->saved_inst, (uint64_t)e->work_fn, return_addr);
        // 只对回放区中的 PC 相对指令重编码，saved_inst 保留原指令供卸载恢复。
        int ret = hook_relocate_replay_insts(e->target_addr, (uint64_t)e->trampoline, tramp_code, HOOK_STUB_WORDS);
        if (ret)
        {
            slot_free(slot);
            e->slot_index = -1;
            e->trampoline = NULL;
            return ret;
        }

        // 写到预留代码段槽位
        ret = trampoline_patch(e->trampoline, tramp_code);
        if (ret)
        {
            slot_free(slot);
            e->slot_index = -1;
            e->trampoline = NULL;
            return ret;
        }
    }

    // 编码固定入口 BTI JC + ret 长跳转，原始入口指令统一在回放区执行。
    uint32_t hook_code[HOOK_STUB_WORDS];
    {
        int ret = arm64_emit_bti_abs_jump((uint64_t)e->trampoline, 16, hook_code, HOOK_STUB_WORDS);
        if (ret)
        {
            slot_free(slot);
            e->slot_index = -1;
            e->trampoline = NULL;
            return ret;
        }
    }

    // patch 目标函数入口；失败时恢复原始指令，避免半安装状态。
    {
        int ret = hook_patch_words(e->target_addr, hook_code, HOOK_STUB_WORDS);
        if (ret)
        {
            hook_patch_words(e->target_addr, e->saved_inst, HOOK_STUB_WORDS);
            slot_free(slot);
            e->slot_index = -1;
            e->trampoline = NULL;
            return ret;
        }
    }

    e->installed = true;
    ls_log_always_tag("hook", "installed %s: target=0x%llx trampoline=0x%llx slot=%d work=0x%llx return=0x%llx hook=%08x %08x %08x %08x %08x\n", target_name, e->target_addr, (uint64_t)e->trampoline, e->slot_index, (uint64_t)e->work_fn, return_addr, hook_code[0], hook_code[1], hook_code[2], hook_code[3], hook_code[4]);
    return 0;
}

// 卸载单条 hook
static void hook_entry_remove(struct hook_entry *e)
{
    if (!e->installed) return;
    // 恢复原指令
    hook_patch_words(e->target_addr, e->saved_inst, HOOK_STUB_WORDS);
    slot_free(e->slot_index);
    e->slot_index = -1;
    e->trampoline = NULL;
    e->installed = false;
    ls_log_always_tag("hook", "removed %s\n", e->target_sym);
}

// 批量安装卸载接口
int inline_hook_install_count(struct hook_entry *entries, int count)
{
    if (count > TRAMP_SLOT_COUNT) return -ENOSPC;

    for (int i = 0; i < count; i++)
    {
        int ret = hook_entry_install(&entries[i]);
        // 失败回退
        if (ret)
        {
            while (--i >= 0) hook_entry_remove(&entries[i]);
            return ret;
        }
    }
    return 0;
}

void inline_hook_remove_count(struct hook_entry *entries, int count)
{
    // 逆序卸载
    for (int i = count - 1; i >= 0; i--) hook_entry_remove(&entries[i]);
}

// 用于驱动/用户态退出的卸载所有hook
void inline_hook_remove_all(void)
{
    for (int i = 0; i < TRAMP_SLOT_COUNT; i++)
    {
        struct hook_entry *entry = g_slot_entries[i];
        if (!entry) continue;
        hook_entry_remove(entry);
    }
}

// 便捷宏:申明一个hook_entry
#define HOOK_ENTRY(sym, fn)  \
    {                        \
        .target_sym = (sym), \
        .target_addr = 0,    \
        .work_fn = (fn),     \
        .trampoline = NULL,  \
        .saved_inst = {0},   \
        .installed = false,  \
        .slot_index = -1,    \
    }
// 外部调用宏，宏函数计算数组数量，不要直接在函数内部使用sizeof,参数会退化为指针

#define inline_hook_install(entries) inline_hook_install_count((entries), sizeof(entries) / sizeof((entries)[0]))
#define inline_hook_remove(entries)  inline_hook_remove_count((entries), sizeof(entries) / sizeof((entries)[0]))

#endif // INLINE_HOOK_FRAME_H
