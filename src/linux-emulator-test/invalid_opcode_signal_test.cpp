#include "linux_emulation_test_utils.hpp"

#include <array>
#include <tuple>

namespace sogen
{
    namespace linux_test
    {
        TEST(LinuxInvalidOpcodeTest, Ud2RaisesSigillAtTheInstruction)
        {
            auto emu_backend = create_x86_64_emulator_from_environment();
            linux_emulator linux_emu(std::move(emu_backend), get_linux_emulation_root());
            linux_emu.log.disable_output(true);

            std::vector<std::tuple<int, uint64_t, int>> signals{};
            linux_emu.on_signal.add(
                [&](const int signum, const uint64_t fault_addr, const int si_code) { signals.emplace_back(signum, fault_addr, si_code); });

            constexpr uint64_t code_address = 0x100000;
            constexpr uint64_t stack_address = 0x700000;
            ASSERT_TRUE(linux_emu.memory.allocate_memory(code_address, 0x1000, memory_permission::read_exec));
            ASSERT_TRUE(linux_emu.memory.allocate_memory(stack_address, 0x1000, memory_permission::read_write));
            constexpr std::array<uint8_t, 2> ud2{0x0F, 0x0B};
            linux_emu.memory.write_memory(code_address, ud2.data(), ud2.size());

            const auto tid = linux_emu.process.create_thread(stack_address, 0x1000, code_address);
            ASSERT_TRUE(linux_emu.activate_thread(tid));
            linux_emu.emu().reg(x86_register::rip, code_address);
            linux_emu.emu().reg(x86_register::rsp, stack_address + 0x1000);

            linux_emu.start(16);
            EXPECT_EQ(signals, (std::vector<std::tuple<int, uint64_t, int>>{
                                   {linux_signals::LINUX_SIGILL, code_address, linux_signals::LINUX_ILL_ILLOPN}}));
        }
    }
}
