#ifndef ARM64_MTEDBG_H
#define ARM64_MTEDBG_H

/*
MTE 核查（2026-12-11，RMX3888 / SM8650，当前 _a 槽位）：
CPU 核心设计支持 MTE，但当前底层平台/固件链未向 Android 开放完整 MTE

1. CPU：A520、A720、X4 的 Arm 文档确认支持 MTE；完整 MTE2/MTE3 仍受平台 BROADCASTMTE 配置影响。
    参考 Arm KA005919 与 Cortex-X4 TRM 102484/0003；核心具备设计能力不等于本机完整功能已启用。
2. Linux：CONFIG_ARM64_MTE=y、CONFIG_ARM64_TAGGED_ADDR_ABI=y、CONFIG_KASAN_HW_TAGS=y，kasan=off 只关闭 KASAN。
    实测 HWCAP2=0x1ae181，不报告 MTE/MTE3；EL0 读取 PFR1=0x21，MTE 字段为 0。
    Linux 6.1 要求 PFR1.MTE >= 2；EL0 读值经过内核处理，EL1 读值也可能被 EL2 拦截，不能当作原始硬件能力。
3. Gunyah（EL2）：通过 ADB/root 只读取得 hyp_a，版本为 gunyah-fd275e7e7 prod。
    ELF RVA 0x4cd00 通过 SMC 0xC200060B 查询 TZ，成功响应 x1.bit0 决定 MTE 许可，查询失败也会关闭。
    RVA 0x5aa68 按内部许可位清除或保留 PFR1.MTE；另一虚拟 CPU 路径在 0x5ac94 的关闭分支直接返回 0x21，
    与 Linux 实测一致，说明系统看到的“无 MTE”可以由固件屏蔽产生。
4. TZ（EL3）：实际 tz_a 的 0xd82f0078 返回上述许可；0xd82f0c1c 设置许可前同时检查两个条件：
    EL3 原始 PFR1 & 0xe00 非零，以及进入 TZ 时的 SCR_EL3.ATA（bit26）为 1。
    入场 ATA 由 0x146930c4 读取并保存。因此即使硬件具备完整 MTE，早期启动未开放 ATA 也不会向下层放行。
5. XBL：实际 xbl_a 经 QSEE 接口 0x24、启动接口 0x54、平台接口 0x26，最终在 0x1485f7c4 跳入 TZ 入口。
    已核对 ARM64 可执行段全部 5 处 SCR_EL3 写入：正常路径保留 ATA，异常入口临时改写后恢复，没有主动置位 ATA，
    因而其正常交接依赖更早 APBL/PBL 传入的状态。上述 XBL/TZ 关键指令经 8 组离线回放验证。

*/

/*
使用 UDF 替换执行断点指令，以 allocation tag 不匹配触发同步 MTE 访存异常。
控制路径准备 mm、槽位和回调后安装 hook，先修改全部 tag，再写入全部 UDF。
异常入口持有资源使用引用；访存模拟读取原始指令视图，写入同时更新原指令并保留 UDF。
异常回退只恢复指令和 tag；控制卸载先恢复指令、再恢复 tag，卸载全部 hook 后等待引用归零，
最后清理槽位并释放 mm。控制锁串行管理安装卸载，异常引用保护资源生命周期。
*/
#include <linux/bitops.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <asm/cpufeature.h>
#include <asm/esr.h>
#include <asm/memory.h>
#include <asm/mte-kasan.h>
#include <asm/ptrace.h>

#include "arm64_reg.h"
#include "export_fun.h"
#include "inline_hook_frame.h"
#include "io_version/io_struct.h"
#include "arm64_encode/arm64_encode.h"
#include "arm64_emulate/emulate_inst.h"
#include "virtual_memory_rw.h"

/*
MTEBP 同时使用两条互不替代的路径：
1. 执行断点：把目标地址的原始指令替换为 UDF #0，由同步异常入口捕获执行；
2. 数据断点：把目标地址所在 16-byte MTE granule 的 allocation tag 改成监控值，
   由同步 MTE tag-check fault 捕获对该 granule 的 load/store。

两条路径共享槽位中的原始指令和物理映射状态。UDF 路径模拟原始执行，MTE 路径模拟原始访存；
无法安全模拟时撤销整组监控，让处理器重新执行未修改的原始代码。
*/
struct mtebp_slot
{
    phys_addr_t inst_paddr; // 安装时 hook_addr 对应的物理指令地址，用于检测映射是否被替换。
    phys_addr_t tag_paddr;  // hook_addr 所在 16-byte MTE granule 的物理起始地址。
    uint64_t hook_addr;     // 去除地址标签并按 4 字节对齐后的断点虚拟地址。
    uint32_t orig_inst;     // 被 UDF #0 覆盖的原始指令，也是逻辑访存视图中应看到的指令字节。
    uint8_t orig_tag;       // 安装前 allocation tag，停止监控或安装失败时恢复。
    uint8_t monitor_tag;    // 监控期间写入该 granule 的 allocation tag，通常为 orig_tag ^ 1。
    struct bp_binding binding;
};

enum mtebp_ref_type
{
    MTEBP_REF_DATA_ABORT = 0,
    MTEBP_REF_UNDEF,
    MTEBP_REF_COUNT,
};

struct mtebp_context
{
    struct mm_struct *mm;
    struct mtebp_slot slots[BP_CONFIG_MAX];
    uint32_t udf_inst;
    int data_abort_refs;
    int undef_refs;
};

static struct mtebp_context g_mtebp_current;
static DEFINE_MUTEX(g_mtebp_control_lock);

static inline int *mtebp_context_refs(enum mtebp_ref_type ref_type)
{
    switch (ref_type)
    {
    case MTEBP_REF_DATA_ABORT:
        return &g_mtebp_current.data_abort_refs;
    case MTEBP_REF_UNDEF:
        return &g_mtebp_current.undef_refs;
    default:
        return NULL;
    }
}

static inline void mtebp_put_ref(enum mtebp_ref_type ref_type)
{
    int *refs = mtebp_context_refs(ref_type);

    if (refs) __atomic_sub_fetch(refs, 1, __ATOMIC_SEQ_CST);
}

static inline void mtebp_get_ref(enum mtebp_ref_type ref_type)
{
    int *refs = mtebp_context_refs(ref_type);

    if (refs) __atomic_add_fetch(refs, 1, __ATOMIC_SEQ_CST);
}

static inline void mtebp_wait_refs(void)
{
    while (__atomic_load_n(&g_mtebp_current.data_abort_refs, __ATOMIC_SEQ_CST) || __atomic_load_n(&g_mtebp_current.undef_refs, __ATOMIC_SEQ_CST))
    {
        cpu_relax();
        cond_resched();
    }
}

/* ======================== UDF 与 MTE tag 基础操作 ======================== */

