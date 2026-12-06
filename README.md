# ColorOS 17 CPU Vitalization AIDL Bridge (`IUrcc` V1 + `IPerformance` V2)

Native **zero-`libc++_shared.so`** C++20 `libbinder_ndk` HAL bridges that restore **ColorOS 17 CPU Vitalization** (`URCC` / `UAH`), live MT6789 CPU/GPU telemetry, Affinity/UClamp/DVFS tuning, and ZRAM HybridSwap/Writeback on MediaTek Helio G99 (`tanzanite` / non-Oplus vendor) ports running SELinux Enforcing.

---

## Components Included

| Binary / Script | AIDL Service / Role | What It Implements |
|---|---|---|
| `vendor/odm/bin/hw/vendor.oplus.hardware.urcc-service` | `vendor.oplus.hardware.urcc.IUrcc/default` (V1, hash `cae43655eaf0af39cbb6d273c5e2206eebe33a10`) | Full 14-transaction URCC/UAH controller: CPU cluster `policy0`/`policy6` freq clamps, `top-app`/`foreground`/`background` `cpu.uclamp.min` boosting, GED GPU utilization reporting, and persistent `/data/vendor/urcc/` + `/data/vendor/uah/` rule/telemetry stores. |
| `vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service` | `vendor.oplus.hardware.performance.IPerformance/default` (V2, hash `acb8b4f9dbecfc3818e1b9e0e203b191d2ba7648`) | Intercepting proxy wrapping the stock `vendor-oplus-hardware-performance-V1-service-stock` child process (`AIBinder_associateClass`). Includes full **CPU Vitalization telemetry + RAM Expansion (NandSwap / HybridSwap / OSwap)**: live `/proc/stat` `getHICpuLoading` (`tx=36`), Oswap version (`tx=52`), `/sys/block/zram0/` HybridSwap parameters (`tx=67, 68`), NandSwap `/proc` emulation (`tx=97, 145`), and a background `zramWritebackThread()` flushing incompressible (`huge`) & cold (`idle`) zRAM pages to `/data/nandswap/swapfile` (`CONFIG_ZRAM_WRITEBACK`), while forwarding all remaining calls cleanly to `-stock`. |
| `vendor/odm/bin/oplus_performance.sh` + `oplus_performance.rc` | `lowram_device_setup` oneshot | RAM-tier Dalvik heap setup + temporary ADPF/HWUI boost properties (`debug.hwui.use_hint_manager`, `debug.sf.enable_adpf_cpu_hint`, `debug.hwui.target_cpu_time_percent 80`). |

---

## Architecture & Transaction Map

### 1. `IUrcc/default` (`urcc_bridge.cpp`)

Implements Oplus URCC AIDL V1 (`1`–`14`) using `AServiceManager_addService`:

- **Resource / Frequency & Boost Control (`urccRequest` / `urccRelease` / `urccModify` / `urccEnable` / `urccAcquire` / `urccRenew`)**: Translates URCC resource tags (`CPU` policy0 LITTLE 6×A55, policy6 BIG 2×A76, `uclamp.min`, DVFS/GPU hints) into real kernel sysfs writes under `/sys/devices/system/cpu/cpufreq/policy{0,6}/` and `/dev/cpuctl/*/cpu.uclamp.min`.
- **Live Telemetry**: Reads per-core frequency tables, `/proc/stat`, and `/proc/ged/hal/gpu_utilization` so ColorOS SystemUI, Battery, Game Space, and Horae receive valid CPU/GPU vitalization data without blocking binder threads.
- **Persistent State**: Stores configuration & debug traces under `/data/vendor/urcc` and `/data/vendor/uah` (created at `post-fs-data` in `vendor.oplus.hardware.urcc-service.rc`).

### 2. `IPerformance/default` Wrapper (`performance_bridge.cpp`)

Instead of discarding stock OnePlus/Oplus `IPerformance` features (app boost, thread/task helpers, etc.), `PerformanceAidlProxy` spawns `/vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service-stock` (which registers under an isolated/proxied binder or internal handle) and overrides transactions that fail on non-Oplus MediaTek kernels:

