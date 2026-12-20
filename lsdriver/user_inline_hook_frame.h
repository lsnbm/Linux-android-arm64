#ifndef USER_INLINE_HOOK_FRAME_H
#define USER_INLINE_HOOK_FRAME_H

#include <linux/completion.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/elf.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/version.h>
#include <linux/workqueue.h>
#include <asm/ptrace.h>
#include "arm64_decode/arm64_decode.h"
#include "arm64_encode/arm64_encode.h"
#include "export_fun.h"
#include "klog/lsdriver_log.h"

// 内核管理 AArch64 用户态 hook，业务回调在目标进程中执行。
#define USER_HOOK_STUB_WORDS      5
#define USER_HOOK_STUB_BYTES      (USER_HOOK_STUB_WORDS * sizeof(uint32_t))
#define USER_HOOK_TRAMP_WORDS     (USER_HOOK_STUB_WORDS + 2)
#define USER_HOOK_MAX_DISTANCE    (128UL * 1024 * 1024)
#define USER_HOOK_MAX_IMAGE_BYTES (2UL * 1024 * 1024)

struct user_hook_import
{
    const char *library;
    const char *symbol;
    size_t state_offset;
};

// 调用方提供的静态描述：镜像布局、导入函数和共享状态偏移。
struct user_hook_payload
{
    const unsigned char *begin;
    const unsigned char *end;
    uint64_t magic;
    size_t callback_count;
    size_t state_size;
    size_t original_offset;
    size_t accepting_offset;
    size_t inflight_offset;
    size_t resources_offset;
    size_t import_count;
    const struct user_hook_import *imports;
    void (*reset_state)(void *state);
};

struct user_hook_callback
{
    const struct user_hook_payload *payload;
    const unsigned char *code;
    size_t slot;
};

struct user_hook_image
{
    uint64_t magic;
    uint64_t size;
    uint64_t state_offset;
    uint64_t callback_offsets[];
};

struct user_hook_entry
{
    // 持久声明字段；运行状态重置时保留。
    const char *process_name;
    const char *library_name;
    const char *target_sym;
    const struct user_hook_callback *work_fn;

    // 保持 task/mm 身份，避免清理时误操作同名新进程。
    struct task_struct *task;
    struct mm_struct *target_mm;
    uint64_t target_addr;
    uint64_t work_addr;
    uint64_t original_pointer_addr;

    uint64_t trampoline;
    struct mm_struct *mm;
    uint32_t saved_inst[USER_HOOK_STUB_WORDS];
    uint32_t patched_inst[USER_HOOK_STUB_WORDS];
    bool installed;
};

// 一个会话关联一组 hook，并持有共享页和模块引用。
struct user_hook_session
{
    struct list_head node;
    struct user_hook_entry *entries;
    size_t count;
    const struct user_hook_payload *payload;
    unsigned long image_address;
    size_t image_size;
    struct page *state_page;
    void *state;
    bool stopping;
    bool module_held;
};

struct user_hook_request
{
    struct completion done;
    struct user_hook_session *session;
    bool install;
    int status;
};

static DEFINE_MUTEX(user_hook_lock);
static LIST_HEAD(user_hook_sessions);
static int (*user_hook_access_vm)(struct mm_struct *, unsigned long, void *, int, unsigned int);
static unsigned long (*user_hook_mmap)(struct file *, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long);
static int (*user_hook_munmap)(unsigned long, size_t);
static void (*user_hook_use_mm)(struct mm_struct *);
static void (*user_hook_unuse_mm)(struct mm_struct *);
static ssize_t (*user_hook_kernel_read)(struct file *, void *, size_t, loff_t *);
static int (*user_hook_kill_pid)(struct pid *, int, int);
static const struct cred *(*user_hook_get_task_cred)(struct task_struct *);
static void (*user_hook_destroy_cred)(struct cred *);
static const struct cred *(*user_hook_override_creds)(const struct cred *);
static void (*user_hook_revert_creds)(const struct cred *);

static int user_hook_resolve(void)
{
    user_hook_access_vm = (void *)generic_kallsyms_lookup_name("access_remote_vm");
    user_hook_mmap = (void *)generic_kallsyms_lookup_name("vm_mmap");
    user_hook_munmap = (void *)generic_kallsyms_lookup_name("vm_munmap");
    user_hook_use_mm = (void *)generic_kallsyms_lookup_name("kthread_use_mm");
    user_hook_unuse_mm = (void *)generic_kallsyms_lookup_name("kthread_unuse_mm");
    user_hook_kernel_read = (void *)generic_kallsyms_lookup_name("kernel_read");
    user_hook_kill_pid = (void *)generic_kallsyms_lookup_name("kill_pid");
    // K50 5.10 内核未向模块导出 get_task_cred 和 __put_cred， Unknown symbol。改用动态解析
    user_hook_get_task_cred = (void *)generic_kallsyms_lookup_name("get_task_cred");
    user_hook_destroy_cred = (void *)generic_kallsyms_lookup_name("__put_cred");
    user_hook_override_creds = (void *)generic_kallsyms_lookup_name("override_creds");
    user_hook_revert_creds = (void *)generic_kallsyms_lookup_name("revert_creds");
    return user_hook_access_vm && user_hook_mmap && user_hook_munmap && user_hook_use_mm && user_hook_unuse_mm && user_hook_kernel_read && user_hook_kill_pid && user_hook_get_task_cred && user_hook_destroy_cred && user_hook_override_creds && user_hook_revert_creds ? 0 : -ENOENT;
}

__attribute__((no_sanitize("cfi", "kcfi"))) static void user_hook_put_cred(const struct cred *target_cred)
{
    if (!target_cred) return;
    struct cred *cred = (struct cred *)target_cred;
#ifdef CONFIG_DEBUG_CREDENTIALS
    validate_creds(cred);
#endif
    if (!__atomic_sub_fetch(&cred->usage.counter, 1, __ATOMIC_SEQ_CST)) user_hook_destroy_cred(cred);
}

