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
