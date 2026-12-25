#include "std_include.hpp"

namespace sogen::syscalls
{
    uint16_t handle_NtUserRegisterClassExWOW(const syscall_context& c, emulator_object<EMU_WNDCLASSEX> wnd_class_ex,
                                             emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_name,
                                             emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> class_version,
                                             emulator_object<CLSMENUNAME<EmulatorTraits<Emu64>>> class_menu_name, DWORD function_id,
                                             DWORD flags, emulator_pointer wow);
    hwnd handle_NtUserCreateWindowEx(const syscall_context& c, DWORD ex_style, emulator_object<LARGE_STRING> class_name,
                                     emulator_object<LARGE_STRING> cls_version, emulator_object<LARGE_STRING> window_name, DWORD style,
                                     int x, int y, int width, int height, hwnd parent, hmenu menu, hinstance instance, pointer l_param,
                                     DWORD flags, pointer acbi_buffer);
    BOOL handle_NtUserSetWindowCompositionAttribute(const syscall_context& c, hwnd window,
                                                    emulator_object<USER_WINDOWCOMPOSITIONATTRIBDATA> attribute_data);
    BOOL handle_NtUserGetWindowCompositionAttribute(const syscall_context& c, hwnd window,
                                                    emulator_object<USER_WINDOWCOMPOSITIONATTRIBDATA> attribute_data);
    BOOL handle_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd window, UINT minimum, UINT maximum,
                                  UINT remove);
    BOOL completion_NtUserPeekMessage(const syscall_context& c, emulator_object<msg> message, hwnd window, UINT minimum, UINT maximum,
                                      UINT remove);
    uint64_t handle_NtUserMessageCall(const syscall_context& c, hwnd window, UINT message, uint64_t w_param, uint64_t l_param,
                                      uint64_t result_info, DWORD type, BOOL ansi);
    BOOL handle_NtUserReleaseCapture(const syscall_context& c);
}

namespace sogen::test
{
    namespace
    {
        constexpr std::u16string_view class_name = u"SogenStyleTestClass";
        constexpr uint32_t unicode_class_flags = 0xC0;

