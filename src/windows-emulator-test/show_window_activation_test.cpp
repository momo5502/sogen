#include "std_include.hpp"

#include "callback_test_utils.hpp"

#include <user_callback_dispatch.hpp>
#include <utils/finally.hpp>

namespace sogen::syscalls
{
    BOOL handle_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
    BOOL completion_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
    BOOL handle_NtUserSetForegroundWindow(const syscall_context& c, hwnd hwnd);
    BOOL completion_NtUserSetForegroundWindow(const syscall_context& c);
    BOOL handle_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd window, UINT min, UINT max, UINT flags);
    BOOL completion_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd window, UINT min, UINT max, UINT flags);
    uint64_t handle_NtUserMessageCall(const syscall_context& c, hwnd window, UINT message, uint64_t w_param, uint64_t l_param,
                                      uint64_t result_info, DWORD type, BOOL ansi);
    uint64_t completion_NtUserMessageCall(const syscall_context& c, hwnd window, UINT message, uint64_t w_param, uint64_t l_param,
                                          uint64_t result_info, DWORD type, BOOL ansi);
    BOOL handle_NtUserSetWindowPos(const syscall_context& c, hwnd hWnd, hwnd hwnd_insert_after, int x, int y, int cx, int cy, UINT flags);
    BOOL completion_NtUserSetWindowPos(const syscall_context& c, hwnd hWnd, hwnd hwnd_insert_after, int x, int y, int cx, int cy,
                                       UINT flags);
    BOOL handle_NtUserDestroyWindow(const syscall_context& c, hwnd window);
    BOOL completion_NtUserDestroyWindow(const syscall_context& c, hwnd window);
    uint64_t handle_NtUserBeginDeferWindowPos(const syscall_context& c, int count);
    uint64_t handle_NtUserDeferWindowPosAndBand(const syscall_context& c, uint64_t batch_handle, hwnd window, hwnd window_insert_after,
                                                int x, int y, int width, int height, UINT flags, uint32_t band, BOOL use_band);
    BOOL handle_NtUserEndDeferWindowPosEx(const syscall_context& c, uint64_t batch_handle, BOOL async);
    BOOL completion_NtUserEndDeferWindowPosEx(const syscall_context& c, uint64_t batch_handle, BOOL async);
}

namespace sogen::test
{
    namespace
    {
        constexpr std::u16string_view k_plain_class = u"ShowWindowActivationTestClass";
        constexpr std::u16string_view k_save_bits_class = u"ShowWindowActivationTestSaveBitsClass";

        struct dword_callback_args
        {
            uint64_t pwnd;
            uint32_t msg;
            uint64_t w_param;
            uint64_t l_param;
            uint64_t x_param;
            uint64_t xpfn_proc;
        };

        struct activation_message
        {
            uint64_t pwnd;
            UINT message;
            uint64_t w_param;
            uint64_t l_param;

            bool operator==(const activation_message&) const = default;
        };

        class ShowWindowActivationTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                // IncVisWindows treats the right to take the foreground differently from 10.0.26100.5074 on, whatever the
                // emulation root is.
                this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_10_22H2);

                EMU_WNDCLASSEX save_bits_class{};
                save_bits_class.style = CS_SAVEBITS;
                this->emu.process.classes.insert_or_assign(
                    std::u16string{k_save_bits_class},
                    process_context::class_entry{0, save_bits_class, {}, 0, std::u16string{k_save_bits_class}});
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            emulator_thread& thread()
            {
                return *this->emu.vcpu(0).active_thread;
            }

            template <typename F>
            decltype(auto) on_thread(emulator_thread& thread, F&& fn)
            {
                auto& active = this->emu.vcpu(0).active_thread;
                const auto restore = utils::finally([&active, previous = active] { active = previous; });
                active = &thread;
                return std::forward<F>(fn)();
            }

            emulator_thread& move_window_to_new_thread(const hwnd window)
            {
                const auto id = this->thread().id + 1;
                const auto handle =
                    this->emu.process.threads.store(emulator_thread{this->emu.memory, this->emu.process, 0, 0, 0, 0, id, false});
                this->emu.process.windows.get(window)->thread_id = id;
                return *this->emu.process.threads.get(handle);
            }

            hwnd create_window(const std::u16string_view class_name = k_plain_class, const uint32_t ex_style = 0,
                               const uint32_t style = WS_POPUP, const hwnd owner = 0)
            {
                const auto* owner_win = this->emu.process.windows.get(owner);
                auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
                win.handle = handle.bits;
                win.parent_handle = this->emu.process.default_desktop_window_handle.bits;
                win.owner_handle = owner;
                win.thread_id = this->thread().id;
                win.class_name = class_name;
                win.style = style;
                win.ex_style = ex_style;
                win.width = 50;
                win.height = 50;
                win.guest.access([&](USER_WINDOW& guest_win) { guest_win.spwndOwner = owner_win ? owner_win->guest.value() : 0; });
                return win.handle;
            }

