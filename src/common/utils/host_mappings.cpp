#include "host_mappings.hpp"

#ifdef __linux__

#include "io.hpp"

#include <algorithm>
#include <charconv>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <string_view>

namespace sogen::utils
{
    std::vector<host_mapping> read_host_mappings(const uint64_t window_start, const uint64_t window_end)
    {
        std::vector<std::byte> data{};
        if (!io::read_file("/proc/self/maps", &data))
        {
            throw std::runtime_error("Failed to enumerate host mappings");
        }

        const std::string_view maps{reinterpret_cast<const char*>(data.data()), data.size()};
        std::vector<host_mapping> mappings{};

        for (auto line : maps | std::views::split('\n'))
        {
            const auto* const dash = std::ranges::find(line, '-');
            if (dash == line.end())
            {
                continue;
            }

            uint64_t mapping_start{};
            uint64_t mapping_end{};

            const char* begin = std::to_address(line.begin());
            const char* separator = std::to_address(dash);
            const char* end = std::to_address(line.end());

            const auto [p1, ec1] = std::from_chars(begin, separator, mapping_start, 16);
            const auto [p2, ec2] = std::from_chars(separator + 1, end, mapping_end, 16);
            if (ec1 != std::errc{} || ec2 != std::errc{})
            {
                continue;
            }

            const auto hit_start = std::max(mapping_start, window_start);
            const auto hit_end = std::min(mapping_end, window_end);
            if (hit_start < hit_end)
            {
                mappings.push_back({.start = hit_start, .end = hit_end});
            }
        }

        return mappings;
    }
}

#endif
