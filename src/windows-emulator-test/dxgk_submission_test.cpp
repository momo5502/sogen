#include "std_include.hpp"
#include "page_memory.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiDdDDIGetDeviceState(const syscall_context& c, emulator_object<EMU_D3DKMT_GETDEVICESTATE> device_state);
    NTSTATUS handle_NtGdiDdDDIDestroyDevice(const syscall_context& c, emulator_object<uint32_t> device_desc);
    NTSTATUS handle_NtGdiDdDDIQueryAdapterInfo(const syscall_context& c, emulator_object<EMU_D3DKMT_QUERYADAPTERINFO> query);
}

namespace sogen::test
{
    namespace
    {
        windows_emulator make_emulator()
        {
            emulator_interfaces interfaces{};
            interfaces.ui = std::make_unique<null_ui_backend>();
            interfaces.audio = std::make_unique<null_audio_backend>();
            interfaces.console = std::make_unique<null_console_backend>();
            interfaces.socket_factory = network::create_static_socket_factory();
            return windows_emulator(
                create_x86_64_emulator_from_environment(),
                emulator_settings{.disable_logging = true, .emulation_root = get_emulator_root(), .load_registry = false},
                emulator_callbacks{}, std::move(interfaces));
        }
    }

    TEST(DxgkSubmissionTest, FinishEventResetBeforeSchedulerPassStillCompletesSubmission)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;

