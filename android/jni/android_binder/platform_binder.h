#pragma once

#include <dlfcn.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace android::detail
{
    // AOSP 12–17 IBinder 只有一个虚基类 RefBase。ARM64 Itanium ABI 的
    // address point 前三项依次为 vbase offset、offset-to-top、RTTI。
    // 使用运行时偏移，不能将 IBinder* 直接当作 RefBase*，也不能写死对象内偏移。
    inline void *BinderRefBase(void *binder)
    {
        static_assert(sizeof(void *) == 8, "Surface private ABI requires arm64-v8a");
        const char *vtable;
        std::memcpy(&vtable, binder, sizeof(vtable));
        std::ptrdiff_t offset;
        std::memcpy(&offset, vtable - 3 * sizeof(std::ptrdiff_t), sizeof(offset));
        return static_cast<char *>(binder) + offset;
    }

    class PlatformBinder
    {
        void *library = nullptr;
        void (*constructParcel)(void *thiz) = nullptr;
        void (*destroyParcel)(void *thiz) = nullptr;
        int32_t (*writeInt32)(void *thiz, int32_t value) = nullptr;

    public:
        PlatformBinder() = default;
        PlatformBinder(const PlatformBinder &) = delete;
        PlatformBinder &operator=(const PlatformBinder &) = delete;
        ~PlatformBinder() { if (library) dlclose(library); }

        void Load()
        {
            if (library) return;
#ifdef __LP64__
            library = dlopen("/system/lib64/libbinder.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
#else
            library = dlopen("/system/lib/libbinder.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
#endif
            if (!library) return;
            constructParcel = reinterpret_cast<decltype(constructParcel)>(dlsym(library, "_ZN7android6ParcelC1Ev"));
            destroyParcel = reinterpret_cast<decltype(destroyParcel)>(dlsym(library, "_ZN7android6ParcelD1Ev"));
            writeInt32 = reinterpret_cast<decltype(writeInt32)>(dlsym(library, "_ZN7android6Parcel10writeInt32Ei"));
        }

        bool HasParcel() const
        {
            return constructParcel && destroyParcel && writeInt32;
        }

        struct Parcel
        {
            // 各代表标签的 Parcel.cpp 均断言 arm64 sizeof(Parcel)==120；此处保留对齐余量。
            alignas(std::max_align_t) char data[1024]{};

            const PlatformBinder &api;
            explicit Parcel(const PlatformBinder &api) : api(api)
            {
                api.constructParcel(data);
            }
            Parcel(const Parcel &) = delete;
            Parcel &operator=(const Parcel &) = delete;
            ~Parcel() { api.destroyParcel(data); }

            int32_t WriteInt32(int32_t value)
            {
                return api.writeInt32(data, value);
            }
        };
    };
}