#include "std_include.hpp"

#include <user_callback_dispatch.hpp>

namespace sogen::syscalls
{
    BOOL handle_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
    BOOL completion_NtUserShowWindow(const syscall_context& c, hwnd hwnd, LONG cmd_show);
    BOOL handle_NtUserSetWindowPos(const syscall_context& c, hwnd hWnd, hwnd hwnd_insert_after, int x, int y, int cx, int cy, UINT flags);
    BOOL completion_NtUserSetWindowPos(const syscall_context& c, hwnd hWnd, hwnd hwnd_insert_after, int x, int y, int cx, int cy,
                                       UINT flags);
    uint64_t handle_NtUserBeginDeferWindowPos(const syscall_context& c, int count);
    uint64_t handle_NtUserDeferWindowPosAndBand(const syscall_context& c, uint64_t batch_handle, hwnd window, hwnd window_insert_after,
                                                int x, int y, int width, int height, UINT flags, uint32_t band, BOOL use_band);
    BOOL handle_NtUserEndDeferWindowPosEx(const syscall_context& c, uint64_t batch_handle, BOOL async);
    BOOL completion_NtUserEndDeferWindowPosEx(const syscall_context& c, uint64_t batch_handle, BOOL async);
    BOOL handle_NtUserSetForegroundWindow(const syscall_context& c, hwnd hwnd);
    BOOL completion_NtUserSetForegroundWindow(const syscall_context& c);
}

namespace sogen::test
{
    namespace
    {
        // How the window message callbacks pass a message's window, number and parameters. Messages with a structure in
        // lParam pass it differently, so their lParam reads as a placeholder here.
        struct window_message_callback_args
        {
            uint64_t pwnd;
            uint32_t msg;
            uint64_t w_param;
            uint64_t l_param;
        };

        struct sent_message
        {
            hwnd window;
            uint32_t message;
            uint64_t w_param;
            uint64_t l_param;

            bool operator==(const sent_message&) const = default;
        };

        constexpr UINT k_keep_place = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER;
        constexpr uint64_t k_minimized_high_word = WS_MINIMIZE >> 8;
        constexpr uint32_t k_other_thread_id = 12;

        class SetWindowPosActivationTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            emulator_thread& thread()
            {
                return *this->emu.vcpu(0).active_thread;
            }

            hwnd create_window(const uint32_t style = WS_POPUP, const hwnd parent = 0)
            {
                auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
                win.handle = handle.bits;
                win.parent_handle = parent != 0 ? parent : this->emu.process.default_desktop_window_handle.bits;
                win.thread_id = this->thread().id;
                win.style = style;
                win.width = 50;
                win.height = 50;
                this->windows_by_guest[win.guest.value()] = win.handle;
                return win.handle;
            }

            hwnd create_window_of_another_thread()
            {
                auto& process = this->emu.process;
                process.threads.store(emulator_thread{this->emu.memory, process, 0, 0, 0, 0, k_other_thread_id, true});
                const auto window = this->create_window();
                process.windows.get(window)->thread_id = k_other_thread_id;
                return window;
            }

            template <typename Completion>
            void run_sent_messages(const syscall_context& call, const Completion& complete)
            {
                bool callback_pending = call.run_callback;
                while (callback_pending)
                {
                    const auto rsp = this->context().x64_cpu().read_stack_pointer();
                    const auto callout = this->emu.memory.read_memory<user_callout_frame>(rsp);
                    const auto args = this->emu.memory.read_memory<window_message_callback_args>(callout.buffer);
                    const auto window = this->windows_by_guest.find(args.pwnd);
                    const sent_message sent{
                        .window = window != this->windows_by_guest.end() ? window->second : 0,
                        .message = args.msg,
                        .w_param = args.w_param,
                        .l_param = args.l_param,
                    };
                    this->messages.push_back(sent);

                    auto& callbacks = this->thread().callback_stack;
                    auto frame = std::move(callbacks.back());
                    callbacks.pop_back();
                    frame.restore_registers(this->emu.vcpu(0).cpu);

                    if (const auto reaction = this->reactions.extract({sent.window, sent.message}))
                    {
                        reaction.mapped()();
                    }

                    auto completion = this->context();
                    completion.is_callback_completion = true;
                    completion.current_completion_state = frame.state.get();
                    const auto answer = this->answers.find({sent.window, sent.message});
                    completion.previous_callback_result.value =
                        answer != this->answers.end() ? answer->second : default_window_procedure_result(sent.message);
                    (void)complete(completion);
                    callback_pending = completion.run_callback;
                }
            }

