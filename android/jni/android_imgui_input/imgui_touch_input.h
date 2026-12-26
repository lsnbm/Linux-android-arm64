#pragma once

#include "../logger/logger.h"
#include "common/math/geometry2d.h"
#include "imgui/imgui.h"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <poll.h>
#include <span>
#include <sys/ioctl.h>
#include <system_error>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

// 快照仅包含仍按下的触点；slot 是 Type B 槽位或 Type A 的 tracking ID（无 ID 时为帧内序号）。
// 坐标与 setScreen 指定的屏幕尺寸/方向一致，不依赖 ImGui 帧刷新。
struct TouchPoint
{
    int slot;
    float x, y;
};

struct TouchDebugView
{
    bool showPoints, showRect;
    ImVec2 rectMin, rectMax;
    const char *hitLabel;
};

// HONOR WIN2 的 input_mt_wrapper 使用 Type A；Type B 保留槽位状态，Type A 每帧重建触点。
class TouchFrameDecoder
{
public:
    struct RawContact
    {
        int trackingId = -1;
        int rawX = 0, rawY = 0;
    };

    const bool usesSlots;

private:
    std::vector<RawContact> contacts; // 末项接收 Type A 超额触点，不纳入提交范围。
    bool reportsTrackingId;
    int writeIndex = 0; // Type B 的当前槽位，或 Type A 的下一个触点位置。
    struct
    {
        unsigned int presentFields = 0; // X=1、Y=2、tracking ID=4。
        bool frameReleased = false;
    } typeA;

    void finishContact()
    {
        auto &contact = contacts[writeIndex];
        if (!typeA.frameReleased && (typeA.presentFields & 3) == 3 && (!reportsTrackingId || contact.trackingId >= 0) && writeIndex < static_cast<int>(contacts.size()) - 1)
        {
            if (!reportsTrackingId) contact.trackingId = writeIndex;
            ++writeIndex;
        }
        typeA.presentFields = 0;
    }

public:
    TouchFrameDecoder(int contactLimit, bool hasSlots, bool hasTrackingId) : usesSlots(hasSlots), contacts(contactLimit + 1), reportsTrackingId(hasTrackingId)
    {
    }

    // 无结果表示半帧；有效结果（含空帧）须在下次 consume 前读取。
    std::optional<std::span<const RawContact>> consume(const input_event &event)
    {
        if (event.type == EV_ABS)
        {
            if (usesSlots && event.code == ABS_MT_SLOT)
            {
                writeIndex = event.value >= 0 && event.value < static_cast<int>(contacts.size()) - 1 ? event.value : -1;
                return std::nullopt;
            }
            if (writeIndex < 0) return std::nullopt;
            auto &contact = contacts[writeIndex];
            if (!usesSlots && !typeA.presentFields) contact = {};
            if (event.code == ABS_MT_TRACKING_ID)
            {
                contact.trackingId = event.value;
                typeA.presentFields |= 4;
            }
            else if (event.code == ABS_MT_POSITION_X)
            {
                contact.rawX = event.value;
                typeA.presentFields |= 1;
            }
            else if (event.code == ABS_MT_POSITION_Y)
            {
                contact.rawY = event.value;
                typeA.presentFields |= 2;
            }
        }
        else if (!usesSlots && event.type == EV_KEY && event.code == BTN_TOUCH && event.value == 0)
        {
            typeA.frameReleased = true;
            typeA.presentFields = 0;
            writeIndex = 0;
        }
        else if (event.type == EV_SYN && (event.code == SYN_MT_REPORT || event.code == SYN_REPORT))
        {
            if (!usesSlots) finishContact();
            if (event.code == SYN_REPORT)
            {
                std::span<const RawContact> completed(contacts.data(), usesSlots ? contacts.size() - 1 : writeIndex);
                if (!usesSlots) writeIndex = 0;
                typeA = {};
                return completed;
            }
        }
        return std::nullopt;
    }
};

class TouchInput
{
    struct ScreenGeometry
    {
        int width = 0, height = 0, orientation = 0;

        Vector2 toScreen(Vector2 normalized) const
        {
            return NormalizedToScreen(normalized, width, height, -orientation);
        }
    };

    struct NormalizedContact
    {
        int contactId;
        Vector2 position;
    };

    struct PointerSample
    {
        int screenX = 0, screenY = 0;
        bool pressed = false;
        bool operator==(const PointerSample &) const = default;
    };
    static constexpr size_t MaxPointerSamples = 2048;

