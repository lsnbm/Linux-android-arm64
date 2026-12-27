#ifndef VIRTUAL_INPUT_H
#define VIRTUAL_INPUT_H

#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include "inline_hook_frame.h"
#include "klog/lsdriver_log.h"

/*
HONOR WIN2（实测 BRM-AN00 / input_mt_wrapper）使用 Type A：没有 ABS_MT_SLOT，
触点以 SYN_MT_REPORT 分隔，SYN_REPORT 提交完整集合；实测同帧 tracking ID 为 2、1、0。
Type B 则通过 ABS_MT_SLOT 增量更新。两种协议共用 input_handle_event 这一条 hook，
在设备 event_lock 内合并物理与虚拟触摸，不修改 mt->num_slots、flags 或 keybit。
*/
#define MAX_VIRTUAL_CONTACTS 16
#define MAX_TOTAL_CONTACTS   32
// 整帧事件缓冲固定放在模块 .bss：按 dev->max_vals + MAX_TOTAL_CONTACTS*(ABS_CNT+2) + 6 + 8 的上界留 4096 项（48 KB），
// 初始化不再依赖运行期 kcalloc；实测 vivo_ts 上 kcalloc 返回 NULL 导致 touch_init=-ENOMEM。
#define VTOUCH_STATIC_EVENT_CAPACITY 4096u
#define VTOUCH_MAX_VALS_RESERVE 1024u // 设备原 max_vals 超过此值时按此值计入容量（真实一帧远小于此）
static struct input_value vtouch_static_events[VTOUCH_STATIC_EVENT_CAPACITY];

static const unsigned int vtouch_key_codes[] = {
    BTN_TOUCH, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP, BTN_TOOL_QUADTAP, BTN_TOOL_QUINTTAP,
};

struct vtouch_physical_contact
{
    DECLARE_BITMAP(present_axes, ABS_CNT);
    int axis_values[ABS_CNT];
    int reported_tracking_id; // 对外 ID；axis_values 保留驱动原始 ID，卸载时归还。
};

struct vtouch_physical_frame
{
    int contact_count;
    struct vtouch_physical_contact contacts[MAX_TOTAL_CONTACTS];
};

static struct
{
    // 生命周期：控制锁负责安装/卸载，hook_refs 保护在途回调。
    struct input_dev *dev;
    void (*original_handle_event)(struct input_dev *, unsigned int, unsigned int, int);
    int hook_refs;
    bool enabled;
    struct
    {
        unsigned int event_capacity;
        struct input_value *events; // 启用期间保存设备原缓冲；启用前/卸载交换后持有待释放的新缓冲。
        bool static_buffer; // events 指向模块静态缓冲（未与设备交换前），此时不能 kfree。
    } event_buffer;

    // 虚拟触点：contact_limit 是预留数量；A 全量发送，B 只发送 dirty_mask 标记的触点。
    struct
    {
        int contact_limit;
        int tracking_id_base;
        uint32_t dirty_mask;
        struct
        {
            bool active;
            int raw_x, raw_y;
        } contacts[MAX_VIRTUAL_CONTACTS];
    } virtual_touch;

    // 物理状态：以下字段只在 dev->event_lock 内读写。
    int physical_contact_limit;  // 可接收的物理触点上限，不是当前按下数量。
    bool physical_frame_pending; // 物理半帧尚未结束，虚拟更新等到 SYN_REPORT 一起提交。
    union
    {
        struct
        {
            bool snapshot_ready; // 已有完整物理快照，或初始化时没有手指按住。
            bool frame_released; // 当前物理帧已收到 BTN_TOUCH=0，丢弃残余触点属性。
            bool physical_key_state[ARRAY_SIZE(vtouch_key_codes)];
            unsigned int write_frame_index;
            struct vtouch_physical_frame frames[2]; // write_frame_index 是待提交帧，另一份是完整快照。
        } type_a;
        struct
        {
            int selected_slot; // 物理驱动选择的槽位，越界选择记为 -1。
            int original_tracking_ids[MAX_TOTAL_CONTACTS];
        } type_b;
    };
} vtouch;

static DEFINE_MUTEX(vtouch_control_lock);

