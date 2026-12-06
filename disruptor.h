// disruptor.h: shared cache-line size used to pad the queue cursors.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <array>
#include <optional>

#ifdef __cpp_lib_hardware_interference_size
    inline constexpr std::size_t kCacheLineSize =
        std::hardware_destructive_interference_size;
#else
    inline constexpr std::size_t kCacheLineSize = 64;
#endif