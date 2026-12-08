#include "linux_emulation_test_utils.hpp"

#include <array>
#include <tuple>

namespace sogen
{
    namespace linux_test
    {
        namespace
        {
            constexpr uint64_t code_address = 0x100000;
            constexpr uint64_t handler_address = code_address + 0x10;
            constexpr uint64_t stack_address = 0x700000;
            constexpr uint64_t sigill_bit = 1ULL << (linux_signals::LINUX_SIGILL - 1);

            class LinuxInvalidOpcodeTest : public testing::Test
            {
              protected:
                void SetUp() override
                {
                    this->linux_emu.log.disable_output(true);
                    this->linux_emu.on_signal.add([this](const int signum, const uint64_t fault_addr, const int si_code) {
                        this->signals.emplace_back(signum, fault_addr, si_code);
                    });

                    ASSERT_TRUE(this->linux_emu.memory.allocate_memory(code_address, 0x1000, memory_permission::read_exec));
                    ASSERT_TRUE(this->linux_emu.memory.allocate_memory(stack_address, 0x1000, memory_permission::read_write));
                    // ud2; nop padding; handler: jmp handler
                    constexpr std::array<uint8_t, 0x12> code{0x0F, 0x0B, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                                                             0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0xEB, 0xFE};
                    this->linux_emu.memory.write_memory(code_address, code.data(), code.size());

                    const auto tid = this->linux_emu.process.create_thread(stack_address, 0x1000, code_address);
                    ASSERT_TRUE(this->linux_emu.activate_thread(tid));
                    this->linux_emu.emu().reg(x86_register::rip, code_address);
                    this->linux_emu.emu().reg(x86_register::rsp, stack_address + 0x1000);
                }

                linux_kernel_sigaction& sigill_action()
                {
                    return this->linux_emu.signals.actions.at(linux_signals::LINUX_SIGILL);
                }

                using signal_record = std::tuple<int, uint64_t, int>;

                linux_emulator linux_emu{create_x86_64_emulator_from_environment(), get_linux_emulation_root()};
                std::vector<signal_record> signals{};
                const std::vector<signal_record> sigill_at_ud2{
                    {linux_signals::LINUX_SIGILL, code_address, linux_signals::LINUX_ILL_ILLOPN}};
            };
        }

        TEST_F(LinuxInvalidOpcodeTest, Ud2RaisesSigillAtTheInstruction)
        {
            this->linux_emu.start(16);
            EXPECT_EQ(this->signals, this->sigill_at_ud2);
            EXPECT_EQ(this->linux_emu.process.exit_status, 128 + linux_signals::LINUX_SIGILL);
        }

        TEST_F(LinuxInvalidOpcodeTest, TheHandlerSeesTheInvalidOpcodeTrap)
        {
            this->sigill_action().linux_sa_handler = handler_address;
            this->sigill_action().linux_sa_flags = linux_signals::LINUX_SA_SIGINFO;

            this->linux_emu.start(16);
            EXPECT_EQ(this->signals, this->sigill_at_ud2);
            ASSERT_EQ(this->linux_emu.emu().read_instruction_pointer(), handler_address);

            const auto frame = this->linux_emu.emu().read_memory<linux_rt_sigframe>(this->linux_emu.emu().reg(x86_register::rsp));
            EXPECT_EQ(frame.uc.uc_mcontext.trapno, linux_signals::LINUX_X86_TRAP_UD);
            EXPECT_EQ(frame.uc.uc_mcontext.rip, code_address);
            EXPECT_EQ(frame.info.si_code, linux_signals::LINUX_ILL_ILLOPN);
        }

        TEST_F(LinuxInvalidOpcodeTest, AnIgnoredSigillStillTerminates)
        {
            this->sigill_action().linux_sa_handler = linux_signals::LINUX_SIG_IGN;

            this->linux_emu.start(16);
            EXPECT_EQ(this->signals, this->sigill_at_ud2);
            EXPECT_EQ(this->linux_emu.process.exit_status, 128 + linux_signals::LINUX_SIGILL);
            EXPECT_EQ(this->sigill_action().linux_sa_handler, linux_signals::LINUX_SIG_DFL);
        }

        TEST_F(LinuxInvalidOpcodeTest, ABlockedSigillStillTerminates)
        {
            this->sigill_action().linux_sa_handler = handler_address;
            this->linux_emu.process.active_thread->signal_mask = sigill_bit;

            this->linux_emu.start(16);
            EXPECT_EQ(this->signals, this->sigill_at_ud2);
            EXPECT_EQ(this->linux_emu.process.exit_status, 128 + linux_signals::LINUX_SIGILL);
            EXPECT_EQ(this->linux_emu.process.active_thread->signal_mask & sigill_bit, 0u);
        }
    }
}