// 调用原处理函数而不重入 hook；调用者必须持设备锁。
__attribute__((no_sanitize("cfi", "kcfi"))) static void vtouch_emit_event(unsigned int event_type, unsigned int event_code, int event_value)
{
    vtouch.original_handle_event(vtouch.dev, event_type, event_code, event_value);
}

// 物理 ID 不能占用虚拟保留区，也不能复用仍在本帧或上一帧存活的 ID。
static bool vtouch_tracking_id_in_use(int tracking_id, int skip_slot_index)
{
    if (vtouch.dev->mt)
    {
        for (int slot_index = 0; slot_index < vtouch.physical_contact_limit; slot_index++)
            if (slot_index != skip_slot_index && input_mt_get_value(&vtouch.dev->mt->slots[slot_index], ABS_MT_TRACKING_ID) == tracking_id) return true;
    }
    else
    {
        for (int frame_index = 0; frame_index < ARRAY_SIZE(vtouch.type_a.frames); frame_index++)
            for (int contact_index = 0; contact_index < vtouch.type_a.frames[frame_index].contact_count; contact_index++)
                if (vtouch.type_a.frames[frame_index].contacts[contact_index].reported_tracking_id == tracking_id) return true;
    }
    return false;
}

static int vtouch_map_physical_id(int original_tracking_id, int skip_slot_index)
{
    int min_tracking_id = max(0, input_abs_get_min(vtouch.dev, ABS_MT_TRACKING_ID));
    if (original_tracking_id >= min_tracking_id && original_tracking_id < vtouch.virtual_touch.tracking_id_base && !vtouch_tracking_id_in_use(original_tracking_id, skip_slot_index)) return original_tracking_id;
    for (int attempt = 0, candidate_id = min_tracking_id; attempt <= 2 * vtouch.physical_contact_limit && candidate_id < vtouch.virtual_touch.tracking_id_base; attempt++, candidate_id++)
        if (!vtouch_tracking_id_in_use(candidate_id, skip_slot_index)) return candidate_id;
    return -ENOSPC;
}

// Type A 直接写入当前帧的下一触点，分隔时确认，不额外复制触点。
static void vtouch_type_a_finish_contact(void)
{
    struct vtouch_physical_frame *write_frame = &vtouch.type_a.frames[vtouch.type_a.write_frame_index];
    struct vtouch_physical_frame *committed_frame = &vtouch.type_a.frames[vtouch.type_a.write_frame_index ^ 1];
    struct vtouch_physical_contact *contact = &write_frame->contacts[write_frame->contact_count];
    if (vtouch.type_a.frame_released || write_frame->contact_count >= vtouch.physical_contact_limit || !test_bit(ABS_MT_POSITION_X, contact->present_axes) || !test_bit(ABS_MT_POSITION_Y, contact->present_axes) || !test_bit(ABS_MT_TRACKING_ID, contact->present_axes)) goto out;

    int original_tracking_id = contact->axis_values[ABS_MT_TRACKING_ID];
    if (original_tracking_id < 0) goto out;
    for (int contact_index = 0; contact_index < write_frame->contact_count; contact_index++)
        if (write_frame->contacts[contact_index].axis_values[ABS_MT_TRACKING_ID] == original_tracking_id) goto out;

    int reported_tracking_id = -1;
    for (int contact_index = 0; contact_index < committed_frame->contact_count; contact_index++)
        if (committed_frame->contacts[contact_index].axis_values[ABS_MT_TRACKING_ID] == original_tracking_id) reported_tracking_id = committed_frame->contacts[contact_index].reported_tracking_id;
    if (reported_tracking_id < 0) reported_tracking_id = vtouch_map_physical_id(original_tracking_id, -1);
    // ID 耗尽时延后一帧接收新触点，让旧 ID 先完成抬起。
    if (reported_tracking_id >= 0)
    {
        contact->reported_tracking_id = reported_tracking_id;
        write_frame->contact_count++;
    }
out:
    __builtin_memset(write_frame->contacts[write_frame->contact_count].present_axes, 0, sizeof(contact->present_axes));
}

