// Tier 2/3 host shim: renut does not use rex::chrono clocks; the real header
// redefines std::chrono::clock_time_conversion against libstdc++.
#pragma once
namespace rex::chrono {}
