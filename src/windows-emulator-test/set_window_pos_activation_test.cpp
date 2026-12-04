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
}