// Type A 在 SYN_REPORT 交换双缓冲；只清下一触点位图，不复制或清空整帧。
static void vtouch_type_a_collect_event(unsigned int event_type, unsigned int event_code, int event_value)
{
    struct vtouch_physical_frame *write_frame = &vtouch.type_a.frames[vtouch.type_a.write_frame_index];
    struct vtouch_physical_contact *contact = &write_frame->contacts[write_frame->contact_count];
    if (event_type == EV_ABS && event_code < ABS_CNT && test_bit(event_code, vtouch.dev->absbit))
    {
        contact->axis_values[event_code] = event_value;
        __set_bit(event_code, contact->present_axes);
    }
    else if (event_type == EV_KEY && event_code == BTN_TOUCH)
    {
        vtouch.type_a.frame_released = !event_value;
        if (vtouch.type_a.frame_released)
        {
            write_frame->contact_count = 0;
            __builtin_memset(write_frame->contacts[0].present_axes, 0, sizeof(contact->present_axes));
        }
    }
    else if (event_type == EV_SYN && (event_code == SYN_MT_REPORT || event_code == SYN_REPORT))
    {
        vtouch_type_a_finish_contact();
        if (event_code == SYN_REPORT)
        {
            vtouch.type_a.write_frame_index ^= 1;
            write_frame = &vtouch.type_a.frames[vtouch.type_a.write_frame_index];
            write_frame->contact_count = 0;
            __builtin_memset(write_frame->contacts[0].present_axes, 0, sizeof(contact->present_axes));
            vtouch.type_a.frame_released = false;
            vtouch.type_a.snapshot_ready = true;
        }
    }
}

// 保留物理触点的全部已上报轴；卸载时使用原始 tracking ID。
static void vtouch_emit_physical_contact(const struct vtouch_physical_contact *contact, bool use_original_tracking_id, bool end_contact)
{
    unsigned long axis_code;
    for_each_set_bit(axis_code, contact->present_axes, ABS_CNT)
    {
        if (axis_code == ABS_MT_SLOT) continue;
        vtouch_emit_event(EV_ABS, axis_code, axis_code == ABS_MT_TRACKING_ID && !use_original_tracking_id ? contact->reported_tracking_id : contact->axis_values[axis_code]);
    }
    if (end_contact) vtouch_emit_event(EV_SYN, SYN_MT_REPORT, 0);
}

// A 用触点分隔符，B 用槽位；抬起后不再上报坐标和压力。
static void vtouch_emit_virtual_contact(int virtual_contact_index)
{
    bool active = vtouch.virtual_touch.contacts[virtual_contact_index].active;
    if (vtouch.dev->mt) vtouch_emit_event(EV_ABS, ABS_MT_SLOT, vtouch.physical_contact_limit + virtual_contact_index);
    else if (!active) return;
    vtouch_emit_event(EV_ABS, ABS_MT_TRACKING_ID, active ? vtouch.virtual_touch.tracking_id_base + virtual_contact_index : -1);
    if (!active) return;

    vtouch_emit_event(EV_ABS, ABS_MT_POSITION_X, vtouch.virtual_touch.contacts[virtual_contact_index].raw_x);
    vtouch_emit_event(EV_ABS, ABS_MT_POSITION_Y, vtouch.virtual_touch.contacts[virtual_contact_index].raw_y);
    static const unsigned int attribute_codes[] = {ABS_MT_TOUCH_MAJOR, ABS_MT_WIDTH_MAJOR, ABS_MT_PRESSURE};
    for (int attribute_index = 0; attribute_index < ARRAY_SIZE(attribute_codes); attribute_index++)
    {
        unsigned int axis_code = attribute_codes[attribute_index];
        if (test_bit(axis_code, vtouch.dev->absbit)) vtouch_emit_event(EV_ABS, axis_code, clamp(attribute_index == 2 ? 60 : 10, vtouch.dev->absinfo[axis_code].minimum, vtouch.dev->absinfo[axis_code].maximum));
    }
    if (!vtouch.dev->mt) vtouch_emit_event(EV_SYN, SYN_MT_REPORT, 0);
}

