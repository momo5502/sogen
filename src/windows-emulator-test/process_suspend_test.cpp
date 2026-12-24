#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtSuspendProcess(const syscall_context& c, handle process_handle);
    NTSTATUS handle_NtResumeProcess(const syscall_context& c, handle process_handle);
}

namespace sogen::test
{
    namespace
    {
        class ProcessSuspendTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                emulator_interfaces interfaces{};
                interfaces.audio = std::make_unique<null_audio_backend>();
                interfaces.console = std::make_unique<null_console_backend>();
                interfaces.ui = std::make_unique<null_ui_backend>();
                this->emu = std::make_unique<windows_emulator>(
                    create_x86_64_emulator_from_environment(),
                    emulator_settings{.disable_logging = true, .emulation_root = get_emulator_root(), .load_registry = false},
                    emulator_callbacks{}, std::move(interfaces));
                this->current = this->create_thread(8);
                this->emu->vcpu(0).active_thread = this->current;
            }

            emulator_thread* create_thread(const uint32_t id)
            {
                auto& process = this->emu->process;
                return process.threads.get(
                    process.threads.store(emulator_thread{this->emu->memory, process, 0, 0, 0x100000, 0, id, false}));
            }

            syscall_context context()
            {
                return {.win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
            }

            NTSTATUS suspend(const handle process_handle)
            {
                return this->emu->synchronize([&] { return syscalls::handle_NtSuspendProcess(this->context(), process_handle); });
            }

            NTSTATUS resume(const handle process_handle)
            {
                return this->emu->synchronize([&] { return syscalls::handle_NtResumeProcess(this->context(), process_handle); });
            }

            std::unique_ptr<windows_emulator> emu{};
            emulator_thread* current{};
        };
    }

    TEST_F(ProcessSuspendTest, EveryThreadOfTheCurrentProcessCountsSuspensions)
    {
        auto* other = this->create_thread(12);
        other->suspended = 1;

        EXPECT_EQ(STATUS_SUCCESS, this->suspend(CURRENT_PROCESS));
        EXPECT_EQ(1u, this->current->suspended);
        EXPECT_EQ(2u, other->suspended);

        EXPECT_EQ(STATUS_SUCCESS, this->resume(CURRENT_PROCESS));
        EXPECT_EQ(0u, this->current->suspended);
        EXPECT_EQ(1u, other->suspended);

        EXPECT_EQ(STATUS_SUCCESS, this->resume(CURRENT_PROCESS));
        EXPECT_EQ(0u, this->current->suspended);
        EXPECT_EQ(0u, other->suspended);
    }

    TEST_F(ProcessSuspendTest, HandlesThatNameNoProcessAreRejected)
    {
        const auto event_handle = this->emu->process.events.store(event{});

        EXPECT_EQ(STATUS_INVALID_HANDLE, this->suspend(NULL_HANDLE));
        EXPECT_EQ(STATUS_INVALID_HANDLE, this->resume(NULL_HANDLE));
        EXPECT_EQ(STATUS_OBJECT_TYPE_MISMATCH, this->suspend(event_handle));
        EXPECT_EQ(STATUS_OBJECT_TYPE_MISMATCH, this->resume(event_handle));
        EXPECT_EQ(0u, this->current->suspended);
    }
}