        class WindowCreationStyleTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
                this->storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);
                this->atom = this->register_class();
                ASSERT_NE(this->atom, 0);
            }

            uint16_t register_class()
            {
                const emulator_object<EMU_WNDCLASSEX> wnd_class{this->emu.memory, this->storage};
                const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> name{this->emu.memory, this->storage + 0x100};
                const emulator_object<CLSMENUNAME<EmulatorTraits<Emu64>>> class_menu_name{this->emu.memory, this->storage + 0x200};
                const auto name_buffer = this->storage + 0x300;

                wnd_class.write({.cbSize = sizeof(EMU_WNDCLASSEX),
                                 .style = 0,
                                 .lpfnWndProc = 0x140001000,
                                 .cbClsExtra = 0,
                                 .cbWndExtra = 0,
                                 .hInstance = 0x140000000,
                                 .hIcon = 0,
                                 .hCursor = 0,
                                 .hbrBackground = 0,
                                 .lpszMenuName = 0,
                                 .lpszClassName = 0,
                                 .hIconSm = 0});
                this->emu.memory.write_memory(name_buffer, class_name.data(), class_name.size() * sizeof(char16_t));
                name.write({.Length = static_cast<USHORT>(class_name.size() * sizeof(char16_t)),
                            .MaximumLength = static_cast<USHORT>(class_name.size() * sizeof(char16_t)),
                            .Buffer = name_buffer});
                class_menu_name.write({});

                return syscalls::handle_NtUserRegisterClassExWOW(this->context(), wnd_class, name, {this->emu.memory}, class_menu_name, 0,
                                                                 unicode_class_flags, 0);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            // The creation messages run as guest callbacks; the window and its style exist before the first one.
            DWORD style_after_creation(const DWORD style)
            {
                std::set<std::remove_cvref_t<decltype(this->emu.process.windows.begin()->first)>> existing{};
                for (const auto& [index, win] : this->emu.process.windows)
                {
                    existing.insert(index);
                }

                (void)syscalls::handle_NtUserCreateWindowEx(this->context(), 0, {this->emu.memory, this->atom}, {this->emu.memory},
                                                            {this->emu.memory}, style, 0, 0, 100, 100, 0, 0, 0x140000000, 0, 0, 0);

                for (const auto& [index, win] : this->emu.process.windows)
                {
                    if (!existing.contains(index))
                    {
                        const auto guest_style = win.guest.read().dwStyle;
                        EXPECT_EQ(win.style, guest_style);
                        return guest_style;
                    }
                }

                ADD_FAILURE() << "No window was created";
                return 0;
            }

            windows_emulator emu = create_sample_emulator();
            uint64_t storage{};
            uint16_t atom{};
        };
    }

    TEST_F(WindowCreationStyleTest, TransparentChildRoutesCaptionClickBeforeFilteringAndPeeking)
    {
        auto& thread = this->context().thread();
        auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
        win.handle = handle.bits;
        win.thread_id = thread.id;
        win.style = WS_VISIBLE;
        win.host_surface_window = true;
        win.nonclient_policy = nonclient_rendering_policy::disabled;
        win.wnd_proc = 0x140001000;
        win.x = -100;
        win.y = 40;
        win.width = 300;
        win.height = 200;
        auto [child_handle, child] = this->emu.process.windows.create(this->emu.memory);
        child.handle = child_handle.bits;
        child.parent_handle = win.handle;
        child.thread_id = thread.id;
        child.wnd_proc = 0x140002000;
        child.style = WS_CHILD | WS_VISIBLE;
        child.width = 200;
        child.height = 50;
        this->emu.handle_ui_event({.window = win.handle, .message = WM_LBUTTONDOWN, .wParam = MK_LBUTTON, .lParam = (10u << 16) | 25u});
        ASSERT_FALSE(thread.message_queue.empty());
        ASSERT_EQ(child.handle, thread.message_queue.back().window);
        const emulator_object<msg> output{this->emu.memory, this->storage + 0x500};
        const auto peek = [&](const UINT remove) {
            return syscalls::handle_NtUserPeekMessage(this->context(), output, win.handle, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, remove);
        };
        const auto answer = [&](const int hit) {
            auto frame = std::move(thread.callback_stack.back());
            thread.callback_stack.pop_back();
            frame.restore_registers(this->emu.vcpu(0).cpu);
            auto c = this->context();
            c.is_callback_completion = true;
            c.current_completion_state = frame.state.get();
            c.previous_callback_result.value = static_cast<uint64_t>(hit);
            return syscalls::completion_NtUserPeekMessage(c, output, win.handle, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, 0);
        };

        EXPECT_FALSE(peek(0));
        ASSERT_FALSE(thread.callback_stack.empty());
        EXPECT_FALSE(answer(HTTRANSPARENT));
        ASSERT_FALSE(thread.callback_stack.empty());
        ASSERT_TRUE(answer(HTCAPTION));
        EXPECT_EQ(win.handle, output.read().window);
        EXPECT_EQ(HTCAPTION, output.read().wParam);
        EXPECT_EQ((50u << 16) | static_cast<uint16_t>(-75), output.read().lParam);
        ASSERT_TRUE(peek(PM_REMOVE));
        EXPECT_EQ(WM_NCLBUTTONDOWN, output.read().message);
        EXPECT_FALSE(peek(0));
    }

    TEST_F(WindowCreationStyleTest, CaptionMoveTracksScreenCoordinatesAndEndsOnReleaseOrEscape)
    {
        auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
        win.handle = handle.bits;
        win.thread_id = this->context().thread().id;
        win.style = WS_VISIBLE | WS_MAXIMIZE;
        win.host_surface_window = true;
        win.x = 100;
        win.y = 80;
        win.width = 300;
        win.height = 200;
        const auto start = [&] {
            this->emu.handle_ui_event({.window = win.handle, .message = WM_LBUTTONDOWN, .wParam = MK_LBUTTON, .lParam = (10u << 16) | 20u});
            syscalls::handle_NtUserMessageCall(this->context(), win.handle, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, 0, this->storage + 0x500,
                                               FNID_DEFWINDOW, FALSE);
        };
        const auto move = [&] {
            this->emu.handle_ui_event({.window = win.handle, .message = WM_MOUSEMOVE, .wParam = MK_LBUTTON, .lParam = (14u << 16) | 30u});
        };
        start();
        ASSERT_EQ(win.handle, this->emu.process.mouse_capture_window);
        EXPECT_NE(0u, win.style & WS_MAXIMIZE);
        move();
        EXPECT_EQ(0u, win.guest.read().dwStyle & WS_MAXIMIZE);
        this->emu.handle_ui_event({.window = win.handle,
                                   .message = WM_MOUSEMOVE,
                                   .wParam = MK_LBUTTON,
                                   .lParam = (15u << 16) | 31u,
                                   .cursor_target = std::pair{131, 95}});
        EXPECT_EQ(111, win.x);
        EXPECT_EQ(85, win.y);
        this->emu.handle_ui_event({.window = win.handle, .message = WM_KEYDOWN, .wParam = VK_ESCAPE});
        EXPECT_NE(0u, win.guest.read().dwStyle & WS_MAXIMIZE);
        EXPECT_EQ(100, win.x);
        EXPECT_EQ(80, win.y);
        EXPECT_EQ(0u, this->emu.process.mouse_capture_window);
        start();
        move();
        this->emu.handle_ui_event({.window = win.handle, .message = WM_LBUTTONUP, .lParam = (10u << 16) | 20u});
        EXPECT_EQ(0u, win.style & WS_MAXIMIZE);
        EXPECT_EQ(0u, this->emu.process.mouse_capture_window);
        move();
        EXPECT_EQ(110, win.x);
        EXPECT_EQ(84, win.y);
        const auto exits = [&] { return std::ranges::count(this->context().thread().message_queue, WM_EXITSIZEMOVE, &msg::message); };
        EXPECT_EQ(2, exits());
        start();
        syscalls::handle_NtUserReleaseCapture(this->context());
        EXPECT_EQ(3, exits());
        start();
        this->emu.handle_ui_event({.window = win.handle, .message = WM_ACTIVATE, .wParam = WA_INACTIVE});
        EXPECT_EQ(0u, this->emu.process.mouse_capture_window);
        EXPECT_EQ(4, exits());
    }

    TEST_F(WindowCreationStyleTest, CaptionMoveUsesQueuedChildReleaseAndLeavesNextClickAlone)
    {
        auto& proc = this->emu.process;
        auto& thread = this->context().thread();
        auto [handle, win] = proc.windows.create(this->emu.memory);
        win.handle = handle.bits;
        win.thread_id = thread.id;
        win.style = WS_VISIBLE | WS_MAXIMIZE;
        win.host_surface_window = true;
        win.x = 100;
        win.y = 80;
        win.width = 300;
        win.height = 200;
        auto [child_handle, child] = proc.windows.create(this->emu.memory);
        child.handle = child_handle.bits;
        child.thread_id = thread.id;
        child.parent_handle = win.handle;
        child.style = WS_VISIBLE | WS_CHILD;
        child.width = 220;
        child.height = 60;
        const auto pointer = [&](const UINT message, const int x) {
            this->emu.handle_ui_event({.window = win.handle,
                                       .message = message,
                                       .wParam = message == WM_LBUTTONUP ? 0u : MK_LBUTTON,
                                       .lParam = (10u << 16) | static_cast<uint32_t>(x)});
        };
        pointer(WM_LBUTTONDOWN, 20);
        pointer(WM_MOUSEMOVE, 40);
        pointer(WM_LBUTTONUP, 55);
        pointer(WM_LBUTTONDOWN, 80);
        pointer(WM_LBUTTONUP, 81);
        const auto pop = [&] {
            return thread.peek_pending_message(this->emu, win.handle, WM_MOUSEMOVE, WM_LBUTTONUP, message_retrieval_mode::remove);
        };
        const emulator_object<msg> press{this->emu.memory, this->storage + 0x500};
        ASSERT_TRUE(syscalls::handle_NtUserPeekMessage(this->context(), press, win.handle, WM_LBUTTONDOWN, WM_LBUTTONDOWN, PM_REMOVE));
        ASSERT_EQ(child.handle, press.read().window);
        const auto command = [&] {
            syscalls::handle_NtUserMessageCall(this->context(), win.handle, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, 0, this->storage + 0x500,
                                               FNID_DEFWINDOW, FALSE);
        };
        command();
        EXPECT_EQ(135, win.x);
        EXPECT_EQ(80, win.y);
        EXPECT_EQ(0u, win.style & WS_MAXIMIZE);
        EXPECT_EQ(0u, proc.mouse_capture_window);
        const auto next = pop();
        ASSERT_TRUE(next);
        EXPECT_EQ(WM_LBUTTONDOWN, next->message);
        EXPECT_EQ(180, next->pt.x);
        const auto up = pop();
        ASSERT_TRUE(up);
        EXPECT_EQ(WM_LBUTTONUP, up->message);
        EXPECT_FALSE(pop());
        command();
        EXPECT_EQ(135, win.x);
        EXPECT_EQ(1, std::ranges::count(thread.message_queue, WM_ENTERSIZEMOVE, &msg::message));
        EXPECT_EQ(1, std::ranges::count(thread.message_queue, WM_EXITSIZEMOVE, &msg::message));
    }

    TEST_F(WindowCreationStyleTest, AnOverlappedWindowGetsACaptionAndClipsSiblings)
    {
        EXPECT_EQ(static_cast<DWORD>(WS_CAPTION | WS_CLIPSIBLINGS), this->style_after_creation(WS_OVERLAPPED));
    }

    TEST_F(WindowCreationStyleTest, APopupWindowClipsSiblingsWithoutACaption)
    {
        EXPECT_EQ(static_cast<DWORD>(WS_POPUP | WS_CLIPSIBLINGS), this->style_after_creation(WS_POPUP));
        for (const auto& message : this->emu.vcpu(0).active_thread->message_queue)
        {
            EXPECT_NE(WM_DWMNCRENDERINGCHANGED, message.message);
        }
    }

    TEST_F(WindowCreationStyleTest, NonclientPolicyOverridesTheFrameWithoutChangingTheStyle)
    {
        const emulator_object<USER_WINDOWCOMPOSITIONATTRIBDATA> data{this->emu.memory, this->storage + 0x300};
        const auto value = this->storage + 0x400;
        auto& thread = *this->emu.vcpu(0).active_thread;
        for (const DWORD style : {WS_POPUP | WS_CAPTION, WS_POPUP | WS_THICKFRAME, WS_POPUP})
        {
            auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
            win.handle = handle.bits;
            win.parent_handle = this->emu.process.default_desktop_window_handle.bits;
            win.thread_id = thread.id;
            win.style = style;
            const auto rendering = [&] {
                data.write({.Attrib = WCA_NCRENDERING_ENABLED, .pvData = value, .cbData = sizeof(BOOL)});
                EXPECT_TRUE(syscalls::handle_NtUserGetWindowCompositionAttribute(this->context(), win.handle, data));
                return this->emu.memory.read_memory<BOOL>(value);
            };
            const auto set_policy = [&](const uint32_t policy, const uint32_t size = sizeof(uint32_t)) {
                this->emu.memory.write_memory(value, policy);
                data.write({.Attrib = WCA_NCRENDERING_POLICY, .pvData = value, .cbData = size});
                return syscalls::handle_NtUserSetWindowCompositionAttribute(this->context(), win.handle, data);
            };

            const BOOL from_style = style != WS_POPUP ? TRUE : FALSE;
            EXPECT_EQ(from_style, rendering());
            EXPECT_FALSE(set_policy(1, 2));
            EXPECT_EQ(from_style, rendering());
            ASSERT_TRUE(set_policy(2));
            EXPECT_EQ(TRUE, rendering());
            ASSERT_TRUE(set_policy(1));
            EXPECT_EQ(FALSE, rendering());
            ASSERT_FALSE(thread.message_queue.empty());
            EXPECT_EQ(WM_DWMNCRENDERINGCHANGED, thread.message_queue.back().message);
            EXPECT_EQ(0u, thread.message_queue.back().wParam);
            ASSERT_TRUE(set_policy(0));
            EXPECT_EQ(from_style, rendering());
            EXPECT_EQ(style, win.style);
        }
    }
}