/*
通过槽位缓存的物理地址改写指令，避免使用受 MTE 监控的用户 VA。
写入后同步所有 CPU 的指令缓存并回读校验；槽位生命周期由控制路径或异常引用保护。
*/
static inline int mtebp_write_inst(struct mtebp_slot *slot, uint32_t inst)
{
    if (unlikely(!slot || (slot->hook_addr & 0x3))) return -EINVAL;

    phys_addr_t paddr = slot->inst_paddr;
    if (unlikely(!paddr))
    {
        if (unlikely(!g_mtebp_current.mm)) return -EINVAL;
        int status = walk_translate_va_to_pa(g_mtebp_current.mm, slot->hook_addr, &paddr);
        if (unlikely(status)) return status;
        slot->inst_paddr = paddr;
    }

    int status = linear_write_physical(paddr, &inst, sizeof(inst));
    if (unlikely(status)) return status;
    status = arm64_sync_insn_fast(phys_to_virt(paddr), slot->hook_addr, sizeof(inst));
    if (unlikely(status)) return status;

    uint32_t readback;
    status = linear_read_physical(paddr, &readback, sizeof(readback));
    if (unlikely(status)) return status;
    return readback == inst ? 0 : -EIO;
}

static inline uint8_t mtebp_read_allocation_tag(phys_addr_t tag_paddr)
{
    uint64_t tagged_addr = (uint64_t)phys_to_virt(tag_paddr);

    // LDG 从对应物理 granule 读取 allocation tag，不读取指针本身的逻辑 tag。
    asm(__MTE_PREAMBLE "ldg %0, [%0]" : "+r"(tagged_addr));
    return (tagged_addr & MTE_TAG_MASK) >> MTE_TAG_SHIFT;
}

static inline int mtebp_write_allocation_tag(phys_addr_t tag_paddr, uint8_t tag)
{
    uint64_t tagged_addr = (uint64_t)phys_to_virt(tag_paddr);

    // STG 使用指针高字节携带的新 tag 写入当前 16-byte granule；allocation tag 只保留 4 bit。
    tagged_addr = (tagged_addr & ~MTE_TAG_MASK) | ((uint64_t)(tag & 0xFU) << MTE_TAG_SHIFT);
    asm volatile(__MTE_PREAMBLE "stg %0, [%0]" : : "r"(tagged_addr) : "memory");
    dsb(ish);
    // 读回确认硬件接受了写入；失败时上层必须回滚已经改写的状态。
    return mtebp_read_allocation_tag(tag_paddr) == (tag & 0xFU) ? 0 : -EIO;
}

// 先验证物理映射，再验证 monitor_tag；任一失配都禁止继续模拟，避免对错误页面产生副作用。
static bool mtebp_slot_tag_matches(struct mm_struct *mm, const struct mtebp_slot *slot)
{
    phys_addr_t paddr;
    if (unlikely(walk_translate_va_to_pa(mm, slot->hook_addr, &paddr) || paddr != slot->inst_paddr)) return false;

    return mtebp_read_allocation_tag(slot->tag_paddr) == slot->monitor_tag;
}

/* ======================== MTE fault 逻辑内存与访存模拟 ======================== */

struct mtebp_slot_overlap
{
    // 数据访问与 UDF 四字节补丁重叠时，用这三个偏移定位需要覆盖的字节。
    size_t data_offset;
    size_t inst_offset;
    size_t copy_size;
};

struct mtebp_physical_chunk
{
    // 一次最多 16-byte 的访问最多拆成两个页内物理片段。
    phys_addr_t paddr;
    size_t data_offset;
    size_t size;
};

// 将一次最多 16 字节的模拟访问预先翻译为页内物理片段；相邻虚拟页不假设物理连续。
static int mtebp_emu_translate_range(uint64_t addr, size_t bytes, struct mtebp_physical_chunk chunks[2], size_t *chunk_count)
{
    size_t data_offset = 0;

    *chunk_count = 0;
    while (data_offset < bytes)
    {
        uint64_t current_addr = addr + data_offset;
        size_t chunk_size = min_t(size_t, bytes - data_offset, PAGE_SIZE - offset_in_page(current_addr));

        if (*chunk_count >= 2) return -E2BIG;
        int status = walk_translate_va_to_pa(g_mtebp_current.mm, current_addr, &chunks[*chunk_count].paddr);
        if (status) return status;

        chunks[*chunk_count].data_offset = data_offset;
        chunks[*chunk_count].size = chunk_size;
        (*chunk_count)++;
        data_offset += chunk_size;
    }
    return 0;
}

// 计算一次数据访问与槽位原始指令四字节补丁的交集，供读视图和写后槽位更新共用。
static bool mtebp_get_patch_overlap(uint64_t patch_addr, size_t patch_size, uint64_t addr, uint64_t end, struct mtebp_slot_overlap *overlap)
{
    if (patch_addr > U64_MAX - patch_size) return false;
    uint64_t start = max(addr, patch_addr);
    uint64_t stop = min(end, patch_addr + patch_size);
    if (start >= stop) return false;

    overlap->data_offset = start - addr;
    overlap->inst_offset = start - patch_addr;
    overlap->copy_size = stop - start;
    return true;
}

/*
读取已经确认由本模块 MTE tag-check fault 触发的数据。
访问跨页时逐页翻译，不要求整个范围都位于受管 granule，也不假设虚拟相邻页物理连续；
读取范围覆盖 UDF 补丁时，用对应 orig_inst 字节覆盖物理内存中的 marker，
确保被模拟的 load 看到目标进程应有的最新指令内容。
*/
static int mtebp_emu_read_mem_one(uint64_t addr, size_t bytes, void *output)
{
    if (unlikely(!bytes || bytes > sizeof(__uint128_t) || !output)) return -EINVAL;
    addr = untagged_addr(addr);
    if (unlikely(addr >= TASK_SIZE || (uint64_t)bytes > TASK_SIZE - addr)) return -EFAULT;

    uint8_t data[sizeof(__uint128_t)];
    struct mtebp_physical_chunk chunks[2];
    uint64_t end = addr + bytes;
    size_t chunk_count;

    int status = mtebp_emu_translate_range(addr, bytes, chunks, &chunk_count);
    if (status) return status;

    for (size_t chunk_index = 0; chunk_index < chunk_count; chunk_index++)
    {
        status = linear_read_physical(chunks[chunk_index].paddr, data + chunks[chunk_index].data_offset, chunks[chunk_index].size);
        if (status) return status;
    }

    for (size_t slot_index = 0; slot_index < ARRAY_SIZE(g_mtebp_current.slots); slot_index++)
    {
        const struct mtebp_slot *slot = &g_mtebp_current.slots[slot_index];
        struct mtebp_slot_overlap overlap;

        if (!slot->hook_addr || !mtebp_get_patch_overlap(slot->hook_addr, sizeof(slot->orig_inst), addr, end, &overlap)) continue;
        uint32_t orig_inst = READ_ONCE(slot->orig_inst);
        __builtin_memcpy(data + overlap.data_offset, (uint8_t *)&orig_inst + overlap.inst_offset, overlap.copy_size);
    }

    __builtin_memcpy(output, data, bytes);
    return 0;
}

static int mtebp_emu_read_mem(uint64_t input0, uint64_t input1, uint64_t input2, uint64_t input3, uint64_t input4, void *output0, void *output1, void *output2, void *output3, void *output4)
{
    uint64_t addr = untagged_addr(input0);
    size_t bytes = input1;
    void *second_output = output1 ? output1 : output2;

    if (unlikely(!output0 || (output1 && output2) || output3 || output4)) return -EINVAL;
    if (unlikely(mtebp_emu_read_mem_one(addr, bytes, output0))) return -EFAULT;
    if (!second_output) return 0;
    if (unlikely(addr + bytes < addr)) return -EFAULT;

    return mtebp_emu_read_mem_one(addr + bytes, bytes, second_output);
}

