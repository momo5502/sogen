#pragma once

#include "../port.hpp"

namespace sogen
{
    inline constexpr std::u16string_view umpo_endpoint = u"umpo";
    inline constexpr std::array<uint8_t, 16> game_config_store_interface{0xc3, 0xcb, 0xab, 0x88, 0xea, 0x34, 0xae, 0x76,
                                                                         0x82, 0x15, 0x76, 0x75, 0x20, 0x65, 0x5a, 0x23};

    std::unique_ptr<port> create_umpo_port();
}
