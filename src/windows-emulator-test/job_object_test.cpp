#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtSetInformationJobObject(const syscall_context& c, handle job_handle, uint32_t info_class, uint64_t info,
                                              ULONG length);
    NTSTATUS handle_NtAssignProcessToJobObject(const syscall_context& c, handle job_handle, handle process_handle);
    NTSTATUS handle_NtCreateJobObject(const syscall_context& c, emulator_object<handle> job_handle, ACCESS_MASK desired_access,
                                      emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes);
    NTSTATUS handle_NtClose(const syscall_context& c, handle h);
    NTSTATUS handle_NtTerminateJobObject(const syscall_context& c, handle job_handle, NTSTATUS exit_status);
}

namespace sogen::test
{
    namespace
    {
        constexpr uint32_t extended_limit_information_class = 9;
        constexpr ULONG extended_limit_information_size = 144;
        constexpr uint64_t limit_flags_offset = 16;
        constexpr uint32_t associate_completion_port_information_class = 7;

        class terminate_recording_process_manager final : public process_manager
        {
          public:
            std::vector<std::pair<uint64_t, uint64_t>> terminated{};

            process_create_result create_process(process_create_request) override
            {
                return {.error = process_error::unavailable};
            }

            process_error resume_process(managed_process) override
            {
                return process_error::unavailable;
            }

            process_error terminate_process(const managed_process process, const uint64_t exit_code) override
            {
                this->terminated.emplace_back(process.value, exit_code);
                return process_error::none;
            }

            process_exit_status_result exit_status(managed_process) const override
            {
                return {.error = process_error::unavailable};
            }

            process_memory_result allocate_memory(managed_process, uint64_t, uint64_t, memory_permission, bool, bool) override
            {
                return {.error = process_error::unavailable};
            }

            process_error free_memory(managed_process, uint64_t, uint64_t, bool) override
            {
                return process_error::unavailable;
            }

            process_memory_result protect_memory(managed_process, uint64_t, uint64_t, memory_permission) override
            {
                return {.error = process_error::unavailable};
            }

            process_memory_read_result read_memory(managed_process, uint64_t, uint64_t) const override
            {
                return {.error = process_error::unavailable};
            }

            process_memory_result write_memory(managed_process, uint64_t, std::span<const uint8_t>) override
            {
                return {.error = process_error::unavailable};
            }
        };

