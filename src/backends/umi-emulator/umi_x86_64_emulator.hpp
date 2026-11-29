#pragma once

#include <memory>
#include <arch_emulator.hpp>
#include "platform/platform.hpp"

#ifdef UMI_EMULATOR_IMPL
#define UMI_EMULATOR_DLL_STORAGE EXPORT_SYMBOL
#else
#define UMI_EMULATOR_DLL_STORAGE IMPORT_SYMBOL
#endif

namespace sogen::umi
{
#if !SOGEN_BUILD_STATIC
    UMI_EMULATOR_DLL_STORAGE
#endif
    std::unique_ptr<x86_64_emulator> create_x86_64_emulator(size_t vcpu_count);
}
