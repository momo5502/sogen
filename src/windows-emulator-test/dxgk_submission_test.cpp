#include "std_include.hpp"
#include "page_memory.hpp"
#include <bit>
#include <deque>

#if defined(_WIN64) && !defined(__MINGW64__)
#include <utils/win.hpp>
#include <winternl.h>

#include <d3dkmthk.h>
#endif

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiDdDDIGetDeviceState(const syscall_context& c, emulator_object<EMU_D3DKMT_GETDEVICESTATE> device_state);
    hdc handle_NtUserGetDC(const syscall_context& c, hwnd window);
    BOOL handle_NtUserUpdateLayeredWindow(const syscall_context& c, hwnd window, hdc destination_dc, emulator_object<POINT> destination,
                                          emulator_object<SIZE> size, hdc source_dc, emulator_object<POINT> source, COLORREF color_key,
                                          emulator_pointer blend, DWORD flags, emulator_pointer dirty_rect);
    COLORREF handle_NtGdiGetPixel(const syscall_context& c, hdc dc, int x, int y);
    NTSTATUS handle_NtGdiDdDDIDestroyDevice(const syscall_context& c, emulator_object<uint32_t> device_desc);
    NTSTATUS handle_NtGdiDdDDIQueryAdapterInfo(const syscall_context& c, emulator_object<EMU_D3DKMT_QUERYADAPTERINFO> query);
    NTSTATUS handle_NtGdiDdDDIEnumAdapters(const syscall_context& c, emulator_object<EMU_D3DKMT_ENUMADAPTERS> enum_adapters);
    NTSTATUS handle_NtGdiDdDDIEnumAdapters2(const syscall_context& c, emulator_object<EMU_D3DKMT_ENUMADAPTERS2> enum_adapters);
    NTSTATUS handle_NtGdiDdDDIPresent(const syscall_context& c, emulator_object<EMU_D3DKMT_PRESENT> present_desc);
    NTSTATUS handle_NtDCompositionCreateChannel(const syscall_context& c, emulator_pointer channel, emulator_object<uint32_t> size,
                                                emulator_pointer buffer);
    NTSTATUS handle_NtDCompositionDestroyChannel(const syscall_context& c, uint32_t channel_id);
    NTSTATUS handle_NtFreeVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                        emulator_object<uint64_t> region_size, uint32_t free_type);
    NTSTATUS handle_NtBindCompositionSurface(const syscall_context& c, handle surface_handle, uint32_t flags, uint32_t window_mode,
                                             uint8_t bind_flags, emulator_pointer binding_info, emulator_object<uint64_t> binding_id);
    NTSTATUS handle_NtDCompositionGetFrameStatistics(const syscall_context& c, emulator_pointer statistics, emulator_pointer details);
    NTSTATUS handle_NtUnBindCompositionSurface(const syscall_context& c, handle surface_handle, uint32_t flags);
    NTSTATUS handle_NtGdiDdDDIShareObjects(const syscall_context& c, uint32_t count, emulator_pointer objects,
                                           emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> attributes, ACCESS_MASK access,
                                           emulator_object<handle> shared_handle);
    NTSTATUS handle_NtClose(const syscall_context& c, handle object);
}

namespace sogen::test
{
#if defined(_WIN64) && !defined(__MINGW64__)
    static_assert(offsetof(EMU_D3DKMT_PRESENT_WITH_FLIP_TOKEN, PresentHistoryToken) == offsetof(::D3DKMT_PRESENT, PresentHistoryToken));
    static_assert(offsetof(EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX, Flip) == offsetof(::D3DKMT_PRESENTHISTORYTOKEN, Token.Flip));
    static_assert(offsetof(EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX, CompositionBindingId) ==
                  offsetof(::D3DKMT_PRESENTHISTORYTOKEN, CompositionBindingId));
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, FenceValue) ==
                  offsetof(::D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN, FenceValue));
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, hLogicalSurface) ==
                  offsetof(::D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN, hLogicalSurface));
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, hCompSurf) ==
                  offsetof(::D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN, hCompSurf));
#if defined(NTDDI_WIN11_GE) && WDK_NTDDI_VERSION >= NTDDI_WIN11_GE
    static_assert(offsetof(EMU_D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN_PREFIX, hSyncObject) ==
                  offsetof(::D3DKMT_FLIPMODEL_PRESENTHISTORYTOKEN, hSyncObject));
