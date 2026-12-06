#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#define LOG_TAG "UrccAidlBridge"
#include "bridge_log.h"

// Platform LL-NDK libbinder_ndk symbols
extern "C" {
binder_status_t AServiceManager_addService(AIBinder* binder, const char* instance);
bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
void ABinderProcess_startThreadPool(void);
void ABinderProcess_joinThreadPool(void);
void AIBinder_markVintfStability(AIBinder* binder);
}

// ============================================================================
// ColorOS 17 vendor.oplus.hardware.urcc.IUrcc V1 AIDL Constants
// Verified from /odm/lib64/vendor.oplus.hardware.urcc-V1-ndk.so and
// /system_ext/lib64/liboplus-uah-client.so
// ============================================================================
static constexpr const char* kIUrccDescriptor = "vendor.oplus.hardware.urcc.IUrcc";
static constexpr const char* kIUrccInstance = "vendor.oplus.hardware.urcc.IUrcc/default";
static constexpr int32_t kAidlUrccVersion = 1;
static constexpr const char* kAidlUrccHash = "cae43655eaf0af39cbb6d273c5e2206eebe33a10";

static constexpr transaction_code_t kTxUrccInit = 1;
static constexpr transaction_code_t kTxUrccResCtlRequest = 2;
static constexpr transaction_code_t kTxUrccResCtlRelease = 3;
static constexpr transaction_code_t kTxUrccResStateRequest = 4;
static constexpr transaction_code_t kTxUrccResListeningRegister = 5;
static constexpr transaction_code_t kTxUrccResListeningUnRegister = 6;
static constexpr transaction_code_t kTxUrccPropertyGet = 7;
static constexpr transaction_code_t kTxUrccPropertySet = 8;
static constexpr transaction_code_t kTxUrccThermalListeningRegister = 9;
static constexpr transaction_code_t kTxUrccThermalListeningUnRegister = 10;
static constexpr transaction_code_t kTxUahNotifyExt = 11;
static constexpr transaction_code_t kTxSetRelatedSysInfo = 12;
static constexpr transaction_code_t kTxUrccRuleCtl = 13;
static constexpr transaction_code_t kTxUahResCtlRequestBypass = 14;  // FLAG_ONEWAY
static constexpr transaction_code_t kTxGetInterfaceVersion = 16777215;
static constexpr transaction_code_t kTxGetInterfaceHash = 16777214;

// UAH / URCC Request Parcel Types (verified from liboplus-uah-client.so)
static constexpr int32_t kParcelTypeFetchDataset = 16;    // 0x10 (Uah_fetch_dataset)
static constexpr int32_t kParcelTypeFeatureStatus = 17;   // 0x11 (UahGetFeatureStatus)

// Known Resource OpCodes (verified from PhoneManager SuperComputingForVViewModel & UAH client)
static constexpr int32_t kOpGpuBusyPercent = 0x01020220;     // Returns "<pct>%"
static constexpr int32_t kOpGpuMeasureLoading = 0x01020240;  // Returns "<pct>" (float)
static constexpr int32_t kOpCpuCluster0MinFreq = 0x01000010;
static constexpr int32_t kOpCpuCluster0MaxFreq = 0x01000020;
static constexpr int32_t kOpCpuCluster1MinFreq = 0x01000030;
static constexpr int32_t kOpCpuCluster1MaxFreq = 0x01000040;

// MT6789 (tanzanite) sysfs paths (6x A55 policy0 + 2x A76 policy6 + Mali-G57 MC2 GED)
static constexpr const char* kGedGpuUtilPath = "/sys/kernel/ged/hal/gpu_utilization";
static constexpr const char* kMaliCurFreqPath =
        "/sys/class/misc/mali0/device/devfreq/13000000.mali/cur_freq";
static constexpr const char* kMaliMaxFreqPath =
        "/sys/class/misc/mali0/device/devfreq/13000000.mali/max_freq";
