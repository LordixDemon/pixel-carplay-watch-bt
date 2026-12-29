# Pixel Native Wireless CarPlay (iAP2) & Apple Watch Bluetooth Coexistence

Native, **rootless** AOSP / GrapheneOS 17 QPR2 patchset and device configuration enabling **Wireless CarPlay (iAP2)** and **Apple Watch BLE bridge** coexistence simultaneously over a **single built-in Bluetooth controller** on Google Pixel (**Pixel 6a `bluejay`**, **Pixel 9 `tokay`** and **Pixel 9a `tegu`**) — without Magisk, without root, and without disabling any standard Android Bluetooth profiles.

All stock Android Bluetooth profiles (A2DP Source, AVRCP Target, HFP AG / SWB, PBAP, MAP, OPP, PAN, SAP, GATT, HID, ASHA, and LE Audio / BAP / CSIP) remain 100% enabled.

---

## Architecture Overview

```mermaid
flowchart TB
    subgraph Apps["User-Space Apps (No Root Required)"]
        CP["Wireless CarPlay App (io.catplay.android)"]
        AW["Apple Watch Bridge (dev.applewatchandroid.bridge / companion)"]
        ST["Standard Android BT Apps & Profiles (A2DP, HFP, LE Audio, PBAP, GATT)"]
    end

    subgraph Framework["Framework & SettingsProvider"]
        SP["SettingsProvider (bluetooth_address allowlist)"]
        BS["BluetoothSocket (Android 14/15 compat ctor + hiddenapi)"]
    end

    subgraph BTStack["packages/modules/Bluetooth"]
        AS["AdapterService (discoverability policy & caller allowlists)"]
        BSMB["BluetoothSocketManagerBinder (BLUETOOTH_CONNECT + BLUETOOTH_SCAN + UID/pkg check)"]
        RFCOMM["BTA / BTIF RFCOMM & SDP (SCN 19 iAP2, SCN 18 PBAP, SDP 0x1002 priority)"]
        BTSOCK["btif_sock (shared H4 socketpair dispatch)"]
        HAL["HciHalImpl (Stock Android Bluetooth Stack)"]
        MUX["HciBackendMux (Connection-Handle & Credit Multiplexer)"]
    end

    subgraph Controller["Hardware"]
        BTHAL["Bluetooth HAL (HIDL / AIDL)"]
        CHIP["Built-in Broadcom BT Controller (e.g. BCM4389)"]
    end

    CP --> SP
    CP --> BS
    BS --> BSMB
    BSMB --> AS
    BSMB --> RFCOMM
    RFCOMM --> HAL
    ST --> HAL

    AW --> BSMB
    BSMB --> BTSOCK
    BTSOCK -- "AF_LOCAL SOCK_STREAM (H4 CMD/EVT/ACL)" --> MUX
    HAL --> MUX
    MUX --> BTHAL
    BTHAL --> CHIP
```

### Why Two Separate Problems Had to Be Solved

1. **Wireless CarPlay (iAP2) on Stock Pixel / Android 17:**
   - Automotive head units (such as BMW NBT EVO) expect the phone to advertise **Audio** in its Class of Device (`0x200000` bit), prioritize CarPlay/iAP2 records in SDP Public Browse Group (`0x1002`), accept fixed RFCOMM **SCN 19** for the phone-side iAP2 UUID (`00000000-deca-fade-deca-deafdecacafe`), and allow the CarPlay app to read the phone's local Bluetooth MAC address for Wi-Fi/iAP2 handover.
   - Stock Android reserves SCN 19 for **PBAP** (`RESERVED_SCN_PBS`), blocks `Settings.Secure["bluetooth_address"]` without `LOCAL_MAC_ADDRESS`, and removed the 8-argument `BluetoothSocket` constructor used by fixed-SCN RFCOMM listeners.
2. **Apple Watch BLE Coexistence Without Disabling Android Bluetooth:**
   - Apple Watch bridge clients need raw HCI H4 LE access (advertising/scanning/connection control with their own random address and SMP/L2CAP stack).
   - Taking over the HAL directly kills Android Bluetooth (breaking CarPlay, A2DP, HFP, and LE Audio).
   - `HciBackendMux` wraps the real `HciBackend` inside `HciHalImpl`, exposing a controlled AF_LOCAL `SOCK_STREAM` H4 channel to authorized Watch bridge apps while keeping Android Bluetooth fully active on the same controller.

---

## Wire Protocol & Hardware Configuration