#endif
#endif

    namespace
    {
        class delayed_present_ui final : public ui_backend
        {
          public:
            using ui_backend::present_surface;

            void set_event_sink(event_sink /*sink*/) override
            {
            }

            void pump_events() override
            {
            }

            void present_surface(const hwnd window, const ui_present_request& request) override
            {
                this->last_present_window = window;
                this->presentations.push_back(request);
            }

            void complete_present()
            {
                ASSERT_FALSE(this->presentations.empty());
                auto request = std::move(this->presentations.front());
                this->presentations.pop_front();
                ASSERT_TRUE(request.completion);
                request.completion();
            }

            hwnd last_present_window{};
            std::deque<ui_present_request> presentations{};
        };

        windows_emulator make_emulator(std::unique_ptr<ui_backend> ui = std::make_unique<null_ui_backend>())
        {
            emulator_interfaces interfaces{};
            interfaces.ui = std::move(ui);
            interfaces.audio = std::make_unique<null_audio_backend>();
            interfaces.console = std::make_unique<null_console_backend>();
            interfaces.socket_factory = network::create_static_socket_factory();
            auto machine = create_x86_64_emulator_from_environment();
            const emulator_settings settings{.disable_logging = true,
                                             .intercept_kusd = !machine->guest_sees_host_shared_data(),
                                             .emulation_root = get_emulator_root(),
                                             .load_registry = false};
            return windows_emulator(std::move(machine), settings, emulator_callbacks{}, std::move(interfaces));
        }

        class DxgkFlipPresentTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                auto& proc = this->emu.process;
                auto& dxgk = proc.dxgk;
                this->storage = this->emu.memory.allocate_memory(0x4000, memory_permission::read_write);
                ASSERT_NE(0u, this->storage);
                this->device = dxgk.create_device();
                this->context_handle = dxgk.create_context(this->emu.memory, this->device, false);
                proc.user_handles.setup(false);
                const auto [created_window, window] = proc.windows.create(this->emu.memory);
                this->window_handle = created_window;
                window.handle = created_window.bits;
                window.host_surface_window = true;
                const auto resource = dxgk.create_resource();
                this->allocation =
                    dxgk.create_allocation(this->emu.memory, this->device, resource, 0x1000, {.width = 1, .height = 1, .pitch = 4});
                dxgk.record_resource_private_data(resource, {}, {}, true);
                this->resource_nt = this->share(resource);
                uint64_t gpu{};
                this->fence = dxgk.create_monitored_fence(this->emu.memory, this->device, 0, this->fence_address, gpu, true);
                this->fence_nt = this->share(this->fence);
                this->surface = proc.composition_surfaces.store(composition_surface{});
                ASSERT_EQ(STATUS_SUCCESS, this->bind(this->fence_nt));
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            handle share(const uint32_t object)
            {
                this->emu.memory.write_memory(this->storage, object);
                EXPECT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIShareObjects(this->context(), 1, this->storage, {this->emu.memory, 0},
                                                                                  0x20000, {this->emu.memory, this->storage + 8}));
                return this->emu.memory.read_memory<handle>(this->storage + 8);
            }

            NTSTATUS bind(const handle sync)
            {
                const auto address = this->storage + 0x1000;
                this->emu.memory.write_memory(address, std::array<std::byte, 0x520>{});
                this->emu.memory.write_memory(address, uint32_t{2});
                this->emu.memory.write_memory(address + 0xA4, uint32_t{1});
                this->emu.memory.write_memory(address + 0xA8, this->resource_nt);
                this->emu.memory.write_memory(address + 0x488, this->window_handle);
                this->emu.memory.write_memory(address + 0x498, sync);
                const emulator_object<uint64_t> id{this->emu.memory, this->storage + 0x1800};
                const auto status = syscalls::handle_NtBindCompositionSurface(this->context(), this->surface, 1, 0, 0, address, id);
                if (status == STATUS_SUCCESS)
                {
                    this->binding_id = id.read();
                }
                return status;
            }

            NTSTATUS present(const uint64_t value, const handle token_sync = {}, const std::optional<uint64_t> binding = {})
            {
                const auto syscall = this->context();
                const auto address = this->storage + 0x2000;
                const emulator_object<EMU_D3DKMT_PRESENT> present{syscall.emu, address};
                present.write({.hContext = this->context_handle,
                               .Padding0 = 0,
                               .hWindow = this->window_handle.bits,
                               .VidPnSourceId = 0,
                               .hSource = this->allocation,
                               .hDestination = 0,
                               .Color = 0,
                               .DstRect = {},
                               .SrcRect = {},
                               .SubRectCnt = 0,
                               .Padding1 = 0,
                               .pSrcSubRects = 0,
                               .PresentCount = 0,
                               .FlipInterval = 0,
                               .Flags = d3dkmt_present_redirected_flip,
                               .BroadcastContextCount = 0});
#if defined(_WIN64) && !defined(__MINGW64__)
                ::D3DKMT_PRESENTHISTORYTOKEN token{};
                auto& flip = token.Token.Flip;
                constexpr auto token_offset = offsetof(::D3DKMT_PRESENT, PresentHistoryToken);
#else
                EMU_D3DKMT_PRESENTHISTORYTOKEN_PREFIX token{};
                auto& flip = token.Flip;
                constexpr auto token_offset = offsetof(EMU_D3DKMT_PRESENT_WITH_FLIP_TOKEN, PresentHistoryToken);
#endif
                token.Model = static_cast<decltype(token.Model)>(2);
                token.CompositionBindingId = binding.value_or(this->binding_id);
                flip.FenceValue = value;
                flip.hLogicalSurface = this->surface.bits;
                flip.hSyncObject = std::bit_cast<decltype(flip.hSyncObject)>(token_sync.bits);
                syscall.emu.write_memory(address + token_offset, token);
                return syscalls::handle_NtGdiDdDDIPresent(syscall, present);
            }

            std::unique_ptr<delayed_present_ui> backend{std::make_unique<delayed_present_ui>()};
            delayed_present_ui* ui{this->backend.get()};
            windows_emulator emu{make_emulator(std::move(this->backend))};
            uint64_t storage{};
            uint32_t device{};
            uint32_t context_handle{};
            uint32_t allocation{};
            uint32_t fence{};
            uint64_t fence_address{};
            handle resource_nt{};
            handle fence_nt{};
            handle surface{};
            handle window_handle{};
            uint64_t binding_id{};
        };
    }

    TEST(DxgkSubmissionTest, CompositionChannelReturnsAnAlignedGuestBufferAndA32BitId)
    {
        auto win_emu = make_emulator();
        const syscall_context c{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = win_emu.process};
        const auto address = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, address);
        constexpr std::array<uint32_t, 6> inputs{0xABCD, 0x5678, 4095, 0x1234, 0, 0};
        win_emu.memory.write_memory(address, inputs);
        const auto create = [&](const uint64_t channel, const uint64_t size, const uint64_t buffer) {
            return syscalls::handle_NtDCompositionCreateChannel(c, channel, {win_emu.memory, size}, buffer);
        };
        EXPECT_EQ(STATUS_INVALID_PARAMETER, create(0, 1, address + 16));
        EXPECT_EQ(STATUS_INVALID_PARAMETER, create(address, 0, address + 16));
        EXPECT_EQ(STATUS_INVALID_PARAMETER, create(address, 1, 0));
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, create(address, 1, address + 16));
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, create(1, address + 8, 1));
        EXPECT_EQ(inputs, (win_emu.memory.read_memory<std::array<uint32_t, 6>>(address)));

        ASSERT_EQ(STATUS_SUCCESS, create(address, address + 8, address + 16));
        EXPECT_NE(0u, win_emu.memory.read_memory<uint32_t>(address));
        EXPECT_EQ(inputs[1], win_emu.memory.read_memory<uint32_t>(address + 4));
        EXPECT_EQ(4096u, win_emu.memory.read_memory<uint32_t>(address + 8));
        const auto buffer = win_emu.memory.read_memory<uint64_t>(address + 16);
        ASSERT_NE(0u, buffer);
        EXPECT_EQ(0u, buffer % 4096);
        EXPECT_TRUE(win_emu.memory.try_write_memory(buffer, inputs.data(), sizeof(inputs)));
    }

    TEST(DxgkSubmissionTest, CompositionBufferCannotBeFreedBeforeChannelDestruction)
    {
        auto win_emu = make_emulator();
        const syscall_context c{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = win_emu.process};
        auto& memory = win_emu.memory;
        const auto storage = memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, storage);
        const emulator_object<uint32_t> channel{memory, storage};
        const emulator_object<uint32_t> size{memory, channel.end()};
        const emulator_object<uint64_t> buffer{memory, size.end()};
        const emulator_object<uint64_t> release_size{memory, buffer.end()};
        size.write(0x1000);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtDCompositionCreateChannel(c, channel.value(), size, buffer.value()));

        const auto address = buffer.read();
        release_size.write(0);
        EXPECT_EQ(STATUS_UNABLE_TO_DELETE_SECTION,
                  syscalls::handle_NtFreeVirtualMemory(c, CURRENT_PROCESS, buffer, release_size, MEM_RELEASE));
        const emulator_object<uint32_t> command{memory, address};
        EXPECT_TRUE(command.try_write(1));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtDCompositionDestroyChannel(c, channel.read()));
        EXPECT_FALSE(memory.get_region_info(address).is_reserved);
    }

    TEST(DxgkSubmissionTest, FinishEventResetBeforeSchedulerPassStillCompletesSubmission)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();

        event start_event{};
        start_event.type = NotificationEvent;
        event finish_event{};
        finish_event.type = NotificationEvent;
        const auto start = proc.events.store(std::move(start_event));
        const auto finish = proc.events.store(std::move(finish_event));
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const std::array contexts{context};
        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(win_emu.memory, device, 0, cpu_address, gpu_address);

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
        const auto device = dxgk.create_device();
        const auto finish = proc.events.store(event{});
        const std::array contexts{dxgk.create_context(win_emu.memory, device, false)};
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
        const auto device = dxgk.create_device();
        const auto finish = proc.events.store(event{});
        auto& finish_event = *proc.events.get(finish);
        finish_event.type = SynchronizationEvent;
        const auto notification = proc.events.store(event{});
        const std::array contexts{dxgk.create_context(win_emu.memory, device, false)};
        const auto thread_handle = proc.threads.store(emulator_thread{win_emu.memory, proc, 0, 0, 0x100000, 0, 8, true});
        auto& waiter = *proc.threads.get(thread_handle);
        waiter.await_objects = {*proc.events.reference_of(finish)};
        waiter.await_any = true;
        waiter.resume_object_wait(win_emu);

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
        const auto device = dxgk.create_device();
        const auto finish = proc.events.store(event{});
        const auto notification = proc.events.store(event{});
        const auto context = dxgk.create_context(win_emu.memory, device, true);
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
        const std::array contexts{dxgk.create_context(win_emu.memory, device, false)};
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

    TEST(DxgkSubmissionTest, CrossDeviceWaitHoldsTheConsumerUntilEverySharedFenceIsReady)
    {
        auto win_emu = make_emulator();
        auto& dxgk = win_emu.process.dxgk;
        const auto producer_device = dxgk.create_device();
        const auto consumer_device = dxgk.create_device();
        const auto consumer = dxgk.create_context(win_emu.memory, consumer_device, false);
        const auto producer = dxgk.create_context(win_emu.memory, producer_device, false);
        uint64_t cpu{}, gpu{};
        const auto source = dxgk.create_monitored_fence(win_emu.memory, producer_device, 0, cpu, gpu);
        const auto shared = dxgk.open_shared_monitored_fence(source, consumer_device, cpu, gpu);
        const auto local = dxgk.create_monitored_fence(win_emu.memory, consumer_device, 0, cpu, gpu);
        const auto start = win_emu.process.events.store(event{});
        const auto finish = win_emu.process.events.store(event{});

        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_gpu(consumer, {{shared, 2}, {local, 1}}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(win_emu.process, std::array{consumer}, dxgk_state::submission_events{start, finish}));
        ASSERT_TRUE(dxgk.destroy_monitored_fence(win_emu, shared));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, std::array{producer}, {{source, 1}}, {}, false, false));
        dxgk.advance(win_emu);
        EXPECT_FALSE(win_emu.process.events.get(start)->is_signaled());
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(win_emu, {{local, 1}}, false));
        dxgk.advance(win_emu);
        EXPECT_FALSE(win_emu.process.events.get(start)->is_signaled());
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, std::array{producer}, {{source, 2}}, {}, false, false));
        dxgk.advance(win_emu);
        EXPECT_TRUE(win_emu.process.events.get(start)->is_signaled());
        win_emu.signal_event(*win_emu.process.events.get(finish));
        dxgk.advance(win_emu);
    }

    TEST(DxgkSubmissionTest, FrameStatisticsRequireACompositorConnectionAndLeaveOutputsUntouched)
    {
        auto win_emu = make_emulator();
        const syscall_context c{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = win_emu.process};
        const auto statistics = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, statistics);
        const auto details = statistics + 40;
        std::array<uint8_t, 60> outputs{};
        outputs.fill(0xA5);
        win_emu.memory.write_memory(statistics, outputs);
        EXPECT_EQ(STATUS_INVALID_PARAMETER, syscalls::handle_NtDCompositionGetFrameStatistics(c, 0, details));
        EXPECT_EQ(outputs, win_emu.memory.read_memory<decltype(outputs)>(statistics));
        EXPECT_EQ(STATUS_ACCESS_DENIED, syscalls::handle_NtDCompositionGetFrameStatistics(c, statistics, details));
        EXPECT_EQ(outputs, win_emu.memory.read_memory<decltype(outputs)>(statistics));
        EXPECT_EQ(STATUS_ACCESS_DENIED, syscalls::handle_NtDCompositionGetFrameStatistics(c, statistics, 0));
        EXPECT_EQ(outputs, win_emu.memory.read_memory<decltype(outputs)>(statistics));
    }

    TEST(DxgkSubmissionTest, RedirectedFlipCopiesPixelsAfterWarpCompletion)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const std::array contexts{context};
        const auto start = proc.events.store(event{});
        const auto finish = proc.events.store(event{});
        const auto allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 1, .height = 1, .pitch = 4});
        ASSERT_NE(0u, allocation);
        const auto backing = dxgk.get_allocation(allocation)->backing_memory;

        proc.user_handles.setup(false);
        auto [window_handle, win] = proc.windows.create(win_emu.memory);
        win.handle = static_cast<hwnd>(window_handle.bits);
        win.host_surface_window = true;

        constexpr uint32_t present_count_valid = 0x1000;
        const dxgk_state::present_request request{
            .window_handle = window_handle.bits,
            .source_handle = allocation,
            .flags = d3dkmt_present_redirected_flip | present_count_valid,
        };

        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.start = start, .completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        ASSERT_TRUE(dxgk.destroy_allocation(win_emu.memory, allocation));
        dxgk.advance(win_emu);
        EXPECT_TRUE(proc.events.get(start)->is_signaled());
        EXPECT_TRUE(proc.gdi_window_surfaces.empty());

        constexpr uint32_t pixel = 0xFF123456;
        win_emu.memory.write_memory(backing, pixel);
        win_emu.signal_event(*proc.events.get(finish));
        dxgk.advance(win_emu);
        const auto surface = proc.gdi_window_surfaces.find(static_cast<uint32_t>(window_handle.bits));
        ASSERT_NE(proc.gdi_window_surfaces.end(), surface);
        ASSERT_EQ(1u, surface->second.pixels.size());
        EXPECT_EQ(pixel, surface->second.pixels[0]);
        uint32_t retired{};
        EXPECT_FALSE(win_emu.memory.try_read_memory(backing, &retired, sizeof(retired)));
    }

    TEST(DxgkSubmissionTest, RetiringSharedAliasPresentReleasesSourceBacking)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto source_device = dxgk.create_device();
        const auto target_device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, target_device, false);
        const std::array contexts{context};
        const auto start = proc.events.store(event{});
        const auto finish = proc.events.store(event{});
        const auto original =
            dxgk.create_allocation(win_emu.memory, source_device, dxgk.create_resource(), 0x1000, {.width = 1, .height = 1, .pitch = 4});
        ASSERT_NE(0u, original);
        const auto backing = dxgk.get_allocation(original)->backing_memory;
        const auto alias = dxgk.open_shared_allocation(original, target_device, dxgk.create_resource());
        ASSERT_NE(0u, alias);

        proc.user_handles.setup(false);
        auto [window_handle, win] = proc.windows.create(win_emu.memory);
        win.handle = static_cast<hwnd>(window_handle.bits);
        win.host_surface_window = true;

        constexpr uint32_t present_count_valid = 0x1000;
        const dxgk_state::present_request request{
            .window_handle = window_handle.bits,
            .source_handle = alias,
            .flags = d3dkmt_present_redirected_flip | present_count_valid,
        };
        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.start = start, .completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        ASSERT_TRUE(dxgk.destroy_allocation(win_emu.memory, original));
        ASSERT_TRUE(dxgk.destroy_allocation(win_emu.memory, alias));

        constexpr uint32_t pixel = 0xFF123456;
        win_emu.memory.write_memory(backing, pixel);
        uint32_t retained{};
        ASSERT_TRUE(win_emu.memory.try_read_memory(backing, &retained, sizeof(retained)));
        EXPECT_EQ(pixel, retained);
        dxgk.advance(win_emu);
        EXPECT_TRUE(proc.events.get(start)->is_signaled());
        EXPECT_TRUE(proc.gdi_window_surfaces.empty());

        win_emu.signal_event(*proc.events.get(finish));
        dxgk.advance(win_emu);
        const auto surface = proc.gdi_window_surfaces.find(static_cast<uint32_t>(window_handle.bits));
        ASSERT_NE(proc.gdi_window_surfaces.end(), surface);
        ASSERT_EQ(1u, surface->second.pixels.size());
        EXPECT_EQ(pixel, surface->second.pixels[0]);
        uint32_t retired{};
        EXPECT_FALSE(win_emu.memory.try_read_memory(backing, &retired, sizeof(retired)));
    }

    TEST(DxgkSubmissionTest, DiscardingSharedAliasPresentReleasesSourceBacking)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto source_device = dxgk.create_device();
        const auto target_device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, target_device, false);
        const std::array contexts{context};
        const auto start = proc.events.store(event{});
        const auto finish = proc.events.store(event{});
        const auto original =
            dxgk.create_allocation(win_emu.memory, source_device, dxgk.create_resource(), 0x1000, {.width = 1, .height = 1, .pitch = 4});
        ASSERT_NE(0u, original);
        const auto backing = dxgk.get_allocation(original)->backing_memory;
        const auto alias = dxgk.open_shared_allocation(original, target_device, dxgk.create_resource());
        ASSERT_NE(0u, alias);

        proc.user_handles.setup(false);
        auto [window_handle, win] = proc.windows.create(win_emu.memory);
        win.handle = static_cast<hwnd>(window_handle.bits);
        win.host_surface_window = true;

        constexpr uint32_t present_count_valid = 0x1000;
        const dxgk_state::present_request request{
            .window_handle = window_handle.bits,
            .source_handle = alias,
            .flags = d3dkmt_present_redirected_flip | present_count_valid,
        };
        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.start = start, .completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        ASSERT_TRUE(dxgk.destroy_allocation(win_emu.memory, original));
        ASSERT_TRUE(dxgk.destroy_allocation(win_emu.memory, alias));

        constexpr uint32_t pixel = 0xFF123456;
        win_emu.memory.write_memory(backing, pixel);
        uint32_t retained{};
        ASSERT_TRUE(win_emu.memory.try_read_memory(backing, &retained, sizeof(retained)));
        EXPECT_EQ(pixel, retained);
        dxgk.advance(win_emu);
        EXPECT_TRUE(proc.events.get(start)->is_signaled());
        EXPECT_TRUE(proc.gdi_window_surfaces.empty());

        ASSERT_TRUE(dxgk.destroy_device(win_emu, target_device));
        uint32_t retired{};
        EXPECT_FALSE(win_emu.memory.try_read_memory(backing, &retired, sizeof(retired)));
        EXPECT_TRUE(proc.gdi_window_surfaces.empty());
    }

    TEST_F(DxgkFlipPresentTest, OrdinaryFlipCompletesBoundFenceInsteadOfTokenSynchronizationObject)
    {
        auto& proc = this->emu.process;
        auto& dxgk = proc.dxgk;
        uint64_t unrelated_address{}, gpu{};
        const auto unrelated = dxgk.create_monitored_fence(this->emu.memory, this->device, 0, unrelated_address, gpu, true);
        const auto unrelated_nt = this->share(unrelated);
        uint64_t token_value = 0x100000002;
        for (const auto token_sync : std::array{handle{}, unrelated_nt})
        {
            const auto previous = this->emu.memory.read_memory<uint64_t>(this->fence_address);
            ASSERT_EQ(STATUS_SUCCESS, this->present(token_value, token_sync));
            ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_gpu(this->context_handle, {{this->fence, token_value - 1}}));
            const auto ready = proc.events.store(event{});
            ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(this->emu, std::array{this->context_handle}, {}, ready, false, false));
            dxgk.advance(this->emu);
            EXPECT_FALSE(proc.events.get(ready)->is_signaled());
            EXPECT_EQ(previous, this->emu.memory.read_memory<uint64_t>(this->fence_address));
            this->ui->complete_present();
            this->emu.synchronize([&] { this->emu.apply_pending_guest_completions(); });
            dxgk.advance(this->emu);
            EXPECT_EQ(token_value - 1, this->emu.memory.read_memory<uint64_t>(this->fence_address));
            EXPECT_TRUE(proc.events.get(ready)->is_signaled());
            EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(unrelated_address));
            ++token_value;
        }
    }

    TEST_F(DxgkFlipPresentTest, ChildFrameOutsideParentCompletesWithoutPresenting)
    {
        auto& proc = this->emu.process;
        const auto [parent_handle, parent] = proc.windows.create(this->emu.memory);
        parent.handle = parent_handle.bits;
        parent.host_surface_window = true;
        parent.style = WS_VISIBLE;
        parent.width = 1;
        parent.height = 1;

        auto& child = *proc.windows.get(this->window_handle);
        child.parent_handle = parent.handle;
        child.style = WS_CHILD | WS_VISIBLE;
        child.x = -1;
        child.width = 2;
        child.height = 1;

        semaphore present_limit{};
        present_limit.max_count = 1;
        const auto semaphore_handle = proc.semaphores.store(std::move(present_limit));
        auto& binding = proc.composition_surfaces.get(this->surface)->binding;
        binding.present_limit_semaphore = proc.retain_object(semaphore_handle).value();

        ASSERT_EQ(STATUS_SUCCESS, this->present(2));
        EXPECT_TRUE(this->ui->presentations.empty());
        EXPECT_EQ(1u, proc.semaphores.get(semaphore_handle)->current_count);
        EXPECT_EQ(1u, this->emu.memory.read_memory<uint64_t>(this->fence_address));
    }

    TEST_F(DxgkFlipPresentTest, DroppedAndDiscardedPresentsCompleteTheirCapturedBoundFence)
    {
        auto& proc = this->emu.process;
        auto& dxgk = proc.dxgk;
        const auto observer = dxgk.create_device();
        uint64_t cpu{}, gpu{}, blocked_cpu{};
        const auto shared = dxgk.open_shared_monitored_fence(this->fence, observer, cpu, gpu);
        ASSERT_NE(0u, shared);
        auto& window = *proc.windows.get(this->window_handle);
        window.host_surface_window = false;
        ASSERT_EQ(STATUS_SUCCESS, this->present(2));
        EXPECT_EQ(1u, this->emu.memory.read_memory<uint64_t>(cpu));

        window.host_surface_window = true;
        const auto blocked = dxgk.create_monitored_fence(this->emu.memory, this->device, 0, blocked_cpu, gpu);
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_gpu(this->context_handle, {{blocked, 1}}));
        ASSERT_EQ(STATUS_SUCCESS, this->present(3));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnBindCompositionSurface(this->context(), this->surface, 0));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), this->fence_nt));
        dxgk.advance(this->emu);
        EXPECT_EQ(1u, this->emu.memory.read_memory<uint64_t>(cpu));
        ASSERT_TRUE(dxgk.destroy_device(this->emu, this->device));
        EXPECT_TRUE(this->ui->presentations.empty());
        EXPECT_EQ(2u, this->emu.memory.read_memory<uint64_t>(cpu));
        ASSERT_TRUE(dxgk.destroy_monitored_fence(this->emu, shared));
        uint64_t value{};
        EXPECT_FALSE(this->emu.memory.try_read_memory(cpu, &value, sizeof(value)));
        EXPECT_FALSE(this->emu.memory.try_read_memory(blocked_cpu, &value, sizeof(value)));
    }

    TEST_F(DxgkFlipPresentTest, BindingAndQueuedFenceReferencesSurviveHandleCloseAndSnapshot)
    {
        auto& proc = this->emu.process;
        auto& dxgk = proc.dxgk;
        ASSERT_TRUE(dxgk.destroy_monitored_fence(this->emu, this->fence));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtUnBindCompositionSurface(this->context(), this->surface, 0));
        ASSERT_EQ(STATUS_SUCCESS, this->bind(this->fence_nt));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), this->fence_nt));

        utils::buffer_serializer bound{};
        dxgk.serialize(bound);
        bound.write(proc.composition_surfaces);
        utils::buffer_deserializer restore_bound{bound};
        dxgk.deserialize(restore_bound);
        restore_bound.read(proc.composition_surfaces);

        uint64_t blocked_cpu{}, gpu{};
        const auto blocked = dxgk.create_monitored_fence(this->emu.memory, this->device, 0, blocked_cpu, gpu);
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_gpu(this->context_handle, {{blocked, 1}}));
        constexpr uint64_t value = 0x100000002;
        ASSERT_EQ(STATUS_SUCCESS, this->present(value));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), this->surface));

        utils::buffer_serializer queued{};
        dxgk.serialize(queued);
        utils::buffer_deserializer restore_queued{queued};
        dxgk.deserialize(restore_queued);
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(this->fence_address));
        const auto observer = dxgk.create_device();
        uint64_t cpu{};
        const auto shared = dxgk.open_shared_monitored_fence(this->fence, observer, cpu, gpu);
        ASSERT_NE(0u, shared);
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(this->emu, {{blocked, 1}}, false));
        dxgk.advance(this->emu);
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(cpu));
        this->emu.prepare_serialization();
        EXPECT_EQ(value - 1, this->emu.memory.read_memory<uint64_t>(cpu));
        this->ui->complete_present();
        this->emu.synchronize([&] { this->emu.apply_pending_guest_completions(); });
        EXPECT_EQ(value - 1, this->emu.memory.read_memory<uint64_t>(cpu));
        ASSERT_TRUE(dxgk.destroy_monitored_fence(this->emu, shared));
        uint64_t retired{};
        EXPECT_FALSE(this->emu.memory.try_read_memory(cpu, &retired, sizeof(retired)));
    }

    TEST_F(DxgkFlipPresentTest, FenceValuesZeroAndOneDoNotSignalOrUnderflow)
    {
        this->emu.process.windows.get(this->window_handle)->host_surface_window = false;
        for (const uint64_t value : {0, 1})
        {
            ASSERT_EQ(STATUS_SUCCESS, this->present(value));
            EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(this->fence_address));
        }
        ASSERT_EQ(STATUS_SUCCESS, this->present(2));
        EXPECT_EQ(1u, this->emu.memory.read_memory<uint64_t>(this->fence_address));
    }

    TEST_F(DxgkFlipPresentTest, StaleBindingAndMismatchedWindowCannotSignalReplacementFence)
    {
        auto& proc = this->emu.process;
        auto& dxgk = proc.dxgk;
        uint64_t blocked_cpu{}, blocked_gpu{};
        const auto blocked = dxgk.create_monitored_fence(this->emu.memory, this->device, 0, blocked_cpu, blocked_gpu);
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_gpu(this->context_handle, {{blocked, 1}}));
        ASSERT_EQ(STATUS_SUCCESS, this->present(4));
        proc.windows.get(this->window_handle)->host_surface_window = false;
        const auto stale_binding = this->binding_id;
        uint64_t replacement_cpu{}, gpu{};
        const auto replacement = dxgk.create_monitored_fence(this->emu.memory, this->device, 0, replacement_cpu, gpu, true);
        const auto replacement_nt = this->share(replacement);
        ASSERT_EQ(STATUS_SUCCESS, this->bind(replacement_nt));
        ASSERT_NE(stale_binding, this->binding_id);
        ASSERT_EQ(STATUS_SUCCESS, this->present(7, this->fence_nt, stale_binding));
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(replacement_cpu));
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(this->fence_address));

        const auto original_window = this->window_handle;
        const auto [other_handle, other_window] = proc.windows.create(this->emu.memory);
        other_window.handle = other_handle.bits;
        this->window_handle = other_handle;
        ASSERT_EQ(STATUS_SUCCESS, this->present(7));
        EXPECT_EQ(0u, this->emu.memory.read_memory<uint64_t>(replacement_cpu));
        this->window_handle = original_window;
        ASSERT_EQ(STATUS_SUCCESS, this->present(7));
        EXPECT_EQ(6u, this->emu.memory.read_memory<uint64_t>(replacement_cpu));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(this->emu, {{blocked, 1}}, false));
        dxgk.advance(this->emu);
        EXPECT_EQ(3u, this->emu.memory.read_memory<uint64_t>(this->fence_address));
        EXPECT_EQ(6u, this->emu.memory.read_memory<uint64_t>(replacement_cpu));
    }

    TEST(DxgkSubmissionTest, QueuedPresentClipsAndScalesCapturedSourceSubrectangles)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 4, .height = 1, .pitch = 16});
        ASSERT_NE(0u, allocation);
        const auto backing = dxgk.get_allocation(allocation)->backing_memory;
        win_emu.memory.write_memory(backing, std::array<uint32_t, 4>{1, 2, 3, 4});

        proc.user_handles.setup(false);
        auto [window_handle, win] = proc.windows.create(win_emu.memory);
        win.handle = static_cast<hwnd>(window_handle.bits);
        win.host_surface_window = true;
        win.width = 7;
        win.height = 1;
        auto& surface = proc.gdi_window_surfaces[static_cast<uint32_t>(win.handle)];
        surface.width = 7;
        surface.height = 1;
        surface.pixels.assign(7, 9);

        const syscall_context syscall{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = proc};
        const auto address = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        const emulator_object<EMU_D3DKMT_PRESENT> desc{syscall.emu, address};
        const auto rects = address + 0x800;
        win_emu.memory.write_memory(
            rects, std::array<RECT, 2>{{{.left = 0, .top = 0, .right = 2, .bottom = 1}, {.left = 3, .top = 0, .right = 5, .bottom = 1}}});
        desc.write({.hContext = context,
                    .Padding0 = 0,
                    .hWindow = window_handle.bits,
                    .VidPnSourceId = 0,
                    .hSource = allocation,
                    .hDestination = 0,
                    .Color = 0,
                    .DstRect = {.left = -1, .top = 0, .right = 7, .bottom = 1},
                    .SrcRect = {.left = 0, .top = 0, .right = 4, .bottom = 1},
                    .SubRectCnt = 2,
                    .Padding1 = 0,
                    .pSrcSubRects = rects,
                    .PresentCount = 0,
                    .FlipInterval = 0,
                    .Flags = 0x10001 | 0x40 | 0x80,
                    .BroadcastContextCount = 0});
        const auto finish = proc.events.store(event{});
        const std::array contexts{context};
        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIPresent(syscall, desc));
        win_emu.memory.write_memory(rects, std::array<RECT, 2>{});
        win_emu.signal_event(*proc.events.get(finish));
        dxgk.advance(win_emu);
        EXPECT_EQ((std::vector<uint32_t>{2, 2, 2, 9, 9, 4, 4}), surface.pixels);
    }

    TEST(DxgkSubmissionTest, PartialPresentRepaintsEveryPixelSamplingDirtySource)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 3, .height = 3, .pitch = 12});
        ASSERT_NE(0u, allocation);
        win_emu.memory.write_memory(dxgk.get_allocation(allocation)->backing_memory, std::array<uint32_t, 9>{1, 2, 3, 4, 5, 6, 7, 8, 9});

        proc.user_handles.setup(false);
        const auto [window_handle, win] = proc.windows.create(win_emu.memory);
        win.handle = static_cast<hwnd>(window_handle.bits);
        win.host_surface_window = true;
        win.width = 4;
        win.height = 4;
        auto& surface = proc.gdi_window_surfaces[static_cast<uint32_t>(win.handle)];
        surface.width = 4;
        surface.height = 4;
        surface.pixels.assign(16, 9);

        const dxgk_state::present_request request{.window_handle = win.handle,
                                                  .source_handle = allocation,
                                                  .flags = d3dkmt_present_redirected_flip | 0x40,
                                                  .destination_right = 4,
                                                  .destination_bottom = 4,
                                                  .source_rects = {{.left = 0, .top = 0, .right = 1, .bottom = 1}}};
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        EXPECT_EQ((std::vector<uint32_t>{1, 1, 9, 9, 1, 1, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9}), surface.pixels);
    }

    TEST(DxgkSubmissionTest, ParentPresentReplaysOnlyPixelsPresentedByChild)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto parent_allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 4, .height = 1, .pitch = 16});
        const auto child_allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 3, .height = 1, .pitch = 12});
        ASSERT_NE(0u, parent_allocation);
        ASSERT_NE(0u, child_allocation);
        const auto parent_backing = dxgk.get_allocation(parent_allocation)->backing_memory;
        const auto child_backing = dxgk.get_allocation(child_allocation)->backing_memory;

        proc.user_handles.setup(false);
        const auto [parent_handle, parent] = proc.windows.create(win_emu.memory);
        parent.handle = parent_handle.bits;
        parent.host_surface_window = true;
        parent.style = WS_VISIBLE;
        parent.width = 4;
        parent.height = 1;

        const auto [child_handle, child] = proc.windows.create(win_emu.memory);
        child.handle = child_handle.bits;
        child.parent_handle = parent.handle;
        child.host_surface_window = true;
        child.style = WS_CHILD | WS_VISIBLE;
        child.x = 1;
        child.width = 3;
        child.height = 1;

        const dxgk_state::present_request parent_request{
            .window_handle = parent.handle, .source_handle = parent_allocation, .flags = d3dkmt_present_redirected_flip};
        dxgk_state::present_request child_request{.window_handle = child.handle,
                                                  .source_handle = child_allocation,
                                                  .flags = d3dkmt_present_redirected_flip,
                                                  .source_rects = {{.left = 0, .top = 0, .right = 1, .bottom = 1}}};

        win_emu.memory.write_memory(parent_backing, std::array<uint32_t, 4>{9, 9, 9, 9});
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, parent_request));
        const auto& parent_surface = proc.gdi_window_surfaces.at(static_cast<uint32_t>(parent.handle));

        win_emu.memory.write_memory(child_backing, std::array<uint32_t, 3>{1, 2, 3});
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, child_request));
        EXPECT_EQ((std::vector<uint32_t>{9, 1, 9, 9}), parent_surface.pixels);

        child_request.source_rects = {{.left = 2, .top = 0, .right = 3, .bottom = 1}};
        win_emu.memory.write_memory(child_backing, std::array<uint32_t, 3>{0, 0, 3});
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, child_request));
        win_emu.memory.write_memory(parent_backing, std::array<uint32_t, 4>{4, 4, 4, 4});
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, parent_request));
        EXPECT_EQ((std::vector<uint32_t>{4, 1, 4, 3}), parent_surface.pixels);

        child.ex_style |= WS_EX_LAYERED;
        constexpr hdc source_dc = 1;
        constexpr DWORD ulw_opaque = 4;
        proc.gdi_dc_states[source_dc].selected_bitmap = 2;
        proc.gdi_bitmap_surfaces[2] = {.width = 3, .height = 1, .pixels = {5, 6, 7}};
        const syscall_context syscall{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = proc};
        ASSERT_TRUE(syscalls::handle_NtUserUpdateLayeredWindow(syscall, child.handle, 0, {win_emu.memory}, {win_emu.memory}, source_dc,
                                                               {win_emu.memory}, 0, 0, ulw_opaque, 0));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, parent_request));
        EXPECT_EQ((std::vector<uint32_t>{4, 5, 6, 7}), parent_surface.pixels);
    }

    TEST(DxgkSubmissionTest, ChildPresentPreservesSmallerRootFrameAndFillsExposedClient)
    {
        auto win_emu = create_sample_emulator();
        win_emu.setup_process_if_necessary();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 2, .height = 2, .pitch = 8});
        ASSERT_NE(0u, allocation);
        const auto backing = dxgk.get_allocation(allocation)->backing_memory;

        const auto [root_handle, root] = proc.windows.create(win_emu.memory);
        root.handle = static_cast<hwnd>(root_handle.bits);
        root.style = WS_VISIBLE;
        root.host_surface_window = true;
        root.width = 4;
        root.height = 4;
        root.class_key = u"Root";
        proc.classes[root.class_key].wnd_class.hbrBackground = 16; // COLOR_BTNFACE + 1

        const auto [child_handle, child] = proc.windows.create(win_emu.memory);
        child.handle = static_cast<hwnd>(child_handle.bits);
        child.parent_handle = root.handle;
        child.style = WS_CHILD | WS_VISIBLE;
        child.host_surface_window = true;
        child.x = 1;
        child.y = 1;
        child.width = 2;
        child.height = 2;

        dxgk_state::present_request request{
            .window_handle = root.handle,
            .source_handle = allocation,
            .flags = d3dkmt_present_redirected_flip,
        };
        win_emu.memory.write_memory(backing, std::array<uint32_t, 4>{0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFFFFFFFF});
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        request.window_handle = child.handle;
        win_emu.memory.write_memory(backing, std::array<uint32_t, 4>{0xFF123456, 0xFF123456, 0xFF123456, 0xFF123456});
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));

        const syscall_context syscall{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = proc};
        const auto dc = syscalls::handle_NtUserGetDC(syscall, root.handle);
        ASSERT_NE(0u, dc);
        EXPECT_EQ(0x000000FFu, syscalls::handle_NtGdiGetPixel(syscall, dc, 0, 0));
        EXPECT_EQ(0x0000FF00u, syscalls::handle_NtGdiGetPixel(syscall, dc, 1, 0));
        EXPECT_EQ(0x00FF0000u, syscalls::handle_NtGdiGetPixel(syscall, dc, 0, 1));
        EXPECT_EQ(0x00563412u, syscalls::handle_NtGdiGetPixel(syscall, dc, 1, 1));
        EXPECT_EQ(0x00563412u, syscalls::handle_NtGdiGetPixel(syscall, dc, 2, 2));
        EXPECT_EQ(0x00F0F0F0u, syscalls::handle_NtGdiGetPixel(syscall, dc, 2, 0));
        EXPECT_EQ(0x00F0F0F0u, syscalls::handle_NtGdiGetPixel(syscall, dc, 0, 2));
    }

    TEST(DxgkSubmissionTest, RedirectedFlipCompositesChildPixelsIntoParentSurface)
    {
        auto ui = std::make_unique<delayed_present_ui>();
        auto* const present_ui = ui.get();
        auto win_emu = make_emulator(std::move(ui));
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 2, .height = 1, .pitch = 8});
        ASSERT_NE(0u, allocation);
        const auto backing = dxgk.get_allocation(allocation)->backing_memory;

        proc.user_handles.setup(false);
        const auto [parent_handle, parent] = proc.windows.create(win_emu.memory);
        parent.handle = static_cast<hwnd>(parent_handle.bits);
        parent.style = WS_VISIBLE;
        parent.host_surface_window = true;
        parent.width = 4;
        parent.height = 3;
        auto& parent_surface = proc.gdi_window_surfaces[static_cast<uint32_t>(parent_handle.bits)];
        parent_surface.width = 4;
        parent_surface.height = 3;
        constexpr uint32_t background = 0xFFABCDEF;
        parent_surface.pixels.assign(12, background);

        const auto [child_handle, child] = proc.windows.create(win_emu.memory);
        child.handle = static_cast<hwnd>(child_handle.bits);
        child.parent_handle = static_cast<hwnd>(parent_handle.bits);
        child.style = WS_CHILD | WS_VISIBLE;
        child.host_surface_window = true;
        child.x = 1;
        child.y = 1;
        child.width = 2;
        child.height = 1;
        ASSERT_FALSE(proc.is_surface_root(child));

        constexpr std::array<uint32_t, 2> pixels{0xFF123456, 0xFF654321};
        win_emu.memory.write_memory(backing, pixels);
        constexpr uint32_t present_count_valid = 0x1000;
        const dxgk_state::present_request request{
            .window_handle = child_handle.bits,
            .source_handle = allocation,
            .flags = d3dkmt_present_redirected_flip | present_count_valid,
        };
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        ASSERT_EQ(1u, present_ui->presentations.size());
        EXPECT_EQ(static_cast<hwnd>(parent_handle.bits), present_ui->last_present_window);
        EXPECT_EQ(4, present_ui->presentations.front().surface.width);
        EXPECT_EQ(3, present_ui->presentations.front().surface.height);
        const auto surface = proc.gdi_window_surfaces.find(static_cast<uint32_t>(parent_handle.bits));
        ASSERT_NE(proc.gdi_window_surfaces.end(), surface);
        EXPECT_EQ(4u, surface->second.width);
        EXPECT_EQ(3u, surface->second.height);
        ASSERT_EQ(12u, surface->second.pixels.size());
        for (size_t index = 0; index < 12; ++index)
        {
            const auto expected = index == 5 ? pixels[0] : index == 6 ? pixels[1] : background;
            EXPECT_EQ(expected, surface->second.pixels[index]) << index;
        }

        child.x = -1;
        child.y = 2;
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        ASSERT_EQ(2u, present_ui->presentations.size());
        EXPECT_EQ(pixels[1], surface->second.pixels[8]);
        EXPECT_EQ(background, surface->second.pixels[9]);
    }

    TEST(DxgkSubmissionTest, RedirectedFlipClipsNestedChildToVisibleAncestorsAndFrontSiblings)
    {
        auto ui = std::make_unique<delayed_present_ui>();
        auto* const present_ui = ui.get();
        auto win_emu = make_emulator(std::move(ui));
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 6, .height = 1, .pitch = 24});
        ASSERT_NE(0u, allocation);
        constexpr std::array<uint32_t, 6> pixels{1, 2, 3, 4, 5, 6};
        win_emu.memory.write_memory(dxgk.get_allocation(allocation)->backing_memory, pixels);

        proc.user_handles.setup(false);
        const auto add_window = [&](window* parent, const RECT rect) -> window& {
            const auto [handle, win] = proc.windows.create(win_emu.memory);
            win.handle = static_cast<hwnd>(handle.bits);
            win.style = WS_VISIBLE;
            win.host_surface_window = true;
            win.x = rect.left;
            win.y = rect.top;
            win.width = rect.right - rect.left;
            win.height = rect.bottom - rect.top;
            win.guest.access([&](USER_WINDOW& guest) {
                guest.hWnd = handle.bits;
                if (parent)
                {
                    win.parent_handle = parent->handle;
                    win.style |= WS_CHILD;
                    parent->guest.access([&](USER_WINDOW& parent_guest) {
                        guest.spwndNext = parent_guest.spwndChild;
                        parent_guest.spwndChild = win.guest.value();
                    });
                }
            });
            return win;
        };
        auto& root = add_window(nullptr, {0, 0, 8, 3});
        auto& parent = add_window(&root, {2, 1, 6, 2});
        add_window(&parent, {0, 0, 4, 1});
        auto& child = add_window(&parent, {-1, 0, 5, 1});
        add_window(&parent, {1, 0, 2, 1});
        add_window(&root, {4, 1, 5, 2});
        auto& surface = proc.gdi_window_surfaces[static_cast<uint32_t>(root.handle)];
        surface.width = 8;
        surface.height = 3;
        constexpr uint32_t background = 0xFFABCDEF;
        surface.pixels.assign(24, background);

        semaphore limit{};
        limit.max_count = 3;
        const auto semaphore_handle = proc.semaphores.store(std::move(limit));
        const auto composition = proc.composition_surfaces.store(composition_surface{});
        auto& binding = proc.composition_surfaces.get(composition)->binding;
        binding.window = child.handle;
        binding.present_limit_semaphore = proc.retain_object(proc.reference_of(semaphore_handle)).value();
        const dxgk_state::present_request request{
            .window_handle = child.handle,
            .source_handle = allocation,
            .flags = d3dkmt_present_redirected_flip,
        };

        const auto original = surface.pixels;
        for (auto* hidden : {&child, &parent, &root})
        {
            hidden->style &= ~WS_VISIBLE;
            ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request, composition));
            EXPECT_TRUE(present_ui->presentations.empty());
            EXPECT_EQ(original, surface.pixels);
            hidden->style |= WS_VISIBLE;
        }
        EXPECT_EQ(3u, proc.semaphores.get(semaphore_handle)->current_count);
        proc.release_object(binding.present_limit_semaphore);

        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request));
        ASSERT_EQ(1u, present_ui->presentations.size());
        EXPECT_EQ(root.handle, present_ui->last_present_window);
        auto expected = original;
        expected[10] = pixels[1];
        expected[13] = pixels[4];
        EXPECT_EQ(expected, surface.pixels);

        const auto root_allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 8, .height = 3, .pitch = 32});
        ASSERT_NE(0u, root_allocation);
        const auto root_backing = dxgk.get_allocation(root_allocation)->backing_memory;
        std::array<uint32_t, 24> next_frame{};
        next_frame.fill(0xFF112233);
        win_emu.memory.write_memory(root_backing, next_frame);
        win_emu.memory.write_memory(dxgk.get_allocation(allocation)->backing_memory, std::array<uint32_t, 6>{});
        const dxgk_state::present_request root_request{
            .window_handle = root.handle, .source_handle = root_allocation, .flags = d3dkmt_present_redirected_flip};
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, root_request));
        expected.assign(next_frame.begin(), next_frame.end());
        expected[10] = pixels[1];
        expected[13] = pixels[4];
        EXPECT_EQ(expected, surface.pixels);

        parent.style &= ~WS_VISIBLE;
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, root_request));
        EXPECT_TRUE(std::ranges::equal(next_frame, surface.pixels));
    }

    TEST(DxgkSubmissionTest, FlipModelPresentReleasesBoundSemaphoreForSeparatePresentAllocation)
    {
        auto ui = std::make_unique<delayed_present_ui>();
        auto* const present_ui = ui.get();
        auto win_emu = make_emulator(std::move(ui));
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        const auto context = dxgk.create_context(win_emu.memory, device, false);
        const auto resource = dxgk.create_resource();
        const auto allocation = dxgk.create_allocation(win_emu.memory, device, resource, 0x1000, {.width = 1, .height = 1, .pitch = 4});
        ASSERT_NE(0u, allocation);
        const auto present_allocation =
            dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {.width = 1, .height = 1, .pitch = 4});
        ASSERT_NE(0u, present_allocation);

        semaphore present_limit{};
        present_limit.max_count = 2;
        const auto semaphore_handle = proc.semaphores.store(std::move(present_limit));
        const auto semaphore_reference = proc.reference_of(semaphore_handle);

        proc.user_handles.setup(false);
        const auto [window_handle, win] = proc.windows.create(win_emu.memory);
        win.handle = static_cast<hwnd>(window_handle.bits);
        win.host_surface_window = true;

        const auto shared_handle = proc.dxgk_shared_objects.store(dxgk_shared_object{});
        const auto composition = proc.composition_surfaces.store(composition_surface{});
        const syscall_context syscall{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = proc};
        const auto binding_info = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, binding_info);
        const emulator_object<uint64_t> binding_id{syscall.emu, binding_info + 0x800};
        binding_id.write(0xFFFFFFFFFFFFFFFF);
        syscall.emu.write_memory<uint32_t>(binding_info, 2);
        syscall.emu.write_memory<uint32_t>(binding_info + 0xA4, 1);
        syscall.emu.write_memory(binding_info + 0xA8, shared_handle);
        syscall.emu.write_memory(binding_info + 0x488, window_handle.bits);
        syscall.emu.write_memory(binding_info + 0x490, semaphore_handle);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtBindCompositionSurface(syscall, composition, 1, 0, 0, binding_info, binding_id));
        EXPECT_EQ(2u, syscall.emu.read_memory<uint32_t>(binding_info));

        constexpr uint32_t present_count_valid = 0x1000;
        const dxgk_state::present_request request{.window_handle = window_handle.bits,
                                                  .source_handle = present_allocation,
                                                  .vsync = true,
                                                  .flags = d3dkmt_present_redirected_flip | present_count_valid,
                                                  .composition_binding_id = binding_id.read()};

        ASSERT_TRUE(proc.semaphores.erase(semaphore_handle));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, request, composition));
        auto next_request = request;
        next_request.vsync = false;
        ASSERT_EQ(STATUS_SUCCESS, dxgk.present(win_emu, context, next_request, composition));
        ASSERT_EQ(2u, present_ui->presentations.size());
        EXPECT_EQ(std::optional{true}, present_ui->presentations.front().vsync);
        auto* surface = proc.composition_surfaces.get(composition);
        ASSERT_NE(nullptr, surface);
        proc.release_object(surface->binding.present_limit_semaphore);
        surface->binding = {};
        ASSERT_NE(nullptr, proc.get_object_as<semaphore>(semaphore_reference));
        EXPECT_EQ(0u, proc.get_object_as<semaphore>(semaphore_reference)->current_count);

        win_emu.synchronize([&] { win_emu.apply_pending_guest_completions(); });
        EXPECT_EQ(0u, proc.get_object_as<semaphore>(semaphore_reference)->current_count);

        const auto thread_handle = proc.threads.store(emulator_thread{win_emu.memory, proc, 0, 0, 0x100000, 0, 8, true});
        auto& waiter = *proc.threads.get(thread_handle);
        waiter.await_objects = {semaphore_reference};
        waiter.await_any = true;
        ASSERT_FALSE(win_emu.synchronize([&] { return waiter.is_thread_ready(win_emu); }));

        auto observer = *proc.retain_object(semaphore_reference);
        present_ui->complete_present();
        EXPECT_FALSE(waiter.pending_status.has_value());
        win_emu.synchronize([&] { win_emu.apply_pending_guest_completions(); });
        EXPECT_EQ(STATUS_WAIT_0, waiter.pending_status);
        EXPECT_EQ(0u, proc.get_object_as<semaphore>(semaphore_reference)->current_count);
        EXPECT_EQ(std::optional{false}, present_ui->presentations.front().vsync);
        present_ui->complete_present();
        win_emu.synchronize([&] { win_emu.apply_pending_guest_completions(); });
        EXPECT_EQ(1u, proc.get_object_as<semaphore>(semaphore_reference)->current_count);
        proc.release_object(observer);
        EXPECT_EQ(nullptr, proc.get_object_as<semaphore>(semaphore_reference));
    }

    TEST(DxgkSubmissionTest, SnapshotSettlesInFlightGuestCompletionOnce)
    {
        auto win_emu = make_emulator();
        semaphore limit{};
        limit.max_count = 2;
        const auto handle = win_emu.process.semaphores.store(std::move(limit));
        auto complete = win_emu.defer_guest_completion([handle](process_context& proc) { proc.semaphores.get(handle)->release(1); });

        win_emu.prepare_serialization();
        EXPECT_EQ(1u, win_emu.process.semaphores.get(handle)->current_count);

        complete();
        win_emu.synchronize([&] { win_emu.apply_pending_guest_completions(); });
        EXPECT_EQ(1u, win_emu.process.semaphores.get(handle)->current_count);
    }

    TEST(DxgkFenceTest, DestroyingOneDevicePreservesTheOtherDevicesPendingWork)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto first = dxgk.create_device();
        const auto second = dxgk.create_device();
        ASSERT_NE(first, second);

        const auto context = dxgk.create_context(win_emu.memory, second, false);
        const std::array contexts{context};
        const auto finish = proc.events.store(event{});
        const auto first_waiter = proc.events.store(event{});
        const auto second_waiter = proc.events.store(event{});
        const auto paging = dxgk.create_paging_queue(win_emu.memory, second);
        const auto allocation = dxgk.create_allocation(win_emu.memory, second, dxgk.create_resource(), 0x1000, {});
        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(win_emu.memory, second, 0, cpu_address, gpu_address);
        handle internal_event{};

        ASSERT_EQ(STATUS_SUCCESS, dxgk.can_make_resident(paging.handle, std::span{&allocation, 1}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.submit(proc, contexts, dxgk_state::submission_events{.completion = finish}));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.signal_from_gpu(win_emu, contexts, {{fence, 1}}, {}, false, false));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, first, {{fence, 1}}, false, first_waiter, internal_event));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, second, {{fence, 1}}, false, second_waiter, internal_event));
        dxgk.advance(win_emu);

        ASSERT_TRUE(dxgk.destroy_device(win_emu, first));
        EXPECT_TRUE(proc.events.get(first_waiter)->is_signaled());
        EXPECT_FALSE(proc.events.get(second_waiter)->is_signaled());
        EXPECT_EQ(STATUS_SUCCESS, dxgk.can_make_resident(paging.handle, std::span{&allocation, 1}));

        win_emu.signal_event(*proc.events.get(finish));
        dxgk.advance(win_emu);
        EXPECT_TRUE(proc.events.get(second_waiter)->is_signaled());
        EXPECT_EQ(1u, win_emu.memory.read_memory<uint64_t>(cpu_address));

        ASSERT_TRUE(dxgk.destroy_device(win_emu, second));
        EXPECT_EQ(STATUS_INVALID_HANDLE, dxgk.can_make_resident(paging.handle, std::span{&allocation, 1}));
    }

    TEST(DxgkFenceTest, CompletedFenceSatisfiesCpuWaitImmediately)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(win_emu.memory, device, 10, cpu_address, gpu_address);
        const auto notification = proc.events.store(event{});
        handle internal_event{};

        ASSERT_NE(0u, fence);
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, device, {{fence, 5}}, false, notification, internal_event));
        EXPECT_TRUE(proc.events.get(notification)->is_signaled());
        EXPECT_EQ(0u, internal_event.bits);

        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, device, {{fence, 10}}, false, {}, internal_event));
        EXPECT_EQ(0u, internal_event.bits);
    }

    TEST(DxgkFenceTest, DestroyingFenceRundownsWaitAnyAndReevaluatesWaitAll)
    {
        auto win_emu = make_emulator();
        auto& proc = win_emu.process;
        auto& dxgk = proc.dxgk;
        const auto device = dxgk.create_device();
        uint64_t closed_address{};
        uint64_t live_address{};
        uint64_t gpu_address{};
        const auto closed = dxgk.create_monitored_fence(win_emu.memory, device, 0, closed_address, gpu_address);
        const auto live = dxgk.create_monitored_fence(win_emu.memory, device, 0, live_address, gpu_address);
        const auto wait_any = proc.events.store(event{});
        const auto wait_all = proc.events.store(event{});
        handle internal_event{};

        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, device, {{closed, 1}, {live, 1}}, true, wait_any, internal_event));
        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, device, {{closed, 1}, {live, 1}}, false, wait_all, internal_event));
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
        device_state.write({.hDevice = device, .StateType = 1, .State = 0});
        device_desc.write(device);
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIGetDeviceState(context, device_state));
        EXPECT_EQ(1u, device_state.read().ExecutionState);

        uint64_t cpu_address{};
        uint64_t gpu_address{};
        const auto fence = dxgk.create_monitored_fence(win_emu.memory, device, 0, cpu_address, gpu_address);
        const auto paging = dxgk.create_paging_queue(win_emu.memory, device);
        const auto allocation = dxgk.create_allocation(win_emu.memory, device, dxgk.create_resource(), 0x1000, {});
        ASSERT_NE(0u, allocation);
        const auto allocation_address = dxgk.get_allocation(allocation)->backing_memory;
        const auto notification = proc.events.store(event{});
        handle internal_event{};

        ASSERT_EQ(STATUS_SUCCESS, dxgk.wait_from_cpu(win_emu, device, {{fence, 1}}, false, notification, internal_event));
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
        const auto paging = dxgk.create_paging_queue(win_emu.memory, device);
        ASSERT_NE(0u, paging.handle);

        ASSERT_TRUE(dxgk.destroy_paging_queue(win_emu, paging.handle));
        handle internal_event{};
        EXPECT_EQ(STATUS_INVALID_PARAMETER, dxgk.wait_from_cpu(win_emu, device, {{paging.fence, 0}}, false, {}, internal_event));
        EXPECT_EQ(0u, win_emu.memory.read_memory<uint64_t>(paging.fence_address));

        const auto next = dxgk.create_paging_queue(win_emu.memory, device);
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
        const auto device = dxgk.create_device();
        uint64_t first_address{};
        uint64_t second_address{};
        uint64_t gpu_address{};
        const auto first = dxgk.create_monitored_fence(win_emu.memory, device, 3, first_address, gpu_address);
        const auto second = dxgk.create_monitored_fence(win_emu.memory, device, 11, second_address, gpu_address);

        const std::vector<dxgk_state::fence_point> points{{.handle = first, .value = 4}, {.handle = second, .value = 7}};
        EXPECT_EQ(STATUS_INVALID_PARAMETER, dxgk.signal_from_cpu(win_emu, points, false));
        EXPECT_EQ(3u, win_emu.memory.read_memory<uint64_t>(first_address));
        EXPECT_EQ(11u, win_emu.memory.read_memory<uint64_t>(second_address));

        EXPECT_EQ(STATUS_SUCCESS, dxgk.signal_from_cpu(win_emu, points, true));
        EXPECT_EQ(4u, win_emu.memory.read_memory<uint64_t>(first_address));
        EXPECT_EQ(7u, win_emu.memory.read_memory<uint64_t>(second_address));
    }

    TEST(DxgkAllocationTest, ExhaustedAddressSpaceDoesNotPublishAnAllocation)
    {
        page_memory backend{0x30000};
        memory_manager memory{backend};
        dxgk_state dxgk;
        const auto device = dxgk.create_device();
        const auto end = memory.get_maximum_allocation_address() + 1;
        ASSERT_TRUE(memory.allocate_memory(MIN_ALLOCATION_ADDRESS, static_cast<size_t>(end - MIN_ALLOCATION_ADDRESS),
                                           memory_permission::read_write, true));

        const auto handle = dxgk.create_allocation(memory, device, dxgk.create_resource(), 0x1000, {});
        EXPECT_EQ(0u, handle);
        EXPECT_EQ(nullptr, dxgk.get_allocation(handle));
    }

    TEST(DxgkAdapterTest, LegacyAndSizedEnumerationReportTheSameAdapterIdentities)
    {
        auto win_emu = make_emulator();
        const syscall_context context{.win_emu = win_emu, .emu = win_emu.vcpu(0).cpu, .vcpu = win_emu.vcpu(0), .proc = win_emu.process};
        const auto address = win_emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, address);
        const emulator_object<EMU_D3DKMT_ENUMADAPTERS> legacy{context.emu, address};
        const emulator_object<EMU_D3DKMT_ENUMADAPTERS2> sized{context.emu, address + 0x200};
        const emulator_object<EMU_D3DKMT_ADAPTERINFO> adapters{context.emu, address + 0x400};

        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIEnumAdapters(context, legacy));
        sized.write({});
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIEnumAdapters2(context, sized));
        const auto capacity = sized.read().NumAdapters;
        ASSERT_LE(capacity, D3DKMT_MAX_ENUM_ADAPTERS);
        sized.write({.NumAdapters = capacity, .pAdapters = adapters.value()});
        ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtGdiDdDDIEnumAdapters2(context, sized));

        const auto result = legacy.read();
        ASSERT_EQ(result.NumAdapters, sized.read().NumAdapters);
        ASSERT_GT(result.NumAdapters, 0u);
        ASSERT_LE(result.NumAdapters, capacity);
        for (UINT32 i = 0; i < result.NumAdapters; ++i)
        {
            const auto adapter = adapters.read(i);
            EXPECT_EQ(result.Adapters[i].AdapterLuid.LowPart, adapter.AdapterLuid.LowPart);
            EXPECT_EQ(result.Adapters[i].AdapterLuid.HighPart, adapter.AdapterLuid.HighPart);
        }
    }

}