static constexpr const char* kMaliMinFreqPath =
        "/sys/class/misc/mali0/device/devfreq/13000000.mali/min_freq";
static constexpr const char* kCpuPolicy0MinPath =
        "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq";
static constexpr const char* kCpuPolicy0CurPath =
        "/sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq";
static constexpr const char* kCpuPolicy6MinPath =
        "/sys/devices/system/cpu/cpufreq/policy6/scaling_min_freq";
static constexpr const char* kCpuPolicy6CurPath =
        "/sys/devices/system/cpu/cpufreq/policy6/scaling_cur_freq";
static constexpr const char* kTopAppUclampMinPath = "/dev/cpuctl/top-app/cpu.uclamp.min";

namespace {

static bool gDryRun = false;
static std::mutex gStateMutex;
static std::atomic<int32_t> gNextHandle{1};
static std::map<std::string, std::string> gProps;

struct BoostLease {
    int32_t handle = 0;
    int64_t expireMs = 0;
    int32_t boostLevel = 0;  // 0 = none, 1 = light, 2 = medium, 3 = high
};
static std::map<int32_t, BoostLease> gActiveLeases;
static int32_t gCurrentBoostLevel = 0;

// ============================================================================
// Parcelables matching vendor.oplus.hardware.urcc-V1-ndk.so byte-for-byte
// ============================================================================
struct UrccRequestData {
    int32_t resId = 0;
    int32_t eventId = 0;
    std::optional<std::string> resValue;
    std::optional<std::string> resPath;
    std::optional<std::string> extraStr;
};

struct UrccRequestParcel {
    int32_t type = 0;
    std::vector<UrccRequestData> items;
    bool screenoffSupport = false;
    int32_t duration = 0;
    int32_t callingPid = 0;
    int32_t callingUid = 0;
    int64_t extraInt64 = 0;
    std::vector<std::optional<std::string>> strList;
    int32_t prio = 0;
    std::optional<std::string> pkgName;
    std::optional<std::string> identity;
    std::vector<uint8_t> otherData;
};

static void writeOkStatus(AParcel* out) {
    AStatus* st = AStatus_newOk();
    AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
}

static binder_status_t readOptionalString(const AParcel* in, std::optional<std::string>& out) {
    struct Ctx {
        std::optional<std::string>* target;
    } ctx{&out};
    auto alloc = [](void* p, int32_t len, char** buf) -> bool {
        auto* c = static_cast<Ctx*>(p);
        if (len < 0) {
            c->target->reset();
            if (buf) *buf = nullptr;
            return true;
        }
        if (len == 0) {
            c->target->emplace();
            if (buf) *buf = nullptr;
            return true;
        }
        c->target->emplace(static_cast<size_t>(len - 1), '\0');
        if (buf) *buf = (*c->target)->data();
        return true;
    };
    return AParcel_readString(in, &ctx, alloc);
}

static binder_status_t readStringStd(const AParcel* in, std::string& out) {
    std::optional<std::string> opt;
    binder_status_t st = readOptionalString(in, opt);
    out = opt.value_or("");
    return st;
}

static binder_status_t writeOptionalString(AParcel* out, const std::optional<std::string>& s) {
    if (!s.has_value()) {
        return AParcel_writeString(out, nullptr, -1);
    }
    return AParcel_writeString(out, s->c_str(), static_cast<int32_t>(s->size()));
}

static binder_status_t readUrccRequestData(const AParcel* in, UrccRequestData& d) {
    int32_t startPos = AParcel_getDataPosition(in);
    int32_t size = 0;
    binder_status_t st = AParcel_readInt32(in, &size);
    if (st != STATUS_OK || size < 4) return STATUS_BAD_VALUE;
    int32_t endPos = startPos + size;

    auto more = [&]() { return AParcel_getDataPosition(in) < endPos; };
    if (more() && (st = AParcel_readInt32(in, &d.resId)) != STATUS_OK) goto done;
    if (more() && (st = AParcel_readInt32(in, &d.eventId)) != STATUS_OK) goto done;
    if (more() && (st = readOptionalString(in, d.resValue)) != STATUS_OK) goto done;
    if (more() && (st = readOptionalString(in, d.resPath)) != STATUS_OK) goto done;
    if (more() && (st = readOptionalString(in, d.extraStr)) != STATUS_OK) goto done;

done:
    AParcel_setDataPosition(in, endPos);
    return st;
}

static binder_status_t writeUrccRequestData(AParcel* out, const UrccRequestData& d) {
    int32_t startPos = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);  // placeholder size
    AParcel_writeInt32(out, d.resId);
    AParcel_writeInt32(out, d.eventId);
    writeOptionalString(out, d.resValue);
    writeOptionalString(out, d.resPath);
    writeOptionalString(out, d.extraStr);
    int32_t endPos = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, startPos);
    AParcel_writeInt32(out, endPos - startPos);
    AParcel_setDataPosition(out, endPos);
    return STATUS_OK;
}