    // 只保存跨线程共享数据；触点是最近一次完整帧，队列保留帧间的短促点击。
    mutable std::mutex stateMutex;
    struct
    {
        ScreenGeometry screen;
        int readStatus = 0;
        std::vector<NormalizedContact> contacts;
        std::vector<PointerSample> pointerSamples;
    } shared;

    // 文件生命周期由 start/析构管理；grabbed 受 stateMutex 保护。
    struct
    {
        int fd = -1;
        bool grabbed = false;
        std::jthread thread;
    } reader;

    // 仅渲染线程访问，updateImGui 锁存后供调试绘制复用。
    struct
    {
        std::vector<TouchPoint> screenPoints;
        std::vector<PointerSample> pointerSamples;
    } render;

    struct DeviceInfo
    {
        int fd = -1, eventNumber = 0, contactLimit = 0;
        input_absinfo xAxis{}, yAxis{};
        bool usesSlots = false, reportsTrackingId = false;
    };

    static bool hasBit(int bitIndex, const uint8_t *bits)
    {
        return (bits[bitIndex / 8] & (1u << (bitIndex % 8))) != 0;
    }

    // 扫描结果只在启动时使用，不把排序属性和原始轴范围留在共享状态中。
    static int selectDevice(DeviceInfo &selected)
    {
        DIR *directory = opendir("/dev/input");
        if (!directory) return -errno;
        std::tuple<bool, bool, int64_t, int> bestRank;
        int unavailableStatus = -ENODEV;
        while (const auto *entry = readdir(directory))
        {
            if (strncmp(entry->d_name, "event", 5) != 0) continue;
            DeviceInfo candidate;
            const char *end = entry->d_name + strlen(entry->d_name);
            const auto parsedNumber = std::from_chars(entry->d_name + 5, end, candidate.eventNumber);
            if (parsedNumber.ec != std::errc{} || parsedNumber.ptr != end || candidate.eventNumber < 0) continue;
            candidate.fd = openat(dirfd(directory), entry->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (candidate.fd < 0)
            {
                if (errno == EACCES || errno == EPERM) unavailableStatus = -errno;
                continue;
            }

            uint8_t absBits[(ABS_MAX + 8) / 8]{};
            if (ioctl(candidate.fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) < 0 || !hasBit(ABS_MT_POSITION_X, absBits) || !hasBit(ABS_MT_POSITION_Y, absBits) || ioctl(candidate.fd, EVIOCGABS(ABS_MT_POSITION_X), &candidate.xAxis) < 0 || ioctl(candidate.fd, EVIOCGABS(ABS_MT_POSITION_Y), &candidate.yAxis) < 0 || candidate.xAxis.maximum <= candidate.xAxis.minimum || candidate.yAxis.maximum <= candidate.yAxis.minimum)
            {
                close(candidate.fd);
                continue;
            }
            candidate.usesSlots = hasBit(ABS_MT_SLOT, absBits);
            candidate.reportsTrackingId = hasBit(ABS_MT_TRACKING_ID, absBits);
            candidate.contactLimit = 32;
            if (candidate.usesSlots)
            {
                input_absinfo slotAxis{};
                if (!candidate.reportsTrackingId || ioctl(candidate.fd, EVIOCGABS(ABS_MT_SLOT), &slotAxis) < 0 || slotAxis.minimum != 0 || slotAxis.maximum < 0 || slotAxis.maximum > 65535)
                {
                    close(candidate.fd);
                    continue;
                }
                candidate.contactLimit = slotAxis.maximum + 1;
            }
            uint8_t props[(INPUT_PROP_MAX + 8) / 8]{};
            const bool hasProperties = ioctl(candidate.fd, EVIOCGPROP(sizeof(props)), props) >= 0;
            const auto rank = std::tuple(hasProperties && hasBit(INPUT_PROP_DIRECT, props), !hasProperties || !hasBit(INPUT_PROP_POINTER, props), static_cast<int64_t>(candidate.xAxis.maximum) * candidate.yAxis.maximum, -candidate.eventNumber);
            // 优先直接触摸、非指针；同类取轴面积较大、event 编号较小者。
            if (selected.fd < 0 || rank > bestRank)
            {
                bestRank = rank;
                std::swap(selected, candidate);
            }
            if (candidate.fd >= 0) close(candidate.fd);
        }
        closedir(directory);
        return selected.fd < 0 ? unavailableStatus : 0;
    }

    // 解析和归一化在锁外完成；锁内只交换快照、生成主指针样本。
    static void readLoop(std::stop_token stop, TouchInput *self, DeviceInfo device, TouchFrameDecoder decoder, std::vector<NormalizedContact> contacts)
    {
        const double rangeX = double(device.xAxis.maximum) - device.xAxis.minimum;
        const double rangeY = double(device.yAxis.maximum) - device.yAxis.minimum;
        int status = 0;
        PointerSample previousPointer;
        pollfd inputPoll{device.fd, POLLIN, 0};
        input_event events[64];
        while (!stop.stop_requested())
        {
            // 非阻塞 read 配合有限 poll 超时，空闲设备也能及时退出。
            const int ready = poll(&inputPoll, 1, 50);
            if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0 || (inputPoll.revents & (POLLERR | POLLHUP | POLLNVAL)))
            {
                status = ready < 0 ? -errno : (inputPoll.revents & POLLNVAL) ? -EBADF : -ENODEV;
                LS_LOGE_TAG("Touch", "输入设备不可读: status=%d revents=0x%x", status, inputPoll.revents);
                break;
            }
            const ssize_t bytes = read(device.fd, events, sizeof(events));
            if (bytes < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (bytes <= 0)
            {
                status = bytes == 0 ? -ENODEV : -errno;
                LS_LOGE_TAG("Touch", "读取输入设备失败: %s", bytes == 0 ? "EOF" : strerror(-status));
                break;
            }
            for (size_t eventIndex = 0; eventIndex < static_cast<size_t>(bytes) / sizeof(input_event); ++eventIndex)
            {
                const auto completedFrame = decoder.consume(events[eventIndex]);
                if (!completedFrame) continue;
                contacts.clear();
                for (size_t contactIndex = 0; contactIndex < completedFrame->size(); ++contactIndex)
                {
                    const auto &contact = (*completedFrame)[contactIndex];
                    if (contact.trackingId < 0) continue;
                    contacts.push_back({decoder.usesSlots ? static_cast<int>(contactIndex) : contact.trackingId, {static_cast<float>((double(contact.rawX) - device.xAxis.minimum) / rangeX), static_cast<float>((double(contact.rawY) - device.yAxis.minimum) / rangeY)}});
                }
                const auto primary = std::ranges::min_element(contacts, {}, &NormalizedContact::contactId);
                const bool pressed = primary != contacts.end();
                const Vector2 primaryPosition = pressed ? primary->position : Vector2{};
                std::lock_guard lock(self->stateMutex);
                self->shared.contacts.swap(contacts);
                PointerSample pointer = previousPointer;
                pointer.pressed = pressed;
                if (pressed)
                {
                    const auto position = self->shared.screen.toScreen(primaryPosition);
                    pointer.screenX = static_cast<int>(position.x);
                    pointer.screenY = static_cast<int>(position.y);
                }
                if (pointer == previousPointer) continue;
                // 队列满时用完整状态重新同步，不留下缺失的按下/抬起。
                if (self->shared.pointerSamples.size() == MaxPointerSamples) self->shared.pointerSamples.clear();
                self->shared.pointerSamples.push_back(pointer);
                previousPointer = pointer;
            }
        }
        std::lock_guard lock(self->stateMutex);
        self->shared.readStatus = status;
        self->shared.contacts.clear();
        if (previousPointer.pressed)
        {
            previousPointer.pressed = false;
            if (self->shared.pointerSamples.size() == MaxPointerSamples) self->shared.pointerSamples.clear();
            self->shared.pointerSamples.push_back(previousPointer);
        }
    }

public:
    TouchInput() = default;
    TouchInput(const TouchInput &) = delete;
    TouchInput &operator=(const TouchInput &) = delete;
    ~TouchInput()
    {
        // 先停读线程，再关闭文件；close 同时释放 EVIOCGRAB。
        if (reader.thread.joinable())
        {
            reader.thread.request_stop();
            reader.thread.join();
        }
        if (reader.fd >= 0) close(reader.fd);
    }

    void setScreen(int width, int height, int orientation)
    {
        std::lock_guard lock(stateMutex);
        shared.screen = {width, height, orientation};
    }

    int start()
    {
        std::lock_guard startLock(stateMutex);
        if (reader.fd >= 0) return shared.readStatus;
        DeviceInfo selected;
        int status = selectDevice(selected);
        if (status) return status;
        struct CloseOnReturn
        {
            int &fd;
            ~CloseOnReturn()
            {
                if (fd >= 0) close(fd);
            }
        } closeOnReturn{selected.fd};
        LS_LOGD_TAG("Touch", "选择设备 /dev/input/event%d type=%s range=%dx%d", selected.eventNumber, selected.usesSlots ? "B" : "A", selected.xAxis.maximum, selected.yAxis.maximum);
        if (ioctl(selected.fd, EVIOCGRAB, 1) < 0) return -errno;

        try
        {
            shared.contacts.reserve(selected.contactLimit);
            render.screenPoints.reserve(selected.contactLimit);
            shared.pointerSamples.reserve(MaxPointerSamples);
            render.pointerSamples.reserve(MaxPointerSamples);
            // 所有热路径缓冲区预先分配；调用方完成 fork 后才启动线程。
            reader.thread = std::jthread(readLoop, this, selected, TouchFrameDecoder(selected.contactLimit, selected.usesSlots, selected.reportsTrackingId), std::vector<NormalizedContact>(selected.contactLimit));
        }
        catch (const std::system_error &error)
        {
            return -error.code().value();
        }
        catch (const std::bad_alloc &)
        {
            return -ENOMEM;
        }
        reader.fd = std::exchange(selected.fd, -1);
        reader.grabbed = true;
        return 0;
    }

    // 可从任意线程读取完整快照；顺序随设备上报，使用 slot 标识触点而非数组下标。
    [[nodiscard]] std::vector<TouchPoint> snapshot() const
    {
        std::vector<TouchPoint> points;
        ScreenGeometry screen;
        for (;;)
        {
            std::unique_lock lock(stateMutex);
            if (shared.screen.width <= 0 || shared.screen.height <= 0) return {};
            if (points.capacity() < shared.contacts.size())
            {
                const size_t capacity = shared.contacts.size();
                lock.unlock();
                points.reserve(capacity);
                continue; // 扩容期间状态可能改变，重新获取完整快照。
            }
            screen = shared.screen;
            for (const auto &contact : shared.contacts) points.push_back({contact.contactId, contact.position.x, contact.position.y});
            break;
        }
        for (auto &point : points)
        {
            const auto position = screen.toScreen({point.x, point.y});
            point.x = position.x;
            point.y = position.y;
        }
        return points;
    }

    // 控制 EVIOCGRAB 独占，不改变读文件的非阻塞模式。
    int setBlocking(bool grabInput)
    {
        std::lock_guard lock(stateMutex);
        if (reader.fd < 0) return -ENODEV;
        if (shared.readStatus) return shared.readStatus;
        if (grabInput == reader.grabbed) return 0;
        // EVIOCGRAB：1 启用独占，0 取消独占。
        if (ioctl(reader.fd, EVIOCGRAB, static_cast<int>(grabInput)) < 0) return -errno;
        reader.grabbed = grabInput;
        return 0;
    }

    // 在渲染线程的 ImGui::NewFrame 之前消费已提交的触摸事件。
    void updateImGui()
    {
        render.screenPoints.clear();
        render.pointerSamples.clear();
        ScreenGeometry screen;
        {
            std::lock_guard lock(stateMutex);
            screen = shared.screen;
            for (const auto &contact : shared.contacts) render.screenPoints.push_back({contact.contactId, contact.position.x, contact.position.y});
            render.pointerSamples.swap(shared.pointerSamples);
        }
        for (auto &point : render.screenPoints)
        {
            const auto position = screen.toScreen({point.x, point.y});
            point.x = position.x;
            point.y = position.y;
        }
        if (render.pointerSamples.empty()) return;
        ImGuiIO &io = ImGui::GetIO();
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        for (const auto &sample : render.pointerSamples)
        {
            if (sample.pressed) io.AddMousePosEvent(sample.screenX, sample.screenY);
            io.AddMouseButtonEvent(0, sample.pressed);
        }
    }

    // 仅在绘制回调中使用；点与矩形使用同一帧，不读取正在写入的输入状态。
    void drawTouchDebug(ImDrawList &draw, const TouchDebugView &view) const
    {
        bool hit = false;
        for (const auto &point : render.screenPoints)
        {
            const ImVec2 position{point.x, point.y};
            if (view.showRect && position.x >= view.rectMin.x && position.x < view.rectMax.x && position.y >= view.rectMin.y && position.y < view.rectMax.y) hit = true;
            if (!view.showPoints) continue;
            draw.AddCircleFilled({position.x, position.y}, 15.0f, IM_COL32(255, 0, 0, 200));
            char label[24];
            std::snprintf(label, sizeof(label), "ID:%d", point.slot);
            draw.AddText({position.x + 10.0f, position.y}, IM_COL32_WHITE, label);
        }
        if (view.showRect)
        {
            draw.AddRect(view.rectMin, view.rectMax, hit ? IM_COL32(255, 200, 0, 255) : IM_COL32(0, 255, 0, 200), 0.0f, 2.0f);
            if (hit && view.hitLabel) draw.AddText(view.rectMin, IM_COL32_WHITE, view.hitLabel);
        }
    }
};

inline std::unique_ptr<TouchInput> gTouchInput = nullptr;
