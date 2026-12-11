#include "std_include.hpp"

#include "callback_test_utils.hpp"

#include <user_callback_dispatch.hpp>

namespace sogen::syscalls
{
    BOOL handle_NtUserSetForegroundWindow(const syscall_context& c, hwnd hwnd);
    BOOL completion_NtUserSetForegroundWindow(const syscall_context& c);
    BOOL handle_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
    BOOL completion_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
    uint16_t handle_NtUserRegisterClassExWOW(const syscall_context& c, emulator_object<EMU_WNDCLASSEX> wnd_class_ex,
                                             emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name,
                                             emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_version,
                                             emulator_object<CLSMENUNAME<EmulatorTraits<Emu64>>> class_menu_name, DWORD function_id,
                                             DWORD flags, emulator_pointer wow);
    hwnd handle_NtUserCreateWindowEx(const syscall_context& c, DWORD ex_style, emulator_object<LARGE_STRING> class_name,
                                     emulator_object<LARGE_STRING> cls_version, emulator_object<LARGE_STRING> window_name, DWORD style,
                                     int x, int y, int width, int height, hwnd parent, hmenu menu, hinstance instance, pointer l_param,
                                     DWORD flags, pointer acbi_buffer);
    hwnd completion_NtUserCreateWindowEx(const syscall_context& c, DWORD ex_style, emulator_object<LARGE_STRING> class_name,
                                         emulator_object<LARGE_STRING> cls_version, emulator_object<LARGE_STRING> window_name, DWORD style,
                                         int x, int y, int width, int height, hwnd parent, hmenu menu, hinstance instance, pointer l_param,
                                         DWORD flags, pointer acbi_buffer);
}

namespace sogen::test
{
    namespace
    {
        constexpr std::u16string_view k_plain_class = u"CreateWindowActivationTestClass";
        constexpr std::u16string_view k_save_bits_class = u"CreateWindowActivationTestSaveBitsClass";
        constexpr uint32_t k_unicode_class_flags = 0xC0;
        constexpr int k_cw_usedefault = static_cast<int>(0x80000000);
        constexpr uint64_t k_instance = 0x140000000;
        constexpr uint32_t k_fn_in_lp_create_struct_callback = 0x0A;
        constexpr DWORD k_error_invalid_show_window_command = 1449;

        // user32's CAPTUREBUF, which leads the arguments of the fnINLPCREATESTRUCT callback.
        struct capture_buffer
        {
            uint32_t cb_callback;
            uint32_t cb_capture;
            uint32_t c_captured_pointers;
            uint64_t pb_free;
            uint32_t off_pointers;
            uint64_t pv_virtual_address;
        };

        struct message_callback_arguments
        {
            uint64_t pwnd;
            uint32_t msg;
            uint64_t w_param;
            uint64_t l_param;
        };

        // The fnINOUTLPPOINT5 and fnINLPWINDOWPOS callbacks carry the WINDOWPOS itself in place of lParam.
        struct window_pos_callback_arguments
        {
            uint64_t pwnd;
            uint32_t msg;
            uint64_t w_param;
            EMU_WINDOWPOS window_pos;
        };

        struct delivered_message
        {
            hwnd window;
            uint32_t message;
            uint64_t l_param;
            uint64_t window_pos;
        };

        class CreateWindowActivationTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                // IncVisWindows treats the right to take the foreground differently from 10.0.26100.5074 on, whatever the
                // emulation root is.
                this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_10_22H2);
                this->plain_class = this->register_class(k_plain_class, 0);
                this->save_bits_class = this->register_class(k_save_bits_class, CS_SAVEBITS);
                ASSERT_NE(this->plain_class, 0);
                ASSERT_NE(this->save_bits_class, 0);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            emulator_thread& thread()
            {
                return *this->emu.vcpu(0).active_thread;
            }