| `tx` Code | Method | Behavior in Proxy |
|---|---|---|
| `36` | `getHICpuLoading` | Reads `/proc/stat` deltas (no `/proc/oplus_healthinfo/cpu_loading` needed) and returns real CPU utilization (`Status::ok()`). |
| `52` | `getOswapVersion` | Returns supported Oswap version string cleanly without `-38` (`ENOSYS`). |
| `67` | `hybridswap_zram_para_read` | Reads real `/sys/block/zram0/` (`bd_stat`, `mm_stat`, `comp_algorithm`, `writeback_limit`, `idle`, `writeback`) sysfs nodes instead of Oplus-specific `/proc` entries. |
| `68` | `hybridswap_zram_para_write` | Writes allowed `/sys/block/zram0/` tuning/writeback knobs (`writeback_limit`, `idle`, `writeback`, etc.) safely. |
| `97` | `readNandswapProc` | Maps Oplus nandswap proc reads cleanly so `OplusNandSwap` / Memory Extension stops throwing `-38` binder errors. |
| `145` | `writeNandswapProc` | Maps nandswap write controls cleanly without spamming `perfhal_aidl` errors. |
| All other `tx` | Stock methods | Transparently forwarded to `vendor-oplus-hardware-performance-V1-service-stock` via `AIBinder_transact`. |

---

## Repository Layout

```text
coloros-cpu-vitalization-aidl-bridge/
├── build.sh
├── src/
│   ├── bridge_log.h
│   ├── urcc_bridge.cpp
│   └── performance_bridge.cpp
├── vendor/odm/
│   ├── bin/
│   │   ├── oplus_performance.sh
│   │   └── hw/
│   │       ├── vendor.oplus.hardware.urcc-service
│   │       └── vendor-oplus-hardware-performance-V1-service
│   └── etc/
│       ├── init/
│       │   ├── oplus_performance.rc
│       │   ├── vendor.oplus.hardware.urcc-service.rc
│       │   └── vendor-oplus-hardware-performance-V1-service.rc
│       └── vintf/manifest/
│           ├── vendor.oplus.hardware.urcc-service.xml
│           └── manifest_performance_aidl.xml
├── config/
│   ├── selinux_enforcing.cil.snippet
│   ├── vendor_file_contexts.snippet
│   ├── vendor_service_contexts.snippet
│   ├── vendor_property_contexts.snippet
│   └── vendor_fs_config.snippet
└── release/
```

---

## Building from Source

Requires Android NDK (`r27c` recommended) and a `libbinder_ndk.so` matching your target ROM (`system/lib64/libbinder_ndk.so`).

```bash
chmod +x build.sh
export NDK_DIR=/path/to/android-ndk-r27c
export BINDER_NDK=/path/to/system/lib64/libbinder_ndk.so
./build.sh
```

`build.sh` compiles with `-static-libstdc++ -Wl,--allow-shlib-undefined` and asserts via `llvm-readelf -d` that neither binary links against `libc++_shared.so`.

---

## Implementation Guide (ROM Kitchen / Port Integration)

> **CRITICAL (`-stock` binary required for `IPerformance`):**
> `vendor-oplus-hardware-performance-V1-service` is a **proxy**. You MUST keep your donor ColorOS stock binary in `/vendor/odm/bin/hw/` and **rename** it to `vendor-oplus-hardware-performance-V1-service-stock` (`chmod 0755`). Do **NOT** delete the stock binary!

### Step 1: Install Binaries, Init `.rc`, and VINTF Manifests

Inside your extracted `vendor/` (where `odm` is `/vendor/odm/` or symlinked ODM):

1. Rename the donor stock performance binary:
   ```bash
   mv vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service \
      vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service-stock
   chmod 0755 vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service-stock
   ```
2. Copy all files from this repo's `vendor/odm/` into your ROM's `vendor/odm/`:
   - `vendor/odm/bin/hw/vendor.oplus.hardware.urcc-service` (`0755`)
   - `vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service` (`0755`)
   - `vendor/odm/bin/oplus_performance.sh` (`0755`)
   - `vendor/odm/etc/init/vendor.oplus.hardware.urcc-service.rc` (`0644`)
   - `vendor/odm/etc/init/vendor-oplus-hardware-performance-V1-service.rc` (`0644`)
   - `vendor/odm/etc/init/oplus_performance.rc` (`0644`)
   - `vendor/odm/etc/vintf/manifest/vendor.oplus.hardware.urcc-service.xml` (`0644`)
   - `vendor/odm/etc/vintf/manifest/manifest_performance_aidl.xml` (`0644`)
