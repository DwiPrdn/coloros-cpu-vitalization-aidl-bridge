#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define LOG_TAG "PerformanceAidlProxy"
#include "bridge_log.h"

// Platform LL-NDK libbinder_ndk symbols
extern "C" {
binder_status_t AServiceManager_addService(AIBinder* binder, const char* instance);
AIBinder* AServiceManager_checkService(const char* instance);
bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
void ABinderProcess_startThreadPool(void);
void ABinderProcess_joinThreadPool(void);
void AIBinder_markVintfStability(AIBinder* binder);
binder_status_t AParcel_appendFrom(const AParcel* from, AParcel* to, int32_t start, int32_t size);
int32_t AParcel_getDataSize(const AParcel* parcel);
}

// ============================================================================
// ColorOS 17 vendor.oplus.hardware.performance.IPerformance V2 AIDL Proxy
// Verified from /vendor/odm/lib64/vendor.oplus.hardware.performance-V2-ndk_platform.so
//   - tx=36: getHICpuLoading() -> String (live /proc/stat CPU utilization)
//   - tx=52: getOswapVersion() -> int (OSwap / RAM Expansion version when zRAM writeback active)
//   - tx=67: hybridswap_zram_para_read(int action) -> String
//   - tx=68: hybridswap_zram_para_write(int action, String val) -> int
//   - tx=97: readNandswapProc(String name) -> String
//   - tx=145: writeNandswapProc(String name, String val) -> int
//     Bridges ColorOS RAM Expansion / HybridSwap AIDL calls directly onto standard
//     Android kernel CONFIG_ZRAM_WRITEBACK (/sys/block/zram0/{backing_dev,bd_stat,
//     mm_stat,disksize,idle,writeback,writeback_limit,writeback_limit_enable}),
//     while forwarding all other IPerformance transactions to the stock HAL child.
// ============================================================================
static constexpr const char* kIPerfDescriptor = "vendor.oplus.hardware.performance.IPerformance";
static constexpr const char* kIPerfInstance =
        "vendor.oplus.hardware.performance.IPerformance/default";
static constexpr const char* kStockPerfBinary =
        "/vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service-stock";
static constexpr int32_t kAidlPerfVersion = 2;
static constexpr const char* kAidlPerfHash = "acb8b4f9dbecfc3818e1b9e0e203b191d2ba7648";

static constexpr transaction_code_t kTxGetHICpuLoading = 36;
static constexpr transaction_code_t kTxGetOswapVersion = 52;
static constexpr transaction_code_t kTxHybridswapZramRead = 67;
static constexpr transaction_code_t kTxHybridswapZramWrite = 68;
static constexpr transaction_code_t kTxReadNandswapProc = 97;
static constexpr transaction_code_t kTxWriteNandswapProc = 145;
static constexpr transaction_code_t kTxGetInterfaceVersion = 16777215;
static constexpr transaction_code_t kTxGetInterfaceHash = 16777214;

namespace {

static std::mutex gStockMutex;
static AIBinder* gStockPerf = nullptr;
static pid_t gStockPid = -1;

static std::mutex gCpuMutex;
static std::string gCachedCpuLoading = "cur_cpuloading:12\n";
static std::atomic<int> gLastCpuPct{12};
static std::atomic<bool> gStopSampler{false};

// RAM Expansion / Android zRAM Writeback state
static std::atomic<bool> gWritebackEnabled{true};
static std::atomic<bool> gSwapdPaused{false};
static std::atomic<int> gHybridLogLevel{1};
static std::atomic<bool> gDryRun{false};

static bool readTextFile(const char* path, std::string& out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 0) return false;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    out.assign(buf, static_cast<size_t>(n));
    return true;
}

static bool writeTextFile(const char* path, const std::string& val) {
    if (gDryRun.load()) return true;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = write(fd, val.c_str(), val.size());
    close(fd);
    return n == static_cast<ssize_t>(val.size());
}

static bool isZramBackingActive() {
    std::string bdev;
    if (!readTextFile("/sys/block/zram0/backing_dev", bdev)) return false;
    return !bdev.empty() && bdev != "none";
}

struct ZramStats {
    uint64_t origDataBytes = 0;
    uint64_t comprDataBytes = 0;
    uint64_t memUsedTotal = 0;
    uint64_t diskSizeBytes = 0;
    uint64_t bdCountPages = 0;
    uint64_t bdReadsPages = 0;
    uint64_t bdWritesPages = 0;
};

