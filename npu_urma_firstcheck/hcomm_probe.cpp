// Standalone first-check probe for the TENT npu_urma backend.
//
// It validates the assumptions the backend was written against, on a real
// 950/960 NPU host, without building TENT:
//
//   [ITEM1] Host NBI and AICPU_TS OnThread read/write with payload checks
//   [ITEM2] memory registered AFTER the channel became ready is (or is not)
//           visible to the peer
//   [ITEM3] HcommChannelGetStatus poll count / elapsed time / status codes,
//           and whether the server listen port collides with the HCCL range
//   [ITEM4] HcommEndpointGetListenPort on device and host endpoints, and what
//           exchangeAllMems exposes through HcommChannelGetRemoteMems
//   [ITEM5] EID byte-6 decoding (port group / die / port) and the scale-out
//           mask, compared against the raw driver output
//   [ITEM6] the hand-written dcmiv2_* / dsmi 62,3 signatures and struct
//           layouts used by driver_probe actually work
//   [ITEM7] cancellation semantics: HcommThreadAbort with thread == 0
//
// Build (see run_firstcheck.sh):
//   g++ -std=c++17 hcomm_probe.cpp -I<hcomm include> -L<hcomm lib> \
//       -lhcomm -lascendcl -ldl -lpthread -o hcomm_probe
//
// Usage:
//   hcomm_probe env
//   hcomm_probe eid [--device <user_dev_id>]
//   hcomm_probe server <oob_port> <channel_name> [--placement device|host]
//                    [--eid <32hex>] [--device <user_dev_id>]
//                    [--allow-first-eid] [--host-route]
//   hcomm_probe client <oob_host> <oob_port> <channel_name>
//                    [--placement device|host] [--eid <32hex>]
//                    [--device <user_dev_id>] [--allow-first-eid] [--host-route]

#include <dlfcn.h>
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "acl/acl_rt.h"
#include "aicpu_params.h"
#include "hcomm_channel.h"
#include "hcomm_primitives.h"
#include "hcomm_res.h"

