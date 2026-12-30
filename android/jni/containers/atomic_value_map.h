#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

// 查询键类型固定为 uint64_t，因此 AtomicValueMap<T> 只需指定存储值类型 T。
// 写入仍需提供键和值：writer.insert_or_assign(key, value)；查询使用 cache.find(key)。
// T 须可平凡复制且可默认构造；可选模板参数 BucketCount 指定桶数，默认 4096。
// 固定桶数但节点数量不限（受可用内存限制），不搬移已发布节点。
// find() 不取互斥锁，返回完整值副本；写操作必须通过 write() 取得的批次执行。
// 同一线程不能嵌套 write()；销毁容器之前必须结束全部读写调用。
template <typename T, size_t BucketCount = 4096> class AtomicValueMap
{
    static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>);
    static_assert(BucketCount != 0 && (BucketCount & (BucketCount - 1)) == 0);
    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static_assert(std::atomic<uint64_t>::is_always_lock_free);
    static_assert(std::atomic<void *>::is_always_lock_free);
    static constexpr size_t WordCount = (sizeof(T) + sizeof(uint32_t) - 1) / sizeof(uint32_t);

    struct alignas(64) Entry
    {
        const uint64_t key;
        Entry *const next;
        Entry *retiredNext = nullptr; // 仅写方使用，读者不访问。
        std::atomic<uint64_t> version{0};
        std::array<std::atomic<uint32_t>, WordCount> words{};

        Entry(uint64_t entryKey, Entry *previous, const T &value) : key(entryKey), next(previous)
        {
            Store(value);
        }

        void Store(const T &value)
        {
            std::array<uint32_t, WordCount> data{};
            std::memcpy(data.data(), &value, sizeof(T));
            bool changed = false;
            for (size_t i = 0; i < WordCount; ++i) changed |= words[i].load(std::memory_order_relaxed) != data[i];
            if (!changed) return;
            // 所有负载字段也是原子；只对普通 T 加版本号会造成数据竞争。
            version.fetch_add(1, std::memory_order_seq_cst);
            for (size_t i = 0; i < WordCount; ++i) words[i].store(data[i], std::memory_order_seq_cst);
            version.fetch_add(1, std::memory_order_seq_cst);
        }

        std::optional<T> Load() const
        {
            for (size_t attempt = 0; attempt < 8; ++attempt)
            {
                const uint64_t before = version.load(std::memory_order_seq_cst);
                if (before & 1) continue;
                std::array<uint32_t, WordCount> data;
                for (size_t i = 0; i < WordCount; ++i) data[i] = words[i].load(std::memory_order_seq_cst);
                if (before != version.load(std::memory_order_seq_cst)) continue;
                T value{};
                std::memcpy(&value, data.data(), sizeof(T));
                return value;
            }
            return {}; // 写方暂停或持续冲突时不无限自旋；也不返回拼接值。
        }
    };

    std::array<std::atomic<Entry *>, BucketCount> buckets_{};
    alignas(64) mutable std::atomic<uint64_t> readers_{0};
    alignas(64) std::mutex writerMutex_;
    Entry *retired_ = nullptr;

    static size_t Bucket(uint64_t key)
    {
        key ^= key >> 33;
        key *= 0xFF51AFD7ED558CCDULL;
        key ^= key >> 33;
        key *= 0xC4CEB9FE1A85EC53ULL;
        return static_cast<size_t>(key ^ (key >> 33)) & (BucketCount - 1);
    }

    void Retire()
    {
        for (auto &bucket : buckets_)
        {
            if (Entry *head = bucket.exchange(nullptr, std::memory_order_seq_cst))
            {
                head->retiredNext = retired_;
                retired_ = head;
            }
        }
    }

    static void Destroy(Entry *heads)
    {
        while (heads)
        {
            Entry *nextHead = heads->retiredNext;
            while (heads)
            {
                Entry *next = heads->next;
                delete heads;
                heads = next;
            }
            heads = nextHead;
        }
    }

    struct ReadAccess
    {
        std::atomic<uint64_t> &readers;
        explicit ReadAccess(std::atomic<uint64_t> &count) : readers(count)
        {
            readers.fetch_add(1, std::memory_order_seq_cst);
        }
        ~ReadAccess()
        {
            readers.fetch_sub(1, std::memory_order_seq_cst);
        }
        ReadAccess(const ReadAccess &) = delete;
        ReadAccess &operator=(const ReadAccess &) = delete;
    };

public:
    class WriteAccess
    {
        friend class AtomicValueMap;
        AtomicValueMap &map_;
        std::unique_lock<std::mutex> lock_;
        explicit WriteAccess(AtomicValueMap &map) : map_(map), lock_(map.writerMutex_)
        {
        }

    public:
        WriteAccess(const WriteAccess &) = delete;
        WriteAccess &operator=(const WriteAccess &) = delete;
        ~WriteAccess()
        {
            Entry *reclaimed = nullptr;
            // 登记、取桶、退出发布和零读者检查共用 SC 顺序，防止释放仍被访问的节点。
            if (map_.retired_ && map_.readers_.load(std::memory_order_seq_cst) == 0) reclaimed = std::exchange(map_.retired_, nullptr);
            lock_.unlock();
            Destroy(reclaimed); // 释放节点不占用写锁，也不交给读取线程。
        }

        void insert_or_assign(uint64_t key, const T &value)
        {
            auto &bucket = map_.buckets_[Bucket(key)];
            Entry *head = bucket.load(std::memory_order_relaxed);
            for (Entry *entry = head; entry; entry = entry->next)
            {
                if (entry->key != key) continue;
                entry->Store(value);
                return;
            }
            bucket.store(new Entry(key, head, value), std::memory_order_seq_cst);
        }

        // 清空是逐桶执行，已有读取可完成；后续写批次会在读者归零时回收旧节点。
        void clear()
        {
            map_.Retire();
        }
    };

    AtomicValueMap() = default;
    AtomicValueMap(const AtomicValueMap &) = delete;
    AtomicValueMap &operator=(const AtomicValueMap &) = delete;
    ~AtomicValueMap()
    {
        Retire();
        Destroy(retired_);
    }

    [[nodiscard]] WriteAccess write()
    {
        return WriteAccess(*this);
    }

    [[nodiscard]] std::optional<T> find(uint64_t key) const
    {
        const ReadAccess access(readers_);
        for (const Entry *entry = buckets_[Bucket(key)].load(std::memory_order_seq_cst); entry; entry = entry->next)
            if (entry->key == key) return entry->Load();
        return {}; // 未找到，或节点在有限次读取中持续冲突。
    }
};