static ZramStats readZramStats() {
    ZramStats z{};
    std::string s;
    if (readTextFile("/sys/block/zram0/mm_stat", s)) {
        unsigned long long a = 0, b = 0, c = 0;
        if (sscanf(s.c_str(), "%llu %llu %llu", &a, &b, &c) >= 3) {
            z.origDataBytes = a;
            z.comprDataBytes = b;
            z.memUsedTotal = c;
        }
    }
    if (readTextFile("/sys/block/zram0/disksize", s)) {
        z.diskSizeBytes = strtoull(s.c_str(), nullptr, 10);
    }
    if (readTextFile("/sys/block/zram0/bd_stat", s)) {
        unsigned long long cnt = 0, rd = 0, wr = 0;
        if (sscanf(s.c_str(), "%llu %llu %llu", &cnt, &rd, &wr) >= 3) {
            z.bdCountPages = cnt;
            z.bdReadsPages = rd;
            z.bdWritesPages = wr;
        }
    }
    return z;
}

static std::string handleHybridswapZramRead(int32_t action) {
    bool active = isZramBackingActive();
    ZramStats z = readZramStats();
    switch (action) {
        case 0:  // hybridswap_enable
        case 1:  // hybridswap_core_enable
            return (active && gWritebackEnabled.load()) ? "1\n" : "0\n";
        case 2:  // hybridswap_dev_life
            return "0\n";
        case 3:  // hybridswap_loglevel
            return std::to_string(gHybridLogLevel.load()) + "\n";
        case 4: {  // hybridswap_quota_day (bytes)
            std::string lim;
            uint64_t pages = 0;
            if (readTextFile("/sys/block/zram0/writeback_limit", lim)) {
                pages = strtoull(lim.c_str(), nullptr, 10);
            }
            return std::to_string(pages * 4096ULL) + "\n";
        }
        case 5:  // hybridswap_swapd_pause
            return gSwapdPaused.load() ? "1\n" : "0\n";
        case 6: {  // hybridswap_zram_increase (MB)
            char prop[PROP_VALUE_MAX] = {0};
            int gb = 0;
            if (__system_property_get("persist.sys.oplus.nandswap.swapsize.curr", prop) > 0) {
                gb = atoi(prop);
            }
            int incMb = (active && gb > 0) ? (gb * 512) : 0;
            return std::to_string(incMb) + "\n";
        }
        case 7:  // hybridswap_vmstat
        case 8:  // hybridswap_stat_snap
        case 9: {  // hybridswap_report
            char buf[384];
            snprintf(buf, sizeof(buf),
                     "hybridswap_out_times: %llu\n"
                     "hybridswap_out_comp_size: %llu\n"
                     "hybridswap_in_times: %llu\n"
                     "hybridswap_stored_pages: %llu\n"
                     "hybridswap_stored_size: %llu\n"
                     "zram_orig_data_size: %llu\n"
                     "zram_compr_data_size: %llu\n"
                     "zram_disksize: %llu\n",
                     static_cast<unsigned long long>(z.bdWritesPages),
                     static_cast<unsigned long long>(z.bdWritesPages * 4ULL),
                     static_cast<unsigned long long>(z.bdReadsPages),
                     static_cast<unsigned long long>(z.bdCountPages),
                     static_cast<unsigned long long>(z.bdCountPages * 4ULL),
                     static_cast<unsigned long long>(z.origDataBytes / 1024ULL),
                     static_cast<unsigned long long>(z.comprDataBytes / 1024ULL),
                     static_cast<unsigned long long>(z.diskSizeBytes / 1024ULL));
            return std::string(buf);
        }
        default:
            return "";
    }
}

static int32_t handleHybridswapZramWrite(int32_t action, const std::string& val) {
    switch (action) {
        case 0:  // hybridswap_enable
        case 1:  // hybridswap_core_enable
            gWritebackEnabled.store(val != "0" && val != "false");
            return 0;
        case 2:  // hybridswap_dev_life
            if (val == "1") gWritebackEnabled.store(false);
            return 0;
        case 3:  // hybridswap_loglevel
            gHybridLogLevel.store(atoi(val.c_str()));
            return 0;
        case 4: {  // hybridswap_quota_day (bytes -> 4KB pages)
            unsigned long long bytes = strtoull(val.c_str(), nullptr, 10);
            if (bytes > 0) {
                unsigned long long pages = (bytes >= 4096ULL) ? (bytes / 4096ULL) : bytes;
                writeTextFile("/sys/block/zram0/writeback_limit_enable", "1");
                writeTextFile("/sys/block/zram0/writeback_limit", std::to_string(pages));
            }
            return 0;
        }
        case 5:  // hybridswap_swapd_pause
            gSwapdPaused.store(val != "0" && val != "false");
            return 0;
        case 6:  // hybridswap_zram_increase
            return 0;
        default:
            return 0;
    }
}