namespace {

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

std::string g_prefix;

void say(const std::string& line) {
    std::printf("%s %s\n", g_prefix.c_str(), line.c_str());
    std::fflush(stdout);
}

void item(int number, const std::string& line) {
    std::printf("[ITEM%d] %s\n", number, line.c_str());
    std::fflush(stdout);
}

// Progress marker printed right before a call that may block, so the last log
// line identifies the stuck call.
void entering(const char* what) {
    std::printf("%s -> %s\n", g_prefix.c_str(), what);
    std::fflush(stdout);
}

// hcomm drain/fence and the OOB socket have no timeout of their own; a peer
// that never completes must not hang the whole run.
void watchdogHandler(int) {
    const char message[] =
        "[probe] WATCHDOG: no progress within the timeout, aborting\n";
    const ssize_t written = ::write(STDERR_FILENO, message, sizeof(message) - 1);
    (void)written;
    ::_exit(124);
}

void armWatchdog(unsigned seconds) {
    std::signal(SIGALRM, watchdogHandler);
    ::alarm(seconds);
}

void setSocketTimeout(int fd, int seconds) {
    timeval tv{};
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

class AicpuLauncher {
   public:
    ~AicpuLauncher() { shutdown(); }

    int32_t initialize() {
        const char* json_path = std::getenv("HCOMM_PROBE_AICPU_JSON");
        if (json_path == nullptr || json_path[0] == '\0') return -1;
        aclrtBinaryLoadOptions options{};
        aclrtBinaryLoadOption option{};
        option.type = ACL_RT_BINARY_LOAD_OPT_CPU_KERNEL_MODE;
        option.value.cpuKernelMode = 0;
        options.numOpt = 1;
        options.options = &option;
        int32_t rc = aclrtBinaryLoadFromFile(json_path, &options, &binary_);
        if (rc != ACL_SUCCESS) return fail("aclrtBinaryLoadFromFile", rc);
        if ((rc = aclrtBinaryGetFunction(binary_, "HcommProbeAicpuWrite",
                                         &write_)) != ACL_SUCCESS ||
            (rc = aclrtBinaryGetFunction(binary_, "HcommProbeAicpuRead",
                                         &read_)) != ACL_SUCCESS ||
            (rc = aclrtBinaryGetFunction(binary_, "HcommProbeAicpuDrain",
                                         &drain_)) != ACL_SUCCESS ||
            (rc = aclrtBinaryGetFunction(binary_, "HcommProbeAicpuFence",
                                         &fence_)) != ACL_SUCCESS) {
            return fail("aclrtBinaryGetFunction", rc);
        }
        if ((rc = aclrtCreateStream(&stream_)) != ACL_SUCCESS) {
            return fail("aclrtCreateStream", rc);
        }
        if ((rc = aclrtSetStreamFailureMode(stream_, ACL_STOP_ON_FAILURE)) !=
            ACL_SUCCESS) {
            return fail("aclrtSetStreamFailureMode", rc);
        }
        if ((rc = aclrtMalloc(&status_, sizeof(int32_t),
                              ACL_MEM_MALLOC_NORMAL_ONLY)) != ACL_SUCCESS) {
            return fail("aclrtMalloc(status)", rc);
        }
        item(1, std::string("AICPU kernel launcher initialized json=") +
                    json_path);
        return 0;
    }

    int32_t write(ThreadHandle thread, ChannelHandle channel, void* dst,
                  const void* src, uint64_t len) {
        return execute(write_, thread, channel, dst, src, len);
    }

    int32_t read(ThreadHandle thread, ChannelHandle channel, void* dst,
                 const void* src, uint64_t len) {
        return execute(read_, thread, channel, dst, src, len);
    }

    int32_t drain(ThreadHandle thread, ChannelHandle channel) {
        return execute(drain_, thread, channel, nullptr, nullptr, 0);
    }

    int32_t fence(ThreadHandle thread, ChannelHandle channel) {
        return execute(fence_, thread, channel, nullptr, nullptr, 0);
    }

   private:
    int32_t fail(const char* what, int32_t rc) {
        item(1, std::string("AICPU launcher ") + what +
                    " rc=" + std::to_string(rc) + " result=FAIL");
        shutdown();
        return rc == 0 ? -1 : rc;
    }

    int32_t execute(aclrtFuncHandle function, ThreadHandle thread,
                    ChannelHandle channel, void* dst, const void* src,
                    uint64_t len) {
        if (function == nullptr || stream_ == nullptr || status_ == nullptr) {
            return -1;
        }
        int32_t rc = aclrtMemset(status_, sizeof(int32_t), 0xFF,
                                 sizeof(int32_t));
        if (rc != ACL_SUCCESS) return fail("aclrtMemset(status)", rc);
        HcommProbeAicpuParam param{
            static_cast<uint64_t>(thread), static_cast<uint64_t>(channel),
            reinterpret_cast<uint64_t>(dst),
            reinterpret_cast<uint64_t>(src), len,
            reinterpret_cast<uint64_t>(status_)};
        aclrtArgsHandle args = nullptr;
        if ((rc = aclrtKernelArgsInit(function, &args)) != ACL_SUCCESS) {
            return fail("aclrtKernelArgsInit", rc);
        }
        aclrtParamHandle param_handle = nullptr;
        if ((rc = aclrtKernelArgsAppend(args, &param, sizeof(param),
                                        &param_handle)) != ACL_SUCCESS ||
            (rc = aclrtKernelArgsFinalize(args)) != ACL_SUCCESS) {
            return fail("aclrtKernelArgsAppend/Finalize", rc);
        }
        entering("aclrtLaunchKernelWithConfig (AICPU data case)");
        if ((rc = aclrtLaunchKernelWithConfig(function, 1, stream_, nullptr,
                                              args, nullptr)) != ACL_SUCCESS) {
            return fail("aclrtLaunchKernelWithConfig", rc);
        }
        if ((rc = aclrtSynchronizeStream(stream_)) != ACL_SUCCESS) {
            return fail("aclrtSynchronizeStream", rc);
        }
        int32_t native_rc = -1;
        if ((rc = aclrtMemcpy(&native_rc, sizeof(native_rc), status_,
                              sizeof(native_rc), ACL_MEMCPY_DEVICE_TO_HOST)) !=
            ACL_SUCCESS) {
            return fail("aclrtMemcpy(status)", rc);
        }
        if (native_rc == -1) {
            return fail("AICPU kernel did not publish a result", native_rc);
        }
        return native_rc;
    }

    void shutdown() {
        if (status_ != nullptr) {
            (void)aclrtFree(status_);
            status_ = nullptr;
        }
        if (stream_ != nullptr) {
            (void)aclrtSynchronizeStream(stream_);
            (void)aclrtDestroyStream(stream_);
            stream_ = nullptr;
        }
        if (binary_ != nullptr) {
            (void)aclrtBinaryUnLoad(binary_);
            binary_ = nullptr;
        }
        write_ = nullptr;
        read_ = nullptr;
        drain_ = nullptr;
        fence_ = nullptr;
    }

    aclrtBinHandle binary_{nullptr};
    aclrtFuncHandle write_{nullptr};
    aclrtFuncHandle read_{nullptr};
    aclrtFuncHandle drain_{nullptr};
    aclrtFuncHandle fence_{nullptr};
    aclrtStream stream_{nullptr};
    void* status_{nullptr};
};

std::unique_ptr<AicpuLauncher> g_aicpu_launcher;

AicpuLauncher* aicpuLauncher() {
    if (!g_aicpu_launcher) {
        auto launcher = std::make_unique<AicpuLauncher>();
        if (launcher->initialize() != 0) return nullptr;
        g_aicpu_launcher = std::move(launcher);
    }
    return g_aicpu_launcher.get();
}

int32_t dataWrite(ThreadHandle thread, ChannelHandle channel, void* dst,
                  const void* src, uint64_t len) {
    if (thread == 0) return HcommWriteNbiOnThread(thread, channel, dst, src, len);
    auto* launcher = aicpuLauncher();
    return launcher == nullptr ? -1 : launcher->write(thread, channel, dst, src, len);
}

int32_t dataRead(ThreadHandle thread, ChannelHandle channel, void* dst,
                 const void* src, uint64_t len) {
    if (thread == 0) return HcommReadNbiOnThread(thread, channel, dst, src, len);
    auto* launcher = aicpuLauncher();
    return launcher == nullptr ? -1 : launcher->read(thread, channel, dst, src, len);
}

int32_t dataDrain(ThreadHandle thread, ChannelHandle channel) {
    if (thread == 0) return HcommChannelDrainOnThread(thread, channel);
    auto* launcher = aicpuLauncher();
    return launcher == nullptr ? -1 : launcher->drain(thread, channel);
}

int32_t dataFence(ThreadHandle thread, ChannelHandle channel) {
    if (thread == 0) return HcommChannelFenceOnThread(thread, channel);
    auto* launcher = aicpuLauncher();
    return launcher == nullptr ? -1 : launcher->fence(thread, channel);
}

uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint8_t patternByte(size_t i, size_t seed) {
    return static_cast<uint8_t>((i * 7 + seed * 131 + (i >> 12)) & 0xff);
}

std::string eidToHex(const uint8_t eid[16]) {
    static const char kDigits[] = "0123456789abcdef";
    std::string text;
    for (int i = 0; i < 16; ++i) {
        text.push_back(kDigits[(eid[i] >> 4) & 0x0F]);
        text.push_back(kDigits[eid[i] & 0x0F]);
    }
    return text;
}

bool hexToEid(const std::string& text, uint8_t eid[16]) {
    std::string digits;
    for (char c : text) {
        if (c == ':' || c == ' ' || c == '-') continue;
        digits.push_back(c);
    }
    if (digits.size() != 32) return false;
    auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (int i = 0; i < 16; ++i) {
        const int high = value(digits[i * 2]);
        const int low = value(digits[i * 2 + 1]);
        if (high < 0 || low < 0) return false;
        eid[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

// Same rules as tent/src/transport/npu_urma/driver_probe.cpp.
struct EidInfo {
    int die{-1};
    int port{-1};
    bool port_group{false};
    bool scale_out{false};
};

EidInfo decodeEid(const uint8_t eid[16]) {
    EidInfo info;
    const uint8_t byte6 = eid[5];
    const uint8_t high = static_cast<uint8_t>(byte6 >> 4);
    const uint8_t low = static_cast<uint8_t>(byte6 & 0x0F);
    info.port = low;
    info.die = (high & 0x4) != 0 ? 1 : 0;
    info.port_group = high == 0x3 || high == 0x7;
    if (info.port == 0x3F) info.port_group = true;
    info.scale_out = (eid[7] & 0xC0) == 0x80;
    return info;
}

// ---------------------------------------------------------------------------
// driver symbols: identical signatures and layouts to driver_probe.cpp, so a
// mismatch here means the backend's hand-written declarations are wrong.
// ---------------------------------------------------------------------------

struct DcmiUrmaEid {
    union {
        uint8_t raw[16];
        struct {
            uint64_t subnet_prefix;
            uint64_t interface_id;
        } in6;
    };
};

struct DcmiUrmaEidInfo {
    DcmiUrmaEid eid;
    uint32_t eid_index;
};

struct DcmiSpodInfo {
    uint32_t sdid;
    uint32_t super_pod_size;
    uint32_t super_pod_id;
    uint32_t server_index;
    uint32_t chassis_id;
    uint32_t super_pod_type;
    uint32_t reserved[6];
};

struct DriverSymbols {
    void* dcmi{nullptr};
    void* dsmi{nullptr};
    int (*dcmi_init)(){nullptr};
    int (*dcmi_phy_to_dev)(unsigned int, unsigned int*){nullptr};
    int (*dcmi_urma_cnt)(unsigned int, unsigned int*){nullptr};
    int (*dcmi_eid_list)(unsigned int, unsigned int, void*, unsigned int*){nullptr};
    int (*dcmi_device_info)(unsigned int, unsigned int, unsigned int, void*,
                            unsigned int*){nullptr};
    int (*dcmi_mainboard)(unsigned int, unsigned int*){nullptr};
    int (*dsmi_device_info)(unsigned int, unsigned int, unsigned int, void*,
                            unsigned int*){nullptr};
};

DriverSymbols loadDrivers() {
    DriverSymbols symbols;
    symbols.dcmi = dlopen("libdcmi.so", RTLD_NOW | RTLD_LOCAL);
    if (symbols.dcmi == nullptr) {
        say(std::string("libdcmi.so not loadable: ") + dlerror());
    } else {
        symbols.dcmi_init = reinterpret_cast<int (*)()>(
            dlsym(symbols.dcmi, "dcmiv2_init"));
        symbols.dcmi_phy_to_dev =
            reinterpret_cast<int (*)(unsigned int, unsigned int*)>(
                dlsym(symbols.dcmi, "dcmiv2_get_dev_id_by_chip_phy_id"));
        if (symbols.dcmi_phy_to_dev == nullptr) {
            symbols.dcmi_phy_to_dev =
                reinterpret_cast<int (*)(unsigned int, unsigned int*)>(
                    dlsym(symbols.dcmi, "dcmiv2_get_dev_id_from_chip_phyid"));
        }
        symbols.dcmi_urma_cnt =
            reinterpret_cast<int (*)(unsigned int, unsigned int*)>(
                dlsym(symbols.dcmi, "dcmiv2_get_urma_device_cnt"));
        symbols.dcmi_eid_list =
            reinterpret_cast<int (*)(unsigned int, unsigned int, void*,
                                     unsigned int*)>(
                dlsym(symbols.dcmi, "dcmiv2_get_eid_list_by_urma_dev_index"));
        symbols.dcmi_device_info =
            reinterpret_cast<int (*)(unsigned int, unsigned int, unsigned int,
                                     void*, unsigned int*)>(
                dlsym(symbols.dcmi, "dcmiv2_get_device_info"));
        symbols.dcmi_mainboard =
            reinterpret_cast<int (*)(unsigned int, unsigned int*)>(
                dlsym(symbols.dcmi, "dcmiv2_get_mainboard_id"));
    }

    symbols.dsmi = dlopen("libdrvdsmi_host.so", RTLD_NOW | RTLD_LOCAL);
    if (symbols.dsmi == nullptr) {
        symbols.dsmi = dlopen(
            "/usr/local/Ascend/driver/lib64/driver/libdrvdsmi_host.so",
            RTLD_NOW | RTLD_LOCAL);
    }
    if (symbols.dsmi != nullptr) {
        symbols.dsmi_device_info =
            reinterpret_cast<int (*)(unsigned int, unsigned int, unsigned int,
                                     void*, unsigned int*)>(
                dlsym(symbols.dsmi, "dsmi_get_device_info"));
    }
    return symbols;
}

std::string runCommand(const std::string& command) {
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) return {};
    std::string output;
    char buffer[512];
    while (true) {
        const size_t read = std::fread(buffer, 1, sizeof(buffer), pipe);
        if (read == 0) break;
        output.append(buffer, read);
    }
    (void)pclose(pipe);
    return output;
}

struct DeviceEid {
    std::string hex;
    unsigned int urma_dev_index{0};
    uint32_t eid_index{0};
    EidInfo info{};
    int32_t phy_id{-1};
    int32_t logic_id{-1};
    unsigned int dev_id{0};
};

// Enumerates device-side EIDs exactly like driver_probe does.
std::vector<DeviceEid> enumerateDeviceEids(const DriverSymbols& symbols,
                                           int32_t user_dev_id) {
    std::vector<DeviceEid> result;
    if (symbols.dcmi_init == nullptr || symbols.dcmi_phy_to_dev == nullptr ||
        symbols.dcmi_urma_cnt == nullptr || symbols.dcmi_eid_list == nullptr) {
        say("DCMI symbols incomplete; cannot enumerate device EIDs");
        return result;
    }
    if (symbols.dcmi_init() != 0) {
        say("dcmiv2_init failed");
        return result;
    }

    int32_t logic_id = -1;
    if (aclrtGetLogicDevIdByUserDevId(user_dev_id, &logic_id) !=
        ACL_SUCCESS) {
        say("aclrtGetLogicDevIdByUserDevId failed");
        return result;
    }
    int32_t phy_id = -1;
    // driver_probe prefers aclrtGetPhyDevIdByUserDevId and falls back to the
    // logic-id variant; the probe uses the older symbol so it links on every
    // supported toolkit.
    if (aclrtGetPhyDevIdByLogicDevId(logic_id, &phy_id) != ACL_SUCCESS) {
        phy_id = -1;
    }
    if (phy_id < 0) {
        say("cannot resolve phy id");
        return result;
    }

    unsigned int dev_id = 0;
    if (symbols.dcmi_phy_to_dev(static_cast<unsigned int>(phy_id), &dev_id) !=
        0) {
        say("dcmiv2_get_dev_id_by_chip_phy_id failed");
        return result;
    }

    unsigned int urma_count = 0;
    if (symbols.dcmi_urma_cnt(dev_id, &urma_count) != 0) {
        say("dcmiv2_get_urma_device_cnt failed");
        return result;
    }

    for (unsigned int index = 0; index < urma_count; ++index) {
        DcmiUrmaEidInfo eids[32]{};
        unsigned int eid_count = 32;
        if (symbols.dcmi_eid_list(dev_id, index, eids, &eid_count) != 0) {
            // A missing UBG EID only invalidates this index. HIXL skips it and
            // keeps building endpoints from the remaining URMA devices.
            say("dcmiv2_get_eid_list_by_urma_dev_index failed for index " +
                std::to_string(index) + "; skip and continue");
            continue;
        }
        eid_count = std::min<unsigned int>(eid_count, 32);
        for (unsigned int i = 0; i < eid_count; ++i) {
            DeviceEid entry;
            entry.hex = eidToHex(eids[i].eid.raw);
            entry.urma_dev_index = index;
            entry.eid_index = eids[i].eid_index;
            entry.info = decodeEid(eids[i].eid.raw);
            entry.phy_id = phy_id;
            entry.logic_id = logic_id;
            entry.dev_id = dev_id;
            result.push_back(std::move(entry));
        }
    }
    return result;
}

struct HostEid {
    std::string device_name;
    std::string hex;
    bool port_group{false};
    bool link_up{false};
};

std::vector<HostEid> enumerateHostEids() {
    std::vector<HostEid> result;
    std::string output;
    for (const char* candidate :
         {"/usr/local/sbin/urma_admin", "/usr/local/bin/urma_admin",
          "/usr/sbin/urma_admin", "/usr/bin/urma_admin"}) {
        output = runCommand(std::string(candidate) + " show 2>/dev/null");
        if (!output.empty()) {
            say(std::string("using ") + candidate);
            break;
        }
    }
    if (output.empty()) {
        output = runCommand("urma_admin show 2>/dev/null");
        if (!output.empty()) say("using urma_admin from PATH");
    }
    if (output.empty()) {
        say("urma_admin show produced no output");
        return result;
    }

    size_t start = 0;
    while (start < output.size()) {
        size_t end = output.find('\n', start);
        if (end == std::string::npos) end = output.size();
        const std::string line = output.substr(start, end - start);
        start = end + 1;
        if (line.empty() || line.find("---") != std::string::npos) continue;
        if (line.find("num") != std::string::npos &&
            line.find("ubep_dev") != std::string::npos) {
            continue;
        }
        if (line.find("eid") == std::string::npos) continue;

        char num[64]{}, device[128]{}, tp[64]{}, eid_name[64]{},
            eid_value[128]{}, link[64]{};
        if (std::sscanf(line.c_str(), "%63s %127s %63s %63s %127s %63s", num,
                        device, tp, eid_name, eid_value, link) != 6) {
            continue;
        }
        uint8_t raw[16]{};
        if (!hexToEid(eid_value, raw)) continue;
        HostEid entry;
        entry.device_name = device;
        entry.hex = eidToHex(raw);
        entry.port_group = decodeEid(raw).port_group;
        entry.link_up = std::strcmp(link, "ACTIVE") == 0 ||
                        std::strcmp(link, "UP") == 0;
        result.push_back(std::move(entry));
    }
    return result;
}

// ---------------------------------------------------------------------------
// out-of-band rendezvous
// ---------------------------------------------------------------------------

int listenOob(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 1) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int connectOob(const std::string& host, uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// The server needs seconds to create its endpoint and register memory before
// it can talk, so the client must keep retrying instead of failing on the
// first refused connection.
int connectOobWithRetry(const std::string& host, uint16_t port,
                        int timeout_sec) {
    const uint64_t deadline =
        nowNs() + static_cast<uint64_t>(timeout_sec) * 1000000000ULL;
    while (true) {
        const int fd = connectOob(host, port);
        if (fd >= 0) return fd;
        if (nowNs() >= deadline) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

bool sendLine(int fd, const std::string& line) {
    const std::string payload = line + "\n";
    size_t sent = 0;
    while (sent < payload.size()) {
        const ssize_t n =
            ::send(fd, payload.data() + sent, payload.size() - sent, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recvLine(int fd, std::string& line) {
    line.clear();
    char c = 0;
    while (true) {
        const ssize_t n = ::recv(fd, &c, 1, 0);
        if (n <= 0) return !line.empty();
        if (c == '\n') return true;
        line.push_back(c);
    }
}

std::vector<std::string> splitWords(const std::string& line) {
    std::vector<std::string> words;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && line[i] == ' ') ++i;
        size_t j = i;
        while (j < line.size() && line[j] != ' ') ++j;
        if (j > i) words.push_back(line.substr(i, j - i));
        i = j;
    }
    return words;
}

void fillPattern(uint8_t* bytes, size_t length, size_t seed) {
    for (size_t i = 0; i < length; ++i) bytes[i] = patternByte(i, seed);
}

size_t countMismatches(const uint8_t* bytes, size_t length, size_t seed) {
    size_t mismatches = 0;
    for (size_t i = 0; i < length; ++i) {
        if (bytes[i] != patternByte(i, seed)) ++mismatches;
    }
    return mismatches;
}

// Runs one direction at a time. The source is prepared before a PREP barrier;
// the active side then posts and drains, and the receiving side verifies the
// payload before the next case can reuse either buffer.
bool runDataCase(bool is_write, bool local_active, const char* name,
                 size_t seed, int oob, ChannelHandle channel,
                 ThreadHandle thread, void* local_buffer,
                 uint64_t peer_address, bool local_device, size_t length,
                 std::vector<uint8_t>& staging) {
    const bool local_source = is_write ? local_active : !local_active;
    int32_t local_prepare_rc = 0;
    if (local_source) {
        if (local_device) {
            fillPattern(staging.data(), length, seed);
            local_prepare_rc = aclrtMemcpy(
                local_buffer, length, staging.data(), length,
                ACL_MEMCPY_HOST_TO_DEVICE);
        } else {
            fillPattern(static_cast<uint8_t*>(local_buffer), length, seed);
        }
    }

    if (!sendLine(oob, "PREP " + std::string(name) + " " +
                           std::to_string(local_prepare_rc))) {
        item(1, std::string(name) + " OOB PREP send failed result=FAIL");
        return false;
    }
    std::string line;
    if (!recvLine(oob, line)) {
        item(1, std::string(name) + " OOB PREP receive failed result=FAIL");
        return false;
    }
    auto parts = splitWords(line);
    if (parts.size() != 3 || parts[0] != "PREP" || parts[1] != name) {
        item(1, std::string(name) + " unexpected OOB PREP: " + line +
                    " result=FAIL");
        return false;
    }
    const int32_t peer_prepare_rc =
        static_cast<int32_t>(std::strtol(parts[2].c_str(), nullptr, 10));
    const int32_t source_prepare_rc =
        local_source ? local_prepare_rc : peer_prepare_rc;

    int32_t post_rc = 0;
    int32_t drain_rc = 0;
    int32_t fence_rc = 0;
    int32_t verify_copy_rc = 0;
    size_t mismatches = 0;

    auto verifyLocal = [&]() {
        const uint8_t* bytes = static_cast<const uint8_t*>(local_buffer);
        if (local_device) {
            verify_copy_rc = aclrtMemcpy(staging.data(), length, local_buffer,
                                         length, ACL_MEMCPY_DEVICE_TO_HOST);
            if (verify_copy_rc != ACL_SUCCESS) {
                mismatches = length;
                return;
            }
            bytes = staging.data();
        }
        mismatches = countMismatches(bytes, length, seed);
    };

    if (local_active) {
        item(1, std::string(name) + (is_write ? " WRITE" : " READ") +
                    " args thread=" + std::to_string(thread) +
                    " channel=" + std::to_string(channel) +
                    " local=" +
                    std::to_string(reinterpret_cast<uint64_t>(local_buffer)) +
                    " peer=" + std::to_string(peer_address) +
                    " len=" + std::to_string(length));
        const bool host_channel = thread == 0;
        const char* data_api =
            is_write
                ? (host_channel ? "HcommWriteNbiOnThread (data case)"
                                : "AICPU launch/HcommWriteOnThread (data case)")
                : (host_channel ? "HcommReadNbiOnThread (data case)"
                                : "AICPU launch/HcommReadOnThread (data case)");
        entering(data_api);
        if (is_write) {
            post_rc = dataWrite(thread, channel,
                                reinterpret_cast<void*>(peer_address),
                                reinterpret_cast<const void*>(local_buffer),
                                length);
        } else {
            post_rc = dataRead(thread, channel, local_buffer,
                               reinterpret_cast<const void*>(peer_address),
                               length);
        }
        drain_rc = dataDrain(thread, channel);
        fence_rc = dataFence(thread, channel);
    }

    if (is_write) {
        if (local_active) {
            if (!sendLine(oob, "POST " + std::string(name) + " " +
                                   std::to_string(post_rc) + " " +
                                   std::to_string(drain_rc) + " " +
                                   std::to_string(fence_rc)) ||
                !recvLine(oob, line)) {
                item(1, std::string(name) + " OOB write result failed result=FAIL");
                return false;
            }
            parts = splitWords(line);
            if (parts.size() != 4 || parts[0] != "VERIFY" ||
                parts[1] != name) {
                item(1, std::string(name) + " unexpected OOB VERIFY: " + line +
                            " result=FAIL");
                return false;
            }
            verify_copy_rc = static_cast<int32_t>(
                std::strtol(parts[2].c_str(), nullptr, 10));
            mismatches =
                static_cast<size_t>(std::strtoull(parts[3].c_str(), nullptr, 10));
        } else {
            if (!recvLine(oob, line)) {
                item(1, std::string(name) + " OOB POST receive failed result=FAIL");
                return false;
            }
            parts = splitWords(line);
            if (parts.size() != 5 || parts[0] != "POST" || parts[1] != name) {
                item(1, std::string(name) + " unexpected OOB POST: " + line +
                            " result=FAIL");
                return false;
            }
            post_rc = static_cast<int32_t>(
                std::strtol(parts[2].c_str(), nullptr, 10));
            drain_rc = static_cast<int32_t>(
                std::strtol(parts[3].c_str(), nullptr, 10));
            fence_rc = static_cast<int32_t>(
                std::strtol(parts[4].c_str(), nullptr, 10));
            verifyLocal();
            if (!sendLine(oob, "VERIFY " + std::string(name) + " " +
                                   std::to_string(verify_copy_rc) + " " +
                                   std::to_string(mismatches))) {
                item(1, std::string(name) + " OOB VERIFY send failed result=FAIL");
                return false;
            }
        }
    } else if (local_active) {
        verifyLocal();
        if (!sendLine(oob, "READ " + std::string(name) + " " +
                               std::to_string(post_rc) + " " +
                               std::to_string(drain_rc) + " " +
                               std::to_string(fence_rc) + " " +
                               std::to_string(verify_copy_rc) + " " +
                               std::to_string(mismatches))) {
            item(1, std::string(name) + " OOB READ send failed result=FAIL");
            return false;
        }
    } else {
        if (!recvLine(oob, line)) {
            item(1, std::string(name) + " OOB READ receive failed result=FAIL");
            return false;
        }
        parts = splitWords(line);
        if (parts.size() != 7 || parts[0] != "READ" || parts[1] != name) {
            item(1, std::string(name) + " unexpected OOB READ: " + line +
                        " result=FAIL");
            return false;
        }
        post_rc = static_cast<int32_t>(
            std::strtol(parts[2].c_str(), nullptr, 10));
        drain_rc = static_cast<int32_t>(
            std::strtol(parts[3].c_str(), nullptr, 10));
        fence_rc = static_cast<int32_t>(
            std::strtol(parts[4].c_str(), nullptr, 10));
        verify_copy_rc = static_cast<int32_t>(
            std::strtol(parts[5].c_str(), nullptr, 10));
        mismatches =
            static_cast<size_t>(std::strtoull(parts[6].c_str(), nullptr, 10));
    }

    const bool passed = source_prepare_rc == 0 && post_rc == 0 &&
                        drain_rc == 0 && fence_rc == 0 &&
                        verify_copy_rc == 0 && mismatches == 0;
    item(1, std::string(name) + " seed=" + std::to_string(seed) +
                " prepare_rc=" + std::to_string(source_prepare_rc) +
                " post_rc=" + std::to_string(post_rc) +
                " drain_rc=" + std::to_string(drain_rc) +
                " fence_rc=" + std::to_string(fence_rc) +
                " verify_copy_rc=" + std::to_string(verify_copy_rc) +
                " mismatches=" + std::to_string(mismatches) + " result=" +
                (passed ? "PASS" : "FAIL"));
    return passed;
}

// ---------------------------------------------------------------------------
// scenarios
// ---------------------------------------------------------------------------

void scenarioEnv() {
    const aclError init_rc = aclInit(nullptr);
    item(3, "aclInit rc=" + std::to_string(static_cast<int>(init_rc)));

    uint32_t count = 0;
    const aclError rc = aclrtGetDeviceCount(&count);
    item(3, "aclrtGetDeviceCount rc=" + std::to_string(rc) +
                " count=" + std::to_string(count));
    // Per-device probe: distinguishes an out-of-range id from a card that is
    // occupied or in a bad state, and shows the user/phy/logic mapping.
    for (uint32_t i = 0; i < count; ++i) {
        const aclError set_rc = aclrtSetDevice(static_cast<int32_t>(i));
        std::string line = "aclrtSetDevice(" + std::to_string(i) +
                           ") rc=" + std::to_string(static_cast<int>(set_rc));
        if (set_rc == ACL_SUCCESS) {
            int32_t phy = -1;
            int32_t logic = -1;
            aclrtGetPhyDevIdByUserDevId(static_cast<int32_t>(i), &phy);
            aclrtGetLogicDevIdByUserDevId(static_cast<int32_t>(i), &logic);
            line += " phy=" + std::to_string(phy) +
                    " logic=" + std::to_string(logic);
        }
        item(3, line);
    }
    item(3, "HCOMM_CHANNEL_VERSION=" + std::to_string(HCOMM_CHANNEL_VERSION) +
                " sizeof(HcommChannelDesc)=" +
                std::to_string(sizeof(HcommChannelDesc)) +
                " sizeof(EndpointDesc)=" + std::to_string(sizeof(EndpointDesc)));
    const char* soc = aclrtGetSocName();
    item(6, std::string("aclrtGetSocName=") + (soc ? soc : "<null>"));
    const char* visible = std::getenv("ASCEND_RT_VISIBLE_DEVICES");
    item(6, std::string("ASCEND_RT_VISIBLE_DEVICES=") +
                (visible ? visible : "<unset>"));
    const char* port_range = std::getenv("HCCL_COMM_PORT_RANGE");
    item(3, std::string("HCCL_COMM_PORT_RANGE=") +
                (port_range ? port_range : "<unset>"));
}

void scenarioEid(int32_t user_dev_id) {
    const DriverSymbols symbols = loadDrivers();
    item(6, std::string("sizeof(DcmiUrmaEidInfo)=") +
                std::to_string(sizeof(DcmiUrmaEidInfo)) +
                " sizeof(DcmiSpodInfo)=" + std::to_string(sizeof(DcmiSpodInfo)) +
                " (driver_probe uses the same layouts)");

    const auto device_eids = enumerateDeviceEids(symbols, user_dev_id);
    item(6, "device EIDs discovered=" + std::to_string(device_eids.size()));
    for (const auto& entry : device_eids) {
        item(5, "dev eid=" + entry.hex + " urma_dev_index=" +
                    std::to_string(entry.urma_dev_index) + " eid_index=" +
                    std::to_string(entry.eid_index) + " pg=" +
                    (entry.info.port_group ? "1" : "0") + " die=" +
                    std::to_string(entry.info.die) + " port=" +
                    std::to_string(entry.info.port) + " scale_out=" +
                    (entry.info.scale_out ? "1" : "0") + " phy=" +
                    std::to_string(entry.phy_id));
    }

    if (symbols.dcmi_device_info != nullptr && !device_eids.empty()) {
        unsigned char buffer[256]{};
        unsigned int size = sizeof(buffer);
        const int rc = symbols.dcmi_device_info(
            static_cast<unsigned int>(device_eids.front().dev_id), 12, 1,
            buffer, &size);
        item(6, "dcmiv2_get_device_info(12,1) rc=" + std::to_string(rc) +
                    " size=" + std::to_string(size));
        if (rc == 0 && size >= sizeof(DcmiSpodInfo)) {
            DcmiSpodInfo info{};
            std::memcpy(&info, buffer, sizeof(info));
            item(6, "spod_id=" + std::to_string(info.super_pod_id) +
                        " server_index=" + std::to_string(info.server_index) +
                        " chassis_id=" + std::to_string(info.chassis_id) +
                        " type=" + std::to_string(info.super_pod_type));
        }
    }

    if (symbols.dcmi_mainboard != nullptr && !device_eids.empty()) {
        unsigned int mainboard = 0;
        const int rc = symbols.dcmi_mainboard(
            static_cast<unsigned int>(device_eids.front().dev_id), &mainboard);
        item(6, "dcmiv2_get_mainboard_id rc=" + std::to_string(rc) +
                    " mainboard=" + std::to_string(mainboard));
    }

    if (symbols.dsmi_device_info != nullptr && !device_eids.empty()) {
        char name[64]{};
        unsigned int size = sizeof(name);
        const int rc = symbols.dsmi_device_info(
            static_cast<unsigned int>(device_eids.front().logic_id), 62, 3,
            name, &size);
        item(6, "dsmi_get_device_info(62,3) rc=" + std::to_string(rc) +
                    " ub_name=" + name);
    }

    const auto host_eids = enumerateHostEids();
    item(5, "host EIDs discovered=" + std::to_string(host_eids.size()));
    for (const auto& entry : host_eids) {
        item(5, "host dev=" + entry.device_name + " eid=" + entry.hex +
                    " pg=" + (entry.port_group ? "1" : "0") + " link=" +
                    (entry.link_up ? "up" : "down"));
    }
}

struct EndpointChoice {
    EndpointDesc desc{};
    std::string eid_hex;
    int32_t phy_id{-1};
};

std::string queryUbDeviceName(const DriverSymbols& symbols,
                              const std::vector<DeviceEid>& device_eids) {
    if (symbols.dsmi_device_info == nullptr || device_eids.empty()) return {};
    char name[64]{};
    unsigned int size = sizeof(name);
    const int rc = symbols.dsmi_device_info(
        static_cast<unsigned int>(device_eids.front().logic_id), 62, 3, name,
        &size);
    if (rc != 0) {
        say("dsmi_get_device_info(62,3) failed for host route rc=" +
            std::to_string(rc));
        return {};
    }
    return name;
}

struct TopoMeshLink {
    int32_t net_layer{0};
    int32_t local_a{0};
    int32_t local_b{0};
    std::vector<std::string> local_a_ports;
    std::vector<std::string> local_b_ports;
};

size_t jsonFieldValue(const std::string& object, const char* key) {
    const std::string quoted = std::string("\"") + key + "\"";
    const size_t field = object.find(quoted);
    if (field == std::string::npos) return std::string::npos;
    const size_t colon = object.find(':', field + quoted.size());
    if (colon == std::string::npos) return std::string::npos;
    return object.find_first_not_of(" \t\r\n", colon + 1);
}

bool jsonIntField(const std::string& object, const char* key, int32_t& value) {
    const size_t start = jsonFieldValue(object, key);
    if (start == std::string::npos) return false;
    const char* begin = object.c_str() + start;
    char* end = nullptr;
    const long parsed = std::strtol(begin, &end, 10);
    if (end == begin) return false;
    value = static_cast<int32_t>(parsed);
    return true;
}

bool jsonStringArrayField(const std::string& object, const char* key,
                          std::vector<std::string>& values) {
    values.clear();
    const size_t start = jsonFieldValue(object, key);
    if (start == std::string::npos || object[start] != '[') return false;
    size_t cursor = start + 1;
    while (cursor < object.size()) {
        cursor = object.find_first_not_of(" \t\r\n,", cursor);
        if (cursor == std::string::npos) return false;
        if (object[cursor] == ']') return true;
        if (object[cursor] != '"') return false;
        const size_t value_start = ++cursor;
        std::string value;
        while (cursor < object.size() && object[cursor] != '"') {
            if (object[cursor] == '\\') return false;
            value.push_back(object[cursor++]);
        }
        if (cursor == std::string::npos || cursor >= object.size() ||
            cursor == value_start) {
            return false;
        }
        ++cursor;
        values.push_back(std::move(value));
    }
    return false;
}

bool parseTopoEdgeObjects(const std::string& text,
                          std::vector<std::string>& objects) {
    objects.clear();
    const size_t edge_list = text.find("\"edge_list\"");
    if (edge_list == std::string::npos) return false;
    const size_t array = text.find('[', edge_list);
    if (array == std::string::npos) return false;

    bool in_string = false;
    bool escaped = false;
    int depth = 0;
    size_t object_start = std::string::npos;
    for (size_t i = array + 1; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            if (depth++ == 0) object_start = i;
        } else if (c == '}') {
            if (depth == 0) return false;
            if (--depth == 0) {
                objects.push_back(text.substr(object_start, i - object_start + 1));
            }
        } else if (c == ']' && depth == 0) {
            return !objects.empty();
        }
    }
    return false;
}

bool parseTopoMeshLinks(const std::string& text,
                        std::vector<TopoMeshLink>& links) {
    std::vector<std::string> objects;
    if (!parseTopoEdgeObjects(text, objects)) return false;
    links.clear();
    for (const auto& object : objects) {
        TopoMeshLink link;
        (void)jsonIntField(object, "net_layer", link.net_layer);
        (void)jsonIntField(object, "local_a", link.local_a);
        (void)jsonIntField(object, "local_b", link.local_b);
        if ((jsonFieldValue(object, "local_a_ports") != std::string::npos &&
             !jsonStringArrayField(object, "local_a_ports",
                                   link.local_a_ports)) ||
            (jsonFieldValue(object, "local_b_ports") != std::string::npos &&
             !jsonStringArrayField(object, "local_b_ports",
                                   link.local_b_ports))) {
            return false;
        }
        links.push_back(std::move(link));
    }
    return true;
}

bool parseTopoDiePort(const std::string& text, int32_t& die_id) {
    const size_t slash = text.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= text.size()) {
        return false;
    }
    try {
        size_t die_end = 0;
        size_t port_end = 0;
        const int die = std::stoi(text.substr(0, slash), &die_end);
        const int port = std::stoi(text.substr(slash + 1), &port_end);
        if (die_end != slash || port_end != text.size() - slash - 1 ||
            die < 0 || die > 1 || port < 0) {
            return false;
        }
        die_id = die;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool resolveMeshDieId(const std::vector<TopoMeshLink>& links, int32_t phy_id,
                      int32_t& mesh_die_id) {
    for (const auto& link : links) {
        if (link.net_layer != 0) continue;
        const std::vector<std::string>* ports = nullptr;
        if (link.local_a == phy_id) {
            ports = &link.local_a_ports;
        } else if (link.local_b == phy_id) {
            ports = &link.local_b_ports;
        } else {
            continue;
        }
        if (ports->empty()) return false;
        return parseTopoDiePort(ports->front(), mesh_die_id);
    }
    return false;
}

bool isServerProductForm(uint32_t mainboard) {
    return (mainboard >= 0x21 && mainboard <= 0x2B &&
            (mainboard % 2 == 1)) ||
           (mainboard >= 0x40 && mainboard <= 0x46 &&
            (mainboard % 2 == 0));
}

bool needsServer16FmTopo(uint32_t mainboard) {
    switch (mainboard) {
        case 0x23:
        case 0x25:
        case 0x27:
        case 0x29:
        case 0x2B:
            return true;
        default:
            return false;
    }
}

std::string resolveHostRouteTopoPath(const DriverSymbols& symbols,
                                     const std::vector<DeviceEid>& device_eids) {
    if (const char* override_path = std::getenv("MC_TENT_NPU_URMA_TOPO_PATH")) {
        if (override_path[0] != '\0') return override_path;
    }
    if (device_eids.empty() || symbols.dcmi_mainboard == nullptr) return {};
    unsigned int mainboard = 0;
    if (symbols.dcmi_mainboard(device_eids.front().dev_id, &mainboard) != 0) {
        say("dcmiv2_get_mainboard_id failed while resolving the topology");
        return {};
    }

    uint32_t super_pod_type = 0;
    if (symbols.dcmi_device_info != nullptr) {
        DcmiSpodInfo info{};
        unsigned int size = sizeof(info);
        if (symbols.dcmi_device_info(device_eids.front().dev_id, 12, 1, &info,
                                     &size) == 0 &&
            size >= sizeof(info)) {
            super_pod_type = info.super_pod_type;
        }
    }

    const char* file_name = nullptr;
    switch (mainboard) {
        case 0x3:
        case 0x5:
        case 0x7:
            file_name = "atlas_950_1.json";
            break;
        case 0x2D:
        case 0x2F:
            file_name = "atlas_950_2.json";
            break;
        case 0x44:
            file_name = "atlas_850_3.json";
            break;
        case 0x46:
            file_name = "atlas_550EL_100.json";
            break;
        case 0x48:
            file_name = "atlas_550EL_200.json";
            break;
        default:
            break;
    }
    if (file_name == nullptr && isServerProductForm(mainboard)) {
        file_name = needsServer16FmTopo(mainboard) && super_pod_type == 3
                        ? "atlas_850_2.json"
                        : "atlas_850_1.json";
    }
    if (file_name == nullptr) {
        say("no topology file matches mainboard=" + std::to_string(mainboard));
        return {};
    }
    return std::string("/usr/local/Ascend/driver/topo/950/") + file_name;
}

bool resolveHostRouteMeshDieId(const DriverSymbols& symbols,
                               const std::vector<DeviceEid>& device_eids,
                               int32_t& mesh_die_id) {
    const std::string topo_path = resolveHostRouteTopoPath(symbols, device_eids);
    if (topo_path.empty()) return false;
    std::ifstream file(topo_path);
    if (!file.is_open()) {
        say("cannot open host-route topology " + topo_path);
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    std::vector<TopoMeshLink> links;
    if (!parseTopoMeshLinks(text, links)) {
        say("cannot parse host-route topology " + topo_path);
        return false;
    }
    if (!resolveMeshDieId(links, device_eids.front().phy_id, mesh_die_id)) {
        say("no fullmesh port for phy=" +
            std::to_string(device_eids.front().phy_id) + " in " + topo_path);
        return false;
    }
    say("host route topo=" + topo_path + " phy=" +
        std::to_string(device_eids.front().phy_id) + " mesh_die_id=" +
        std::to_string(mesh_die_id));
    return true;
}

bool selectHostRouteDeviceEid(const DriverSymbols& symbols,
                              const std::vector<DeviceEid>& device_eids,
                              int32_t mesh_die_id, DeviceEid& selected) {
    if (device_eids.empty() || symbols.dcmi_mainboard == nullptr ||
        mesh_die_id < 0 || mesh_die_id > 1) {
        say("host route needs a device EID list, mainboard id and mesh die");
        return false;
    }
    const int32_t non_mesh_die = 1 - mesh_die_id;
    unsigned int mainboard = 0;
    const int rc = symbols.dcmi_mainboard(
        static_cast<unsigned int>(device_eids.front().dev_id), &mainboard);
    if (rc != 0) {
        say("dcmiv2_get_mainboard_id failed for host route rc=" +
            std::to_string(rc));
        return false;
    }

    std::map<unsigned int, std::vector<DeviceEid>> groups;
    for (const auto& entry : device_eids) groups[entry.urma_dev_index].push_back(entry);
    std::vector<DeviceEid> candidates;
    if (isServerProductForm(mainboard)) {
        // Server route: standalone non-PG EID on the non-mesh die.
        for (const auto& [index, entries] : groups) {
            if (entries.size() != 1 || entries.front().info.port_group ||
                entries.front().info.die != non_mesh_die) {
                continue;
            }
            candidates.push_back(entries.front());
        }
    } else {
        // PoD route: PG EID from a 2 physical + 1 PG group on the non-mesh die.
        for (const auto& [index, entries] : groups) {
            if (entries.size() != 3) continue;
            for (const auto& entry : entries) {
                if (entry.info.port_group && entry.info.die == non_mesh_die) {
                    candidates.push_back(entry);
                }
            }
        }
    }
    if (candidates.size() != 1) {
        say("host route found " + std::to_string(candidates.size()) +
            " device EID candidates on non_mesh_die=" +
            std::to_string(non_mesh_die) +
            "; pass --eid after checking the topology instead of selecting "
            "an arbitrary EID");
        return false;
    }
    selected = candidates.front();
    say("selected host-route device EID " + selected.hex +
        " from urma_dev_index " +
        std::to_string(selected.urma_dev_index) + " mainboard=" +
        std::to_string(mainboard) + " mesh_die_id=" +
        std::to_string(mesh_die_id) + " non_mesh_die=" +
        std::to_string(non_mesh_die));
    return true;
}

bool buildEndpoint(int32_t user_dev_id, bool host_placement,
                   const std::string& eid_override, bool allow_first_eid,
                   bool host_route, EndpointChoice& out) {
    if (EndpointDescInit(&out.desc, 1) != 0) return false;
    out.desc.protocol = COMM_PROTOCOL_UB_CTP;

    uint8_t eid[16]{};
    const bool has_override = !eid_override.empty();
    if (has_override && !hexToEid(eid_override, eid)) {
        say("invalid --eid override");
        return false;
    }

    if (host_placement) {
        if (has_override) {
            out.eid_hex = eidToHex(eid);
            out.desc.commAddr.type = COMM_ADDR_TYPE_EID;
            std::memcpy(out.desc.commAddr.eid, eid, sizeof(eid));
            out.desc.loc.locType = ENDPOINT_LOC_TYPE_HOST;
            return true;
        }
        const auto host_eids = enumerateHostEids();
        if (host_route) {
            const DriverSymbols symbols = loadDrivers();
            const auto device_eids = enumerateDeviceEids(symbols, user_dev_id);
            const std::string ub_name = queryUbDeviceName(symbols, device_eids);
            if (ub_name.empty()) {
                say("cannot resolve the UB device name for the host route");
                return false;
            }
            for (const auto& entry : host_eids) {
                if (entry.device_name != ub_name || !entry.port_group ||
                    !entry.link_up) {
                    continue;
                }
                if (!hexToEid(entry.hex, eid)) continue;
                out.eid_hex = entry.hex;
                out.phy_id = device_eids.front().phy_id;
                out.desc.commAddr.type = COMM_ADDR_TYPE_EID;
                std::memcpy(out.desc.commAddr.eid, eid, sizeof(eid));
                out.desc.loc.locType = ENDPOINT_LOC_TYPE_HOST;
                say("selected host-route EID " + entry.hex + " ub_name=" +
                    ub_name);
                return true;
            }
            say("no host PG EID matches UB device name " + ub_name);
            return false;
        }
        for (const auto& entry : host_eids) {
            if (!entry.port_group || !entry.link_up) continue;
            if (!hexToEid(entry.hex, eid)) continue;
            out.eid_hex = entry.hex;
            out.desc.commAddr.type = COMM_ADDR_TYPE_EID;
            std::memcpy(out.desc.commAddr.eid, eid, sizeof(eid));
            out.desc.loc.locType = ENDPOINT_LOC_TYPE_HOST;
            return true;
        }
        say("no usable host port-group EID");
        return false;
    }

    const DriverSymbols symbols = loadDrivers();
    const auto device_eids = enumerateDeviceEids(symbols, user_dev_id);
    auto choose_device = [&out](const DeviceEid& entry) {
        uint8_t selected[16]{};
        if (!hexToEid(entry.hex, selected)) return false;
        out.eid_hex = entry.hex;
        out.phy_id = entry.phy_id;
        out.desc.commAddr.type = COMM_ADDR_TYPE_EID;
        std::memcpy(out.desc.commAddr.eid, selected, sizeof(selected));
        out.desc.loc.locType = ENDPOINT_LOC_TYPE_DEVICE;
        out.desc.loc.device.devPhyId =
            entry.phy_id >= 0 ? static_cast<uint32_t>(entry.phy_id) : 0;
        return true;
    };

    if (has_override) {
        for (const auto& entry : device_eids) {
            uint8_t candidate[16]{};
            if (!hexToEid(entry.hex, candidate)) continue;
            if (std::memcmp(candidate, eid, sizeof(eid)) != 0) continue;
            say("selected peer-matched EID " + entry.hex +
                " from urma_dev_index " +
                std::to_string(entry.urma_dev_index));
            return choose_device(entry);
        }
        say("peer-matched --eid " + eidToHex(eid) +
            " is absent from the enumerated device EID list");
        return false;
    }

    if (host_route) {
        int32_t mesh_die_id = -1;
        if (!resolveHostRouteMeshDieId(symbols, device_eids, mesh_die_id)) {
            return false;
        }
        DeviceEid route;
        if (!selectHostRouteDeviceEid(symbols, device_eids, mesh_die_id,
                                      route)) {
            return false;
        }
        return choose_device(route);
    }

    if (allow_first_eid) {
        for (const auto& entry : device_eids) {
            if (entry.info.port_group || entry.info.scale_out) continue;
            say("using the first device EID because --allow-first-eid was set");
            return choose_device(entry);
        }
        say("no usable device EID for --allow-first-eid");
        return false;
    }

    say("device EID must be selected by peer matching; pass --eid");
    return false;
}

int runPeer(bool is_server, const std::string& oob_host, uint16_t oob_port,
            const std::string& channel_name, bool host_placement,
            const std::string& eid_override, bool allow_first_eid,
            bool host_route, int32_t user_dev_id) {
    g_prefix = is_server ? "[server]" : "[client]";
    unsigned watchdog_seconds = 30;
    if (const char* env = std::getenv("PROBE_WATCHDOG_SEC")) {
        watchdog_seconds = static_cast<unsigned>(std::atoi(env));
    }
    armWatchdog(watchdog_seconds);

    // Listen before the slow part: creating the endpoint and registering
    // memory takes seconds, and a client that connects too early would be
    // refused and give up.
    int oob_listener = -1;
    if (is_server) {
        oob_listener = listenOob(oob_port);
        if (oob_listener < 0) {
            say("cannot listen on OOB port " + std::to_string(oob_port));
            return 5;
        }
        say("OOB listening on port " + std::to_string(oob_port));
    }

    if (aclInit(nullptr) != ACL_SUCCESS) {
        say("aclInit failed");
        return 2;
    }
    say("user device id = " + std::to_string(user_dev_id) +
        ", placement = " + (host_placement ? "host" : "device"));
    if (!host_placement) {
        // A host endpoint needs no device, so only a device endpoint binds one.
        uint32_t visible = 0;
        (void)aclrtGetDeviceCount(&visible);
        const aclError set_rc = aclrtSetDevice(user_dev_id);
        if (set_rc != ACL_SUCCESS) {
            item(6, "aclrtSetDevice(" + std::to_string(user_dev_id) +
                        ") rc=" + std::to_string(static_cast<int>(set_rc)) +
                        " visible_devices=" + std::to_string(visible) +
                        " -- --device is the visible device index; check "
                        "ASCEND_RT_VISIBLE_DEVICES and whether the card is "
                        "occupied (npu-smi info -t usages)");
            return 2;
        }
    }

    EndpointChoice local;
    if (!buildEndpoint(user_dev_id, host_placement, eid_override,
                       allow_first_eid, host_route, local)) {
        return 2;
    }

    EndpointHandle endpoint = nullptr;
    int32_t rc = HcommEndpointCreate(&local.desc, &endpoint);
    item(1, "HcommEndpointCreate placement=" +
                std::string(host_placement ? "host" : "device") + " eid=" +
                local.eid_hex + " rc=" + std::to_string(rc));
    if (rc != 0 || endpoint == nullptr) return 3;

    uint32_t listen_port = 0;
    entering("HcommEndpointGetListenPort");
    rc = HcommEndpointGetListenPort(endpoint, &listen_port);
    item(4, "HcommEndpointGetListenPort rc=" + std::to_string(rc) +
                " port=" + std::to_string(listen_port));

    // Register host and device memory BEFORE the channel exists.
    constexpr size_t kLength = 1 << 20;
    void* host_buffer = std::malloc(kLength);
    void* device_buffer = nullptr;
    if (host_buffer == nullptr) return 4;
    std::memset(host_buffer, 0, kLength);
    const aclError alloc_rc =
        aclrtMalloc(&device_buffer, kLength, ACL_MEM_MALLOC_HUGE_FIRST);
    item(4, "aclrtMalloc rc=" + std::to_string(alloc_rc));

    CommMem host_mem{};
    host_mem.type = COMM_MEM_TYPE_HOST;
    host_mem.addr = host_buffer;
    host_mem.size = kLength;
    HcommMemHandle host_handle = nullptr;
    rc = HcommMemReg(endpoint, "probe-host", &host_mem, &host_handle);
    item(4, "HcommMemReg(HOST) rc=" + std::to_string(rc));

    HcommMemHandle device_handle = nullptr;
    int32_t device_reg_rc = -1;
    if (device_buffer != nullptr) {
        CommMem device_mem{};
        device_mem.type = COMM_MEM_TYPE_DEVICE;
        device_mem.addr = device_buffer;
        device_mem.size = kLength;
        device_reg_rc =
            HcommMemReg(endpoint, "probe-device", &device_mem, &device_handle);
        item(4, "HcommMemReg(DEVICE) rc=" + std::to_string(device_reg_rc));
    }
    const bool device_ready = device_buffer != nullptr && device_reg_rc == 0 &&
                              device_handle != nullptr;

    // Out-of-band exchange of the endpoint identity.
    int oob = -1;
    entering(is_server ? "OOB accept" : "OOB connect");
    if (is_server) {
        oob = ::accept(oob_listener, nullptr, nullptr);
        ::close(oob_listener);
    } else {
        oob = connectOobWithRetry(oob_host, oob_port, 30);
    }
    if (oob < 0) {
        say("OOB connection failed");
        return 5;
    }
    // A peer that stops talking must not block the rendezvous forever.
    setSocketTimeout(oob, 30);

    const std::string hello =
        "HELLO eid=" + local.eid_hex + " loc=" +
        std::to_string(host_placement ? 1 : 0) + " phy=" +
        std::to_string(local.phy_id) + " port=" + std::to_string(listen_port);
    sendLine(oob, hello);
    std::string peer_line;
    if (!recvLine(oob, peer_line)) {
        say("peer hello missing");
        return 6;
    }
    const auto words = splitWords(peer_line);
    std::string peer_eid, peer_loc, peer_phy, peer_port;
    for (const auto& word : words) {
        if (word.rfind("eid=", 0) == 0) peer_eid = word.substr(4);
        if (word.rfind("loc=", 0) == 0) peer_loc = word.substr(4);
        if (word.rfind("phy=", 0) == 0) peer_phy = word.substr(4);
        if (word.rfind("port=", 0) == 0) peer_port = word.substr(5);
    }
    say("peer " + peer_line);

    EndpointDesc remote{};
    if (EndpointDescInit(&remote, 1) != 0) return 6;
    uint8_t peer_eid_raw[16]{};
    if (!hexToEid(peer_eid, peer_eid_raw)) {
        say("peer EID is not valid hex");
        return 6;
    }
    remote.protocol = COMM_PROTOCOL_UB_CTP;
    remote.commAddr.type = COMM_ADDR_TYPE_EID;
    std::memcpy(remote.commAddr.eid, peer_eid_raw, sizeof(peer_eid_raw));
    remote.loc.locType = peer_loc == "1" ? ENDPOINT_LOC_TYPE_HOST
                                         : ENDPOINT_LOC_TYPE_DEVICE;
    if (remote.loc.locType == ENDPOINT_LOC_TYPE_DEVICE) {
        remote.loc.device.devPhyId =
            static_cast<uint32_t>(std::strtoul(peer_phy.c_str(), nullptr, 10));
    }

    HcommChannelDesc channel_desc{};
    if (HcommChannelDescInit(&channel_desc, 1) != 0) return 7;
    channel_desc.remoteEndpoint = remote;
    channel_desc.role = is_server ? HCOMM_SOCKET_ROLE_SERVER
                                  : HCOMM_SOCKET_ROLE_CLIENT;
    channel_desc.port = is_server
                            ? static_cast<uint16_t>(listen_port)
                            : static_cast<uint16_t>(
                                  std::strtoul(peer_port.c_str(), nullptr, 10));
    channel_desc.exchangeAllMems = true;
    channel_desc.notifyNum = 0;
    channel_desc.ubAttr.sqDepth = 0;
    channel_desc.ubAttr.scqDepth = 0;
    channel_desc.qos = 0xFFFFFFFFu;
    channel_desc.channelName = channel_name.c_str();

    const CommEngine engine =
        host_placement ? COMM_ENGINE_CPU : COMM_ENGINE_AICPU_TS;
    ChannelHandle channel = 0;
    entering("HcommChannelCreate");
    rc = HcommChannelCreate(endpoint, engine, &channel_desc, 1, &channel);
    item(3, "HcommChannelCreate rc=" + std::to_string(rc) +
                " engine=" + (host_placement ? "CPU" : "AICPU_TS") +
                " role=" + (is_server ? "server" : "client") + " port=" +
                std::to_string(channel_desc.port) + " channel=" +
                std::to_string(channel));
    if (rc != 0) return 8;

    ThreadHandle io_thread = 0;
    if (!host_placement) {
        const uint32_t notify_num = 0;
        entering("HcommThreadAlloc");
        rc = HcommThreadAlloc(engine, 1, &notify_num, &io_thread);
        item(1, "HcommThreadAlloc(AICPU_TS) rc=" + std::to_string(rc) +
                    " thread=" + std::to_string(io_thread));
        if (rc != 0) return 8;
    }

    const uint64_t start_ns = nowNs();
    int polls = 0;
    int32_t status = -1;
    entering("HcommChannelGetStatus loop");
    while (true) {
        ++polls;
        rc = HcommChannelGetStatus(&channel, 1, &status);
        if (rc != 0 || status != HCOMM_CHANNEL_STATUS_CONNECTING) break;
        if (nowNs() - start_ns > 30ull * 1000 * 1000 * 1000) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    item(3, "HcommChannelGetStatus rc=" + std::to_string(rc) +
                " final_status=" + std::to_string(status) + " polls=" +
                std::to_string(polls) + " elapsed_ms=" +
                std::to_string((nowNs() - start_ns) / 1000000));
    if (rc != 0 || status != HCOMM_CHANNEL_STATUS_READY) return 9;

    uint32_t remote_mem_count = 0;
    CommMem* remote_mems = nullptr;
    char** remote_tags = nullptr;
    entering("HcommChannelGetRemoteMems");
    rc = HcommChannelGetRemoteMems(channel, &remote_mem_count, &remote_mems,
                                   &remote_tags);
    item(4, "HcommChannelGetRemoteMems rc=" + std::to_string(rc) +
                " count=" + std::to_string(remote_mem_count));
    for (uint32_t i = 0; i < remote_mem_count; ++i) {
        item(4, "remote mem[" + std::to_string(i) + "] type=" +
                    std::to_string(static_cast<int>(remote_mems[i].type)) +
                    " addr=" +
                    std::to_string(reinterpret_cast<uint64_t>(
                        remote_mems[i].addr)) +
                    " size=" + std::to_string(remote_mems[i].size) +
                    " tag=" + (remote_tags ? remote_tags[i] : ""));
    }

    // Publish local buffer addresses to the peer.
    sendLine(oob, "BUF host " +
                      std::to_string(reinterpret_cast<uint64_t>(host_buffer)) +
                      " " + std::to_string(kLength));
    sendLine(oob, "BUF device " +
                      std::to_string(device_ready
                                         ? reinterpret_cast<uint64_t>(device_buffer)
                                         : 0) +
                      " " + std::to_string(kLength));
    std::string peer_host_addr, peer_device_addr;
    for (int i = 0; i < 2; ++i) {
        std::string line;
        if (!recvLine(oob, line)) break;
        const auto parts = splitWords(line);
        if (parts.size() >= 3 && parts[0] == "BUF") {
            if (parts[1] == "host") peer_host_addr = parts[2];
            if (parts[1] == "device") peer_device_addr = parts[2];
        }
    }
    if (peer_host_addr.empty()) {
        say("peer did not publish a host buffer");
        return 10;
    }

    const uint64_t peer_host =
        std::strtoull(peer_host_addr.c_str(), nullptr, 10);

    // Focus this diagnostic run on D2D and D2H only. The HOST baseline,
    // cancellation, and late-registration probes are disabled so they cannot
    // mask the first device data-plane operation.
#if 0
    // [ITEM1] one-sided WRITE from this side into the peer's host buffer.
    auto* local_bytes = static_cast<uint8_t*>(host_buffer);
    for (size_t i = 0; i < kLength; ++i) {
        local_bytes[i] = patternByte(i, is_server ? 11 : 22);
    }
    const uint64_t peer_host =
        std::strtoull(peer_host_addr.c_str(), nullptr, 10);
    item(1, "first WRITE args thread=" + std::to_string(io_thread) +
                " channel=" + std::to_string(channel) +
                " dst=" + std::to_string(peer_host) +
                " src=" +
                std::to_string(reinterpret_cast<uint64_t>(host_buffer)) +
                " len=" + std::to_string(kLength));
    const char* baseline_write_api =
        host_placement ? "HcommWriteNbiOnThread"
                       : "AICPU launch/HcommWriteOnThread";
    entering(baseline_write_api);
    rc = dataWrite(io_thread, channel, reinterpret_cast<void*>(peer_host),
                   reinterpret_cast<const void*>(host_buffer), kLength);
    item(1, std::string(baseline_write_api) + " rc=" + std::to_string(rc));
    const uint64_t drain_start = nowNs();
    entering("HcommChannelDrainOnThread (write)");
    const int32_t drain_rc = dataDrain(io_thread, channel);
    item(1, "HcommChannelDrainOnThread rc=" + std::to_string(drain_rc) +
                " elapsed_ms=" +
                std::to_string((nowNs() - drain_start) / 1000000));
    sendLine(oob, "WROTE " + std::to_string(is_server ? 11 : 22));

    // The peer verifies our write; we verify the peer's write.
    std::string line;
    if (recvLine(oob, line)) say("peer write report: " + line);
    entering("HcommChannelFenceOnThread");
    rc = dataFence(io_thread, channel);
    item(1, "HcommChannelFenceOnThread rc=" + std::to_string(rc));
    const size_t peer_seed = is_server ? 22 : 11;
    size_t mismatches = 0;
    for (size_t i = 0; i < kLength; ++i) {
        if (local_bytes[i] != patternByte(i, peer_seed)) ++mismatches;
    }
    item(1, "peer write verification mismatches=" + std::to_string(mismatches));

    // [ITEM1] one-sided READ from the peer's host buffer.
    const uint64_t read_start = nowNs();
    const char* baseline_read_api =
        host_placement ? "HcommReadNbiOnThread"
                       : "AICPU launch/HcommReadOnThread";
    entering(baseline_read_api);
    rc = dataRead(io_thread, channel, host_buffer,
                  reinterpret_cast<const void*>(peer_host), kLength);
    item(1, std::string(baseline_read_api) + " rc=" + std::to_string(rc));
    entering("HcommChannelDrainOnThread (read)");
    const int32_t read_drain = dataDrain(io_thread, channel);
    item(1, "read drain rc=" + std::to_string(read_drain) + " elapsed_ms=" +
                std::to_string((nowNs() - read_start) / 1000000));
#endif

    // [ITEM1] Directed device data-plane cases. READ_S2C means data moves
    // from server to client, so the client is the side posting the READ.
    const bool remote_is_host = remote.loc.locType == ENDPOINT_LOC_TYPE_HOST;
    const bool peer_device_ready =
        !peer_device_addr.empty() && peer_device_addr != "0";
    const uint64_t peer_device =
        std::strtoull(peer_device_addr.c_str(), nullptr, 10);
    std::vector<uint8_t> data_staging(kLength);

    // The socket client initiates every data operation. The server only
    // prepares and verifies buffers; it never posts an AICPU data kernel.
    if (!host_placement && !remote_is_host) {
        if (device_ready && peer_device_ready) {
            if (!runDataCase(true, !is_server, "D2D_WRITE_C2S", 31, oob,
                             channel, io_thread, device_buffer, peer_device,
                             true, kLength, data_staging) ||
                !runDataCase(false, !is_server, "D2D_READ_S2C", 33, oob,
                             channel, io_thread, device_buffer, peer_device,
                             true, kLength, data_staging)) {
                return 11;
            }
        } else {
            item(1, "D2D data cases SKIP: local_device_ready=" +
                        std::to_string(device_ready) +
                        " peer_device_ready=" +
                        std::to_string(peer_device_ready));
        }
    } else if (host_placement != remote_is_host) {
        const bool mixed_device_ready =
            host_placement ? peer_device_ready : device_ready;
        if (mixed_device_ready) {
            void* const mixed_buffer =
                host_placement ? host_buffer : device_buffer;
            const bool mixed_local_device = !host_placement;
            const uint64_t mixed_peer =
                host_placement ? peer_device : peer_host;
            if (!runDataCase(true, !is_server, "D2H_WRITE_C2S", 42, oob,
                             channel, io_thread, mixed_buffer, mixed_peer,
                             mixed_local_device, kLength, data_staging) ||
                !runDataCase(false, !is_server, "D2H_READ_S2C", 44, oob,
                             channel, io_thread, mixed_buffer, mixed_peer,
                             mixed_local_device, kLength, data_staging)) {
                return 11;
            }
        } else {
            item(1, "HOST<->DEVICE data cases SKIP: device buffer is not "
                    "registered on the device endpoint");
        }
    } else {
        item(1, "device data cases SKIP: both endpoints use HOST placement");
    }

#if 0
    // [ITEM7] cancellation semantics with thread == 0. Older installed hcomm
    // headers do not declare HcommThreadAbort, so resolve it at runtime
    // instead of failing the whole build.
    using ThreadAbortFn = int32_t (*)(ThreadHandle, uint32_t);
    void* abort_symbol = dlsym(RTLD_DEFAULT, "HcommThreadAbort");
    if (abort_symbol == nullptr) {
        item(7, "HcommThreadAbort is not exported by this hcomm build "
                "(older headers/library); cancellation must not rely on it");
    } else {
        auto abort_fn = reinterpret_cast<ThreadAbortFn>(abort_symbol);
        const int32_t abort_rc = abort_fn(0, 1000);
        item(7, "HcommThreadAbort(thread=0) rc=" + std::to_string(abort_rc) +
                    " (5 == HCOMM_E_NOT_SUPPORT is expected)");
    }

    // [ITEM2] late registration: the server registers a new buffer after the
    // channel is ready and the client tries to write into it. The client
    // refills its buffer with a dedicated seed so the server can verify
    // whether the write actually landed.
    if (is_server) {
        void* late_buffer = std::malloc(kLength);
        if (late_buffer != nullptr) {
            std::memset(late_buffer, 0, kLength);
            CommMem late_mem{};
            late_mem.type = COMM_MEM_TYPE_HOST;
            late_mem.addr = late_buffer;
            late_mem.size = kLength;
            HcommMemHandle late_handle = nullptr;
            rc = HcommMemReg(endpoint, "probe-late", &late_mem, &late_handle);
            item(2, "late HcommMemReg rc=" + std::to_string(rc));
            sendLine(oob, "LATE " +
                              std::to_string(reinterpret_cast<uint64_t>(
                                  late_buffer)) +
                              " " + std::to_string(kLength));
            std::string report;
            if (recvLine(oob, report)) {
                item(2, "client late-write report: " + report);
                (void)dataFence(io_thread, channel);
                auto* late_bytes = static_cast<uint8_t*>(late_buffer);
                size_t late_mismatches = 0;
                for (size_t i = 0; i < kLength; ++i) {
                    if (late_bytes[i] != patternByte(i, 99)) ++late_mismatches;
                }
                item(2, "late buffer mismatches=" +
                            std::to_string(late_mismatches) +
                            " (0 means the peer reached memory registered "
                            "after READY)");
            }
            if (late_handle != nullptr) {
                (void)HcommMemUnreg(endpoint, late_handle);
            }
            std::free(late_buffer);
        }
        std::string done;
        (void)recvLine(oob, done);
    } else {
        std::string late_line;
        if (recvLine(oob, late_line)) {
            const auto parts = splitWords(late_line);
            if (parts.size() >= 3 && parts[0] == "LATE") {
                const uint64_t late_addr =
                    std::strtoull(parts[1].c_str(), nullptr, 10);
                for (size_t i = 0; i < kLength; ++i) {
                    local_bytes[i] = patternByte(i, 99);
                }
                int32_t late_rc = dataWrite(
                    io_thread, channel, reinterpret_cast<void*>(late_addr),
                    reinterpret_cast<const void*>(host_buffer), kLength);
                const int32_t late_drain = dataDrain(io_thread, channel);
                item(2, "late write rc=" + std::to_string(late_rc) +
                            " drain rc=" + std::to_string(late_drain) +
                            (late_rc == 0 && late_drain == 0
                                 ? " => memory registered after READY IS "
                                   "visible"
                                 : " => memory registered after READY is NOT "
                                   "visible"));
                sendLine(oob, "LATE_RESULT write_rc=" +
                                  std::to_string(late_rc) + " drain_rc=" +
                                  std::to_string(late_drain));
            }
        }
        sendLine(oob, "DONE");
    }
#endif

    if (io_thread == 0 || g_aicpu_launcher) {
        (void)dataFence(io_thread, channel);
    }
    g_aicpu_launcher.reset();
    entering("HcommChannelDestroy");
    rc = HcommChannelDestroy(&channel, 1);
    item(3, "HcommChannelDestroy rc=" + std::to_string(rc));
    if (io_thread != 0) {
        rc = HcommThreadFree(&io_thread, 1);
        item(3, "HcommThreadFree rc=" + std::to_string(rc));
    }
    if (host_handle != nullptr) (void)HcommMemUnreg(endpoint, host_handle);
    if (device_handle != nullptr) (void)HcommMemUnreg(endpoint, device_handle);
    rc = HcommEndpointDestroy(endpoint);
    item(4, "HcommEndpointDestroy rc=" + std::to_string(rc));
    if (device_buffer != nullptr) (void)aclrtFree(device_buffer);
    std::free(host_buffer);
    ::close(oob);
    say("finished");
    return 0;
}

std::string argValue(int argc, char** argv, const std::string& name,
                     const std::string& fallback) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (name == argv[i]) return argv[i + 1];
    }
    return fallback;
}

bool argFlag(int argc, char** argv, const std::string& name) {
    for (int i = 1; i < argc; ++i) {
        if (name == argv[i]) return true;
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: hcomm_probe env|eid|server|client ...\n");
        return 1;
    }
    const std::string mode = argv[1];
    g_prefix = "[probe]";

    if (mode == "env") {
        scenarioEnv();
        return 0;
    }

    const int32_t user_dev_id =
        std::atoi(argValue(argc, argv, "--device", "0").c_str());

    if (mode == "eid") {
        if (aclInit(nullptr) != ACL_SUCCESS) {
            say("aclInit failed");
            return 2;
        }
        const aclError set_rc = aclrtSetDevice(user_dev_id);
        if (set_rc != ACL_SUCCESS) {
            say("aclrtSetDevice(" + std::to_string(user_dev_id) +
                ") rc=" + std::to_string(static_cast<int>(set_rc)));
            return 2;
        }
        scenarioEid(user_dev_id);
        return 0;
    }

    const bool host_placement =
        argValue(argc, argv, "--placement", "device") == "host";
    const std::string eid_override = argValue(argc, argv, "--eid", "");
    const bool allow_first_eid = argFlag(argc, argv, "--allow-first-eid");
    const bool host_route = argFlag(argc, argv, "--host-route");

    if (mode == "server") {
        if (argc < 4) {
            std::fprintf(stderr,
                         "usage: hcomm_probe server <oob_port> "
                         "<channel_name>\n");
            return 1;
        }
        return runPeer(true, "", static_cast<uint16_t>(std::atoi(argv[2])),
                       argv[3], host_placement, eid_override, allow_first_eid,
                       host_route, user_dev_id);
    }

    if (mode == "client") {
        if (argc < 5) {
            std::fprintf(stderr,
                         "usage: hcomm_probe client <oob_host> <oob_port> "
                         "<channel_name>\n");
            return 1;
        }
        return runPeer(false, argv[2],
                       static_cast<uint16_t>(std::atoi(argv[3])), argv[4],
                       host_placement, eid_override, allow_first_eid,
                       host_route, user_dev_id);
    }

    (void)argFlag(argc, argv, "--help");
    std::fprintf(stderr, "unknown mode: %s\n", mode.c_str());
    return 1;
}
