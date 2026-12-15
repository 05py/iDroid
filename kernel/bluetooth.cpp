// SPDX-License-Identifier: GPL-3.0-or-later

#include "bluetooth.h"

#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <new>

#include "log.h"
#include "shm.h"
#include "signals.h"

namespace idroid::bluetooth {
namespace {

// One snapshot and one pending guest request, in the shared arena. `generation` counts
// snapshots (a process with clients waits on it); `cmd_generation` counts guest requests
// (the host link's watcher waits on it). Both are process-shared futex words.
struct Shared {
  shm::Lock lock;
  std::atomic<uint32_t> generation{0};
  std::atomic<uint32_t> cmd_generation{0};
  bool bridge_enabled = false;
  Report report{};
  bool has_desired = false;
  uint32_t desired_op = 0;
  uint8_t desired_address[6] = {};
};
Shared* g_shared = nullptr;

}  // namespace

void init() {
  g_shared = new (shm::alloc(sizeof(Shared))) Shared();
}

void enable() {
  if (!g_shared) return;
  shm::Hold hold(g_shared->lock);
  g_shared->bridge_enabled = true;
}

bool enabled() {
  if (!g_shared) return false;
  shm::Hold hold(g_shared->lock);
  return g_shared->bridge_enabled;
}

bool valid_report(const Report& r) {
  if (r.magic != kReportMagic || (r.flags & ~kFlagsMask) != 0) return false;
  if (r.count > kMaxDevices || r.reserved != 0) return false;
  if ((r.flags & kFlagMore) != 0 && r.count != kMaxDevices) return false;
  for (uint32_t i = 0; i < r.count; ++i) {
    const Device& d = r.devices[i];
    if ((d.flags & ~(kDevBonded | kDevConnected)) != 0) return false;
    if (d.type > 3) return false;
    // A NUL somewhere in the name is what a short UTF-8 string leaves behind; all bytes
    // after the first NUL must be zero, so a malformed host cannot inject padding.
    bool pad = false;
    for (int j = 0; j < kNameLen; ++j) {
      if (d.name[j] == 0) pad = true;
      else if (pad) return false;
    }
  }
  return true;
}

bool valid_request(const Request& r) {
  return r.magic == kRequestMagic && r.reserved == 0 &&
         (r.op == kOpConnect || r.op == kOpDisconnect || r.op == kOpPair || r.op == kOpUnpair);
}

bool wait_for_report() {
  if (!g_shared) return false;
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  while (g_shared->generation.load(std::memory_order_acquire) == 0) {
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
    if (left <= 0) return false;
    shm::wait(&g_shared->generation, 0, left);
  }
  return true;
}

bool report(const Report& r) {
  if (!g_shared || !valid_report(r)) return false;
  bool first;
  {
    shm::Hold hold(g_shared->lock);
    first = g_shared->generation.load(std::memory_order_relaxed) == 0;
    Report copy = r;
    copy.flags = (copy.flags & ~kFlagBridgeEnabled) |
                 (g_shared->bridge_enabled ? kFlagBridgeEnabled : 0);
    g_shared->report = copy;
    g_shared->generation.fetch_add(1, std::memory_order_release);
  }
  shm::futex_wake_all(&g_shared->generation);
  if (first)
    logf("ikernel: bluetooth: %s, %u devices", (r.flags & kFlagPowered) ? "on" : "off", r.count);
  return true;
}

void report_disconnect() {
  if (!g_shared) return;
  {
    shm::Hold hold(g_shared->lock);
    Report empty{};
    empty.magic = kReportMagic;
    empty.flags = g_shared->bridge_enabled ? kFlagBridgeEnabled : 0;
    g_shared->report = empty;
    g_shared->generation.fetch_add(1, std::memory_order_release);
  }
  shm::futex_wake_all(&g_shared->generation);
}

bool current(Report* out, uint32_t* generation) {
  if (!g_shared) return false;
  shm::Hold hold(g_shared->lock);
  const uint32_t gen = g_shared->generation.load(std::memory_order_relaxed);
  if (generation) *generation = gen;
  if (gen == 0) return false;
  if (out) *out = g_shared->report;
  return true;
}

bool request(uint32_t op, const uint8_t address[6]) {
  if (!g_shared) return false;
  if (op != kOpConnect && op != kOpDisconnect && op != kOpPair && op != kOpUnpair) return false;
  {
    shm::Hold hold(g_shared->lock);
    memcpy(g_shared->desired_address, address, 6);
    g_shared->desired_op = op;
    g_shared->has_desired = true;
    g_shared->cmd_generation.fetch_add(1, std::memory_order_release);
  }
  shm::futex_wake_all(&g_shared->cmd_generation);
  return true;
}

bool desired(uint32_t* op, uint8_t address[6], uint32_t* generation) {
  if (!g_shared) {
    if (op) *op = 0;
    if (generation) *generation = 0;
    return false;
  }
  shm::Hold hold(g_shared->lock);
  const uint32_t gen = g_shared->cmd_generation.load(std::memory_order_acquire);
  if (generation) *generation = gen;
  if (!g_shared->has_desired) {
    if (op) *op = 0;
    return false;
  }
  if (op) *op = g_shared->desired_op;
  if (address) memcpy(address, g_shared->desired_address, 6);
  return true;
}

std::atomic<uint32_t>* cmd_generation() {
  return g_shared ? &g_shared->cmd_generation : nullptr;
}

void wake_cmd_watchers() {
  if (!g_shared) return;
  g_shared->cmd_generation.fetch_add(1, std::memory_order_release);
  shm::futex_wake_all(&g_shared->cmd_generation);
}

void before_fork() {
  if (g_shared) g_shared->lock.lock();
}

void after_fork(bool child) {
  if (g_shared) g_shared->lock.unlock();
  (void)child;
}

}  // namespace idroid::bluetooth
