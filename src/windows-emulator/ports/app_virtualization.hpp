#pragma once

#include "../port.hpp"

namespace sogen
{
    std::unique_ptr<port> create_app_virtualization_port(std::u16string_view name);
}