3. Make sure your donor `vendor/odm/lib64/` (and `lib/`) includes:
   - `vendor.oplus.hardware.performance-V1-ndk_platform.so`
   - `vendor.oplus.hardware.performance-V2-ndk_platform.so`

### Step 2: Update `vendor_fs_config`

Append the contents of [`config/vendor_fs_config.snippet`](config/vendor_fs_config.snippet) to your ROM kitchen's `config/vendor_fs_config` (deduplicating existing lines) so all executables get `0 2000 0755` (`shell` group, executable).

### Step 3: Update SELinux Contexts & Enforcing CIL Policy

1. Append [`config/vendor_file_contexts.snippet`](config/vendor_file_contexts.snippet) to `vendor/etc/selinux/vendor_file_contexts`.
   - Note that **both** `vendor-oplus-hardware-performance-V1-service` and `vendor-oplus-hardware-performance-V1-service-stock` MUST be labeled `u:object_r:hal_oplus_performance_default_exec:s0`.
2. Append [`config/vendor_service_contexts.snippet`](config/vendor_service_contexts.snippet) to `vendor/etc/selinux/vendor_service_contexts`.
3. Append [`config/vendor_property_contexts.snippet`](config/vendor_property_contexts.snippet) to `vendor/etc/selinux/vendor_property_contexts` (defines `persist.vendor.cos.bridge.debug`).
4. Merge [`config/selinux_enforcing.cil.snippet`](config/selinux_enforcing.cil.snippet) into `vendor/etc/selinux/vendor_sepolicy.cil` (includes `hal_urcc_default`, `hal_oplus_performance_default`, `vendor_oplus_performance_shell`, and `nandswap` Enforcing rules; skip any `(type ...)` already defined in your base policy to avoid duplicate declarations).
5. Append [`config/odm_build.prop.snippet`](config/odm_build.prop.snippet) (`persist.sys.oplus.nandswap.condition=true` & `persist.sys.oplus.nandswap=true`) to `/vendor/odm/etc/build.prop` (and/or `/system_ext/etc/build.prop`) so Settings **RAM Expansion** toggles and `init.oplus.nandswap.sh` attach `/data/nandswap/swapfile` -> `/sys/block/zram0/backing_dev`.
6. Always compile-check your full SELinux policy before repacking `vendor.img`:
   ```bash
   secilc -M true -G -c 30 \
     system/etc/selinux/plat_sepolicy.cil \
     system_ext/etc/selinux/system_ext_sepolicy.cil \
     product/etc/selinux/product_sepolicy.cil \
     vendor/etc/selinux/vendor_sepolicy.cil \
     -o /tmp/precompiled_sepolicy -f /dev/null
   ```

---

## Verification & Self-Test

On a rooted/ADB device after flashing:

```bash
# 1. Standalone self-test (no binder registration side-effects)
adb shell /vendor/odm/bin/hw/vendor.oplus.hardware.urcc-service --self-test
adb shell /vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service --self-test

# 2. Check both AIDL services are alive and registered
adb shell service check vendor.oplus.hardware.urcc.IUrcc/default
adb shell service check vendor.oplus.hardware.performance.IPerformance/default

# 3. Check running processes & CPU/memory footprint
adb shell "ps -efZ | grep -E 'urcc|performance'"

# 4. Verify NandSwap / zRAM Writeback (RAM Expansion) is active
adb shell "cat /sys/block/zram0/backing_dev /sys/block/zram0/bd_stat"
adb shell "getprop persist.sys.oplus.nandswap; getprop persist.sys.oplus.nandswap.swapsize.curr; getprop persist.sys.oplus.nandswap.err"

# 5. Live dumpsys / logs
adb shell dumpsys vendor.oplus.hardware.urcc.IUrcc/default
adb logcat -d -s UrccAidlBridge PerformanceAidlProxy

# 6. Optional: turn on verbose debug logs on boot/runtime (persist prop)
adb shell setprop persist.vendor.cos.bridge.debug 1
```

---

## Troubleshooting