            void show_window(const hwnd target, const LONG cmd_show)
            {
                auto call = this->context();
                (void)syscalls::handle_NtUserShowWindow(call, target, cmd_show);
                this->run_sent_messages(call, [&](const syscall_context& completion) {
                    return syscalls::completion_NtUserShowWindow(completion, target, cmd_show);
                });
            }

            void set_window_pos(const hwnd target, const UINT flags)
            {
                auto call = this->context();
                (void)syscalls::handle_NtUserSetWindowPos(call, target, 0, 0, 0, 0, 0, flags);
                this->run_sent_messages(call, [&](const syscall_context& completion) {
                    return syscalls::completion_NtUserSetWindowPos(completion, target, 0, 0, 0, 0, 0, flags);
                });
            }

            BOOL set_foreground_window(const hwnd target)
            {
                auto call = this->context();
                auto result = syscalls::handle_NtUserSetForegroundWindow(call, target);
                this->run_sent_messages(call, [&](const syscall_context& completion) {
                    result = syscalls::completion_NtUserSetForegroundWindow(completion);
                    return result;
                });
                return result;
            }

            void defer_window_positions(const std::vector<std::pair<hwnd, UINT>>& positions)
            {
                auto call = this->context();
                const auto batch = syscalls::handle_NtUserBeginDeferWindowPos(call, static_cast<int>(positions.size()));
                for (const auto& [window, flags] : positions)
                {
                    ASSERT_EQ(batch, syscalls::handle_NtUserDeferWindowPosAndBand(call, batch, window, 0, 0, 0, 0, 0, flags, 0, FALSE));
                }

                (void)syscalls::handle_NtUserEndDeferWindowPosEx(call, batch, FALSE);
                this->run_sent_messages(call, [&](const syscall_context& completion) {
                    return syscalls::completion_NtUserEndDeferWindowPosEx(completion, batch, FALSE);
                });
            }

            bool received(const hwnd window, const uint32_t message) const
            {
                return std::ranges::any_of(this->messages, [&](const sent_message& sent) { //
                    return sent.window == window && sent.message == message;
                });
            }

            std::vector<sent_message> activation_messages() const
            {
                std::vector<sent_message> sent{};
                std::ranges::copy_if(this->messages, std::back_inserter(sent), [](const sent_message& message) {
                    return message.message == WM_NCACTIVATE || message.message == WM_ACTIVATE || message.message == WM_ACTIVATEAPP ||
                           message.message == WM_KILLFOCUS || message.message == WM_SETFOCUS;
                });
                return sent;
            }

            size_t position_of(const hwnd window, const uint32_t message) const
            {
                const auto sent = std::ranges::find_if(this->messages, [&](const sent_message& candidate) { //
                    return candidate.window == window && candidate.message == message;
                });
                return static_cast<size_t>(std::ranges::distance(this->messages.begin(), sent));
            }

            hwnd foreground_window()
            {
                return this->emu.process.user_handles.get_server_info().read().foregroundWindow;
            }

            void activate_another_application(const hwnd foreground)
            {
                this->emu.handle_ui_event({.window = foreground, .message = WM_ACTIVATE, .wParam = WA_INACTIVE});
            }