// 拒绝 PC 或当前返回地址落在补丁内部的暂停线程。
static bool user_hook_task_stopped(struct task_struct *task, const struct user_hook_entry *entries, size_t count)
{
    if (!task_is_stopped_or_traced(task) || (READ_ONCE(task->flags) & PF_EXITING)) return false;
    const struct pt_regs *regs = task_pt_regs(task);
    if (!user_mode(regs) || compat_user_mode(regs)) return false;
    for (size_t index = 0; index < count; index++)
    {
        uint64_t offset = regs->pc - entries[index].target_addr;
        if (offset && offset < USER_HOOK_STUB_BYTES) return false;
        offset = regs->regs[30] - entries[index].target_addr;
        if (offset && offset < USER_HOOK_STUB_BYTES) return false;
    }
    return true;
}

static bool user_hook_group_stopped(struct task_struct *task, const struct user_hook_entry *entries, size_t count)
{
    bool stopped = true;
    rcu_read_lock();
    struct task_struct *leader = task->group_leader;
    if (!user_hook_task_stopped(leader, entries, count)) stopped = false;
    struct task_struct *thread;
    for_each_thread(leader, thread)
    {
        if (!user_hook_task_stopped(thread, entries, count))
        {
            stopped = false;
            break;
        }
    }
    rcu_read_unlock();
    return stopped;
}

static bool user_hook_same_mm(const struct user_hook_entry *entry)
{
    if (!entry->task || !entry->target_mm) return false;
    task_lock(entry->task);
    bool same = entry->task->mm == entry->target_mm && !(entry->task->flags & PF_EXITING);
    task_unlock(entry->task);
    return same;
}

// 暂停整个线程组；超时或检查失败时恢复运行。
static int user_hook_pause(struct user_hook_entry *entries, size_t count)
{
    if (!entries || !count || !user_hook_same_mm(&entries[0])) return -ESRCH;
    struct task_struct *task = entries[0].task;
    if (task_is_stopped_or_traced(task)) return -EBUSY;
    int status = user_hook_kill_pid(task_pid(task), SIGSTOP, 1);
    if (status) return status;
    unsigned long deadline = jiffies + msecs_to_jiffies(500);
    do
    {
        if (!user_hook_same_mm(&entries[0])) break;
        if (user_hook_group_stopped(task, entries, count)) return 0;
        msleep(1);
    } while (time_before(jiffies, deadline));
    user_hook_kill_pid(task_pid(task), SIGCONT, 1);
    return -EBUSY;
}

static bool user_hook_range(struct mm_struct *mm, uint64_t address, size_t size, unsigned long required)
{
    if (!address || address + size < address) return false;
    mmap_read_lock(mm);
    struct vm_area_struct *vma = find_vma(mm, address);
    bool valid = vma && vma->vm_start <= address && address + size <= vma->vm_end && (vma->vm_flags & required) == required && !(vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP));
    mmap_read_unlock(mm);
    return valid;
}

__attribute__((no_sanitize("cfi", "kcfi"))) static int user_hook_file_read(struct file *file, uint64_t offset, void *buffer, size_t size)
{
    loff_t length = i_size_read(file_inode(file));
    if (length < 0 || offset > (uint64_t)length || size > (uint64_t)length - offset) return -ENOEXEC;
    loff_t position = offset;
    // 仅读取期间使用文件打开者的凭据，随后恢复工作线程凭据。
    const struct cred *saved = user_hook_override_creds(file->f_cred);
    ssize_t copied = user_hook_kernel_read(file, buffer, size, &position);
    user_hook_revert_creds(saved);
    if (copied < 0) ls_log_always_tag("user_hook", "phase=elf_read file=%pd offset=0x%llx size=%zu status=%zd\n", file->f_path.dentry, offset, size, copied);
    return copied < 0 ? copied : copied == size ? 0 : -EIO;
}

// 根据 ELF 实际加载偏移解析动态函数符号。
static int user_hook_elf_symbols(struct file *file, uint64_t base, const char *const *names, uint64_t *addresses, size_t count)
{
    Elf64_Ehdr header;
    int status = user_hook_file_read(file, 0, &header, sizeof(header));
    if (status) return status;
    if (__builtin_memcmp(header.e_ident, ELFMAG, SELFMAG) || header.e_ident[EI_CLASS] != ELFCLASS64 || header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_machine != EM_AARCH64 || header.e_type != ET_DYN || header.e_shentsize != sizeof(Elf64_Shdr) || !header.e_shnum || header.e_shnum > 4096 || header.e_phentsize != sizeof(Elf64_Phdr) || !header.e_phnum || header.e_phnum > 256) return -ENOEXEC;
    bool load_found = false;
    for (size_t index = 0; index < header.e_phnum; index++)
    {
        Elf64_Phdr segment;
        if (header.e_phoff > U64_MAX - index * sizeof(segment)) return -ENOEXEC;
        status = user_hook_file_read(file, header.e_phoff + index * sizeof(segment), &segment, sizeof(segment));
        if (status) return status;
        if (segment.p_type != PT_LOAD || segment.p_offset) continue;
        if (segment.p_vaddr > base) return -ENOEXEC;
        base -= segment.p_vaddr;
        load_found = true;
        break;
    }
    if (!load_found) return -ENOEXEC;
    size_t table_size = header.e_shnum * sizeof(Elf64_Shdr);
    Elf64_Shdr *sections = kvmalloc(table_size, GFP_KERNEL);
    if (!sections) return -ENOMEM;
    status = user_hook_file_read(file, header.e_shoff, sections, table_size);
    if (status) goto done;
    status = -ENOENT;
    for (size_t index = 0; index < header.e_shnum; index++)
    {
        const Elf64_Shdr *section = &sections[index];
        if (section->sh_type != SHT_DYNSYM) continue;
        if (section->sh_entsize != sizeof(Elf64_Sym) || section->sh_size % sizeof(Elf64_Sym) || section->sh_size > 16 * 1024 * 1024 || section->sh_link >= header.e_shnum)
        {
            status = -ENOEXEC;
            break;
        }
        const Elf64_Shdr *strings_section = &sections[section->sh_link];
        if (strings_section->sh_type != SHT_STRTAB || !strings_section->sh_size || strings_section->sh_size > 16 * 1024 * 1024)
        {
            status = -ENOEXEC;
            break;
        }
        Elf64_Sym *symbols = kvmalloc(section->sh_size, GFP_KERNEL);
        char *strings = kvmalloc(strings_section->sh_size, GFP_KERNEL);
        if (!symbols || !strings) status = -ENOMEM;
        else
        {
            status = user_hook_file_read(file, section->sh_offset, symbols, section->sh_size);
            if (!status) status = user_hook_file_read(file, strings_section->sh_offset, strings, strings_section->sh_size);
            if (!status)
            {
                for (size_t symbol_index = 0; symbol_index < section->sh_size / sizeof(*symbols); symbol_index++)
                {
                    const Elf64_Sym *symbol = &symbols[symbol_index];
                    if (symbol->st_shndx == SHN_UNDEF || ELF64_ST_TYPE(symbol->st_info) != STT_FUNC || symbol->st_name >= strings_section->sh_size || symbol->st_value > U64_MAX - base) continue;
                    const char *name = strings + symbol->st_name;
                    if (!__builtin_memchr(name, 0, strings_section->sh_size - symbol->st_name)) continue;
                    for (size_t wanted = 0; wanted < count; wanted++)
                        if (!__builtin_strcmp(name, names[wanted])) addresses[wanted] = base + symbol->st_value;
                }
                for (size_t wanted = 0; wanted < count; wanted++)
                    if (!addresses[wanted]) status = -ENOENT;
            }
        }
        kvfree(strings);
        kvfree(symbols);
        break;
    }
done:
    kvfree(sections);
    return status;
}