        class JobObjectTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                emulator_interfaces interfaces{};
                interfaces.ui = std::make_unique<null_ui_backend>();
                interfaces.audio = std::make_unique<null_audio_backend>();
                interfaces.console = std::make_unique<null_console_backend>();
                interfaces.processes = &this->manager;
                this->emu = std::make_unique<windows_emulator>(
                    create_x86_64_emulator_from_environment(),
                    emulator_settings{.disable_logging = true, .emulation_root = get_emulator_root(), .load_registry = false},
                    emulator_callbacks{}, std::move(interfaces));
                this->storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
                const auto thread =
                    this->emu->process.threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true});
                this->emu->vcpu(0).active_thread = this->emu->process.threads.get(thread);
                this->job = this->emu->process.jobs.store(job_object{});
            }

            syscall_context context()
            {
                return {.win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};
            }

            NTSTATUS set_limit_flags(const uint32_t flags)
            {
                this->emu->emu().write_memory(this->storage + limit_flags_offset, &flags, sizeof(flags));
                return syscalls::handle_NtSetInformationJobObject(this->context(), this->job, extended_limit_information_class,
                                                                  this->storage, extended_limit_information_size);
            }

            terminate_recording_process_manager manager{};
            std::unique_ptr<windows_emulator> emu{};
            uint64_t storage{};
            handle job{};
        };
    }

    TEST_F(JobObjectTest, CreatedJobHandleUsesTheRequestedInheritAttribute)
    {
        const emulator_object<handle> output{this->emu->memory, this->storage + 0x100};
        const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> attributes{this->emu->memory, this->storage + 0x200};
        OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>> values{};
        values.Length = sizeof(values);
        values.Attributes = OBJ_INHERIT;
        attributes.write(values);

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtCreateJobObject(this->context(), output, 0, attributes));
        EXPECT_TRUE(this->emu->process.jobs.attributes_of(output.read()).inherit);
    }

    TEST_F(JobObjectTest, AcceptsTheLimitFlagsLibuvSets)
    {
        constexpr uint32_t die_on_unhandled_exception = 0x0400;
        constexpr uint32_t breakaway_ok = 0x0800;
        constexpr uint32_t silent_breakaway_ok = 0x1000;
        constexpr uint32_t kill_on_job_close = 0x2000;
        constexpr auto flags = die_on_unhandled_exception | breakaway_ok | silent_breakaway_ok | kill_on_job_close;

        ASSERT_EQ(STATUS_SUCCESS, this->set_limit_flags(flags));
        EXPECT_EQ(flags, this->emu->process.jobs.get(this->job)->limit_flags());
    }

    TEST_F(JobObjectTest, RejectsLimitsThatAreNotEnforced)
    {
        constexpr uint32_t active_process_limit = 0x0008;
        EXPECT_EQ(STATUS_NOT_SUPPORTED, this->set_limit_flags(active_process_limit));
    }

    TEST_F(JobObjectTest, AssignsTheCurrentProcess)
    {
        EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtAssignProcessToJobObject(this->context(), this->job, CURRENT_PROCESS));
    }

    TEST_F(JobObjectTest, RejectsInvalidHandlesWhenAssigning)
    {
        EXPECT_EQ(STATUS_INVALID_HANDLE,
                  syscalls::handle_NtAssignProcessToJobObject(this->context(), handle{.bits = 0x1234}, CURRENT_PROCESS));
        EXPECT_EQ(STATUS_INVALID_HANDLE, syscalls::handle_NtAssignProcessToJobObject(this->context(), this->job, handle{.bits = 0x1234}));
    }

    TEST_F(JobObjectTest, NotificationsReachThePortAfterTheAssociatedHandleCloses)
    {
        auto& ports = this->emu->process.io_completions;
        const auto port = ports.store(io_completion{});
        const auto associated = ports.duplicate(port);
        ASSERT_TRUE(associated.has_value());

        // JOBOBJECT_ASSOCIATE_COMPLETION_PORT: the key, then the port handle.
        this->emu->emu().write_memory(this->storage, uint64_t{0x55});
        this->emu->emu().write_memory(this->storage + 8, *associated);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtSetInformationJobObject(
                                      this->context(), this->job, associate_completion_port_information_class, this->storage, 16));

        // AssignmentJob references the port, so the job reaches it through no handle value, and a port that reuses the
        // closed value is a different one.
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), *associated));
        const auto other = ports.store(io_completion{});

        constexpr uint32_t job_object_msg_new_process = 6;
        this->emu->process.post_job_notification(*this->emu->process.jobs.get(this->job), job_object_msg_new_process, 42);

        ASSERT_EQ(1u, ports.get(port)->queue.size());
        EXPECT_EQ(0x55u, ports.get(port)->queue.front().key_context);
        EXPECT_EQ(42u, ports.get(port)->queue.front().apc_context);
        EXPECT_TRUE(ports.get(other)->queue.empty());
    }

    TEST_F(JobObjectTest, TerminatingAJobEndsItsProcessesWithTheExitStatus)
    {
        emulator_process child{};
        child.process.value = 42;
        const auto child_handle = this->emu->process.processes.store(std::move(child));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtAssignProcessToJobObject(this->context(), this->job, child_handle));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtAssignProcessToJobObject(this->context(), this->job, CURRENT_PROCESS));

        EXPECT_EQ(STATUS_SUCCESS,
                  this->emu->synchronize([&] { return syscalls::handle_NtTerminateJobObject(this->context(), this->job, 0x1234); }));
        EXPECT_EQ((std::vector<std::pair<uint64_t, uint64_t>>{{42, 0x1234}}), this->manager.terminated);
        ASSERT_TRUE(this->emu->process.exit_status.has_value());
        EXPECT_EQ(0x1234, *this->emu->process.exit_status);
    }

    TEST_F(JobObjectTest, TerminatingAKillOnCloseJobEndsEachProcessOnce)
    {
        constexpr uint32_t kill_on_job_close = 0x2000;
        ASSERT_EQ(STATUS_SUCCESS, this->set_limit_flags(kill_on_job_close));

        for (const uint64_t id : {42ULL, 43ULL})
        {
            emulator_process child{};
            child.process.value = id;
            const auto child_handle = this->emu->process.processes.store(std::move(child));
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtAssignProcessToJobObject(this->context(), this->job, child_handle));
        }
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtAssignProcessToJobObject(this->context(), this->job, CURRENT_PROCESS));

        EXPECT_EQ(STATUS_SUCCESS,
                  this->emu->synchronize([&] { return syscalls::handle_NtTerminateJobObject(this->context(), this->job, 0x1234); }));
        EXPECT_EQ((std::vector<std::pair<uint64_t, uint64_t>>{{42, 0x1234}, {43, 0x1234}}), this->manager.terminated);
    }
}