// 唯一提交点：先汇总按键，再合并触点，最后提交一次 SYN_REPORT。
static void vtouch_submit_frame(bool restore_physical_state)
{
    struct input_mt *mt = vtouch.dev->mt;
    const struct vtouch_physical_frame *committed_frame = mt ? NULL : &vtouch.type_a.frames[vtouch.type_a.write_frame_index ^ 1];
    int active_contact_count = committed_frame ? committed_frame->contact_count : 0;
    if (mt)
        for (int slot_index = 0; slot_index < vtouch.physical_contact_limit; slot_index++) active_contact_count += input_mt_get_value(&mt->slots[slot_index], ABS_MT_TRACKING_ID) >= 0;
    for (int contact_index = 0; contact_index < vtouch.virtual_touch.contact_limit; contact_index++) active_contact_count += vtouch.virtual_touch.contacts[contact_index].active;
    for (int key_index = 0; key_index < ARRAY_SIZE(vtouch_key_codes); key_index++)
    {
        bool pressed = key_index ? active_contact_count == key_index : active_contact_count > 0;
        vtouch_emit_event(EV_KEY, vtouch_key_codes[key_index], restore_physical_state && !mt ? vtouch.type_a.physical_key_state[key_index] : pressed);
    }
    if (mt)
    {
        int previous_slot = mt->slot;
        for (int contact_index = 0; contact_index < vtouch.virtual_touch.contact_limit; contact_index++)
            if (vtouch.virtual_touch.dirty_mask & (1U << contact_index)) vtouch_emit_virtual_contact(contact_index);
        vtouch_emit_event(EV_ABS, ABS_MT_SLOT, previous_slot);
    }
    else
    {
        for (int contact_index = 0; contact_index < committed_frame->contact_count; contact_index++) vtouch_emit_physical_contact(&committed_frame->contacts[contact_index], restore_physical_state, true);
        for (int contact_index = 0; contact_index < vtouch.virtual_touch.contact_limit; contact_index++) vtouch_emit_virtual_contact(contact_index);
        if (!active_contact_count) vtouch_emit_event(EV_SYN, SYN_MT_REPORT, 0);
    }
    vtouch_emit_event(EV_SYN, SYN_REPORT, 0);
    vtouch.virtual_touch.dirty_mask = 0;
}

// A 缓存整帧，B 拦截保留槽位；其他设备和无关事件继续原处理流程。
static int vtouch_input_event_hook(struct pt_regs *hook_regs)
{
    __atomic_add_fetch(&vtouch.hook_refs, 1, __ATOMIC_SEQ_CST);
    int skip_original = 0;
    struct input_dev *dev = (struct input_dev *)hook_regs->regs[0];
    if (!__atomic_load_n(&vtouch.enabled, __ATOMIC_ACQUIRE) || dev != vtouch.dev) goto out;

    unsigned int event_type = hook_regs->regs[1], event_code = hook_regs->regs[2];
    int event_value = (int)hook_regs->regs[3];
    if (event_type != EV_SYN) vtouch.physical_frame_pending = true;
    if (event_type == EV_KEY)
    {
        for (int key_index = 0; key_index < ARRAY_SIZE(vtouch_key_codes); key_index++)
        {
            if (event_code != vtouch_key_codes[key_index]) continue;
            if (!dev->mt)
            {
                vtouch.type_a.physical_key_state[key_index] = event_value != 0;
                vtouch_type_a_collect_event(event_type, event_code, event_value);
            }
            skip_original = 1;
            goto out;
        }
    }

    if (event_type == EV_SYN && event_code == SYN_REPORT)
    {
        if (!vtouch.dev->mt) vtouch_type_a_collect_event(event_type, event_code, event_value);
        vtouch_submit_frame(false);
        vtouch.physical_frame_pending = false;
        skip_original = 1;
    }
    else if (!vtouch.dev->mt && (event_type == EV_ABS || (event_type == EV_SYN && event_code == SYN_MT_REPORT)))
    {
        vtouch_type_a_collect_event(event_type, event_code, event_value);
        skip_original = 1;
    }
    else if (vtouch.dev->mt && event_type == EV_ABS)
    {
        if (event_code == ABS_MT_SLOT)
        {
            vtouch.type_b.selected_slot = event_value >= 0 && event_value < dev->mt->num_slots ? event_value : -1;
        }
        else if (input_is_mt_value(event_code))
        {
            int slot_index = vtouch.type_b.selected_slot;
            if (slot_index < 0 || slot_index >= vtouch.physical_contact_limit) skip_original = 1;
            else if (event_code == ABS_MT_TRACKING_ID)
            {
                int reported_tracking_id = input_mt_get_value(&dev->mt->slots[slot_index], ABS_MT_TRACKING_ID);
                if (event_value < 0) vtouch.type_b.original_tracking_ids[slot_index] = -1;
                else if (reported_tracking_id >= 0 && (event_value == reported_tracking_id || event_value == vtouch.type_b.original_tracking_ids[slot_index])) event_value = reported_tracking_id;
                else
                {
                    vtouch.type_b.original_tracking_ids[slot_index] = event_value;
                    event_value = vtouch_map_physical_id(event_value, slot_index);
                    if (event_value < 0) event_value = -1;
                }
                hook_regs->regs[3] = (uint32_t)event_value;
            }
        }
    }
out:
    if (skip_original) hook_regs->pc = hook_regs->regs[30];
    __atomic_sub_fetch(&vtouch.hook_refs, 1, __ATOMIC_SEQ_CST);
    return skip_original;
}

