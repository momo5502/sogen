#pragma once

#include "emulator.hpp"
#include "interface.hpp"
#include "typed_cpu.hpp"

#include <optional>
#include <utility>

namespace sogen
{

    // A machine viewed independently of its guest architecture: shared memory and hooks plus the
    // register-independent view of each virtual CPU.
    class EMULATOR_INTERFACE guest_machine : public emulator
    {
      public:
        virtual size_t vcpu_count() const = 0;
        virtual guest_cpu& get_guest_cpu(size_t index) = 0;

        virtual bool supports_native_timestamp_counter() const
        {
            return false;
        }

        virtual bool supports_timestamp_counter_interception() const
        {
            return true;
        }

        // The rate of the guest's native timestamp counter in Hz, when the backend knows it.
        virtual std::optional<uint64_t> native_timestamp_counter_frequency() const
        {
            return std::nullopt;
        }

        // The guest reads the host kernel's KUSER_SHARED_DATA, which the backend cannot replace with an emulated one, so
        // neither an intercepted page nor guest time decoupled from the host is possible.
        virtual bool guest_sees_host_shared_data() const
        {
            return false;
        }

        // Whether a guest fault is still reported when the guest's stack pointer addresses memory it cannot write. Backends
        // whose guest runs on the host CPU take the fault on the guest's own stack, where the host kernel then cannot
        // deliver it.
        virtual bool reports_faults_without_a_writable_stack() const
        {
            return true;
        }
    };

    template <typename Traits>
    class EMULATOR_INTERFACE typed_emulator : public guest_machine
    {
      public:
        using registers = Traits::register_type;
        using pointer_type = Traits::pointer_type;
        using hookable_instructions = Traits::hookable_instructions;

        emulator_hook* hook_instruction(hookable_instructions instruction_type, instruction_hook_callback callback)
        {
            return this->hook_instruction(static_cast<int>(instruction_type), std::move(callback));
        }

        emulator_hook* hook_instruction(hookable_instructions instruction_type, simple_instruction_hook_callback callback)
        {
            return this->hook_instruction(instruction_type, [c = std::move(callback)](cpu_interface&, const uint64_t) { return c(); });
        }

      private:
        emulator_hook* hook_instruction(int instruction_type, instruction_hook_callback callback) override = 0;
    };

} // namespace sogen
