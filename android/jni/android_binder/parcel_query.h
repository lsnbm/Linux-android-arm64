#pragma once

#include "binder_api.h"
#include <cerrno>

namespace android_binder
{
    // 一次同步事务的 Parcel 所有者；不提供 Binder 本身不存在的取消/超时保证。
    struct ParcelQuery
    {
        std::shared_ptr<const BinderApi> api = BinderApi::shared();
        AParcel *input = nullptr;
        AParcel *output = nullptr;
        ParcelQuery() = default;
        ParcelQuery(const ParcelQuery &) = delete;
        ParcelQuery &operator=(const ParcelQuery &) = delete;
        ~ParcelQuery()
        {
            if (input) api->deleteParcel(input);
            if (output) api->deleteParcel(output);
        }

        // 返回传输/解析状态，远端异常单独返回，交给调用方按服务语义处理。
        binder_status_t send(AIBinder *service, transaction_code_t code, binder_exception_t &exception)
        {
            exception = EX_NONE;
            if (!api->canTransact()) return -ENOSYS;
            binder_status_t status = api->transact(service, code, &input, &output, 0);
            if (status) return status;
            if (!output) return STATUS_UNEXPECTED_NULL;
            AStatus *reply = nullptr;
            status = api->readStatus(output, &reply);
            if (!status && !reply) status = STATUS_UNEXPECTED_NULL;
            if (!status) exception = api->exception(reply);
            if (reply) api->deleteStatus(reply);
            return status;
        }
    };
} // namespace android_binder