static struct hook_entry vtouch_hooks[] = {
    HOOK_ENTRY("input_handle_event", vtouch_input_event_hook),
};

static int vtouch_select_device(struct device *device, void *input_device_type)
{
    // input_class 还包含 evdev 子节点，只能对 input_dev 使用 to_input_dev。
    if (device->type != input_device_type) return 0;
    struct input_dev *candidate = to_input_dev(device);
    if (!candidate->absinfo || !test_bit(EV_ABS, candidate->evbit) || !test_bit(EV_KEY, candidate->evbit) || !test_bit(BTN_TOUCH, candidate->keybit) || !test_bit(ABS_MT_TRACKING_ID, candidate->absbit) || !test_bit(ABS_MT_POSITION_X, candidate->absbit) || !test_bit(ABS_MT_POSITION_Y, candidate->absbit)) return 0;
    if (test_bit(ABS_MT_SLOT, candidate->absbit) ? !candidate->mt || candidate->mt->num_slots <= 0 : candidate->mt != NULL) return 0;
    if (test_bit(INPUT_PROP_POINTER, candidate->propbit) || test_bit(INPUT_PROP_SEMI_MT, candidate->propbit)) return 0;
    if ((test_bit(BTN_TOOL_PEN, candidate->keybit) || test_bit(BTN_TOOL_RUBBER, candidate->keybit)) && !test_bit(BTN_TOOL_FINGER, candidate->keybit)) return 0;
    if (input_abs_get_max(candidate, ABS_MT_POSITION_X) <= input_abs_get_min(candidate, ABS_MT_POSITION_X) || input_abs_get_max(candidate, ABS_MT_POSITION_Y) <= input_abs_get_min(candidate, ABS_MT_POSITION_Y)) return 0;

    bool is_direct = test_bit(INPUT_PROP_DIRECT, candidate->propbit);
    if (is_direct || !vtouch.dev)
    {
        get_device(device);
        if (vtouch.dev) put_device(&vtouch.dev->dev);
        vtouch.dev = candidate;
    }
    return is_direct ? 1 : 0;
}

