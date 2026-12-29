/*
SurfaceControl 私有 ABI（arm64-v8a）。签名以目标 AOSP tag 的 libs/gui/include/gui/
SurfaceComposerClient.h、SurfaceControl.h 和设备 libgui 的动态导出为准：
https://android.googlesource.com/platform/frameworks/native/

一、Android 12–17 的版本差异
Functionals 优先读取 ro.build.version.sdk：31/32 对应 12/12L，33–37 对应 13–17；
未识别的 SDK 才回退解析 ro.build.version.release。接口仍以设备的实际导出为准：
    12/12L：apply(bool)，createSurface 的 android::LayerMetadata 按值传递。
    13：apply(bool, bool)。
    14–16：createSurface 的 flags 改为 int32_t，metadata 改为 android::gui::LayerMetadata 值参数。
    16 r1/r2：Transaction 不继承 Parcelable、没有虚表；r3/r4 恢复 Parcelable。
    17：createSurface 的 metadata 改为 const 引用。
优先使用实际导出的 internal display token，否则使用 physical display ID，不按版本号硬选。
适配新版本时要同时核对
函数签名、StrongPointer 返回约定、DisplayState 布局和对象对齐；能加载同名库不代表 ABI 兼容。

资源释放依据同仓库 android-14.0.0_r1 的 SurfaceComposerClient.cpp 和
platform/system/core/libutils/RefBase.cpp：最后一次 decStrong 会执行 delete this，
不能对成员字节数组做引用计数释放。12–17 客户端通过平台 getDefault 获取强引用，
不自行猜测客户端大小或构造；释放本模块引用不会主动 dispose 平台共享客户端。
窗口先于客户端释放，事务优先使用 libandroid 的 ASurfaceTransaction_create/delete 成对管理。
已核对 AOSP 12–17 frameworks/base/native/android/surface_control.cpp：该句柄就是平台
SurfaceComposerClient::Transaction 指针，创建和删除均由平台完成，不假定对象大小或虚表。
旧系统无此 API 时仅接受明确的 C2 和 D1/D2 导出；IBinder 按虚表中的虚基类偏移释放 RefBase。
不依赖 sp<IBinder> 的模板析构/赋值符号：平台 LTO/隐藏可见性可移除这些非承诺导出。
physical display IDs 按平台 libc++ 的三指针 vector 返回布局读取，缓冲区由平台 delete 释放，
不交给本程序的 NDK STL 析构。String8/LayerMetadata 仍使用对齐的不透明存储，
其构造/析构和成员操作交给平台；这是已核对源码布局的私有 ABI，不是 OEM 扩展保证。
dlopen 句柄在模块销毁时归还；RTLD_NODELETE 保留系统 Binder 线程仍可能执行的库映射，
这些系统线程不属于本模块，不能用 dlclose 冒充线程退出。

二、截图标志与创建边界
渲染器 init 的 allowCapture 仅控制主图层的捕获标志；Create 的 preventCapture 含义相反。
按调用方传入的名称、尺寸和窗口类型创建，不读取 dump 或复制系统图层的 UID/PID metadata。
不创建录屏镜像、不扫描虚拟显示。
*/

#ifndef SURFACE_CONTROL_MANAGER_H
#define SURFACE_CONTROL_MANAGER_H

#include "../logger/logger.h"
#include <android/native_window.h>
#include <android/surface_control.h>
#include <dlfcn.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <utility>

// 候选符号允许缺失；解析结束后只对未满足的必需能力报错。
#define ResolveMethod(ClassName, MethodName, Handle, MethodSignature) ClassName##__##MethodName = reinterpret_cast<decltype(ClassName##__##MethodName)>(dlsym(Handle, MethodSignature))

namespace android
{
    namespace detail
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

        namespace ui
        {
            struct LayerStack
            {
                uint32_t id = UINT32_MAX;
            };
            enum class Rotation
            {
                Rotation0 = 0,
                Rotation90 = 1,
                Rotation180 = 2,
                Rotation270 = 3
            };

            struct Size
            {
                int32_t width = -1;
                int32_t height = -1;
            };

            struct DisplayState
            {
                LayerStack layerStack;
                Rotation orientation = Rotation::Rotation0;
                Size layerStackSpaceRect;
            };

            static_assert(sizeof(DisplayState) == 16 && offsetof(DisplayState, orientation) == 4 && offsetof(DisplayState, layerStackSpaceRect) == 8);

            typedef int64_t nsecs_t;

            struct DisplayInfo
            {
                uint32_t w{0};
                uint32_t h{0};
                float xdpi{0};
                float ydpi{0};
                float fps{0};
                float density{0};
                uint8_t orientation{0};
                bool secure{false};
                nsecs_t appVsyncOffset{0};
                nsecs_t presentationDeadline{0};
                uint32_t viewportW{0};
                uint32_t viewportH{0};
            };
            enum class DisplayType
            {
                DisplayIdMain = 0,
                DisplayIdHdmi = 1
            };

