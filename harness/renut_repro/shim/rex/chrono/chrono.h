// Tier 2/3 host shim: the clock types rex/thread.h names, without the real
// header's std::chrono::clock_time_conversion redefinition vs libstdc++.
#pragma once

#include <chrono>
#include <cstdint>
#include <ratio>

namespace rex {
using hundrednano = std::ratio<1, 10000000>;

namespace chrono {
using hundrednanoseconds = std::chrono::duration<int64_t, hundrednano>;

struct WinSystemClock {
  using rep = int64_t;
  using period = hundrednano;
  using duration = hundrednanoseconds;
  using time_point = std::chrono::time_point<WinSystemClock>;
  static constexpr bool is_steady = false;
  static time_point now() noexcept {
    return time_point{std::chrono::duration_cast<duration>(
        std::chrono::system_clock::now().time_since_epoch())};
  }
};
using XSystemClock = WinSystemClock;
}  // namespace chrono
}  // namespace rex
