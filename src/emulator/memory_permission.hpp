#pragma once
#include <cstdint>

namespace sogen
{

    enum class memory_permission : uint8_t
    {
        none = 0,
        read = 1 << 0,
        write = 1 << 1,
        exec = 1 << 2,
        read_write = read | write,
        read_exec = read | exec,
        write_exec = write | exec,
        all = read | write | exec,
        guard = 1 << 3,
        no_cache = 1 << 4,
        write_combine = 1 << 5,
    };

    /*****************************************************************************
     *
     ****************************************************************************/

    constexpr memory_permission operator&(const memory_permission x, const memory_permission y)
    {
        return static_cast<memory_permission>(static_cast<uint8_t>(x) & static_cast<uint8_t>(y));
    }

    constexpr memory_permission operator|(const memory_permission x, const memory_permission y)
    {
        return static_cast<memory_permission>(static_cast<uint8_t>(x) | static_cast<uint8_t>(y));
    }

    constexpr memory_permission operator^(const memory_permission x, const memory_permission y)
    {
        return static_cast<memory_permission>(static_cast<uint8_t>(x) ^ static_cast<uint8_t>(y));
    }

    constexpr memory_permission operator~(memory_permission x)
    {
        return static_cast<memory_permission>(~static_cast<uint8_t>(x));
    }

    inline memory_permission& operator&=(memory_permission& x, const memory_permission y)
    {
        x = x & y;
        return x;
    }

    inline memory_permission& operator|=(memory_permission& x, const memory_permission y)
    {
        x = x | y;
        return x;
    }

    inline memory_permission& operator^=(memory_permission& x, const memory_permission y)
    {
        x = x ^ y;
        return x;
    }

    /*****************************************************************************
     *
     ****************************************************************************/

    inline bool is_executable(const memory_permission permission)
    {
        return (permission & memory_permission::exec) != memory_permission::none;
    }

    inline bool is_readable(const memory_permission permission)
    {
        return (permission & memory_permission::read) != memory_permission::none;
    }

    inline bool is_writable(const memory_permission permission)
    {
        return (permission & memory_permission::write) != memory_permission::none;
    }

} // namespace sogen
