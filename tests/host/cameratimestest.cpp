// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the camera/IMU clock bridge (guest/camera/camera_time.h). ARKit's visual-
// inertial tracking fuses camera frames with CoreMotion samples on the mach absolute time
// axis. The camera stamps arrive on the host's CLOCK_MONOTONIC; this checks the conversion
// mirrors kernel/iokit.cpp's mach_time_of: frequency, trust window and monotonic floor.
#include <cstdio>

#include "../../guest/camera/camera_time.h"

static int failures = 0;

static void check(bool cond, const char* msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

int main() {
  const uint64_t freq = IDROID_CAMERA_MACH_FREQUENCY;
  const uint64_t now_ns = 5000000000ULL;        // 5 s
  const uint64_t now_mach = 5ULL * freq;        // matching mach time

  // A frame captured 100 ms ago: the stamp maps back by 100 ms of mach ticks.
  {
    uint64_t floor = 0;
    uint64_t at = idroid_camera_to_mach(now_ns - 100000000ULL, now_ns, now_mach, &floor);
    uint64_t expected = now_mach - 100000000ULL * freq / 1000000000ULL;
    check(at == expected, "a 100 ms old frame maps back by 100 ms of mach ticks");
    check(floor == at, "the floor tracks the returned value");
  }

  // A stamp beyond the trust window is stamped when read: no backdating.
  {
    uint64_t floor = 0;
    uint64_t at = idroid_camera_to_mach(now_ns - 400000000ULL, now_ns, now_mach, &floor);
    check(at == now_mach, "a frame older than 250 ms is not backdated");
  }

  // A stamp in the future is not backdated either.
  {
    uint64_t floor = 0;
    uint64_t at = idroid_camera_to_mach(now_ns + 100000000ULL, now_ns, now_mach, &floor);
    check(at == now_mach, "a future stamp is not backdated");
  }

  // A zero stamp means "no time": stamped at arrival.
  {
    uint64_t floor = 0;
    uint64_t at = idroid_camera_to_mach(0, now_ns, now_mach, &floor);
    check(at == now_mach, "a zero stamp is stamped at arrival");
  }

  // Monotonic floor: a late frame whose computed mach time is earlier than the last one
  // delivered is clamped to the last value, so PTS never goes backwards.
  {
    uint64_t floor = now_mach;
    uint64_t at = idroid_camera_to_mach(now_ns - 200000000ULL, now_ns, now_mach, &floor);
    check(at == now_mach, "a late frame is clamped to the monotonic floor");
  }

  // Two frames in order keep their relative spacing on the mach axis.
  {
    uint64_t floor = 0;
    uint64_t a = idroid_camera_to_mach(now_ns - 100000000ULL, now_ns, now_mach, &floor);
    uint64_t b = idroid_camera_to_mach(now_ns - 50000000ULL, now_ns, now_mach, &floor);
    uint64_t gap = (100000000ULL - 50000000ULL) * freq / 1000000000ULL;
    check(b - a == gap, "two frames keep their 50 ms spacing on the mach axis");
    check(b > a, "later frames have a larger PTS");
  }

  if (!failures) printf("cameratimestest: ok\n");
  return failures ? 1 : 0;
}