// Low-overhead periodic Android zRAM writeback manager (0.0% idle CPU, wakes every 120s).
// Moves incompressible ("huge") and >=2min cold ("idle") zRAM pages to /data/nandswap/swapfile
// via kernel CONFIG_ZRAM_WRITEBACK when backing_dev is attached.
static void zramWritebackThread() {
    bool markedIdle = false;
    while (!gStopSampler.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(120));
        if (gStopSampler.load()) break;
        if (!gWritebackEnabled.load() || gSwapdPaused.load()) {
            markedIdle = false;
            continue;
        }
        if (!isZramBackingActive()) {
            markedIdle = false;
            continue;
        }
        ZramStats z = readZramStats();
        if (z.diskSizeBytes == 0 || z.origDataBytes < (z.diskSizeBytes * 30ULL) / 100ULL) {
            markedIdle = false;
            continue;
        }
        // Always spill incompressible ("huge") pages to UFS backing store
        writeTextFile("/sys/block/zram0/writeback", "huge");
        if (!markedIdle) {
            if (writeTextFile("/sys/block/zram0/idle", "all")) {
                markedIdle = true;
            }
        } else {
            writeTextFile("/sys/block/zram0/writeback", "idle");
            markedIdle = false;
        }
    }
}

struct CpuSample {
    uint64_t total = 0;
    uint64_t idle = 0;
};

static bool readProcStat(CpuSample& totalSample, std::vector<CpuSample>& perCore) {
    FILE* f = fopen("/proc/stat", "re");
    if (!f) return false;
    perCore.clear();
    char line[256];
    bool gotTotal = false;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cpu", 3) != 0) break;
        unsigned long long user = 0, nice = 0, sys = 0, idle = 0, iowait = 0, irq = 0, softirq = 0,
                           steal = 0;
        char label[16]{};
        int n = sscanf(line, "%15s %llu %llu %llu %llu %llu %llu %llu %llu", label, &user, &nice,
                       &sys, &idle, &iowait, &irq, &softirq, &steal);
        if (n < 5) continue;
        CpuSample s;
        s.idle = idle + iowait;
        s.total = user + nice + sys + idle + iowait + irq + softirq + steal;
        if (strcmp(label, "cpu") == 0) {
            totalSample = s;
            gotTotal = true;
        } else {
            perCore.push_back(s);
        }
    }
    fclose(f);
    return gotTotal;
}

static int calcPct(const CpuSample& prev, const CpuSample& cur) {
    uint64_t dTotal = (cur.total > prev.total) ? (cur.total - prev.total) : 0;
    uint64_t dIdle = (cur.idle > prev.idle) ? (cur.idle - prev.idle) : 0;
    if (dTotal == 0) return 0;
    uint64_t busy = (dTotal > dIdle) ? (dTotal - dIdle) : 0;
    int pct = static_cast<int>((busy * 100ULL + (dTotal / 2ULL)) / dTotal);
    return std::clamp(pct, 0, 100);
}

static void sampleCpuOnce(CpuSample& prevTotal, std::vector<CpuSample>& prevCores, bool& hasPrev) {
    CpuSample curTotal;
    std::vector<CpuSample> curCores;
    if (!readProcStat(curTotal, curCores)) return;

    if (!hasPrev) {
        prevTotal = curTotal;
        prevCores = curCores;
        hasPrev = true;
        return;
    }

    int totalPct = calcPct(prevTotal, curTotal);
    std::string formatted = "cur_cpuloading:" + std::to_string(totalPct) + "\n";
    size_t nCores = std::min(prevCores.size(), curCores.size());
    for (size_t i = 0; i < nCores; ++i) {
        int cp = calcPct(prevCores[i], curCores[i]);
        formatted += "cpu" + std::to_string(i) + "_loading:" + std::to_string(cp) + "\n";
    }

    prevTotal = curTotal;
    prevCores = curCores;

    gLastCpuPct.store(totalPct);
    std::lock_guard<std::mutex> lock(gCpuMutex);
    gCachedCpuLoading = std::move(formatted);
}