/*
模拟 store：先计算所有被 UDF 覆盖槽位的新 orig_inst，
再写入完整访存范围，最后同步指令缓存并提交新的槽位状态。
全部片段先完成地址翻译，槽位生命周期由外层异常引用保护。
*/
static int mtebp_emu_write_mem(uint64_t addr, int bytes, __uint128_t value)
{
    if (unlikely(bytes <= 0 || bytes > sizeof(value))) return -EINVAL;
    addr = untagged_addr(addr);
    if (unlikely(addr >= TASK_SIZE || (uint64_t)bytes > TASK_SIZE - addr)) return -EFAULT;

    uint8_t write_data[sizeof(__uint128_t)];
    uint32_t updated_orig_inst[BP_CONFIG_MAX];
    bool slot_updated[BP_CONFIG_MAX] = {false};
    struct mtebp_physical_chunk chunks[2];
    uint64_t end = addr + bytes;
    size_t chunk_count;
    __builtin_memcpy(write_data, &value, bytes);

    int status = mtebp_emu_translate_range(addr, bytes, chunks, &chunk_count);
    if (status) return status;

    for (size_t slot_index = 0; slot_index < ARRAY_SIZE(g_mtebp_current.slots); slot_index++)
    {
        struct mtebp_slot *slot = &g_mtebp_current.slots[slot_index];
        struct mtebp_slot_overlap overlap;

        if (!slot->hook_addr || !mtebp_get_patch_overlap(slot->hook_addr, sizeof(slot->orig_inst), addr, end, &overlap)) continue;

        updated_orig_inst[slot_index] = READ_ONCE(slot->orig_inst);
        __builtin_memcpy((uint8_t *)&updated_orig_inst[slot_index] + overlap.inst_offset, write_data + overlap.data_offset, overlap.copy_size);
        slot_updated[slot_index] = true;
        __builtin_memcpy(write_data + overlap.data_offset, (uint8_t *)&g_mtebp_current.udf_inst + overlap.inst_offset, overlap.copy_size);
    }

    for (size_t chunk_index = 0; chunk_index < chunk_count; chunk_index++)
    {
        status = linear_write_physical(chunks[chunk_index].paddr, write_data + chunks[chunk_index].data_offset, chunks[chunk_index].size);
        if (status) return status;
    }
    for (size_t chunk_index = 0; chunk_index < chunk_count; chunk_index++)
    {
        status = arm64_sync_insn_fast(phys_to_virt(chunks[chunk_index].paddr), addr + chunks[chunk_index].data_offset, chunks[chunk_index].size);
        if (status) return status;
    }

    for (size_t slot_index = 0; slot_index < ARRAY_SIZE(g_mtebp_current.slots); slot_index++)
        if (slot_updated[slot_index]) WRITE_ONCE(g_mtebp_current.slots[slot_index].orig_inst, updated_orig_inst[slot_index]);

    return 0;
}

/* ======================== MTE 数据访问异常命中处理 ======================== */

