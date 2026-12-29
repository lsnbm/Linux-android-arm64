#pragma once

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <dlfcn.h>
#include <memory>

namespace android_binder
{
    // NDK C 接口动态装载层：不包含服务名、事务号或设备策略，保留 Android 26 链接基线。
    struct BinderApi
    {
        void *library = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_LOCAL);
        AIBinder *(*checkService)(const char *) = nullptr;
        AIBinder_Class *(*defineClass)(const char *, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact) = nullptr;
        bool (*associateClass)(AIBinder *, const AIBinder_Class *) = nullptr;
        void (*decStrong)(AIBinder *) = nullptr;
        binder_status_t (*prepare)(AIBinder *, AParcel **) = nullptr;
        binder_status_t (*transact)(AIBinder *, transaction_code_t, AParcel **, AParcel **, binder_flags_t) = nullptr;
        void (*deleteParcel)(AParcel *) = nullptr;
        binder_status_t (*readStatus)(const AParcel *, AStatus **) = nullptr;
        void (*deleteStatus)(AStatus *) = nullptr;
        bool (*isOk)(const AStatus *) = nullptr;
        binder_exception_t (*exception)(const AStatus *) = nullptr;
        binder_status_t (*readInt32)(const AParcel *, int32_t *) = nullptr;
        binder_status_t (*readInt64)(const AParcel *, int64_t *) = nullptr;
        binder_status_t (*writeInt64)(AParcel *, int64_t) = nullptr;
        binder_status_t (*readBinder)(const AParcel *, AIBinder **) = nullptr;
        binder_status_t (*writeBinder)(AParcel *, AIBinder *) = nullptr;
        int32_t (*position)(const AParcel *) = nullptr;
        binder_status_t (*seek)(const AParcel *, int32_t) = nullptr;
        int32_t (*size)(const AParcel *) = nullptr;

        BinderApi()
        {
            if (!library) return;
            // 各入口独立解析，调用方按自身需要检查能力。
#define LS_BINDER_LOAD(member, symbol) member = reinterpret_cast<decltype(member)>(dlsym(library, #symbol))
            LS_BINDER_LOAD(checkService, AServiceManager_checkService);
            LS_BINDER_LOAD(defineClass, AIBinder_Class_define);
            LS_BINDER_LOAD(associateClass, AIBinder_associateClass);
            LS_BINDER_LOAD(decStrong, AIBinder_decStrong);
            LS_BINDER_LOAD(prepare, AIBinder_prepareTransaction);
            LS_BINDER_LOAD(transact, AIBinder_transact);
            LS_BINDER_LOAD(deleteParcel, AParcel_delete);
            LS_BINDER_LOAD(readStatus, AParcel_readStatusHeader);
            LS_BINDER_LOAD(deleteStatus, AStatus_delete);
            LS_BINDER_LOAD(isOk, AStatus_isOk);
            LS_BINDER_LOAD(exception, AStatus_getExceptionCode);
            LS_BINDER_LOAD(readInt32, AParcel_readInt32);
            LS_BINDER_LOAD(readInt64, AParcel_readInt64);
            LS_BINDER_LOAD(writeInt64, AParcel_writeInt64);
            LS_BINDER_LOAD(readBinder, AParcel_readStrongBinder);
            LS_BINDER_LOAD(writeBinder, AParcel_writeStrongBinder);
            LS_BINDER_LOAD(position, AParcel_getDataPosition);
            LS_BINDER_LOAD(seek, AParcel_setDataPosition);
            LS_BINDER_LOAD(size, AParcel_getDataSize);
#undef LS_BINDER_LOAD
        }

        ~BinderApi()
        {
            if (library) dlclose(library);
        }
        BinderApi(const BinderApi &) = delete;
        BinderApi &operator=(const BinderApi &) = delete;

        bool canTransact() const
        {
            return prepare && transact && deleteParcel && readStatus && deleteStatus && exception;
        }

        // 查询对象和 Parcel 共同持有库，直到最后一次资源释放完成。
        static std::shared_ptr<const BinderApi> shared()
        {
            static const auto api = std::make_shared<const BinderApi>();
            return api;
        }
    };
} // namespace android_binder