static void cpuSamplerThread() {
    CpuSample prevTotal;
    std::vector<CpuSample> prevCores;
    bool hasPrev = false;
    sampleCpuOnce(prevTotal, prevCores, hasPrev);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    sampleCpuOnce(prevTotal, prevCores, hasPrev);

    while (!gStopSampler.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        sampleCpuOnce(prevTotal, prevCores, hasPrev);
    }
}

static void writeOkStatus(AParcel* out) {
    AStatus* st = AStatus_newOk();
    AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
}

static std::string readParcelStr(const AParcel* in) {
    std::string s;
    auto alloc = [](void* ptr, int32_t len, char** buf) -> bool {
        auto* str = static_cast<std::string*>(ptr);
        if (len <= 0) {
            str->clear();
            if (buf) *buf = nullptr;
            return true;
        }
        str->resize(static_cast<size_t>(len - 1));
        *buf = str->data();
        return true;
    };
    AParcel_readString(in, &s, alloc);
    return s;
}

static binder_status_t forwardRawTransaction(
        AIBinder* target, transaction_code_t code, const AParcel* in, AParcel* out) {
    if (!target) return STATUS_DEAD_OBJECT;

    AParcel* fwdIn = nullptr;
    binder_status_t st = AIBinder_prepareTransaction(target, &fwdIn);
    if (st != STATUS_OK || !fwdIn) {
        ALOGE("forwardRaw(tx=%u): prepareTransaction failed (%d)", code, st);
        return st != STATUS_OK ? st : STATUS_UNKNOWN_ERROR;
    }

    int32_t inPos = AParcel_getDataPosition(in);
    int32_t inSize = AParcel_getDataSize(in);
    if (inSize > inPos) {
        st = AParcel_appendFrom(in, fwdIn, inPos, inSize - inPos);
        if (st != STATUS_OK) {
            AParcel_delete(fwdIn);
            return st;
        }
    }

    AParcel* fwdOut = nullptr;
    uint32_t txFlags = (out == nullptr) ? FLAG_ONEWAY : 0;
    st = AIBinder_transact(target, code, &fwdIn, &fwdOut, txFlags);
    if (st != STATUS_OK) {
        if (fwdOut) AParcel_delete(fwdOut);
        return st;
    }

    if (fwdOut && out) {
        int32_t outSize = AParcel_getDataSize(fwdOut);
        if (outSize > 0) {
            st = AParcel_appendFrom(fwdOut, out, 0, outSize);
        }
    }
    if (fwdOut) AParcel_delete(fwdOut);
    return st;
}

static AIBinder_Class* gPerfClass = nullptr;

static AIBinder* getStockBinder() {
    std::lock_guard<std::mutex> lock(gStockMutex);
    if (gStockPerf) {
        AIBinder_incStrong(gStockPerf);
    }
    return gStockPerf;
}

static void spawnAndGrabStockHal() {
    if (access(kStockPerfBinary, X_OK) != 0) {
        ALOGW("Stock perf binary %s not present (running standalone)", kStockPerfBinary);
        return;
    }

    pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        execl(kStockPerfBinary, kStockPerfBinary, nullptr);
        _exit(127);
    }
    if (pid < 0) {
        ALOGE("fork() for stock perf HAL failed: errno=%d", errno);
        return;
    }
    gStockPid = pid;
    ALOGI("Spawned stock perf HAL child pid=%d; waiting for registration...", pid);

    for (int i = 0; i < 60; ++i) {
        AIBinder* b = AServiceManager_checkService(kIPerfInstance);
        if (b != nullptr) {
            if (gPerfClass) {
                bool assoc = AIBinder_associateClass(b, gPerfClass);
                ALOGI("AIBinder_associateClass(stock IPerformance) -> %d", assoc ? 1 : 0);
            }
            std::lock_guard<std::mutex> lock(gStockMutex);
            gStockPerf = b;  // checkService returns strong ref
            ALOGI("Acquired stock IPerformance binder on attempt %d", i + 1);
            return;
        }
        usleep(50000);  // 50ms, up to 3.0s
    }
    ALOGW("Timed out waiting for stock IPerformance binder; proxy will serve getHICpuLoading directly");
}

static void* onCreatePerf(void* args) { return args; }
static void onDestroyPerf(void*) {}