| Component | Value | Purpose |
| --- | --- | --- |
| **iAP2 Phone CAFE UUID** | `00000000-deca-fade-deca-deafdecacafe` | Reserved at fixed **RFCOMM SCN 19** (0-based index `18`) |
| **PBAP PSE (`UUID_PBAP_PSE`)** | Standard 16-bit `0x112F` | Cleanly relocated to **RFCOMM SCN 18** (0-based index `17`); published dynamically via SDP |
| **Dynamic SCN Allocator** | Skips indices `17` & `18` | Prevents other RFCOMM sockets from colliding with SCN 18 or SCN 19 |
| **SDP Priority UUIDs (`0x1002`)** | `00000000-deca-fade-deca-deafdecacafe`<br>`02030302-1d19-415f-86f2-22a2106a0a77`<br>`2d8d2466-e14d-451c-88bc-7301abea291a` | Returned first in SDP `ServiceSearch` responses so strict head units always see CarPlay/iAP2 before reply truncation |
| **Shared HCI Open UUID** | `d5a10001-5741-5443-4848-434900000001` | Passed to `IBluetoothSocketManager.createSocketChannel(TYPE_RFCOMM, ...)` by authorized Watch clients to obtain an H4 `SOCK_STREAM` FD |
| **Shared HCI Close UUID** | `d5a10001-5741-5443-4848-434900000002` | Internal-only teardown trigger used by `AdapterService.cleanup()` (blocked from external callers) |
| **Pixel 6a (`bluejay`) CoD** | `122,2,12` (`0x7A020C`) | Adds Audio service class bit (`0x200000`) to stock `90,2,12` |
| **Pixel 9a (`tegu`) CoD** | `122,66,12` (`0x7A420C`) | Adds Audio service class bit (`0x200000`) to stock `90,66,12`, preserving the LE Audio bit (`0x004000`) |
| **Pixel 9 (`tokay`) CoD** | `122,66,12` (`0x7A420C`) | Adds Audio service class bit (`0x200000`) to stock `90,66,12`, preserving the LE Audio bit (`0x004000`) |

---

## System Properties & SELinux Policy

All hooks are **strictly opt-in** and inert unless enabled via system properties. Dedicated SELinux property type: **`bluetooth_ext_prop`** (`system_internal_prop`), with least-privilege runtime `get_prop` granted only to **`system_server`** and **`bluetooth`** (plus built-in `init`).

| Property | Type | Default | Description |
| --- | --- | --- | --- |
| `ro.bluetooth.carplay_ext` | `bool` | `false` | Enables iAP2 SCN 19 / PBAP SCN 18 reservation, SDP priority ordering, CarPlay discoverability helper, and `io.catplay.android` `bluetooth_address` access |
| `ro.bluetooth.hci_mux` | `bool` | `false` | Wraps `HciHalImpl`'s backend in `HciBackendMux` and enables the shared H4 socket channel |
| `persist.bluetooth.carplay_disc` | `string` | `on_demand` | BR/EDR discoverability mode for CarPlay: `on_demand` (only when `io.catplay.android` opens the iAP2 CAFE listener), `boot`/`always`/`true`/`1` (discoverable at BT start), or `off`/`never`/`false`/`0` (disabled) |
| `persist.bluetooth.hci_mux_pkgs` | `string` | `""` | Optional comma-separated list of additional package names allowed to open the shared HCI mux channel |

> **Configuring `persist.bluetooth.*` properties:** Because `bluetooth_ext_prop` is a `system_internal_prop` with least-privilege SELinux (no unprivileged/shell write grant on `user` builds), set `persist.bluetooth.carplay_disc` or `persist.bluetooth.hci_mux_pkgs` at **build time** via `PRODUCT_SYSTEM_EXT_PROPERTIES` (e.g. in `pixel_bt_ext.mk`), or override at runtime on `userdebug`/`eng` builds via `adb root && adb shell setprop`.

---

## How `HciBackendMux` Shares a Single Controller

See readable C++ sources directly in [`showcase/packages/modules/Bluetooth/system/gd/hal/`](showcase/packages/modules/Bluetooth/system/gd/hal/):
- [`hci_backend_mux.h`](showcase/packages/modules/Bluetooth/system/gd/hal/hci_backend_mux.h)
- [`hci_backend_mux.cc`](showcase/packages/modules/Bluetooth/system/gd/hal/hci_backend_mux.cc)
- [`hci_backend_mux_test.cc`](showcase/packages/modules/Bluetooth/system/gd/hal/hci_backend_mux_test.cc)

Key mechanisms:

1. **Passive Controller Capability Discovery:**
   Intercepts Stock Android's boot queries (`HCI_Read_BD_ADDR`, `HCI_Read_Buffer_Size`, `HCI_LE_Read_Buffer_Size_v1/v2`) to learn hardware limits without issuing disruptive controller resets.
2. **LE ACL Buffer & Credit Partitioning:**
   - Partitioning policy (`ComputeWatchLeReservation`):
     - `>= 12` controller LE buffers -> reserves **5** credits for Watch (e.g., on Broadcom BCM4389 with 15 LE buffers: **10 Stock / 5 Watch**).
     - `6..11` buffers -> reserves `max(2, total / 3)`.
     - `2..5` buffers -> reserves `1`.
   - Supports both dedicated LE ACL buffers (`LE_Read_Buffer_Size` count > 0) and shared BR/EDR+LE ACL buffers (`LE_Read_Buffer_Size` count == 0, falling back to `Read_Buffer_Size` ACL pool).
   - Enforces per-handle in-flight credit accounting, rejects oversized ACL packets (`> real_le_pkt_len_` or `> 4096`) and non-point-to-point Broadcast flags (`BC != 0`), never fabricates synthetic credits, and splits `Number_Of_Completed_Packets` (`0x13`) events cleanly between Stock and Watch handles.
3. **Serialized 1-In-Flight Command Scheduler:**
   Guarantees strictly one HCI command in flight to the real HAL at any time, prioritizes Stock commands ahead of queued Watch commands, caps Watch queued commands at `8`, and supports atomic command bundles.
4. **Random Address & Extended Scan Coexistence:**
   Tracks Stock's `LE_Set_Random_Address` and `LE_Set_Extended_Scan_Parameters`/`Enable` state, sanitizes Watch scan enable/parameters, handles `LE_Scan_Timeout` (`0x11`), and restores Stock's random address and scan configuration whenever Watch modifies controller state.
5. **Atomic Watch Connection Initiation:**
   When Watch issues `LE_Extended_Create_Connection` (validated for sane parameters):
   - Suspends any active Stock background LE auto-connect (`LE_Create_Connection_Cancel`) and pauses scanning if needed;
   - Swaps in Watch's random address and submits Watch's connection attempt;
   - Upon completion/cancellation, restores Stock's random address, scan parameters, scan state, and re-arms Stock's suspended auto-connect seamlessly.
6. **Connection-Handle Isolation & Crash Recovery:**
   - Watch ACL data and connection-scoped events (`Disconnection_Complete`, `Encryption_Change`, `Read_Remote_Version_Complete`, LE Meta connection/PHY/data-length/LTK events) are routed strictly by `watch_conn_handles_`.
   - Watch cannot send `HCI_Disconnect` or ACL frames on Stock connection handles.
   - Disruptive global commands from Watch (`HCI_Reset`, `Set_Event_Mask`, `LE_Set_Event_Mask`, legacy advertising) are safely virtualized so Watch cannot reset or disrupt Stock Bluetooth.
   - If the Watch process crashes or closes its socketpair FD, `HciBackendMux` automatically cancels pending Watch connection attempts, disconnects all active Watch handles, releases credits, and restores Stock scan/address state.

---

## Security Model

- **Zero Effect When Disabled:** Every code path is gated behind read-only system properties (`ro.bluetooth.carplay_ext` and `ro.bluetooth.hci_mux`).
- **HCI Mux Access Control (`BluetoothSocketManagerBinder` + `AdapterService`):**
  - Requires active foreground user (`enforceActiveUser`), **`BLUETOOTH_CONNECT`**, and **`BLUETOOTH_SCAN`**.
  - Verifies package ownership against the caller's actual UID via `PackageManager.getPackagesForUid(callingUid)` (prevents `AttributionSource` spoofing).
  - Restricts access to explicitly allowlisted packages:
    - `dev.applewatchandroid.bridge`
    - `dev.applewatchandroid.companion.apple_watch_companion`
    - Additional packages explicitly configured in `persist.bluetooth.hci_mux_pkgs`
    - `shell` / `root` **only** when `ro.debuggable=1` (`userdebug`/`eng` builds)
  - Rejects `BT_EXT_SHARED_HCI_CLOSE_UUID` unconditionally from external Binder callers (`SecurityException`) and verifies `app_uid == getuid()` in `btif_sock.cc`.
  - Rejects both HCI UUIDs on the socket offload path.