static binder_status_t readUrccRequestDataArray(const AParcel* in,
                                                std::vector<UrccRequestData>& vec) {
    vec.clear();
    int32_t count = -1;
    binder_status_t st = AParcel_readInt32(in, &count);
    if (st != STATUS_OK) return st;
    if (count <= 0) return STATUS_OK;
    if (count > 256) count = 256;
    vec.reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; ++i) {
        int32_t nonNull = 0;
        st = AParcel_readInt32(in, &nonNull);
        if (st != STATUS_OK) return st;
        UrccRequestData item;
        if (nonNull != 0) {
            st = readUrccRequestData(in, item);
            if (st != STATUS_OK) return st;
        }
        vec.push_back(std::move(item));
    }
    return STATUS_OK;
}

static binder_status_t writeUrccRequestDataArray(AParcel* out,
                                                 const std::vector<UrccRequestData>& vec) {
    AParcel_writeInt32(out, static_cast<int32_t>(vec.size()));
    for (const auto& item : vec) {
        AParcel_writeInt32(out, 1);  // non-null element indicator
        writeUrccRequestData(out, item);
    }
    return STATUS_OK;
}

static binder_status_t readUrccRequestParcel(const AParcel* in, UrccRequestParcel& p) {
    int32_t nonNull = 0;
    binder_status_t st = AParcel_readInt32(in, &nonNull);
    if (st != STATUS_OK) return st;
    if (nonNull == 0) return STATUS_OK;

    int32_t startPos = AParcel_getDataPosition(in);
    int32_t size = 0;
    st = AParcel_readInt32(in, &size);
    if (st != STATUS_OK || size < 4) return STATUS_BAD_VALUE;
    int32_t endPos = startPos + size;

    auto more = [&]() { return AParcel_getDataPosition(in) < endPos; };
    if (more() && (st = AParcel_readInt32(in, &p.type)) != STATUS_OK) goto done;
    if (more() && (st = readUrccRequestDataArray(in, p.items)) != STATUS_OK) goto done;
    if (more() && (st = AParcel_readBool(in, &p.screenoffSupport)) != STATUS_OK) goto done;
    if (more() && (st = AParcel_readInt32(in, &p.duration)) != STATUS_OK) goto done;
    if (more() && (st = AParcel_readInt32(in, &p.callingPid)) != STATUS_OK) goto done;
    if (more() && (st = AParcel_readInt32(in, &p.callingUid)) != STATUS_OK) goto done;
    if (more() && (st = AParcel_readInt64(in, &p.extraInt64)) != STATUS_OK) goto done;
    if (more()) {
        int32_t sCount = -1;
        if ((st = AParcel_readInt32(in, &sCount)) != STATUS_OK) goto done;
        if (sCount > 0 && sCount <= 128) {
            p.strList.resize(static_cast<size_t>(sCount));
            for (int32_t i = 0; i < sCount; ++i) {
                if ((st = readOptionalString(in, p.strList[i])) != STATUS_OK) goto done;
            }
        }
    }
    if (more() && (st = AParcel_readInt32(in, &p.prio)) != STATUS_OK) goto done;
    if (more()) {
        AIBinder* cb = nullptr;
        st = AParcel_readStrongBinder(in, &cb);
        if (cb) AIBinder_decStrong(cb);
        if (st != STATUS_OK) goto done;
    }
    if (more() && (st = readOptionalString(in, p.pkgName)) != STATUS_OK) goto done;
    if (more() && (st = readOptionalString(in, p.identity)) != STATUS_OK) goto done;

done:
    AParcel_setDataPosition(in, endPos);
    return STATUS_OK;
}