/*
MTE allocation tag 与访问指针的逻辑 tag 不匹配时，处理器在 load/store 处产生同步 MTE fault。
这里的 fault 不是原指令非法，而是监控机制主动中断了一条本来合法的数据访问。
为了让 UDF 执行补丁和 MTE 监控 tag 继续保持安装状态，必须模拟并提交整条原始指令，
包括完整数据读写、目标寄存器结果、基址写回和 PC 推进；跨页访问也按原指令的完整范围处理。

共同读取分支与 PTE 实现保持一致，按各指令分别处理位宽、寻址和寄存器回写。
MTE 独有的读取和写入分支放在共同分支之后：
- 成功时更新目标 GPR 或 FP/SIMD 寄存器、基址回写，统一把 PC 推进 4 字节；
- pair load/store 按完整范围处理；store 合并为一次写入，避免第一元素成功、第二元素失败造成部分副作用；
- prefetch 没有架构可见的数据结果，直接推进 PC；
- IC IVAU 将 Xt 指定的用户 VA 翻译到物理别名后执行缓存同步；
- exclusive、CAS/CASP、LSE RMW、SWP 等原子指令没有 case，返回 SKIP 触发整组回退。
*/
static __attribute__((__noinline__)) bool mtebp_emulate_load_store(struct pt_regs *regs, struct fp_regs *fp_regs, uint32_t raw_inst)
{
    struct arm64_decoded_instruction decoded_result __attribute__((__uninitialized__));

    if (unlikely(arm64_decode_instruction(raw_inst, &decoded_result) != ARM64_DECODE_OK)) goto emulate_failed;

    switch (decoded_result.instruction)
    {
    case ARM64_INST_IC_IVAU:
    {
        phys_addr_t paddr;
        uint64_t address = untagged_addr(read_gpr_or_zr(regs, decoded_result.rt));
        uint64_t page_offset = offset_in_page(address);

        if (unlikely(!g_mtebp_current.mm || address >= READ_ONCE(g_mtebp_current.mm->task_size))) goto emulate_failed;
        if (unlikely(walk_translate_va_to_pa(g_mtebp_current.mm, address, &paddr))) goto emulate_failed;
        if (unlikely(arm64_sync_insn_fast((uint8_t *)phys_to_virt(paddr & PAGE_MASK) + page_offset, address, 1))) goto emulate_failed;
        goto emulate_success;
    }

    case ARM64_INST_LDR_GPR_LITERAL:
    {
        uint64_t template_output0 = 0;
        uint64_t address = regs->pc + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSW_LITERAL:
    {
        uint64_t template_output0 = 0;
        uint64_t address = regs->pc + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        template_output0 = (uint64_t)(int32_t)template_output0;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
        goto emulate_success;
    }

    case ARM64_INST_LDR_FP_SIMD_LITERAL:
    {
        uint64_t address = regs->pc + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(address, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDUR_FP_SIMD:
    {
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 8:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 16:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(address, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDR_FP_SIMD_UNSIGNED_OFFSET:
    {
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 8:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 16:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(address, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDTRB_GPR:
    case ARM64_INST_LDURB_GPR:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        goto emulate_success;
    }

    case ARM64_INST_LDRB_GPR_UNSIGNED_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        goto emulate_success;
    }

    case ARM64_INST_LDTRH_GPR:
    case ARM64_INST_LDURH_GPR:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        goto emulate_success;
    }

    case ARM64_INST_LDRH_GPR_UNSIGNED_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        goto emulate_success;
    }

    case ARM64_INST_LDTR_GPR:
    case ARM64_INST_LDUR_GPR:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDR_GPR_UNSIGNED_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDTRSB_GPR:
    case ARM64_INST_LDURSB_GPR:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSB_GPR_UNSIGNED_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDTRSH_GPR:
    case ARM64_INST_LDURSH_GPR:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSH_GPR_UNSIGNED_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDTRSW_GPR:
    case ARM64_INST_LDURSW_GPR:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        template_output0 = (uint64_t)(int32_t)template_output0;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
        goto emulate_success;
    }

    case ARM64_INST_LDRSW_GPR_UNSIGNED_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        template_output0 = (uint64_t)(int32_t)template_output0;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
        goto emulate_success;
    }

    case ARM64_INST_LDRB_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        if (unlikely(mtebp_emu_read_mem(base, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
        goto emulate_success;
    }

    case ARM64_INST_LDRH_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        if (unlikely(mtebp_emu_read_mem(base, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
        goto emulate_success;
    }

    case ARM64_INST_LDR_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(base, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(base, 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSB_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(base, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(base, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSH_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(base, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(base, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSW_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        if (unlikely(mtebp_emu_read_mem(base, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        template_output0 = (uint64_t)(int32_t)template_output0;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
        write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
        goto emulate_success;
    }

    case ARM64_INST_LDRB_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        write_gpr_or_sp(regs, decoded_result.rn, address);
        goto emulate_success;
    }

    case ARM64_INST_LDRH_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
        write_gpr_or_sp(regs, decoded_result.rn, address);
        goto emulate_success;
    }

    case ARM64_INST_LDR_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSB_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int8_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSH_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int16_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSW_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
        template_output0 = (uint64_t)(int32_t)template_output0;
        write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
        write_gpr_or_sp(regs, decoded_result.rn, address);
        goto emulate_success;
    }

    case ARM64_INST_LDRB_GPR_REGISTER_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.extend_type)
        {
        case 2:
            if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 3:
            if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 6:
            if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 7:
            if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRH_GPR_REGISTER_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.extend_type)
        {
        case 2:
            if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 3:
            if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 6:
            if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        case 7:
            if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDR_GPR_REGISTER_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.extend_type)
        {
        case 2:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 3:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 6:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 7:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 8, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSB_GPR_REGISTER_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.extend_type)
        {
        case 2:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 3:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 6:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 7:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 1, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int8_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSH_GPR_REGISTER_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.extend_type)
        {
        case 2:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 3:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 6:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 7:
            switch (decoded_result.operand_width)
            {
            case 32:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
                goto emulate_success;
            case 64:
                if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 2, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
                template_output0 = (uint64_t)(int16_t)template_output0;
                write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDRSW_GPR_REGISTER_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.extend_type)
        {
        case 2:
            if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int32_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        case 3:
            if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int32_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        case 6:
            if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int32_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        case 7:
            if (unlikely(mtebp_emu_read_mem(base + (read_gpr_or_zr(regs, decoded_result.rm) << decoded_result.shift_amount), 4, 0, 0, 0, &template_output0, 0, 0, 0, 0))) goto emulate_failed;
            template_output0 = (uint64_t)(int32_t)template_output0;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDP_GPR_OFFSET:
    {
        uint64_t template_output0 = 0;
        uint64_t template_output1 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, &template_output1, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_zr(regs, decoded_result.rt2, template_output1, false);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &template_output0, &template_output1, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_zr(regs, decoded_result.rt2, template_output1, true);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDP_GPR_POST_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t template_output1 = 0;
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(base, 4, 0, 0, 0, &template_output0, &template_output1, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_zr(regs, decoded_result.rt2, template_output1, false);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(base, 8, 0, 0, 0, &template_output0, &template_output1, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_zr(regs, decoded_result.rt2, template_output1, true);
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDP_GPR_PRE_INDEX:
    {
        uint64_t template_output0 = 0;
        uint64_t template_output1 = 0;
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &template_output0, &template_output1, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, false);
            write_gpr_or_zr(regs, decoded_result.rt2, template_output1, false);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 64:
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &template_output0, &template_output1, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_zr(regs, decoded_result.rt, template_output0, true);
            write_gpr_or_zr(regs, decoded_result.rt2, template_output1, true);
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDP_FP_SIMD_OFFSET:
    {
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            fp_regs->q[decoded_result.rt2] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            fp_regs->q[decoded_result.rt2] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(address, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDP_FP_SIMD_POST_INDEX:
    {
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.operand_width)
        {
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            fp_regs->q[decoded_result.rt2] = 0;
            if (unlikely(mtebp_emu_read_mem(base, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            fp_regs->q[decoded_result.rt2] = 0;
            if (unlikely(mtebp_emu_read_mem(base, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(base, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDP_FP_SIMD_PRE_INDEX:
    {
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            fp_regs->q[decoded_result.rt2] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            fp_regs->q[decoded_result.rt2] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(address, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], &fp_regs->q[decoded_result.rt2], 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDR_FP_SIMD_REGISTER_OFFSET:
    {
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);
        uint64_t index = read_gpr_or_zr(regs, decoded_result.rm);

        switch (decoded_result.operand_width)
        {
        case 8:
            switch (decoded_result.extend_type)
            {
            case 2:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)index << decoded_result.shift_amount), 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 3:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 6:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)index << decoded_result.shift_amount), 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 7:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 16:
            switch (decoded_result.extend_type)
            {
            case 2:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)index << decoded_result.shift_amount), 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 3:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 6:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)index << decoded_result.shift_amount), 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 7:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 32:
            switch (decoded_result.extend_type)
            {
            case 2:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)index << decoded_result.shift_amount), 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 3:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 6:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)index << decoded_result.shift_amount), 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 7:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 64:
            switch (decoded_result.extend_type)
            {
            case 2:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)index << decoded_result.shift_amount), 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 3:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 6:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)index << decoded_result.shift_amount), 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 7:
                fp_regs->q[decoded_result.rt] = 0;
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        case 128:
            switch (decoded_result.extend_type)
            {
            case 2:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(uint32_t)index << decoded_result.shift_amount), 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 3:
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 6:
                if (unlikely(mtebp_emu_read_mem(base + ((uint64_t)(int32_t)index << decoded_result.shift_amount), 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            case 7:
                if (unlikely(mtebp_emu_read_mem(base + (index << decoded_result.shift_amount), 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
                goto emulate_success;
            default:
                goto emulate_failed;
            }
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDR_FP_SIMD_POST_INDEX:
    {
        uint64_t base = read_gpr_or_sp(regs, decoded_result.rn);

        switch (decoded_result.operand_width)
        {
        case 8:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(base, 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 16:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(base, 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(base, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(base, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(base, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, base + (uint64_t)decoded_result.offset);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_LDR_FP_SIMD_PRE_INDEX:
    {
        uint64_t address = read_gpr_or_sp(regs, decoded_result.rn) + (uint64_t)decoded_result.offset;

        switch (decoded_result.operand_width)
        {
        case 8:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 1, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 16:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 2, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 32:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 4, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 64:
            fp_regs->q[decoded_result.rt] = 0;
            if (unlikely(mtebp_emu_read_mem(address, 8, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        case 128:
            if (unlikely(mtebp_emu_read_mem(address, 16, 0, 0, 0, &fp_regs->q[decoded_result.rt], 0, 0, 0, 0))) goto emulate_failed;
            write_gpr_or_sp(regs, decoded_result.rn, address);
            goto emulate_success;
        default:
            goto emulate_failed;
        }
    }

    case ARM64_INST_PRFM_LITERAL:
    case ARM64_INST_PRFUM:
    case ARM64_INST_PRFM_REGISTER_OFFSET:
    case ARM64_INST_PRFM_UNSIGNED_OFFSET:
        goto emulate_success;

    default:
        break;
    }

    uint8_t bytes = decoded_result.operand_width / 8;
    switch (decoded_result.instruction)
    {
    case ARM64_INST_STTRB_GPR:
    case ARM64_INST_STURB_GPR:
    case ARM64_INST_STRB_GPR_POST_INDEX:
    case ARM64_INST_STRB_GPR_PRE_INDEX:
    case ARM64_INST_STRB_GPR_UNSIGNED_OFFSET:
    case ARM64_INST_STRB_GPR_REGISTER_OFFSET:
    case ARM64_INST_LDLARB:
    case ARM64_INST_LDARB:
    case ARM64_INST_LDAPRB:
    case ARM64_INST_LDAPURB:
    case ARM64_INST_LDAPURSB:
    case ARM64_INST_STLLRB:
    case ARM64_INST_STLRB:
    case ARM64_INST_STLURB:
        bytes = 1;
        break;
    case ARM64_INST_STTRH_GPR:
    case ARM64_INST_STURH_GPR:
    case ARM64_INST_STRH_GPR_POST_INDEX:
    case ARM64_INST_STRH_GPR_PRE_INDEX:
    case ARM64_INST_STRH_GPR_UNSIGNED_OFFSET:
    case ARM64_INST_STRH_GPR_REGISTER_OFFSET:
    case ARM64_INST_LDLARH:
    case ARM64_INST_LDARH:
    case ARM64_INST_LDAPRH:
    case ARM64_INST_LDAPURH:
    case ARM64_INST_LDAPURSH:
    case ARM64_INST_STLLRH:
    case ARM64_INST_STLRH:
    case ARM64_INST_STLURH:
        bytes = 2;
        break;
    case ARM64_INST_LDAPURSW:
    case ARM64_INST_LDPSW_OFFSET:
    case ARM64_INST_LDPSW_POST_INDEX:
    case ARM64_INST_LDPSW_PRE_INDEX:
        bytes = 4;
        break;
    default:
        break;
    }

    uint64_t base, address;
    switch (decoded_result.instruction)
    {
    case ARM64_INST_STRB_GPR_POST_INDEX:
    case ARM64_INST_STRH_GPR_POST_INDEX:
    case ARM64_INST_STR_GPR_POST_INDEX:
    case ARM64_INST_STR_FP_SIMD_POST_INDEX:
    case ARM64_INST_STP_GPR_POST_INDEX:
    case ARM64_INST_STP_FP_SIMD_POST_INDEX:
    case ARM64_INST_LDPSW_POST_INDEX:
        base = read_gpr_or_sp(regs, decoded_result.rn);
        address = base;
        break;
    case ARM64_INST_STRB_GPR_REGISTER_OFFSET:
    case ARM64_INST_STRH_GPR_REGISTER_OFFSET:
    case ARM64_INST_STR_GPR_REGISTER_OFFSET:
    case ARM64_INST_STR_FP_SIMD_REGISTER_OFFSET:
    {
        base = read_gpr_or_sp(regs, decoded_result.rn);
        uint64_t index = read_gpr_or_zr(regs, decoded_result.rm);
        switch (decoded_result.extend_type)
        {
        case 2: // UXTW
            index = (uint32_t)index;
            break;
        case 3: // LSL / UXTX
            break;
        case 6: // SXTW
            index = (uint64_t)(int64_t)(int32_t)index;
            break;
        case 7: // SXTX
            break;
        default:
            goto emulate_failed;
        }
        address = base + (index << decoded_result.shift_amount);
        break;
    }
    default:
        base = read_gpr_or_sp(regs, decoded_result.rn);
        address = base + decoded_result.offset;
        break;
    }

    switch (decoded_result.instruction)
    {
        /* ----- 通用寄存器 (GPR) 单寄存器加载（含 Acquire） ----- */

    case ARM64_INST_LDLARB:
    case ARM64_INST_LDLARH:
    case ARM64_INST_LDLAR:
    case ARM64_INST_LDARB:
    case ARM64_INST_LDARH:
    case ARM64_INST_LDAR:
    case ARM64_INST_LDAPRB:
    case ARM64_INST_LDAPRH:
    case ARM64_INST_LDAPR:
    case ARM64_INST_LDAPURB:
    case ARM64_INST_LDAPURH:
    case ARM64_INST_LDAPUR:
    {
        __uint128_t value = 0;
        if (unlikely(mtebp_emu_read_mem(address, bytes, 0, 0, 0, &value, 0, 0, 0, 0))) goto emulate_failed;
        smp_mb();
        write_gpr_or_zr(regs, decoded_result.rt, (uint64_t)value, decoded_result.operand_width == 64);
        break;
    }

        /* ----- 通用寄存器 (GPR) 有符号扩展加载 ----- */

    case ARM64_INST_LDAPURSB:
    case ARM64_INST_LDAPURSH:
    case ARM64_INST_LDAPURSW:
    {
        __uint128_t value = 0;
        if (unlikely(mtebp_emu_read_mem(address, bytes, 0, 0, 0, &value, 0, 0, 0, 0))) goto emulate_failed;
        smp_mb();
        write_gpr_or_zr(regs, decoded_result.rt, sign_extend64((uint64_t)value, bytes * 8 - 1), decoded_result.operand_width == 64);
        break;
    }

    /* ----- 通用寄存器 (GPR) 单寄存器存储（含 Release） ----- */
    case ARM64_INST_STTRB_GPR:
    case ARM64_INST_STURB_GPR:
    case ARM64_INST_STRB_GPR_POST_INDEX:
    case ARM64_INST_STRB_GPR_PRE_INDEX:
    case ARM64_INST_STRB_GPR_UNSIGNED_OFFSET:
    case ARM64_INST_STRB_GPR_REGISTER_OFFSET:
    case ARM64_INST_STTRH_GPR:
    case ARM64_INST_STURH_GPR:
    case ARM64_INST_STRH_GPR_POST_INDEX:
    case ARM64_INST_STRH_GPR_PRE_INDEX:
    case ARM64_INST_STRH_GPR_UNSIGNED_OFFSET:
    case ARM64_INST_STRH_GPR_REGISTER_OFFSET:
    case ARM64_INST_STTR_GPR:
    case ARM64_INST_STUR_GPR:
    case ARM64_INST_STR_GPR_POST_INDEX:
    case ARM64_INST_STR_GPR_PRE_INDEX:
    case ARM64_INST_STR_GPR_UNSIGNED_OFFSET:
    case ARM64_INST_STR_GPR_REGISTER_OFFSET:
        if (unlikely(mtebp_emu_write_mem(address, bytes, read_gpr_or_zr(regs, decoded_result.rt)))) goto emulate_failed;
        break;

    case ARM64_INST_STLLRB:
    case ARM64_INST_STLLRH:
    case ARM64_INST_STLLR:
    case ARM64_INST_STLRB:
    case ARM64_INST_STLRH:
    case ARM64_INST_STLR:
    case ARM64_INST_STLURB:
    case ARM64_INST_STLURH:
    case ARM64_INST_STLUR:
        smp_mb();
        if (unlikely(mtebp_emu_write_mem(address, bytes, read_gpr_or_zr(regs, decoded_result.rt)))) goto emulate_failed;
        break;

    /* ----- 通用寄存器 (GPR) 成对加载 ----- */
    case ARM64_INST_LDNP_GPR:
    case ARM64_INST_LDPSW_OFFSET:
    case ARM64_INST_LDPSW_POST_INDEX:
    case ARM64_INST_LDPSW_PRE_INDEX:
    {
        __uint128_t value0 = 0, value1 = 0;
        bool is_signed = decoded_result.instruction == ARM64_INST_LDPSW_OFFSET || decoded_result.instruction == ARM64_INST_LDPSW_POST_INDEX || decoded_result.instruction == ARM64_INST_LDPSW_PRE_INDEX;

        if (unlikely(mtebp_emu_read_mem(address, bytes, 0, 0, 0, &value0, &value1, 0, 0, 0))) goto emulate_failed;

        if (is_signed)
        {
            write_gpr_or_zr(regs, decoded_result.rt, sign_extend64((uint64_t)value0, 31), true);
            write_gpr_or_zr(regs, decoded_result.rt2, sign_extend64((uint64_t)value1, 31), true);
        }
        else
        {
            write_gpr_or_zr(regs, decoded_result.rt, (uint64_t)value0, decoded_result.operand_width == 64);
            write_gpr_or_zr(regs, decoded_result.rt2, (uint64_t)value1, decoded_result.operand_width == 64);
        }
        break;
    }

    /* ----- 通用寄存器 (GPR) 成对存储 ----- */
    case ARM64_INST_STNP_GPR:
    case ARM64_INST_STP_GPR_OFFSET:
    case ARM64_INST_STP_GPR_POST_INDEX:
    case ARM64_INST_STP_GPR_PRE_INDEX:
    {
        if (unlikely(bytes != 4 && bytes != 8)) goto emulate_failed;
        uint64_t mask = bytes == 8 ? U64_MAX : U32_MAX;
        __uint128_t pair = (__uint128_t)(read_gpr_or_zr(regs, decoded_result.rt) & mask) | ((__uint128_t)(read_gpr_or_zr(regs, decoded_result.rt2) & mask) << (bytes * 8));
        if (unlikely(mtebp_emu_write_mem(address, bytes * 2, pair))) goto emulate_failed;
        break;
    }

    /* ----- FP/SIMD 单寄存器存储 ----- */
    case ARM64_INST_STUR_FP_SIMD:
    case ARM64_INST_STR_FP_SIMD_POST_INDEX:
    case ARM64_INST_STR_FP_SIMD_PRE_INDEX:
    case ARM64_INST_STR_FP_SIMD_REGISTER_OFFSET:
    case ARM64_INST_STR_FP_SIMD_UNSIGNED_OFFSET:
        if (unlikely(mtebp_emu_write_mem(address, bytes, fp_regs->q[decoded_result.rt]))) goto emulate_failed;
        break;

    /* ----- FP/SIMD 成对加载 ----- */
    case ARM64_INST_LDNP_FP_SIMD:
    {
        __uint128_t value0 = 0, value1 = 0;
        if (unlikely(mtebp_emu_read_mem(address, bytes, 0, 0, 0, &value0, &value1, 0, 0, 0))) goto emulate_failed;
        fp_regs->q[decoded_result.rt] = value0;
        fp_regs->q[decoded_result.rt2] = value1;
        break;
    }

    /* ----- FP/SIMD 成对存储 ----- */
    case ARM64_INST_STNP_FP_SIMD:
    case ARM64_INST_STP_FP_SIMD_OFFSET:
    case ARM64_INST_STP_FP_SIMD_POST_INDEX:
    case ARM64_INST_STP_FP_SIMD_PRE_INDEX:
    {
        if (unlikely(bytes != 4 && bytes != 8)) goto emulate_failed;
        __uint128_t mask = ((__uint128_t)1 << (bytes * 8)) - 1;
        __uint128_t pair = (fp_regs->q[decoded_result.rt] & mask) | ((fp_regs->q[decoded_result.rt2] & mask) << (bytes * 8));
        if (unlikely(mtebp_emu_write_mem(address, bytes * 2, pair))) goto emulate_failed;
        break;
    }

    default:
        goto emulate_failed;
    }

    switch (decoded_result.instruction)
    {
    case ARM64_INST_STRB_GPR_POST_INDEX:
    case ARM64_INST_STRH_GPR_POST_INDEX:
    case ARM64_INST_STR_GPR_POST_INDEX:
    case ARM64_INST_STRB_GPR_PRE_INDEX:
    case ARM64_INST_STRH_GPR_PRE_INDEX:
    case ARM64_INST_STR_GPR_PRE_INDEX:
    case ARM64_INST_STR_FP_SIMD_POST_INDEX:
    case ARM64_INST_STP_GPR_POST_INDEX:
    case ARM64_INST_STP_FP_SIMD_POST_INDEX:
    case ARM64_INST_LDPSW_POST_INDEX:
    case ARM64_INST_STR_FP_SIMD_PRE_INDEX:
    case ARM64_INST_STP_GPR_PRE_INDEX:
    case ARM64_INST_STP_FP_SIMD_PRE_INDEX:
    case ARM64_INST_LDPSW_PRE_INDEX:
        write_gpr_or_sp(regs, decoded_result.rn, base + decoded_result.offset);
        break;
    default:
        break;
    }

emulate_success:
    regs->pc += 4;
    return true;

emulate_failed:
    ls_log_always_tag("mtebp", "emulate skip inst=0x%08x\n", raw_inst);
    for (unsigned int register_index = 0; register_index < ARRAY_SIZE(regs->regs); register_index++)
    {
        ls_log_always_tag("mtebp", "gpr[%u]=0x%016llx\n", register_index, (unsigned long long)regs->regs[register_index]);
    }
    ls_log_always_tag("mtebp", "sp=0x%016llx pc=0x%016llx pstate=0x%016llx\n", (unsigned long long)regs->sp, (unsigned long long)regs->pc, (unsigned long long)regs->pstate);
    for (unsigned int register_index = 0; register_index < ARRAY_SIZE(fp_regs->q); register_index++)
    {
        const __uint128_t value = fp_regs->q[register_index];
        ls_log_always_tag("mtebp", "q[%u]=0x%016llx%016llx\n", register_index, (unsigned long long)(value >> 64), (unsigned long long)value);
    }
    ls_log_always_tag("mtebp", "fpcr=0x%08x fpsr=0x%08x\n", fp_regs->fpcr, fp_regs->fpsr);
    return false;
}
/*
撤销整组 UDF/MTE 监控。
先恢复全部原始指令，再恢复 allocation tag；slot、hook 和 mm 引用均保留。
lock_mm=true 用于持有控制锁的停止路径；false 用于异常回退，只尝试 mmap 读锁。
本函数不增减或等待引用，资源由外层 hook 引用保护，控制卸载最后统一清理。
*/
static int mtebp_drop_all_monitors(bool lock_mm)
{
    struct mm_struct *mm = g_mtebp_current.mm;
    int status = 0;

    if (!mm) return 0;
    if (lock_mm) mmap_read_lock(mm);
    else if (!mmap_read_trylock(mm)) return -EAGAIN;

    // 阶段一：先恢复所有断点的原始指令，使代码页回到程序原貌。
    for (size_t i = 0; i < ARRAY_SIZE(g_mtebp_current.slots); i++)
    {
        struct mtebp_slot *slot = &g_mtebp_current.slots[i];
        if (!slot->hook_addr) continue;
        status = mtebp_write_inst(slot, READ_ONCE(slot->orig_inst));
        if (status) goto restore_failed;
    }

    // 阶段二：同一 16-byte granule 只恢复一次原始 tag。
    for (size_t i = 0; i < ARRAY_SIZE(g_mtebp_current.slots); i++)
    {
        struct mtebp_slot *slot = &g_mtebp_current.slots[i];
        bool first_granule_slot = true;

        if (!slot->hook_addr) continue;
        for (size_t previous = 0; previous < i; previous++)
            if (g_mtebp_current.slots[previous].hook_addr && g_mtebp_current.slots[previous].tag_paddr == slot->tag_paddr)
            {
                first_granule_slot = false;
                break;
            }
        if (!first_granule_slot) continue;
        status = mtebp_write_allocation_tag(slot->tag_paddr, slot->orig_tag);
        if (status) goto restore_failed;
    }

    mmap_read_unlock(mm);
    return 0;

restore_failed:
    mmap_read_unlock(mm);
    ls_log_always_tag("mtebp", "stop failed source=%s status=%d\n", lock_mm ? "control" : "exception", status);
    return status;
}

/*
do_mem_abort 的 hook 工作函数。inline hook 的 synthetic pt_regs 参数约定为：
hook_regs->regs[0] = far，hook_regs->regs[1] = esr，hook_regs->regs[2] = 真实异常 pt_regs。

这里只接管当前目标 mm 的同步 MTE fault，并按 FAR 所在 16-byte granule 查找槽位。
处理成功后把 hook_regs->regs[0] 置 0 并返回 1，表示 fault 已由模拟器消费；
未命中时返回 0，交给内核原生 MTE fault 处理。
*/
static int mtebp_handle_data_abort(struct pt_regs *hook_regs)
{
    mtebp_get_ref(MTEBP_REF_DATA_ABORT);
    uint64_t esr = hook_regs->regs[1];
    struct pt_regs *regs = (struct pt_regs *)hook_regs->regs[2];
    struct mm_struct *mm = current->mm;

    // 快速过滤：非目标任务、正在退出或非同步 MTE tag-check fault，放行给原生异常处理。
    if (unlikely(ESR_ELx_EC(esr) != ESR_ELx_EC_DABT_LOW && ESR_ELx_EC(esr) != ESR_ELx_EC_DABT_CUR)) goto abort_unhandled;
    if (unlikely((esr & ESR_ELx_FSC) != ESR_ELx_FSC_MTE || (esr & (ESR_ELx_FnV | ESR_ELx_S1PTW)))) goto abort_unhandled;
    if (unlikely(!regs || !mm || READ_ONCE(g_mtebp_current.mm) != mm || (current->flags & PF_EXITING))) goto abort_unhandled;

    // 状态检查：确认当前进程属于目标 mm，且槽位的物理映射和 monitor_tag 仍然有效。
    uint64_t fault_granule = untagged_addr(hook_regs->regs[0]) & MTE_GRANULE_MASK;
    const struct mtebp_slot *slot = NULL;

    // 匹配命中当前故障 granule 的首个有效槽位。
    for (size_t i = 0; i < ARRAY_SIZE(g_mtebp_current.slots); i++)
    {
        if (g_mtebp_current.slots[i].hook_addr && (g_mtebp_current.slots[i].hook_addr & MTE_GRANULE_MASK) == fault_granule)
        {
            slot = &g_mtebp_current.slots[i];
            break;
        }
    }

    // 槽位不存在、映射已替换或 allocation tag 已变化时，不接管该异常。
    if (unlikely(!slot || !mtebp_slot_tag_matches(mm, slot))) goto abort_unhandled;

    // 若任一槽位失效，统一回滚整组监控，避免只模拟当前访问而留下不一致状态。
    for (size_t slot_index = 0; slot_index < ARRAY_SIZE(g_mtebp_current.slots); slot_index++)
    {
        const struct mtebp_slot *other_slot = &g_mtebp_current.slots[slot_index];
        if (!other_slot->hook_addr || other_slot == slot) continue;
        if (unlikely(!mtebp_slot_tag_matches(mm, other_slot))) goto fallback_drop;
    }

    // 读取触发 fault 的原始指令；用户态取指通过物理别名读取，并把本模块 UDF marker 还原为 orig_inst。
    uint32_t raw_inst;
    if (ESR_ELx_EC(esr) == ESR_ELx_EC_DABT_CUR)
    {
        if (unlikely(copy_from_kernel_nofault(&raw_inst, (const void *)regs->pc, sizeof(raw_inst)))) goto fallback_drop;
    }
    else
    {
        if (unlikely(mtebp_emu_read_mem_one(regs->pc, sizeof(raw_inst), &raw_inst))) goto fallback_drop;
    }

    // 模拟原始 load/store；完整成功后统一提交 SIMD 现场，失败时撤销监控并重试。
    struct fp_regs fp_regs __attribute__((__uninitialized__));
    read_all_q_regs(&fp_regs);
    if (likely(mtebp_emulate_load_store(regs, &fp_regs, raw_inst)))
    {
        write_all_q_regs(&fp_regs);
        goto abort_handled;
    }

fallback_drop:
    if (mtebp_drop_all_monitors(false)) goto abort_unhandled;

abort_handled:
    mtebp_put_ref(MTEBP_REF_DATA_ABORT);
    hook_regs->regs[0] = 0;
    return 1;

abort_unhandled:
    mtebp_put_ref(MTEBP_REF_DATA_ABORT);
    return 0;
}
/* ======================== UDF 执行断点命中处理 ======================== */

/*
EL0 64 位同步异常入口的统一 hook 工作函数，只接管本模块写入的 UDF #0。
两个候选同步入口都把真实用户 pt_regs 放在 hook_regs->regs[0]；
这里只按 ESR 的 Unknown/Uncategorized 类别和异常 PC 匹配槽位，其他同步异常返回 0。
命中后执行用户回调，再模拟 orig_inst；回调或模拟器改变 PC 时不额外推进 PC。
*/
static int mtebp_handle_undef_sync(struct pt_regs *hook_regs)
{
    mtebp_get_ref(MTEBP_REF_UNDEF);

    // UDF #0 进入 Unknown/Uncategorized；其他同步异常交给原生分发器。
    if (unlikely(ESR_ELx_EC(read_sysreg(esr_el1)) != ESR_ELx_EC_UNKNOWN)) goto undef_unhandled;

    // 两代同步入口都在 x0 传入真实用户 pt_regs。
    struct pt_regs *regs = (struct pt_regs *)hook_regs->regs[0];
    if (unlikely(!regs || !user_mode(regs) || (current->flags & PF_EXITING))) goto undef_unhandled;
    if (unlikely(!current->mm || READ_ONCE(g_mtebp_current.mm) != current->mm)) goto undef_unhandled;

    uint64_t pc = regs->pc;
    const struct mtebp_slot *hit_slot = NULL;
    for (size_t point_slot = 0; point_slot < ARRAY_SIZE(g_mtebp_current.slots); point_slot++)
    {
        if (READ_ONCE(g_mtebp_current.slots[point_slot].hook_addr) != pc) continue;
        hit_slot = &g_mtebp_current.slots[point_slot];
        break;
    }
    if (unlikely(!hit_slot)) goto undef_unhandled;

    struct fp_regs fp_regs __attribute__((__uninitialized__));
    read_all_q_regs(&fp_regs);
    if (hit_slot->binding.on_hit) hit_slot->binding.on_hit(regs, &fp_regs, hit_slot->binding.hit_point);

    // 若回调未改写 PC 则模拟执行原指令；模拟失败则撤销监控使原生重试。
    if (regs->pc == pc && !emulate_inst(regs, &fp_regs, READ_ONCE(hit_slot->orig_inst)))
    {
        if (mtebp_drop_all_monitors(false))
        {
            write_all_q_regs(&fp_regs);
            goto undef_unhandled;
        }
    }

    write_all_q_regs(&fp_regs);
    mtebp_put_ref(MTEBP_REF_UNDEF);
    return 1;

undef_unhandled:
    mtebp_put_ref(MTEBP_REF_UNDEF);
    return 0;
}

/*
hook 表的安装语义：do_mem_abort 是 MTE 数据断点的必需入口，必须安装成功；
两个 el0 同步入口只兼容不同 Android 内核版本，成功安装其中一个即可。
每行保持单 entry 数组形状，以匹配 inline_hook_install/inline_hook_remove 的既有接口。
*/
static struct hook_entry g_mtebp_hooks[][1] = {
    {HOOK_ENTRY("do_mem_abort", mtebp_handle_data_abort)},
    {HOOK_ENTRY("el0t_64_sync_handler", mtebp_handle_undef_sync)},
    {HOOK_ENTRY("el0_sync_handler", mtebp_handle_undef_sync)},
};

static inline int mtebp_install_hooks(void)
{
    int status = -ENOENT;

    // 先安装必需的 do_mem_abort，再尝试两个同步入口候选；候选成功后跳过另一个。
    for (int hook_index = 0; hook_index < ARRAY_SIZE(g_mtebp_hooks); hook_index++)
    {
        // 同步入口是跨内核版本候选；任意一个成功后跳过另一个候选。
        if (hook_index >= 1 && (g_mtebp_hooks[1][0].installed || g_mtebp_hooks[2][0].installed)) continue;

        status = inline_hook_install(g_mtebp_hooks[hook_index]);
        if (status && hook_index < 1) return status;
    }

    if (!g_mtebp_hooks[1][0].installed && !g_mtebp_hooks[2][0].installed) return status;

    return 0;
}

static int mtebp_stop_locked(bool clear_config)
{
    int status = mtebp_drop_all_monitors(true);
    if (status) return status;

    for (int hook_index = ARRAY_SIZE(g_mtebp_hooks) - 1; hook_index >= 0; hook_index--) inline_hook_remove(g_mtebp_hooks[hook_index]);

    mtebp_wait_refs();

    if (clear_config)
    {
        for (size_t index = 0; index < ARRAY_SIZE(g_mtebp_current.slots); index++)
        {
            struct bp_point *point = g_mtebp_current.slots[index].binding.hit_point;
            if (!point) continue;
            bp_clear_config(point, index);
            break;
        }
    }
    memset(g_mtebp_current.slots, 0, sizeof(g_mtebp_current.slots));
    if (g_mtebp_current.mm) mmput(__atomic_exchange_n(&g_mtebp_current.mm, NULL, __ATOMIC_SEQ_CST));
    return 0;
}

static inline int mtebp_stop_monitor(bool clear_config)
{
    mutex_lock(&g_mtebp_control_lock);
    int status = mtebp_stop_locked(clear_config);
    mutex_unlock(&g_mtebp_control_lock);
    return status;
}

// 先准备资源并安装 hook，再设置全部 MTE tag，最后写入全部 UDF。
static int mtebp_start_monitor(struct break_point *info)
{
    if (!system_supports_mte()) return -EOPNOTSUPP;
    if (!bp_info_find_configured_type(info, BP_BREAKPOINT_X, NULL)) return -EINVAL;

    uint32_t marker_inst;
    int status = arm64_encode_udf(0, &marker_inst);
    if (status) return status;

    mutex_lock(&g_mtebp_control_lock);
    status = mtebp_stop_locked(false);
    if (status) goto out_unlock;

    g_mtebp_current.udf_inst = marker_inst;
    WRITE_ONCE(g_mtebp_current.mm, get_mm_by_pid(info->tgid));
    if (!g_mtebp_current.mm)
    {
        status = -EINVAL;
        goto remove_hooks;
    }

    mmap_read_lock(g_mtebp_current.mm);
    for (size_t point_slot = 0; point_slot < ARRAY_SIZE(info->points); point_slot++)
    {
        if (!bp_point_is_configured_type(&info->points[point_slot], BP_BREAKPOINT_X)) continue;

        uint64_t hook_addr = untagged_addr(info->points[point_slot].hit_addr) & ~0x3ULL;
        if (unlikely(!hook_addr || hook_addr >= g_mtebp_current.mm->task_size))
        {
            status = -EFAULT;
            break;
        }

        const struct mtebp_slot *granule_owner = NULL;
        for (size_t previous = 0; previous < point_slot; previous++)
        {
            const struct mtebp_slot *slot = &g_mtebp_current.slots[previous];
            if (!slot->hook_addr) continue;
            if (slot->hook_addr == hook_addr)
            {
                status = -EEXIST;
                break;
            }
            if ((slot->hook_addr & MTE_GRANULE_MASK) == (hook_addr & MTE_GRANULE_MASK)) granule_owner = slot;
        }
        if (status) break;

        phys_addr_t paddr;
        status = walk_translate_va_to_pa(g_mtebp_current.mm, hook_addr, &paddr);
        if (status) break;
        uint32_t orig_inst;
        status = linear_read_physical(paddr, &orig_inst, sizeof(orig_inst));
        if (status) break;
        if (orig_inst == marker_inst)
        {
            status = -ESTALE;
            break;
        }

        phys_addr_t tag_paddr = paddr & MTE_GRANULE_MASK;
        if (granule_owner && granule_owner->tag_paddr != tag_paddr)
        {
            status = -ESTALE;
            break;
        }
        uint8_t orig_tag = granule_owner ? granule_owner->orig_tag : mtebp_read_allocation_tag(tag_paddr);
        g_mtebp_current.slots[point_slot] = (struct mtebp_slot){
            .inst_paddr = paddr,
            .tag_paddr = tag_paddr,
            .hook_addr = hook_addr,
            .orig_inst = orig_inst,
            .orig_tag = orig_tag,
            .monitor_tag = orig_tag ^ 1U,
            .binding = bp_bind_point(&info->points[point_slot]),
        };
    }
    if (status) goto finish_install;

    status = mtebp_install_hooks();
    if (status) goto finish_install;

    for (size_t i = 0; i < ARRAY_SIZE(g_mtebp_current.slots); i++)
    {
        struct mtebp_slot *slot = &g_mtebp_current.slots[i];
        bool already_guarded = false;
        if (!slot->hook_addr) continue;
        for (size_t previous = 0; previous < i; previous++)
        {
            if (g_mtebp_current.slots[previous].hook_addr && g_mtebp_current.slots[previous].tag_paddr == slot->tag_paddr)
            {
                already_guarded = true;
                break;
            }
        }
        if (already_guarded) continue;
        status = mtebp_write_allocation_tag(slot->tag_paddr, slot->monitor_tag);
        if (status) break;
    }
    if (!status)
    {
        for (size_t i = 0; i < ARRAY_SIZE(g_mtebp_current.slots); i++)
        {
            if (!g_mtebp_current.slots[i].hook_addr) continue;
            status = mtebp_write_inst(&g_mtebp_current.slots[i], marker_inst);
            if (status) break;
        }
    }
finish_install:
    mmap_read_unlock(g_mtebp_current.mm);
    if (!status) goto out_unlock;

remove_hooks:
    (void)mtebp_stop_locked(false);
out_unlock:
    mutex_unlock(&g_mtebp_control_lock);
    return status;
}

#endif // ARM64_MTEDBG_H