static binder_status_t onTransactPerf(
        AIBinder*, transaction_code_t code, const AParcel* in, AParcel* out) {
    if (code == kTxGetHICpuLoading) {
        std::string loading;
        {
            std::lock_guard<std::mutex> lock(gCpuMutex);
            loading = gCachedCpuLoading;
        }
        writeOkStatus(out);
        AParcel_writeString(out, loading.c_str(), static_cast<int32_t>(loading.size()));
        return STATUS_OK;
    }

    if (code == kTxGetOswapVersion) {
        if (isZramBackingActive() || gDryRun.load()) {
            writeOkStatus(out);
            AParcel_writeInt32(out, 2);  // OSwap V2 backed by Android zRAM writeback
            return STATUS_OK;
        }
    }

    if (code == kTxHybridswapZramRead) {
        int32_t startPos = AParcel_getDataPosition(in);
        int32_t action = -1;
        if (AParcel_readInt32(in, &action) == STATUS_OK && action >= 0 && action <= 9) {
            std::string res = handleHybridswapZramRead(action);
            writeOkStatus(out);
            AParcel_writeString(out, res.c_str(), static_cast<int32_t>(res.size()));
            return STATUS_OK;
        }
        AParcel_setDataPosition(in, startPos);
    }

    if (code == kTxHybridswapZramWrite) {
        int32_t startPos = AParcel_getDataPosition(in);
        int32_t action = -1;
        if (AParcel_readInt32(in, &action) == STATUS_OK && action >= 0 && action <= 9) {
            std::string val = readParcelStr(in);
            int32_t rc = handleHybridswapZramWrite(action, val);
            writeOkStatus(out);
            AParcel_writeInt32(out, rc);
            return STATUS_OK;
        }
        AParcel_setDataPosition(in, startPos);
    }

    if (code == kTxReadNandswapProc) {
        int32_t startPos = AParcel_getDataPosition(in);
        std::string name = readParcelStr(in);
        if (name == "fn_enable" || name == "dev_life" || name == "swap_ctl") {
            std::string res = "0\n";
            if (name == "fn_enable" || name == "swap_ctl") {
                res = (isZramBackingActive() && gWritebackEnabled.load()) ? "1\n" : "0\n";
            }
            writeOkStatus(out);
            AParcel_writeString(out, res.c_str(), static_cast<int32_t>(res.size()));
            return STATUS_OK;
        }
        AParcel_setDataPosition(in, startPos);
    }

    if (code == kTxWriteNandswapProc) {
        int32_t startPos = AParcel_getDataPosition(in);
        std::string name = readParcelStr(in);
        std::string val = readParcelStr(in);
        if (name == "fn_enable" || name == "dev_life" || name == "swap_ctl") {
            if (name == "fn_enable") gWritebackEnabled.store(val != "0" && val != "false");
            if (name == "dev_life" && val == "1") gWritebackEnabled.store(false);
            writeOkStatus(out);
            AParcel_writeInt32(out, 0);
            return STATUS_OK;
        }
        AParcel_setDataPosition(in, startPos);
    }

    AIBinder* stock = getStockBinder();
    if (stock) {
        binder_status_t st = forwardRawTransaction(stock, code, in, out);
        AIBinder_decStrong(stock);
        if (st == STATUS_OK) return STATUS_OK;
        ALOGW("Stock forward tx=%u failed (%d), falling back if meta-tx", code, st);
    }

    if (code == kTxGetInterfaceVersion) {
        writeOkStatus(out);
        AParcel_writeInt32(out, kAidlPerfVersion);
        return STATUS_OK;
    }
    if (code == kTxGetInterfaceHash) {
        writeOkStatus(out);
        AParcel_writeString(out, kAidlPerfHash, static_cast<int32_t>(strlen(kAidlPerfHash)));
        return STATUS_OK;
    }
    return STATUS_UNKNOWN_TRANSACTION;
}

