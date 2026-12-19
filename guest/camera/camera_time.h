// SPDX-License-Identifier: GPL-3.0-or-later

// The host/guest clock bridge for camera frames. Camera timestamps arrive on the host's
// CLOCK_MONOTONIC (the same axis the motion sensors use in kernel/hostlink.cpp). ARKit's
// visual-inertial tracking fuses camera frames with CoreMotion samples, so the two must be
// on the guest's single mach absolute time axis. This conversion mirrors kernel/iokit.cpp's
// mach_time_of(): the same frequency, the same 250 ms trust window and the same monotonic
// floor. Keeping it here lets the guest provider and the host test use one implementation.
// Plain C so both the Objective-C provider and the C++ host test can include it.

#ifndef IDROID_GUEST_CAMERA_CAMERA_TIME_H
#define IDROID_GUEST_CAMERA_CAMERA_TIME_H

#include <stdint.h>

// The guest's mach absolute timebase, from kernel/commpage.h (kFrequency).
#define IDROID_CAMERA_MACH_FREQUENCY 24000000ULL
// Frames held longer than this on the host are stamped when read, not when captured.
#define IDROID_CAMERA_TRUST_WINDOW_NS 250000000ULL

// Convert a host CLOCK_MONOTONIC stamp (host_ns) to the guest's mach axis. now_ns is the
// host's current CLOCK_MONOTONIC, now_mach the current mach_absolute_time; both must be
// sampled together. floor carries the last value returned for this stream so a late frame
// can never move a buffer's PTS backwards.
static inline uint64_t idroid_camera_to_mach(uint64_t host_ns, uint64_t now_ns,
                                             uint64_t now_mach, uint64_t* floor) {
  uint64_t at = now_mach;
  if (host_ns) {
    if (host_ns <= now_ns && now_ns - host_ns < IDROID_CAMERA_TRUST_WINDOW_NS) {
      at -= (now_ns - host_ns) * IDROID_CAMERA_MACH_FREQUENCY / 1000000000ULL;
    }
  }
  if (floor && at < *floor) at = *floor;
  if (floor) *floor = at;
  return at;
}

#endif  // IDROID_GUEST_CAMERA_CAMERA_TIME_H
