#pragma once

#include "interface.hpp"
#include "memory_permission.hpp"

#include <cstddef>
#include <cassert>
#include <functional>
#include <span>
#include <stdexcept>
#include <vector>

namespace sogen
{

    struct emulator_hook;
    struct EMULATOR_INTERFACE cpu_interface;

    using memory_operation = memory_permission;

    enum class instruction_hook_continuation : uint8_t
    {
        run_instruction = 0,
        skip_instruction = 1,
        finalized_instruction_pointer = 2,
    };

    enum class memory_violation_continuation : uint8_t
    {
        stop,
        resume,
        restart,
    };

    enum class memory_violation_type : uint8_t
    {
        unmapped,
        protection,
    };

    struct basic_block
    {
        uint64_t address;
        size_t instruction_count;
        size_t size;
    };

    // Hook callbacks receive the virtual CPU that triggered them as their first
    // argument. Callbacks always run on the host thread driving that CPU.
    using edge_generation_hook_callback =
        std::function<void(cpu_interface& cpu, const basic_block& current_block, const basic_block& previous_block)>;
    using basic_block_hook_callback = std::function<void(cpu_interface& cpu, const basic_block& block)>;

    using simple_instruction_hook_callback = std::function<instruction_hook_continuation()>;
    using instruction_hook_callback = std::function<instruction_hook_continuation(cpu_interface& cpu, uint64_t data)>;
    using interrupt_hook_callback = std::function<void(cpu_interface& cpu, int interrupt)>;

    using memory_access_hook_callback = std::function<void(cpu_interface& cpu, uint64_t address, const void* data, size_t size)>;
    using memory_execution_hook_callback = std::function<void(cpu_interface& cpu, uint64_t address)>;
    using execution_coverage_callback = std::function<void(uint64_t address)>;

    using memory_violation_hook_callback = std::function<memory_violation_continuation(
        cpu_interface& cpu, uint64_t address, size_t size, memory_operation operation, memory_violation_type type)>;

    class EMULATOR_INTERFACE hook_interface
    {
      public:
        virtual ~hook_interface() = default;

        enum class memory_execution_hook_mode
        {
            automatic,
            int3,
        };

        virtual void set_memory_execution_hook_mode(const memory_execution_hook_mode mode)
        {
            if (mode == memory_execution_hook_mode::int3)
            {
                throw std::runtime_error("The selected emulator backend does not support int3 memory execution hooks");
            }
        }

        virtual bool supports_global_memory_execution_hooks() const
        {
            return true;
        }

        virtual bool supports_exit_free_execution_coverage() const
        {
            return false;
        }

        virtual emulator_hook* hook_execution_coverage(uint64_t address, uint64_t size, execution_coverage_callback callback)
        {
            return this->hook_memory_range_execution(address, size,
                                                     [cb = std::move(callback)](cpu_interface&, const uint64_t rip) { cb(rip); });
        }

        virtual emulator_hook* hook_static_execution_coverage(uint64_t address, uint64_t size,
                                                              std::span<const uint64_t> /*block_addresses*/,
                                                              execution_coverage_callback callback)
        {
            return this->hook_execution_coverage(address, size, std::move(callback));
        }

        virtual void seed_execution_coverage(std::span<const uint64_t> /*addresses*/)
        {
        }

        virtual void rearm_execution_coverage_blocks(std::span<const uint64_t> /*addresses*/)
        {
        }

        virtual std::vector<uint64_t> begin_full_execution_coverage()
        {
            return {};
        }

        virtual void end_full_execution_coverage(std::span<const uint64_t> /*previously_fired*/)
        {
        }

        virtual emulator_hook* hook_memory_execution(memory_execution_hook_callback callback) = 0;
        virtual emulator_hook* hook_memory_execution(uint64_t address, memory_execution_hook_callback callback) = 0;
        virtual emulator_hook* hook_memory_range_execution(uint64_t address, uint64_t size, memory_execution_hook_callback callback) = 0;
        virtual emulator_hook* hook_memory_read(uint64_t address, uint64_t size, memory_access_hook_callback callback) = 0;
        virtual emulator_hook* hook_memory_write(uint64_t address, uint64_t size, memory_access_hook_callback callback) = 0;

        virtual emulator_hook* hook_instruction(int instruction_type, instruction_hook_callback callback) = 0;

        virtual emulator_hook* hook_interrupt(interrupt_hook_callback callback) = 0;
        virtual emulator_hook* hook_memory_violation(memory_violation_hook_callback callback) = 0;

        virtual emulator_hook* hook_basic_block(basic_block_hook_callback callback) = 0;

        virtual void delete_hook(emulator_hook* hook) = 0;
    };

} // namespace sogen