- **Local MAC & Discoverability Guard:**
  - `SettingsProvider` allows reading `Settings.Secure["bluetooth_address"]` without `LOCAL_MAC_ADDRESS` **only** for `io.catplay.android` holding `BLUETOOTH_CONNECT` when `ro.bluetooth.carplay_ext=true` (and resolves owning user to `USER_SYSTEM` so multi-user devices work cleanly).
  - On-demand BR/EDR discoverability (`ensureBtExtDiscoverableIfAllowed`) is restricted to UID-verified `io.catplay.android` (or debug `shell`/`root`).
- **SELinux Containment (Least Privilege):**
  - `bluetooth_ext_prop` is declared `system_internal_prop` with exact property typing (`exact bool` / `exact string`) and read-only `get_prop` grants restricted strictly to **`system_server`** and **`bluetooth`** (plus built-in `init`).

---

## Repository Layout

```text
pixel-carplay-watch-bt/
├── README.md
├── LICENSE                                                      # Apache-2.0
├── .gitignore
├── apply.sh                                                     # Atomic pre-check & installer for AOSP
├── patches/
│   ├── 0001-packages-modules-Bluetooth-carplay-watch-hci-mux.patch
│   ├── 0002-frameworks-base-catplay-bluetooth-address.patch
│   └── 0003-adevtool-tokay-carplay-hooks.patch
├── device-config/                                               # Ready to copy to vendor/pixel_bt_ext
│   ├── Android.bp
│   ├── pixel_bt_ext.mk                                          # Product fragment (CoD rc + ro.bluetooth.* props)
│   ├── sepolicy_board.mk                                        # BoardConfig SELinux fragment
│   ├── init/
│   │   ├── init.bluejay.bt_cfg.rc
│   │   ├── init.tegu.bt_cfg.rc
│   │   └── init.tokay.bt_cfg.rc
│   └── sepolicy/
│       └── private/
│           ├── bluetooth_ext.te
│           ├── property.te
│           └── property_contexts
└── showcase/                                                    # Byte-for-byte readable copies of core C++ mux
    └── packages/modules/Bluetooth/system/gd/hal/
        ├── hci_backend_mux.h
        ├── hci_backend_mux.cc
        └── hci_backend_mux_test.cc
```

---

## How to Apply & Build (AOSP / LineageOS / GrapheneOS 17 QPR2)

> Patches 0001/0002/0003 are rebased and verified against a GrapheneOS 17-qpr2 tree synced on 2026-12-23 (`packages/modules/Bluetooth` `5d63092a4ef9d163932a751f055192b1bf355272`, `frameworks/base` `5a1bdb5e32388eed2d694b2fa613089beef06213`). AOSP/LineageOS trees may need a small context rebase if their Bluetooth/framework code differs.

1. **Dry-run check against your AOSP tree:**
   ```bash
   ./apply.sh --check /path/to/aosp
   ```

2. **Apply patches and install `vendor/pixel_bt_ext`:**
   ```bash
   ./apply.sh /path/to/aosp
   ```

3. **Wire the product & BoardConfig SELinux fragments into your Pixel device tree:**

   - **GrapheneOS (adevtool device trees):**
     Patch `0003-adevtool-tokay-carplay-hooks.patch` wires the hooks into the persistent adevtool config for `tokay`, so they survive regeneration. Run:
     ```bash
     source build/envsetup.sh
     adevtool generate-all -d tokay
     ```
     The generated `vendor/google_devices/tokay/tokay.mk` and `BoardConfig.mk` will inherit `vendor/pixel_bt_ext`. Do not edit those generated makefiles directly, because adevtool overwrites them.

   - **Standard AOSP / LineageOS:**
     - In `device/google/bluejay/aosp_bluejay.mk`, `device/google/tegu/aosp_tegu.mk`, or `device/google/caimito/aosp_tokay.mk`:
       ```makefile
       $(call inherit-product-if-exists, vendor/pixel_bt_ext/pixel_bt_ext.mk)
       ```
     - In `device/google/bluejay/BoardConfig.mk`, `device/google/tegu/BoardConfig.mk`, or `device/google/caimito/tokay/BoardConfig.mk`:
       ```makefile
       -include vendor/pixel_bt_ext/sepolicy_board.mk
       ```

   > **Opt-out:** Pass `PIXEL_BT_EXT=false` to build a stock Bluetooth image without reverting patches.