            struct PhysicalDisplayId
            {
                uint64_t value;
            };

            // 平台 libc++ vector<T>（空 allocator）的三个指针；非平凡返回使用 x8。
            // 仅承接 PhysicalDisplayId，元素无析构；释放必须使用平台 operator delete。
            struct PhysicalDisplayIds
            {
                PhysicalDisplayId *begin = nullptr;
                PhysicalDisplayId *end = nullptr;
                PhysicalDisplayId *capacity = nullptr;
                ~PhysicalDisplayIds()
                {
                }
            };
            static_assert(sizeof(PhysicalDisplayId) == 8 && sizeof(PhysicalDisplayIds) == 3 * sizeof(void *));
        } // namespace ui

    } // namespace detail

    class SurfaceControlManager
    {
        struct Surface
        {
        };

        static ANativeWindow *NativeWindow(Surface *surface)
        {
            // AOSP 12–17：Surface 的主多态基类 RefBase 占 vptr+mRefs，
            // 非多态 ANativeWindow 基类位于其后。不能用 max_align_t 的大小推导偏移。
            return reinterpret_cast<ANativeWindow *>(reinterpret_cast<char *>(surface) + 2 * sizeof(void *));
        }

        template <typename any_t> struct StrongPointer
        {
            any_t *pointer = nullptr;

            // 对齐 libutils sp<T> 的非平凡返回 ABI；引用由持有 Surface 的代码释放。
            ~StrongPointer()
            {
            }
        };

        struct Functionals
        {
            void *libgui = nullptr, *libutils = nullptr, *libandroid = nullptr;
            void *(*Allocate)(size_t) = nullptr;
            void (*Deallocate)(void *) = nullptr;
            ASurfaceTransaction *(*NativeTransactionCreate)() = nullptr;
            void (*NativeTransactionDelete)(ASurfaceTransaction *) = nullptr;

            size_t systemVersion = 0;
            bool initSuccess = false;

            void (*RefBase__IncStrong)(void *thiz, void *id) = nullptr;
            void (*RefBase__DecStrong)(void *thiz, void *id) = nullptr;

            void (*String8__Constructor)(void *thiz, const char *const data) = nullptr;
            void (*String8__Destructor)(void *thiz) = nullptr;

            void (*LayerMetadata__Constructor)(void *thiz) = nullptr;
            void (*LayerMetadata__setInt32)(void *thiz, uint32_t key, int32_t value) = nullptr;

            void (*SurfaceComposerClient__Constructor)(void *thiz) = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__GetDefault)() = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__CreateSurface)(void *thiz, void *name, uint32_t w, uint32_t h, int32_t format, uint32_t flags, void *parentHandle, void *layerMetadata, uint32_t *outTransformHint) = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__CreateSurfaceWithGuiMetadata)(void *thiz, void *name, uint32_t w, uint32_t h, int32_t format, int32_t flags, void *parentHandle, void *layerMetadata, uint32_t *outTransformHint) = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__CreateSurfaceWithMetadataRef)(void *thiz, void *name, uint32_t w, uint32_t h, int32_t format, int32_t flags, void *parentHandle, const void *layerMetadata, uint32_t *outTransformHint) = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__CreateSurface_and9)(void *thiz, void *name, uint32_t w, uint32_t h, int32_t format, uint32_t flags, void *parentHandle, int32_t windowType, int32_t ownerUid) = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__GetInternalDisplayToken)() = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__GetBuiltInDisplay)(detail::ui::DisplayType type) = nullptr;
            int32_t (*SurfaceComposerClient__GetDisplayState)(const StrongPointer<void> &display, detail::ui::DisplayState *displayState) = nullptr;
            int32_t (*SurfaceComposerClient__GetDisplayInfo)(const StrongPointer<void> &display, detail::ui::DisplayInfo *displayInfo) = nullptr;
            detail::ui::PhysicalDisplayIds (*SurfaceComposerClient__GetPhysicalDisplayIds)() = nullptr;
            StrongPointer<void> (*SurfaceComposerClient__GetPhysicalDisplayToken)(detail::ui::PhysicalDisplayId displayId) = nullptr;

            void (*SurfaceComposerClient__Transaction__Destructor)(void *thiz) = nullptr;
            void (*SurfaceComposerClient__Transaction__Constructor)(void *thiz) = nullptr;
            void *(*SurfaceComposerClient__Transaction__SetLayer)(void *thiz, StrongPointer<void> &surfaceControl, int32_t z) = nullptr;
            void *(*SurfaceComposerClient__Transaction__SetTrustedOverlay)(void *thiz, StrongPointer<void> &surfaceControl, bool isTrustedOverlay) = nullptr;
            int32_t (*SurfaceComposerClient__Transaction__ApplyLegacy)(void *thiz, bool synchronous) = nullptr;
            int32_t (*SurfaceComposerClient__Transaction__Apply)(void *thiz, bool synchronous, bool oneWay) = nullptr;

            StrongPointer<Surface> (*SurfaceControl__GetSurface)(void *thiz) = nullptr;
            void (*SurfaceControl__DisConnect)(void *thiz) = nullptr;

            Functionals()
            {
                char sdkString[PROP_VALUE_MAX]{};
                __system_property_get("ro.build.version.sdk", sdkString);
                const int sdk = std::atoi(sdkString);
                if (sdk == 31 || sdk == 32) systemVersion = 12;
                else if (sdk >= 33 && sdk <= 37) systemVersion = static_cast<size_t>(sdk - 20);

                if (systemVersion == 0)
                {
                    char release[PROP_VALUE_MAX]{};
                    __system_property_get("ro.build.version.release", release);
                    const int version = std::atoi(release);
                    if (version <= 0)
                    {
                        LS_LOGE_TAG("Surface", "无法解析 Android 版本: %s", release);
                        return;
                    }
                    systemVersion = static_cast<size_t>(version);
                }

                LS_LOGD_TAG("Surface", "Android version=%zu", systemVersion);

                std::unordered_map<size_t, std::unordered_map<void **, const char *>> patchesTable = {
                    {
                        11,
                        {
                            {reinterpret_cast<void **>(&SurfaceComposerClient__CreateSurface), "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjijPNS_14SurfaceControlENS_13LayerMetadataEPj"},
                            {reinterpret_cast<void **>(&SurfaceControl__GetSurface), "_ZNK7android14SurfaceControl10getSurfaceEv"},
                        },
                    },
                    {
                        10,
                        {
                            {reinterpret_cast<void **>(&SurfaceComposerClient__CreateSurface), "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjijPNS_14SurfaceControlENS_13LayerMetadataE"},
                            {reinterpret_cast<void **>(&SurfaceControl__GetSurface), "_ZNK7android14SurfaceControl10getSurfaceEv"},
                        },
                    },
                    {
                        9,
                        {
                            {reinterpret_cast<void **>(&SurfaceComposerClient__CreateSurface_and9), "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjijPNS_14SurfaceControlEii"},
                            {reinterpret_cast<void **>(&SurfaceComposerClient__GetBuiltInDisplay), "_ZN7android21SurfaceComposerClient17getBuiltInDisplayEi"},
                            {reinterpret_cast<void **>(&SurfaceControl__GetSurface), "_ZNK7android14SurfaceControl10getSurfaceEv"},
                        },
                    },
                };

#ifdef __LP64__
                libgui = dlopen("/system/lib64/libgui.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
                libutils = dlopen("/system/lib64/libutils.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
                libandroid = dlopen("/system/lib64/libandroid.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
#else
                libgui = dlopen("/system/lib/libgui.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
                libutils = dlopen("/system/lib/libutils.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
                libandroid = dlopen("/system/lib/libandroid.so", RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
#endif

                if (!libgui || !libutils)
                {
                    LS_LOGE_TAG("Surface", "无法打开 libgui 或 libutils");
                    return;
                }

                if (libandroid)
                {
                    NativeTransactionCreate = reinterpret_cast<decltype(NativeTransactionCreate)>(dlsym(libandroid, "ASurfaceTransaction_create"));
                    NativeTransactionDelete = reinterpret_cast<decltype(NativeTransactionDelete)>(dlsym(libandroid, "ASurfaceTransaction_delete"));
                }

                ResolveMethod(RefBase, IncStrong, libutils, "_ZNK7android7RefBase9incStrongEPKv");
                ResolveMethod(RefBase, DecStrong, libutils, "_ZNK7android7RefBase9decStrongEPKv");

                ResolveMethod(String8, Constructor, libutils, "_ZN7android7String8C2EPKc");
                if (!String8__Constructor) ResolveMethod(String8, Constructor, libutils, "_ZN7android7String8C1EPKc");
                ResolveMethod(String8, Destructor, libutils, "_ZN7android7String8D2Ev");
                if (!String8__Destructor) ResolveMethod(String8, Destructor, libutils, "_ZN7android7String8D1Ev");

                Allocate = reinterpret_cast<decltype(Allocate)>(dlsym(libgui, "_Znwm"));
                Deallocate = reinterpret_cast<decltype(Deallocate)>(dlsym(libgui, "_ZdlPv"));
                ResolveMethod(SurfaceComposerClient, Constructor, libgui, "_ZN7android21SurfaceComposerClientC2Ev");
                ResolveMethod(SurfaceComposerClient, GetDefault, libgui, "_ZN7android21SurfaceComposerClient10getDefaultEv");
                if (systemVersion >= 12)
                {
                    SurfaceComposerClient__CreateSurfaceWithMetadataRef = reinterpret_cast<decltype(SurfaceComposerClient__CreateSurfaceWithMetadataRef)>(dlsym(libgui, "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEERKNS_3gui13LayerMetadataEPj"));
                    if (!SurfaceComposerClient__CreateSurfaceWithMetadataRef) ResolveMethod(SurfaceComposerClient, CreateSurfaceWithGuiMetadata, libgui, "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEENS_3gui13LayerMetadataEPj");
                    if (SurfaceComposerClient__CreateSurfaceWithMetadataRef || SurfaceComposerClient__CreateSurfaceWithGuiMetadata)
                    {
                        ResolveMethod(LayerMetadata, Constructor, libgui, "_ZN7android3gui13LayerMetadataC2Ev");
                        if (!LayerMetadata__Constructor) ResolveMethod(LayerMetadata, Constructor, libgui, "_ZN7android3gui13LayerMetadataC1Ev");
                        ResolveMethod(LayerMetadata, setInt32, libgui, "_ZN7android3gui13LayerMetadata8setInt32Eji");
                    }
                    else
                    {
                        ResolveMethod(SurfaceComposerClient, CreateSurface, libgui, "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjijRKNS_2spINS_7IBinderEEENS_13LayerMetadataEPj");
                        ResolveMethod(LayerMetadata, Constructor, libgui, "_ZN7android13LayerMetadataC2Ev");
                        if (!LayerMetadata__Constructor) ResolveMethod(LayerMetadata, Constructor, libgui, "_ZN7android13LayerMetadataC1Ev");
                        ResolveMethod(LayerMetadata, setInt32, libgui, "_ZN7android13LayerMetadata8setInt32Eji");
                    }
                }
                else
                {
                    ResolveMethod(LayerMetadata, Constructor, libgui, "_ZN7android13LayerMetadataC2Ev");
                    ResolveMethod(LayerMetadata, setInt32, libgui, "_ZN7android13LayerMetadata8setInt32Eji");
                    ResolveMethod(SurfaceComposerClient, CreateSurface, libgui, "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjijRKNS_2spINS_7IBinderEEENS_13LayerMetadataEPj");
                }
                ResolveMethod(SurfaceComposerClient, GetInternalDisplayToken, libgui, "_ZN7android21SurfaceComposerClient23getInternalDisplayTokenEv");
                ResolveMethod(SurfaceComposerClient, GetDisplayState, libgui, "_ZN7android21SurfaceComposerClient15getDisplayStateERKNS_2spINS_7IBinderEEEPNS_2ui12DisplayStateE");
                ResolveMethod(SurfaceComposerClient, GetDisplayInfo, libgui, "_ZN7android21SurfaceComposerClient14getDisplayInfoERKNS_2spINS_7IBinderEEEPNS_11DisplayInfoE");
                ResolveMethod(SurfaceComposerClient, GetPhysicalDisplayIds, libgui, "_ZN7android21SurfaceComposerClient21getPhysicalDisplayIdsEv");
                ResolveMethod(SurfaceComposerClient, GetPhysicalDisplayToken, libgui, "_ZN7android21SurfaceComposerClient23getPhysicalDisplayTokenENS_17PhysicalDisplayIdE");
                ResolveMethod(SurfaceComposerClient__Transaction, Constructor, libgui, "_ZN7android21SurfaceComposerClient11TransactionC2Ev");
                SurfaceComposerClient__Transaction__Destructor = reinterpret_cast<decltype(SurfaceComposerClient__Transaction__Destructor)>(dlsym(libgui, "_ZN7android21SurfaceComposerClient11TransactionD1Ev"));
                if (!SurfaceComposerClient__Transaction__Destructor)
                {
                    ResolveMethod(SurfaceComposerClient__Transaction, Destructor, libgui, "_ZN7android21SurfaceComposerClient11TransactionD2Ev");
                }
                ResolveMethod(SurfaceComposerClient__Transaction, SetLayer, libgui, "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi");
                ResolveMethod(SurfaceComposerClient__Transaction, SetTrustedOverlay, libgui, "_ZN7android21SurfaceComposerClient11Transaction17setTrustedOverlayERKNS_2spINS_14SurfaceControlEEEb");
                SurfaceComposerClient__Transaction__Apply = reinterpret_cast<decltype(SurfaceComposerClient__Transaction__Apply)>(dlsym(libgui, "_ZN7android21SurfaceComposerClient11Transaction5applyEbb"));
                if (!SurfaceComposerClient__Transaction__Apply)
                {
                    ResolveMethod(SurfaceComposerClient__Transaction, ApplyLegacy, libgui, "_ZN7android21SurfaceComposerClient11Transaction5applyEb");
                }

                SurfaceControl__GetSurface = reinterpret_cast<decltype(SurfaceControl__GetSurface)>(dlsym(libgui, "_ZNK7android14SurfaceControl10getSurfaceEv"));
                if (!SurfaceControl__GetSurface)
                {
                    ResolveMethod(SurfaceControl, GetSurface, libgui, "_ZN7android14SurfaceControl10getSurfaceEv");
                }
                ResolveMethod(SurfaceControl, DisConnect, libgui, "_ZN7android14SurfaceControl10disconnectEv");

                auto it = patchesTable.find(systemVersion);
                if (it != patchesTable.end())
                {
                    for (const auto &[patchTo, signature] : it->second)
                    {
                        void *foundSym = dlsym(libgui, signature);
                        if (foundSym)
                        {
                            *patchTo = foundSym;
                        }
                        else
                        {
                            LS_LOGE_TAG("Surface", "补丁符号未找到: %s", signature);
                        }
                    }
                }
                const bool hasLayerMetadata = systemVersion < 10 || LayerMetadata__Constructor != nullptr;
                const bool hasSurfaceCreate = systemVersion == 9 ? SurfaceComposerClient__CreateSurface_and9 != nullptr : SurfaceComposerClient__CreateSurface != nullptr || SurfaceComposerClient__CreateSurfaceWithGuiMetadata != nullptr || SurfaceComposerClient__CreateSurfaceWithMetadataRef != nullptr;
                const bool hasDisplayToken = SurfaceComposerClient__GetInternalDisplayToken || (SurfaceComposerClient__GetPhysicalDisplayIds && SurfaceComposerClient__GetPhysicalDisplayToken) || SurfaceComposerClient__GetBuiltInDisplay;
                const bool hasDisplayInfo = systemVersion >= 11 ? SurfaceComposerClient__GetDisplayState != nullptr : SurfaceComposerClient__GetDisplayInfo != nullptr;
                const bool hasApply = SurfaceComposerClient__Transaction__Apply != nullptr || SurfaceComposerClient__Transaction__ApplyLegacy != nullptr;
                const bool hasTrustedOverlay = systemVersion < 12 || SurfaceComposerClient__Transaction__SetTrustedOverlay != nullptr;
                // 目标 12–17 必须使用平台工厂。旧版才允许显式构造/析构的固定存储回退。
                const bool hasTransactionLifetime = (NativeTransactionCreate && NativeTransactionDelete) || (systemVersion < 12 && SurfaceComposerClient__Transaction__Constructor && SurfaceComposerClient__Transaction__Destructor);
                const bool hasClientLifetime = SurfaceComposerClient__GetDefault || (systemVersion < 12 && Allocate && SurfaceComposerClient__Constructor && RefBase__IncStrong);
                const struct
                {
                    bool available;
                    const char *name;
                } required[] = {
                    {systemVersion >= 12 || Allocate != nullptr, "platform operator new (_Znwm)"},
                    {Deallocate != nullptr, "platform operator delete (_ZdlPv)"},
                    {RefBase__DecStrong != nullptr, "RefBase::decStrong"},
                    {String8__Constructor != nullptr, "String8 constructor"},
                    {String8__Destructor != nullptr, "String8 destructor"},
                    {hasClientLifetime, "SurfaceComposerClient::getDefault (legacy: constructor + incStrong)"},
                    {SurfaceControl__GetSurface != nullptr, "SurfaceControl::getSurface (const/non-const)"},
                    {SurfaceControl__DisConnect != nullptr, "SurfaceControl::disconnect"},
                    {hasTransactionLifetime, "ASurfaceTransaction_create/delete (legacy: Transaction C2 + D1/D2)"},
                    {SurfaceComposerClient__Transaction__SetLayer != nullptr, "Transaction::setLayer"},
                    {hasLayerMetadata, "LayerMetadata constructor"},
                    {systemVersion < 12 || LayerMetadata__setInt32 != nullptr, "LayerMetadata::setInt32"},
                    {hasSurfaceCreate, "createSurface (legacy/gui value/gui const reference)"},
                    {hasDisplayToken, "display token (internal or physical IDs+token)"},
                    {hasDisplayInfo, systemVersion >= 11 ? "getDisplayState" : "getDisplayInfo"},
                    {hasTrustedOverlay, "Transaction::setTrustedOverlay"},
                    {hasApply, "Transaction::apply(bool) or apply(bool,bool)"},
                };
                initSuccess = true;
                for (const auto &entry : required)
                {
                    if (entry.available) continue;
                    initSuccess = false;
                    LS_LOGE_TAG("Surface", "Android %zu (SDK %d) 缺少必需 ABI: %s", systemVersion, sdk, entry.name);
                }
            }

            Functionals(const Functionals &) = delete;
            Functionals &operator=(const Functionals &) = delete;
            ~Functionals()
            {
                if (libandroid) dlclose(libandroid);
                if (libgui) dlclose(libgui);
                if (libutils) dlclose(libutils);
            }
        };

        struct String8
        {
            // 已核对的 12–17 String8 只有一个字符串指针；保留对齐余量，由平台管理字符串。
            alignas(std::max_align_t) char data[1024];

            const Functionals &api;
            String8(const Functionals &api, const char *value) : api(api)
            {
                api.String8__Constructor(data, value);
            }
            String8(const String8 &) = delete;
            String8 &operator=(const String8 &) = delete;

            ~String8()
            {
                api.String8__Destructor(data);
            }
        };

        struct LayerMetadata
        {
            // 12–17 均为 Parcelable + unordered_map；与 Transaction 不同，始终有虚析构。
            // 不在本程序中构造/析构 STL 成员，值参数的隐式引用由下方 ABI 桥传入。
            alignas(std::max_align_t) char data[1024];
            bool valid;

            const Functionals &api;
            explicit LayerMetadata(const Functionals &api) : valid(api.systemVersion >= 10), api(api)
            {
                if (valid) api.LayerMetadata__Constructor(data);
            }

            LayerMetadata(const LayerMetadata &) = delete;
            LayerMetadata &operator=(const LayerMetadata &) = delete;

            ~LayerMetadata()
            {
                if (!valid) return;
                void **vtable;
                std::memcpy(&vtable, data, sizeof(vtable));
                reinterpret_cast<void (*)(void *)>(vtable[0])(data);
            }
        };

        struct SurfaceControl
        {
            const Functionals *api = nullptr;
            void *data = nullptr;
            Surface *surface = nullptr;

            SurfaceControl() = default;
            SurfaceControl(const Functionals &api, void *data) : api(&api), data(data)
            {
            }
            SurfaceControl(const SurfaceControl &) = delete;
            SurfaceControl &operator=(const SurfaceControl &) = delete;
            SurfaceControl(SurfaceControl &&other) noexcept : api(other.api), data(std::exchange(other.data, nullptr)), surface(std::exchange(other.surface, nullptr))
            {
            }

            void Release()
            {
                if (!data) return;
                if (surface) api->RefBase__DecStrong(surface, this);
                api->SurfaceControl__DisConnect(data);
                api->RefBase__DecStrong(data, this);
                data = nullptr;
                surface = nullptr;
            }
            SurfaceControl &operator=(SurfaceControl &&other) noexcept
            {
                if (this == &other) return *this;
                Release();
                api = other.api;
                data = std::exchange(other.data, nullptr);
                surface = std::exchange(other.surface, nullptr);
                return *this;
            }
            ~SurfaceControl()
            {
                Release();
            }
        };

        struct SurfaceComposerClientTransaction
        {
            void *data = nullptr;

            const Functionals &api;
            explicit SurfaceComposerClientTransaction(const Functionals &api) : api(api)
            {
                if (api.NativeTransactionCreate && api.NativeTransactionDelete)
                {
                    data = api.NativeTransactionCreate();
                    if (!data) throw std::bad_alloc();
                }
                else
                {
                    data = api.Allocate(1024);
                    if (!data) throw std::bad_alloc();
                    try
                    {
                        api.SurfaceComposerClient__Transaction__Constructor(data);
                    }
                    catch (...)
                    {
                        api.Deallocate(data);
                        throw;
                    }
                }
            }
            SurfaceComposerClientTransaction(const SurfaceComposerClientTransaction &) = delete;
            SurfaceComposerClientTransaction &operator=(const SurfaceComposerClientTransaction &) = delete;
            ~SurfaceComposerClientTransaction()
            {
                if (api.NativeTransactionCreate && api.NativeTransactionDelete) api.NativeTransactionDelete(static_cast<ASurfaceTransaction *>(data));
                else
                {
                    api.SurfaceComposerClient__Transaction__Destructor(data);
                    api.Deallocate(data);
                }
            }

            int32_t Apply()
            {
                int status = 0;
                if (api.SurfaceComposerClient__Transaction__Apply) status = api.SurfaceComposerClient__Transaction__Apply(data, false, true);
                else status = api.SurfaceComposerClient__Transaction__ApplyLegacy(data, false);
                return status;
            }
        };

        struct SurfaceComposerClient
        {
            const Functionals &api;
            void *data = nullptr;
            StrongPointer<void> displayToken{};

            explicit SurfaceComposerClient(const Functionals &api) : api(api)
            {
                if (!api.initSuccess) throw std::runtime_error("SurfaceComposerClient ABI 不完整");
                if (api.SurfaceComposerClient__GetDefault)
                {
                    // getDefault 已返回持有强引用的 sp；不能再 incStrong，也不能 dispose 共享实例。
                    data = api.SurfaceComposerClient__GetDefault().pointer;
                    if (!data) throw std::runtime_error("SurfaceComposerClient::getDefault 返回空客户端");
                }
                else
                {
                    // 仅为 12 之前的旧接口保留；initSuccess 不允许目标 12–17 走固定大小回退。
                    data = api.Allocate(1024);
                    if (!data) throw std::bad_alloc();
                    try
                    {
                        api.SurfaceComposerClient__Constructor(data);
                    }
                    catch (...)
                    {
                        api.Deallocate(data);
                        data = nullptr;
                        throw;
                    }
                    try
                    {
                        api.RefBase__IncStrong(data, this);
                    }
                    catch (...)
                    {
                        api.RefBase__DecStrong(data, this);
                        data = nullptr;
                        throw;
                    }
                }
            }
            SurfaceComposerClient(const SurfaceComposerClient &) = delete;
            SurfaceComposerClient &operator=(const SurfaceComposerClient &) = delete;
            ~SurfaceComposerClient()
            {
                // 与平台 sp<IBinder> 析构等价，但不要求 inline 模板实例导出。
                if (displayToken.pointer)
                {
                    api.RefBase__DecStrong(detail::BinderRefBase(displayToken.pointer), &displayToken);
                    displayToken.pointer = nullptr;
                }
                if (data) api.RefBase__DecStrong(data, this);
            }

            SurfaceControl CreateSurface(const char *name, int32_t width, int32_t height, bool skipScrenshot, uint32_t windowFlags, bool trustedOverlay, int32_t windowType)
            {
                void *parentHandle = nullptr;
                void *fakeParentHandleForBinder = nullptr;
                String8 windowName(api, name);
                LayerMetadata layerMetadata(api);

                if (windowType >= 0 && layerMetadata.valid && api.LayerMetadata__setInt32) api.LayerMetadata__setInt32(layerMetadata.data, 2u, windowType);
                if (skipScrenshot && (api.systemVersion == 10 || api.systemVersion == 11))
                {
                    if (!api.LayerMetadata__setInt32) return {};
                    api.LayerMetadata__setInt32(layerMetadata.data, 2u, 441731);
                }
                uint32_t flags = windowFlags;
                if (skipScrenshot && api.systemVersion >= 12)
                {
                    flags |= 0x40;
                }

                if (12 <= api.systemVersion)
                {
                    parentHandle = &fakeParentHandleForBinder;
                }

                StrongPointer<void> result;
                if (api.systemVersion == 9)
                {
                    result = api.SurfaceComposerClient__CreateSurface_and9(data, windowName.data, width, height, 1, flags, parentHandle, skipScrenshot ? 441731 : windowType, -1);
                }
                else if (api.SurfaceComposerClient__CreateSurfaceWithMetadataRef)
                {
                    result = api.SurfaceComposerClient__CreateSurfaceWithMetadataRef(data, windowName.data, width, height, 1, static_cast<int32_t>(flags), parentHandle, layerMetadata.data, nullptr);
                }
                else if (api.SurfaceComposerClient__CreateSurfaceWithGuiMetadata)
                {
                    // AArch64 非平凡值参数按隐式引用传递，参数析构由调用方负责。
                    // 平台可 move 此实例；仅由 layerMetadata 析构一次，不重复销毁或按 NDK STL 释放。
                    result = api.SurfaceComposerClient__CreateSurfaceWithGuiMetadata(data, windowName.data, width, height, 1, static_cast<int32_t>(flags), parentHandle, layerMetadata.data, nullptr);
                }
                else if (api.systemVersion >= 10)
                {
                    result = api.SurfaceComposerClient__CreateSurface(data, windowName.data, width, height, 1, flags, parentHandle, layerMetadata.data, nullptr);
                }

                SurfaceControl control(api, result.pointer);
                if (12 <= api.systemVersion && result.pointer != nullptr)
                {
                    SurfaceComposerClientTransaction transaction(api);
                    api.SurfaceComposerClient__Transaction__SetTrustedOverlay(transaction.data, result, trustedOverlay);
                    if (transaction.Apply() != 0) return {};
                }
                return control;
            }

            int GetDisplayInfo(detail::ui::DisplayState *displayInfo)
            {
                int status = 0;
                if (!displayInfo) return status = -EINVAL;
                if (!displayToken.pointer)
                {
                    // 按实际导出选路径；OEM 回移接口时 SDK 号不决定符号存在性。
                    if (api.SurfaceComposerClient__GetInternalDisplayToken) displayToken = api.SurfaceComposerClient__GetInternalDisplayToken();
                    if (!displayToken.pointer && api.SurfaceComposerClient__GetPhysicalDisplayIds && api.SurfaceComposerClient__GetPhysicalDisplayToken)
                    {
                        const auto ids = api.SurfaceComposerClient__GetPhysicalDisplayIds();
                        struct DisplayIdsGuard
                        {
                            const Functionals &api;
                            detail::ui::PhysicalDisplayId *data;
                            ~DisplayIdsGuard()
                            {
                                if (data) api.Deallocate(data);
                            }
                        } guard{api, ids.begin};
                        if (ids.begin && ids.begin != ids.end) displayToken = api.SurfaceComposerClient__GetPhysicalDisplayToken(*ids.begin);
                    }
                    if (!displayToken.pointer && api.SurfaceComposerClient__GetBuiltInDisplay) displayToken = api.SurfaceComposerClient__GetBuiltInDisplay(detail::ui::DisplayType::DisplayIdMain);
                    if (!displayToken.pointer) return status = -ENODEV;
                }
                if (api.systemVersion >= 11)
                {
                    status = api.SurfaceComposerClient__GetDisplayState(displayToken, displayInfo);
                }
                else
                {
                    detail::ui::DisplayInfo legacy{};
                    status = api.SurfaceComposerClient__GetDisplayInfo(displayToken, &legacy);
                    if (status != 0) return status;
                    displayInfo->layerStackSpaceRect.width = legacy.w;
                    displayInfo->layerStackSpaceRect.height = legacy.h;
                    displayInfo->orientation = static_cast<detail::ui::Rotation>(legacy.orientation);
                }
                return status;
            }
        };

    public:
        struct DisplayInfo
        {
            int32_t orientation;
            int32_t width;
            int32_t height;
        };

    private:
        Functionals api;
        mutable SurfaceComposerClient composer{api};
        std::unordered_map<ANativeWindow *, SurfaceControl> windows;

    public:
        enum class DisplayAxes
        {
            ShortSideFirst,
            Natural,
            LayerStack
        };

        DisplayInfo GetDisplayInfo(DisplayAxes axes = DisplayAxes::ShortSideFirst) const
        {
            detail::ui::DisplayState displayInfo{};
            if (composer.GetDisplayInfo(&displayInfo) != 0) return {};
            auto [width, height] = displayInfo.layerStackSpaceRect;
            const int orientation = static_cast<int>(displayInfo.orientation);
            if (width <= 0 || height <= 0 || orientation < 0 || orientation > 3) return {};
            if (axes == DisplayAxes::LayerStack) return {orientation, width, height};
            if (axes == DisplayAxes::ShortSideFirst && width > height) std::swap(width, height);
            if (orientation == 1 || orientation == 3) std::swap(width, height);
            return {orientation, width, height};
        }

        ANativeWindow *Create(const char *name, int32_t width, int32_t height, bool preventCapture, int32_t windowType = -1)
        {
            if (width == -1 || height == -1)
            {
                detail::ui::DisplayState displayInfo{};
                if (composer.GetDisplayInfo(&displayInfo) == 0)
                {
                    width = displayInfo.layerStackSpaceRect.width;
                    height = displayInfo.layerStackSpaceRect.height;
                }
            }
            if (width <= 0) width = 1080;
            if (height <= 0) height = 2340;

            auto surfaceControl = composer.CreateSurface(name, width, height, preventCapture, 0, true, windowType);

            if (!surfaceControl.data) return nullptr;
            const auto surface = api.SurfaceControl__GetSurface(surfaceControl.data);
            if (!surface.pointer)
            {
                LS_LOGE_TAG("Surface", "无法从 SurfaceControl 获取 Surface");
                return nullptr;
            }
            surfaceControl.surface = surface.pointer;
            auto nativeWindow = NativeWindow(surface.pointer);
            if (!windows.try_emplace(nativeWindow, std::move(surfaceControl)).second) return nullptr;
            return nativeWindow;
        }

        void Destroy(ANativeWindow *nativeWindow)
        {
            windows.erase(nativeWindow);
        }

        SurfaceControlManager() = default;
        SurfaceControlManager(const SurfaceControlManager &) = delete;
        SurfaceControlManager &operator=(const SurfaceControlManager &) = delete;
        ~SurfaceControlManager() = default;
    };

    inline std::unique_ptr<SurfaceControlManager> gSurfaceControl = nullptr;
} // namespace android

#undef ResolveMethod
#endif // SURFACE_CONTROL_MANAGER_H
