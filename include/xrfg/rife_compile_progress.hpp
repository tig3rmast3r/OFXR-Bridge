#pragma once

#include <cstdint>

namespace xrfg {
enum class RifeCompilePhase : std::uint32_t {
    starting, waiting, loading, exporting, building
};

struct RifeCompileProgress {
    std::uint16_t elapsed_seconds{}, limit_seconds{};
    RifeCompilePhase phase{};
};
}