static int user_hook_library_symbols(struct mm_struct *mm, const char *library, const char *const *names, uint64_t *addresses, size_t count)
{
    struct file *file = NULL;
    uint64_t base = 0;
    mmap_read_lock(mm);
    struct vm_area_struct *vma;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
    VMA_ITERATOR(iterator, mm, 0);
    for_each_vma(iterator, vma)
#else
    for (vma = mm->mmap; vma; vma = vma->vm_next)
#endif
    {
        if (!vma->vm_file || vma->vm_pgoff || !(vma->vm_flags & VM_READ)) continue;
        if (__builtin_strcmp(vma->vm_file->f_path.dentry->d_name.name, library)) continue;
        if (file)
        {
            fput(file);
            file = NULL;
            break;
        }
        file = get_file(vma->vm_file);
        base = vma->vm_start;
    }
    mmap_read_unlock(mm);
    if (!file) return -ENOENT;
    int status = user_hook_elf_symbols(file, base, names, addresses, count);
    fput(file);
    if (!status)
        for (size_t index = 0; index < count; index++)
            if (!user_hook_range(mm, addresses[index], sizeof(uint32_t), VM_EXEC)) return -ENOEXEC;
    return status;
}

// 匹配完整可执行文件名，不使用截断的 comm；同名多进程时拒绝绑定。
static struct task_struct *user_hook_find_task(const char *process_name)
{
    if (!process_name || !*process_name) return ERR_PTR(-EINVAL);
    struct task_struct *found = NULL;
    struct task_struct *task;
    rcu_read_lock();
    for_each_process(task)
    {
        task_lock(task);
        struct file *executable = task->mm ? rcu_dereference(task->mm->exe_file) : NULL;
        bool matches = executable && !__builtin_strcmp(executable->f_path.dentry->d_name.name, process_name);
        if (matches) get_task_struct(task);
        task_unlock(task);
        if (!matches) continue;
        if (found)
        {
            put_task_struct(task);
            put_task_struct(found);
            found = ERR_PTR(-EEXIST);
            break;
        }
        found = task;
    }
    rcu_read_unlock();
    return found ? found : ERR_PTR(-ESRCH);
}

static void user_hook_reset(struct user_hook_entry *entry)
{
    if (entry->mm) mmput(entry->mm);
    if (entry->target_mm) mmput(entry->target_mm);
    if (entry->task) put_task_struct(entry->task);
    *entry = (struct user_hook_entry){
        .process_name = entry->process_name,
        .library_name = entry->library_name,
        .target_sym = entry->target_sym,
        .work_fn = entry->work_fn,
    };
}

// 同批 hook 共用进程和镜像；全部解析成功后才保存绑定引用。
static int user_hook_bind(struct user_hook_entry *entries, size_t count)
{
    if (!entries || !count || count > 50) return -EINVAL;
    for (size_t index = 0; index < count; index++)
    {
        struct user_hook_entry *entry = &entries[index];
        if (!entry->process_name || !*entry->process_name || !entry->library_name || !*entry->library_name || !entry->target_sym || !*entry->target_sym || !entry->work_fn || !entry->work_fn->payload) return -EINVAL;
        if (__builtin_strcmp(entry->process_name, entries[0].process_name)) return -EXDEV;
        if (entry->work_fn->payload != entries[0].work_fn->payload) return -EXDEV;
        if (entry->installed || entry->mm) return -EBUSY;
    }
    struct task_struct *task = entries[0].task;
    if (task) get_task_struct(task);
    else task = user_hook_find_task(entries[0].process_name);
    if (IS_ERR(task)) return PTR_ERR(task);
    struct mm_struct *mm = get_task_mm(task);
    int status = mm ? 0 : -ESRCH;
    uint64_t addresses[50] = {0};
    for (size_t index = 0; !status && index < count; index++)
    {
        struct user_hook_entry *entry = &entries[index];
        if ((entry->task && entry->task != task) || (entry->target_mm && entry->target_mm != mm))
        {
            status = -ESTALE;
            break;
        }
        status = user_hook_library_symbols(mm, entry->library_name, &entry->target_sym, &addresses[index], 1);
    }
    if (!status)
    {
        for (size_t index = 0; index < count; index++)
        {
            struct user_hook_entry *entry = &entries[index];
            if (!entry->task)
            {
                get_task_struct(task);
                entry->task = task;
            }
            if (!entry->target_mm)
            {
                mmget(mm);
                entry->target_mm = mm;
            }
            entry->target_addr = addresses[index];
        }
    }
    if (mm) mmput(mm);
    put_task_struct(task);
    return status;
}

__attribute__((no_sanitize("cfi", "kcfi"))) static int user_hook_copy(struct mm_struct *mm, uint64_t address, void *buffer, size_t size, bool write)
{
    int copied = user_hook_access_vm(mm, address, buffer, size, write ? FOLL_FORCE | FOLL_WRITE : FOLL_FORCE);
    return copied == size ? 0 : -EFAULT;
}

