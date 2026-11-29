#pragma once

#include <cstdint>
#include <vector>

namespace sogen::utils
{
    struct host_mapping
    {
        uint64_t start{};
        uint64_t end{};
    };

#ifdef __linux__
    // The mappings of this process (/proc/self/maps) that overlap [window_start, window_end), clipped to it and in
    // address order. Throws if the mappings cannot be read.
    std::vector<host_mapping> read_host_mappings(uint64_t window_start, uint64_t window_end);
#endif
}
