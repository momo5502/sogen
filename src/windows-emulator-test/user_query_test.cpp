#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtGdiInit(const syscall_context& c);
    uint64_t handle_NtGdiCreatePen(const syscall_context& c, uint32_t style, uint32_t width, uint32_t color);
    uint32_t handle_NtGdiDeleteObjectApp(const syscall_context& c, uint32_t handle_value);
    DWORD handle_NtUserGetGuiResources(const syscall_context& c, handle process, DWORD flags);
    BOOL handle_NtUserGetWindowDisplayAffinity(const syscall_context& c, hwnd window, emulator_object<DWORD> affinity);
    BOOL handle_NtUserShowOwnedPopups(const syscall_context& c, hwnd owner, BOOL show);
    BOOL handle_NtUserGetCurrentInputMessageSource(const syscall_context& c, emulator_pointer source);
    BOOL handle_NtUserGetTitleBarInfo(const syscall_context& c, hwnd window_handle, emulator_pointer info_address);
    BOOL handle_NtUserRegisterRawInputDevices(const syscall_context& c, emulator_pointer devices, uint32_t device_count, uint32_t size);
    BOOL handle_NtUserRegisterPointerDeviceNotifications(const syscall_context& c, hwnd window, BOOL notify_range);
    uint32_t handle_NtUserGetRegisteredRawInputDevices(const syscall_context& c, emulator_pointer devices, emulator_pointer device_count,
                                                       uint32_t size);
    uint32_t handle_NtUserGetRawInputData(const syscall_context& c, emulator_pointer raw_input, uint32_t command, emulator_pointer data,
                                          emulator_object<uint32_t> size, uint32_t header_size);
    DWORD handle_NtUserMsgWaitForMultipleObjectsEx(const syscall_context& c, ULONG count, emulator_object<handle> handles, DWORD timeout,
                                                   DWORD wake_mask, DWORD flags);
    uint32_t handle_NtUserGetQueueStatus(const syscall_context& c, UINT flags);
    uint32_t handle_NtUserGetQueueStatusReadonly(const syscall_context& c, UINT flags);
    BOOL handle_NtUserGetMessage(const syscall_context& c, emulator_object<msg> message, hwnd window, UINT filter_min, UINT filter_max);
    BOOL handle_NtUserPostMessage(const syscall_context& c, hwnd window, UINT message, uint64_t w_param, uint64_t l_param);
    BOOL handle_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd window, UINT filter_min, UINT filter_max,
                                  UINT remove);
    uint32_t handle_NtUserGetKeyState(const syscall_context& c, int32_t virtual_key);
    uint32_t handle_NtUserSendInput(const syscall_context& c, uint32_t input_count, emulator_pointer inputs, int32_t input_size);
}

namespace sogen::test
{
    namespace
    {
        constexpr DWORD untouched_error = 0xDEAD;
        constexpr DWORD untouched_value = 0xAAAAAAAA;
        constexpr DWORD mwmo_inputavailable = 0x0004;
        constexpr UINT k_wm_app = 0x8000;
        constexpr uint32_t k_overlapped_window = WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;

        class UserQueryTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                this->storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                this->set_last_error(untouched_error);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            std::optional<NTSTATUS> poll_messages(const DWORD mask, const DWORD flags = 0, const ULONG count = 0)
            {
                return this->emu.synchronize([&] {
                    const auto c = this->context();
                    auto& thread = c.thread();
                    thread.pending_status.reset();
                    syscalls::handle_NtUserMsgWaitForMultipleObjectsEx(c, count, {this->emu.memory, this->storage}, 0, mask, flags);
                    auto& clock = this->emu.scheduling_clock();
                    clock.continue_time_at(clock.steady_now() + std::chrono::steady_clock::duration{1}, clock.timestamp_counter());
                    EXPECT_TRUE(thread.is_thread_ready(this->emu));
                    return thread.pending_status;
                });
            }

            DWORD last_error()
            {
                return this->emu.vcpu(0).active_thread->teb64->read().LastErrorValue;
            }

            void set_last_error(const DWORD error)
            {
                this->emu.vcpu(0).active_thread->teb64->access([&](TEB64& teb) { teb.LastErrorValue = error; });
            }

            hwnd create_window(const hwnd parent, const hwnd owner, const uint32_t style)
            {
                auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
                win.handle = handle.bits;
                win.thread_id = this->emu.vcpu(0).active_thread->id;
                win.parent_handle = parent;
                win.owner_handle = owner;
                win.style = style;
                return handle.bits;
            }

            hwnd create_top_level_window(const hwnd owner = 0, const uint32_t style = 0)
            {
                return this->create_window(this->emu.process.default_desktop_window_handle.bits, owner, style);
            }

            DWORD gui_resources(const handle process, const DWORD flags)
            {
                return syscalls::handle_NtUserGetGuiResources(this->context(), process, flags);
            }

            BOOL affinity(const hwnd window)
            {
                this->emu.memory.write_memory(this->storage, untouched_value);
                return syscalls::handle_NtUserGetWindowDisplayAffinity(this->context(), window, {this->emu.memory, this->storage});
            }

            DWORD affinity_value()
            {
                return this->emu.memory.read_memory<DWORD>(this->storage);
            }

            BOOL title_bar_info(const hwnd window, const DWORD size)
            {
                EMU_TITLEBARINFO info{};
                info.cbSize = size;
                this->emu.memory.write_memory(this->storage, info);
                return syscalls::handle_NtUserGetTitleBarInfo(this->context(), window, this->storage);
            }

            EMU_TITLEBARINFO read_title_bar_info()
            {
                return this->emu.memory.read_memory<EMU_TITLEBARINFO>(this->storage);
            }

            // CLIENTINFO.dwKeyCache and the two-bit states after it, as user32!GetKeyState reads them.
            std::pair<uint32_t, std::array<uint8_t, 8>> client_key_cache()
            {
                const auto address = this->emu.vcpu(0).active_thread->teb64->value() + offsetof(TEB64, Win32ClientInfo) + 0x70;
                return {this->emu.memory.read_memory<uint32_t>(address), this->emu.memory.read_memory<std::array<uint8_t, 8>>(address + 4)};
            }

            uint32_t key_state_generation() const
            {
                return this->emu.process.user_handles.get_server_info().read().keyStateGeneration;
            }

