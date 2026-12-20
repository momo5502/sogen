#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtGetContextThread(const syscall_context& c, handle thread_handle, emulator_object<CONTEXT64> thread_context);
}

namespace sogen::test
{
    namespace
    {
        class idle_ui_backend final : public ui_backend
        {
          public:
            std::function<void()> on_pump{};
            size_t polls{};

            void set_event_sink(event_sink) override
            {
            }

            void pump_events() override
            {
                ++this->polls;
                if (this->on_pump)
                {
                    this->on_pump();
                }
            }
        };

        class IdleSchedulerTest : public testing::Test
        {
          protected:
            void create(bool relative_time = false)
            {
                emulator_interfaces interfaces{};
                auto backend = std::make_unique<idle_ui_backend>();
                this->ui = backend.get();
                interfaces.ui = std::move(backend);
                interfaces.audio = std::make_unique<null_audio_backend>();
                interfaces.console = std::make_unique<null_console_backend>();
                this->emu = std::make_unique<windows_emulator>(create_x86_64_emulator_from_environment(),
                                                               emulator_settings{.disable_logging = true,
                                                                                 .use_relative_time = relative_time,
                                                                                 .emulation_root = get_emulator_root(),
                                                                                 .load_registry = false},
                                                               emulator_callbacks{}, std::move(interfaces));
                const auto handle =
                    this->emu->process.threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true});
                this->thread = this->emu->process.threads.get(handle);
                this->emu->vcpu(0).active_thread = this->thread;
                this->thread->setup_if_necessary(this->emu->vcpu(0).cpu, this->emu->process);
            }

            bool check_ready()
            {
                return this->emu->synchronize([this] { return this->thread->is_thread_ready(*this->emu); });
            }

            bool check_parked(const std::chrono::steady_clock::time_point now)
            {
                return this->emu->synchronize([&] { return this->thread->is_parked(now, this->emu->process); });
            }

            bool check_parked()
            {
                return this->check_parked(this->emu->clock().steady_now());
            }

            handle store_event(const bool signaled)
            {
                event e{};
                e.type = SynchronizationEvent;
                e.set_signaled(signaled);
                return this->emu->process.events.store(std::move(e));
            }

            void stop_after(std::chrono::milliseconds duration)
            {
                const auto deadline = std::chrono::steady_clock::now() + duration;
                this->ui->on_pump = [this, deadline] {
                    if (std::chrono::steady_clock::now() >= deadline)
                    {
                        this->emu->stop();
                    }
                };
            }

