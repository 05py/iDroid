// SPDX-License-Identifier: GPL-3.0-or-later

// Bluetooth bridge to Android's adapter. iDroid has no Bluetooth chip: the guest's
// bluetoothd is kept alive (it sees a virtual machine, bsd_sysctl.cpp) but there is no HCI
// transport. Android owns the radio, and its paired/connected devices are the device's
// devices. The host link (hostlink.h, --bluetooth-socket) streams a snapshot of Android's
// adapter state and device list into one shared arena, so every guest process reads the
// same list; IOKit publishes it as the Bluetooth controller's properties (iokit.cpp).
// A guest request to connect or disconnect a device is handed back to Android over the
// same link, which performs it with the public BluetoothAdapter/BluetoothDevice API.
// None of this needs root: the app holds BLUETOOTH_CONNECT/SCAN granted by the user.
#pragma once
#include <atomic>
#include <cstdint>

namespace idroid::bluetooth {

// Wire magic of the host link's report and request records. 'IDBL' and 'IDBR'
// (distinct from the battery's 'IDBT' and the Wi-Fi bridge's 'IDWF').
inline constexpr uint32_t kReportMagic = 0x4c424449;   // 'IDBL'
inline constexpr uint32_t kRequestMagic = 0x52424449;  // 'IDBR'

inline constexpr uint32_t kFlagPowered = 1u << 0;      // adapter is on
inline constexpr uint32_t kFlagDiscovering = 1u << 1;  // Android is scanning
inline constexpr uint32_t kFlagMore = 1u << 2;         // the device list was truncated
inline constexpr uint32_t kFlagBridgeEnabled = 1u << 3;  // --bluetooth-socket is listening
inline constexpr uint32_t kFlagsMask =
    kFlagPowered | kFlagDiscovering | kFlagMore | kFlagBridgeEnabled;

// A device Android knows about. Addresses are the public BD_ADDR (six bytes); names are
// UTF-8, NUL-padded; no Apple-private structures are involved.
inline constexpr int kMaxDevices = 16;
inline constexpr int kNameLen = 32;

struct __attribute__((packed)) Device {
  uint8_t address[6];       // BluetoothDevice.getAddress(), in BD_ADDR order
  uint8_t name[kNameLen];   // UTF-8, NUL-padded; empty when Android withheld it
  uint32_t device_class;    // BluetoothClass, 0 when unknown
  uint32_t type;            // BluetoothDevice.DEVICE_TYPE_* (1 classic, 2 LE, 3 dual)
  uint32_t flags;           // bit 0 bonded, bit 1 connected, bit 2 ... reserved
  int32_t rssi;             // dBm, 0 when unknown
};
static_assert(sizeof(Device) == 54);

inline constexpr uint32_t kDevBonded = 1u << 0;
inline constexpr uint32_t kDevConnected = 1u << 1;

// Android -> kernel -> guest snapshot (little-endian). One record per change.
struct __attribute__((packed)) Report {
  uint32_t magic;   // kReportMagic
  uint32_t flags;   // kFlag* bitmask
  uint32_t count;   // devices below, <= kMaxDevices
  uint32_t reserved;
  Device devices[kMaxDevices];
};
static_assert(sizeof(Report) == 16 + kMaxDevices * sizeof(Device));

// Guest -> kernel -> Android request (little-endian). The guest asks the host to act on
// a device; Android performs it and reports the resulting state back.
inline constexpr uint32_t kOpConnect = 1;
inline constexpr uint32_t kOpDisconnect = 2;
inline constexpr uint32_t kOpPair = 3;
inline constexpr uint32_t kOpUnpair = 4;

struct __attribute__((packed)) Request {
  uint32_t magic;  // kRequestMagic
  uint32_t op;     // kOp*
  uint8_t address[6];
  uint16_t reserved;
};
static_assert(sizeof(Request) == 16);

// Allocates the shared state in the shm arena: call once before the first fork.
void init();

// Marks the bridge listening (--bluetooth-socket), before iokit::init().
void enable();
bool enabled();

// Waits briefly for Android's first snapshot before the first guest program runs.
bool wait_for_report();

// Records a snapshot from Android (the host link's thread). Returns false if invalid.
bool report(const Report& r);

// The latest snapshot; false before the first report.
bool current(Report* out, uint32_t* generation = nullptr);

// Guest asks Android to act on a device; wakes the host link's request watcher.
// True if the request was accepted.
bool request(uint32_t op, const uint8_t address[6]);

// The pending request (op, address, generation), or false when none/duplicated.
bool desired(uint32_t* op, uint8_t address[6], uint32_t* generation);

// Shared futex word incremented on every guest request, for hostlink's watcher thread.
std::atomic<uint32_t>* cmd_generation();

// Advances cmd_generation without changing the desired request (stopping the watcher).
void wake_cmd_watchers();

// Clears the device list and powered state when Android's link disconnects, keeping the
// bridge-enabled bit so the guest can tell a silent host from a boot without the link.
void report_disconnect();

// Validates wire records from the host link or the guest.
bool valid_report(const Report& r);
bool valid_request(const Request& r);

void before_fork();
void after_fork(bool child);

}  // namespace idroid::bluetooth
