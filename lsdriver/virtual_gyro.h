#ifndef VIRTUAL_GYRO_H
#define VIRTUAL_GYRO_H

// 同一头文件分别用于链接脚本、镜像汇编、HAL 回调和内核控制。
// clang-format off
#if defined(VGYRO_LINKER_SCRIPT)
// 镜像头记录偏移，供框架映射后定位共享状态和回调。
SECTIONS
{
    . = 0;
    vgyro_image_start = .;
    .header :
    {
        QUAD(0x564759524f000001)
        QUAD(vgyro_image_end - vgyro_image_start)
        QUAD(vgyro_user_state - vgyro_image_start)
        QUAD(vgyro_user_post - vgyro_image_start)
        QUAD(vgyro_user_register - vgyro_image_start)
        QUAD(vgyro_user_unregister - vgyro_image_start)
    }
    .text : { *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(65536);
    .data : { *(.data.vgyro) *(.data .data.*) }
    .bss : { *(.bss .bss.*) *(COMMON) }
    vgyro_image_end = .;
    .got : { *(.got .got.*) }
    ASSERT(SIZEOF(.got) == 0, "vgyro payload requires position-independent addressing")
    /DISCARD/ :
    {
        *(.comment) *(.note*) *(.eh_frame*) *(.llvm_addrsig)
    }
}
#elif defined(VGYRO_IMAGE_ASM)
// 嵌入 HAL 镜像，并导出供内核描述表引用的回调别名。
.section .rodata
.balign 8
.global vgyro_image
vgyro_image:
.incbin VGYRO_IMAGE_PATH
.global vgyro_image_end
vgyro_image_end:
.global vgyro_user_post_code
.set vgyro_user_post_code, vgyro_image + vgyro_user_post_offset
.global vgyro_user_register_code
.set vgyro_user_register_code, vgyro_image + vgyro_user_register_offset
.global vgyro_user_unregister_code
.set vgyro_user_unregister_code, vgyro_image + vgyro_user_unregister_offset
.section .note.GNU-stack, "", %progbits
#else
// clang-format on

#ifdef VGYRO_USER_PAYLOAD
#include <stddef.h>
#include <stdint.h>
#else
#include <linux/types.h>
#endif

#define VGYRO_USER_MAGIC     0x564759524f000001ULL
#define VGYRO_USER_HOOKS     3
#define VGYRO_USER_MAX_BYTES (2 * 1024 * 1024)

enum vgyro_user_api
{
    VGYRO_API_CALLOC,
    VGYRO_API_FREE,
    VGYRO_API_MMAP,
    VGYRO_API_MUNMAP,
    VGYRO_API_DUP,
    VGYRO_API_CLOSE,
    VGYRO_API_IOCTL,
    VGYRO_API_LSEEK,
    VGYRO_API_NANOSLEEP,
    VGYRO_API_PTHREAD_CREATE,
    VGYRO_API_PTHREAD_JOIN,
    VGYRO_API_DLOPEN,
    VGYRO_API_DLSYM,
    VGYRO_API_DLCLOSE,
    VGYRO_API_COUNT,
};

struct vgyro_user_image
{
    uint64_t magic;
    uint64_t size;
    uint64_t state_offset;
    uint64_t callback_offsets[VGYRO_USER_HOOKS];
};

// 内核发布偏移，HAL 回调维护运行状态；两端访问同一共享页。
struct vgyro_user_state
{
    uint64_t original[VGYRO_USER_HOOKS];
    uint64_t api[VGYRO_API_COUNT];
    uint32_t sequence;
    int32_t offset_mrad[3];
    uint32_t accepting;
    uint32_t inflight;
    uint32_t active_channels;
    uint32_t channels_lock;
    uint64_t channels;
    uint64_t forwarded;
    uint64_t rejected;
    uint64_t skipped;
};

#ifdef VGYRO_USER_PAYLOAD

// 本分支代码运行在目标 HAL 用户态，不在内核中执行。
#define VGYRO_DMA_SYNC                0x40086200UL
#define VGYRO_API(index, result, ...) ((result (*)(__VA_ARGS__))vgyro_user_state.api[index])
#define VGYRO_BUFFER_API(channel, index, result, ...) ((result (*)(__VA_ARGS__))(channel)->api[index])

enum vgyro_buffer_api
{
    VGYRO_BUFFER_ALLOCATE,
    VGYRO_BUFFER_LOCK,
    VGYRO_BUFFER_UNLOCK,
    VGYRO_BUFFER_RELEASE,
    VGYRO_BUFFER_HANDLE,
    VGYRO_BUFFER_COUNT,
};

// 隐藏符号，避免裸 PIC 镜像通过 GOT 引用固定绝对地址。
struct vgyro_user_state vgyro_user_state __attribute__((section(".data.vgyro"), visibility("hidden"))) = {0};

// 对齐当前支持的 QSH/HIDL 与 Android Direct Channel ABI。
struct vgyro_direct_memory
{
    int32_t type;
    int32_t format;
    size_t size;
    const int32_t *handle;
};

struct vgyro_direct_event
{
    int32_t version;
    int32_t sensor;
    int32_t type;
    uint32_t counter;
    int64_t timestamp;
    float data[16];
    uint32_t flags;
    uint32_t reserved[3];
};

struct vgyro_hal_event
{
    int64_t timestamp;
    int32_t sensor;
    int32_t type;
    float data[16];
};

struct vgyro_hal_vector
{
    struct vgyro_hal_event *begin;
    struct vgyro_hal_event *end;
    struct vgyro_hal_event *capacity;
};

struct vgyro_buffer_description
{
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, reserved;
    uint64_t reserved64;
};

// 每个 Direct 通道独立持有 DSP 输入缓冲区、应用输出映射和转发线程。
struct vgyro_channel
{
    struct vgyro_direct_memory memory;
    void *library;
    uint64_t api[VGYRO_BUFFER_COUNT];
    void *buffer;
    struct vgyro_direct_event *source;
    struct vgyro_direct_event *destination;
    size_t capacity, cursor, output_cursor;
    uint32_t last_counter, output_counter;
    int source_fd, destination_fd, id;
    uintptr_t thread;
    uint32_t started, ready, stop;
    struct vgyro_channel *next;
};

_Static_assert(sizeof(struct vgyro_direct_event) == 104, "Direct Channel ABI");
_Static_assert(sizeof(struct vgyro_hal_event) == 80, "HIDL Event ABI");
_Static_assert(sizeof(struct vgyro_direct_memory) == 24, "QSH Direct Memory ABI");
_Static_assert(sizeof(struct vgyro_buffer_description) == 40, "AHardwareBuffer ABI");

static void vgyro_copy(void *destination, const void *source, size_t size)
{
    unsigned char *output = destination;
    const unsigned char *input = source;
    for (size_t index = 0; index < size; index++) output[index] = input[index];
}

static void vgyro_delay(void)
{
    const int64_t delay[2] = {0, 1000000};
    VGYRO_API(VGYRO_API_NANOSLEEP, int, const void *, void *)(delay, NULL);
}

static void vgyro_lock(void)
{
    while (__atomic_exchange_n(&vgyro_user_state.channels_lock, 1, __ATOMIC_ACQUIRE)) vgyro_delay();
}

static void vgyro_unlock(void)
{
    __atomic_store_n(&vgyro_user_state.channels_lock, 0, __ATOMIC_RELEASE);
}

// 读取同一版本的 XYZ 并转成 rad/s；多次竞争失败时退回零偏移。
static void vgyro_offsets(float offset[3])
{
    for (unsigned int attempt = 0; attempt < 8; attempt++)
    {
        uint32_t sequence = __atomic_load_n(&vgyro_user_state.sequence, __ATOMIC_ACQUIRE);
        if (sequence & 1) continue;
        int32_t values[3];
        for (size_t axis = 0; axis < 3; axis++) values[axis] = __atomic_load_n(&vgyro_user_state.offset_mrad[axis], __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (sequence != __atomic_load_n(&vgyro_user_state.sequence, __ATOMIC_RELAXED)) continue;
        for (size_t axis = 0; axis < 3; axis++) offset[axis] = values[axis] / 1000.0f;
        return;
    }
    for (size_t axis = 0; axis < 3; axis++) offset[axis] = 0;
}

// 只修改陀螺仪 XYZ：4 为校准型，16 为未校准型；保留 bias 等字段。
static void vgyro_adjust(int32_t type, float *data, const float offset[3])
{
    if (type == 4 || type == 16)
        for (size_t axis = 0; axis < 3; axis++) data[axis] += offset[axis];
}

// 普通事件在 HAL 原线程同步处理；无法分配副本时透传原事件。
void vgyro_user_post(void *self, const struct vgyro_hal_vector *events, uint32_t wakeup)
{
    __atomic_add_fetch(&vgyro_user_state.inflight, 1, __ATOMIC_ACQ_REL);
    void (*original)(void *, const struct vgyro_hal_vector *, uint32_t) = (void *)vgyro_user_state.original[0];
    size_t bytes = (uintptr_t)events->end - (uintptr_t)events->begin;
    struct vgyro_hal_event *copy = NULL;
    float offset[3];
    vgyro_offsets(offset);
    if (bytes && bytes <= VGYRO_USER_MAX_BYTES && !(bytes % sizeof(*copy)) && (offset[0] || offset[1] || offset[2])) copy = VGYRO_API(VGYRO_API_CALLOC, void *, size_t, size_t)(1, bytes);
    if (copy)
    {
        vgyro_copy(copy, events->begin, bytes);
        size_t count = bytes / sizeof(*copy);
        for (size_t index = 0; index < count; index++) vgyro_adjust(copy[index].type, copy[index].data, offset);
        const struct vgyro_hal_vector patched = {copy, copy + count, copy + count};
        original(self, &patched, wakeup);
        VGYRO_API(VGYRO_API_FREE, void, void *)(copy);
    }
    else original(self, events, wakeup);
    __atomic_sub_fetch(&vgyro_user_state.inflight, 1, __ATOMIC_RELEASE);
}

// DMA-BUF CPU 访问标志：读开始/结束为 1/5，写开始/结束为 2/6。
static int vgyro_sync(int descriptor, uint64_t flags)
{
    return VGYRO_API(VGYRO_API_IOCTL, int, int, unsigned long, void *)(descriptor, VGYRO_DMA_SYNC, &flags);
}

// 每通道一个 HAL 用户线程：读取 DSP 样本，叠加偏移后写入应用缓冲区。
static void *vgyro_forward(void *argument)
{
    struct vgyro_channel *channel = argument;
    while (!__atomic_load_n(&channel->stop, __ATOMIC_ACQUIRE))
    {
        if (!__atomic_load_n(&channel->ready, __ATOMIC_ACQUIRE))
        {
            vgyro_delay();
            continue;
        }
        float offset[3];
        vgyro_offsets(offset);
        if (vgyro_sync(channel->source_fd, 1))
        {
            __atomic_add_fetch(&vgyro_user_state.rejected, 1, __ATOMIC_RELAXED);
            vgyro_delay();
            continue;
        }
        if (!vgyro_sync(channel->destination_fd, 2))
        {
            for (size_t scanned = 0; scanned < channel->capacity; scanned++)
            {
                const struct vgyro_direct_event *source = &channel->source[channel->cursor];
                uint32_t counter = __atomic_load_n(&source->counter, __ATOMIC_ACQUIRE);
                if (!counter) break;
                struct vgyro_direct_event event;
                vgyro_copy(&event, source, sizeof(event));
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (counter != __atomic_load_n(&source->counter, __ATOMIC_RELAXED)) break;
                uint32_t distance = counter - channel->last_counter;
                if (channel->last_counter && (!distance || distance > UINT32_MAX / 2)) break;
                if (channel->last_counter && counter < channel->last_counter) distance--;
                if (distance > 1 && distance <= UINT32_MAX / 2) __atomic_add_fetch(&vgyro_user_state.skipped, distance - 1, __ATOMIC_RELAXED);
                channel->last_counter = counter;
                channel->cursor = (channel->cursor + 1) % channel->capacity;
                if (event.version != sizeof(event) || event.timestamp <= 0 || event.sensor <= 0)
                {
                    __atomic_add_fetch(&vgyro_user_state.rejected, 1, __ATOMIC_RELAXED);
                    continue;
                }
                vgyro_adjust(event.type, event.data, offset);
                uint32_t next = channel->output_counter + 1;
                if (!next) next = 1;
                struct vgyro_direct_event *destination = &channel->destination[channel->output_cursor];
                // 复制期间标记槽位无效，数据写完后再发布计数器。
                __atomic_store_n(&destination->counter, 0, __ATOMIC_SEQ_CST);
                vgyro_copy(destination, &event, offsetof(struct vgyro_direct_event, counter));
                vgyro_copy(&destination->timestamp, &event.timestamp, sizeof(event) - offsetof(struct vgyro_direct_event, timestamp));
                __atomic_store_n(&destination->counter, next, __ATOMIC_RELEASE);
                channel->output_counter = next;
                channel->output_cursor = (channel->output_cursor + 1) % channel->capacity;
                __atomic_add_fetch(&vgyro_user_state.forwarded, 1, __ATOMIC_RELAXED);
            }
            if (vgyro_sync(channel->destination_fd, 6)) __atomic_add_fetch(&vgyro_user_state.rejected, 1, __ATOMIC_RELAXED);
        }
        else __atomic_add_fetch(&vgyro_user_state.rejected, 1, __ATOMIC_RELAXED);
        if (vgyro_sync(channel->source_fd, 5)) __atomic_add_fetch(&vgyro_user_state.rejected, 1, __ATOMIC_RELAXED);
        vgyro_delay();
    }
    return NULL;
}

// 先停止并等待转发线程退出，再释放缓冲区和文件描述符。
static void vgyro_release(struct vgyro_channel *channel)
{
    __atomic_store_n(&channel->stop, 1, __ATOMIC_RELEASE);
    if (channel->started) VGYRO_API(VGYRO_API_PTHREAD_JOIN, int, uintptr_t, void **)(channel->thread, NULL);
    if (channel->source) VGYRO_BUFFER_API(channel, VGYRO_BUFFER_UNLOCK, int, void *, int *)(channel->buffer, NULL);
    if (channel->buffer) VGYRO_BUFFER_API(channel, VGYRO_BUFFER_RELEASE, void, void *)(channel->buffer);
    if (channel->destination) VGYRO_API(VGYRO_API_MUNMAP, int, void *, size_t)(channel->destination, channel->memory.size);
    if (channel->destination_fd >= 0) VGYRO_API(VGYRO_API_CLOSE, int, int)(channel->destination_fd);
    // 缓冲区释放前仍需调用库内函数，因此库句柄必须最后关闭。
    if (channel->library) VGYRO_API(VGYRO_API_DLCLOSE, int, void *)(channel->library);
    VGYRO_API(VGYRO_API_FREE, void, void *)(channel);
}

// 用中间缓冲区替换 DSP 写入目标，应用只读取修改后发布的样本。
static struct vgyro_channel *vgyro_prepare(const struct vgyro_direct_memory *memory)
{
    if (!memory || memory->type != 2 || memory->format != 1 || !memory->handle || memory->size < 2 * sizeof(struct vgyro_direct_event) || memory->size > VGYRO_USER_MAX_BYTES) return NULL;
    if (memory->handle[0] != 12 || memory->handle[1] < 1 || memory->handle[1] > 16 || memory->handle[2] < 0) return NULL;
    int64_t size = VGYRO_API(VGYRO_API_LSEEK, int64_t, int, int64_t, int)(memory->handle[3], 0, 2);
    if (size < 0 || (uint64_t)size < memory->size) return NULL;
    struct vgyro_channel *channel = VGYRO_API(VGYRO_API_CALLOC, void *, size_t, size_t)(1, sizeof(*channel));
    if (!channel) return NULL;
    // 按需加载失败也会进入清理，未 dup 前不能误关 calloc 留下的 fd 0。
    channel->destination_fd = -1;
    channel->memory = *memory;
    channel->capacity = memory->size / sizeof(struct vgyro_direct_event);
    // 冷启动 HAL 可能未加载此库；安装阶段强制解析 AHB 符号会使整组 hook 返回 -ENOENT (-2)。
    // 仅在 Direct 注册回调中加载；先跑 Direct 基线会预热依赖，不能代替冷启动安装测试。
    channel->library = VGYRO_API(VGYRO_API_DLOPEN, void *, const char *, int)("libnativewindow.so", 2);
    if (!channel->library) goto failed;
    static const char names[VGYRO_BUFFER_COUNT][40] = {
        "AHardwareBuffer_allocate",
        "AHardwareBuffer_lock",
        "AHardwareBuffer_unlock",
        "AHardwareBuffer_release",
        "AHardwareBuffer_getNativeHandle",
    };
    for (size_t index = 0; index < VGYRO_BUFFER_COUNT; index++)
    {
        channel->api[index] = (uint64_t)VGYRO_API(VGYRO_API_DLSYM, void *, void *, const char *)(channel->library, names[index]);
        if (!channel->api[index]) goto failed;
    }
    channel->destination_fd = VGYRO_API(VGYRO_API_DUP, int, int)(memory->handle[3]);
    if (channel->destination_fd < 0) goto failed;
    void *mapped = VGYRO_API(VGYRO_API_MMAP, void *, void *, size_t, int, int, int, int64_t)(NULL, memory->size, 3, 1, channel->destination_fd, 0);
    if (mapped == (void *)-1) goto failed;
    channel->destination = mapped;
    if (vgyro_sync(channel->destination_fd, 2)) goto failed;
    for (size_t index = 0; index < memory->size; index++) ((unsigned char *)mapped)[index] = 0;
    if (vgyro_sync(channel->destination_fd, 6)) goto failed;
    const struct vgyro_buffer_description description = {
        .width = memory->size,
        .height = 1,
        .layers = 1,
        .format = 0x21,
        .usage = 3 | (1ULL << 23),
    };
    if (VGYRO_BUFFER_API(channel, VGYRO_BUFFER_ALLOCATE, int, const void *, void **)(&description, &channel->buffer)) goto failed;
    if (VGYRO_BUFFER_API(channel, VGYRO_BUFFER_LOCK, int, void *, uint64_t, int, const void *, void **)(channel->buffer, 3, -1, NULL, (void **)&channel->source)) goto failed;
    channel->memory.handle = VGYRO_BUFFER_API(channel, VGYRO_BUFFER_HANDLE, const int32_t *, const void *)(channel->buffer);
    if (!channel->memory.handle || channel->memory.handle[1] < 1) goto failed;
    channel->source_fd = channel->memory.handle[3];
    // 此用户线程由 gyro 回调创建，不是 hook 框架的内核工作线程。
    if (VGYRO_API(VGYRO_API_PTHREAD_CREATE, int, uintptr_t *, const void *, void *(*)(void *), void *)(&channel->thread, NULL, vgyro_forward, channel)) goto failed;
    channel->started = 1;
    return channel;
failed:
    vgyro_release(channel);
    return NULL;
}

// 原注册成功后才加入通道链表，并允许转发线程开始工作。
int vgyro_user_register(void *self, const struct vgyro_direct_memory *memory)
{
    __atomic_add_fetch(&vgyro_user_state.inflight, 1, __ATOMIC_ACQ_REL);
    int (*original)(void *, const struct vgyro_direct_memory *) = (void *)vgyro_user_state.original[1];
    int result;
    if (!__atomic_load_n(&vgyro_user_state.accepting, __ATOMIC_ACQUIRE))
    {
        result = original(self, memory);
        goto done;
    }
    struct vgyro_channel *channel = vgyro_prepare(memory);
    if (!channel)
    {
        result = -12;
        goto done;
    }
    result = original(self, &channel->memory);
    if (result <= 0) vgyro_release(channel);
    else
    {
        channel->id = result;
        vgyro_lock();
        channel->next = (void *)vgyro_user_state.channels;
        vgyro_user_state.channels = (uint64_t)channel;
        __atomic_add_fetch(&vgyro_user_state.active_channels, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&channel->ready, 1, __ATOMIC_RELEASE);
        vgyro_unlock();
    }
done:
    __atomic_sub_fetch(&vgyro_user_state.inflight, 1, __ATOMIC_RELEASE);
    return result;
}

// 先调用原注销接口停止生产，再停止转发并释放通道资源。
void vgyro_user_unregister(void *self, int channel_id)
{
    __atomic_add_fetch(&vgyro_user_state.inflight, 1, __ATOMIC_ACQ_REL);
    void (*original)(void *, int) = (void *)vgyro_user_state.original[2];
    original(self, channel_id);
    vgyro_lock();
    struct vgyro_channel *channel = (void *)vgyro_user_state.channels;
    struct vgyro_channel *previous = NULL;
    while (channel && channel->id != channel_id)
    {
        previous = channel;
        channel = channel->next;
    }
    if (channel)
    {
        if (previous) previous->next = channel->next;
        else vgyro_user_state.channels = (uint64_t)channel->next;
    }
    vgyro_unlock();
    if (channel)
    {
        vgyro_release(channel);
        __atomic_sub_fetch(&vgyro_user_state.active_channels, 1, __ATOMIC_RELEASE);
    }
    __atomic_sub_fetch(&vgyro_user_state.inflight, 1, __ATOMIC_RELEASE);
}

#else

// 内核侧仅管理 hook 和共享配置，不直接处理传感器样本。
#include "user_inline_hook_frame.h"

extern const unsigned char vgyro_image[];
extern const unsigned char vgyro_image_end[];
extern const unsigned char vgyro_user_post_code[];
extern const unsigned char vgyro_user_register_code[];
extern const unsigned char vgyro_user_unregister_code[];

// 框架锁串行化写入；奇数表示更新中，偶数表示三轴更新完成。
static void vgyro_offsets_publish(void *shared, const void *data)
{
    struct vgyro_user_state *state = shared;
    const int32_t *axes = data;
    uint32_t sequence = __atomic_load_n(&state->sequence, __ATOMIC_RELAXED);
    __atomic_store_n(&state->sequence, sequence + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (size_t axis = 0; axis < 3; axis++) __atomic_store_n(&state->offset_mrad[axis], axes[axis], __ATOMIC_RELAXED);
    __atomic_store_n(&state->sequence, sequence + 2, __ATOMIC_RELEASE);
}

static void vgyro_reset_state(void *shared)
{
    const int32_t axes[3] = {0};
    vgyro_offsets_publish(shared, axes);
}

// 在 HAL 中解析这些 API；内核只将地址写入镜像，不直接调用。
static const struct user_hook_import vgyro_imports[] = {
    {"libc.so", "calloc", offsetof(struct vgyro_user_state, api[VGYRO_API_CALLOC])},
    {"libc.so", "free", offsetof(struct vgyro_user_state, api[VGYRO_API_FREE])},
    {"libc.so", "mmap", offsetof(struct vgyro_user_state, api[VGYRO_API_MMAP])},
    {"libc.so", "munmap", offsetof(struct vgyro_user_state, api[VGYRO_API_MUNMAP])},
    {"libc.so", "dup", offsetof(struct vgyro_user_state, api[VGYRO_API_DUP])},
    {"libc.so", "close", offsetof(struct vgyro_user_state, api[VGYRO_API_CLOSE])},
    {"libc.so", "ioctl", offsetof(struct vgyro_user_state, api[VGYRO_API_IOCTL])},
    {"libc.so", "lseek", offsetof(struct vgyro_user_state, api[VGYRO_API_LSEEK])},
    {"libc.so", "nanosleep", offsetof(struct vgyro_user_state, api[VGYRO_API_NANOSLEEP])},
    {"libc.so", "pthread_create", offsetof(struct vgyro_user_state, api[VGYRO_API_PTHREAD_CREATE])},
    {"libc.so", "pthread_join", offsetof(struct vgyro_user_state, api[VGYRO_API_PTHREAD_JOIN])},
    {"libdl.so", "dlopen", offsetof(struct vgyro_user_state, api[VGYRO_API_DLOPEN])},
    {"libdl.so", "dlsym", offsetof(struct vgyro_user_state, api[VGYRO_API_DLSYM])},
    {"libdl.so", "dlclose", offsetof(struct vgyro_user_state, api[VGYRO_API_DLCLOSE])},
};

// 向通用框架声明镜像布局和排空计数，框架不依赖 gyro 业务。
static const struct user_hook_payload vgyro_payload = {
    .begin = vgyro_image,
    .end = vgyro_image_end,
    .magic = VGYRO_USER_MAGIC,
    .callback_count = VGYRO_USER_HOOKS,
    .state_size = sizeof(struct vgyro_user_state),
    .original_offset = offsetof(struct vgyro_user_state, original),
    .accepting_offset = offsetof(struct vgyro_user_state, accepting),
    .inflight_offset = offsetof(struct vgyro_user_state, inflight),
    .resources_offset = offsetof(struct vgyro_user_state, active_channels),
    .import_count = ARRAY_SIZE(vgyro_imports),
    .imports = vgyro_imports,
    .reset_state = vgyro_reset_state,
};

USER_HOOK_CALLBACK(vgyro_user_post, vgyro_payload, 0);
USER_HOOK_CALLBACK(vgyro_user_register, vgyro_payload, 1);
USER_HOOK_CALLBACK(vgyro_user_unregister, vgyro_payload, 2);

// 拦截普通事件派发和 Direct 硬件直连通道注册/注销，不修改 DSP 固件。
static struct user_hook_entry vgyro_hooks[] = {
    USER_HOOK_ENTRY("android.hardware.sensors-service.multihal", "sensors.qsh.so", "_ZN7android8hardware7sensors4V2_16subhal14implementation17sensors_hw_module11post_eventsERKNSt3__16vectorINS2_5EventENS6_9allocatorIS8_EEEEb", vgyro_user_post),
    USER_HOOK_ENTRY("android.hardware.sensors-service.multihal", "sensors.qsh.so", "_ZN11sensors_hal23register_direct_channelEPK20sensors_direct_mem_t", vgyro_user_register),
    USER_HOOK_ENTRY("android.hardware.sensors-service.multihal", "sensors.qsh.so", "_ZN11sensors_hal25unregister_direct_channelEi", vgyro_user_unregister),
};

_Static_assert(ARRAY_SIZE(vgyro_hooks) == VGYRO_USER_HOOKS, "Gyro hook table size");

// 本机 Enforcing 部署还需显式授权：allow hal_sensors_default hal_sensors_default process execmem。
// 未授权时安装返回 -EACCES (-13)，不是应用读取权限问题；此接口不修改 SELinux 策略。
static int v_gyro_init(void)
{
    return user_inline_hook_install(vgyro_hooks);
}

static int v_gyro_report(int gyro_x_mrad_s, int gyro_y_mrad_s, int gyro_z_mrad_s)
{
    const int32_t axes[3] = {gyro_x_mrad_s, gyro_y_mrad_s, gyro_z_mrad_s};
    return user_inline_hook_update(vgyro_hooks, vgyro_offsets_publish, axes);
}

static void v_gyro_destroy(void)
{
    user_inline_hook_remove(vgyro_hooks);
}

#endif
#endif
#endif