// 统一回滚/卸载：锁内归还触点和缓冲区，移除 hook、排空引用后释放资源。
static void vtouch_stop_locked(void)
{
    struct input_dev *dev = vtouch.dev;
    if (vtouch.enabled)
    {
        unsigned long irq_flags;
        spin_lock_irqsave(&dev->event_lock, irq_flags);
        for (int contact_index = 0; contact_index < vtouch.virtual_touch.contact_limit; contact_index++) vtouch.virtual_touch.contacts[contact_index].active = false;
        vtouch.virtual_touch.dirty_mask = (1U << vtouch.virtual_touch.contact_limit) - 1;
        if (dev->mt)
        {
            int previous_slot = dev->mt->slot;
            for (int slot_index = 0; slot_index < vtouch.physical_contact_limit; slot_index++)
            {
                vtouch_emit_event(EV_ABS, ABS_MT_SLOT, slot_index);
                vtouch_emit_event(EV_ABS, ABS_MT_TRACKING_ID, vtouch.type_b.original_tracking_ids[slot_index]);
            }
            vtouch_emit_event(EV_ABS, ABS_MT_SLOT, previous_slot);
        }
        if (dev->mt || vtouch.type_a.snapshot_ready) vtouch_submit_frame(true);
        // 保留 Type A 半帧，让后续硬件事件能在原路径上继续完成它。
        if (!dev->mt && vtouch.physical_frame_pending)
        {
            const struct vtouch_physical_frame *write_frame = &vtouch.type_a.frames[vtouch.type_a.write_frame_index];
            for (int key_index = 0; key_index < ARRAY_SIZE(vtouch_key_codes); key_index++) vtouch_emit_event(EV_KEY, vtouch_key_codes[key_index], vtouch.type_a.physical_key_state[key_index]);
            for (int contact_index = 0; contact_index < write_frame->contact_count; contact_index++) vtouch_emit_physical_contact(&write_frame->contacts[contact_index], true, true);
            vtouch_emit_physical_contact(&write_frame->contacts[write_frame->contact_count], true, false);
        }
        if (dev->num_vals >= vtouch.event_buffer.event_capacity - 2) vtouch_emit_event(EV_SYN, SYN_REPORT, 0);
        __builtin_memcpy(vtouch.event_buffer.events, dev->vals, dev->num_vals * sizeof(*dev->vals));
        swap(dev->vals, vtouch.event_buffer.events);
        swap(dev->max_vals, vtouch.event_buffer.event_capacity);
        __atomic_store_n(&vtouch.enabled, false, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&dev->event_lock, irq_flags);
    }

    inline_hook_remove(vtouch_hooks);
    while (__atomic_load_n(&vtouch.hook_refs, __ATOMIC_SEQ_CST))
    {
        cpu_relax();
        cond_resched();
    }
    // 回放地址与缓冲区必须保留到全部在途回调退出，之后才能归还设备引用。
    vtouch.original_handle_event = NULL;
    // 已启用：此时 events 持有的是设备原来的 kmalloc 缓冲，必须归还内核；
    // 未启用（初始化中途失败）：持有的是我们自己的缓冲，只有非静态的才需要释放。
    if (vtouch.enabled) kfree(vtouch.event_buffer.events);
    else if (vtouch.event_buffer.events && !vtouch.event_buffer.static_buffer) kfree(vtouch.event_buffer.events);
    if (dev) put_device(&dev->dev);
    __builtin_memset(&vtouch, 0, sizeof(vtouch));
}