            windows_emulator emu = create_sample_emulator();
            std::map<uint64_t, hwnd> windows_by_guest{};
            std::vector<sent_message> messages{};
            std::map<std::pair<hwnd, uint32_t>, uint64_t> answers{};
            std::map<std::pair<hwnd, uint32_t>, std::function<void()>> reactions{};
        };
    }

    TEST_F(SetWindowPosActivationTest, SetWindowPosActivatesTheWindowItPositions)
    {
        const auto shown = this->create_window();
        const auto positioned = this->create_window();
        this->show_window(shown, SW_SHOW);
        this->show_window(positioned, SW_SHOWNA);
        this->messages.clear();

        this->set_window_pos(positioned, k_keep_place);

        EXPECT_EQ(positioned, this->thread().active_window);
        EXPECT_EQ(positioned, this->foreground_window());
        EXPECT_TRUE(this->received(positioned, WM_ACTIVATE));
        EXPECT_TRUE(this->received(positioned, WM_SETFOCUS));
    }

    TEST_F(SetWindowPosActivationTest, NoActivateKeepsTheActiveWindow)
    {
        const auto shown = this->create_window();
        const auto positioned = this->create_window();
        this->show_window(shown, SW_SHOW);
        this->show_window(positioned, SW_SHOWNA);
        this->messages.clear();

        this->set_window_pos(positioned, k_keep_place | SWP_NOACTIVATE);

        EXPECT_EQ(shown, this->thread().active_window);
        EXPECT_FALSE(this->received(positioned, WM_ACTIVATE));
    }

    TEST_F(SetWindowPosActivationTest, ABatchActivatesItsFirstWindowWithoutNoActivate)
    {
        const auto shown = this->create_window();
        const auto kept_inactive = this->create_window();
        const auto activated = this->create_window();
        const auto later = this->create_window();
        this->show_window(shown, SW_SHOW);
        for (const auto window : {kept_inactive, activated, later})
        {
            this->show_window(window, SW_SHOWNA);
        }
        this->messages.clear();

        this->defer_window_positions({{kept_inactive, k_keep_place | SWP_NOACTIVATE}, {activated, k_keep_place}, {later, k_keep_place}});

        EXPECT_EQ(activated, this->thread().active_window);
        EXPECT_FALSE(this->received(later, WM_ACTIVATE));
    }

    TEST_F(SetWindowPosActivationTest, ABatchActivatesAfterHidingTheLastVisibleWindowAndKeepsTheRight)
    {
        const auto shown_minimized = this->create_window(WS_POPUP | WS_MINIMIZE);
        const auto hidden = this->create_window();
        const auto next = this->create_window();
        this->show_window(hidden, SW_SHOWNA);

        this->defer_window_positions(
            {{shown_minimized, k_keep_place | SWP_SHOWWINDOW}, {hidden, k_keep_place | SWP_HIDEWINDOW | SWP_NOACTIVATE}});
        EXPECT_EQ(shown_minimized, this->foreground_window());
        this->activate_another_application(shown_minimized);

        this->show_window(next, SW_SHOW);
        EXPECT_EQ(next, this->foreground_window());
    }

    TEST_F(SetWindowPosActivationTest, AChildWindowOnlyHearsOfItsActivation)
    {
        const auto top = this->create_window();
        this->show_window(top, SW_SHOW);
        const auto child = this->create_window(WS_CHILD, top);
        this->messages.clear();

        this->set_window_pos(child, k_keep_place);

        EXPECT_EQ(top, this->thread().active_window);
        EXPECT_TRUE(this->received(child, WM_CHILDACTIVATE));
        EXPECT_FALSE(this->received(child, WM_ACTIVATE));
    }

    TEST_F(SetWindowPosActivationTest, ABatchActivatesItsWindowBeforeItsWindowPositionsChange)
    {
        const auto active = this->create_window();
        const auto hidden = this->create_window();
        this->show_window(active, SW_SHOW);
        this->messages.clear();

        this->defer_window_positions({{hidden, k_keep_place | SWP_SHOWWINDOW}});

        EXPECT_EQ(hidden, this->thread().active_window);
        EXPECT_LT(this->position_of(hidden, WM_ACTIVATE), this->position_of(hidden, WM_WINDOWPOSCHANGED));
    }

    TEST_F(SetWindowPosActivationTest, ThePreviousWindowLosesTheActivationAndTheFocus)
    {
        const auto previous = this->create_window();
        const auto positioned = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->show_window(positioned, SW_SHOWNA);
        this->messages.clear();

        this->set_window_pos(positioned, k_keep_place);

        const std::vector<sent_message> expected{
            {.window = previous, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = positioned},
            {.window = previous, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = positioned},
            {.window = positioned, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = previous},
            {.window = positioned, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = previous},
            {.window = previous, .message = WM_KILLFOCUS, .w_param = positioned, .l_param = 0},
            {.window = positioned, .message = WM_SETFOCUS, .w_param = previous, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
        EXPECT_EQ(positioned, this->thread().focus_window);
    }

    TEST_F(SetWindowPosActivationTest, AMinimizedWindowIsActivatedWithoutTheFocus)
    {
        const auto previous = this->create_window();
        const auto minimized = this->create_window(WS_POPUP | WS_MINIMIZE);
        this->show_window(previous, SW_SHOW);
        this->show_window(minimized, SW_SHOWNA);
        this->messages.clear();

        this->set_window_pos(minimized, k_keep_place);

        const std::vector<sent_message> expected{
            {.window = previous, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = minimized},
            {.window = previous, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = minimized},
            {.window = minimized, .message = WM_NCACTIVATE, .w_param = TRUE | k_minimized_high_word, .l_param = previous},
            {.window = minimized, .message = WM_ACTIVATE, .w_param = WA_ACTIVE | k_minimized_high_word, .l_param = previous},
            {.window = previous, .message = WM_KILLFOCUS, .w_param = 0, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
        EXPECT_EQ(minimized, this->thread().active_window);
        EXPECT_EQ(0u, this->thread().focus_window);
    }

    TEST_F(SetWindowPosActivationTest, AWindowThatRefusesToLoseTheActivationKeepsIt)
    {
        const auto previous = this->create_window();
        const auto positioned = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->show_window(positioned, SW_SHOWNA);
        this->answers[{previous, WM_NCACTIVATE}] = FALSE;
        this->messages.clear();

        this->set_window_pos(positioned, k_keep_place);

        EXPECT_EQ(previous, this->thread().active_window);
        EXPECT_EQ(previous, this->thread().focus_window);
        EXPECT_FALSE(this->received(previous, WM_ACTIVATE));
        EXPECT_FALSE(this->received(positioned, WM_ACTIVATE));
    }

    TEST_F(SetWindowPosActivationTest, ShowWindowSendsTheSameActivationMessages)
    {
        const auto previous = this->create_window();
        const auto shown = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->messages.clear();

        this->show_window(shown, SW_SHOW);

        const std::vector<sent_message> expected{
            {.window = previous, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = shown},
            {.window = previous, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = shown},
            {.window = shown, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = previous},
            {.window = shown, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = previous},
            {.window = previous, .message = WM_KILLFOCUS, .w_param = shown, .l_param = 0},
            {.window = shown, .message = WM_SETFOCUS, .w_param = previous, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
    }

    TEST_F(SetWindowPosActivationTest, MaximizingAVisibleWindowSendsTheSameActivationMessages)
    {
        const auto previous = this->create_window();
        const auto maximized = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->show_window(maximized, SW_SHOWNA);
        this->messages.clear();

        this->show_window(maximized, SW_SHOWMAXIMIZED);

        const std::vector<sent_message> expected{
            {.window = previous, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = maximized},
            {.window = previous, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = maximized},
            {.window = maximized, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = previous},
            {.window = maximized, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = previous},
            {.window = previous, .message = WM_KILLFOCUS, .w_param = maximized, .l_param = 0},
            {.window = maximized, .message = WM_SETFOCUS, .w_param = previous, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
    }

    TEST_F(SetWindowPosActivationTest, AWindowActivatedWhileMinimizedTakesTheFocusWhenItIsRestored)
    {
        const auto previous = this->create_window();
        const auto restored = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->show_window(restored, SW_SHOWNA);
        this->show_window(restored, SW_SHOWMINIMIZED);
        this->messages.clear();

        this->show_window(restored, SW_RESTORE);

        const std::vector<sent_message> expected{
            {.window = restored, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0},
            {.window = restored, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
        EXPECT_EQ(restored, this->thread().focus_window);
    }

    TEST_F(SetWindowPosActivationTest, ARestoredWindowThatTakesTheForegroundDoesNotNameTheOtherThread)
    {
        const auto restored = this->create_window();
        this->show_window(restored, SW_SHOWMINNOACTIVE);
        ASSERT_TRUE(this->set_foreground_window(this->create_window_of_another_thread()));
        this->messages.clear();

        this->show_window(restored, SW_RESTORE);

        const std::vector<sent_message> expected{
            {.window = restored, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = 0},
            {.window = restored, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = 0},
            {.window = restored, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
            {.window = restored, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0},
            {.window = restored, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
        EXPECT_EQ(restored, this->foreground_window());
    }

    TEST_F(SetWindowPosActivationTest, RestoringAHiddenMinimizedWindowEndsWithAnotherActivateMessage)
    {
        const auto restored = this->create_window(WS_POPUP | WS_MINIMIZE);

        this->show_window(restored, SW_RESTORE);

        const sent_message activation{.window = restored, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0};
        EXPECT_EQ(2, std::ranges::count(this->messages, activation));
        EXPECT_EQ(activation, this->messages.back());
        EXPECT_EQ(restored, this->thread().focus_window);
    }

    TEST_F(SetWindowPosActivationTest, SetForegroundWindowSendsTheSameActivationMessagesForAMinimizedWindow)
    {
        const auto normal = this->create_window();
        const auto minimized = this->create_window(WS_POPUP | WS_MINIMIZE);
        this->show_window(normal, SW_SHOW);
        this->show_window(minimized, SW_SHOWNA);
        this->messages.clear();

        EXPECT_TRUE(this->set_foreground_window(minimized));
        EXPECT_TRUE(this->set_foreground_window(normal));

        const std::vector<sent_message> expected{
            {.window = normal, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = minimized},
            {.window = normal, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = minimized},
            {.window = minimized, .message = WM_NCACTIVATE, .w_param = TRUE | k_minimized_high_word, .l_param = normal},
            {.window = minimized, .message = WM_ACTIVATE, .w_param = WA_ACTIVE | k_minimized_high_word, .l_param = normal},
            {.window = normal, .message = WM_KILLFOCUS, .w_param = 0, .l_param = 0},
            {.window = minimized, .message = WM_NCACTIVATE, .w_param = FALSE | k_minimized_high_word, .l_param = normal},
            {.window = minimized, .message = WM_ACTIVATE, .w_param = WA_INACTIVE | k_minimized_high_word, .l_param = normal},
            {.window = normal, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = minimized},
            {.window = normal, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = minimized},
            {.window = normal, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
    }

    TEST_F(SetWindowPosActivationTest, SetForegroundWindowGivesTheFocusToADisabledWindow)
    {
        const auto previous = this->create_window();
        const auto disabled = this->create_window(WS_POPUP | WS_DISABLED);
        this->show_window(previous, SW_SHOW);
        this->show_window(disabled, SW_SHOWNA);
        this->messages.clear();

        EXPECT_TRUE(this->set_foreground_window(disabled));

        EXPECT_EQ(disabled, this->thread().focus_window);
        EXPECT_TRUE(this->received(previous, WM_KILLFOCUS));
        EXPECT_TRUE(this->received(disabled, WM_SETFOCUS));
    }

    TEST_F(SetWindowPosActivationTest, TheFirstActivationNotifiesEveryTopLevelWindowOfTheThread)
    {
        const auto oldest = this->create_window();
        const auto activated = this->create_window();
        this->create_window(WS_CHILD, oldest);
        const auto newest = this->create_window();

        this->show_window(activated, SW_SHOW);

        const std::vector<sent_message> expected{
            {.window = activated, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = 0},
            {.window = newest, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = 0},
            {.window = oldest, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = 0},
            {.window = activated, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = 0},
            {.window = activated, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
            {.window = activated, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
    }

    TEST_F(SetWindowPosActivationTest, AWindowActivatedBehindAnotherThreadsWindowOnlyRedrawsItsFrameWhenItTakesTheForeground)
    {
        const auto window = this->create_window();
        const auto foreground = this->create_window_of_another_thread();
        ASSERT_TRUE(this->set_foreground_window(foreground));

        this->show_window(window, SW_SHOW);

        const std::vector<sent_message> activation{
            {.window = window, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = 0},
            {.window = window, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = 0},
            {.window = window, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
            {.window = window, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0},
        };
        EXPECT_EQ(activation, this->activation_messages());
        EXPECT_EQ(foreground, this->foreground_window());
        this->messages.clear();

        EXPECT_TRUE(this->set_foreground_window(window));

        const std::vector<sent_message> redraw{{.window = window, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = window}};
        EXPECT_EQ(redraw, this->activation_messages());
        EXPECT_EQ(window, this->foreground_window());
    }

    TEST_F(SetWindowPosActivationTest, TakingTheForegroundFromAnotherThreadNamesThatThread)
    {
        const auto window = this->create_window();
        const auto foreground = this->create_window_of_another_thread();
        ASSERT_TRUE(this->set_foreground_window(foreground));

        EXPECT_TRUE(this->set_foreground_window(window));

        const std::vector<sent_message> expected{
            {.window = window, .message = WM_ACTIVATEAPP, .w_param = TRUE, .l_param = k_other_thread_id},
            {.window = window, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = 0},
            {.window = window, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = 0},
            {.window = window, .message = WM_SETFOCUS, .w_param = 0, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
        EXPECT_EQ(window, this->foreground_window());
        const auto* other_thread = this->emu.process.find_thread_by_id(k_other_thread_id);
        EXPECT_EQ(0u, other_thread->active_window);
        EXPECT_EQ(0u, other_thread->focus_window);
    }

    TEST_F(SetWindowPosActivationTest, AWindowThatRefusesToLoseTheActivationTakesTheForegroundFromAnotherThread)
    {
        const auto active = this->create_window();
        const auto requested = this->create_window();
        ASSERT_TRUE(this->set_foreground_window(this->create_window_of_another_thread()));
        this->show_window(active, SW_SHOW);
        this->answers[{active, WM_NCACTIVATE}] = FALSE;
        this->messages.clear();

        EXPECT_TRUE(this->set_foreground_window(requested));

        const std::vector<sent_message> expected{{.window = active, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = requested}};
        EXPECT_EQ(expected, this->activation_messages());
        EXPECT_EQ(active, this->thread().active_window);
        EXPECT_EQ(active, this->foreground_window());
    }

    TEST_F(SetWindowPosActivationTest, AnActivationGoesOnAfterAWindowProcedureActivatesAnotherWindow)
    {
        const auto previous = this->create_window();
        const auto requested = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->show_window(requested, SW_SHOWNA);
        this->messages.clear();
        this->reactions[{requested, WM_NCACTIVATE}] = [&] { this->set_window_pos(previous, k_keep_place); };

        EXPECT_FALSE(this->set_foreground_window(requested));

        const sent_message activation{.window = requested, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = previous};
        EXPECT_EQ(activation, this->activation_messages().back());
        EXPECT_EQ(previous, this->thread().active_window);
        EXPECT_EQ(previous, this->foreground_window());
    }

    TEST_F(SetWindowPosActivationTest, AWindowThatIsBeingActivatedIsNotActivatedAgain)
    {
        const auto previous = this->create_window();
        const auto activated = this->create_window();
        this->show_window(previous, SW_SHOW);
        this->show_window(activated, SW_SHOWNA);
        this->messages.clear();
        this->reactions[{previous, WM_ACTIVATE}] = [&] { this->set_window_pos(activated, k_keep_place); };

        this->set_window_pos(activated, k_keep_place);

        const std::vector<sent_message> expected{
            {.window = previous, .message = WM_NCACTIVATE, .w_param = FALSE, .l_param = activated},
            {.window = previous, .message = WM_ACTIVATE, .w_param = WA_INACTIVE, .l_param = activated},
            {.window = activated, .message = WM_NCACTIVATE, .w_param = TRUE, .l_param = previous},
            {.window = activated, .message = WM_ACTIVATE, .w_param = WA_ACTIVE, .l_param = previous},
            {.window = previous, .message = WM_KILLFOCUS, .w_param = activated, .l_param = 0},
            {.window = activated, .message = WM_SETFOCUS, .w_param = previous, .l_param = 0},
        };
        EXPECT_EQ(expected, this->activation_messages());
    }

    TEST_F(SetWindowPosActivationTest, TheOtherWindowsHearOfTheActivationAfterTheActivatedWindowIsDestroyed)
    {
        const auto other = this->create_window();
        const auto destroyed = this->create_window();
        this->reactions[{destroyed, WM_ACTIVATEAPP}] = [&] { this->emu.process.windows.erase(destroyed); };

        this->set_foreground_window(destroyed);

        EXPECT_TRUE(this->received(other, WM_ACTIVATEAPP));
    }
}
