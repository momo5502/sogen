#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <arch_emulator.hpp>
#include <machine_type.hpp>

namespace sogen
{

    enum class backend_type : uint8_t
    {
        unicorn,
        icicle,
        whp,
        kvm,
        fex,
        hvf,
        seccomp,
        umi,
    };

    std::unique_ptr<x86_64_emulator> create_x86_64_emulator(backend_type backend = backend_type::unicorn, size_t vcpu_count = 1);
    std::unique_ptr<arm64_emulator> create_arm64_emulator(backend_type backend, size_t vcpu_count = 1);
    backend_type get_x86_64_emulator_backend_from_environment();

    // The host's hardware backend where one is usable (WHP on Windows ARM64; Hypervisor.framework on Apple
    // Silicon when the process holds the hypervisor entitlement), Unicorn otherwise. Outside Windows ARM64,
    // EMULATOR_UNICORN=1 selects Unicorn. EMULATOR_SECCOMP=1 takes precedence when seccomp is enabled.
    backend_type get_arm64_emulator_backend_from_environment();
    std::unique_ptr<arm64_emulator> create_arm64_emulator_from_environment(size_t vcpu_count = 1);

    inline std::unique_ptr<arm64_emulator> create_arm64_emulator()
    {
        return create_arm64_emulator_from_environment();
    }

    // Without an explicit backend, x86-64 follows the environment selection and ARM64 the host default.
    std::unique_ptr<guest_machine> create_emulator_for_machine(machine_type machine, std::optional<backend_type> backend = std::nullopt,
                                                               size_t vcpu_count = 1);
    std::unique_ptr<x86_64_emulator> create_x86_64_emulator_from_environment(size_t vcpu_count = 1);
} // namespace sogen