            uint16_t register_class(const std::u16string_view name, const UINT class_style)
            {
                const auto storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                const emulator_object<EMU_WNDCLASSEX> wnd_class{this->emu.memory, storage};
                const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name{this->emu.memory, storage + 0x100};
                const emulator_object<CLSMENUNAME<EmulatorTraits<Emu64>>> class_menu_name{this->emu.memory, storage + 0x200};
                const auto name_buffer = storage + 0x300;

                wnd_class.write({.cbSize = sizeof(EMU_WNDCLASSEX),
                                 .style = class_style,
                                 .lpfnWndProc = 0x140001000,
                                 .cbClsExtra = 0,
                                 .cbWndExtra = 0,
                                 .hInstance = k_instance,
                                 .hIcon = 0,
                                 .hCursor = 0,
                                 .hbrBackground = 0,
                                 .lpszMenuName = 0,
                                 .lpszClassName = 0,
                                 .hIconSm = 0});
                this->emu.memory.write_memory(name_buffer, name.data(), name.size() * sizeof(char16_t));
                class_name.write({.Length = static_cast<USHORT>(name.size() * sizeof(char16_t)),
                                  .MaximumLength = static_cast<USHORT>(name.size() * sizeof(char16_t)),
                                  .Buffer = name_buffer});
                class_menu_name.write({});

                return syscalls::handle_NtUserRegisterClassExWOW(this->context(), wnd_class, class_name, {this->emu.memory},
                                                                 class_menu_name, 0, k_unicode_class_flags, 0);
            }

            delivered_message dispatched_message()
            {
                const auto rsp = this->context().x64_cpu().read_stack_pointer();
                const auto callout = this->emu.memory.read_memory<user_callout_frame>(rsp);
                auto arguments_address = callout.buffer;
                if (callout.api_number == k_fn_in_lp_create_struct_callback)
                {
                    arguments_address += sizeof(capture_buffer);
                }

                const auto arguments = this->emu.memory.read_memory<message_callback_arguments>(arguments_address);
                return {.window = emulator_object<USER_WINDOW>{this->emu.memory, arguments.pwnd}.read().hWnd,
                        .message = arguments.msg,
                        .l_param = arguments.l_param,
                        .window_pos = arguments_address + offsetof(window_pos_callback_arguments, window_pos)};
            }

            void run_messages(bool callback_pending, const std::function<void(const delivered_message&)>& on_message,
                              const std::function<void(const syscall_context&)>& resume)
            {
                while (callback_pending)
                {
                    const auto message = this->dispatched_message();
                    this->messages.push_back(message.message);

                    auto& callbacks = this->thread().callback_stack;
                    auto frame = std::move(callbacks.back());
                    callbacks.pop_back();
                    frame.restore_registers(this->emu.vcpu(0).cpu);

                    if (on_message)
                    {
                        on_message(message);
                    }

                    auto completion = this->context();
                    completion.is_callback_completion = true;
                    completion.current_completion_state = frame.state.get();
                    completion.previous_callback_result.value = default_window_procedure_result(message.message);
                    if (message.message == WM_WINDOWPOSCHANGING)
                    {
                        // user32's __fnINOUTLPPOINT5 returns the WINDOWPOS, which the window procedure may have changed.
                        completion.previous_callback_result.output_size = static_cast<uint32_t>(sizeof(EMU_WINDOWPOS));
                        completion.previous_callback_result.output = message.window_pos;
                    }
                    resume(completion);
                    callback_pending = completion.run_callback;
                }
            }

            hwnd create_window(const DWORD style, const int x = 0, const int y = 0, const uint16_t class_atom = 0,
                               const std::function<void(const delivered_message&)>& on_message = {})
            {
                const auto atom = class_atom != 0 ? class_atom : this->plain_class;
                const auto create = [&](const syscall_context& call, const auto& handler) {
                    return handler(call, 0, {this->emu.memory, atom}, {this->emu.memory}, {this->emu.memory}, style, x, y, 100, 100, 0, 0,
                                   k_instance, 0, 0, 0);
                };

                auto call = this->context();
                auto window = create(call, syscalls::handle_NtUserCreateWindowEx);
                this->inactive_until_messages_run = this->thread().active_window == 0;
                this->messages.clear();
                this->run_messages(call.run_callback, on_message, [&](const syscall_context& completion) {
                    window = create(completion, syscalls::completion_NtUserCreateWindowEx);
                });
                return window;
            }

            void show_window(const hwnd window, const LONG cmd_show)
            {
                auto call = this->context();
                (void)syscalls::handle_NtUserShowWindow(call, window, cmd_show);
                this->run_messages(call.run_callback, {}, [&](const syscall_context& completion) {
                    (void)syscalls::completion_NtUserShowWindow(completion, window, cmd_show);
                });
            }

            hwnd foreground_window()
            {
                return this->emu.process.user_handles.get_server_info().read().foregroundWindow;
            }

            void activate_another_application(const hwnd foreground)
            {
                this->emu.handle_ui_event({.window = foreground, .message = WM_ACTIVATE, .wParam = WA_INACTIVE});
            }

