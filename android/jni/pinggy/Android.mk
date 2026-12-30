LOCAL_PATH := $(call my-dir)
PINGGY_SOURCE := $(LOCAL_PATH)/.deps/libpinggy/src
PINGGY_TLS := $(LOCAL_PATH)/.deps/openssl

include $(CLEAR_VARS)
LOCAL_MODULE := pinggy_crypto
LOCAL_SRC_FILES := .deps/openssl/lib/libcrypto.a
LOCAL_EXPORT_C_INCLUDES := $(PINGGY_TLS)/include
include $(PREBUILT_STATIC_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := pinggy_ssl
LOCAL_SRC_FILES := .deps/openssl/lib/libssl.a
LOCAL_EXPORT_C_INCLUDES := $(PINGGY_TLS)/include
LOCAL_STATIC_LIBRARIES := pinggy_crypto
include $(PREBUILT_STATIC_LIBRARY)

include $(CLEAR_VARS)
LOCAL_MODULE := pinggy_sdk
LOCAL_SRC_FILES := $(addprefix .deps/libpinggy/src/, \
    common/platform/Log.cc common/platform/SharedPtr.cc \
    common/platform/network.c common/platform/networkaddresses.c common/platform/platform_nix.c \
    common/utils/NetworkStreamer.cc common/utils/Utils.cc common/utils/UtilsJson.cc \
    common/utils/CertificateFileDetail.cc common/utils/RawData.cc common/utils/StringUtils.cc \
    common/utils/Semaphore.cc common/utils/TunnelCommon.cc \
    common/poll/PinggyPoll.cc common/poll/PinggyPollGeneric.cc common/poll/PollableFD.cc common/poll/PinggyPollLinux.cc \
    common/net/AddressCache.cc common/net/ConnectionListener.cc common/net/ConnectionProperties.cc \
    common/net/DummyConnection.cc common/net/NetworkConnection.cc common/net/SslConnectionListener.cc \
    common/net/SslNetworkConnection.cc common/net/UdpConnection.cc common/net/SslNetConnBio.cc \
    protocol/Channel.cc protocol/ChannelConnectionForwarder.cc protocol/Schema.cc \
    protocol/Session.cc protocol/SessionFeatures.cc protocol/transport/Deserialization.cc \
    protocol/transport/PathRegistry.cc protocol/transport/Serialization.cc \
    protocol/transport/TransportManager.cc protocol/transport/PinggyValue.cc \
    sdk/Sdk.cc sdk/SdkConfig.cc sdk/SdkChannelWraper.cc sdk/Pinggy_c.cc)
LOCAL_C_INCLUDES := $(PINGGY_SOURCE)/common $(PINGGY_SOURCE)/protocol $(PINGGY_SOURCE)/sdk $(PINGGY_SOURCE)/third-party
LOCAL_EXPORT_C_INCLUDES := $(PINGGY_SOURCE)/sdk
LOCAL_CFLAGS := -O2 -D_GNU_SOURCE -D__LIBPINGGY__ -D__NOEXPORT_PINGGY_DLL__ -DLOG_LEVEL=LogLevelError
LOCAL_CPPFLAGS := -std=c++17 -fexceptions -frtti -include $(LOCAL_PATH)/android_platform.h
LOCAL_STATIC_LIBRARIES := pinggy_ssl pinggy_crypto
include $(BUILD_STATIC_LIBRARY)