// 准备资源 -> 安装单 hook -> 设备锁内发布；任一步失败都走同一清理入口。
// requested_virtual_contacts 为预留虚拟触点数，首次传 0 不启用；已启用时不重新分配。
static int v_touch_init(int requested_virtual_contacts, int *max_raw_x, int *max_raw_y)
{
    if (!max_raw_x || !max_raw_y || requested_virtual_contacts < 0 || requested_virtual_contacts > MAX_VIRTUAL_CONTACTS) return -EINVAL;
    mutex_lock(&vtouch_control_lock);
    int status = 0;
    if (vtouch.enabled) goto out_size;
    *max_raw_x = *max_raw_y = 0;
    if (!requested_virtual_contacts) goto out;

    struct class *input_class = (struct class *)generic_kallsyms_lookup_name("input_class");
    struct device_type *input_device_type = (struct device_type *)generic_kallsyms_lookup_name("input_dev_type");
    if (!input_class || !input_device_type)
    {
        status = -ENOENT;
        ls_log_always_tag("vtouch", "init failed phase=input-class status=%d\n", status);
        goto out_release;
    }
    class_for_each_device(input_class, NULL, input_device_type, vtouch_select_device);
    if (!vtouch.dev)
    {
        status = -ENODEV;
        ls_log_always_tag("vtouch", "init failed phase=device status=%d\n", status);
        goto out_release;
    }

    struct input_dev *dev = vtouch.dev;
    vtouch.virtual_touch.contact_limit = requested_virtual_contacts;
    int min_tracking_id = max(0, input_abs_get_min(dev, ABS_MT_TRACKING_ID));
    int max_tracking_id = min(TRKID_MAX, input_abs_get_max(dev, ABS_MT_TRACKING_ID));
    int total_contact_limit = dev->mt ? dev->mt->num_slots : min(MAX_TOTAL_CONTACTS, max_tracking_id - min_tracking_id + 1);
    if (max_tracking_id < min_tracking_id || max_tracking_id - min_tracking_id + 1 < total_contact_limit || total_contact_limit <= requested_virtual_contacts || total_contact_limit > MAX_TOTAL_CONTACTS || (dev->mt && (input_abs_get_min(dev, ABS_MT_SLOT) != 0 || input_abs_get_max(dev, ABS_MT_SLOT) < total_contact_limit - 1)))
    {
        status = -EINVAL;
        ls_log_always_tag("vtouch", "init failed phase=capacity status=%d\n", status);
        goto out_release;
    }
    vtouch.physical_contact_limit = total_contact_limit - requested_virtual_contacts;
    vtouch.virtual_touch.tracking_id_base = max_tracking_id - requested_virtual_contacts + 1;
    // 留足整帧空间，避免内核因缓冲区满而提前拆帧。
    // dev->max_vals 只是触屏驱动按 hint_events_per_packet 预估的阈值，x300 的 vivo_ts 报得极大
    // （上游 kcalloc 据此分配直接失败返回 -ENOMEM）。一帧最多是 全部触点 × 全部轴 + 按键，
    // 这里对 max_vals 的贡献做上限截断，用固定上界分配。
    const unsigned int frame_reserve = total_contact_limit * (bitmap_weight(dev->absbit, ABS_CNT) + 2) + ARRAY_SIZE(vtouch_key_codes) + 8;
    vtouch.event_buffer.event_capacity = frame_reserve + min(dev->max_vals, VTOUCH_MAX_VALS_RESERVE);
    if (vtouch.event_buffer.event_capacity > VTOUCH_STATIC_EVENT_CAPACITY)
    {
        status = -E2BIG;
        ls_log_always_tag("vtouch", "init failed phase=buffer capacity=%u max_vals=%u slots=%d status=%d\n", vtouch.event_buffer.event_capacity, dev->max_vals, total_contact_limit, status);
        goto out_release;
    }
    if (dev->max_vals > VTOUCH_MAX_VALS_RESERVE)
        ls_log_always_tag("vtouch", "buffer reserved capacity=%u frame_reserve=%u max_vals=%u clamped=%u\n", vtouch.event_buffer.event_capacity, frame_reserve, dev->max_vals, VTOUCH_MAX_VALS_RESERVE);
    vtouch.event_buffer.events = vtouch_static_events;
    vtouch.event_buffer.static_buffer = true;

    status = inline_hook_install(vtouch_hooks);
    if (status)
    {
        ls_log_always_tag("vtouch", "init failed phase=hook status=%d\n", status);
        goto out_release;
    }
    vtouch.original_handle_event = (void *)(vtouch_hooks[0].trampoline + TRAMP_REPLAY_INST_INDEX);

    unsigned long irq_flags;
    spin_lock_irqsave(&dev->event_lock, irq_flags);
    if (dev->going_away || !dev->vals || dev->max_vals < 3 || dev->num_vals >= vtouch.event_buffer.event_capacity - 2)
    {
        status = -ENODEV;
        spin_unlock_irqrestore(&dev->event_lock, irq_flags);
        ls_log_always_tag("vtouch", "init failed phase=publish status=%d\n", status);
        goto out_release;
    }
    __builtin_memcpy(vtouch.event_buffer.events, dev->vals, dev->num_vals * sizeof(*dev->vals));
    swap(dev->vals, vtouch.event_buffer.events);
    swap(dev->max_vals, vtouch.event_buffer.event_capacity);
    vtouch.physical_frame_pending = dev->num_vals != 0;
    if (dev->mt)
    {
        vtouch.type_b.selected_slot = dev->mt->slot;
        for (int slot_index = 0; slot_index < vtouch.physical_contact_limit; slot_index++)
        {
            vtouch.type_b.original_tracking_ids[slot_index] = input_mt_get_value(&dev->mt->slots[slot_index], ABS_MT_TRACKING_ID);
            if (vtouch.type_b.original_tracking_ids[slot_index] >= vtouch.virtual_touch.tracking_id_base)
            {
                vtouch_emit_event(EV_ABS, ABS_MT_SLOT, slot_index);
                vtouch_emit_event(EV_ABS, ABS_MT_TRACKING_ID, vtouch_map_physical_id(vtouch.type_b.original_tracking_ids[slot_index], slot_index));
            }
        }
        vtouch_emit_event(EV_ABS, ABS_MT_SLOT, vtouch.type_b.selected_slot);
        vtouch.virtual_touch.dirty_mask = (1U << vtouch.virtual_touch.contact_limit) - 1;
    }
    else
    {
        for (int key_index = 0; key_index < ARRAY_SIZE(vtouch_key_codes); key_index++) vtouch.type_a.physical_key_state[key_index] = test_bit(vtouch_key_codes[key_index], dev->key);
        vtouch.physical_frame_pending |= test_bit(BTN_TOUCH, dev->key);
        vtouch.type_a.snapshot_ready = !vtouch.physical_frame_pending;
        unsigned int retained_event_count = 0;
        for (unsigned int event_index = 0; event_index < dev->num_vals; event_index++)
        {
            struct input_value buffered_event = dev->vals[event_index];
            vtouch_type_a_collect_event(buffered_event.type, buffered_event.code, buffered_event.value);
            if (buffered_event.type != EV_ABS && !(buffered_event.type == EV_SYN && buffered_event.code == SYN_MT_REPORT)) dev->vals[retained_event_count++] = buffered_event;
        }
        dev->num_vals = retained_event_count;
    }
    __atomic_store_n(&vtouch.enabled, true, __ATOMIC_RELEASE);
    if (dev->mt && !vtouch.physical_frame_pending) vtouch_submit_frame(false);
    spin_unlock_irqrestore(&dev->event_lock, irq_flags);
out_size:
    *max_raw_x = input_abs_get_max(vtouch.dev, ABS_MT_POSITION_X);
    *max_raw_y = input_abs_get_max(vtouch.dev, ABS_MT_POSITION_Y);
out_release:
    if (status) vtouch_stop_locked();
out:
    mutex_unlock(&vtouch_control_lock);
    return status;
}