static int runSelfTest() {
    printf("[PerformanceAidlProxy v3] Running self-test (CPU + RAM Expansion AIDL)...\n");
    gDryRun.store(true);

    CpuSample t0;
    std::vector<CpuSample> c0;
    bool hasPrev = false;
    sampleCpuOnce(t0, c0, hasPrev);
    usleep(120000);
    sampleCpuOnce(t0, c0, hasPrev);

    AIBinder_Class* cls =
            AIBinder_Class_define(kIPerfDescriptor, onCreatePerf, onDestroyPerf, onTransactPerf);
    AIBinder* b = AIBinder_new(cls, nullptr);
    AIBinder_markVintfStability(b);

    AParcel *in = nullptr, *out = nullptr;
    AStatus* st = nullptr;
    int32_t ver = -1;
    AIBinder_prepareTransaction(b, &in);
    AIBinder_transact(b, kTxGetInterfaceVersion, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    AParcel_readInt32(out, &ver);
    AStatus_delete(st);
    AParcel_delete(out);

    std::string hash;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AIBinder_transact(b, kTxGetInterfaceHash, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    hash = readParcelStr(out);
    AStatus_delete(st);
    AParcel_delete(out);

    std::string cpuLoading;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AIBinder_transact(b, kTxGetHICpuLoading, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    cpuLoading = readParcelStr(out);
    AStatus_delete(st);
    AParcel_delete(out);

    // Test RAM Expansion AIDL transactions (getOswapVersion, hybridswap_zram_para_read/write, readNandswapProc)
    int32_t oswapVer = -1;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AIBinder_transact(b, kTxGetOswapVersion, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    AParcel_readInt32(out, &oswapVer);
    AStatus_delete(st);
    AParcel_delete(out);

    int32_t pauseWriteRc = -1;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AParcel_writeInt32(in, 5);  // hybridswap_swapd_pause
    AParcel_writeString(in, "1", 1);
    AIBinder_transact(b, kTxHybridswapZramWrite, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    AParcel_readInt32(out, &pauseWriteRc);
    AStatus_delete(st);
    AParcel_delete(out);

    std::string pauseRead;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AParcel_writeInt32(in, 5);
    AIBinder_transact(b, kTxHybridswapZramRead, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    pauseRead = readParcelStr(out);
    AStatus_delete(st);
    AParcel_delete(out);

    std::string statSnap;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AParcel_writeInt32(in, 8);  // hybridswap_stat_snap
    AIBinder_transact(b, kTxHybridswapZramRead, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    statSnap = readParcelStr(out);
    AStatus_delete(st);
    AParcel_delete(out);

    std::string fnEnable;
    in = nullptr; out = nullptr; st = nullptr;
    AIBinder_prepareTransaction(b, &in);
    AParcel_writeString(in, "fn_enable", 9);
    AIBinder_transact(b, kTxReadNandswapProc, &in, &out, 0);
    AParcel_readStatusHeader(out, &st);
    fnEnable = readParcelStr(out);
    AStatus_delete(st);
    AParcel_delete(out);

    AIBinder_decStrong(b);

    bool hasPrefix = cpuLoading.rfind("cur_cpuloading:", 0) == 0;
    bool statOk = statSnap.find("zram_orig_data_size:") != std::string::npos;
    printf("  ver=%d hash=%s hasPrefix=%d oswapVer=%d pause=(rc=%d,val='%s') statOk=%d fnEnable='%s'\n",
           ver, hash.c_str(), hasPrefix ? 1 : 0, oswapVer, pauseWriteRc,
           pauseRead.c_str(), statOk ? 1 : 0, fnEnable.c_str());

    return (ver == 2 && hash == kAidlPerfHash && hasPrefix && oswapVer == 2 &&
            pauseWriteRc == 0 && pauseRead == "1\n" && statOk && !fnEnable.empty())
                   ? 0
                   : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
        return runSelfTest();
    }

    BRIDGE_LOG_BOOT("PerformanceAidlProxy v3 starting (live CPU + Android zRAM RAM Expansion AIDL proxy, debug prop=%s)...",
                    cos_bridge_log::kDebugPropName);
    signal(SIGCHLD, SIG_IGN);

    std::thread(cpuSamplerThread).detach();
    std::thread(zramWritebackThread).detach();

    gPerfClass = AIBinder_Class_define(kIPerfDescriptor, onCreatePerf, onDestroyPerf, onTransactPerf);

    // Start stock HAL first, grab & associate its binder, then register our proxy over IPerformance/default.
    spawnAndGrabStockHal();

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();

    AIBinder* binder = AIBinder_new(gPerfClass, nullptr);
    AIBinder_markVintfStability(binder);

    binder_status_t st = AServiceManager_addService(binder, kIPerfInstance);
    if (st != STATUS_OK) {
        ALOGE("AServiceManager_addService(%s) failed: %d", kIPerfInstance, st);
        return 1;
    }
    BRIDGE_LOG_BOOT("Registered %s proxy successfully!", kIPerfInstance);
    ABinderProcess_joinThreadPool();
    ALOGE("ABinderProcess_joinThreadPool() exited unexpectedly!");
    return 1;
}
