#include "virtual_gyro.h"

static int probe_status;
static int probe_restored = -1;
static struct mm_struct *probe_mm;
static uint64_t probe_targets[VGYRO_USER_HOOKS];
static uint32_t probe_originals[VGYRO_USER_HOOKS][USER_HOOK_STUB_WORDS];

static bool probe_rwx(struct mm_struct *mm, unsigned long address)
{
    pte_t *ptep = get_user_pte(mm, address);
    if (!ptep) return false;
    pte_t pte = READ_ONCE(*ptep);
    return pte_valid(pte) && pte_write(pte) && (pte_val(pte) & PTE_USER) && !(pte_val(pte) & (PTE_UXN | PTE_RDONLY));
}

static int probe_action_set(const char *value, const struct kernel_param *parameter)
{
    int action;
    int status = kstrtoint(value, 0, &action);
    if (status) return status;
    if (action == 1)
    {
        status = v_gyro_init();
        if (!status)
        {
            if (probe_mm) mmput(probe_mm);
            probe_mm = vgyro_hooks[0].target_mm;
            mmget(probe_mm);
            for (size_t index = 0; index < ARRAY_SIZE(vgyro_hooks); index++)
            {
                probe_targets[index] = vgyro_hooks[index].target_addr;
                __builtin_memcpy(probe_originals[index], vgyro_hooks[index].saved_inst, sizeof(probe_originals[index]));
            }
            probe_restored = -1;
        }
    }
    else if (action == 2) status = v_gyro_report(1000, -2000, 3000);
    else if (action == 3) status = v_gyro_report(0, 0, 0);
    else if (action == 0)
    {
        v_gyro_destroy();
        mutex_lock(&user_hook_lock);
        status = user_hook_find_session(vgyro_hooks) ? -EBUSY : 0;
        mutex_unlock(&user_hook_lock);
        if (!status && probe_mm)
        {
            probe_restored = 1;
            for (size_t index = 0; index < ARRAY_SIZE(vgyro_hooks); index++)
            {
                uint32_t instructions[USER_HOOK_STUB_WORDS];
                if (user_hook_copy(probe_mm, probe_targets[index], instructions, sizeof(instructions), false) || __builtin_memcmp(instructions, probe_originals[index], sizeof(instructions))) probe_restored = 0;
            }
        }
    }
    else status = -EINVAL;
    probe_status = status;
    return status;
}

static int probe_snapshot_get(char *buffer, const struct kernel_param *parameter)
{
    mutex_lock(&user_hook_lock);
    struct user_hook_session *session = user_hook_find_session(vgyro_hooks);
    int length = scnprintf(buffer, PAGE_SIZE, "status=%d session=%d restored=%d\n", probe_status, session != NULL, probe_restored);
    if (session && session->state)
    {
        struct vgyro_user_state *state = session->state;
        struct mm_struct *mm = vgyro_hooks[0].target_mm;
        const struct user_hook_image *image = (const void *)session->payload->begin;
        unsigned int installed = 0;
        unsigned int code_rwx = 0;
        unsigned int trampoline_rwx = 0;
        mmap_read_lock(mm);
        for (size_t index = 0; index < ARRAY_SIZE(vgyro_hooks); index++)
        {
            installed += vgyro_hooks[index].installed;
            trampoline_rwx += probe_rwx(mm, vgyro_hooks[index].trampoline);
        }
        for (unsigned long offset = 0; offset < image->state_offset; offset += PAGE_SIZE) code_rwx += probe_rwx(mm, session->image_address + offset);
        bool state_rwx = probe_rwx(mm, session->image_address + image->state_offset);
        struct vm_area_struct *vma = find_vma(mm, session->image_address);
        bool vma_exec = vma && (vma->vm_flags & VM_EXEC);
        mmap_read_unlock(mm);
        length += scnprintf(buffer + length, PAGE_SIZE - length, "pid=%d installed=%u code_rwx=%u/%llu trampoline_rwx=%u state_rwx=%d vma_exec=%d\n", task_tgid_nr(vgyro_hooks[0].task), installed, code_rwx, image->state_offset / PAGE_SIZE, trampoline_rwx, state_rwx, vma_exec);
        length += scnprintf(buffer + length, PAGE_SIZE - length, "offsets=%d,%d,%d sequence=%u accepting=%u inflight=%u channels=%u forwarded=%llu rejected=%llu skipped=%llu\n", state->offset_mrad[0], state->offset_mrad[1], state->offset_mrad[2], state->sequence, state->accepting, state->inflight, state->active_channels, state->forwarded, state->rejected, state->skipped);
    }
    mutex_unlock(&user_hook_lock);
    return length;
}

static const struct kernel_param_ops probe_action_ops = {.set = probe_action_set};
static const struct kernel_param_ops probe_snapshot_ops = {.get = probe_snapshot_get};
module_param_cb(action, &probe_action_ops, NULL, 0200);
module_param_cb(snapshot, &probe_snapshot_ops, NULL, 0400);

static int __init probe_init(void)
{
    return 0;
}

static void __exit probe_exit(void)
{
    cancel_delayed_work_sync(&user_hook_cleanup_work);
    if (probe_mm) mmput(probe_mm);
}

module_init(probe_init);
module_exit(probe_exit);
MODULE_LICENSE("GPL");