// 与初始化共用控制锁，重复卸载和失败后的卸载均安全。
static void v_touch_destroy(void)
{
    mutex_lock(&vtouch_control_lock);
    vtouch_stop_locked();
    mutex_unlock(&vtouch_control_lock);
}

// 只更新虚拟触点状态；空闲时立即提交，物理半帧内则等 hook 合并。
static void v_touch_event(enum request_op operation, int virtual_contact_index, int raw_x, int raw_y)
{
    mutex_lock(&vtouch_control_lock);
    if (!vtouch.enabled || (unsigned int)virtual_contact_index >= vtouch.virtual_touch.contact_limit) goto out;
    bool touching = operation == request_op_touch_down || operation == request_op_touch_move;
    if (!touching && operation != request_op_touch_up) goto out;
    if (touching && (raw_x < input_abs_get_min(vtouch.dev, ABS_MT_POSITION_X) || raw_x >= input_abs_get_max(vtouch.dev, ABS_MT_POSITION_X) || raw_y < input_abs_get_min(vtouch.dev, ABS_MT_POSITION_Y) || raw_y >= input_abs_get_max(vtouch.dev, ABS_MT_POSITION_Y))) goto out;

    unsigned long irq_flags;
    spin_lock_irqsave(&vtouch.dev->event_lock, irq_flags);
    if (operation == request_op_touch_down ? !vtouch.virtual_touch.contacts[virtual_contact_index].active : vtouch.virtual_touch.contacts[virtual_contact_index].active)
    {
        vtouch.virtual_touch.contacts[virtual_contact_index].active = touching;
        vtouch.virtual_touch.contacts[virtual_contact_index].raw_x = raw_x;
        vtouch.virtual_touch.contacts[virtual_contact_index].raw_y = raw_y;
        vtouch.virtual_touch.dirty_mask |= 1U << virtual_contact_index;
        if (!vtouch.physical_frame_pending && (vtouch.dev->mt || vtouch.type_a.snapshot_ready)) vtouch_submit_frame(false);
    }
    spin_unlock_irqrestore(&vtouch.dev->event_lock, irq_flags);
out:
    mutex_unlock(&vtouch_control_lock);
}

#endif