            void set_foreground_window_on_create(const delivered_message& message)
            {
                if (message.message == WM_CREATE)
                {
                    const auto call = this->context();
                    const auto result = syscalls::handle_NtUserSetForegroundWindow(call, message.window);
                    EXPECT_TRUE(complete_callbacks(call, result, syscalls::completion_NtUserSetForegroundWindow, [] { return TRUE; }));
                }
            }

            bool received(const uint32_t message) const
            {
                return std::ranges::find(this->messages, message) != this->messages.end();
            }

            DWORD window_style(const hwnd window)
            {
                return this->emu.process.windows.get(window)->guest.read().dwStyle;
            }

            DWORD last_error()
            {
                return this->thread().teb64->read().LastErrorValue;
            }

            windows_emulator emu = create_sample_emulator();
            uint16_t plain_class{};
            uint16_t save_bits_class{};
            bool inactive_until_messages_run{};
            std::vector<uint32_t> messages{};
        };
    }

    TEST_F(CreateWindowActivationTest, AWindowCreatedVisibleTakesTheForegroundOnceItsCreationMessagesRan)
    {
        const auto window = this->create_window(WS_POPUP | WS_VISIBLE);

        EXPECT_TRUE(this->inactive_until_messages_run);
        EXPECT_EQ(window, this->thread().active_window);
        EXPECT_EQ(window, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, AWindowCreatedVisibleIsHiddenUntilItsCreationMessagesRan)
    {
        DWORD style_during_creation{};
        const auto window = this->create_window(WS_POPUP | WS_VISIBLE, 0, 0, 0, [&](const delivered_message& message) {
            if (message.message == WM_CREATE)
            {
                style_during_creation = this->window_style(message.window);
            }
        });

        EXPECT_EQ(0u, style_during_creation & WS_VISIBLE);
        EXPECT_NE(0u, this->window_style(window) & WS_VISIBLE);
    }

    TEST_F(CreateWindowActivationTest, OnlyAnOverlappedWindowAtTheDefaultPositionIsShownWithTheCommandInY)
    {
        const auto overlapped = this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, SW_SHOWNA);
        EXPECT_EQ(0u, this->thread().active_window);
        EXPECT_NE(overlapped, this->foreground_window());

        const auto popup = this->create_window(WS_POPUP | WS_VISIBLE, k_cw_usedefault, SW_SHOWNA);
        EXPECT_EQ(popup, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, ASaveBitsWindowCreatedVisibleLeavesTheRightToTakeTheForeground)
    {
        const auto save_bits = this->create_window(WS_POPUP | WS_VISIBLE, 0, 0, this->save_bits_class);
        EXPECT_EQ(save_bits, this->foreground_window());
        this->activate_another_application(save_bits);

        const auto next = this->create_window(WS_POPUP | WS_VISIBLE);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, ASaveBitsWindowCreatedVisibleLosesTheRightFrom26100Revision5074)
    {
        this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_11_24H2);
        this->emu.version.set_windows_update_build_revision(5074);
        const auto save_bits = this->create_window(WS_POPUP | WS_VISIBLE, 0, 0, this->save_bits_class);
        EXPECT_EQ(save_bits, this->foreground_window());
        this->activate_another_application(save_bits);

        const auto next = this->create_window(WS_POPUP | WS_VISIBLE);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, AWindowCreatedVisibleAndMinimizedLeavesTheRightToTakeTheForeground)
    {
        const auto minimized = this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, SW_SHOWMINIMIZED);
        EXPECT_EQ(minimized, this->foreground_window());
        EXPECT_NE(0u, this->window_style(minimized) & WS_MINIMIZE);
        this->activate_another_application(minimized);

        const auto next = this->create_window(WS_POPUP | WS_VISIBLE);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, ACommandInYThatShowsNothingLeavesTheWindowHidden)
    {
        constexpr int k_sw_hide_in_the_low_byte = 0x100;
        for (const auto command : {SW_HIDE, k_sw_hide_in_the_low_byte, SW_FORCEMINIMIZE})
        {
            const auto hidden = this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, command);

            EXPECT_EQ(0u, this->window_style(hidden) & WS_VISIBLE) << command;
            EXPECT_FALSE(this->received(WM_SHOWWINDOW)) << command;
            EXPECT_EQ(0u, this->thread().active_window) << command;
        }
    }

    TEST_F(CreateWindowActivationTest, ACommandInYThatShowWindowDoesNotKnowLeavesTheWindowHiddenAndSetsTheError)
    {
        constexpr int k_y_coordinate = 100;
        const auto hidden = this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, k_y_coordinate);

        EXPECT_EQ(0u, this->window_style(hidden) & WS_VISIBLE);
        EXPECT_FALSE(this->received(WM_SHOWWINDOW));
        EXPECT_EQ(k_error_invalid_show_window_command, this->last_error());
    }

    TEST_F(CreateWindowActivationTest, AShellArrangementCommandInYShowsTheWindowWithoutActivatingIt)
    {
        struct arrangement_case
        {
            WINDOWS_VERSION build;
            int command;
            DWORD min_max_style;
        };

        constexpr int k_maximize_keeping_z_order_19041 = 19;
        constexpr int k_restore_keeping_z_order_19041 = 20;
        constexpr int k_restore_26100 = 16;
        constexpr int k_maximize_keeping_z_order_26100 = 17;

        const auto foreground = this->create_window(WS_POPUP | WS_VISIBLE);
        for (const auto& [build, command, min_max_style] :
             {arrangement_case{WINDOWS_VERSION::WINDOWS_10_22H2, k_maximize_keeping_z_order_19041, WS_MAXIMIZE},
              arrangement_case{WINDOWS_VERSION::WINDOWS_10_22H2, k_restore_keeping_z_order_19041, 0},
              arrangement_case{WINDOWS_VERSION::WINDOWS_11_24H2, k_restore_26100, 0},
              arrangement_case{WINDOWS_VERSION::WINDOWS_11_24H2, k_maximize_keeping_z_order_26100, WS_MAXIMIZE}})
        {
            this->emu.version.set_windows_build_number(build);
            const auto window = this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, command);

            EXPECT_NE(0u, this->window_style(window) & WS_VISIBLE) << command;
            EXPECT_EQ(min_max_style, this->window_style(window) & (WS_MINIMIZE | WS_MAXIMIZE)) << command;
            EXPECT_EQ(foreground, this->foreground_window()) << command;
            for (const auto activation_message : {WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS, WM_ACTIVATEAPP})
            {
                EXPECT_FALSE(this->received(activation_message)) << command << ' ' << activation_message;
            }
        }
    }

    TEST_F(CreateWindowActivationTest, ACommandInYThatDoesNotActivateSendsNoActivationMessages)
    {
        const auto foreground = this->create_window(WS_POPUP | WS_VISIBLE);
        for (const auto& [command, minimizes] : {std::pair{SW_SHOWNA, false}, std::pair{SW_SHOWNOACTIVATE, false},
                                                 std::pair{SW_SHOWMINNOACTIVE, true}, std::pair{SW_MINIMIZE, true}})
        {
            const auto window = this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, command);

            EXPECT_TRUE(this->received(WM_SHOWWINDOW)) << command;
            EXPECT_EQ(minimizes, (this->window_style(window) & WS_MINIMIZE) != 0) << command;
            EXPECT_EQ(foreground, this->foreground_window()) << command;
            for (const auto activation_message : {WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS, WM_ACTIVATEAPP})
            {
                EXPECT_FALSE(this->received(activation_message)) << command << ' ' << activation_message;
            }
        }
    }

    TEST_F(CreateWindowActivationTest, AWindowMinimizedWithoutActivationByItsCreationMessagesStaysInactive)
    {
        const auto foreground = this->create_window(WS_POPUP | WS_VISIBLE);
        const auto minimized =
            this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, SW_SHOWMINIMIZED, 0, [this](const delivered_message& message) {
                if (message.message == WM_CREATE)
                {
                    this->show_window(message.window, SW_SHOWMINNOACTIVE);
                }
            });

        EXPECT_NE(0u, this->window_style(minimized) & WS_VISIBLE);
        EXPECT_NE(0u, this->window_style(minimized) & WS_MINIMIZE);
        EXPECT_EQ(foreground, this->foreground_window());
        EXPECT_EQ(foreground, this->thread().active_window);
        for (const auto activation_message : {WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS, WM_ACTIVATEAPP})
        {
            EXPECT_FALSE(this->received(activation_message)) << activation_message;
        }
    }

    TEST_F(CreateWindowActivationTest, AWindowActivatedDuringItsCreationKeepsTheRightToTakeTheForeground)
    {
        this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, SW_SHOWMINIMIZED);
        const auto activated = this->create_window(
            WS_POPUP | WS_VISIBLE, 0, 0, 0, [this](const delivered_message& message) { this->set_foreground_window_on_create(message); });
        EXPECT_EQ(activated, this->foreground_window());
        this->activate_another_application(activated);

        const auto next = this->create_window(WS_POPUP | WS_VISIBLE);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, AWindowActivatedDuringItsCreationIsShownWithoutActivationMessages)
    {
        for (const auto class_atom : {this->plain_class, this->save_bits_class})
        {
            const auto activated = this->create_window(WS_POPUP | WS_VISIBLE, 0, 0, class_atom, [this](const delivered_message& message) {
                this->set_foreground_window_on_create(message);
            });

            EXPECT_EQ(activated, this->foreground_window()) << class_atom;
            EXPECT_TRUE(this->received(WM_SHOWWINDOW)) << class_atom;
            for (const auto activation_message : {WM_NCACTIVATE, WM_ACTIVATE, WM_SETFOCUS, WM_ACTIVATEAPP})
            {
                EXPECT_FALSE(this->received(activation_message)) << class_atom << ' ' << activation_message;
            }
        }
    }

    TEST_F(CreateWindowActivationTest, RestoringAWindowCreatedMinimizedAsTheForegroundWindowLosesTheRightFrom26100Revision5074)
    {
        this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_11_24H2);
        this->emu.version.set_windows_update_build_revision(5074);
        this->create_window(WS_OVERLAPPED | WS_VISIBLE, k_cw_usedefault, SW_SHOWMINIMIZED);
        const auto restored =
            this->create_window(WS_OVERLAPPED | WS_VISIBLE | WS_MINIMIZE, k_cw_usedefault, SW_SHOWNOACTIVATE, 0,
                                [this](const delivered_message& message) { this->set_foreground_window_on_create(message); });
        EXPECT_EQ(restored, this->foreground_window());
        EXPECT_EQ(0u, this->window_style(restored) & WS_MINIMIZE);
        this->activate_another_application(restored);

        const auto next = this->create_window(WS_POPUP | WS_VISIBLE);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(CreateWindowActivationTest, AWindowCreatedVisibleTakesThePositionItsWindowProcedureWrites)
    {
        int changing_count{};
        uint32_t changed_flags{};
        uint64_t size{};
        const auto window = this->create_window(WS_CAPTION | WS_THICKFRAME | WS_VISIBLE, 10, 20, 0, [&](const delivered_message& message) {
            if (message.message == WM_WINDOWPOSCHANGING)
            {
                auto position = this->emu.memory.read_memory<EMU_WINDOWPOS>(message.window_pos);
                position.x = -123;
                position.y = -456;
                position.cx = 800;
                position.cy = 600;
                position.flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
                this->emu.memory.write_memory(message.window_pos, &position, sizeof(position));
                ++changing_count;
            }
            else if (message.message == WM_WINDOWPOSCHANGED)
            {
                changed_flags = this->emu.memory.read_memory<EMU_WINDOWPOS>(message.window_pos).flags;
            }
            else if (message.message == WM_SIZE)
            {
                size = message.l_param;
            }
        });

        const auto& win = *this->emu.process.windows.get(window);
        EXPECT_EQ(2, changing_count) << testing::PrintToString(this->messages);
        EXPECT_NE(0u, changed_flags & SWP_SHOWWINDOW);
        EXPECT_EQ(-123, win.x);
        EXPECT_EQ(-456, win.y);
        EXPECT_EQ(800, win.width);
        EXPECT_EQ(600, win.height);
        EXPECT_EQ(win.client_width(), static_cast<uint16_t>(size));
        EXPECT_EQ(win.client_height(), static_cast<uint16_t>(size >> std::numeric_limits<uint16_t>::digits));
    }

    TEST_F(CreateWindowActivationTest, AWindowTheHostActivatesWhileItIsShownStillReceivesItsActivation)
    {
        bool host_activated{};
        const auto window = this->create_window(WS_POPUP | WS_VISIBLE, 0, 0, 0, [&](const delivered_message& message) {
            if (message.message == WM_WINDOWPOSCHANGING && !std::exchange(host_activated, true))
            {
                this->emu.handle_ui_event({.window = message.window, .message = WM_ACTIVATE, .wParam = WA_ACTIVE});
            }
        });

        EXPECT_TRUE(host_activated);
        EXPECT_TRUE(this->received(WM_NCACTIVATE)) << testing::PrintToString(this->messages);
        EXPECT_TRUE(this->received(WM_ACTIVATE));
        EXPECT_TRUE(this->received(WM_SETFOCUS));
        EXPECT_EQ(window, this->thread().active_window);
    }
}