        event start_event{};
        start_event.type = NotificationEvent;
        event finish_event{};
        finish_event.type = NotificationEvent;
        const auto start = proc.events.store(std::move(start_event));
        const auto finish = proc.events.store(std::move(finish_event));
        const auto context = dxgk.create_context(win_emu.memory, false);
        const std::array contexts{context};
        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(win_emu.memory, 0, cpu_address, gpu_address);

        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.start = start, .completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, contexts, {{.handle = fence, .value = 42}}, {}, false, false));
        dxgk.advance(win_emu);
        ASSERT_TRUE(proc.events.get(start)->is_signaled());
        EXPECT_EQ(0u, win_emu.memory.read_memory<uint64_t>(cpu_address));

        auto& finish_object = *proc.events.get(finish);
        win_emu.signal_event(finish_object);
        EXPECT_TRUE(finish_object.set_signaled(false));
        ASSERT_FALSE(finish_object.is_signaled());
        EXPECT_EQ(0u, win_emu.memory.read_memory<uint64_t>(cpu_address));

        dxgk.advance(win_emu);
        EXPECT_EQ(42u, win_emu.memory.read_memory<uint64_t>(cpu_address));
    }

    TEST(DxgkSubmissionTest, FinishEventWithoutStartCanSignalBeforeFirstSchedulerPass)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto finish = proc.events.store(event{});
        const std::array contexts{dxgk.create_context(win_emu.memory, false)};
        const auto notification = proc.events.store(event{});

        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, contexts, {}, notification, false, false));

        auto& finish_object = *proc.events.get(finish);
        win_emu.signal_event(finish_object);
        finish_object.set_signaled(false);
        dxgk.advance(win_emu);

        EXPECT_TRUE(proc.events.get(notification)->is_signaled());
    }

    TEST(DxgkSubmissionTest, OrdinaryWaiterCanTakeAutoResetSignalBeforeDxgk)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto finish = proc.events.store(event{});
        auto& finish_event = *proc.events.get(finish);
        finish_event.type = SynchronizationEvent;
        const auto notification = proc.events.store(event{});
        const std::array contexts{dxgk.create_context(win_emu.memory, false)};
        const auto thread_handle = proc.threads.store(emulator_thread{win_emu.memory, proc, 0, 0, 0x100000, 0, 8, true});
        auto& waiter = *proc.threads.get(thread_handle);
        waiter.await_objects = {*proc.events.reference_of(finish)};
        waiter.await_any = true;

        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, contexts, {}, notification, false, false));
        dxgk.advance(win_emu);

        win_emu.signal_event(finish_event);
        dxgk.advance(win_emu);
        EXPECT_EQ(STATUS_WAIT_0, waiter.pending_status);
        EXPECT_FALSE(proc.events.get(notification)->is_signaled());

        win_emu.signal_event(finish_event);
        dxgk.advance(win_emu);
        EXPECT_TRUE(proc.events.get(notification)->is_signaled());
    }

    TEST(DxgkSubmissionTest, ClosingContextDrainsAcceptedWork)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto finish = proc.events.store(event{});
        const auto notification = proc.events.store(event{});
        const auto context = dxgk.create_context(win_emu.memory, true);
        const auto command_buffer = dxgk.get_submission_buffers(context)->command_buffer.address;
        const std::array contexts{context};

        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, contexts, {}, notification, false, false));
        dxgk.advance(win_emu);

        handle closed{};
        ASSERT_TRUE(dxgk.destroy_context(win_emu, context, closed));
        ASSERT_NE(0u, closed.bits);
        EXPECT_FALSE(proc.events.get(closed)->is_signaled());
        EXPECT_EQ(STATUS_INVALID_HANDLE, dxgk.submit(proc, contexts, dxgk_state::submission_events{}));
        uint32_t command{};
        EXPECT_TRUE(win_emu.memory.try_read_memory(command_buffer, &command, sizeof(command)));
        EXPECT_FALSE(proc.events.get(notification)->is_signaled());

        win_emu.signal_event(*proc.events.get(finish));
        dxgk.advance(win_emu);
        EXPECT_TRUE(proc.events.get(notification)->is_signaled());
        EXPECT_TRUE(proc.events.get(closed)->is_signaled());
        EXPECT_FALSE(win_emu.memory.try_read_memory(command_buffer, &command, sizeof(command)));
    }

    TEST(DxgkSubmissionTest, DiscardingDeviceWorkReleasesAWaitingWarpWorker)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const std::array contexts{dxgk.create_context(win_emu.memory, false)};
        const auto started_finish = proc.events.store(event{});
        const auto pending_start = proc.events.store(event{});
        const auto notification = proc.events.store(event{});

        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.completion = started_finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.start = pending_start}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, contexts, {}, notification, false, false));
        dxgk.advance(win_emu);
        EXPECT_FALSE(proc.events.get(pending_start)->is_signaled());

        ASSERT_TRUE(dxgk.destroy_device(win_emu, device));
        EXPECT_TRUE(proc.events.get(pending_start)->is_signaled());
        EXPECT_FALSE(proc.events.get(notification)->is_signaled());
    }

    TEST(DxgkSubmissionTest, VirtualSubmitAndGpuSignalRequireAContext)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        const auto notification = proc.events.store(event{});

        EXPECT_EQ(STATUS_INVALID_PARAMETER, proc.dxgk.submit(proc, {}, dxgk_state::submission_events{.start = notification}));
        EXPECT_EQ(STATUS_INVALID_PARAMETER, proc.dxgk.signal_from_gpu(win_emu, {}, {}, notification, false, false));
        EXPECT_FALSE(proc.events.get(notification)->is_signaled());
    }

    TEST(DxgkFenceTest, CompletedFenceSatisfiesCpuWaitImmediately)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = proc.dxgk.create_monitored_fence(win_emu.memory, 10, cpu_address, gpu_address);
        const auto notification = proc.events.store(event{});
        handle internal_event{};

        ASSERT_NE(0u, fence);
        ASSERT_EQ(STATUS_SUCCESS, proc.dxgk.wait_from_cpu(win_emu, {{fence, 5}}, false, notification, internal_event));
        EXPECT_TRUE(proc.events.get(notification)->is_signaled());
        EXPECT_EQ(0u, internal_event.bits);

        ASSERT_EQ(STATUS_SUCCESS, proc.dxgk.wait_from_cpu(win_emu, {{fence, 10}}, false, {}, internal_event));
        EXPECT_EQ(0u, internal_event.bits);
    }

    TEST(DxgkFenceTest, DestroyingFenceRundownsWaitAnyAndReevaluatesWaitAll)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        uint64_t closed_address{};
        uint64_t live_address{};
        uint64_t gpu_address{};
        const auto closed = dxgk.create_monitored_fence(win_emu.memory, 0, closed_address, gpu_address);
        const auto live = dxgk.create_monitored_fence(win_emu.memory, 0, live_address, gpu_address);
        const auto wait_any = proc.events.store(event{});
        const auto wait_all = proc.events.store(event{});
        handle internal_event{};

        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, {{closed, 1}, {live, 1}}, true, wait_any, internal_event));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, {{closed, 1}, {live, 1}}, false, wait_all, internal_event));
        ASSERT_TRUE(dxgk.destroy_monitored_fence(win_emu, closed));
        EXPECT_TRUE(proc.events.get(wait_any)->is_signaled());
        EXPECT_FALSE(proc.events.get(wait_all)->is_signaled());
        uint64_t value{};
        EXPECT_FALSE(win_emu.memory.try_read_memory(closed_address, &value, sizeof(value)));

        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(win_emu, {{live, 1}}, false));
        EXPECT_TRUE(proc.events.get(wait_all)->is_signaled());
    }

    TEST(DxgkFenceTest, DeviceDestroyCompletesWaitAndReleasesDeviceBacking)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        dxgk.properties_set = true;
        const auto device = dxgk.create_device();
        const syscall_context context{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = proc};
        const auto storage = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, storage);
        const emulator_object<EMU_D3DKMT_GETDEVICESTATE> device_state{context.emu, storage};
        const emulator_object<uint32_t> device_desc{context.emu, storage + sizeof(EMU_D3DKMT_GETDEVICESTATE)};
        device_state.write({.hDevice = device, .StateType = 1});
        device_desc.write(device);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIGetDeviceState(context, device_state));

        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(win_emu.memory, 0, cpu_address, gpu_address);
        const auto paging = dxgk.create_paging_queue(win_emu.memory);
        const auto allocation = dxgk.create_allocation(win_emu.memory, dxgk.create_resource(), 0x1000, {});
        ASSERT_NE(0u, allocation);
        const auto allocation_address = dxgk.get_allocation(allocation)->backing_memory;
        const auto notification = proc.events.store(event{});
        handle internal_event{};

        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, {{fence, 1}}, false, notification, internal_event));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIDestroyDevice(context, device_desc));
        EXPECT_EQ(STATUS_INVALID_PARAMETER, syscalls::handle_NtGdiDdDDIGetDeviceState(context, device_state));
        EXPECT_TRUE(proc.events.get(notification)->is_signaled());
        EXPECT_FALSE(dxgk.has_device(device));
        EXPECT_TRUE(dxgk.properties_set);
        EXPECT_EQ(nullptr, dxgk.get_allocation(allocation));

        uint64_t value{};
        for (const auto address : {cpu_address, paging.fence_address, allocation_address})
        {
            EXPECT_FALSE(win_emu.memory.try_read_memory(address, &value, sizeof(value)));
        }
        EXPECT_NE(device, dxgk.create_device());
    }

    TEST(DxgkFenceTest, PagingQueueClosesFenceWithoutReusingItsMapping)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto paging = dxgk.create_paging_queue(win_emu.memory);
        ASSERT_NE(0u, paging.handle);

        ASSERT_TRUE(dxgk.destroy_paging_queue(win_emu, paging.handle));
        handle internal_event{};
        EXPECT_EQ(STATUS_INVALID_PARAMETER, dxgk.wait_from_cpu(win_emu, {{paging.fence, 0}}, false, {}, internal_event));
        EXPECT_EQ(0u, win_emu.memory.read_memory<uint64_t>(paging.fence_address));

        const auto next = dxgk.create_paging_queue(win_emu.memory);
        ASSERT_NE(0u, next.handle);
        EXPECT_NE(paging.handle, next.handle);
        EXPECT_NE(paging.fence, next.fence);
        EXPECT_NE(paging.fence_address, next.fence_address);
        EXPECT_EQ(0u, win_emu.memory.read_memory<uint64_t>(next.fence_address));

        ASSERT_TRUE(dxgk.destroy_device(win_emu, device));
        uint64_t value{};
        EXPECT_FALSE(win_emu.memory.try_read_memory(paging.fence_address, &value, sizeof(value)));
    }

    TEST(DxgkFenceTest, RejectedCpuRewindLeavesTheWholeBatchUnchanged)
    {
        auto win_emu = make_emulator();
        auto& dxgk = win_emu.process.dxgk;
        uint64_t first_address{};
        uint64_t second_address{};
        uint64_t gpu_address{};
        const auto first = dxgk.create_monitored_fence(win_emu.memory, 3, first_address, gpu_address);
        const auto second = dxgk.create_monitored_fence(win_emu.memory, 11, second_address, gpu_address);

        const std::vector<dxgk_state::fence_point> points{{first, 4}, {second, 7}};
        EXPECT_EQ(STATUS_INVALID_PARAMETER, dxgk.signal_from_cpu(win_emu, points, false));
        EXPECT_EQ(3u, win_emu.memory.read_memory<uint64_t>(first_address));
        EXPECT_EQ(11u, win_emu.memory.read_memory<uint64_t>(second_address));

        EXPECT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(win_emu, points, true));
        EXPECT_EQ(4u, win_emu.memory.read_memory<uint64_t>(first_address));
        EXPECT_EQ(7u, win_emu.memory.read_memory<uint64_t>(second_address));
    }

    TEST(DxgkAllocationTest, ExhaustedAddressSpaceDoesNotPublishAnAllocation)
    {
        page_memory backend;
        memory_manager memory{backend};
        dxgk_state dxgk;
        const auto end = memory.get_maximum_allocation_address() + 1;
        ASSERT_TRUE(memory.allocate_memory(MIN_ALLOCATION_ADDRESS, static_cast<size_t>(end - MIN_ALLOCATION_ADDRESS),
                                           memory_permission::read_write, true));

        const auto handle = dxgk.create_allocation(memory, dxgk.create_resource(), 0x1000, {});
        EXPECT_EQ(0u, handle);
        EXPECT_EQ(nullptr, dxgk.get_allocation(handle));
    }

    TEST(DxgkAdapterTest, UmdFilenameQueryPreservesInputSelector)
    {
        auto win_emu = make_emulator();
        const syscall_context context{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = win_emu.process};
        const auto address = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, address);
        const emulator_object<EMU_D3DKMT_QUERYADAPTERINFO> query{context.emu, address};
        const emulator_object<EMU_D3DKMT_UMDFILENAMEINFO> filename{context.emu, address + sizeof(EMU_D3DKMT_QUERYADAPTERINFO)};
        query.write({.hAdapter = 0x400001C0,
                     .Type = KMTQAITYPE::KMTQAITYPE_UMDRIVERNAME,
                     .pPrivateDriverData = filename.value(),
                     .PrivateDriverDataSize = sizeof(EMU_D3DKMT_UMDFILENAMEINFO)});

        for (const unsigned version : {0u, 1u, 2u, 3u})
        {
            filename.write({.Version = version});
            ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIQueryAdapterInfo(context, query));
            const auto result = filename.read();
            EXPECT_EQ(version, result.Version);
            EXPECT_EQ(u"d3d10warp.dll"sv, std::u16string_view(result.UmdFileName));
        }
    }
}