static int user_hook_protect_rwx(struct mm_struct *mm, unsigned long address, size_t size)
{
    if (!size || !IS_ALIGNED(address, PAGE_SIZE) || !IS_ALIGNED(size, PAGE_SIZE) || size > ULONG_MAX - address) return -EINVAL;
    int status = 0;
    mmap_write_lock(mm);
    for (unsigned long page_address_value = address; page_address_value < address + size; page_address_value += PAGE_SIZE)
    {
        status = -EFAULT;
        struct vm_area_struct *vma = find_vma(mm, page_address_value);
        if (!vma || page_address_value < vma->vm_start || (vma->vm_flags & (VM_READ | VM_WRITE)) != (VM_READ | VM_WRITE) || (vma->vm_flags & (VM_SHARED | VM_IO | VM_PFNMAP))) break;
        pgd_t *pgd = pgd_offset(mm, page_address_value);
        if (pgd_none(*pgd) || pgd_bad(*pgd)) break;
        p4d_t *p4d = p4d_offset(pgd, page_address_value);
        if (p4d_none(*p4d) || p4d_bad(*p4d)) break;
        pud_t *pud = pud_offset(p4d, page_address_value);
        if (pud_none(*pud) || pud_bad(*pud) || pud_sect(*pud)) break;
        pmd_t *pmd = pmd_offset(pud, page_address_value);
        if (pmd_none(*pmd) || pmd_bad(*pmd) || pmd_sect(*pmd)) break;
        spinlock_t *ptl = pte_lockptr(mm, pmd);
        spin_lock(ptl);
        pte_t *ptep = pte_offset_kernel(pmd, page_address_value);
        pte_t pte = READ_ONCE(*ptep);
        if (!pte_valid(pte) || !pte_write(pte) || pte_special(pte) || !(pte_val(pte) & PTE_USER) || (pte_val(pte) & PTE_CONT))
        {
            spin_unlock(ptl);
            break;
        }
        status = arm64_sync_insn_fast(page_address(pte_page(pte)), page_address_value, PAGE_SIZE);
        if (!status)
        {
            pteval_t value = (pte_val(pte) | PTE_WRITE | PTE_AF | PTE_DIRTY | PTE_PXN) & ~(PTE_UXN | PTE_RDONLY);
            set_pte(ptep, __pte(value));
            flush_tlb_addr_all_asid_all_cpus(page_address_value);
        }
        spin_unlock(ptl);
        if (status) break;
    }
    mmap_write_unlock(mm);
    return status;
}

static uint32_t *user_hook_state_word(const struct user_hook_session *session, size_t offset)
{
    return (void *)((char *)session->state + offset);
}

// 校验镜像边界、共享状态页对齐、回调别名及各字段偏移。
static int user_hook_validate_payload(struct user_hook_session *session)
{
    const struct user_hook_payload *payload = session->payload;
    uint64_t length = (uint64_t)payload->end - (uint64_t)payload->begin;
    if (!payload->begin || length < sizeof(struct user_hook_image) || length > USER_HOOK_MAX_IMAGE_BYTES || !payload->callback_count || payload->callback_count > 50 || !payload->state_size || payload->state_size > PAGE_SIZE || payload->original_offset > payload->state_size || payload->callback_count * sizeof(uint64_t) > payload->state_size - payload->original_offset || (payload->original_offset & 7) || payload->import_count > 64 || (payload->import_count && !payload->imports)) return -ENOEXEC;
    const struct user_hook_image *image = (const void *)payload->begin;
    if (image->magic != payload->magic || image->size != length || image->state_offset < sizeof(*image) + payload->callback_count * sizeof(uint64_t) || image->state_offset > length || payload->state_size > length - image->state_offset || (image->state_offset & ~PAGE_MASK)) return -ENOEXEC;
    const size_t words[] = {payload->accepting_offset, payload->inflight_offset, payload->resources_offset};
    for (size_t index = 0; index < ARRAY_SIZE(words); index++)
        if ((words[index] & 3) || words[index] > payload->state_size || sizeof(uint32_t) > payload->state_size - words[index]) return -ENOEXEC;
    for (size_t index = 0; index < session->count; index++)
    {
        const struct user_hook_callback *callback = session->entries[index].work_fn;
        if (callback->slot >= payload->callback_count || callback->payload != payload) return -ENOEXEC;
        uint64_t offset = (uint64_t)callback->code - (uint64_t)payload->begin;
        if (offset < sizeof(*image) + payload->callback_count * sizeof(uint64_t) || offset >= image->state_offset || (offset & 3) || offset != image->callback_offsets[callback->slot]) return -ENOEXEC;
        for (size_t previous = 0; previous < index; previous++)
            if (session->entries[previous].work_fn->slot == callback->slot) return -EINVAL;
    }
    for (size_t index = 0; index < payload->import_count; index++)
    {
        const struct user_hook_import *import = &payload->imports[index];
        if (!import->library || !*import->library || !import->symbol || !*import->symbol || (import->state_offset & 7) || import->state_offset > payload->state_size || sizeof(uint64_t) > payload->state_size - import->state_offset) return -ENOEXEC;
    }
    return 0;
}