// ============================================================================
// MT6789 Hardware Telemetry & Boost Helpers
// ============================================================================
static int64_t monotonicMs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + (ts.tv_nsec / 1000000LL);
}

static bool readTextFile(const char* path, std::string& out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[512];
    ssize_t r = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (r <= 0) return false;
    buf[r] = '\0';
    out.assign(buf, static_cast<size_t>(r));
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return true;
}

static bool writeTextFile(const char* path, const char* val) {
    if (gDryRun) return true;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = static_cast<ssize_t>(strlen(val));
    ssize_t w = write(fd, val, static_cast<size_t>(n));
    close(fd);
    return w == n;
}

static int readGpuBusyPercent() {
    if (gDryRun) return 24;

    // 1. Primary: MediaTek GED HAL GPU utilization ("<util_pct> <active> <idle>")
    std::string txt;
    if (readTextFile(kGedGpuUtilPath, txt) && !txt.empty()) {
        int util = -1;
        if (sscanf(txt.c_str(), "%d", &util) == 1 && util >= 0 && util <= 100) {
            return util;
        }
    }

    // 2. Fallback: Mali-G57 MC2 devfreq cur_freq / max_freq scaled utilization
    std::string curS, maxS, minS;
    if (readTextFile(kMaliCurFreqPath, curS) && readTextFile(kMaliMaxFreqPath, maxS)) {
        long long curF = strtoll(curS.c_str(), nullptr, 10);
        long long maxF = strtoll(maxS.c_str(), nullptr, 10);
        long long minF = 0;
        if (readTextFile(kMaliMinFreqPath, minS)) {
            minF = strtoll(minS.c_str(), nullptr, 10);
        }
        if (maxF > 0 && curF >= 0) {
            if (curF <= minF) return 5;
            long long pct = ((curF - minF) * 95LL) / std::max<long long>(1LL, maxF - minF) + 5LL;
            return static_cast<int>(std::clamp<long long>(pct, 0, 100));
        }
    }
    return 10;
}

static void applyBoostLevelLocked(int32_t level) {
    if (level == gCurrentBoostLevel) return;
    gCurrentBoostLevel = level;
    if (gDryRun) return;

    // MT6789 frequencies: policy0 (A55: 500MHz..2.0GHz), policy6 (A76: 725MHz..2.2GHz)
    if (level <= 0) {
        writeTextFile(kCpuPolicy0MinPath, "500000");
        writeTextFile(kCpuPolicy6MinPath, "725000");
        writeTextFile(kTopAppUclampMinPath, "0");
    } else if (level == 1) {
        writeTextFile(kCpuPolicy0MinPath, "1000000");
        writeTextFile(kCpuPolicy6MinPath, "1200000");
        writeTextFile(kTopAppUclampMinPath, "15");
    } else if (level == 2) {
        writeTextFile(kCpuPolicy0MinPath, "1400000");
        writeTextFile(kCpuPolicy6MinPath, "1600000");
        writeTextFile(kTopAppUclampMinPath, "30");
    } else {
        writeTextFile(kCpuPolicy0MinPath, "1700000");
        writeTextFile(kCpuPolicy6MinPath, "2000000");
        writeTextFile(kTopAppUclampMinPath, "50");
    }
}