| Symptom | Root Cause | Solution |
|---|---|---|
| Service crashes on boot with `CANNOT LINK EXECUTABLE: library "libc++_shared.so" not found` | Binary was compiled without `-static-libstdc++` or linked wrong STL. | Rebuild using `./build.sh`; confirm `llvm-readelf -d <bin> \| grep libc++_shared` prints nothing. |
| `PerformanceAidlProxy`: forwarded calls return `STATUS_DEAD_OBJECT` / only `tx=36,52,67,68,97,145` work | `/vendor/odm/bin/hw/vendor-oplus-hardware-performance-V1-service-stock` is missing, wrong permissions, or wrong SELinux label. | Ensure donor stock binary exists at `.../vendor-oplus-hardware-performance-V1-service-stock` with `0755` permissions and `u:object_r:hal_oplus_performance_default_exec:s0` label, and `hal_oplus_performance_default` has `execute_no_trans` + `process fork`. |
| `perfhal_aidl` / `OplusNandSwap` logs `-38` (`ENOSYS`) errors | Framework is talking directly to `-stock` instead of proxy, OR stock service started on its own `.rc` overriding AIDL registration. | Check `ps -efZ \| grep performance` — the parent PID should be `PerformanceAidlProxy` (`vendor-oplus-hardware-performance-V1-service`) with `-stock` as child, and only ONE `.rc` registers `IPerformance/default`. |
| `service check vendor.oplus.hardware.urcc.IUrcc/default` says `not found` | Missing VINTF entry, missing `vendor_service_contexts`, or SELinux blocked `servicemanager` registration. | Verify `vendor.oplus.hardware.urcc-service.xml` is in `/vendor/odm/etc/vintf/manifest/`, `vendor_service_contexts` maps `IUrcc/default` to `hal_urcc_service`, and run `adb shell dmesg \| grep avc` for `hal_urcc_default`. |
| `URCC` cannot change CPU freq or `uclamp.min` (`EACCES` / `Permission denied`) | `sysfs_devices_system_cpu_31_0` or `cgroup_31_0` write rule missing, OR `chmod 0664` on `boot` failed because service user isn't `root`/group. | Confirm `vendor.oplus.hardware.urcc-service.rc` runs `on boot chmod 0664 ...` and `config/selinux_enforcing.cil.snippet` grants `hal_urcc_default` write access to `sysfs_devices_system_cpu_31_0` and `cgroup_31_0`. |
| `zram0` writeback / `f2fs` optimization logs `avc: denied` | Missing `sysfs_zram_31_0` / `sysfs_fs_f2fs_31_0` / `sysfs_31_0` / `nandswap` rules in Enforcing policy. | Include both `; --- Boot14..19 Runtime AVC Fixes ---` and `; --- NandSwap / RAM Expansion ---` blocks at the bottom of `config/selinux_enforcing.cil.snippet`. |
| RAM Expansion toggle disabled or `getOswapVersion` returns `< 2` | `/sys/block/zram0/backing_dev` is `none` (missing `CONFIG_ZRAM_WRITEBACK` in kernel or `persist.sys.oplus.nandswap*` props unset). | Check `cat /sys/block/zram0/backing_dev` & `getprop persist.sys.oplus.nandswap.err` (`0` = OK); apply `config/odm_build.prop.snippet` and ensure your kernel builds `CONFIG_ZRAM_WRITEBACK=y`. |
| `secilc` fails with `Duplicate declaration` when building `vendor_sepolicy.cil` | Your donor `vendor_sepolicy.cil` already declares `vendor_oplus_prop`, `hal_urcc_default`, or `hal_oplus_performance_service`. | Keep only the `allow` rules and new types (such as `vendor_cos_bridge_prop`) from `config/selinux_enforcing.cil.snippet`, removing duplicate `(type ...)` / `(roletype ...)` lines. |
| Want silent logs vs verbose trace logs | Controlled via `persist.vendor.cos.bridge.debug` (`bridge_log.h`). | Run `setprop persist.vendor.cos.bridge.debug 1` and restart the service (`stop`/`start`) to see detailed per-transaction traces in `logcat`; set back to `0` for quiet production logs. |

---

## License

GPL-3.0 — see [LICENSE](LICENSE).