/*
即使已切换到 HAL 的地址空间和凭据，SELinux 仍会检查 HAL 所属域是否有 execmem 权限。
当前传感器 HAL 策略拒绝匿名可执行映射；若直接申请，需添加 SELinux 规则：
allow hal_sensors_default hal_sensors_default:process execmem;
因此先申请 RW 映射，写入后直接将代码页 PTE 改为 RWX，状态页保持 RW。
*/
__attribute__((no_sanitize("cfi", "kcfi"))) static int user_hook_map_payload(struct user_hook_session *session)
{
    int status = user_hook_validate_payload(session);
    if (status) return status;
    const struct user_hook_payload *payload = session->payload;
    const struct user_hook_image *image = (const void *)payload->begin;
    struct mm_struct *mm = session->entries[0].target_mm;
    uint64_t imports[64] = {0};
    for (size_t index = 0; index < payload->import_count; index++)
    {
        const struct user_hook_import *import = &payload->imports[index];
        status = user_hook_library_symbols(mm, import->library, &import->symbol, &imports[index], 1);
        if (status) return status;
    }
    unsigned long size = PAGE_ALIGN(image->size);
    user_hook_use_mm(mm);
    unsigned long address = user_hook_mmap(NULL, 0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    status = IS_ERR_VALUE(address) ? (long)address : 0;
    if (status)
    {
        ls_log_always_tag("user_hook", "tgid=%d phase=payload_mmap size=%lu status=%d\n", task_tgid_nr(session->entries[0].task), size, status);
        goto done;
    }
    unsigned long state_address = address + image->state_offset;
    unsigned long data = user_hook_mmap(NULL, state_address, size - image->state_offset, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0);
    status = IS_ERR_VALUE(data) ? (long)data : data == state_address ? 0 : -EFAULT;
    if (status) ls_log_always_tag("user_hook", "tgid=%d phase=state_mmap address=0x%lx size=%llu status=%d\n", task_tgid_nr(session->entries[0].task), state_address, size - image->state_offset, status);
    if (!status) status = user_hook_copy(mm, address, (void *)payload->begin, image->size, true);
    if (!status)
    {
        status = user_hook_protect_rwx(mm, address, image->state_offset);
        if (status) ls_log_always_tag("user_hook", "tgid=%d phase=payload_pte_rwx address=0x%lx size=%llu status=%d\n", task_tgid_nr(session->entries[0].task), address, image->state_offset, status);
    }
    if (!status)
    {
        int locked = 1;
        mmap_read_lock(mm);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
        long pinned = get_user_pages_remote(mm, state_address, 1, FOLL_WRITE, &session->state_page, &locked);
#else
        long pinned = get_user_pages_remote(mm, state_address, 1, FOLL_WRITE, &session->state_page, NULL, &locked);
#endif
        if (locked) mmap_read_unlock(mm);
        if (pinned != 1)
        {
            status = pinned < 0 ? pinned : -EFAULT;
            ls_log_always_tag("user_hook", "tgid=%d phase=state_pin address=0x%lx status=%d\n", task_tgid_nr(session->entries[0].task), state_address, status);
        }
    }
    if (status) user_hook_munmap(address, size);
    else
    {
        session->image_address = address;
        session->image_size = size;
        session->state = page_address(session->state_page);
        for (size_t index = 0; index < payload->import_count; index++) __builtin_memcpy((char *)session->state + payload->imports[index].state_offset, &imports[index], sizeof(imports[index]));
        __atomic_store_n(user_hook_state_word(session, payload->accepting_offset), 1, __ATOMIC_RELEASE);
        for (size_t index = 0; index < session->count; index++)
        {
            struct user_hook_entry *entry = &session->entries[index];
            entry->work_addr = address + (uint64_t)entry->work_fn->code - (uint64_t)payload->begin;
            entry->original_pointer_addr = state_address + payload->original_offset + entry->work_fn->slot * sizeof(uint64_t);
        }
    }
done:
    user_hook_unuse_mm(mm);
    return status;
}

// 重编码支持的 PC 相对指令，使其能在跳板地址正确重放。
static int user_hook_relocate(uint64_t source_addr, uint64_t replay_addr, uint32_t *insts, size_t count)
{
    if (!insts || !count || count > USER_HOOK_STUB_WORDS) return -EINVAL;

    for (size_t index = 0; index < count; index++)
    {
        struct arm64_decoded_instruction decoded;
        if (arm64_decode_instruction(insts[index], &decoded) != ARM64_DECODE_OK) return -EOPNOTSUPP;

        uint64_t source_pc = source_addr + index * sizeof(uint32_t);
        uint64_t replay_pc = replay_addr + index * sizeof(uint32_t);
        int status = 0;
        switch (decoded.instruction_class)
        {
        case ARM64_INSTRUCTION_CLASS_DATA_PROCESSING_IMMEDIATE:
        {
            if (decoded.instruction != ARM64_INST_ADR && decoded.instruction != ARM64_INST_ADRP) continue;
            bool page_relative = decoded.instruction == ARM64_INST_ADRP;
            uint64_t target = (page_relative ? source_pc & ~0xFFFULL : source_pc) + decoded.offset;
            status = page_relative ? arm64_encode_adrp(decoded.rd, replay_pc, target, &insts[index]) : arm64_encode_adr(decoded.rd, replay_pc, target, &insts[index]);
            break;
        }
        case ARM64_INSTRUCTION_CLASS_BRANCH_EXCEPTION_SYSTEM:
        {
            uint64_t target = source_pc + decoded.offset;
            uint64_t target_offset = target - source_addr;
            if (target_offset < count * sizeof(uint32_t)) target = replay_addr + target_offset;
            switch (decoded.instruction)
            {
            case ARM64_INST_B:
                status = arm64_encode_b(replay_pc, target, &insts[index]);
                break;
            case ARM64_INST_BL:
                status = arm64_encode_bl(replay_pc, target, &insts[index]);
                break;
            case ARM64_INST_B_COND:
                status = arm64_encode_b_cond(replay_pc, target, decoded.condition, &insts[index]);
                break;
            case ARM64_INST_CBZ:
                status = arm64_encode_cbz(replay_pc, target, decoded.operand_width == 64, decoded.rt, &insts[index]);
                break;
            case ARM64_INST_CBNZ:
                status = arm64_encode_cbnz(replay_pc, target, decoded.operand_width == 64, decoded.rt, &insts[index]);
                break;
            case ARM64_INST_TBZ:
                status = arm64_encode_tbz(replay_pc, target, decoded.immediate, decoded.rt, &insts[index]);
                break;
            case ARM64_INST_TBNZ:
                status = arm64_encode_tbnz(replay_pc, target, decoded.immediate, decoded.rt, &insts[index]);
                break;
            case ARM64_INST_BRK:
                return -EOPNOTSUPP;
            default:
                continue;
            }
            break;
        }
        case ARM64_INSTRUCTION_CLASS_LOAD_STORE:
        {
            enum arm64_encode_load_store_kind kind = ARM64_ENCODE_LS_GPR32;
            uint32_t access_bytes = decoded.operand_width / 8;
            switch (decoded.instruction)
            {
            case ARM64_INST_LDR_GPR_LITERAL:
                kind = decoded.operand_width == 64 ? ARM64_ENCODE_LS_GPR64 : ARM64_ENCODE_LS_GPR32;
                break;
            case ARM64_INST_LDRSW_LITERAL:
                kind = ARM64_ENCODE_LS_LDRSW;
                access_bytes = sizeof(uint32_t);
                break;
            case ARM64_INST_LDR_FP_SIMD_LITERAL:
                kind = decoded.operand_width == 128 ? ARM64_ENCODE_LS_SIMD128 : decoded.operand_width == 64 ? ARM64_ENCODE_LS_FP64 : ARM64_ENCODE_LS_FP32;
                break;
            case ARM64_INST_PRFM_LITERAL:
                access_bytes = 0;
                break;
            default:
                continue;
            }
            uint64_t target = source_pc + decoded.offset;
            if (access_bytes && (target - source_addr < count * sizeof(uint32_t) || source_addr - target < access_bytes)) return -EOPNOTSUPP;
            status = decoded.instruction == ARM64_INST_PRFM_LITERAL ? arm64_encode_prfm_literal(decoded.immediate, replay_pc, target, &insts[index]) : arm64_encode_ldr_literal(kind, decoded.rt, replay_pc, target, &insts[index]);
            break;
        }
        default:
            continue;
        }
        if (status) return status;
    }
    return 0;
}

// 在入口附近分配跳板，满足重定位指令和跳回分支的距离限制。
__attribute__((no_sanitize("cfi", "kcfi"))) static int user_hook_prepare(struct mm_struct *mm, struct user_hook_entry *entry)
{
    if (entry->installed || entry->mm || (entry->target_addr & 3) || (entry->work_addr & 3)) return -EINVAL;
    if (!user_hook_range(mm, entry->target_addr, USER_HOOK_STUB_BYTES, VM_EXEC) || !user_hook_range(mm, entry->work_addr, sizeof(uint32_t), VM_READ | VM_WRITE) || !user_hook_range(mm, entry->original_pointer_addr, sizeof(uint64_t), VM_WRITE)) return -EFAULT;

    int status = user_hook_copy(mm, entry->target_addr, entry->saved_inst, sizeof(entry->saved_inst), false);
    if (status) return status;
    status = arm64_emit_bti_abs_jump(entry->work_addr, 16, entry->patched_inst, USER_HOOK_STUB_WORDS);
    if (status) return status;

    user_hook_use_mm(mm);
    unsigned long address = 0;
    unsigned long source_page = entry->target_addr & PAGE_MASK;
    status = -ERANGE;
    for (unsigned long distance = PAGE_SIZE; distance < USER_HOOK_MAX_DISTANCE; distance += PAGE_SIZE)
    {
        for (unsigned int direction = 0; direction < 2; direction++)
        {
            if (direction && source_page <= distance) continue;
            unsigned long candidate = direction ? source_page - distance : source_page + distance;
            if (candidate < PAGE_SIZE || candidate >= TASK_SIZE - PAGE_SIZE) continue;
            mmap_read_lock(mm);
            struct vm_area_struct *vma = find_vma(mm, candidate);
            bool available = !vma || candidate + PAGE_SIZE <= vma->vm_start;
            mmap_read_unlock(mm);
            if (!available) continue;

            uint32_t trampoline[USER_HOOK_TRAMP_WORDS];
            status = arm64_encode_bti_jc(&trampoline[0]);
            if (!status)
            {
                __builtin_memcpy(&trampoline[1], entry->saved_inst, sizeof(entry->saved_inst));
                status = user_hook_relocate(entry->target_addr, candidate + sizeof(uint32_t), &trampoline[1], USER_HOOK_STUB_WORDS);
            }
            if (!status) status = arm64_encode_b(candidate + (USER_HOOK_TRAMP_WORDS - 1) * sizeof(uint32_t), entry->target_addr + USER_HOOK_STUB_BYTES, &trampoline[USER_HOOK_TRAMP_WORDS - 1]);
            if (status == -ERANGE) continue;
            if (status) goto out_mm;

            // 跳板同样先申请 RW，写入后直接改 PTE 为 RWX，原因见 user_hook_map_payload 的 execmem 说明。
            address = user_hook_mmap(NULL, candidate, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0);
            if (IS_ERR_VALUE(address))
            {
                status = (long)address;
                address = 0;
                if (status == -EEXIST) continue;
                ls_log_always_tag("user_hook", "tgid=%d phase=trampoline_mmap symbol=%s address=0x%lx status=%d\n", task_tgid_nr(entry->task), entry->target_sym, candidate, status);
                goto out_mm;
            }
            if (address != candidate)
            {
                user_hook_munmap(address, PAGE_SIZE);
                address = 0;
                status = -EOPNOTSUPP;
                goto out_mm;
            }
            status = user_hook_copy(mm, address, trampoline, sizeof(trampoline), true);
            if (!status)
            {
                status = user_hook_protect_rwx(mm, address, PAGE_SIZE);
                if (status) ls_log_always_tag("user_hook", "tgid=%d phase=trampoline_pte_rwx symbol=%s address=0x%lx status=%d\n", task_tgid_nr(entry->task), entry->target_sym, address, status);
            }
            if (status)
            {
                user_hook_munmap(address, PAGE_SIZE);
                address = 0;
            }
            goto out_mm;
        }
    }
    if (!address && !status) status = -ERANGE;
out_mm:
    user_hook_unuse_mm(mm);
    if (status) return status;
    entry->trampoline = address;
    entry->mm = mm;
    mmget(mm);
    return 0;
}

__attribute__((no_sanitize("cfi", "kcfi"))) static int user_hook_restore(struct user_hook_entry *entry)
{
    if (!entry->installed) return 0;
    uint32_t current_inst[USER_HOOK_STUB_WORDS];
    int status = user_hook_copy(entry->mm, entry->target_addr, current_inst, sizeof(current_inst), false);
    if (status) return status;
    // 入口已被其他代码修改时拒绝恢复，避免覆盖他人的补丁。
    if (__builtin_memcmp(current_inst, entry->patched_inst, sizeof(current_inst))) return -ESTALE;
    status = user_hook_copy(entry->mm, entry->target_addr, entry->saved_inst, sizeof(entry->saved_inst), true);
    if (!status) entry->installed = false;
    return status;
}

// 先准备全部跳板，再修改入口；失败时逆序恢复。
static int user_hook_apply_entries(struct user_hook_entry *entries, size_t count, bool install)
{
    struct task_struct *task = entries[0].task;
    struct mm_struct *mm = get_task_mm(task);
    int status = mm ? 0 : -ESRCH;
    for (size_t index = 0; !status && index < count; index++)
        if (entries[index].task != task || entries[index].target_mm != mm) status = -ESTALE;
    if (!status && !user_hook_group_stopped(task, entries, count)) status = -EBUSY;
    if (status) goto done;

    if (install)
    {
        for (size_t index = 0; index < count; index++)
        {
            if (entries[index].installed || entries[index].mm)
            {
                status = -EBUSY;
                goto done;
            }
        }
        for (size_t index = 0; index < count; index++)
        {
            status = user_hook_prepare(mm, &entries[index]);
            if (status) break;
        }
        if (!status)
        {
            for (size_t index = 0; index < count; index++)
            {
                struct user_hook_entry *entry = &entries[index];
                status = user_hook_copy(mm, entry->original_pointer_addr, &entry->trampoline, sizeof(entry->trampoline), true);
                if (status) break;
                entry->installed = true;
                status = user_hook_copy(mm, entry->target_addr, entry->patched_inst, sizeof(entry->patched_inst), true);
                if (status)
                {
                    int restored = user_hook_copy(mm, entry->target_addr, entry->saved_inst, sizeof(entry->saved_inst), true);
                    if (!restored) entry->installed = false;
                    break;
                }
            }
        }
        if (!status) goto done;
    }

    for (size_t index = count; index > 0; index--)
    {
        struct user_hook_entry *entry = &entries[index - 1];
        if (!entry->mm) continue;
        if (entry->mm != mm)
        {
            if (!status) status = -ESTALE;
            continue;
        }
        int restored = user_hook_restore(entry);
        if (restored)
        {
            if (!status) status = restored;
            continue;
        }
        mmput(entry->mm);
        entry->mm = NULL;
    }
done:
    if (mm) mmput(mm);
    return status;
}

static struct user_hook_session *user_hook_find_session(struct user_hook_entry *entries)
{
    struct user_hook_session *session;
    list_for_each_entry(session, &user_hook_sessions, node) if (session->entries == entries) return session;
    return NULL;
}

static bool user_hook_session_ready(const struct user_hook_session *session)
{
    if (!session->state || !user_hook_same_mm(&session->entries[0])) return false;
    for (size_t index = 0; index < session->count; index++)
        if (!session->entries[index].installed) return false;
    return true;
}

// 恢复入口前，在途回调和业务资源都必须排空。
static bool user_hook_session_busy(const struct user_hook_session *session)
{
    return session->state && (__atomic_load_n(user_hook_state_word(session, session->payload->inflight_offset), __ATOMIC_ACQUIRE) || __atomic_load_n(user_hook_state_word(session, session->payload->resources_offset), __ATOMIC_ACQUIRE));
}

// 释放内核引用；已发布的远端代码保留映射，避免在途返回地址失效。
static void user_hook_forget_session(struct user_hook_session *session)
{
    if (session->state_page) put_page(session->state_page);
    for (size_t index = 0; index < session->count; index++) user_hook_reset(&session->entries[index]);
    bool module_held = session->module_held;
    list_del(&session->node);
    kfree(session);
    if (module_held) module_put(THIS_MODULE);
}

// 安装失败且无条目保留补丁状态时，回收远端映射。
__attribute__((no_sanitize("cfi", "kcfi"))) static void user_hook_discard_unpublished(struct user_hook_session *session)
{
    struct mm_struct *mm = session->entries[0].target_mm;
    if (!mm) return;
    user_hook_use_mm(mm);
    for (size_t index = 0; index < session->count; index++)
    {
        if (!session->entries[index].trampoline) continue;
        user_hook_munmap(session->entries[index].trampoline, PAGE_SIZE);
        session->entries[index].trampoline = 0;
    }
    if (session->image_address) user_hook_munmap(session->image_address, session->image_size);
    user_hook_unuse_mm(mm);
}

// 依次解析、绑定、暂停、映射和安装；成功暂停后必须恢复运行。
__attribute__((no_sanitize("cfi", "kcfi"))) static int user_hook_install_session(struct user_hook_session *session)
{
    int status = user_hook_resolve();
    if (!status) status = user_hook_bind(session->entries, session->count);
    if (status) return status;
    session->payload = session->entries[0].work_fn->payload;
    status = user_hook_validate_payload(session);
    if (status) return status;
    status = user_hook_pause(session->entries, session->count);
    if (status) return status;
    // use_mm 只切换地址空间；映射权限检查还需使用目标进程凭据。
    // 切换凭据不会授予目标域 execmem；匿名可执行映射仍受 SELinux 策略限制，因此后续采用 RW 映射再直接改 PTE。
    const struct cred *target_cred = user_hook_get_task_cred(session->entries[0].task);
    const struct cred *saved_cred = user_hook_override_creds(target_cred);
    status = user_hook_map_payload(session);
    if (!status && session->payload->reset_state) session->payload->reset_state(session->state);
    if (!status) status = user_hook_apply_entries(session->entries, session->count, true);
    if (status)
    {
        bool retained = false;
        for (size_t index = 0; index < session->count; index++) retained |= session->entries[index].mm != NULL;
        if (!retained) user_hook_discard_unpublished(session);
        if (session->state) __atomic_store_n(user_hook_state_word(session, session->payload->accepting_offset), 0, __ATOMIC_RELEASE);
    }
    // 成功或失败都先恢复工作线程凭据、释放引用，再恢复目标运行；此区间不可直接 return。
    user_hook_revert_creds(saved_cred);
    user_hook_put_cred(target_cred);
    int resumed = user_hook_kill_pid(task_pid(session->entries[0].task), SIGCONT, 1);
    return status ? status : resumed;
}

// 停止接纳新资源，暂停后再次检查排空状态，再恢复入口。
static int user_hook_remove_session(struct user_hook_session *session)
{
    session->stopping = true;
    if (session->state) __atomic_store_n(user_hook_state_word(session, session->payload->accepting_offset), 0, __ATOMIC_RELEASE);
    if (!user_hook_same_mm(&session->entries[0])) return 0;
    if (user_hook_session_busy(session)) return -EBUSY;
    int status = user_hook_pause(session->entries, session->count);
    if (status) return status;
    if (user_hook_session_busy(session)) status = -EBUSY;
    else status = user_hook_apply_entries(session->entries, session->count, false);
    int resumed = user_hook_kill_pid(task_pid(session->entries[0].task), SIGCONT, 1);
    return status ? status : resumed;
}

// 工作队列重试延迟卸载；会话持有模块引用，防止清理代码提前消失。
static void user_hook_cleanup(struct work_struct *work)
{
    mutex_lock(&user_hook_lock);
    struct user_hook_session *session, *next;
    bool retry = false;
    list_for_each_entry_safe(session, next, &user_hook_sessions, node)
    {
        if (!session->stopping) continue;
        int status = user_hook_remove_session(session);
        if (!status) user_hook_forget_session(session);
        else
        {
            retry = true;
            if (status != -EBUSY) ls_log_always_tag("user_hook", "phase=cleanup status=%d\n", status);
        }
    }
    if (retry) schedule_delayed_work(to_delayed_work(work), msecs_to_jiffies(100));
    mutex_unlock(&user_hook_lock);
}

static DECLARE_DELAYED_WORK(user_hook_cleanup_work, user_hook_cleanup);

// 仅执行安装/卸载的短生命周期内核线程，不负责用户数据转发。
static int user_hook_worker(void *data)
{
    struct user_hook_request *request = data;
    struct user_hook_session *session = request->session;
    int status = request->install ? user_hook_install_session(session) : user_hook_remove_session(session);
    if (request->install && status)
    {
        bool retained = false;
        for (size_t index = 0; index < session->count; index++) retained |= session->entries[index].mm != NULL;
        if (!retained) user_hook_forget_session(session);
        else
        {
            session->stopping = true;
            schedule_delayed_work(&user_hook_cleanup_work, 0);
        }
    }
    else if (!request->install)
    {
        if (!status) user_hook_forget_session(session);
        else schedule_delayed_work(&user_hook_cleanup_work, msecs_to_jiffies(100));
    }
    request->status = status;
    complete(&request->done);
    return 0;
}

// 串行化生命周期操作并等待工作线程；资源未排空时延迟完成卸载。
static int user_inline_hook_apply(struct user_hook_entry *entries, size_t count, bool install)
{
    if (!entries || !count || count > 50 || in_atomic()) return -EINVAL;
    mutex_lock(&user_hook_lock);
    int status = 0;
    struct user_hook_session *session = user_hook_find_session(entries);
    if (session && session->count != count)
    {
        status = -EINVAL;
        goto done;
    }
    if (session && !user_hook_same_mm(&entries[0]))
    {
        user_hook_forget_session(session);
        session = NULL;
    }
    if (install && session)
    {
        if (!user_hook_session_ready(session)) status = -EBUSY;
        else
        {
            session->stopping = false;
            if (session->payload->reset_state) session->payload->reset_state(session->state);
            __atomic_store_n(user_hook_state_word(session, session->payload->accepting_offset), 1, __ATOMIC_RELEASE);
        }
        goto done;
    }
    if (!install && !session) goto done;
    if (!session)
    {
        session = kzalloc(sizeof(*session), GFP_KERNEL);
        if (!session)
        {
            status = -ENOMEM;
            goto done;
        }
        session->entries = entries;
        session->count = count;
        __module_get(THIS_MODULE);
        session->module_held = true;
        list_add_tail(&session->node, &user_hook_sessions);
    }
    if (!install)
    {
        session->stopping = true;
        if (session->state && session->payload->reset_state) session->payload->reset_state(session->state);
        if (session->state) __atomic_store_n(user_hook_state_word(session, session->payload->accepting_offset), 0, __ATOMIC_RELEASE);
    }
    struct user_hook_request request = {.session = session, .install = install};
    init_completion(&request.done);
    struct task_struct *worker = kthread_run(user_hook_worker, &request, "ls_user_hook");
    if (IS_ERR(worker))
    {
        status = PTR_ERR(worker);
        if (install) user_hook_forget_session(session);
        else schedule_delayed_work(&user_hook_cleanup_work, msecs_to_jiffies(100));
    }
    else
    {
        wait_for_completion(&request.done);
        status = request.status;
    }
done:
    if (status && (install || status != -EBUSY)) ls_log_always_tag("user_hook", "install=%d status=%d\n", install, status);
    mutex_unlock(&user_hook_lock);
    return status;
}

// 持会话锁执行内核侧共享状态更新，不创建线程。
static int user_inline_hook_update(struct user_hook_entry *entries, void (*update)(void *, const void *), const void *data)
{
    if (!entries || !update || in_atomic()) return -EINVAL;
    mutex_lock(&user_hook_lock);
    struct user_hook_session *session = user_hook_find_session(entries);
    int status = session && !session->stopping && user_hook_session_ready(session) ? 0 : -ENODEV;
    if (!status) update(session->state, data);
    mutex_unlock(&user_hook_lock);
    return status;
}

// 关联镜像回调别名与原函数槽位，仅声明元数据，不调用用户代码。
#define USER_HOOK_CALLBACK(fn, image, index)             \
    static const struct user_hook_callback fn##_hook = { \
        .payload = &(image),                             \
        .code = fn##_code,                               \
        .slot = (index),                                 \
    }

#define USER_HOOK_ENTRY(process, library, sym, fn) \
    {                                              \
        .process_name = (process),                 \
        .library_name = (library),                 \
        .target_sym = (sym),                       \
        .work_fn = &fn##_hook,                     \
        .task = NULL,                              \
        .target_mm = NULL,                         \
        .target_addr = 0,                          \
        .work_addr = 0,                            \
        .original_pointer_addr = 0,                \
        .trampoline = 0,                           \
        .mm = NULL,                                \
        .saved_inst = {0},                         \
        .patched_inst = {0},                       \
        .installed = false,                        \
    }

// 必须传入持久数组而非指针；框架保存数组地址并自动计算元素数。
#define user_inline_hook_install(entries) user_inline_hook_apply((entries), sizeof(entries) / sizeof((entries)[0]), true)
#define user_inline_hook_remove(entries)  user_inline_hook_apply((entries), sizeof(entries) / sizeof((entries)[0]), false)

#endif