            std::pair<uint32_t, hwnd> dispatched_message()
            {
                const auto rsp = this->context().x64_cpu().read_stack_pointer();
                const auto callout = this->emu.memory.read_memory<user_callout_frame>(rsp);
                const auto args = this->emu.memory.read_memory<dword_callback_args>(callout.buffer);
                for (const auto& [_, win] : this->emu.process.windows)
                {
                    if (win.guest.value() == args.pwnd)
                    {
                        return {args.msg, win.handle};
                    }
                }

                return {args.msg, 0};
            }

            // Runs the messages a call sends, as if each window procedure returned 0 right away.
            template <typename Completion>
            void run_sent_messages(const syscall_context& call, const Completion& complete,
                                   const std::function<void(uint32_t, hwnd)>& on_message = {}, const uint64_t callback_result = 0)
            {
                std::pair<uint32_t, hwnd> sent_message{};
                complete_callbacks(
                    call, FALSE,
                    [&](const syscall_context& completion) {
                        if (on_message)
                        {
                            on_message(sent_message.first, sent_message.second);
                        }
                        return complete(completion);
                    },
                    [&] {
                        if (on_message)
                        {
                            sent_message = this->dispatched_message();
                        }
                        return callback_result;
                    });
            }

            void service_nested_send_while_waiting(const hwnd window)
            {
                auto& receiver = this->thread();
                receiver.sent_message_waits.push_back({.callback_depth = receiver.callback_stack.size()});
                EXPECT_FALSE(receiver.is_thread_ready(this->emu));
                receiver.pending_sent_messages.push_back({.window = window, .message = WM_APP});
                auto send_wait = this->context();
                syscalls::handle_NtUserMessageCall(send_wait, 0, 0, 0, 0, 0, 0, FALSE);
                ASSERT_TRUE(send_wait.run_callback);
                EXPECT_EQ(std::make_pair(static_cast<uint32_t>(WM_APP), window), this->dispatched_message());
                receiver.sent_message_waits.back().result = 17;
                const auto send_result = complete_callbacks(
                    send_wait, uint64_t{},
                    [&](const syscall_context& completion) {
                        const auto result = syscalls::completion_NtUserMessageCall(completion, 0, 0, 0, 0, 0, 0, FALSE);
                        EXPECT_FALSE(completion.run_callback);
                        return result;
                    },
                    [] { return 0; });
                EXPECT_EQ(17u, send_result);
            }

            DWORD min_max_style(const hwnd target)
            {
                return this->emu.process.windows.get(target)->guest.read().dwStyle & (WS_MINIMIZE | WS_MAXIMIZE);
            }

            bool is_visible(const hwnd target)
            {
                return (this->emu.process.windows.get(target)->guest.read().dwStyle & WS_VISIBLE) != 0;
            }

            void show_window(const hwnd target, const LONG cmd_show)
            {
                auto call = this->context();
                (void)syscalls::handle_NtUserShowWindow(call, target, cmd_show);
                this->run_sent_messages(call, [&](const syscall_context& completion) {
                    return syscalls::completion_NtUserShowWindow(completion, target, cmd_show);
                });
            }

            void hide_with_set_window_pos(const hwnd target)
            {
                constexpr UINT flags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
                auto call = this->context();
                (void)syscalls::handle_NtUserSetWindowPos(call, target, 0, 0, 0, 0, 0, flags);
                this->run_sent_messages(call, [&](const syscall_context& completion) {
                    return syscalls::completion_NtUserSetWindowPos(completion, target, 0, 0, 0, 0, 0, flags);
                });
            }

            void defer_window_positions(const std::vector<std::pair<hwnd, UINT>>& visibility_changes,
                                        const std::function<void(uint32_t, hwnd)>& on_message = {})
            {
                constexpr UINT keep_position = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
                const auto batch = syscalls::handle_NtUserBeginDeferWindowPos(this->context(), static_cast<int>(visibility_changes.size()));
                for (const auto& [target, flags] : visibility_changes)
                {
                    (void)syscalls::handle_NtUserDeferWindowPosAndBand(this->context(), batch, target, 0, 0, 0, 0, 0, flags | keep_position,
                                                                       0, FALSE);
                }

                auto call = this->context();
                (void)syscalls::handle_NtUserEndDeferWindowPosEx(call, batch, FALSE);
                this->run_sent_messages(
                    call,
                    [&](const syscall_context& completion) {
                        return syscalls::completion_NtUserEndDeferWindowPosEx(completion, batch, FALSE);
                    },
                    on_message);
            }