4. **Build and run the host unit tests:**
   ```bash
   cd /path/to/aosp
   source build/envsetup.sh
   lunch tokay-cur-userdebug   # GrapheneOS Pixel 9; userdebug is useful for bring-up

   # 13 HciBackendMux unit tests (ASan-enabled on Linux host)
   m bluetooth_test_gd_unit
   out/host/linux-x86/nativetest64/bluetooth_test_gd_unit/bluetooth_test_gd_unit64 \
     --gtest_filter="*HciBackendMux*"

   # RFCOMM SCN allocator unit tests
   m bt_host_test_bta_scn
   out/host/linux-x86/nativetest64/bt_host_test_bta_scn/bt_host_test_bta_scn64 \
     --gtest_filter="BtaRfcommScnTest*"

   # Compile the modified Bluetooth APEX and SettingsProvider
   m com.android.bt SettingsProvider
   ```
   Or via `atest`:
   ```bash
   atest --host bluetooth_test_gd_unit -- --gtest_filter="*HciBackendMux*"
   ```

   Covered `HciBackendMux` test suites (13 cases):
   - `PartitionsLeBuffersAndVirtualizesWatchResetAndLegacyLe`
   - `MultiplexesExtendedScanAndProtectsStockRandomAddressRotation`
   - `AtomicWatchConnectSwapsAddrSuspendsStockAutoConnectAndIsolatesHandles`
   - `StockCancelsSuspendedAutoConnectDuringWatchConnectCleanly`
   - `WatchClientCrashCleansUpHandleAndScanAutomatically`
   - `PreInitRegistrationGuardAndShutdownTeardownSafety`
   - `EnforcesWatchAclCreditsPacketLengthBcFlagAndNoFakeCredits`
   - `RejectsInvalidWatchExtCreateConnectionParams`
   - `CleanupDisconnectFailureReleasesHandleAndDoesNotPoisonStock`
   - `SanitizesWatchExtScanEnableProtectsStockScanAndHandlesScanTimeout`
   - `WatchTxQueuePreservesInFlightFrameAndDisconnectsOnControlSaturation`
   - `CapsWatchCmdQueueAndPrioritizesStockCommands`
   - `RestoresDirtyStockRandomAddrAndDisconnectsRacedCancelledStockConn`

---

## Краткое описание (RU)

Этот репозиторий содержит полный, автономный набор патчей и конфигураций для **AOSP / LineageOS / GrapheneOS 17 QPR2** на **Google Pixel 6a (`bluejay`)**, **Pixel 9 (`tokay`)** и **Pixel 9a (`tegu`)**, обеспечивающий нативную одновременную работу **Wireless CarPlay (iAP2)** и **Apple Watch (BLE bridge)** через один встроенный Bluetooth-контроллер **без root/Magisk** и **без отключения штатных профилей Bluetooth** (A2DP, HFP SWB, AVRCP, PBAP, MAP, LE Audio и т.д. продолжают работать в полном объёме).

Что входит в решение:
- **Wireless CarPlay (iAP2):** резервирование фиксированного RFCOMM SCN `19` для UUID `00000000-deca-fade-deca-deafdecacafe`, перенос PBAP на SCN `18`, исключение SCN `18`/`19` из динамического аллокатора, приоритезация записей CarPlay/iAP2 в SDP Public Browse Group (`0x1002`), совместимый конструктор `BluetoothSocket` (Android 14/15) + `hiddenapi`, правильный Class of Device (`122,2,12` для `bluejay`, `122,66,12` для `tokay` и `tegu`), а также безопасный доступ `io.catplay.android` к `Settings.Secure["bluetooth_address"]` (при наличии `BLUETOOTH_CONNECT`).
- **Apple Watch HCI Multiplexer (`HciBackendMux`):** мультиплексор на уровне `HciBackend` в `packages/modules/Bluetooth/system/gd/hal/`, разделяющий буферы LE ACL и кредиты (например, 10 штатному стеку / 5 Watch на BCM4389), сериализующий HCI-команды, изолирующий connection handles и random address, восстанавливающий состояние при краше клиента и покрытый 13 host-тестами под ASan.
- **Безопасность:** все функции отключены по умолчанию и управляются read-only свойствами `ro.bluetooth.carplay_ext` и `ro.bluetooth.hci_mux` (SELinux-тип `bluetooth_ext_prop`, минимальные привилегии `get_prop` только для `system_server` и `bluetooth`), с проверками `BLUETOOTH_CONNECT`, `BLUETOOTH_SCAN`, UID-владения пакетом и явного белого списка пакетов. Настройки `persist.bluetooth.carplay_disc` и `persist.bluetooth.hci_mux_pkgs` задаются на этапе сборки через `PRODUCT_SYSTEM_EXT_PROPERTIES` (или через `adb root && adb shell setprop` на `userdebug`/`eng`).

## License

Apache License 2.0 — see [`LICENSE`](LICENSE).