static void recomputeBoostLocked() {
    int64_t now = monotonicMs();
    int32_t maxLevel = 0;
    for (auto it = gActiveLeases.begin(); it != gActiveLeases.end();) {
        if (it->second.expireMs > 0 && now >= it->second.expireMs) {
            it = gActiveLeases.erase(it);
        } else {
            maxLevel = std::max(maxLevel, it->second.boostLevel);
            ++it;
        }
    }
    applyBoostLevelLocked(maxLevel);
}

static int32_t classifyBoostLevel(const UrccRequestParcel& p) {
    if (p.duration <= 0 && p.items.empty()) return 0;
    // Detect boost requests from event/resource requests without locking indefinitely
    int32_t dur = p.duration;
    if (dur > 0 && dur <= 5000) {
        if (p.prio >= 2 || dur >= 1500) return 2;
        return 1;
    }
    return 0;
}

static int32_t handleResCtlRequest(const UrccRequestParcel& p) {
    int32_t handle = gNextHandle.fetch_add(1);
    int32_t level = classifyBoostLevel(p);
    if (level > 0) {
        int32_t dur = std::clamp(p.duration > 0 ? p.duration : 500, 50, 5000);
        std::lock_guard<std::mutex> lock(gStateMutex);
        BoostLease lease;
        lease.handle = handle;
        lease.expireMs = monotonicMs() + dur;
        lease.boostLevel = level;
        gActiveLeases[handle] = lease;
        recomputeBoostLocked();
    }
    return handle;
}

static void handleResCtlRelease(int32_t handle) {
    std::lock_guard<std::mutex> lock(gStateMutex);
    if (gActiveLeases.erase(handle) > 0) {
        recomputeBoostLocked();
    }
}

static std::vector<UrccRequestData> handleResStateRequest(const UrccRequestParcel& p) {
    std::vector<UrccRequestData> out;
    int gpuPct = readGpuBusyPercent();

    if (p.type == kParcelTypeFeatureStatus) {
        // UahGetFeatureStatus: client parses out[0].resValue via std::stoi(val, 10)
        // Return "1" (enabled) so ColorOS CPU Vitalization / UAH subsystems stay active.
        if (p.items.empty()) {
            UrccRequestData d;
            d.resId = 0;
            d.resValue = "1";
            out.push_back(std::move(d));
        } else {
            for (const auto& req : p.items) {
                UrccRequestData d;
                d.resId = req.resId;
                d.eventId = req.eventId;
                d.resValue = "1";
                out.push_back(std::move(d));
            }
        }
        return out;
    }

    if (p.type == kParcelTypeFetchDataset) {
        // Uah_fetch_dataset: return populated items for any requested keys
        for (const auto& req : p.items) {
            UrccRequestData d = req;
            if (req.resId == kOpGpuBusyPercent) {
                d.resValue = std::to_string(gpuPct) + "%";
            } else if (req.resId == kOpGpuMeasureLoading) {
                d.resValue = std::to_string(gpuPct);
            } else {
                d.resValue = "0";
            }
            out.push_back(std::move(d));
        }
        return out;
    }

    // Standard UahResStateRequest / UahMutiResStateRequest
    for (const auto& req : p.items) {
        UrccRequestData d;
        d.resId = req.resId;
        d.eventId = req.eventId;
        d.resPath = req.resPath;

        if (req.resId == kOpGpuBusyPercent) {
            d.resValue = std::to_string(gpuPct) + "%";
            ALOGI("urccResStateRequest(0x%08x GPU_BUSY) -> '%s'", req.resId, d.resValue->c_str());
        } else if (req.resId == kOpGpuMeasureLoading) {
            d.resValue = std::to_string(gpuPct);
            ALOGI("urccResStateRequest(0x%08x GPU_LOADING) -> '%s'", req.resId, d.resValue->c_str());
        } else if (req.resId == kOpCpuCluster0MinFreq || req.resId == kOpCpuCluster0MaxFreq) {
            std::string f = "1000000";
            readTextFile(kCpuPolicy0CurPath, f);
            d.resValue = f;
        } else if (req.resId == kOpCpuCluster1MinFreq || req.resId == kOpCpuCluster1MaxFreq) {
            std::string f = "1200000";
            readTextFile(kCpuPolicy6CurPath, f);
            d.resValue = f;
        } else if (req.resPath.has_value() && !req.resPath->empty()) {
            std::string val;
            if (readTextFile(req.resPath->c_str(), val)) {
                d.resValue = val;
            } else {
                d.resValue = "0";
            }
        } else {
            d.resValue = "0";
        }
        out.push_back(std::move(d));
    }
    return out;
}

