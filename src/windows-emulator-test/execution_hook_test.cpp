#include "std_include.hpp"

namespace sogen::test
{
    namespace
    {
        // nop (4 times); rdtsc, where the run stops; jmp to itself
        constexpr std::array<uint8_t, 8> instructions{0x90, 0x90, 0x90, 0x90, 0x0F, 0x31, 0xEB, 0xFE};
    }

    TEST(ExecutionHookTest, RunsOnceForEachHookedInstructionOfAPage)
    {
        const auto machine = create_x86_64_emulator_from_environment();
        memory_manager memory{*machine};
        const auto code = memory.allocate_memory(0x1000, memory_permission::all);
        machine->write_memory(code, instructions.data(), instructions.size());

        std::vector<emulator_hook*> hooks{};
        hooks.push_back(machine->hook_instruction(x86_hookable_instructions::rdtsc, [](cpu_interface& cpu, uint64_t) {
            cpu.stop();
            return instruction_hook_continuation::skip_instruction;
        }));

        const std::vector<uint64_t> hooked{code, code + 1, code + 3};
        std::vector<uint64_t> executed{};
        for (const auto address : hooked)
        {
            hooks.push_back(machine->hook_memory_execution(
                address, [&](cpu_interface&, const uint64_t instruction) { executed.push_back(instruction); }));
        }

        auto& cpu = machine->get_cpu(0);
        cpu.reg(x86_register::rip, code);
        cpu.start();

        EXPECT_EQ(hooked, executed);

        for (auto* hook : hooks)
        {
            machine->delete_hook(hook);
        }
    }
}
