# snowgraved

[![host tests](https://github.com/Dityay/snowgraved/actions/workflows/host-tests.yml/badge.svg)](https://github.com/Dityay/snowgraved/actions/workflows/host-tests.yml)
[![License: GPL-2.0](https://img.shields.io/badge/License-GPL--2.0-blue.svg)](LICENSE)
[![Platform: Android arm64](https://img.shields.io/badge/Platform-Android%20arm64-3DDC84.svg)](#build--test)

Unified native C++17 **Android Thermal AIDL V3 HAL**, **Xiaomi `mi_thermald` policy engine**, **CPU governor controller**, and **stepped idle refresh-rate daemon** for `kunzite` (`parrot`, 4+4 big.LITTLE) running ColorOS / OPlus ROMs.

Replaces both `android.hardware.thermal-service.qti` and `/vendor/bin/mi_thermald` with a single native executable (`/vendor/bin/hw/snowgraved`, zero third-party dependencies).

---

## Architecture

One process (`/vendor/bin/hw/snowgraved`) runs four concurrent roles:

1. **Binder Pool (`binder-pool`, [hal.cpp](src/hal.cpp), [main.cpp](src/main.cpp))**
   - Registers and serves `android.hardware.thermal.IThermal/default` (AIDL V3, `@VintfStability`, hash `4c4fc474c40b64963eb8d78b713b1095fecd72f0`) via `libbinder_ndk` (`ABinderProcess_setThreadPoolMaxThreadCount(4)`).
   - Implements `getTemperatures*`, `getCoolingDevices*`, `getTemperatureThresholds*`, `register/unregisterThermalChangedCallback*`, `register/unregisterCoolingDeviceChangedCallback*`, and `forecastSkinTemperature`.
2. **HAL Sensor & Cooling Loop (`main()` 1000 ms tick, [sensors.cpp](src/sensors.cpp), [sysfs.cpp](src/sysfs.cpp))**
   - Reads live thermal zones and cooling device `cur_state`s through kept-open file descriptors (`pread`) backed by an 800 ms `RawCache`.
   - `PublishCache::read_zone()` negative-caches missing fallback zones (`std::nullopt`) so sleeping/absent kernel zones never trigger repeated `/sys/class/thermal/thermal_zone*/type` scans.
   - Late-probes sensors and cooling devices every 5 s if unavailable during early boot, and dispatches `IThermalChangedCallback` / `ICoolingDeviceChangedCallback` notifications whenever throttling severity or cooling state changes.
3. **Policy Engine (`mi-thermald`, [mi_thermald.cpp](src/mi_thermald.cpp), [algos.cpp](src/algos.cpp), [devices.cpp](src/devices.cpp))**
   - Decrypts and parses vendor thermal configs (`thermal-region-map.conf`, `thermal-map-global.conf`, `thermal-gl-*.conf`, `thermald-devices.conf`).
   - Spawns per-section worker threads (`ss`, `monitor`, `sic`) with staggered startup phases and multi-requester device arbitration (`select_higher` / `select_lower`).
   - Polls `/sys/class/thermal/thermal_message/sconfig` and ColorOS power settings every 500 ms (`inotify` + `mtime` cache).
4. **Stepped Idle Refresh Rate (`idle-fps`, [idle_fps.cpp](src/idle_fps.cpp))**
   - Event-driven `poll()` loop on the touchscreen evdev (`/dev/input/event6` `fts_ts`) and power key (`/dev/input/event2` `pmic_pwrkey`) that steps SurfaceFlinger between `120 Hz` → `90 Hz` → `60 Hz` while ColorOS refresh rate is set to **Auto select**.

---

## Thermal AIDL V3 Interface

### Exposed Temperatures (`hal.cpp`)

| Type | Names | Kernel Zones / Source (Primary → Fallback) |
|---|---|---|
| `CPU` | `CPU0`–`CPU3` | `cpu-0-0`..`cpu-0-3` → `cpu-0-0-0`..`cpu-0-3-0` |
| `CPU` | `CPU4`–`CPU7` | `cpu-1-0`..`cpu-1-3` → `cpu-1-0-0`..`cpu-1-3-0` |
| `GPU` | `GPU0`–`GPU1` | `gpuss-0`, `gpuss-1` → `gpuss-0-usr`, `gpuss-1-usr` |
| `NPU` | `nsp0`–`nsp2` | `nspss-0`, `nspss-1`, `nspss-2` |
| `BATTERY` | `battery` | `/sys/class/power_supply/battery/temp` (decidegree `[-1000, 1000]` normalized ×100) → `battery` zone |
| `SKIN` | `skin`, `shell_skin` | `VIRTUAL-SENSOR` weighted model (`charger_therm=136`, `battery=852`, `quiet_therm=-470`, `ap_therm=-52`, `pa1_therm=436`, `weight_sum=1000`, `compensation=3281`) |
| `BCL_PERCENTAGE` | `socd` | `socd` thermal zone |
| `BCL_CURRENT` | `ibat` | `pm7250b-ibat-lvl0` → `pm7250b-ibat-lvl1` |
| `USB_PORT` | `usb` | `usb` thermal zone |

### Hot Throttling Thresholds (°C)

| Group | LIGHT | MODERATE | SEVERE | CRITICAL | EMERGENCY | SHUTDOWN |
|---|---:|---:|---:|---:|---:|---:|
| CPU | 70 | 80 | 90 | 98 | 105 | 115 |
| GPU | 60 | 70 | 80 | 90 | 100 | 110 |
| NPU / `socd` | 65 | 75 | 85 | 95 | 105 | 115 |
| Battery | 43 | 45 | 48 | 50 | 52 | 55 |
| Skin | 46 | 50 | 54 | 58 | 62 | 66 |

> `skin` / `shell_skin` thresholds dynamically track the active `sconfig` profile (`SS-CPU0` `trig` values) and notify `ThermalManagerService` via V3 `notifyThresholdChanged()`. For example, at `sconfig=10`, `LIGHT` starts at `31°C`.
| `ibat` (A) | 4.0 | 5.0 | 6.0 | 7.0 | 8.0 | 9.0 |
| `usb` | 55 | 60 | 65 | 70 | 75 | 80 |

### Exposed Cooling Devices

`cpufreq-cpu0` (fallback `cpu-cluster0`), `cpufreq-cpu4` (fallback `cpu-cluster1`), `gpu`, `battery`, `panel0-backlight`, `cdsp_hw`.

---

## Policy Engine & `sconfig` Mechanics

### Config Decryption & Profile Resolution

- **AES-128-CBC (`crypto.cpp`)**: Built-in FIPS-197 AES-128-CBC decryptor (`NoPadding`, key = IV = `"thermalopenssl.h"`, NUL-stripped). `config::load_text()` auto-detects plaintext vs encrypted `.conf` files.
- **Initial Profile Resolution**:
  1. `MI_THERMALD_CONFIG` (if explicitly set).
  2. Charger boot mode (`ro.bootmode=charger` or `MI_THERMALD_BOOTMODE`): `thermal-chg-only.conf`.
  3. `/data/vendor/thermal/thermal-global-mode` (defaults to `10` when missing or `0`), resolved via `ro.boot.hwversion` → `thermal-region-map.conf` (e.g. `1.29.2` → `thermal-map-global.conf`) → `thermal-gl-*.conf`.
  4. Fallback: `thermal-gl-normal.conf` / `thermal-normal.conf`.
- **Base Sensor Inheritance (`thermal_sensors.cpp`)**: Extracts `[VIRTUAL-SENSOR]`, `[BAT_SOC]`, and `[TEMP_AWARE]` from `thermal-gl-normal.conf` as base definitions so switching to profiles that omit those sections (such as `thermal-gl-cgame.conf` or `thermal-gl-nolimits.conf`) keeps all virtual and simulated sensors active.

### Algorithms & Device Arbitration

- **Algorithms (`algos.cpp`)**:
  - `ss`: Stepped frequency control (`1`-step ramp via `ss_target()`, optional `clr` hysteresis, respects `cpu_nolimit_temp`).
  - `monitor`: Multi-threshold hysteresis (`trig`/`clr`, normal & `reverse`).
  - `sic`: Stepped + PID charging control (`ks`/`ki`/`kc`, `proportion`, `usb_online`, `screen_state`).
- **Device Mapping & Arbitration (`devices.cpp`)**:
  - Aggregates concurrent requests per device (`select_higher` vs `select_lower`), deduplicates unchanged writes, and resets unused devices when switching `sconfig`.
  - `cpu0` / `cpu4` → `/sys/class/thermal/thermal_message/cpu_limits` (`"cpuN <freq>"`, fallback `cpufreq/scaling_max_freq`). On startup and profile switch, `cpu_limits` is reset to `2147483647` across discovered `policy*` clusters.
  - `hotplug_cpuN` → `cooling_device` `cpu-hotplugN` (`cur_state` `0`/`1`), falling back to `/sys/devices/system/cpu/cpuN/online` (inverted write).
  - `boost_limit` → `/sys/class/thermal/thermal_message/boost`.
  - `battery` / `wireless_charge` → applies `screen_state` scaling (`screen_state == 0 ? target % 100 : target / 100`), with an optional override guard at `/data/vendor/snowgraved/charging_override` (safety ceiling 44.5°C).

---

## ColorOS Power Mode & CPU Governor Sync

`ColorOsModeWatcher` watches `/data/system/users/0/settings_system.xml` and `settings_global.xml` using `inotify` (`IN_MOVED_TO | IN_CLOSE_WRITE`) + `mtime` checks. `abx_setting_value()` supports both Android Binary XML (ABX) and plaintext XML `<setting .../>` files.

| ColorOS Mode | Trigger Setting | Default `sconfig` | Override Property | CPU Governor (`policy0`/`policy4`) |
|---|---|---:|---|---|
| **Power Saving** | `low_power=1` or Game Toolkit `mode:1` | `5` (`thermal-gl-phone.conf`) | `persist.vendor.snowgraved.sconfig.powersave` | `powersave` |
| **Balanced** (default) | none active or Game Toolkit `mode:0` | `10` (`thermal-gl-navigation.conf`) | `persist.vendor.snowgraved.sconfig.balanced` | `walt` |
| **High Performance** | `high_performance_mode_on=1` | `501` (`thermal-gl-hp-mgame.conf`) | `persist.vendor.snowgraved.sconfig.high_perf` | `performance` |
| **GT / Pro Gamer** | `gt_mode_state_setting=1` or Game Toolkit `mode:2/3` | `6` (`thermal-gl-nolimits.conf`) | `persist.vendor.snowgraved.sconfig.pro_gamer` | `performance` |

- Property changes take effect immediately for the active mode (valid range `0..2048` / `0x800`; unset, empty or invalid falls back to the table default). The daemon re-reads the prop every 500 ms, e.g. `setprop persist.vendor.snowgraved.sconfig.balanced 700`.
- If `setprop` is rejected by SELinux, add a `persist.vendor.snowgraved.` prefix to the ROM's `vendor_property_contexts`.

- **OplusGames Game Toolkit**: when `debug_gamemode_value == "1"` and `debug_gamemode_savegame` is set in `settings_global.xml`, `ColorOsModeWatcher` reads `/data/data/com.oplus.games/files/mmkv/setting_preferences` (`<pkg>_suffix_perf_mode` JSON, `"applied":true,"mode":...`) to sync `sconfig` and CPU governors in real time.

- Manual `sconfig` overrides (e.g. `echo 700 > /sys/class/thermal/thermal_message/sconfig` for `thermal-gl-cgame.conf`, `19` for `mgame`, etc.) are preserved until the user changes power mode in Settings.
- `set_cpu_governor()` automatically `chmod 0644`s `scaling_governor` if the kernel exposes it as `0444` read-only.

---

## Stepped Idle Refresh Rate (`idle_fps`)

`idle_fps` manages display refresh rate via `SurfaceFlinger` Binder (`android.ui.ISurfaceComposer` transaction `1035`) using `kunzite` hardware mode IDs (`0` = `120.00 Hz`, `1` = `90.00 Hz`, `2` = `60.00 Hz`).

- **Activation Condition**: Runs **only** when ColorOS refresh rate is **Auto select** (`oplus_customize_screen_refresh_rate=0`) and neither Power Saving (`low_power=1`), High Performance, nor GT mode is active.
- **Power Saving 60 Hz Lock**: When `low_power=1` in `settings_global.xml`, `idle_fps` locks SurfaceFlinger to `60 Hz` (`id=2`) and pauses idle stepping; exiting Power Saving restores `120 Hz` (`id=0`) or the selected mode.
- **Stepped Transition**:
  1. **Active / Touch**: `120 Hz` (`id=0`)
  2. **Idle 1.5 s** (`base_timeout`, screen on via `/sys/class/backlight/panel0-backlight/brightness > 0` and GPU busy `< 45%` via `/sys/class/kgsl/kgsl-3d0/gpubusy`): drops to **`90 Hz` (`id=1`)**
  3. **Idle 3.0 s** (`base_timeout * 2`): drops to **`60 Hz` (`id=2`)**
  4. **Touch / Power Key**: `poll()` wakes immediately (`<1 ms`) back to **`120 Hz` (`id=0`)**
- **Mode Switching Sync**: Switching in Settings to **Standard (`2`)** sets `60 Hz` (`id=2`) and pauses `idle_fps`; switching to **High (`3`)** sets `120 Hz` (`id=0`) and pauses `idle_fps`.
- **Optional Config File (`/data/vendor/snowgraved/idle_fps.conf`)**:
  - `enabled=0|1` (default `1`)
  - `timeout_ms=<ms>` (`>= 500`, default `1500`)
  - `refresh_rate=hz60|hz90` (locks hardware mode when set)

---

## Logging & Environment Overrides

### Logging (`log.h`)

- Core lifecycle messages (startup, `IThermal/default` registration, `sconfig` switches, governor changes, errors) are written to stdout, `logcat`, and `/dev/kmsg`.
- Debug file logging (`/data/vendor/thermal/snowgraved.log`) and verbose transition logs are **strictly gated** behind:
  ```sh
  setprop persist.vendor.snowgraved.debug true   # or 1
  ```
  When enabled, `snowgraved` writes `/data/vendor/thermal/snowgraved.log` and logs:
  - Policy device throttle transitions (`throttle: <device> <prev> -> <applied>`)
  - HAL throttling severity transitions (`hal throttle: <sensor> <temp>C sev=<old>-><new>`)
  - `idle_fps` refresh-rate transitions (`step -> 90Hz`, `drop -> 60Hz`, `wake -> 120Hz`, `mode rr=...`)

  When the property is unset or `false`, `/data/vendor/thermal/snowgraved.log` is never created.

### Environment Variables

| Variable | Purpose |
|---|---|
| `MI_THERMALD_CONFIG_DIR` | Override thermal config search directory |
| `MI_THERMALD_CONFIG` | Force a specific INI config file |
| `MI_THERMALD_MAP` | Override `thermal-map-global.conf` / `thermal-map.conf` path |
| `MI_THERMALD_REGION_MAP` | Override `thermal-region-map.conf` path |
| `MI_THERMALD_DEVICES` | Override `thermald-devices.conf` path |
| `MI_THERMALD_SYSFS_ROOT` | Prefix for sysfs/settings paths (used by host tests) |
| `MI_THERMALD_HWVERSION` | Override `ro.boot.hwversion` |
| `MI_THERMALD_BOOTMODE` | Override `ro.bootmode` |
| `MI_THERMALD_DRY_RUN` | Log writes without modifying sysfs (`1`/`true`) |
| `MI_THERMALD_VERBOSE` | Enable verbose algo evaluation output (`1`/`true`) |
| `SNOWGRAVED_IDLE_FPS` | Disable `idle_fps` thread when `0`/`false`/`no`/`off` |
| `SNOWGRAVED_IDLE_FPS_MS` | Override base idle timeout in ms (`>= 500`, default `1500`) |

---

## Project Structure

```text
.
├── aidl/android/hardware/thermal/  # AOSP Thermal V3 AIDL definitions
├── etc/
│   ├── init.snowgraved.rc          # Vendor init service (seclabel u:r:mi_thermald:s0)
│   └── manifest_thermal.xml        # VINTF manifest (IThermal/default V3)
├── include/android/                # NDK binder shims (binder_stability, manager, process)
├── src/
│   ├── main.cpp                    # Entry point, binder thread, 1s HAL sensor/cdev tick
│   ├── hal.h / hal.cpp             # IThermal V3 service, thresholds, callbacks
│   ├── idle_fps.h / idle_fps.cpp   # Touch-driven 120->90->60 Hz SurfaceFlinger switcher
│   ├── sensors.h / sensors.cpp     # HAL sensor probing, late re-probe, VIRTUAL-SENSOR
│   ├── sysfs.h / sysfs.cpp         # Cached sysfs node & RawCache helpers
│   ├── mi_thermald.h / .cpp        # Policy loader, sconfig watcher, ColorOS sync, governor
│   ├── algos.h / algos.cpp         # ss / monitor / sic worker threads
│   ├── config.h / config.cpp       # INI, thermal-map, region-map, devices parsers
│   ├── crypto.h / crypto.cpp       # Self-contained FIPS-197 AES-128-CBC decryptor
│   ├── devices.h / devices.cpp     # Cooling device arbitration & sysfs writers
│   ├── thermal_sensors.h / .cpp    # Policy sensor store, virtual eval, base inheritance
│   └── log.h                       # kmsg/logcat + persist.vendor.snowgraved.debug log gate
├── tests/host_tests.cpp            # Host unit test suites (crypto, parsers, algos, devices, sensors, ABX/XML, idle_fps)
└── build.sh                        # Host test runner & aarch64-linux-android34 build script
```

---

## Build & Test

Uses Android NDK r27d (`aarch64-linux-android34-clang++`) and Android SDK build-tools `34.0.0` (`aidl`).

```bash
chmod +x build.sh
./build.sh test   # Compile & run all host unit test suites
./build.sh        # Build stripped aarch64 binary -> build/out/snowgraved
```

CI runs `./build.sh test` on every push and pull request via [.github/workflows/host-tests.yml](.github/workflows/host-tests.yml); the device build still needs the NDK and `aidl` locally.

---

## Deployment & Verification

- Install binary to `/vendor/bin/hw/snowgraved` (`0755`, `u:object_r:mi_thermald_exec:s0`).
- Install [etc/init.snowgraved.rc](etc/init.snowgraved.rc) to `/vendor/etc/init/init.snowgraved.rc` (`0644`).
- Ensure `/vendor/etc/vintf/manifest/android.hardware.thermal-service.qti.xml` declares `android.hardware.thermal` V3 `IThermal/default`.
- Required SELinux CIL additions for `mi_thermald` in `vendor_sepolicy.cil` (rebuild or remove `odm/etc/selinux/precompiled_sepolicy` when flashing):
  - `hal_thermal` / `hal_thermal_server` attributes + `hal_thermal_service` (`add find`) + `servicemanager` / `system_server` / `hal_power_default` binder IPC
  - `system_data_file` (`dir { search getattr read open watch }`, `file { read open getattr }`)
  - `privapp_data_file` (`dir { search getattr open read watch }`, `file { getattr open read }`) + `mlstrustedsubject` for `mi_thermald` (OplusGames MMKV)
  - `kmsg_device` (`chr_file { write append open }`)
  - `sysfs_devices_system_cpu` (`file { setattr }`)
  - `surfaceflinger_service` (`find`), `surfaceflinger` (`binder { call transfer }`), `surfaceflinger` → `mi_thermald` (`/proc/<pid>/cmdline`), `input_device`, `proc`, `vendor_sysfs_kgsl`

### Verification on Device

```bash
adb shell ps -AZ | grep snowgraved
adb shell dumpsys thermalservice
adb shell cat /sys/class/thermal/thermal_message/sconfig
adb shell cat /sys/devices/system/cpu/cpufreq/policy0/scaling_governor
adb shell dmesg | grep snowgraved
```

---

## License

Copyright (C) 2026 Dityay

Licensed under the [GNU General Public License v2.0](LICENSE) (GPL-2.0). You may redistribute and/or modify it under the terms of that license.