            void destroy_window(const hwnd target, const std::function<void(uint32_t, hwnd)>& on_message = {})
            {
                auto call = this->context();
                (void)syscalls::handle_NtUserDestroyWindow(call, target);
                this->run_sent_messages(
                    call, [&](const syscall_context& completion) { return syscalls::completion_NtUserDestroyWindow(completion, target); },
                    on_message);
            }

            hwnd foreground_window() const
            {
                return this->emu.process.user_handles.get_server_info().read().foregroundWindow;
            }

            void activate_another_application(const hwnd foreground)
            {
                this->emu.handle_ui_event({.window = foreground, .message = WM_ACTIVATE, .wParam = WA_INACTIVE});
            }

            void click(const hwnd target)
            {
                this->emu.handle_ui_event({.window = target, .message = WM_LBUTTONDOWN, .wParam = MK_LBUTTON});
            }

            BOOL set_foreground_window(const hwnd target, const bool allow_deactivation = true)
            {
                this->activation_messages.clear();
                auto call = this->context();
                const auto result = syscalls::handle_NtUserSetForegroundWindow(call, target);
                return complete_callbacks(call, result, syscalls::completion_NtUserSetForegroundWindow, [&] {
                    const auto rsp = call.x64_cpu().read_stack_pointer();
                    const auto callout = this->emu.memory.read_memory<user_callout_frame>(rsp);
                    this->activation_messages.push_back(this->emu.memory.read_memory<activation_message>(callout.buffer));
                    return allow_deactivation;
                });
            }

            std::vector<activation_message> activation_messages;

