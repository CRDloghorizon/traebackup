#include "aicpu_params.h"

#include "hcomm_primitives.h"

extern "C" {
__attribute__((weak)) int32_t HcommWriteOnThread(
    ThreadHandle thread, ChannelHandle channel, void* dst, const void* src,
    uint64_t len);
__attribute__((weak)) int32_t HcommReadOnThread(
    ThreadHandle thread, ChannelHandle channel, void* dst, const void* src,
    uint64_t len);
__attribute__((weak)) int32_t HcommChannelDrainOnThread(
    ThreadHandle thread, ChannelHandle channel);
__attribute__((weak)) int32_t HcommChannelFenceOnThread(
    ThreadHandle thread, ChannelHandle channel);
}

namespace {

constexpr int32_t kNotSupport = 5;

uint32_t finish(HcommProbeAicpuParam* param, int32_t rc) {
    if (param == nullptr || param->status_addr == 0) return 1;
    *reinterpret_cast<int32_t*>(static_cast<uintptr_t>(param->status_addr)) = rc;
    return 0;
}

}  // namespace

extern "C" uint32_t HcommProbeAicpuWrite(HcommProbeAicpuParam* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommWriteOnThread == nullptr
                           ? kNotSupport
                           : HcommWriteOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel),
                                 reinterpret_cast<void*>(
                                     static_cast<uintptr_t>(param->dst)),
                                 reinterpret_cast<const void*>(
                                     static_cast<uintptr_t>(param->src)),
                                 param->len);
    return finish(param, rc);
}

extern "C" uint32_t HcommProbeAicpuRead(HcommProbeAicpuParam* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommReadOnThread == nullptr
                           ? kNotSupport
                           : HcommReadOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel),
                                 reinterpret_cast<void*>(
                                     static_cast<uintptr_t>(param->dst)),
                                 reinterpret_cast<const void*>(
                                     static_cast<uintptr_t>(param->src)),
                                 param->len);
    return finish(param, rc);
}

extern "C" uint32_t HcommProbeAicpuDrain(HcommProbeAicpuParam* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommChannelDrainOnThread == nullptr
                           ? kNotSupport
                           : HcommChannelDrainOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel));
    return finish(param, rc);
}

extern "C" uint32_t HcommProbeAicpuFence(HcommProbeAicpuParam* param) {
    if (param == nullptr) return 1;
    const int32_t rc = HcommChannelFenceOnThread == nullptr
                           ? kNotSupport
                           : HcommChannelFenceOnThread(
                                 static_cast<ThreadHandle>(param->thread),
                                 static_cast<ChannelHandle>(param->channel));
    return finish(param, rc);
}
