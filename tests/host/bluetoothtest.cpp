// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/bluetooth.cpp (built for Android, run on the device or arm64 Linux
// runner via scripts/test-host.sh). It exercises the shared state Android's BluetoothLink
// feeds: report validation, snapshot storage, the guest request channel, disconnect
// fallback and the bridge-enabled bit. No guest process or firmware is needed.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/bluetooth.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"

namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

static bluetooth::Report sample_report() {
  bluetooth::Report r{};
  r.magic = bluetooth::kReportMagic;
  r.flags = bluetooth::kFlagPowered;
  r.count = 2;
  const uint8_t a1[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
  const uint8_t a2[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  memcpy(r.devices[0].address, a1, 6);
  memcpy(r.devices[0].name, "Headphones", 10);
  r.devices[0].type = 1;
  r.devices[0].flags = bluetooth::kDevBonded | bluetooth::kDevConnected;
  memcpy(r.devices[1].address, a2, 6);
  memcpy(r.devices[1].name, "Keyboard", 8);
  r.devices[1].type = 3;
  r.devices[1].flags = bluetooth::kDevBonded;
  return r;
}

static void test_validation() {
  bluetooth::Report good = sample_report();
  check(bluetooth::valid_report(good), "a well-formed report is accepted");
  bluetooth::Report bad = good;
  bad.magic = 0;
  check(!bluetooth::valid_report(bad), "a wrong magic is rejected");
  bad = good;
  bad.count = bluetooth::kMaxDevices + 1;
  check(!bluetooth::valid_report(bad), "too many devices are rejected");
  bad = good;
  bad.devices[0].type = 9;
  check(!bluetooth::valid_report(bad), "an out-of-range device type is rejected");
  bad = good;
  bad.devices[0].flags = 0xff;
  check(!bluetooth::valid_report(bad), "unknown device flags are rejected");
  bad = good;
  bad.flags = bluetooth::kFlagBridgeEnabled | bluetooth::kFlagMore;
  check(!bluetooth::valid_report(bad), "the 'more' flag needs a full device list");

  bluetooth::Request req{};
  req.magic = bluetooth::kRequestMagic;
  req.op = bluetooth::kOpConnect;
  check(bluetooth::valid_request(req), "a well-formed request is accepted");
  req.op = 99;
  check(!bluetooth::valid_request(req), "an unknown op is rejected");
}

static void test_report_roundtrip() {
  check(!bluetooth::current(nullptr, nullptr), "no snapshot before the first report");
  bluetooth::Report r = sample_report();
  check(bluetooth::report(r), "a report is accepted");
  bluetooth::Report out{};
  uint32_t gen = 0;
  check(bluetooth::current(&out, &gen), "a snapshot is available afterwards");
  check(gen == 1, "generation counts the report");
  check(out.magic == bluetooth::kReportMagic && out.count == 2, "magic and count survive");
  check(memcmp(out.devices[0].address, r.devices[0].address, 6) == 0, "the address survives");
  check(strcmp(reinterpret_cast<const char*>(out.devices[0].name), "Headphones") == 0,
        "the UTF-8 name survives");
  check((out.devices[0].flags & bluetooth::kDevConnected) != 0, "connected flags survive");

  // The bridge-enabled bit is owned by the kernel, not the host: a host may not fake it.
  check((out.flags & bluetooth::kFlagBridgeEnabled) == 0, "host cannot set the bridge bit");
  bluetooth::enable();
  check(bluetooth::enabled(), "the bridge is enabled");
  bluetooth::report(r);
  check(bluetooth::current(&out, nullptr), "a second report is stored");
  check((out.flags & bluetooth::kFlagBridgeEnabled) != 0, "the kernel adds the bridge bit");
}

static void test_request_channel() {
  uint32_t op = 0, gen = 0;
  uint8_t addr[6] = {};
  check(!bluetooth::desired(&op, addr, &gen), "no request before one is filed");
  const uint8_t target[6] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01};
  check(bluetooth::request(bluetooth::kOpPair, target), "a pair request is accepted");
  check(bluetooth::desired(&op, addr, &gen), "the request is readable");
  check(op == bluetooth::kOpPair && memcmp(addr, target, 6) == 0, "op and address survive");
  check(!bluetooth::request(99, target), "an unknown op is rejected");
  check(bluetooth::cmd_generation() != nullptr, "a futex word exists for the host watcher");
}

static void test_disconnect() {
  bluetooth::report_disconnect();
  bluetooth::Report out{};
  check(bluetooth::current(&out, nullptr), "a snapshot remains after disconnect");
  check(out.count == 0 && (out.flags & bluetooth::kFlagPowered) == 0,
        "disconnect clears devices and powered state");
  check((out.flags & bluetooth::kFlagBridgeEnabled) != 0, "disconnect keeps the bridge bit");
}

int main() {
  shm::init();
  bluetooth::init();
  test_validation();
  test_report_roundtrip();
  test_request_channel();
  test_disconnect();
  if (failures != 0) {
    fprintf(stderr, "%d bluetoothtest failure(s)\n", failures);
    return 1;
  }
  printf("bluetoothtest: ok\n");
  return 0;
}