            uint32_t key_state(const int32_t virtual_key)
            {
                return syscalls::handle_NtUserGetKeyState(this->context(), virtual_key);
            }

            std::optional<msg> peek_raw_input(const UINT remove = PM_REMOVE)
            {
                const emulator_object<msg> message{this->emu.memory, this->storage + 0x100};
                if (!syscalls::handle_NtUserPeekMessage(this->context(), message, 0, WM_INPUT, WM_INPUT, remove))
                {
                    return std::nullopt;
                }
                return message.read();
            }

            emulator_object<uint32_t> raw_input_size()
            {
                return {this->emu.memory, this->storage};
            }

            uint32_t read_raw_input(const emulator_pointer token, const uint32_t command, const emulator_pointer data,
                                    const uint32_t header_size = sizeof(RAWINPUTHEADER64))
            {
                return syscalls::handle_NtUserGetRawInputData(this->context(), token, command, data, this->raw_input_size(), header_size);
            }

            windows_emulator emu = create_sample_emulator();
            uint64_t storage{};
        };
    }

    TEST_F(UserQueryTest, PeekLeavesPostedInputAvailableButNoLongerNew)
    {
        auto& thread = this->context().thread();
        thread.post_message(this->emu, {.window = 0, .message = k_wm_app, .wParam = 0, .lParam = 0});
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_POSTMESSAGE));

        const emulator_object<msg> message{this->emu.memory, this->storage};
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), message, 0, 0, 0, PM_NOREMOVE));
        EXPECT_EQ(STATUS_TIMEOUT, this->poll_messages(QS_POSTMESSAGE | QS_ALLPOSTMESSAGE));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_POSTMESSAGE, mwmo_inputavailable));

        thread.post_message(this->emu, {.window = 0, .message = k_wm_app + 1, .wParam = 0, .lParam = 0});
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_POSTMESSAGE));
        ASSERT_TRUE(syscalls::handle_NtUserGetMessage(this->context(), message, 0, 0, 0));
        EXPECT_EQ(STATUS_TIMEOUT, this->poll_messages(QS_POSTMESSAGE));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_POSTMESSAGE, mwmo_inputavailable));
    }

    TEST_F(UserQueryTest, FilteredPeekOnlyAcknowledgesTheScannedQueueCategories)
    {
        this->context().thread().post_message(this->emu, {.window = 0, .message = k_wm_app, .wParam = 0, .lParam = 0});
        const emulator_object<msg> message{this->emu.memory, this->storage};
        ASSERT_FALSE(syscalls::handle_NtUserPeekMessage(this->context(), message, 0, 0, 0, QS_INPUT << 16));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_POSTMESSAGE));

        ASSERT_FALSE(syscalls::handle_NtUserPeekMessage(this->context(), message, 0, WM_TIMER, WM_TIMER, PM_NOREMOVE));
        EXPECT_EQ(STATUS_TIMEOUT, this->poll_messages(QS_POSTMESSAGE));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_ALLPOSTMESSAGE));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_POSTMESSAGE, mwmo_inputavailable));

        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), message, 0, k_wm_app, k_wm_app, PM_REMOVE));
        EXPECT_EQ(STATUS_TIMEOUT, this->poll_messages(QS_ALLPOSTMESSAGE, mwmo_inputavailable));
    }

    TEST_F(UserQueryTest, PeekWithZeroMaximumAcknowledgesInputAtOrAboveTheMinimum)
    {
        constexpr UINT mask = QS_KEY | QS_MOUSEMOVE;
        const auto window = this->create_top_level_window();
        const auto c = this->context();
        c.thread().set_focus_window(window);
        this->emu.handle_ui_event({.window = window, .message = WM_KEYDOWN, .wParam = 'A'});
        this->emu.handle_ui_event({.window = window, .message = WM_MOUSEMOVE});

        const emulator_object<msg> message{this->emu.memory, this->storage};
        ASSERT_EQ((mask << 16) | mask, syscalls::handle_NtUserGetQueueStatusReadonly(c, mask));
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(c, message, window, WM_MOUSEMOVE, 0, PM_NOREMOVE | (QS_INPUT << 16)));
        EXPECT_EQ(WM_MOUSEMOVE, message.read().message);
        EXPECT_EQ((mask << 16) | QS_KEY, syscalls::handle_NtUserGetQueueStatusReadonly(c, mask));
    }

    TEST_F(UserQueryTest, PeekWithZeroMaximumRetrievesSynthesizedPaintAndTimerMessages)
    {
        const auto window = this->create_top_level_window(0, WS_VISIBLE);
        const auto c = this->context();
        const emulator_object<msg> message{this->emu.memory, this->storage};
        this->emu.process.windows.get(window)->internal_paint_pending = true;
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(c, message, window, WM_PAINT, 0, PM_REMOVE | (QS_PAINT << 16)));
        EXPECT_EQ(WM_PAINT, message.read().message);

        auto& clock = this->emu.scheduling_clock();
        constexpr auto interval = std::chrono::milliseconds{1};
        const auto now = clock.steady_now();
        c.thread().create_user_timer(c.proc, window, 1, 0, interval, now);
        clock.continue_time_at(now + interval, clock.timestamp_counter());
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(c, message, window, WM_TIMER, 0, PM_REMOVE));
        EXPECT_EQ(WM_TIMER, message.read().message);
    }

    TEST_F(UserQueryTest, PeekDistinguishesPostedMessagesFromInput)
    {
        constexpr UINT posted = QS_POSTMESSAGE | QS_ALLPOSTMESSAGE;
        constexpr UINT mask = posted | QS_INPUT;
        const auto window = this->create_top_level_window();
        const auto c = this->context();
        const emulator_object<msg> message{this->emu.memory, this->storage};
        const auto status = [&] { return syscalls::handle_NtUserGetQueueStatus(c, mask) >> 16; };
        const auto check = [&](const UINT id, const DWORD input_status, const wparam posted_value, const wparam input_value) {
            SCOPED_TRACE(id);
            ASSERT_TRUE(syscalls::handle_NtUserPostMessage(c, window, id, posted_value, 0));
            EXPECT_EQ(posted, status());
            this->emu.handle_ui_event({.window = window, .message = id, .wParam = input_value});
            EXPECT_EQ(posted | input_status, status());

            ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(c, message, window, id, id, PM_REMOVE | (QS_INPUT << 16)));
            EXPECT_EQ(input_value, message.read().wParam);
            EXPECT_EQ(posted, status());
            ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(c, message, window, id, id, PM_REMOVE | (QS_POSTMESSAGE << 16)));
            EXPECT_EQ(posted_value, message.read().wParam);
            EXPECT_EQ(0u, status());
        };

        check(WM_KEYDOWN, QS_KEY, 'A', 'B');
        check(WM_MOUSEMOVE, QS_MOUSEMOVE, MK_SHIFT, MK_CONTROL);
    }

    TEST_F(UserQueryTest, QueueStatusReportsCurrentAndChangedBits)
    {
        constexpr UINT mask = QS_POSTMESSAGE | QS_ALLPOSTMESSAGE;
        constexpr UINT current = mask << 16;
        const auto c = this->context();
        c.thread().post_message(this->emu, {.window = 0, .message = k_wm_app, .wParam = 0, .lParam = 0});

        EXPECT_EQ(current | mask, syscalls::handle_NtUserGetQueueStatusReadonly(c, mask));
        EXPECT_EQ((QS_POSTMESSAGE << 16) | QS_POSTMESSAGE, syscalls::handle_NtUserGetQueueStatus(c, QS_POSTMESSAGE));
        EXPECT_EQ(current | QS_ALLPOSTMESSAGE, syscalls::handle_NtUserGetQueueStatusReadonly(c, mask));
        EXPECT_EQ(current | QS_ALLPOSTMESSAGE, syscalls::handle_NtUserGetQueueStatus(c, mask));
        EXPECT_EQ(current, syscalls::handle_NtUserGetQueueStatusReadonly(c, mask));
    }

    TEST_F(UserQueryTest, MessageWaitHonorsTimerChangesWithoutCurrentInput)
    {
        this->context().thread().mark_queue_status_changed(QS_TIMER);
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_TIMER));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(QS_TIMER, mwmo_inputavailable));
        syscalls::handle_NtUserGetQueueStatus(this->context(), QS_TIMER);
        EXPECT_EQ(STATUS_TIMEOUT, this->poll_messages(QS_TIMER, mwmo_inputavailable));
    }

    TEST_F(UserQueryTest, SignaledObjectDoesNotMakeObservedMessagesNew)
    {
        constexpr auto mask = QS_POSTMESSAGE | QS_ALLPOSTMESSAGE;
        this->context().thread().post_message(this->emu, {.window = 0, .message = k_wm_app, .wParam = 0, .lParam = 0});
        syscalls::handle_NtUserGetQueueStatus(this->context(), mask);
        event ready{};
        ready.type = SynchronizationEvent;
        ready.set_signaled(true);
        this->emu.memory.write_memory(this->storage, this->emu.process.events.store(std::move(ready)));

        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(mask, 0, 1));
        EXPECT_EQ(STATUS_TIMEOUT, this->poll_messages(mask));
        EXPECT_EQ(STATUS_WAIT_0, this->poll_messages(mask, mwmo_inputavailable));
    }

    TEST_F(UserQueryTest, ClientThreadInfoPublishesQueueBitsWithLastReadTickUnset)
    {
        constexpr uint32_t posted = QS_POSTMESSAGE | QS_ALLPOSTMESSAGE;
        const auto c = this->context();
        auto& thread = c.thread();
        const auto client_info = thread.teb64->read().Win32ClientInfo.arr[12];
        ASSERT_NE(0u, client_info);
        const auto read_client_info = [&](const size_t offset) { return this->emu.memory.read_memory<uint32_t>(client_info + offset); };

        auto& clock = this->emu.scheduling_clock();
        const auto epoch = utils::clock::steady_time_point{};
        clock.continue_time_at(epoch + std::chrono::milliseconds{2007}, clock.timestamp_counter());
        thread.post_message(this->emu, {.window = 0, .message = k_wm_app, .wParam = 0, .lParam = 0});
        EXPECT_EQ(posted, read_client_info(0x04));
        EXPECT_EQ(posted, read_client_info(0x08));

        const emulator_object<msg> message{this->emu.memory, this->storage};
        ASSERT_FALSE(syscalls::handle_NtUserPeekMessage(c, message, 0, k_wm_app + 1, k_wm_app + 1, PM_NOREMOVE));
        EXPECT_EQ(0u, read_client_info(0x14));

        syscalls::handle_NtUserGetQueueStatus(c, posted);
        EXPECT_EQ(0u, read_client_info(0x04));
        EXPECT_EQ(posted, read_client_info(0x08));

        clock.continue_time_at(epoch + std::chrono::seconds{3}, clock.timestamp_counter());
        ASSERT_TRUE(syscalls::handle_NtUserGetMessage(c, message, 0, 0, 0));
        EXPECT_EQ(2007u, message.read().time);
        EXPECT_EQ(0u, read_client_info(0x14));
        EXPECT_EQ(0u, read_client_info(0x08));
    }

    TEST_F(UserQueryTest, GuiResourcesRejectUnknownFlagsAndNonProcessHandles)
    {
        for (const DWORD flags : {5u, 8u, 0x10u, 0xFFFFFFFFu})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(0u, this->gui_resources(CURRENT_PROCESS, flags));
            EXPECT_EQ(87u, this->last_error());
        }

        const auto event_handle = this->emu.process.events.store(event{});
        for (const auto process : {handle{}, make_handle(0x1234), event_handle})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(0u, this->gui_resources(process, gui_resources_gdiobjects));
            EXPECT_EQ(87u, this->last_error());
        }

        for (const DWORD flags : {0u, 1u, 2u, 3u, 4u})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(0u, this->gui_resources(CURRENT_PROCESS, flags));
            EXPECT_EQ(untouched_error, this->last_error());
        }

        for (const DWORD flags : {0u, 1u, 2u})
        {
            this->set_last_error(untouched_error);
            this->gui_resources(make_handle(gui_resources_global_process), flags);
            EXPECT_EQ(untouched_error, this->last_error());
        }
    }

    TEST_F(UserQueryTest, GuiResourcesAcceptAnotherProcessWithoutError)
    {
        emulator_process child{};
        child.process.value = 1;
        const auto child_handle = this->emu.process.processes.store(std::move(child));

        for (const auto other_process : {child_handle, handle{STEAM_PROCESS_HANDLE}, handle{PARENT_PROCESS_HANDLE}})
        {
            for (const DWORD flags : {0u, 1u, 2u, 3u, 4u})
            {
                this->set_last_error(untouched_error);
                this->gui_resources(other_process, flags);
                EXPECT_EQ(untouched_error, this->last_error());
            }
        }

        ASSERT_TRUE(this->emu.process.processes.erase(child_handle));
        this->set_last_error(untouched_error);
        EXPECT_EQ(0u, this->gui_resources(child_handle, gui_resources_gdiobjects));
        EXPECT_EQ(87u, this->last_error());
    }

    TEST_F(UserQueryTest, GuiResourcesCountProcessObjectsAndKeepPeaks)
    {
        const auto counts = [&] {
            return std::array{this->gui_resources(CURRENT_PROCESS, gui_resources_gdiobjects),
                              this->gui_resources(CURRENT_PROCESS, gui_resources_userobjects),
                              this->gui_resources(CURRENT_PROCESS, gui_resources_gdiobjects_peak),
                              this->gui_resources(CURRENT_PROCESS, gui_resources_userobjects_peak)};
        };

        ASSERT_NE(STATUS_UNSUCCESSFUL, syscalls::handle_NtGdiInit(this->context()));
        EXPECT_EQ((std::array<DWORD, 4>{0, 0, 0, 0}), counts());

        std::array<uint32_t, 10> pens{};
        for (auto& pen : pens)
        {
            pen = static_cast<uint32_t>(syscalls::handle_NtGdiCreatePen(this->context(), 0, 1, 0x030201));
            ASSERT_NE(0u, pen);
        }
        EXPECT_EQ((std::array<DWORD, 4>{10, 0, 10, 0}), counts());

        const auto first = this->create_top_level_window();
        const auto second = this->create_top_level_window();
        EXPECT_EQ((std::array<DWORD, 4>{10, 2, 10, 2}), counts());

        for (const auto pen : pens)
        {
            EXPECT_EQ(1u, syscalls::handle_NtGdiDeleteObjectApp(this->context(), pen));
        }
        EXPECT_TRUE(this->emu.process.windows.erase(first));
        EXPECT_TRUE(this->emu.process.windows.erase(second));

        this->set_last_error(untouched_error);
        EXPECT_EQ((std::array<DWORD, 4>{0, 0, 10, 2}), counts());
        EXPECT_EQ(untouched_error, this->last_error());
    }

    TEST_F(UserQueryTest, DisplayAffinityIsNoneForTopLevelWindowsOnly)
    {
        const auto top_level = this->create_top_level_window();
        const auto child = this->create_window(top_level, 0, WS_CHILD);

        ASSERT_EQ(TRUE, this->affinity(top_level));
        EXPECT_EQ(0u, this->affinity_value());
        EXPECT_EQ(untouched_error, this->last_error());

        for (const auto window : {child, this->emu.process.default_desktop_window_handle.bits})
        {
            EXPECT_EQ(FALSE, this->affinity(window));
            EXPECT_EQ(87u, this->last_error());
            EXPECT_EQ(untouched_value, this->affinity_value());
        }

        const auto destroyed = this->create_top_level_window();
        EXPECT_TRUE(this->emu.process.windows.erase(destroyed));
        for (const hwnd window : {hwnd{0}, hwnd{0x1234}, destroyed})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(FALSE, this->affinity(window));
            EXPECT_EQ(1400u, this->last_error());
            EXPECT_EQ(untouched_value, this->affinity_value());
        }

        EXPECT_EQ(FALSE, syscalls::handle_NtUserGetWindowDisplayAffinity(this->context(), top_level, {this->emu.memory, 0}));
        EXPECT_EQ(998u, this->last_error());
    }

    TEST_F(UserQueryTest, ShowOwnedPopupsSucceedsWhenNoOwnedWindowChanges)
    {
        const auto owner = this->create_top_level_window();
        const auto hidden_popup = this->create_top_level_window(owner, WS_POPUP);

        for (const BOOL show : {FALSE, FALSE, TRUE, TRUE})
        {
            EXPECT_EQ(TRUE, syscalls::handle_NtUserShowOwnedPopups(this->context(), owner, show));
        }
        EXPECT_EQ(0u, this->emu.process.windows.get(hidden_popup)->style & WS_VISIBLE);

        const auto popup = this->create_top_level_window(owner, WS_POPUP | WS_VISIBLE);
        EXPECT_EQ(TRUE, syscalls::handle_NtUserShowOwnedPopups(this->context(), owner, TRUE));
        EXPECT_EQ(TRUE, syscalls::handle_NtUserShowOwnedPopups(this->context(), popup, FALSE));
        EXPECT_NE(0u, this->emu.process.windows.get(popup)->style & WS_VISIBLE);

        EXPECT_EQ(untouched_error, this->last_error());

        for (const hwnd window : {hwnd{0}, hwnd{0x1234}})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(FALSE, syscalls::handle_NtUserShowOwnedPopups(this->context(), window, FALSE));
            EXPECT_EQ(1400u, this->last_error());
        }
    }

    TEST_F(UserQueryTest, CurrentInputMessageSourceIsUnavailableOutsideInput)
    {
        this->emu.memory.write_memory(this->storage, std::array<DWORD, 2>{untouched_value, untouched_value});
        ASSERT_EQ(TRUE, syscalls::handle_NtUserGetCurrentInputMessageSource(this->context(), this->storage));
        EXPECT_EQ((std::array<DWORD, 2>{0, 0}), (this->emu.memory.read_memory<std::array<DWORD, 2>>(this->storage)));

        EXPECT_EQ(untouched_error, this->last_error());

        EXPECT_EQ(FALSE, syscalls::handle_NtUserGetCurrentInputMessageSource(this->context(), 0));
        EXPECT_EQ(87u, this->last_error());

        EXPECT_EQ(FALSE, syscalls::handle_NtUserGetCurrentInputMessageSource(this->context(), 0x1234));
        EXPECT_EQ(998u, this->last_error());
    }

    TEST_F(UserQueryTest, TitleBarInfoRejectsAWrongSizeAndAnInvalidWindow)
    {
        const auto window = this->create_top_level_window(0, k_overlapped_window);

        EXPECT_EQ(FALSE, this->title_bar_info(window, sizeof(EMU_TITLEBARINFO) + 4));
        EXPECT_EQ(87u, this->last_error());

        this->set_last_error(untouched_error);
        EXPECT_EQ(FALSE, this->title_bar_info(0x12345, sizeof(EMU_TITLEBARINFO)));
        EXPECT_EQ(1400u, this->last_error());
    }

    // Repeated registration returns FALSE without changing last error on Windows 11 (10.0.26300).
    TEST_F(UserQueryTest, PointerDeviceNotificationsRegisterOncePerWindow)
    {
        const auto first = this->create_top_level_window();
        const auto second = this->create_top_level_window();

        EXPECT_EQ(TRUE, syscalls::handle_NtUserRegisterPointerDeviceNotifications(this->context(), first, TRUE));
        EXPECT_EQ(FALSE, syscalls::handle_NtUserRegisterPointerDeviceNotifications(this->context(), first, FALSE));
        EXPECT_EQ(untouched_error, this->last_error());
        EXPECT_EQ(FALSE, syscalls::handle_NtUserRegisterPointerDeviceNotifications(this->context(), first, TRUE));
        EXPECT_EQ(untouched_error, this->last_error());

        EXPECT_EQ(TRUE, syscalls::handle_NtUserRegisterPointerDeviceNotifications(this->context(), second, FALSE));
        for (const hwnd invalid : {hwnd{0}, hwnd{0x12345}})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(FALSE, syscalls::handle_NtUserRegisterPointerDeviceNotifications(this->context(), invalid, FALSE));
            EXPECT_EQ(1400u, this->last_error());
        }
    }

    // The states were measured on Windows 11 for windows with the same styles.
    TEST_F(UserQueryTest, TitleBarStatesFollowTheWindowStyle)
    {
        struct style_case
        {
            uint32_t style;
            uint32_t ex_style;
            std::array<DWORD, 6> states;
        };

        const std::array cases{
            style_case{k_overlapped_window, 0, {0x100000, 0x8000, 0, 0, 0x8000, 0}},
            style_case{WS_CAPTION | WS_SYSMENU, 0, {0x100000, 0x8000, 0x8000, 0x8000, 0x8000, 0}},
            style_case{WS_CAPTION, 0, {0x100000, 0x8000, 0x8000, 0x8000, 0x8000, 0x8000}},
            style_case{WS_POPUP, 0, {0x108000, 0, 0, 0, 0, 0}},
            style_case{k_overlapped_window, WS_EX_TOOLWINDOW, {0x100000, 0x8000, 0, 0, 0x8000, 0}},
            style_case{WS_CAPTION | WS_SYSMENU, WS_EX_CONTEXTHELP, {0x100000, 0x8000, 0x8000, 0x8000, 0, 0}},
        };

        for (const auto& [style, ex_style, states] : cases)
        {
            const auto window = this->create_top_level_window(0, style);
            this->emu.process.windows.get(window)->ex_style = ex_style;

            ASSERT_EQ(TRUE, this->title_bar_info(window, sizeof(EMU_TITLEBARINFO))) << std::hex << style;
            const auto info = this->read_title_bar_info();
            EXPECT_EQ(states, std::to_array(info.rgstate)) << std::hex << style << " " << ex_style;
        }
    }

    TEST_F(UserQueryTest, TitleBarOfAWindowWithoutCaptionIsEmpty)
    {
        const auto window = this->create_top_level_window(0, WS_POPUP);
        auto* win = this->emu.process.windows.get(window);
        win->x = 100;
        win->y = 100;
        win->width = 400;
        win->height = 300;

        ASSERT_EQ(TRUE, this->title_bar_info(window, sizeof(EMU_TITLEBARINFO)));
        const auto rect = this->read_title_bar_info().rcTitleBar;
        EXPECT_EQ(0, rect.left);
        EXPECT_EQ(0, rect.top);
        EXPECT_EQ(0, rect.right);
        EXPECT_EQ(0, rect.bottom);
    }

    // The results were measured on Windows 11 with GetRegisteredRawInputDevices in a 64-bit process, whose calls go to the
    // syscall unchanged.
    TEST_F(UserQueryTest, RegisteredRawInputDevicesFollowTheWindowsSemantics)
    {
        constexpr uint32_t k_ridev_nolegacy = 0x30;
        constexpr uint64_t count_address_offset = 0x800;
        constexpr uint32_t device_size = sizeof(RAWINPUTDEVICE64);
        constexpr auto failed = static_cast<uint32_t>(-1);
        const auto window = this->create_top_level_window(0, k_overlapped_window);
        const uint64_t count_address = this->storage + count_address_offset;

        const auto registered = [&](const emulator_pointer devices, const uint32_t capacity, const uint32_t size) {
            this->emu.memory.write_memory(count_address, capacity);
            this->set_last_error(untouched_error);
            return syscalls::handle_NtUserGetRegisteredRawInputDevices(this->context(), devices, count_address, size);
        };
        const auto count = [&] { return this->emu.memory.read_memory<uint32_t>(count_address); };
        const auto register_devices = [&](const std::vector<RAWINPUTDEVICE64>& devices) {
            this->emu.memory.write_memory(this->storage, devices.data(), devices.size() * sizeof(RAWINPUTDEVICE64));
            return syscalls::handle_NtUserRegisterRawInputDevices(this->context(), this->storage, static_cast<uint32_t>(devices.size()),
                                                                  device_size);
        };

        EXPECT_EQ(0u, registered(0, 5, device_size));
        EXPECT_EQ(0u, count());
        EXPECT_EQ(failed, registered(this->storage, 0, device_size));
        EXPECT_EQ(87u, this->last_error());

        ASSERT_EQ(TRUE, register_devices({{.usUsagePage = 1, .usUsage = 6, .dwFlags = k_ridev_nolegacy, .hwndTarget = window},
                                          {.usUsagePage = 1, .usUsage = 2, .dwFlags = 0, .hwndTarget = 0},
                                          {.usUsagePage = 1, .usUsage = 5, .dwFlags = RIDEV_INPUTSINK, .hwndTarget = window}}));

        EXPECT_EQ(0u, registered(0, 0, device_size));
        EXPECT_EQ(3u, count());
        EXPECT_EQ(failed, registered(this->storage, 2, device_size));
        EXPECT_EQ(3u, count());
        EXPECT_EQ(122u, this->last_error());
        EXPECT_EQ(failed, registered(this->storage, 8, device_size + 4));
        EXPECT_EQ(8u, count());
        EXPECT_EQ(87u, this->last_error());

        const uint64_t untouched_device = 0xAAAAAAAAAAAAAAAAULL;
        this->emu.memory.write_memory(this->storage + (3 * device_size), untouched_device);
        ASSERT_EQ(3u, registered(this->storage, 8, device_size));
        EXPECT_EQ(8u, count());
        const auto device = [&](const uint32_t index) {
            return this->emu.memory.read_memory<RAWINPUTDEVICE64>(this->storage + (index * device_size));
        };
        EXPECT_EQ(2, device(0).usUsage);
        EXPECT_EQ(0u, device(0).dwFlags);
        EXPECT_EQ(0u, device(0).hwndTarget);
        EXPECT_EQ(5, device(1).usUsage);
        EXPECT_EQ(static_cast<uint32_t>(RIDEV_INPUTSINK), device(1).dwFlags);
        EXPECT_EQ(window, device(1).hwndTarget);
        EXPECT_EQ(6, device(2).usUsage);
        EXPECT_EQ(k_ridev_nolegacy, device(2).dwFlags);
        EXPECT_EQ(untouched_device, this->emu.memory.read_memory<uint64_t>(this->storage + (3 * device_size)));

        ASSERT_EQ(TRUE, register_devices({{.usUsagePage = 1, .usUsage = 2, .dwFlags = RIDEV_INPUTSINK, .hwndTarget = window},
                                          {.usUsagePage = 1, .usUsage = 6, .dwFlags = RIDEV_REMOVE, .hwndTarget = 0}}));
        ASSERT_EQ(2u, registered(this->storage, 8, device_size));
        EXPECT_EQ(2, device(0).usUsage);
        EXPECT_EQ(static_cast<uint32_t>(RIDEV_INPUTSINK), device(0).dwFlags);
        EXPECT_EQ(window, device(0).hwndTarget);
        EXPECT_EQ(5, device(1).usUsage);
    }

    // Measured on Windows 11 like the test above: the count only has to be writable when it is written, which a successful call
    // does not do, and the whole buffer the count names must be writable before anything is written into it.
    TEST_F(UserQueryTest, RegisteredRawInputDevicesNeedWritableOutput)
    {
        constexpr uint32_t device_size = sizeof(RAWINPUTDEVICE64);
        constexpr auto failed = static_cast<uint32_t>(-1);
        constexpr DWORD error_noaccess = 998;

        const std::array registrations{RAWINPUTDEVICE64{.usUsagePage = 1, .usUsage = 2, .dwFlags = 0, .hwndTarget = 0},
                                       RAWINPUTDEVICE64{.usUsagePage = 1, .usUsage = 6, .dwFlags = 0, .hwndTarget = 0}};
        this->emu.memory.write_memory(this->storage, registrations.data(), sizeof(registrations));
        ASSERT_EQ(TRUE, syscalls::handle_NtUserRegisterRawInputDevices(this->context(), this->storage, 2, device_size));

        const auto writable = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        const auto read_only = this->emu.memory.allocate_memory(0x1000, memory_permission::read);
        const auto registered = [&](const emulator_pointer devices, const emulator_pointer count, const uint32_t capacity) {
            this->emu.memory.write_memory(count, capacity);
            this->set_last_error(untouched_error);
            return syscalls::handle_NtUserGetRegisteredRawInputDevices(this->context(), devices, count, device_size);
        };
        const auto count_at = [&](const emulator_pointer count) { return this->emu.memory.read_memory<uint32_t>(count); };

        EXPECT_EQ(failed, registered(0, read_only, 0));
        EXPECT_EQ(error_noaccess, this->last_error());
        EXPECT_EQ(0u, count_at(read_only));

        EXPECT_EQ(failed, registered(writable, read_only, 1));
        EXPECT_EQ(error_noaccess, this->last_error());
        EXPECT_EQ(1u, count_at(read_only));

        EXPECT_EQ(2u, registered(writable, read_only, 8));
        EXPECT_EQ(8u, count_at(read_only));

        const auto count = this->storage + 0x800;
        for (const uint32_t capacity : {1u, 8u})
        {
            EXPECT_EQ(failed, registered(read_only, count, capacity));
            EXPECT_EQ(error_noaccess, this->last_error());
            EXPECT_EQ(capacity, count_at(count));
        }

        const auto pages = this->emu.memory.allocate_memory(0x2000, memory_permission::read_write);
        ASSERT_TRUE(this->emu.memory.protect_memory(pages + 0x1000, 0x1000, memory_permission::read));
        const auto ending_before_read_only = pages + 0x1000 - (2 * device_size);
        const std::array<uint8_t, 2 * device_size> untouched{};
        this->emu.memory.write_memory(ending_before_read_only, untouched.data(), untouched.size());
        EXPECT_EQ(failed, registered(ending_before_read_only, count, 8));
        EXPECT_EQ(error_noaccess, this->last_error());
        EXPECT_EQ(0, this->emu.memory.read_memory<RAWINPUTDEVICE64>(ending_before_read_only).usUsage);
    }

    TEST_F(UserQueryTest, KeyStateRefreshesTheCallersKeyCacheOfTheKeysBelowSpace)
    {
        // A new thread's empty cache never passes for current.
        EXPECT_EQ(0u, this->client_key_cache().first);
        EXPECT_NE(0u, this->key_state_generation());

        auto& keys = this->emu.process.key_state;
        keys[VK_LBUTTON] = 0x80;
        keys[VK_SHIFT] = 0x80;
        keys[VK_CAPITAL] = 0x01;
        keys['A'] = 0x80;

        EXPECT_EQ(0xFF80u, this->key_state('A'));
        EXPECT_EQ(0xFF80u, this->key_state(VK_SHIFT));
        EXPECT_EQ(1u, this->key_state(VK_CAPITAL));
        EXPECT_EQ(0u, this->key_state(VK_ESCAPE));

        const auto [generation, states] = this->client_key_cache();
        EXPECT_EQ(this->key_state_generation(), generation);
        EXPECT_EQ(0x04, states[VK_LBUTTON >> 2]); // VK_LBUTTON's down bit
        EXPECT_EQ(0x01, states[VK_SHIFT >> 2]);   // VK_SHIFT's down bit
        EXPECT_EQ(0x02, states[VK_CAPITAL >> 2]); // VK_CAPITAL's toggled bit
        EXPECT_EQ(0x00, states[VK_ESCAPE >> 2]);
    }

    TEST_F(UserQueryTest, KeyChangeOutdatesTheKeyCacheUntilTheNextKeyStateQuery)
    {
        (void)this->key_state('A');
        const auto stamped = this->client_key_cache().first;

        this->emu.process.key_state[VK_CONTROL] = 0x80;
        this->emu.process.key_state_changed();
        EXPECT_NE(stamped, this->key_state_generation());

        (void)this->key_state('A');
        const auto [generation, states] = this->client_key_cache();
        EXPECT_EQ(this->key_state_generation(), generation);
        EXPECT_EQ(0x04, states[VK_CONTROL >> 2]); // VK_CONTROL's down bit
    }

    // SendInput with no window in the foreground changes the key state without a message to deliver; the cache of the
    // keys below 0x20 must stop passing for current all the same.
    TEST_F(UserQueryTest, KeyInjectedWithoutAWindowOutdatesTheKeyCache)
    {
        // Nothing to receive the input: no foreground window and no visible top-level one, the desktop window included.
        this->emu.process.foreground_window = 0;
        for (auto& [index, window] : this->emu.process.windows)
        {
            window.style &= ~static_cast<uint32_t>(WS_VISIBLE);
        }

        (void)this->key_state('A');
        const auto stamped = this->client_key_cache().first;

        // INPUT{INPUT_KEYBOARD, KEYBDINPUT{wVk = VK_SHIFT}}, 40 bytes on x64.
        this->emu.memory.set_memory(this->storage, 0, 40);
        this->emu.memory.write_memory(this->storage, uint32_t{1});
        this->emu.memory.write_memory(this->storage + 8, uint16_t{VK_SHIFT});
        ASSERT_EQ(1u, syscalls::handle_NtUserSendInput(this->context(), 1, this->storage, 40));
        EXPECT_NE(stamped, this->key_state_generation());

        EXPECT_EQ(0xFF80u, this->key_state(VK_SHIFT));
        EXPECT_EQ(0x01, this->client_key_cache().second[VK_SHIFT >> 2]); // VK_SHIFT's down bit
    }

    // Continuing a saved process releases what was held when it was saved. The cache and the generation come back with
    // guest memory, so the release must outdate the cache too.
    TEST_F(UserQueryTest, ReleasingHeldInputOutdatesTheKeyCache)
    {
        this->emu.process.key_state[VK_LBUTTON] = 0x80;
        (void)this->key_state('A');
        const auto [stamped, states] = this->client_key_cache();
        ASSERT_EQ(0x04, states[VK_LBUTTON >> 2]); // VK_LBUTTON's down bit

        this->emu.release_held_input();
        EXPECT_NE(stamped, this->key_state_generation());
        EXPECT_EQ(0u, this->key_state(VK_LBUTTON));
        EXPECT_EQ(0x00, this->client_key_cache().second[VK_LBUTTON >> 2]);
    }

    TEST_F(UserQueryTest, KeyStateOfAKeyPastTheLastFailsWithInvalidParameter)
    {
        EXPECT_EQ(0u, this->key_state(0x100));
        EXPECT_EQ(87u, this->last_error()); // ERROR_INVALID_PARAMETER
    }

    TEST_F(UserQueryTest, RawInputCanBeReadRepeatedlyUntilAnotherOrdinaryMessageIsRemoved)
    {
        const auto window = this->create_top_level_window();
        this->emu.deliver_raw_input({.dx = -3, .dy = 7}, window);
        const auto first = this->peek_raw_input();
        ASSERT_TRUE(first);

        this->emu.deliver_raw_input({.dx = 11}, window);
        const auto next = this->peek_raw_input(PM_NOREMOVE);
        ASSERT_TRUE(next);
        ASSERT_NE(first->lParam, next->lParam);
        EXPECT_EQ(0u, this->read_raw_input(next->lParam, RID_INPUT, 0));

        const auto data = this->storage + 0x40;
        constexpr uint32_t header_size = sizeof(RAWINPUTHEADER64);
        constexpr uint32_t total_size = header_size + sizeof(RAWMOUSE32);
        constexpr uint32_t capacity = 64;
        this->raw_input_size().write(capacity);
        EXPECT_EQ(header_size, this->read_raw_input(first->lParam, RID_HEADER, data));
        for (int read = 0; read < 2; ++read)
        {
            ASSERT_EQ(total_size, this->read_raw_input(first->lParam, RID_INPUT, data));
            const auto mouse = this->emu.memory.read_memory<RAWMOUSE32>(data + header_size);
            EXPECT_EQ(-3, mouse.lLastX);
            EXPECT_EQ(7, mouse.lLastY);
            EXPECT_EQ(capacity, this->raw_input_size().read());
        }
        EXPECT_EQ(untouched_error, this->last_error());

        const auto removed = this->peek_raw_input();
        ASSERT_TRUE(removed);
        EXPECT_EQ(next->lParam, removed->lParam);
        EXPECT_EQ(UINT32_MAX, this->read_raw_input(first->lParam, RID_INPUT, data));
        EXPECT_EQ(6u, this->last_error());
        EXPECT_EQ(total_size, this->read_raw_input(removed->lParam, RID_INPUT, data));
        EXPECT_EQ(11, this->emu.memory.read_memory<RAWMOUSE32>(data + header_size).lLastX);

        this->emu.vcpu(0).active_thread->post_message(this->emu, {.window = window, .message = k_wm_app, .wParam = 0, .lParam = 0});
        const emulator_object<msg> ordinary{this->emu.memory, this->storage + 0x100};
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), ordinary, 0, k_wm_app, k_wm_app, PM_NOREMOVE));
        EXPECT_EQ(total_size, this->read_raw_input(removed->lParam, RID_INPUT, data));
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), ordinary, 0, k_wm_app, k_wm_app, PM_REMOVE));
        EXPECT_EQ(UINT32_MAX, this->read_raw_input(removed->lParam, RID_INPUT, data));
        EXPECT_EQ(6u, this->last_error());
    }

    TEST_F(UserQueryTest, RawInputExpiresWhenPaintIsRemoved)
    {
        const auto window = this->create_top_level_window(0, WS_VISIBLE);
        this->emu.deliver_raw_input({}, window);
        const auto input = this->peek_raw_input();
        ASSERT_TRUE(input);
        this->emu.process.windows.get(window)->update_pending = true;
        const emulator_object<msg> message{this->emu.memory, this->storage + 0x100};
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), message, window, WM_PAINT, WM_PAINT, PM_NOREMOVE));
        EXPECT_EQ(0u, this->read_raw_input(input->lParam, RID_INPUT, 0));
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), message, window, WM_PAINT, WM_PAINT, PM_REMOVE));
        EXPECT_EQ(UINT32_MAX, this->read_raw_input(input->lParam, RID_INPUT, 0));
    }

    TEST_F(UserQueryTest, RawInputSurvivesGetMessageQuitButNotPeekMessageQuit)
    {
        const auto window = this->create_top_level_window();
        this->emu.deliver_raw_input({}, window);
        const auto input = this->peek_raw_input();
        ASSERT_TRUE(input);
        auto& thread = *this->emu.vcpu(0).active_thread;
        const emulator_object<msg> message{this->emu.memory, this->storage + 0x100};
        thread.post_message(this->emu, {.window = 0, .message = WM_QUIT, .wParam = 0, .lParam = 0});
        EXPECT_FALSE(syscalls::handle_NtUserGetMessage(this->context(), message, 0, 0, 0));
        EXPECT_EQ(static_cast<UINT>(WM_QUIT), message.read().message);
        EXPECT_EQ(0u, this->read_raw_input(input->lParam, RID_INPUT, 0));
        thread.post_message(this->emu, {.window = 0, .message = WM_QUIT, .wParam = 0, .lParam = 0});
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), message, 0, 0, 0, PM_REMOVE));
        EXPECT_EQ(static_cast<UINT>(WM_QUIT), message.read().message);
        EXPECT_EQ(UINT32_MAX, this->read_raw_input(input->lParam, RID_INPUT, 0));
    }

    TEST_F(UserQueryTest, RawInputReportsRequiredSizeWithoutWritingAShortBuffer)
    {
        this->emu.deliver_raw_input({.keyboard = true, .scan_code = 6}, this->create_top_level_window());
        const auto input = this->peek_raw_input();
        ASSERT_TRUE(input);
        const auto data = this->storage + 0x40;
        constexpr uint32_t total_size = sizeof(RAWINPUTHEADER64) + sizeof(RAWKEYBOARD32);
        const std::array<uint8_t, total_size> original{0xAA};
        this->emu.memory.write_memory(data, original);

        EXPECT_EQ(0u, this->read_raw_input(input->lParam, RID_INPUT, 0));
        EXPECT_EQ(total_size, this->raw_input_size().read());
        this->raw_input_size().write(total_size - 1);
        EXPECT_EQ(UINT32_MAX, this->read_raw_input(input->lParam, RID_INPUT, data));
        EXPECT_EQ(122u, this->last_error());
        EXPECT_EQ(total_size, this->raw_input_size().read());
        EXPECT_EQ(original, (this->emu.memory.read_memory<std::array<uint8_t, total_size>>(data)));
        ASSERT_EQ(total_size, this->read_raw_input(input->lParam, RID_INPUT, data));
        EXPECT_EQ(6u, this->emu.memory.read_memory<RAWKEYBOARD32>(data + sizeof(RAWINPUTHEADER64)).MakeCode);
    }

    TEST_F(UserQueryTest, RawInputRejectsUnknownCommandsAndWrongHeaderSizes)
    {
        this->emu.deliver_raw_input({}, this->create_top_level_window());
        const auto input = this->peek_raw_input();
        ASSERT_TRUE(input);
        this->raw_input_size().write(untouched_value);

        EXPECT_EQ(UINT32_MAX, this->read_raw_input(input->lParam, 0, 0));
        EXPECT_EQ(87u, this->last_error());
        for (const uint32_t size : {0u, 16u, 17u, 23u, 25u, 32u})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(UINT32_MAX, this->read_raw_input(input->lParam, RID_INPUT, 0, size));
            EXPECT_EQ(87u, this->last_error());
        }
        EXPECT_EQ(untouched_value, this->raw_input_size().read());

        this->emu.process.is_wow64_process = true;
        for (const uint32_t size : {16u, 24u})
        {
            this->set_last_error(untouched_error);
            EXPECT_EQ(0u, this->read_raw_input(input->lParam, RID_INPUT, 0, size));
            EXPECT_EQ(size + sizeof(RAWMOUSE32), this->raw_input_size().read());
            EXPECT_EQ(untouched_error, this->last_error());
        }
    }

    TEST_F(UserQueryTest, DroppedWindowMessagesReleaseTheirRawInputPayloads)
    {
        const auto window = this->create_top_level_window();
        this->emu.deliver_raw_input({}, window);
        const auto pending = this->peek_raw_input(PM_NOREMOVE);
        ASSERT_TRUE(pending);
        ASSERT_EQ(0u, this->read_raw_input(pending->lParam, RID_INPUT, 0));

        this->context().thread().remove_window_messages(window);
        EXPECT_FALSE(this->peek_raw_input());
        EXPECT_EQ(UINT32_MAX, this->read_raw_input(pending->lParam, RID_INPUT, 0));
        EXPECT_EQ(6u, this->last_error());
    }

    TEST_F(UserQueryTest, RawInputPreservesABurstQueuedBeforeTheThreadPumpsMessages)
    {
        const auto window = this->create_top_level_window();
        this->emu.deliver_raw_input({}, window);
        const auto current = this->peek_raw_input();
        ASSERT_TRUE(current);

        constexpr int burst_size = 1024;
        for (int i = 0; i < burst_size; ++i)
        {
            this->emu.deliver_raw_input({.dx = i}, window);
        }
        EXPECT_EQ(0u, this->read_raw_input(current->lParam, RID_INPUT, 0));
        const auto data = this->storage + 0x40;
        constexpr uint32_t packet_size = sizeof(RAWINPUTHEADER64) + sizeof(RAWMOUSE32);
        this->raw_input_size().write(packet_size);
        for (int i = 0; i < burst_size; ++i)
        {
            const auto input = this->peek_raw_input();
            ASSERT_TRUE(input);
            ASSERT_EQ(packet_size, this->read_raw_input(input->lParam, RID_INPUT, data));
            EXPECT_EQ(i, this->emu.memory.read_memory<RAWMOUSE32>(data + sizeof(RAWINPUTHEADER64)).lLastX);
        }
        EXPECT_FALSE(this->peek_raw_input());
    }
}