static void leaseReaperThread() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::lock_guard<std::mutex> lock(gStateMutex);
        if (!gActiveLeases.empty()) {
            recomputeBoostLocked();
        }
    }
}

// ============================================================================
// AIDL Binder Transaction Handler
// ============================================================================
static void* onCreateUrcc(void* args) { return args; }
static void onDestroyUrcc(void*) {}

static binder_status_t onTransactUrcc(
        AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    switch (code) {
        case kTxUrccInit: {
            ALOGI("IUrcc::urccInit() -> OK");
            writeOkStatus(out);
            return STATUS_OK;
        }
        case kTxUrccResCtlRequest: {
            UrccRequestParcel req;
            readUrccRequestParcel(in, req);
            int32_t handle = handleResCtlRequest(req);
            writeOkStatus(out);
            AParcel_writeInt32(out, handle);
            return STATUS_OK;
        }
        case kTxUrccResCtlRelease: {
            int32_t handle = 0;
            AParcel_readInt32(in, &handle);
            handleResCtlRelease(handle);
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case kTxUrccResStateRequest: {
            UrccRequestParcel req;
            readUrccRequestParcel(in, req);
            std::vector<UrccRequestData> resp = handleResStateRequest(req);
            writeOkStatus(out);
            writeUrccRequestDataArray(out, resp);
            return STATUS_OK;
        }
        case kTxUrccResListeningRegister: {
            UrccRequestParcel req;
            readUrccRequestParcel(in, req);
            AIBinder* cb = nullptr;
            AParcel_readStrongBinder(in, &cb);
            if (cb) AIBinder_decStrong(cb);
            int32_t handle = gNextHandle.fetch_add(1);
            writeOkStatus(out);
            AParcel_writeInt32(out, handle);
            return STATUS_OK;
        }
        case kTxUrccResListeningUnRegister:
        case kTxUrccThermalListeningUnRegister: {
            int32_t handle = 0;
            AParcel_readInt32(in, &handle);
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case kTxUrccPropertyGet: {
            std::string key;
            readStringStd(in, key);
            std::string val;
            {
                std::lock_guard<std::mutex> lock(gStateMutex);
                auto it = gProps.find(key);
                if (it != gProps.end()) val = it->second;
            }
            writeOkStatus(out);
            AParcel_writeString(out, val.c_str(), static_cast<int32_t>(val.size()));
            return STATUS_OK;
        }
        case kTxUrccPropertySet: {
            std::string key, val;
            readStringStd(in, key);
            readStringStd(in, val);
            {
                std::lock_guard<std::mutex> lock(gStateMutex);
                gProps[key] = val;
            }
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case kTxUrccThermalListeningRegister: {
            int32_t count = 0;
            AParcel_readInt32(in, &count);
            for (int32_t i = 0; i < count && i < 256; ++i) {
                int32_t dummy = 0;
                AParcel_readInt32(in, &dummy);
            }
            AIBinder* cb = nullptr;
            AParcel_readStrongBinder(in, &cb);
            if (cb) AIBinder_decStrong(cb);
            int32_t handle = gNextHandle.fetch_add(1);
            writeOkStatus(out);
            AParcel_writeInt32(out, handle);
            return STATUS_OK;
        }
        case kTxUahNotifyExt: {
            int32_t a = 0, b = 0, count = 0;
            AParcel_readInt32(in, &a);
            AParcel_readInt32(in, &b);
            AParcel_readInt32(in, &count);
            for (int32_t i = 0; i < count && i < 256; ++i) {
                int32_t dummy = 0;
                AParcel_readInt32(in, &dummy);
            }
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case kTxSetRelatedSysInfo: {
            int32_t infoType = 0;
            AParcel_readInt32(in, &infoType);
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case kTxUrccRuleCtl: {
            int32_t ruleId = 0, status = 0;
            AParcel_readInt32(in, &ruleId);
            AParcel_readInt32(in, &status);
            std::vector<UrccRequestData> data;
            readUrccRequestDataArray(in, data);
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        case kTxUahResCtlRequestBypass: {
            UrccRequestParcel req;
            readUrccRequestParcel(in, req);
            handleResCtlRequest(req);
            return STATUS_OK;  // oneway
        }
        case kTxGetInterfaceVersion: {
            writeOkStatus(out);
            AParcel_writeInt32(out, kAidlUrccVersion);
            return STATUS_OK;
        }
        case kTxGetInterfaceHash: {
            writeOkStatus(out);
            AParcel_writeString(out, kAidlUrccHash, static_cast<int32_t>(strlen(kAidlUrccHash)));
            return STATUS_OK;
        }
        default:
            ALOGW("IUrcc: unknown tx=%u", code);
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

// ============================================================================
// Self-test
// ============================================================================
static void writeTestUrccParcel(AParcel* out, int32_t type,
                                const std::vector<UrccRequestData>& items, int32_t duration) {
    AParcel_writeInt32(out, 1);  // non-null parcelable
    int32_t startPos = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);  // placeholder size
    AParcel_writeInt32(out, type);
    writeUrccRequestDataArray(out, items);
    AParcel_writeBool(out, false);
    AParcel_writeInt32(out, duration);
    AParcel_writeInt32(out, getpid());
    AParcel_writeInt32(out, getuid());
    AParcel_writeInt64(out, 0);
    AParcel_writeInt32(out, 0);  // empty string array
    AParcel_writeInt32(out, 1);  // prio
    AParcel_writeStrongBinder(out, nullptr);
    AParcel_writeString(out, "com.coloros.phonemanager", 24);
    AParcel_writeString(out, "selftest", 8);
    AParcel_writeByteArray(out, nullptr, -1);
    int32_t endPos = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, startPos);
    AParcel_writeInt32(out, endPos - startPos);
    AParcel_setDataPosition(out, endPos);
}

static int runSelfTest() {
    printf("[UrccAidlBridge v1] Running self-test...\n");
    gDryRun = true;

    AIBinder_Class* cls =
            AIBinder_Class_define(kIUrccDescriptor, onCreateUrcc, onDestroyUrcc, onTransactUrcc);
    AIBinder* b = AIBinder_new(cls, nullptr);
    AIBinder_markVintfStability(b);

    AParcel *in = nullptr, *out = nullptr;
    AStatus* st = nullptr;
    int32_t ver = -1;
    std::string hash;

    // 1. Version & hash
    AIBinder_prepareTransaction(b, &in);
    AIBinder_transact(b, kTxGetInterfaceVersion, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    AParcel_readInt32(out, &ver);
    AStatus_delete(st);
    AParcel_delete(out);

    in = nullptr;
    out = nullptr;
    st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AIBinder_transact(b, kTxGetInterfaceHash, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    readStringStd(out, hash);
    AStatus_delete(st);
    AParcel_delete(out);

    // 2. GPU busy state request (0x01020220 -> "24%")
    UrccRequestData qGpu;
    qGpu.resId = kOpGpuBusyPercent;
    in = nullptr;
    out = nullptr;
    st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    writeTestUrccParcel(in, 0, {qGpu}, 0);
    AIBinder_transact(b, kTxUrccResStateRequest, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    std::vector<UrccRequestData> gpuOut;
    readUrccRequestDataArray(out, gpuOut);
    AStatus_delete(st);
    AParcel_delete(out);
    std::string gpuVal = (!gpuOut.empty() && gpuOut[0].resValue) ? *gpuOut[0].resValue : "";

    // 3. Feature status request (type=17 -> "1")
    UrccRequestData qFeat;
    qFeat.resId = 1001;
    in = nullptr;
    out = nullptr;
    st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    writeTestUrccParcel(in, kParcelTypeFeatureStatus, {qFeat}, 0);
    AIBinder_transact(b, kTxUrccResStateRequest, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    std::vector<UrccRequestData> featOut;
    readUrccRequestDataArray(out, featOut);
    AStatus_delete(st);
    AParcel_delete(out);
    std::string featVal = (!featOut.empty() && featOut[0].resValue) ? *featOut[0].resValue : "";

    // 4. Boost acquire + release
    in = nullptr;
    out = nullptr;
    st = nullptr;
    int32_t handle = -1;
    AIBinder_prepareTransaction(b, &in);
    writeTestUrccParcel(in, 1, {}, 1000);
    AIBinder_transact(b, kTxUrccResCtlRequest, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    AParcel_readInt32(out, &handle);
    AStatus_delete(st);
    AParcel_delete(out);
    int32_t boostAfterAcq = gCurrentBoostLevel;

    in = nullptr;
    out = nullptr;
    st = nullptr;
    int32_t relRet = -1;
    AIBinder_prepareTransaction(b, &in);
    AParcel_writeInt32(in, handle);
    AIBinder_transact(b, kTxUrccResCtlRelease, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    AParcel_readInt32(out, &relRet);
    AStatus_delete(st);
    AParcel_delete(out);
    int32_t boostAfterRel = gCurrentBoostLevel;

    AIBinder_decStrong(b);

    printf("  ver=%d hash=%s gpu='%s' feat='%s' handle=%d boostAcq=%d boostRel=%d relRet=%d\n", ver,
           hash.c_str(), gpuVal.c_str(), featVal.c_str(), handle, boostAfterAcq, boostAfterRel,
           relRet);

    return (ver == 1 && hash == kAidlUrccHash && gpuVal == "24%" && featVal == "1" && handle > 0 &&
            boostAfterAcq >= 1 && boostAfterRel == 0 && relRet == 0)
                   ? 0
                   : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
        return runSelfTest();
    }

    BRIDGE_LOG_BOOT("UrccAidlBridge v1 starting (MT6789 CPU/GPU/GED -> ColorOS IUrcc V1, debug prop=%s)...",
                    cos_bridge_log::kDebugPropName);

    std::thread(leaseReaperThread).detach();

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    AIBinder_Class* cls =
            AIBinder_Class_define(kIUrccDescriptor, onCreateUrcc, onDestroyUrcc, onTransactUrcc);
    AIBinder* binder = AIBinder_new(cls, nullptr);
    AIBinder_markVintfStability(binder);

    binder_status_t st = AServiceManager_addService(binder, kIUrccInstance);
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", kIUrccInstance, st);
        return 1;
    }
    BRIDGE_LOG_BOOT("Registered %s successfully!", kIUrccInstance);
    ABinderProcess_joinThreadPool();
    ALOGE("ABinderProcess_joinThreadPool() exited unexpectedly!");
    return 1;
}