            std::unique_ptr<windows_emulator> emu{};
            idle_ui_backend* ui{};
            emulator_thread* thread{};
        };
    }

    TEST_F(IdleSchedulerTest, PendingFileIoDoesNotBusyPoll)
    {
        this->create();
        const auto storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>>{this->emu->memory, storage}.write(
            {.Status = STATUS_PENDING, .Information = 0});
        this->thread->await_file_io = storage;
        this->stop_after(std::chrono::milliseconds(50));
        EXPECT_FALSE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_GT(this->ui->polls, 0u);
        EXPECT_LT(this->ui->polls, 1000u);
        EXPECT_EQ(this->thread->await_file_io, storage);
    }

    TEST_F(IdleSchedulerTest, PendingHostConditionDoesNotBusyPoll)
    {
        this->create();
        size_t polls{};
        this->thread->await_host_condition = [&polls] {
            ++polls;
            return false;
        };
        this->stop_after(std::chrono::milliseconds(50));
        EXPECT_FALSE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_GT(polls, 0u);
        EXPECT_LT(polls, 1000u);
    }

    TEST_F(IdleSchedulerTest, HostConditionMakesParkedThreadRunnable)
    {
        this->create();
        size_t polls{};
        this->thread->await_host_condition = [&polls] { return ++polls == 3; };
        EXPECT_TRUE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_EQ(polls, 3u);
        EXPECT_FALSE(this->thread->await_host_condition);
        EXPECT_EQ(STATUS_SUCCESS, this->emu->vcpu(0).x64_cpu().reg<uint64_t>(x86_register::rax));
    }

    // A host predicate cannot be saved: a thread parked on one comes back from a snapshot still parked, until the device
    // that parked it sets its condition again.
    TEST_F(IdleSchedulerTest, HostConditionWaitStaysParkedAcrossASnapshot)
    {
        this->create();
        this->thread->await_host_condition = [] { return false; };
        const auto thread_id = this->thread->id;

        utils::buffer_serializer snapshot{};
        this->emu->serialize(snapshot);
        utils::buffer_deserializer input{snapshot};
        this->emu->deserialize(input);

        auto* restored = this->emu->process.find_thread_by_id(thread_id);
        ASSERT_NE(restored, nullptr);
        EXPECT_FALSE(restored->await_host_condition);
        EXPECT_FALSE(this->emu->synchronize([&] { return restored->is_thread_ready(*this->emu); }));

        restored->await_host_condition = [] { return true; };
        EXPECT_TRUE(this->emu->synchronize([&] { return restored->is_thread_ready(*this->emu); }));
        EXPECT_FALSE(restored->awaits_restored_host_condition);
    }

    TEST_F(IdleSchedulerTest, FileCompletionMakesParkedThreadRunnable)
    {
        this->create();
        const auto storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
        const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> status{this->emu->memory, storage};
        status.write({.Status = STATUS_PENDING, .Information = 0});
        this->thread->await_file_io = storage;
        this->ui->on_pump = [status] { status.write({.Status = STATUS_SUCCESS, .Information = 0}); };
        EXPECT_TRUE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_FALSE(this->thread->await_file_io.has_value());
        EXPECT_EQ(STATUS_SUCCESS, this->emu->vcpu(0).x64_cpu().reg<uint64_t>(x86_register::rax));
    }

    TEST_F(IdleSchedulerTest, TimerMakesParkedThreadRunnable)
    {
        this->create();
        const auto deadline = this->emu->clock().steady_now() + std::chrono::milliseconds(20);
        this->thread->await_time = deadline;
        EXPECT_TRUE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_GE(this->emu->clock().steady_now(), deadline);
        EXPECT_FALSE(this->thread->await_time.has_value());
    }

    TEST_F(IdleSchedulerTest, RelativeTimeStillAdvancesWhileHostConditionIsPending)
    {
        this->create(true);
        const auto before = this->emu->clock().steady_now();
        this->thread->await_host_condition = [this, before] { return this->emu->clock().steady_now() > before; };
        EXPECT_TRUE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_GT(this->emu->get_executed_instructions(), 0u);
        EXPECT_FALSE(this->thread->await_host_condition);
    }

    TEST_F(IdleSchedulerTest, StopEndsParkedFileWait)
    {
#ifdef __EMSCRIPTEN__
        GTEST_SKIP() << "Threadless WebAssembly does not support cross-thread stop";
#else
        this->create();
        if (!this->emu->vcpu(0).cpu.is_stop_thread_safe())
        {
            GTEST_SKIP() << "Backend does not support cross-thread stop";
        }
        const auto storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
        emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>>{this->emu->memory, storage}.write(
            {.Status = STATUS_PENDING, .Information = 0});
        this->thread->await_file_io = storage;
        std::promise<void> parked;
        auto parked_future = parked.get_future();
        this->ui->on_pump = [this, &parked] {
            if (this->ui->polls == 1)
            {
                parked.set_value();
            }
        };
        auto result = std::async(std::launch::async, [this] { return this->emu->perform_thread_switch(this->emu->vcpu(0)); });
        const auto cleanup = utils::finally([this] { this->emu->stop(); });
        ASSERT_EQ(std::future_status::ready, parked_future.wait_for(std::chrono::seconds(2)));
        this->emu->stop();
        ASSERT_EQ(std::future_status::ready, result.wait_for(std::chrono::seconds(2)));
        EXPECT_FALSE(result.get());
#endif
    }

    TEST_F(IdleSchedulerTest, IdleScanPollsEachThreadOnceStartingAfterActive)
    {
        this->create();

        auto& threads = this->emu->process.threads;
        auto* second = threads.get(threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true}));
        auto* third = threads.get(threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true}));
        this->emu->vcpu(0).active_thread = second;

        std::string polls{};
        this->thread->await_host_condition = [&polls] {
            polls += 'a';
            return false;
        };
        second->await_host_condition = [&polls] {
            polls += 'b';
            return false;
        };
        third->await_host_condition = [&polls] {
            polls += 'c';
            return false;
        };
        this->ui->on_pump = [&polls, second] {
            polls += '|';
            second->await_host_condition = [] { return true; };
        };

        EXPECT_TRUE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_EQ(polls, "cab|ca");
        EXPECT_EQ(this->emu->vcpu(0).active_thread, second);
    }

    // A waiting thread keeps the objects it waits for between checks (handle_store::get_cached); each check still reads
    // their state as it is then.
    TEST_F(IdleSchedulerTest, ObjectWaitSeesAnEventSetAfterAnEarlierCheck)
    {
        this->create();
        const auto event_handle = this->store_event(false);
        this->thread->await_objects = {this->emu->process.reference_of(event_handle)};
        this->thread->await_any = true;

        EXPECT_FALSE(this->check_ready());
        this->emu->process.events.get(event_handle)->set_signaled(true);
        EXPECT_TRUE(this->check_ready());
        EXPECT_EQ(std::optional<NTSTATUS>{STATUS_WAIT_0}, this->thread->pending_status);
        EXPECT_FALSE(this->emu->process.events.get(event_handle)->is_signaled());
    }

    // What a wait keeps belongs to the handle it was found for: a wait that names another object in the same place reads
    // that object.
    TEST_F(IdleSchedulerTest, ObjectWaitOnAnotherHandleReadsItsObject)
    {
        this->create();
        const auto unsignaled = this->store_event(false);
        const auto signaled = this->store_event(true);
        this->thread->await_objects = {this->emu->process.reference_of(unsignaled)};
        this->thread->await_any = true;

        EXPECT_FALSE(this->check_ready());
        this->thread->await_objects = {this->emu->process.reference_of(signaled)};
        EXPECT_TRUE(this->check_ready());
        EXPECT_EQ(std::optional<NTSTATUS>{STATUS_WAIT_0}, this->thread->pending_status);
    }

    // A thread gone from its store terminated, so a wait for it ends, also when an earlier check found it running.
    TEST_F(IdleSchedulerTest, ObjectWaitForAThreadEndsOnceTheThreadIsGone)
    {
        this->create();
        auto& threads = this->emu->process.threads;
        const auto other = threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 12, true});
        this->thread->await_objects = {this->emu->process.reference_of(other)};
        this->thread->await_any = true;

        EXPECT_FALSE(this->check_ready());
        threads.get(other)->exit_status = STATUS_SUCCESS;
        threads.erase(other);
        ASSERT_EQ(nullptr, threads.get(other));
        EXPECT_TRUE(this->check_ready());
        EXPECT_EQ(std::optional<NTSTATUS>{STATUS_WAIT_0}, this->thread->pending_status);
    }

    // The scheduler passes a parked thread by without checking it, so each cause that can end its wait unparks it, and the
    // full check agrees that a parked thread is not ready.
    TEST_F(IdleSchedulerTest, AlertWaitIsParkedUntilItsAlert)
    {
        this->create();
        this->thread->waiting_for_alert = true;

        EXPECT_TRUE(this->check_parked());
        EXPECT_FALSE(this->check_ready());
        this->thread->alerted = true;
        EXPECT_FALSE(this->check_parked());
        EXPECT_TRUE(this->check_ready());
        EXPECT_EQ(std::optional<NTSTATUS>{STATUS_ALERTED}, this->thread->pending_status);
    }

    TEST_F(IdleSchedulerTest, DelayIsParkedUntilItIsDue)
    {
        this->create();
        const auto now = this->emu->clock().steady_now();
        this->thread->await_time = now + std::chrono::hours(1);

        EXPECT_TRUE(this->check_parked(now));
        EXPECT_FALSE(this->check_ready());
        EXPECT_FALSE(this->check_parked(now + std::chrono::hours(2)));
    }

    TEST_F(IdleSchedulerTest, AlertableDelayIsNotParkedOnceAnApcIsQueued)
    {
        this->create();
        this->thread->await_time = std::chrono::steady_clock::time_point::min();
        this->thread->apc_alertable = true;

        EXPECT_TRUE(this->check_parked());
        this->thread->pending_apcs.push_back({});
        EXPECT_FALSE(this->check_parked());
    }

    TEST_F(IdleSchedulerTest, PortWaitIsParkedUntilAPacketOrAClosedPort)
    {
        this->create();
        auto& ports = this->emu->process.io_completions;
        const auto port = ports.store(io_completion{});
        this->thread->await_io_completion = pending_io_completion_wait{.io_completion = this->emu->process.reference_of(port)};

        // Until a check has found the port, the wait is not parked.
        EXPECT_FALSE(this->check_parked());
        EXPECT_FALSE(this->check_ready());
        EXPECT_TRUE(this->check_parked());

        ports.get(port)->enqueue({});
        EXPECT_FALSE(this->check_parked());
        ports.get(port)->queue.clear();
        EXPECT_TRUE(this->check_parked());

        // Closing any port makes the next check look this one up again.
        ports.erase(ports.store(io_completion{}));
        EXPECT_FALSE(this->check_parked());
        EXPECT_FALSE(this->check_ready());
        EXPECT_TRUE(this->check_parked());
    }

    TEST_F(IdleSchedulerTest, ObjectWaitIsParkedOnItsObjectsListsUntilItsTimeIsUp)
    {
        this->create();
        const auto now = this->emu->clock().steady_now();
        this->thread->await_objects = {this->emu->process.reference_of(this->store_event(false))};
        this->thread->await_time = now + std::chrono::hours(1);

        EXPECT_FALSE(this->check_parked(now));
        EXPECT_FALSE(this->check_ready());
        EXPECT_TRUE(this->check_parked(now));
        EXPECT_FALSE(this->check_parked(now + std::chrono::hours(2)));
    }

    TEST_F(IdleSchedulerTest, ObjectWaitsForMessagesOrUnlistedObjectsAreNotParked)
    {
        this->create();
        const auto first = this->store_event(false);
        const auto second = this->store_event(false);

        this->thread->await_objects = {this->emu->process.reference_of(first), this->emu->process.reference_of(second)};
        this->thread->await_any = false;
        EXPECT_FALSE(this->check_ready());
        EXPECT_TRUE(this->check_parked());

        this->thread->await_any = true;
        EXPECT_FALSE(this->check_ready());
        EXPECT_TRUE(this->check_parked());

        this->thread->await_msg_mask = QS_ALLINPUT;
        EXPECT_FALSE(this->check_ready());
        EXPECT_FALSE(this->check_parked());

        this->thread->await_msg_mask.reset();
        this->thread->await_objects = {this->emu->process.reference_of(first),
                                       this->emu->process.reference_of(this->emu->process.timers.store(timer{}))};
        EXPECT_FALSE(this->check_ready());
        EXPECT_FALSE(this->check_parked());
        EXPECT_EQ(1u, this->emu->process.events.get(first)->waiters.size());
        EXPECT_TRUE(this->emu->process.events.get(second)->waiters.empty());
    }

    TEST_F(IdleSchedulerTest, AlertMakesParkedThreadRunnable)
    {
        this->create();
        this->thread->waiting_for_alert = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        this->ui->on_pump = [this, deadline] {
            this->thread->alerted = true;
            if (std::chrono::steady_clock::now() >= deadline)
            {
                this->emu->stop();
            }
        };

        EXPECT_TRUE(this->emu->perform_thread_switch(this->emu->vcpu(0)));
        EXPECT_FALSE(this->thread->waiting_for_alert);
        EXPECT_EQ(STATUS_ALERTED, this->emu->vcpu(0).x64_cpu().reg<uint64_t>(x86_register::rax));
    }

    TEST_F(IdleSchedulerTest, ContextAccessWaitsForAnInFlightRegisterTransfer)
    {
#ifdef __EMSCRIPTEN__
        GTEST_SKIP() << "Threadless WebAssembly does not support register transfers";
#else
        this->create();
        this->emu->process.default_register_set = this->emu->vcpu(0).cpu.save_registers();
        const auto other_handle =
            this->emu->process.threads.store(emulator_thread{this->emu->memory, this->emu->process, 0, 0, 0x100000, 0, 8, true});
        auto* other = this->emu->process.threads.get(other_handle);
        other->registers_in_transit = true;
        const auto storage = this->emu->memory.allocate_memory(0x1000, memory_permission::read_write);
        const emulator_object<CONTEXT64> context{this->emu->memory, storage};
        CONTEXT64 requested{};
        requested.ContextFlags = CONTEXT64_ALL;
        context.write(requested);
        const syscall_context call{
            .win_emu = *this->emu, .emu = this->emu->vcpu(0).cpu, .vcpu = this->emu->vcpu(0), .proc = this->emu->process};

        std::promise<void> access_started;
        auto started = access_started.get_future();
        bool transfer_finished{};
        auto transfer = std::async(std::launch::async, [&] {
            started.wait();
            this->emu->synchronize([&] {
                other->registers_in_transit = false;
                transfer_finished = true;
            });
        });

        this->emu->dispatch_on_cpu(this->emu->vcpu(0).cpu, [&] {
            access_started.set_value();
            EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtGetContextThread(call, other_handle, context));
            EXPECT_TRUE(transfer_finished);
        });
        transfer.get();
#endif
    }
}
