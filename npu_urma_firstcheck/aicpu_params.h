#ifndef HCOMM_PROBE_AICPU_PARAMS_H_
#define HCOMM_PROBE_AICPU_PARAMS_H_

#include <cstdint>

struct HcommProbeAicpuParam {
    uint64_t thread;
    uint64_t channel;
    uint64_t dst;
    uint64_t src;
    uint64_t len;
    uint64_t status_addr;
};

#endif  // HCOMM_PROBE_AICPU_PARAMS_H_
