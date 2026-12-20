#include "std_include.hpp"

#include <exception_dispatch.hpp>

namespace sogen::syscalls
{
    NTSTATUS handle_NtContinueEx(const syscall_context& c, uint64_t thread_context, uint64_t continue_argument);
}

namespace sogen::test
{
    namespace
    {
        constexpr std::array<uint8_t, 1> int3{0xCC};
        constexpr std::array<uint8_t, 2> int_3{0xCD, 0x03};
        constexpr std::array<uint8_t, 2> rep_int3{0xF3, 0xCC};
        // KiUserExceptionDispatcher finds the EXCEPTION_RECORD after the 0x4F0 bytes of its CONTEXT.
        constexpr uint64_t exception_record_offset = 0x4F0;
        constexpr uint64_t continue_argument_offset = 0x800;
        constexpr size_t step_limit = 4;

        struct breakpoint_seen
        {
            uint64_t address{};
            uint64_t rip{};
            DWORD code{};
            DWORD parameters{};
            uint64_t first_parameter{};
        };

        template <size_t N>
        breakpoint_seen run_breakpoint(const std::array<uint8_t, N>& instruction)
        {
            auto emu = create_sample_emulator();
            emu.setup_process_if_necessary();
            auto& cpu = emu.vcpu(0).x64_cpu();
            const syscall_context c{.win_emu = emu, .emu = emu.vcpu(0).cpu, .vcpu = emu.vcpu(0), .proc = emu.process};

            const auto code = emu.memory.allocate_memory(0x1000, memory_permission::all);
            const auto storage = emu.memory.allocate_memory(0x1000, memory_permission::read_write);
            emu.memory.write_memory(code, instruction.data(), instruction.size());

            CONTEXT64 context{};
            context.ContextFlags = CONTEXT_CONTROL_64;
            context.Rip = code;
            context.Rsp = cpu.reg(x86_register::rsp);
            emu.memory.write_memory(storage, context);
            emu.memory.write_memory(storage + continue_argument_offset, KCONTINUE_ARGUMENT{});
            syscalls::handle_NtContinueEx(c, storage, storage + continue_argument_offset);

            for (size_t steps = 0; steps < step_limit && cpu.read_instruction_pointer() != emu.process.ki_user_exception_dispatcher;
                 ++steps)
            {
                emu.start(1);
            }

            const auto rsp = cpu.reg(x86_register::rsp);
            const auto record = emu.memory.read_memory<EMU_EXCEPTION_RECORD<EmulatorTraits<Emu64>>>(rsp + exception_record_offset);
            return {
                .address = record.ExceptionAddress - code,
                .rip = emu.memory.read_memory<CONTEXT64>(rsp).Rip - code,
                .code = record.ExceptionCode,
                .parameters = record.NumberParameters,
                .first_parameter = record.ExceptionInformation[0],
            };
        }

        void expect_break(const breakpoint_seen& seen)
        {
            EXPECT_EQ(static_cast<DWORD>(STATUS_BREAKPOINT), seen.code);
            EXPECT_EQ(1u, seen.parameters);
            EXPECT_EQ(static_cast<uint64_t>(BREAKPOINT_BREAK), seen.first_parameter);
        }
    }

    // KiBreakpointTrap reports a breakpoint one byte before the RIP it trapped with.
    TEST(BreakpointExceptionTest, AnInt3IsReportedAtItself)
    {
        const auto seen = run_breakpoint(int3);
        expect_break(seen);
        EXPECT_EQ(0u, seen.address);
        EXPECT_EQ(0u, seen.rip);
    }

    TEST(BreakpointExceptionTest, IntThreeIsReportedAtItsSecondByte)
    {
        const auto seen = run_breakpoint(int_3);
        expect_break(seen);
        EXPECT_EQ(1u, seen.address);
        EXPECT_EQ(1u, seen.rip);
    }

    TEST(BreakpointExceptionTest, APrefixedInt3IsReportedAtItsLastByte)
    {
        const auto seen = run_breakpoint(rep_int3);
        expect_break(seen);
        EXPECT_EQ(1u, seen.address);
        EXPECT_EQ(1u, seen.rip);
    }
}