            windows_emulator emu = create_sample_emulator();
        };
    }

    TEST_F(ShowWindowActivationTest, TheFirstWindowShownTakesTheForeground)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();

        this->show_window(first, SW_SHOW);
        EXPECT_EQ(first, this->foreground_window());
        EXPECT_EQ(first, this->thread().active_window);

        this->show_window(second, SW_SHOWNORMAL);
        EXPECT_EQ(second, this->foreground_window());
        EXPECT_EQ(second, this->thread().active_window);
    }

    TEST_F(ShowWindowActivationTest, ShowingWithoutActivationKeepsTheRightToTakeTheForeground)
    {
        const auto not_activated = this->create_window();
        const auto not_activated_either = this->create_window();
        const auto activated = this->create_window();

        this->show_window(not_activated, SW_SHOWNA);
        this->show_window(not_activated_either, SW_SHOWNOACTIVATE);
        EXPECT_EQ(0u, this->thread().active_window);

        this->show_window(activated, SW_SHOWDEFAULT);
        EXPECT_EQ(activated, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowShownWhileAnotherApplicationIsInTheForegroundOnlyBecomesActive)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        this->show_window(first, SW_SHOW);
        this->activate_another_application(first);

        this->show_window(second, SW_SHOW);
        EXPECT_EQ(second, this->thread().active_window);
        EXPECT_NE(second, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowActivatedBeforeItIsVisibleLeavesTheRightToTakeTheForeground)
    {
        const auto save_bits = this->create_window(k_save_bits_class);
        const auto next = this->create_window();
        this->show_window(save_bits, SW_SHOW);
        this->activate_another_application(save_bits);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowActivatedBeforeItIsVisibleLeavesTheRightOn26100Revision1742)
    {
        this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_11_24H2);
        this->emu.version.set_windows_update_build_revision(1742);
        const auto save_bits = this->create_window(k_save_bits_class);
        const auto next = this->create_window();
        this->show_window(save_bits, SW_SHOW);
        this->activate_another_application(save_bits);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowActivatedBeforeItIsVisibleLosesTheRightFrom26100Revision5074)
    {
        this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_11_24H2);
        this->emu.version.set_windows_update_build_revision(5074);
        const auto save_bits = this->create_window(k_save_bits_class);
        const auto next = this->create_window();
        this->show_window(save_bits, SW_SHOW);
        this->activate_another_application(save_bits);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, ANoActivateWindowBecomesActiveButSpendsTheRightToTakeTheForeground)
    {
        const auto no_activate = this->create_window(k_plain_class, WS_EX_NOACTIVATE);
        const auto next = this->create_window();

        this->show_window(no_activate, SW_SHOW);
        EXPECT_EQ(no_activate, this->thread().active_window);
        EXPECT_NE(no_activate, this->foreground_window());

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowShownMinimizedOrMaximizedTakesTheForeground)
    {
        const auto minimized = this->create_window();
        const auto maximized = this->create_window();

        this->show_window(minimized, SW_SHOWMINIMIZED);
        EXPECT_EQ(minimized, this->foreground_window());

        this->show_window(maximized, SW_SHOWMAXIMIZED);
        EXPECT_EQ(maximized, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, RestoringAHiddenMinimizedWindowTakesTheForeground)
    {
        const auto minimized = this->create_window(k_plain_class, 0, WS_POPUP | WS_MINIMIZE);

        this->show_window(minimized, SW_RESTORE);
        EXPECT_EQ(minimized, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AMinimizedWindowShownMinimizedStaysInactive)
    {
        const auto minimized = this->create_window(k_plain_class, 0, WS_POPUP | WS_MINIMIZE);

        this->show_window(minimized, SW_SHOWMINIMIZED);
        EXPECT_EQ(0u, this->thread().active_window);
        EXPECT_NE(minimized, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, RestoringAMinimizedWindowLeavesNoRightToTakeTheForeground)
    {
        const auto restored = this->create_window(k_plain_class, 0, WS_POPUP | WS_MINIMIZE);
        const auto next = this->create_window();
        this->show_window(restored, SW_RESTORE);
        this->activate_another_application(restored);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowShownMinimizedLeavesTheRightToTakeTheForeground)
    {
        const auto minimized = this->create_window();
        const auto next = this->create_window();
        this->show_window(minimized, SW_SHOWMINIMIZED);
        this->activate_another_application(minimized);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AVisibleWindowThatIsMinimizedNoLongerCounts)
    {
        const auto minimized_later = this->create_window();
        const auto shown_minimized = this->create_window();
        const auto next = this->create_window();
        this->show_window(minimized_later, SW_SHOWNA);
        this->show_window(minimized_later, SW_SHOWMINNOACTIVE);
        this->show_window(shown_minimized, SW_SHOWMINIMIZED);
        this->activate_another_application(shown_minimized);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AVisibleWindowThatIsRestoredCountsAgain)
    {
        const auto restored = this->create_window();
        const auto shown_minimized = this->create_window();
        const auto next = this->create_window();
        this->show_window(restored, SW_SHOWMINNOACTIVE);
        this->show_window(restored, SW_SHOWNOACTIVATE);
        this->show_window(shown_minimized, SW_SHOWMINIMIZED);
        this->activate_another_application(shown_minimized);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AMaximizedWindowRestoredWithoutActivationIsActivatedBeforeItIsVisible)
    {
        const auto save_bits = this->create_window(k_save_bits_class, 0, WS_POPUP | WS_MAXIMIZE);
        const auto next = this->create_window();
        this->show_window(save_bits, SW_SHOWNOACTIVATE);
        this->show_window(save_bits, SW_HIDE);
        this->show_window(save_bits, SW_SHOWNORMAL);
        this->activate_another_application(save_bits);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, RestoringAWindowMinimizedWhileMaximizedMaximizesItAgain)
    {
        const auto restored = this->create_window(k_plain_class, 0, WS_POPUP | WS_MAXIMIZE);
        const auto shown_normal = this->create_window(k_plain_class, 0, WS_POPUP | WS_MAXIMIZE);
        this->show_window(restored, SW_SHOWMINNOACTIVE);
        this->show_window(shown_normal, SW_SHOWMINNOACTIVE);
        EXPECT_EQ(static_cast<DWORD>(WS_MINIMIZE), this->min_max_style(restored));

        this->show_window(restored, SW_RESTORE);
        this->show_window(shown_normal, SW_SHOWNORMAL);
        EXPECT_EQ(static_cast<DWORD>(WS_MAXIMIZE), this->min_max_style(restored));
        EXPECT_EQ(0u, this->min_max_style(shown_normal));
    }

    TEST_F(ShowWindowActivationTest, RestoringTheOnlyVisibleWindowFromMinimizedTakesTheForegroundAndKeepsTheRight)
    {
        const auto restored = this->create_window();
        const auto next = this->create_window();
        this->show_window(restored, SW_SHOWMINNOACTIVE);
        EXPECT_EQ(0u, this->thread().active_window);

        this->show_window(restored, SW_RESTORE);
        EXPECT_EQ(restored, this->thread().active_window);
        EXPECT_EQ(restored, this->foreground_window());
        this->activate_another_application(restored);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, RestoringAWindowBesideAnotherVisibleOneActivatesItAndSpendsTheRight)
    {
        const auto restored = this->create_window();
        const auto visible = this->create_window();
        const auto next = this->create_window();
        this->show_window(restored, SW_SHOWMINNOACTIVE);
        this->show_window(visible, SW_SHOWNA);

        this->show_window(restored, SW_RESTORE);
        EXPECT_EQ(restored, this->foreground_window());
        this->activate_another_application(restored);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, MaximizingAVisibleWindowActivatesItAndSpendsTheRight)
    {
        const auto maximized = this->create_window();
        const auto next = this->create_window();
        this->show_window(maximized, SW_SHOWNA);

        this->show_window(maximized, SW_SHOWMAXIMIZED);
        EXPECT_EQ(maximized, this->thread().active_window);
        EXPECT_EQ(maximized, this->foreground_window());
        this->activate_another_application(maximized);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, ACommandThatChangesNothingLeavesAVisibleWindowInactive)
    {
        const auto shown = this->create_window();
        this->show_window(shown, SW_SHOWNA);

        this->show_window(shown, SW_SHOW);
        this->show_window(shown, SW_RESTORE);
        EXPECT_EQ(0u, this->thread().active_window);
        EXPECT_NE(shown, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, RestoringTheForegroundWindowSpendsTheRightFrom26100Revision5074)
    {
        this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_11_24H2);
        this->emu.version.set_windows_update_build_revision(5074);
        const auto restored = this->create_window();
        const auto next = this->create_window();
        this->show_window(restored, SW_SHOWMINIMIZED);
        this->show_window(restored, SW_RESTORE);
        this->activate_another_application(restored);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AClickSpendsTheRightToTakeTheForeground)
    {
        const auto clicked = this->create_window();
        const auto next = this->create_window();
        this->show_window(clicked, SW_SHOWNA);
        this->click(clicked);
        EXPECT_EQ(clicked, this->foreground_window());
        this->activate_another_application(clicked);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, SetForegroundWindowSpendsTheRightToTakeTheForeground)
    {
        const auto first = this->create_window();
        const auto next = this->create_window();
        this->show_window(first, SW_SHOWNA);
        EXPECT_TRUE(this->set_foreground_window(first));
        this->activate_another_application(first);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AHiddenForegroundWindowIsActivatedBeforeItIsShown)
    {
        const auto hidden = this->create_window();

        ASSERT_TRUE(this->set_foreground_window(hidden));
        const auto pwnd = this->emu.process.windows.get(hidden)->guest.value();
        const std::vector<activation_message> expected{{.pwnd = pwnd, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = 0},
                                                       {.pwnd = pwnd, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = 0},
                                                       {.pwnd = pwnd, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
                                                       {.pwnd = pwnd, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0}};
        EXPECT_EQ(expected, this->activation_messages);
        const auto queued_messages = this->thread().message_queue.size();

        this->show_window(hidden, SW_SHOW);

        EXPECT_EQ(queued_messages, this->thread().message_queue.size());
        EXPECT_EQ(hidden, this->foreground_window());
        EXPECT_EQ(hidden, this->thread().active_window);
    }

    TEST_F(ShowWindowActivationTest, HostActivationOnlyQueuesMessagesWhenForegroundChanges)
    {
        const auto window = this->create_window();
        ASSERT_TRUE(this->set_foreground_window(window));
        auto& queue = this->thread().message_queue;
        const auto before = queue.size();

        const ui_event gained{.window = window, .message = WM_ACTIVATE, .wParam = WA_ACTIVE};
        this->emu.handle_ui_event(gained);
        EXPECT_EQ(before, queue.size());

        this->activate_another_application(window);
        ASSERT_EQ(before + 2, queue.size());
        EXPECT_EQ(WM_ACTIVATE, queue[before].message);
        EXPECT_EQ(WA_INACTIVE, queue[before].wParam);
        EXPECT_EQ(WM_KILLFOCUS, queue[before + 1].message);

        this->emu.handle_ui_event(gained);
        ASSERT_EQ(before + 4, queue.size());
        EXPECT_EQ(WM_ACTIVATE, queue[before + 2].message);
        EXPECT_EQ(WA_ACTIVE, queue[before + 2].wParam);
        EXPECT_EQ(WM_SETFOCUS, queue[before + 3].message);
        EXPECT_EQ(window, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, SwitchingForegroundWindowsSendsDeactivationBeforeActivation)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        ASSERT_TRUE(this->set_foreground_window(first));

        ASSERT_TRUE(this->set_foreground_window(second));
        const auto old_pwnd = this->emu.process.windows.get(first)->guest.value();
        const auto new_pwnd = this->emu.process.windows.get(second)->guest.value();
        const std::vector<activation_message> expected{
            {.pwnd = old_pwnd, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = second},
            {.pwnd = old_pwnd, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = second},
            {.pwnd = new_pwnd, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = first},
            {.pwnd = new_pwnd, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = first},
            {.pwnd = old_pwnd, .message = WM_KILLFOCUS, .w_param = second, .l_param = 0},
            {.pwnd = new_pwnd, .message = WM_SETFOCUS, .w_param = first, .l_param = 0}};
        EXPECT_EQ(expected, this->activation_messages);
        EXPECT_EQ(second, this->thread().focus_window);
    }

    TEST_F(ShowWindowActivationTest, NonClientDeactivationCanRejectTheForegroundChange)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        ASSERT_TRUE(this->set_foreground_window(first));

        EXPECT_FALSE(this->set_foreground_window(second, false));
        ASSERT_EQ(1u, this->activation_messages.size());
        EXPECT_EQ(WM_NCACTIVATE, this->activation_messages.front().message);
        EXPECT_EQ(first, this->foreground_window());
        EXPECT_EQ(first, this->thread().focus_window);
    }

    TEST_F(ShowWindowActivationTest, SwitchingForegroundThreadsTransfersFocusAndNotifiesBothApplications)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        const auto old_thread_id = this->thread().id;
        const auto& new_thread = this->move_window_to_new_thread(second);
        ASSERT_TRUE(this->set_foreground_window(first));
        ASSERT_EQ(first, this->thread().focus_window);

        ASSERT_TRUE(this->set_foreground_window(second));

        EXPECT_EQ(second, this->foreground_window());
        EXPECT_EQ(0u, this->thread().active_window);
        EXPECT_EQ(0u, this->thread().focus_window);
        EXPECT_EQ(second, new_thread.focus_window);
        const auto first_pwnd = this->emu.process.windows.get(first)->guest.value();
        const std::vector<activation_message> expected{
            {.pwnd = first_pwnd, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = 0},
            {.pwnd = first_pwnd, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = 0},
            {.pwnd = first_pwnd, .message = WM_ACTIVATEAPP, .w_param = FALSE, .l_param = new_thread.id},
            {.pwnd = first_pwnd, .message = WM_KILLFOCUS, .w_param = 0, .l_param = 0}};
        EXPECT_EQ(expected, this->activation_messages);

        const auto& pending = new_thread.pending_sent_messages;
        ASSERT_EQ(4u, pending.size());
        EXPECT_EQ(second, pending.front().window);
        EXPECT_EQ(WM_ACTIVATEAPP, pending.front().message);
        EXPECT_EQ(TRUE, pending.front().w_param);
        EXPECT_EQ(old_thread_id, pending.front().l_param);
        EXPECT_EQ(WM_NCACTIVATE, pending[1].message);
        EXPECT_EQ(0u, pending[1].l_param);
        EXPECT_EQ(WM_ACTIVATE, pending[2].message);
        EXPECT_EQ(0u, pending[2].l_param);
        EXPECT_EQ(WM_SETFOCUS, pending[3].message);
    }

    TEST_F(ShowWindowActivationTest, NonClientDeactivationCannotVetoAnotherThreadsForeground)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        const auto& new_thread = this->move_window_to_new_thread(second);
        ASSERT_TRUE(this->set_foreground_window(first));

        EXPECT_TRUE(this->set_foreground_window(second, false));
        EXPECT_EQ(second, this->foreground_window());
        EXPECT_EQ(first, this->thread().active_window);
        EXPECT_EQ(first, this->thread().focus_window);
        EXPECT_EQ(second, new_thread.focus_window);
        ASSERT_EQ(1u, this->activation_messages.size());
        EXPECT_EQ(WM_NCACTIVATE, this->activation_messages.front().message);
        EXPECT_EQ(FALSE, this->activation_messages.front().w_param);
        ASSERT_FALSE(new_thread.pending_sent_messages.empty());
        EXPECT_EQ(WM_ACTIVATEAPP, new_thread.pending_sent_messages.front().message);
    }

    TEST_F(ShowWindowActivationTest, AThirdThreadCannotBypassTheOwningThreadsDeactivationVeto)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        auto& caller = this->move_window_to_new_thread(this->create_window());
        const auto storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, storage);
        const emulator_object<msg> message{this->emu.memory, storage};

        for (const bool allow_deactivation : {false, true})
        {
            SCOPED_TRACE(allow_deactivation);
            this->emu.set_foreground_window(first);
            ASSERT_TRUE(this->on_thread(caller, [&] { return this->set_foreground_window(second); }));
            EXPECT_EQ(first, this->foreground_window());
            EXPECT_EQ(first, this->thread().focus_window);

            this->service_nested_send_while_waiting(first);
            EXPECT_EQ(first, this->foreground_window());

            this->thread().post_message(this->emu, {.window = first, .message = WM_USER});
            auto call = this->context();
            syscalls::handle_NtUserPeekMessage(call, message, 0, 0, 0, PM_REMOVE);
            std::vector<std::pair<uint32_t, hwnd>> messages;
            this->run_sent_messages(
                call,
                [&](const syscall_context& completion) {
                    const auto result = syscalls::completion_NtUserPeekMessage(completion, message, 0, 0, 0, PM_REMOVE);
                    if (!completion.run_callback)
                    {
                        EXPECT_TRUE(result);
                    }
                    return result;
                },
                [&](const uint32_t id, const hwnd window) { messages.emplace_back(id, window); }, allow_deactivation);
            EXPECT_EQ(WM_USER, message.read().message);
            std::vector<std::pair<uint32_t, hwnd>> expected{{WM_NCACTIVATE, first}};
            if (allow_deactivation)
            {
                expected.emplace_back(WM_ACTIVATE, first);
                expected.emplace_back(WM_NCACTIVATE, second);
                expected.emplace_back(WM_ACTIVATE, second);
                expected.emplace_back(WM_KILLFOCUS, first);
                expected.emplace_back(WM_SETFOCUS, second);
            }
            EXPECT_EQ(expected, messages);
            const auto foreground = allow_deactivation ? second : first;
            EXPECT_EQ(foreground, this->foreground_window());
            EXPECT_EQ(foreground, this->thread().active_window);
            EXPECT_EQ(foreground, this->thread().focus_window);
        }
    }

    TEST_F(ShowWindowActivationTest, TheIncomingThreadTakesForegroundBeforeTheOldThreadProcessesDeactivation)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        auto& old_thread = this->thread();
        auto& new_thread = this->move_window_to_new_thread(second);
        const auto storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
        ASSERT_NE(0u, storage);
        const emulator_object<msg> message{this->emu.memory, storage};

        for (const bool allow_deactivation : {false, true})
        {
            SCOPED_TRACE(allow_deactivation);
            this->emu.set_foreground_window(first);
            ASSERT_TRUE(this->on_thread(new_thread, [&] { return this->set_foreground_window(second); }));
            EXPECT_EQ(second, this->foreground_window());
            EXPECT_EQ(second, new_thread.focus_window);
            EXPECT_EQ(first, old_thread.active_window);
            EXPECT_EQ(first, old_thread.focus_window);

            this->service_nested_send_while_waiting(first);
            EXPECT_EQ(second, this->foreground_window());
            EXPECT_EQ(first, old_thread.active_window);
            EXPECT_EQ(first, old_thread.focus_window);

            auto call = this->context();
            syscalls::handle_NtUserPeekMessage(call, message, 0, 0, 0, PM_REMOVE);
            std::vector<std::pair<uint32_t, hwnd>> messages;
            this->run_sent_messages(
                call,
                [&](const syscall_context& completion) {
                    return syscalls::completion_NtUserPeekMessage(completion, message, 0, 0, 0, PM_REMOVE);
                },
                [&](const uint32_t id, const hwnd window) { messages.emplace_back(id, window); }, allow_deactivation);
            std::vector<std::pair<uint32_t, hwnd>> expected{{WM_NCACTIVATE, first}};
            if (allow_deactivation)
            {
                expected.emplace_back(WM_ACTIVATE, first);
                expected.emplace_back(WM_ACTIVATEAPP, first);
                expected.emplace_back(WM_KILLFOCUS, first);
            }
            EXPECT_EQ(expected, messages);
            EXPECT_EQ(second, this->foreground_window());
            EXPECT_EQ(allow_deactivation ? 0 : first, old_thread.active_window);
            EXPECT_EQ(allow_deactivation ? 0 : first, old_thread.focus_window);
        }
    }

    TEST_F(ShowWindowActivationTest, ReactivatingTheForegroundThreadKeepsTheRightToTakeTheForeground)
    {
        const auto minimized = this->create_window();
        const auto other = this->create_window();
        const auto next = this->create_window();
        this->show_window(minimized, SW_SHOWMINIMIZED);
        this->show_window(other, SW_SHOWNA);

        this->click(minimized);
        EXPECT_TRUE(this->set_foreground_window(other));
        this->activate_another_application(other);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowShownAfterTheLastVisibleWindowIsDestroyedTakesTheForeground)
    {
        const auto splash = this->create_window();
        const auto main = this->create_window();
        this->show_window(splash, SW_SHOW);

        this->destroy_window(splash);

        this->show_window(main, SW_SHOW);
        EXPECT_EQ(main, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, DestroyingTheLastVisibleWindowGivesBackTheRightBeforeItsDestroyMessage)
    {
        const auto splash = this->create_window();
        const auto shown_while_destroying = this->create_window();
        const auto next = this->create_window();
        this->show_window(splash, SW_SHOW);

        this->destroy_window(splash, [&](const uint32_t message, hwnd) {
            if (message == WM_DESTROY)
            {
                EXPECT_FALSE(this->is_visible(splash));
                this->show_window(shown_while_destroying, SW_SHOWNA);
            }
        });
        ASSERT_TRUE(this->is_visible(shown_while_destroying));

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, DestroyingAWindowDestroysTheWindowsItOwnsBeforeItsDestroyMessage)
    {
        const auto owner = this->create_window();
        const auto owned = this->create_window(k_plain_class, 0, WS_POPUP, owner);
        this->show_window(owner, SW_SHOW);
        this->show_window(owned, SW_SHOWNA);

        std::vector<std::pair<hwnd, uint32_t>> destroy_messages{};
        this->destroy_window(owner, [&](const uint32_t message, const hwnd target) {
            if (message != WM_DESTROY && message != WM_NCDESTROY)
            {
                return;
            }

            destroy_messages.emplace_back(target, message);
            if (message == WM_DESTROY && target == owned)
            {
                EXPECT_FALSE(this->is_visible(owned));
            }
            else if (message == WM_DESTROY && target == owner)
            {
                EXPECT_EQ(nullptr, this->emu.process.windows.get(owned));
            }
        });

        const std::vector<std::pair<hwnd, uint32_t>> expected{
            {owned, WM_DESTROY},
            {owned, WM_NCDESTROY},
            {owner, WM_DESTROY},
            {owner, WM_NCDESTROY},
        };
        EXPECT_EQ(expected, destroy_messages);
    }

    TEST_F(ShowWindowActivationTest, DestroyingTheOwnerOfTheLastVisibleWindowGivesBackTheRightToTakeTheForeground)
    {
        const auto owner = this->create_window();
        const auto owned = this->create_window(k_plain_class, 0, WS_POPUP, owner);
        const auto next = this->create_window();
        this->show_window(owned, SW_SHOW);

        this->destroy_window(owner);
        this->activate_another_application(this->foreground_window());

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, AWindowOfAnotherThreadIsUnownedWhenItsOwnerIsDestroyed)
    {
        const auto owner = this->create_window();
        const auto owned = this->create_window(k_plain_class, 0, WS_POPUP, owner);
        auto* owned_win = this->emu.process.windows.get(owned);
        owned_win->thread_id = this->thread().id + 1;

        this->destroy_window(owner);

        ASSERT_EQ(owned_win, this->emu.process.windows.get(owned));
        EXPECT_EQ(0u, owned_win->owner_handle);
        EXPECT_EQ(0u, owned_win->guest.read().spwndOwner);
    }

    TEST_F(ShowWindowActivationTest, HidingTheLastVisibleWindowInTheForegroundGivesBackTheRightToTakeTheForeground)
    {
        const auto hidden_by_show_window = this->create_window();
        const auto hidden_by_set_window_pos = this->create_window();
        const auto next = this->create_window();

        this->show_window(hidden_by_show_window, SW_SHOW);
        this->show_window(hidden_by_show_window, SW_HIDE);
        this->activate_another_application(hidden_by_show_window);
        this->show_window(hidden_by_set_window_pos, SW_SHOW);
        EXPECT_EQ(hidden_by_set_window_pos, this->foreground_window());

        this->hide_with_set_window_pos(hidden_by_set_window_pos);
        this->activate_another_application(hidden_by_set_window_pos);
        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, HidingAWindowWhileAnotherStaysVisibleKeepsTheRightSpent)
    {
        const auto hidden = this->create_window();
        const auto visible = this->create_window();
        const auto next = this->create_window();
        this->show_window(hidden, SW_SHOW);
        this->show_window(visible, SW_SHOW);

        this->show_window(hidden, SW_HIDE);
        this->activate_another_application(visible);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, HidingTheLastVisibleWindowOutsideTheForegroundKeepsTheRightSpent)
    {
        const auto hidden = this->create_window();
        const auto next = this->create_window();
        this->show_window(hidden, SW_SHOW);
        this->activate_another_application(hidden);

        this->show_window(hidden, SW_HIDE);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, ABatchThatShowsAWindowAfterHidingTheLastOneKeepsTheRightSpent)
    {
        const auto hidden = this->create_window();
        const auto shown = this->create_window();
        const auto next = this->create_window();
        this->show_window(hidden, SW_SHOW);

        this->defer_window_positions({{hidden, SWP_HIDEWINDOW}, {shown, SWP_SHOWWINDOW}}, [&](const uint32_t message, hwnd) {
            if (message == WM_WINDOWPOSCHANGED)
            {
                EXPECT_FALSE(this->is_visible(hidden));
                EXPECT_TRUE(this->is_visible(shown));
            }
        });
        this->activate_another_application(hidden);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->thread().active_window);
        EXPECT_NE(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, ABatchThatHidesEveryVisibleWindowGivesBackTheRightToTakeTheForeground)
    {
        const auto first = this->create_window();
        const auto second = this->create_window();
        const auto next = this->create_window();
        this->show_window(first, SW_SHOW);
        this->show_window(second, SW_SHOWNA);

        this->defer_window_positions({{first, SWP_HIDEWINDOW}, {second, SWP_HIDEWINDOW}});
        this->activate_another_application(first);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(ShowWindowActivationTest, RestoringTheForegroundWindowKeepsTheRightAHideGaveBackFrom26100Revision5074)
    {
        this->emu.version.set_windows_build_number(WINDOWS_VERSION::WINDOWS_11_24H2);
        this->emu.version.set_windows_update_build_revision(5074);
        const auto restored = this->create_window();
        const auto hidden = this->create_window();
        const auto next = this->create_window();
        this->show_window(restored, SW_SHOWMINIMIZED);
        this->show_window(hidden, SW_SHOWNA);
        this->hide_with_set_window_pos(hidden);

        this->show_window(restored, SW_SHOWNOACTIVATE);
        this->activate_another_application(restored);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }
}
