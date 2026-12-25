#include "../std_include.hpp"
#include "surface_alpha.hpp"
#include "window_geometry.hpp"
#include "../keyboard_layout.hpp"
#include "../vulkan_handle_utils.hpp"
#include <platform/ui_backend.hpp>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <future>
#include <utils/finally.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

namespace sogen
{
    namespace
    {

#ifdef _WIN32
        void apply_application_icon(SDL_Window* window)
        {
            auto* hwnd =
                static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
            if (!hwnd)
            {
                return;
            }
            HICON icon = LoadIconW(GetModuleHandleW(nullptr), L"GLFW_ICON");
            if (!icon)
            {
                return;
            }
            SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
            SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        }
#endif

        // X11 can run without a window manager to process SDL's SetKeyboardFocus request. Use XSetInputFocus
        // instead, but only when no external X11 client owns the focus.
        void apply_x11_focus_fallback(SDL_Window* window)
        {
            const auto* driver = SDL_GetCurrentVideoDriver();
            if (!driver || std::string_view{driver} != "x11")
            {
                return;
            }

            using x_window = uintptr_t;
            using x_get_input_focus = int (*)(void*, x_window*, int*);
            using x_set_input_focus = int (*)(void*, x_window, int, x_window);
            using x_flush = int (*)(void*);

            static auto* x11 = [] {
                if (auto* library = SDL_LoadObject("libX11.so.6"))
                {
                    return library;
                }
                return SDL_LoadObject("libX11.so");
            }();
            static auto get_input_focus = x11 ? reinterpret_cast<x_get_input_focus>(SDL_LoadFunction(x11, "XGetInputFocus")) : nullptr;
            static auto set_input_focus = x11 ? reinterpret_cast<x_set_input_focus>(SDL_LoadFunction(x11, "XSetInputFocus")) : nullptr;
            static auto flush = x11 ? reinterpret_cast<x_flush>(SDL_LoadFunction(x11, "XFlush")) : nullptr;
            if (!get_input_focus || !set_input_focus || !flush)
            {
                return;
            }

            const auto properties = SDL_GetWindowProperties(window);
            auto* display = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
            const auto xwindow = static_cast<x_window>(SDL_GetNumberProperty(properties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
            if (display && xwindow != 0)
            {
                x_window focused_window{};
                int revert_to{};
                get_input_focus(display, &focused_window, &revert_to);
                constexpr x_window no_focus = 0;
                constexpr x_window pointer_root = 1;
                constexpr int revert_to_pointer_root = 1;

                auto* focused_sdl_window = SDL_GetKeyboardFocus();
                const auto focused_sdl_properties = focused_sdl_window ? SDL_GetWindowProperties(focused_sdl_window) : 0;
                const bool own_window_has_focus =
                    focused_sdl_properties &&
                    SDL_GetPointerProperty(focused_sdl_properties, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr) == display &&
                    static_cast<x_window>(SDL_GetNumberProperty(focused_sdl_properties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)) ==
                        focused_window;

                if (focused_window == no_focus || focused_window == pointer_root || own_window_has_focus)
                {
                    set_input_focus(display, xwindow, revert_to_pointer_root, 0);
                    flush(display);
                }
            }
        }

        void show_window(SDL_Window* window, const bool activate)
        {
            if (activate)
            {
                SDL_ShowWindow(window);
                return;
            }

            // TODO: SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN may not be honored on all platforms,
            //       and hiding a host window may deactivate it even when not requested
            //       (e.g., toggling WS_VISIBLE via SetWindowLong), causing spurious
            //       WM_ACTIVATE/WM_KILLFOCUS messages in the guest.

            constexpr auto* hint = SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN;
            SDL_SetHintWithPriority(hint, "0", SDL_HINT_OVERRIDE);
            SDL_ShowWindow(window);
            SDL_ResetHint(hint);
        }

        std::string make_host_window_title(const std::u16string_view title)
        {
            auto guest_title = u16_to_u8(title);
            if (guest_title.empty())
            {
                return guest_title;
            }
            return "Sogen - " + guest_title;
        }

        uint64_t pack_point(const int x, const int y)
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(y) & 0xFFFFu) << 16) |
                   static_cast<uint64_t>(static_cast<uint32_t>(x) & 0xFFFFu);
        }

        uint16_t low_word(const uint64_t value)
        {
            return static_cast<uint16_t>(value & 0xFFFFu);
        }

        uint64_t make_high_word_wparam(const uint16_t key_state, const uint16_t high_word)
        {
            return static_cast<uint64_t>(key_state) | (static_cast<uint64_t>(high_word) << 16);
        }

        int16_t sdl_wheel_delta(const float amount)
        {
            const auto delta = static_cast<int32_t>(amount * static_cast<float>(WHEEL_DELTA));
            if (delta > INT16_MAX)
            {
                return INT16_MAX;
            }
            if (delta < INT16_MIN)
            {
                return INT16_MIN;
            }
            return static_cast<int16_t>(delta);
        }

        uint16_t sdl_mouse_button_to_mk(const uint8_t button)
        {
            switch (button)
            {
            case SDL_BUTTON_LEFT:
                return MK_LBUTTON;
            case SDL_BUTTON_RIGHT:
                return MK_RBUTTON;
            case SDL_BUTTON_MIDDLE:
                return MK_MBUTTON;
            case SDL_BUTTON_X1:
                return MK_XBUTTON1;
            case SDL_BUTTON_X2:
                return MK_XBUTTON2;
            default:
                return 0;
            }
        }

        uint16_t sdl_mouse_mask_to_mk(const SDL_MouseButtonFlags buttons)
        {
            uint16_t result = 0;
            if ((buttons & SDL_BUTTON_LMASK) != 0)
            {
                result |= MK_LBUTTON;
            }
            if ((buttons & SDL_BUTTON_RMASK) != 0)
            {
                result |= MK_RBUTTON;
            }
            if ((buttons & SDL_BUTTON_MMASK) != 0)
            {
                result |= MK_MBUTTON;
            }
            if ((buttons & SDL_BUTTON_X1MASK) != 0)
            {
                result |= MK_XBUTTON1;
            }
            if ((buttons & SDL_BUTTON_X2MASK) != 0)
            {
                result |= MK_XBUTTON2;
            }
            return result;
        }

        uint32_t sdl_mouse_button_down_message(const uint8_t button)
        {
            switch (button)
            {
            case SDL_BUTTON_LEFT:
                return WM_LBUTTONDOWN;
            case SDL_BUTTON_RIGHT:
                return WM_RBUTTONDOWN;
            case SDL_BUTTON_MIDDLE:
                return WM_MBUTTONDOWN;
            case SDL_BUTTON_X1:
            case SDL_BUTTON_X2:
                return WM_XBUTTONDOWN;
            default:
                return 0;
            }
        }

        uint32_t sdl_mouse_button_up_message(const uint8_t button)
        {
            switch (button)
            {
            case SDL_BUTTON_LEFT:
                return WM_LBUTTONUP;
            case SDL_BUTTON_RIGHT:
                return WM_RBUTTONUP;
            case SDL_BUTTON_MIDDLE:
                return WM_MBUTTONUP;
            case SDL_BUTTON_X1:
            case SDL_BUTTON_X2:
                return WM_XBUTTONUP;
            default:
                return 0;
            }
        }

        uint16_t sdl_mouse_button_to_xbutton(const uint8_t button)
        {
            switch (button)
            {
            case SDL_BUTTON_X1:
                return XBUTTON1;
            case SDL_BUTTON_X2:
                return XBUTTON2;
            default:
                return 0;
            }
        }

        uint64_t mouse_button_wparam(const uint16_t key_state, const uint8_t button)
        {
            if (const auto xbutton = sdl_mouse_button_to_xbutton(button); xbutton != 0)
            {
                return make_high_word_wparam(key_state, xbutton);
            }
            return key_state;
        }

        uint64_t map_sdl_keycode(const SDL_Keycode key)
        {
            if (key >= 'a' && key <= 'z')
            {
                return static_cast<uint64_t>(key) - static_cast<uint64_t>('a') + static_cast<uint64_t>('A');
            }

            if ((key >= '0' && key <= '9') || key == SDLK_RETURN || key == SDLK_ESCAPE || key == SDLK_BACKSPACE || key == SDLK_TAB ||
                key == SDLK_SPACE)
            {
                return static_cast<uint64_t>(key);
            }

            switch (key)
            {
            case SDLK_LEFT:
                return VK_LEFT;
            case SDLK_UP:
                return VK_UP;
            case SDLK_RIGHT:
                return VK_RIGHT;
            case SDLK_DOWN:
                return VK_DOWN;
            case SDLK_DELETE:
                return VK_DELETE;
            case SDLK_HOME:
                return VK_HOME;
            case SDLK_END:
                return VK_END;
            case SDLK_PAGEUP:
                return VK_PRIOR;
            case SDLK_PAGEDOWN:
                return VK_NEXT;
            case SDLK_INSERT:
                return VK_INSERT;
            case SDLK_LSHIFT:
            case SDLK_RSHIFT:
                return VK_SHIFT;
            case SDLK_LCTRL:
            case SDLK_RCTRL:
                return VK_CONTROL;
            case SDLK_LALT:
            case SDLK_RALT:
                return VK_MENU;
            case SDLK_LGUI:
                return VK_LWIN;
            case SDLK_RGUI:
                return VK_RWIN;
            case SDLK_CAPSLOCK:
                return VK_CAPITAL;
            case SDLK_GRAVE:
                return VK_OEM_3;
            case SDLK_MINUS:
                return VK_OEM_MINUS;
            case SDLK_EQUALS:
                return VK_OEM_PLUS;
            case SDLK_LEFTBRACKET:
                return VK_OEM_4;
            case SDLK_RIGHTBRACKET:
                return VK_OEM_6;
            case SDLK_BACKSLASH:
                return VK_OEM_5;
            case SDLK_SEMICOLON:
                return VK_OEM_1;
            case SDLK_APOSTROPHE:
                return VK_OEM_7;
            case SDLK_COMMA:
                return VK_OEM_COMMA;
            case SDLK_PERIOD:
                return VK_OEM_PERIOD;
            case SDLK_SLASH:
                return VK_OEM_2;
            case SDLK_KP_0:
                return VK_NUMPAD0;
            case SDLK_KP_1:
                return VK_NUMPAD1;
            case SDLK_KP_2:
                return VK_NUMPAD2;
            case SDLK_KP_3:
                return VK_NUMPAD3;
            case SDLK_KP_4:
                return VK_NUMPAD4;
            case SDLK_KP_5:
                return VK_NUMPAD5;
            case SDLK_KP_6:
                return VK_NUMPAD6;
            case SDLK_KP_7:
                return VK_NUMPAD7;
            case SDLK_KP_8:
                return VK_NUMPAD8;
            case SDLK_KP_9:
                return VK_NUMPAD9;
            case SDLK_KP_PERIOD:
                return VK_DECIMAL;
            case SDLK_KP_PLUS:
                return VK_ADD;
            case SDLK_KP_MINUS:
                return VK_SUBTRACT;
            case SDLK_KP_MULTIPLY:
                return VK_MULTIPLY;
            case SDLK_KP_DIVIDE:
                return VK_DIVIDE;
            case SDLK_KP_ENTER:
                return VK_RETURN;
            default:
                if (key >= SDLK_F1 && key <= SDLK_F12)
                {
                    return VK_F1 + static_cast<uint64_t>(key - SDLK_F1);
                }
                return 0;
            }
        }

        struct scancode_context
        {
            bool key_up = false;
            bool was_down = false;
            bool alt_context = false;
            uint16_t repeat_count = 1;
        };

        uint64_t map_sdl_scancode(const SDL_Scancode scancode, const scancode_context context = {})
        {
            struct scan_result
            {
                uint8_t scan_code = 0;
                bool extended = false;
            };

            const auto scan = [&]() -> scan_result {
                switch (scancode)
                {
                // Letters
                case SDL_SCANCODE_A:
                    return {.scan_code = 0x1E};
                case SDL_SCANCODE_B:
                    return {.scan_code = 0x30};
                case SDL_SCANCODE_C:
                    return {.scan_code = 0x2E};
                case SDL_SCANCODE_D:
                    return {.scan_code = 0x20};
                case SDL_SCANCODE_E:
                    return {.scan_code = 0x12};
                case SDL_SCANCODE_F:
                    return {.scan_code = 0x21};
                case SDL_SCANCODE_G:
                    return {.scan_code = 0x22};
                case SDL_SCANCODE_H:
                    return {.scan_code = 0x23};
                case SDL_SCANCODE_I:
                    return {.scan_code = 0x17};
                case SDL_SCANCODE_J:
                    return {.scan_code = 0x24};
                case SDL_SCANCODE_K:
                    return {.scan_code = 0x25};
                case SDL_SCANCODE_L:
                    return {.scan_code = 0x26};
                case SDL_SCANCODE_M:
                    return {.scan_code = 0x32};
                case SDL_SCANCODE_N:
                    return {.scan_code = 0x31};
                case SDL_SCANCODE_O:
                    return {.scan_code = 0x18};
                case SDL_SCANCODE_P:
                    return {.scan_code = 0x19};
                case SDL_SCANCODE_Q:
                    return {.scan_code = 0x10};
                case SDL_SCANCODE_R:
                    return {.scan_code = 0x13};
                case SDL_SCANCODE_S:
                    return {.scan_code = 0x1F};
                case SDL_SCANCODE_T:
                    return {.scan_code = 0x14};
                case SDL_SCANCODE_U:
                    return {.scan_code = 0x16};
                case SDL_SCANCODE_V:
                    return {.scan_code = 0x2F};
                case SDL_SCANCODE_W:
                    return {.scan_code = 0x11};
                case SDL_SCANCODE_X:
                    return {.scan_code = 0x2D};
                case SDL_SCANCODE_Y:
                    return {.scan_code = 0x15};
                case SDL_SCANCODE_Z:
                    return {.scan_code = 0x2C};

                // Number row
                case SDL_SCANCODE_1:
                    return {.scan_code = 0x02};
                case SDL_SCANCODE_2:
                    return {.scan_code = 0x03};
                case SDL_SCANCODE_3:
                    return {.scan_code = 0x04};
                case SDL_SCANCODE_4:
                    return {.scan_code = 0x05};
                case SDL_SCANCODE_5:
                    return {.scan_code = 0x06};
                case SDL_SCANCODE_6:
                    return {.scan_code = 0x07};
                case SDL_SCANCODE_7:
                    return {.scan_code = 0x08};
                case SDL_SCANCODE_8:
                    return {.scan_code = 0x09};
                case SDL_SCANCODE_9:
                    return {.scan_code = 0x0A};
                case SDL_SCANCODE_0:
                    return {.scan_code = 0x0B};

                // Basic keys
                case SDL_SCANCODE_ESCAPE:
                    return {.scan_code = 0x01};
                case SDL_SCANCODE_BACKSPACE:
                    return {.scan_code = 0x0E};
                case SDL_SCANCODE_TAB:
                    return {.scan_code = 0x0F};
                case SDL_SCANCODE_RETURN:
                    return {.scan_code = 0x1C};
                case SDL_SCANCODE_SPACE:
                    return {.scan_code = 0x39};

                // Modifiers
                case SDL_SCANCODE_LSHIFT:
                    return {.scan_code = 0x2A};
                case SDL_SCANCODE_RSHIFT:
                    return {.scan_code = 0x36};
                case SDL_SCANCODE_LCTRL:
                    return {.scan_code = 0x1D};
                case SDL_SCANCODE_RCTRL:
                    return {.scan_code = 0x1D, .extended = true};
                case SDL_SCANCODE_LALT:
                    return {.scan_code = 0x38};
                case SDL_SCANCODE_RALT:
                    return {.scan_code = 0x38, .extended = true};
                case SDL_SCANCODE_LGUI:
                    return {.scan_code = 0x5B, .extended = true};
                case SDL_SCANCODE_RGUI:
                    return {.scan_code = 0x5C, .extended = true};
                case SDL_SCANCODE_APPLICATION:
                    return {.scan_code = 0x5D, .extended = true};

                // Navigation cluster: extended
                case SDL_SCANCODE_INSERT:
                    return {.scan_code = 0x52, .extended = true};
                case SDL_SCANCODE_DELETE:
                    return {.scan_code = 0x53, .extended = true};
                case SDL_SCANCODE_HOME:
                    return {.scan_code = 0x47, .extended = true};
                case SDL_SCANCODE_END:
                    return {.scan_code = 0x4F, .extended = true};
                case SDL_SCANCODE_PAGEUP:
                    return {.scan_code = 0x49, .extended = true};
                case SDL_SCANCODE_PAGEDOWN:
                    return {.scan_code = 0x51, .extended = true};

                // Arrow keys: extended
                case SDL_SCANCODE_LEFT:
                    return {.scan_code = 0x4B, .extended = true};
                case SDL_SCANCODE_UP:
                    return {.scan_code = 0x48, .extended = true};
                case SDL_SCANCODE_RIGHT:
                    return {.scan_code = 0x4D, .extended = true};
                case SDL_SCANCODE_DOWN:
                    return {.scan_code = 0x50, .extended = true};

                // Locks
                case SDL_SCANCODE_CAPSLOCK:
                    return {.scan_code = 0x3A};
                case SDL_SCANCODE_NUMLOCKCLEAR:
                    return {.scan_code = 0x45};
                case SDL_SCANCODE_SCROLLLOCK:
                    return {.scan_code = 0x46};

                // Punctuation, US keyboard physical positions
                case SDL_SCANCODE_GRAVE:
                    return {.scan_code = 0x29};
                case SDL_SCANCODE_MINUS:
                    return {.scan_code = 0x0C};
                case SDL_SCANCODE_EQUALS:
                    return {.scan_code = 0x0D};
                case SDL_SCANCODE_LEFTBRACKET:
                    return {.scan_code = 0x1A};
                case SDL_SCANCODE_RIGHTBRACKET:
                    return {.scan_code = 0x1B};
                case SDL_SCANCODE_BACKSLASH:
                    return {.scan_code = 0x2B};
                case SDL_SCANCODE_NONUSHASH:
                    return {.scan_code = 0x2B};
                case SDL_SCANCODE_SEMICOLON:
                    return {.scan_code = 0x27};
                case SDL_SCANCODE_APOSTROPHE:
                    return {.scan_code = 0x28};
                case SDL_SCANCODE_COMMA:
                    return {.scan_code = 0x33};
                case SDL_SCANCODE_PERIOD:
                    return {.scan_code = 0x34};
                case SDL_SCANCODE_SLASH:
                    return {.scan_code = 0x35};
                case SDL_SCANCODE_NONUSBACKSLASH:
                    return {.scan_code = 0x56};

                // Function keys
                case SDL_SCANCODE_F1:
                    return {.scan_code = 0x3B};
                case SDL_SCANCODE_F2:
                    return {.scan_code = 0x3C};
                case SDL_SCANCODE_F3:
                    return {.scan_code = 0x3D};
                case SDL_SCANCODE_F4:
                    return {.scan_code = 0x3E};
                case SDL_SCANCODE_F5:
                    return {.scan_code = 0x3F};
                case SDL_SCANCODE_F6:
                    return {.scan_code = 0x40};
                case SDL_SCANCODE_F7:
                    return {.scan_code = 0x41};
                case SDL_SCANCODE_F8:
                    return {.scan_code = 0x42};
                case SDL_SCANCODE_F9:
                    return {.scan_code = 0x43};
                case SDL_SCANCODE_F10:
                    return {.scan_code = 0x44};
                case SDL_SCANCODE_F11:
                    return {.scan_code = 0x57};
                case SDL_SCANCODE_F12:
                    return {.scan_code = 0x58};

                // Extended F keys, usually not needed for older Win32 games,
                // but harmless if something asks for them.
                case SDL_SCANCODE_F13:
                    return {.scan_code = 0x64};
                case SDL_SCANCODE_F14:
                    return {.scan_code = 0x65};
                case SDL_SCANCODE_F15:
                    return {.scan_code = 0x66};

                // Keypad
                case SDL_SCANCODE_KP_7:
                    return {.scan_code = 0x47};
                case SDL_SCANCODE_KP_8:
                    return {.scan_code = 0x48};
                case SDL_SCANCODE_KP_9:
                    return {.scan_code = 0x49};
                case SDL_SCANCODE_KP_MINUS:
                    return {.scan_code = 0x4A};
                case SDL_SCANCODE_KP_4:
                    return {.scan_code = 0x4B};
                case SDL_SCANCODE_KP_5:
                    return {.scan_code = 0x4C};
                case SDL_SCANCODE_KP_6:
                    return {.scan_code = 0x4D};
                case SDL_SCANCODE_KP_PLUS:
                    return {.scan_code = 0x4E};
                case SDL_SCANCODE_KP_1:
                    return {.scan_code = 0x4F};
                case SDL_SCANCODE_KP_2:
                    return {.scan_code = 0x50};
                case SDL_SCANCODE_KP_3:
                    return {.scan_code = 0x51};
                case SDL_SCANCODE_KP_0:
                    return {.scan_code = 0x52};
                case SDL_SCANCODE_KP_PERIOD:
                    return {.scan_code = 0x53};
                case SDL_SCANCODE_KP_MULTIPLY:
                    return {.scan_code = 0x37};
                case SDL_SCANCODE_KP_DIVIDE:
                    return {.scan_code = 0x35, .extended = true};
                case SDL_SCANCODE_KP_ENTER:
                    return {.scan_code = 0x1C, .extended = true};

                // Special keys
                case SDL_SCANCODE_PRINTSCREEN:
                    return {.scan_code = 0x37, .extended = true};
                case SDL_SCANCODE_PAUSE:
                    return {.scan_code = 0x45};
                case SDL_SCANCODE_MENU:
                    return {.scan_code = 0x5D, .extended = true};

                default:
                    return {};
                }
            }();

            if (scan.scan_code == 0)
            {
                return 0;
            }

            uint64_t scan_code = 0;

            // bits 0-15: repeat count
            scan_code |= static_cast<uint64_t>(context.repeat_count == 0 ? 1 : context.repeat_count);

            // bits 16-23: scan code
            scan_code |= static_cast<uint64_t>(scan.scan_code) << 16;

            // bit 24: extended key
            if (scan.extended)
            {
                scan_code |= 1ull << 24;
            }

            // bit 29: context code, normally ALT/syskey context
            if (context.alt_context)
            {
                scan_code |= 1ull << 29;
            }

            // bit 30: previous key state
            if (context.was_down)
            {
                scan_code |= 1ull << 30;
            }

            // bit 31: transition state, set for key release
            if (context.key_up)
            {
                scan_code |= 1ull << 31;
            }

            return scan_code;
        }

        class sdl_ui_backend final : public ui_backend
        {
          public:
            using ui_backend::present_surface;

            struct window_state
            {
                ui_window_desc desc{};
                SDL_Window* window{};
                SDL_Renderer* renderer{};
                SDL_Texture* texture{};
                int texture_width{};
                int texture_height{};
                ui_surface_format texture_format{ui_surface_format::bgra8};
                bool has_surface{};
                bool translucent{};
                bool popup{};
                bool vulkan_surface{};
                std::vector<uint32_t> blended_pixels{};
                ui_surface_desc popup_surface{};
                std::vector<uint8_t> popup_pixels{};
                std::optional<std::pair<int, int>> placed_position{};
            };

            struct pending_key_release
            {
                hwnd window{};
                uint32_t message{};
                uint64_t virtual_key{};
                uint64_t scan_code{};
                size_t scancode_index{};
                std::chrono::steady_clock::time_point due{};
            };

            ~sdl_ui_backend() override
            {
                this->reset();

                if (this->vulkan_library_loaded_)
                {
                    SDL_Vulkan_UnloadLibrary();
                }

                if (this->initialized_)
                {
                    SDL_QuitSubSystem(SDL_INIT_VIDEO);
                }
            }

            void reset() override
            {
                ++this->cursor_generation_;
                ++this->presentation_generation_;
                this->clear_system_cursors();
                for (auto& [guest, state] : this->windows_)
                {
                    (void)guest;
                    destroy_window_resources(state);
                }

                this->windows_.clear();
                this->guest_by_window_id_.clear();
                this->cursor_capture_ = {};
                this->captured_window_id_ = 0;
                this->active_window_ = 0;
                this->mouse_button_state_ = 0;
                this->key_down_.fill(false);
                this->pending_key_releases_.clear();

                if (this->initialized_)
                {
                    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
                }
            }

            void set_event_sink(event_sink sink) override
            {
                this->sink_ = std::move(sink);
            }

            void set_snapshot_request_sink(const std::function<void()>& sink) override
            {
                this->snapshot_request_sink_ = sink;
            }

            void pump_events() override
            {
                {
                    const std::lock_guard lock(this->command_mutex_);
                    if (!this->ui_thread_known_)
                    {
                        this->ui_thread_id_ = std::this_thread::get_id();
                        this->ui_thread_known_ = true;
                    }
                }

                this->drain_commands();
                if (!this->ensure_initialized())
                {
                    return;
                }

                this->deliver_pending_key_releases();

                // SDL pumps a batch of client-relative positions before dispatch. Moving the window in response
                // to one event must not change the screen coordinates of later events in that batch.
                hwnd drag_source{};
                std::pair<int32_t, int32_t> drag_origin{};
                const auto post_pointer = [&](const hwnd guest, const uint32_t message, const uint64_t flags, const uint64_t point,
                                              const std::optional<std::pair<int32_t, int32_t>>& relative) {
                    ui_event pointer{.window = guest, .message = message, .wParam = flags, .lParam = point, .relative_motion = relative};
                    if (!relative && (message == WM_LBUTTONUP || (message == WM_MOUSEMOVE && (flags & MK_LBUTTON) != 0)))
                    {
                        if (drag_source != guest)
                        {
                            if (const auto* state = this->resolve_window(guest); state && state->desc.top_level && !state->popup)
                            {
                                const auto& desc = state->desc;
                                drag_origin = {desc.rect.left + desc.client_insets.left, desc.rect.top + desc.client_insets.top};
                                drag_source = guest;
                            }
                        }
                        if (drag_source == guest)
                        {
                            pointer.cursor_target.emplace(drag_origin.first + static_cast<int16_t>(point),
                                                          drag_origin.second + static_cast<int16_t>(point >> 16));
                        }
                    }
                    if (this->sink_)
                    {
                        this->sink_(pointer);
                    }
                };

                SDL_Event event{};
                while (SDL_PollEvent(&event))
                {
                    switch (event.type)
                    {
                    case SDL_EVENT_QUIT:
                        for (const auto& [guest, window] : this->windows_)
                        {
                            (void)window;
                            this->post_event(guest, WM_CLOSE, 0, 0);
                        }
                        break;

                    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                        if (const auto guest = this->resolve_guest(event.window.windowID); guest != 0)
                        {
                            this->post_event(guest, WM_CLOSE, 0, 0);
                        }
                        break;

                    // Window focus/cursor transitions drive activation. Games gate their per-frame mouse
                    // polling on WM_ACTIVATE (in_appactive) plus the foreground window, so a window that is
                    // never told it became active never reads the mouse.
                    case SDL_EVENT_WINDOW_FOCUS_GAINED:
                    case SDL_EVENT_WINDOW_MOUSE_ENTER:
                        this->set_window_active(this->resolve_guest(event.window.windowID), true);
                        break;

                    case SDL_EVENT_WINDOW_FOCUS_LOST:
                        this->set_window_active(this->resolve_guest(event.window.windowID), false);
                        break;

                    // A host window sits where its guest window's frame is, so a user move moves the guest window.
                    case SDL_EVENT_WINDOW_MOVED:
                        if (const auto guest = this->resolve_guest(event.window.windowID);
                            guest != 0 && !this->is_popup(guest) &&
                            !this->consume_own_placement(guest, event.window.data1, event.window.data2))
                        {
                            const auto position = (static_cast<uint64_t>(static_cast<uint16_t>(event.window.data2)) << 16) |
                                                  static_cast<uint16_t>(event.window.data1);
                            drag_source = 0;
                            this->track_host_window_move(guest, event.window.data1, event.window.data2);
                            this->post_event(guest, WM_MOVE, 0, position, std::nullopt,
                                             std::pair<int32_t, int32_t>{event.window.data1, event.window.data2});
                        }
                        break;

                    // The guest renders at its own fixed resolution; the host window can be any size. On a
                    // host resize/expose, re-present the last frame so the letterbox (aspect-preserving fit
                    // with black bars) updates immediately, even if the guest has not produced a new frame.
                    case SDL_EVENT_WINDOW_RESIZED:
                    case SDL_EVENT_WINDOW_MAXIMIZED:
                    case SDL_EVENT_WINDOW_RESTORED:
                    case SDL_EVENT_WINDOW_EXPOSED: {
                        const auto guest = this->resolve_guest(event.window.windowID);
                        if (auto* state = this->resolve_window(guest))
                        {
                            render_window(*state);
                            if (event.type != SDL_EVENT_WINDOW_EXPOSED)
                            {
                                this->post_host_resize(guest, *state);
                            }
                        }
                        this->apply_cursor_capture();
                        break;
                    }

                    case SDL_EVENT_KEY_DOWN: {
                        const auto guest = this->resolve_guest(event.key.windowID);
                        if (guest == 0)
                        {
                            break;
                        }

                        const auto keymod = event.key.mod;
                        if (event.key.key == SDLK_S && (keymod & SDL_KMOD_CTRL) != 0 && (keymod & SDL_KMOD_ALT) != 0 &&
                            (keymod & SDL_KMOD_SHIFT) != 0 && this->snapshot_request_sink_)
                        {
                            if (!event.key.repeat)
                            {
                                this->snapshot_request_sink_();
                            }
                            this->snapshot_key_held_ = true;
                            break;
                        }

                        const auto vk = map_sdl_keycode(event.key.key);
                        if (vk == 0)
                        {
                            break;
                        }

                        bool was_down = event.key.repeat;
                        const auto scancode_index = static_cast<size_t>(event.key.scancode);

                        if (scancode_index < key_down_.size())
                        {
                            this->deliver_pending_key_releases(scancode_index);
                            was_down = was_down || key_down_[scancode_index];
                        }

                        const bool is_alt = vk == VK_MENU;
                        const bool alt_down = (event.key.mod & SDL_KMOD_ALT) != 0;
                        const bool alt_context = !is_alt && alt_down;

                        // TODO: Track repeat count
                        scancode_context context{.was_down = was_down, .alt_context = alt_context};
                        const auto scan = map_sdl_scancode(event.key.scancode, context);
                        if (scan == 0)
                        {
                            break;
                        }

                        if (scancode_index < key_down_.size())
                        {
                            this->record_key_press_start(scancode_index);
                            key_down_[scancode_index] = true;
                        }

                        const uint32_t message = (is_alt || vk == VK_F10 || alt_context) ? WM_SYSKEYDOWN : WM_KEYDOWN;
                        this->post_event(guest, message, vk, scan);

                        if (message == WM_KEYDOWN)
                        {
                            const key_modifiers modifiers{.shift = (event.key.mod & SDL_KMOD_SHIFT) != 0,
                                                          .control = (event.key.mod & SDL_KMOD_CTRL) != 0,
                                                          .alt = (event.key.mod & SDL_KMOD_ALT) != 0,
                                                          .caps_lock = (event.key.mod & SDL_KMOD_CAPS) != 0};
                            const auto character = key_character(static_cast<uint32_t>(vk), modifiers);
                            if (character != 0 && (character < 0x20 || character == 0x7f))
                            {
                                this->post_event(guest, WM_CHAR, character, scan);
                            }
                        }
                        break;
                    }

                    case SDL_EVENT_KEY_UP: {
                        const auto guest = this->resolve_guest(event.key.windowID);
                        if (guest == 0)
                        {
                            break;
                        }

                        if (event.key.key == SDLK_S && this->snapshot_key_held_)
                        {
                            this->snapshot_key_held_ = false;
                            break;
                        }

                        const auto vk = map_sdl_keycode(event.key.key);
                        if (vk == 0)
                        {
                            break;
                        }

                        const bool is_alt = vk == VK_MENU;
                        const bool alt_down = (event.key.mod & SDL_KMOD_ALT) != 0;
                        const bool alt_context = !is_alt && alt_down;

                        scancode_context context{.key_up = true, .was_down = true, .alt_context = alt_context};
                        const auto scan = map_sdl_scancode(event.key.scancode, context);
                        if (scan == 0)
                        {
                            break;
                        }

                        const uint32_t message = (is_alt || vk == VK_F10 || alt_context) ? WM_SYSKEYUP : WM_KEYUP;
                        const auto scancode_index = static_cast<size_t>(event.key.scancode);
                        if (scancode_index < key_down_.size())
                        {
                            if (this->enforce_minimum_key_press_duration(guest, message, vk, scan, scancode_index))
                            {
                                break;
                            }
                            key_down_[scancode_index] = false;
                        }

                        this->post_event(guest, message, vk, scan);
                        break;
                    }

                    case SDL_EVENT_TEXT_INPUT:
                        if (const auto guest = this->resolve_guest(event.text.windowID); guest != 0)
                        {
                            const auto text = u8_to_u16(event.text.text ? std::string_view{event.text.text} : std::string_view{});
                            for (const auto ch : text)
                            {
                                this->post_event(guest, WM_CHAR, ch, 0);
                            }
                        }
                        break;

                    case SDL_EVENT_MOUSE_BUTTON_DOWN:
                        if (const auto message = sdl_mouse_button_down_message(event.button.button); message != 0)
                        {
                            if (const auto guest = this->resolve_guest(event.button.windowID); guest != 0)
                            {
                                if (auto* state = this->resolve_window(guest); state && state->window)
                                {
                                    apply_x11_focus_fallback(state->window);
                                }
                                this->set_window_active(guest, true);
                                this->mouse_button_state_ |= sdl_mouse_button_to_mk(event.button.button);
                                this->post_event(guest, message, mouse_button_wparam(this->mouse_button_state_, event.button.button),
                                                 this->map_window_point(guest, event.button.x, event.button.y),
                                                 this->relative_motion(event.button.windowID, 0.0f, 0.0f));
                            }
                        }
                        break;

                    case SDL_EVENT_MOUSE_BUTTON_UP:
                        if (const auto message = sdl_mouse_button_up_message(event.button.button); message != 0)
                        {
                            if (const auto guest = this->resolve_guest(event.button.windowID); guest != 0)
                            {
                                this->mouse_button_state_ &= static_cast<uint16_t>(~sdl_mouse_button_to_mk(event.button.button));
                                post_pointer(guest, message, mouse_button_wparam(this->mouse_button_state_, event.button.button),
                                             this->map_window_point(guest, event.button.x, event.button.y),
                                             this->relative_motion(event.button.windowID, 0.0f, 0.0f));
                            }
                        }
                        break;

                    case SDL_EVENT_MOUSE_WHEEL:
                        if (const auto guest = this->resolve_guest(event.wheel.windowID); guest != 0)
                        {
                            this->set_window_active(guest, true);

                            const auto point = this->map_window_point(guest, event.wheel.mouse_x, event.wheel.mouse_y);
                            const auto relative = this->relative_motion(event.wheel.windowID, 0.0f, 0.0f);

                            if (const auto delta_y = sdl_wheel_delta(event.wheel.y); delta_y != 0)
                            {
                                this->post_event(guest, WM_MOUSEWHEEL,
                                                 make_high_word_wparam(this->mouse_button_state_, static_cast<uint16_t>(delta_y)), point,
                                                 relative);
                            }
                            if (const auto delta_x = sdl_wheel_delta(event.wheel.x); delta_x != 0)
                            {
                                this->post_event(guest, WM_MOUSEHWHEEL,
                                                 make_high_word_wparam(this->mouse_button_state_, static_cast<uint16_t>(delta_x)), point,
                                                 relative);
                            }
                        }
                        break;

                    case SDL_EVENT_MOUSE_MOTION:
                        if (const auto guest = this->resolve_guest(event.motion.windowID); guest != 0)
                        {
                            this->set_window_active(guest, true);
                            this->mouse_button_state_ = sdl_mouse_mask_to_mk(event.motion.state);
                            post_pointer(guest, WM_MOUSEMOVE, low_word(this->mouse_button_state_),
                                         this->map_window_point(guest, event.motion.x, event.motion.y),
                                         this->relative_motion(event.motion.windowID, event.motion.xrel, event.motion.yrel));
                        }
                        break;

                    default:
                        break;
                    }
                }
            }

            std::vector<std::string> vulkan_instance_extensions() override
            {
                return this->run_sync([this] {
                    std::vector<std::string> extensions;
                    if (!this->ensure_initialized())
                    {
                        return extensions;
                    }
                    if (!this->vulkan_library_loaded_)
                    {
                        if (!SDL_Vulkan_LoadLibrary(nullptr))
                        {
                            return extensions;
                        }
                        this->vulkan_library_loaded_ = true;
                    }

                    Uint32 count{};
                    const auto* names = SDL_Vulkan_GetInstanceExtensions(&count);
                    if (!names)
                    {
                        return extensions;
                    }

                    extensions.reserve(count);
                    for (Uint32 i = 0; i < count; ++i)
                    {
                        extensions.emplace_back(names[i]);
                    }
                    return extensions;
                });
            }

            uint64_t create_vulkan_surface(const hwnd window, const uint64_t instance) override
            {
                return this->run_sync([this, window, instance] {
                    auto* state = this->resolve_window(window);
                    if (state && !state->window)
                    {
                        state = this->resolve_window(this->get_top_level_ancestor(window));
                    }
                    if (!state || !state->window)
                    {
                        return uint64_t{};
                    }

                    if (state->texture)
                    {
                        SDL_DestroyTexture(state->texture);
                        state->texture = nullptr;
                    }
                    if (state->renderer)
                    {
                        SDL_DestroyRenderer(state->renderer);
                        state->renderer = nullptr;

                        // The renderer has already presented into the window. On Windows that binds the window to a
                        // DXGI flip-model swapchain, and it keeps showing that swapchain's last frame instead of
                        // anything presented through a Vulkan surface. Present into a fresh window instead.
                        if (!this->recreate_host_window(*state))
                        {
                            return uint64_t{};
                        }
                    }

                    VkSurfaceKHR surface{};
                    if (!SDL_Vulkan_CreateSurface(state->window, reinterpret_cast<VkInstance>(instance), nullptr, &surface))
                    {
                        state->renderer = SDL_CreateRenderer(state->window, nullptr);
                        render_window(*state);
                        return uint64_t{};
                    }
                    state->vulkan_surface = true;
                    return pack_vulkan_handle(surface);
                });
            }

            void create_window(const ui_window_desc& desc) override
            {
                this->queue_or_run([this, desc] { this->create_window_impl(desc); });
            }

            void create_window_impl(const ui_window_desc& desc)
            {
                if (!this->ensure_initialized())
                {
                    return;
                }

                if (!desc.top_level)
                {
                    auto& state = this->windows_[desc.handle];
                    state.desc = desc;
                    this->redraw_related(desc.handle);
                    return;
                }

                if (is_promoted_child(desc))
                {
                    auto& state = this->windows_[desc.handle];
                    state.desc = desc;
                    this->create_popup_host(state);
                    return;
                }

                const auto flags = host_window_flags(desc);
                const auto width = std::max<int>(1, static_cast<int>(desc.rect.right - desc.rect.left) - desc.client_insets.left -
                                                        desc.client_insets.right);
                const auto height = std::max<int>(1, static_cast<int>(desc.rect.bottom - desc.rect.top) - desc.client_insets.top -
                                                         desc.client_insets.bottom);
                auto* window = create_host_window(desc, flags, width, height);
                if (!window)
                {
                    return;
                }

                SDL_Renderer* renderer{};
                if ((flags & SDL_WINDOW_HIDDEN) == 0)
                {
                    renderer = SDL_CreateRenderer(window, nullptr);
                    if (!renderer)
                    {
                        SDL_DestroyWindow(window);
                        return;
                    }
                }

                auto& state = this->windows_[desc.handle];
                place_host_window(window, state.placed_position, [&] { finish_host_window(window, desc.rect.left, desc.rect.top, flags); });

                state.desc = desc;
                state.window = window;
                state.renderer = renderer;
                this->guest_by_window_id_[SDL_GetWindowID(window)] = desc.handle;
                render_window(state);
            }

            // A child window moved under the desktop window, like a combo box's drop-down list, is top-level but keeps
            // WS_CHILD. It belongs to the window that opened it and never takes activation from it.
            static bool is_promoted_child(const ui_window_desc& desc)
            {
                return desc.top_level && (desc.style & WS_CHILD) != 0 && (desc.style & WS_POPUP) == 0;
            }

            // Only WS_EX_NOACTIVATE makes a window never activated. Menus and tooltips stay inactive through how they
            // are shown (SW_SHOWNA, SWP_NOACTIVATE) or through MA_NOACTIVATE instead, and a borderless popup with
            // WS_EX_TOOLWINDOW is the usual way to keep a window that does need the keyboard off the taskbar.
            static bool is_never_activated(const ui_window_desc& desc)
            {
                return (desc.ex_style & WS_EX_NOACTIVATE) != 0 || is_promoted_child(desc);
            }

            static int client_width(const ui_window_desc& desc)
            {
                return std::max<int>(1, static_cast<int>(desc.rect.right - desc.rect.left) - desc.client_insets.left -
                                            desc.client_insets.right);
            }

            static int client_height(const ui_window_desc& desc)
            {
                return std::max<int>(1, static_cast<int>(desc.rect.bottom - desc.rect.top) - desc.client_insets.top -
                                            desc.client_insets.bottom);
            }

            // SDL places a popup relative to its parent host window, which shows the owner's client area.
            static std::pair<int, int> popup_offset(const ui_window_desc& popup, const ui_window_desc& owner)
            {
                return {popup.rect.left - (owner.rect.left + owner.client_insets.left),
                        popup.rect.top - (owner.rect.top + owner.client_insets.top)};
            }

            window_state* popup_owner(const window_state& state)
            {
                auto* owner = this->resolve_window(this->get_top_level_ancestor(state.desc.owner));
                return owner && owner->window && !owner->popup ? owner : nullptr;
            }

            // Without an owner on screen there is nothing to attach a popup to, so the window gets a plain borderless host at
            // its screen position instead; it still never takes the keyboard or activation.
            void create_unowned_host(window_state& state)
            {
                const Uint64 flags =
                    SDL_WINDOW_BORDERLESS | SDL_WINDOW_UTILITY | SDL_WINDOW_NOT_FOCUSABLE | (state.desc.visible ? 0 : SDL_WINDOW_HIDDEN);
                auto* window = create_host_window(state.desc, flags, client_width(state.desc), client_height(state.desc));
                auto* renderer = window && state.desc.visible ? SDL_CreateRenderer(window, nullptr) : nullptr;
                if (!window || (state.desc.visible && !renderer))
                {
                    if (window)
                    {
                        SDL_DestroyWindow(window);
                    }
                    return;
                }

                place_host_window(window, state.placed_position,
                                  [&] { SDL_SetWindowPosition(window, state.desc.rect.left, state.desc.rect.top); });
                state.window = window;
                state.renderer = renderer;
                this->guest_by_window_id_[SDL_GetWindowID(window)] = state.desc.handle;
                render_window(state);
            }

            void create_popup_host(window_state& state)
            {
                auto* owner = this->popup_owner(state);
                if (!owner)
                {
                    this->create_unowned_host(state);
                    return;
                }

                const auto [x, y] = popup_offset(state.desc, owner->desc);
                const Uint64 flags = SDL_WINDOW_POPUP_MENU | SDL_WINDOW_NOT_FOCUSABLE | (state.desc.visible ? 0 : SDL_WINDOW_HIDDEN);
                auto* window = SDL_CreatePopupWindow(owner->window, x, y, client_width(state.desc), client_height(state.desc), flags);
                if (!window)
                {
                    return;
                }

                auto* renderer = state.desc.visible ? SDL_CreateRenderer(window, nullptr) : nullptr;
                if (state.desc.visible && !renderer)
                {
                    SDL_DestroyWindow(window);
                    return;
                }

                state.window = window;
                state.renderer = renderer;
                state.popup = true;
                this->guest_by_window_id_[SDL_GetWindowID(window)] = state.desc.handle;
                render_window(state);
            }

            void destroy_host(window_state& state)
            {
                if (state.window)
                {
                    SDL_StopTextInput(state.window);
                    this->guest_by_window_id_.erase(SDL_GetWindowID(state.window));
                }
                destroy_window_resources(state);
                state.has_surface = false;
                state.popup = false;
            }

            // SDL_DestroyWindow takes a window's popups and their renderers with it, so they have to go first and come back
            // once the owner's host has been replaced.
            std::vector<hwnd> release_owned_popups(const window_state& owner)
            {
                std::vector<hwnd> popups{};
                for (auto& [handle, state] : this->windows_)
                {
                    if (state.popup && this->popup_owner(state) == &owner)
                    {
                        this->destroy_host(state);
                        popups.push_back(handle);
                    }
                }
                return popups;
            }

            // A popup's texture dies with its renderer, and nothing makes the guest paint it again, so it shows its last
            // frame from a copy.
            void restore_popups(const std::vector<hwnd>& popups)
            {
                for (const auto handle : popups)
                {
                    auto* state = this->resolve_window(handle);
                    if (!state)
                    {
                        continue;
                    }

                    this->create_popup_host(*state);
                    if (!state->popup_pixels.empty() && ensure_renderer(*state))
                    {
                        auto surface = state->popup_surface;
                        surface.pixels = state->popup_pixels.data();
                        update_surface_texture(*state, surface);
                        render_window(*state);
                    }
                }
            }

            void set_window_relationship(const hwnd window, const hwnd parent, const hwnd owner, const bool top_level) override
            {
                this->queue_or_run([this, window, parent, owner, top_level] {
                    auto* state = this->resolve_window(window);
                    if (!state)
                    {
                        return;
                    }

                    const auto previous_root = this->get_top_level_ancestor(window);
                    state->desc.parent = parent;
                    state->desc.owner = owner;
                    state->desc.top_level = top_level;

                    if (!top_level && state->window)
                    {
                        this->destroy_host(*state);
                        state->popup_surface = {};
                        state->popup_pixels = {};
                    }
                    else if (is_promoted_child(state->desc) && !state->window)
                    {
                        this->create_popup_host(*state);
                    }

                    if (previous_root != window)
                    {
                        this->redraw_related(previous_root);
                    }
                    this->redraw_related(window);
                });
            }

            static Uint64 host_window_flags(const ui_window_desc& desc)
            {
                Uint64 flags = 0;
                // A layered window's bitmap carries alpha the host compositor has to blend, which only a transparent
                // host window lets through.
                if ((desc.ex_style & WS_EX_LAYERED) != 0)
                {
                    flags |= SDL_WINDOW_TRANSPARENT;
                }
                if (is_never_activated(desc))
                {
                    flags |= SDL_WINDOW_NOT_FOCUSABLE;
                }
                if (!desc.visible)
                {
                    flags |= SDL_WINDOW_HIDDEN;
                }
                if ((desc.style & WS_VISIBLE) != 0)
                {
                    flags &= ~SDL_WINDOW_HIDDEN;
                }
                if (!desc.nonclient_rendering || (desc.style & WS_CAPTION) != WS_CAPTION)
                {
                    flags |= SDL_WINDOW_BORDERLESS;
                }
                // Only windows with a sizing border (WS_THICKFRAME) can be resized by the user.
                if ((desc.style & WS_CHILD) == 0 && (desc.style & WS_THICKFRAME) != 0)
                {
                    flags |= SDL_WINDOW_RESIZABLE;
                }
                return flags;
            }

            // The host window is sized to the guest client area; we render no frame, so that keeps the present 1:1.
            static SDL_Window* create_host_window(const ui_window_desc& desc, const Uint64 flags, const int width, const int height)
            {
                const auto title = make_host_window_title(desc.title);
                return SDL_CreateWindow(title.c_str(), width, height, flags);
            }

            // A guest window at the top of its screen would put the host title bar above the display, where it cannot be
            // grabbed. The frame of a host window with a title bar is kept inside the display's usable area, a little below
            // its top edge. A borderless window stays where the guest put it.
            static void set_host_window_position(SDL_Window* window, int x, int y)
            {
                constexpr int top_margin = 20;
                const SDL_Point point{.x = x, .y = y};
                SDL_Rect usable{};
                int border_top{};
                int border_left{};
                if ((SDL_GetWindowFlags(window) & SDL_WINDOW_BORDERLESS) == 0 &&
                    SDL_GetDisplayUsableBounds(SDL_GetDisplayForPoint(&point), &usable) &&
                    SDL_GetWindowBordersSize(window, &border_top, &border_left, nullptr, nullptr))
                {
                    x = std::max(x, usable.x + border_left);
                    y = std::max(y, usable.y + top_margin + border_top);
                }

                SDL_SetWindowPosition(window, x, y);
            }

            static void finish_host_window(SDL_Window* window, const int x, const int y, const Uint64 flags)
            {
#ifdef _WIN32
                apply_application_icon(window);
#endif

                set_host_window_position(window, x, y);
                SDL_StartTextInput(window);
                if ((flags & SDL_WINDOW_HIDDEN) == 0)
                {
                    apply_x11_focus_fallback(window);
                }
            }

            bool recreate_host_window(window_state& state)
            {
                auto* old_window = state.window;
                // SDL loads its Vulkan loader, and with it every installed Vulkan driver, for each window created with
                // SDL_WINDOW_VULKAN while it holds none, so only the window a Vulkan surface goes onto asks for Vulkan.
                auto flags = (host_window_flags(state.desc) & ~SDL_WINDOW_HIDDEN) | SDL_WINDOW_VULKAN;
                flags |= SDL_GetWindowFlags(old_window) & SDL_WINDOW_HIDDEN;

                int x{};
                int y{};
                int width{};
                int height{};
                SDL_GetWindowPosition(old_window, &x, &y);
                SDL_GetWindowSize(old_window, &width, &height);

                auto* window = create_host_window(state.desc, flags, width, height);
                if (!window)
                {
                    return false;
                }

                place_host_window(window, state.placed_position, [&] { finish_host_window(window, x, y, flags); });

                const auto popups = this->release_owned_popups(state);
                SDL_StopTextInput(old_window);
                this->guest_by_window_id_.erase(SDL_GetWindowID(old_window));
                SDL_DestroyWindow(old_window);

                state.window = window;
                this->guest_by_window_id_[SDL_GetWindowID(window)] = state.desc.handle;
                this->restore_popups(popups);
                this->apply_cursor_capture();
                return true;
            }

            void destroy_window(const hwnd window) override
            {
                this->queue_or_run([this, window] {
                    if (const auto it = this->windows_.find(window); it != this->windows_.end())
                    {
                        std::erase_if(this->pending_key_releases_, [this, window](const pending_key_release& release) {
                            if (release.window != window)
                            {
                                return false;
                            }
                            if (release.scancode_index < this->key_down_.size())
                            {
                                this->key_down_[release.scancode_index] = false;
                            }
                            return true;
                        });

                        auto* focus_fallback = this->find_focus_fallback(it->second);
                        const auto popups = this->release_owned_popups(it->second);
                        // Child (non-top-level) windows have no SDL window; only top-level windows do.
                        if (it->second.window)
                        {
                            SDL_StopTextInput(it->second.window);
                            this->guest_by_window_id_.erase(SDL_GetWindowID(it->second.window));
                        }
                        destroy_window_resources(it->second);
                        this->windows_.erase(it);
                        this->restore_popups(popups);
                        if (focus_fallback)
                        {
                            apply_x11_focus_fallback(focus_fallback);
                        }
                    }
                });
            }

            void set_window_rect(const hwnd window, const RECT& rect) override
            {
                this->queue_or_run([this, window, rect] {
                    if (auto* state = this->resolve_window(window))
                    {
                        state->desc.rect = rect;
                        if (state->popup)
                        {
                            if (const auto* owner = this->popup_owner(*state))
                            {
                                const auto [x, y] = popup_offset(state->desc, owner->desc);
                                SDL_SetWindowPosition(state->window, x, y);
                                SDL_SetWindowSize(state->window, client_width(state->desc), client_height(state->desc));
                            }
                        }
                        else if (state->desc.top_level)
                        {
                            const auto& insets = state->desc.client_insets;
                            place_host_window(state->window, state->placed_position, [&] {
                                set_host_window_position(state->window, rect.left, rect.top);
                                SDL_SetWindowSize(state->window, std::max<int>(1, (rect.right - rect.left) - insets.left - insets.right),
                                                  std::max<int>(1, (rect.bottom - rect.top) - insets.top - insets.bottom));
                            });
                        }
                        this->redraw_related(window);
                        this->apply_cursor_capture();
                    }
                });
            }

            void set_window_visible(const hwnd window, const bool visible, const bool activate) override
            {
                this->queue_or_run([this, window, visible, activate] {
                    if (auto* state = this->resolve_window(window))
                    {
                        state->desc.visible = visible;
                        if (visible && !state->renderer && ensure_renderer(*state))
                        {
                            render_window(*state);
                        }
                        if (state->popup)
                        {
                            if (visible)
                            {
                                show_window(state->window, activate);
                            }
                            else
                            {
                                SDL_HideWindow(state->window);
                            }
                        }
                        else if (state->desc.top_level)
                        {
                            if (visible)
                            {
                                place_host_window(state->window, state->placed_position, [&] { show_window(state->window, activate); });
                                if (activate)
                                {
                                    apply_x11_focus_fallback(state->window);
                                }
                            }
                            else
                            {
                                auto* focus_fallback = activate ? this->find_focus_fallback(*state) : nullptr;
                                SDL_HideWindow(state->window);
                                if (focus_fallback)
                                {
                                    apply_x11_focus_fallback(focus_fallback);
                                }
                            }
                        }
                        this->redraw_related(window);
                    }
                });
            }

            void set_window_enabled(const hwnd window, const bool enabled) override
            {
                this->queue_or_run([this, window, enabled] {
                    if (auto* state = this->resolve_window(window))
                    {
                        state->desc.enabled = enabled;
                        this->redraw_related(window);
                    }
                });
            }

            void set_window_nonclient_rendering(const hwnd window, const bool enabled) override
            {
                this->queue_or_run([this, window, enabled] {
                    auto* state = this->resolve_window(window);
                    if (!state)
                    {
                        return;
                    }

                    state->desc.nonclient_rendering = enabled;
                    if (state->window && !state->popup && (state->desc.style & WS_CAPTION) == WS_CAPTION)
                    {
                        place_host_window(state->window, state->placed_position, [&] { SDL_SetWindowBordered(state->window, enabled); });
                    }
                });
            }

            void set_window_title(const hwnd window, std::u16string_view title) override
            {
                this->queue_or_run([this, window, title = std::u16string{title}] {
                    if (auto* state = this->resolve_window(window))
                    {
                        state->desc.title = title;
                        if (state->desc.top_level)
                        {
                            const auto host_title = make_host_window_title(title);
                            SDL_SetWindowTitle(state->window, host_title.c_str());
                        }
                        this->redraw_related(window);
                    }
                });
            }

            void present_surface(const hwnd window, const ui_present_request& request) override
            {
                // The queued command runs on the pump thread after this call returns, by which point the
                // guest's pixel buffer may be gone, so take a private copy of it now.
                std::vector<uint8_t> pixels;
                const auto& surface = request.surface;
                if (surface.pixels && surface.stride > 0 && surface.height > 0)
                {
                    const auto size = static_cast<size_t>(surface.stride) * static_cast<size_t>(surface.height);
                    pixels.resize(size);
                    std::memcpy(pixels.data(), surface.pixels, size);
                }

                const auto generation = this->presentation_generation_.load();
                this->queue_or_run([this, window, generation, pixels = std::move(pixels), request = ui_present_request{request}]() mutable {
                    const auto complete = utils::finally([&] {
                        if (request.completion)
                        {
                            request.completion();
                        }
                    });

                    if (generation != this->presentation_generation_.load())
                    {
                        return;
                    }

                    request.surface.pixels = pixels.empty() ? nullptr : pixels.data();

                    // The render target is frequently a child window (e.g. a D3D/Vulkan swap-chain child),
                    // which has no SDL window of its own. Composite its surface onto the top-level
                    // ancestor -- the window that actually owns the on-screen SDL window and renderer.
                    auto* state = this->resolve_window(window);
                    if (state && !state->window)
                    {
                        state = this->resolve_window(this->get_top_level_ancestor(window));
                    }
                    if (state && ensure_renderer(*state))
                    {
                        int current_vsync{};
                        bool restore_vsync = false;

                        if (request.vsync && SDL_GetRenderVSync(state->renderer, &current_vsync) &&
                            current_vsync != static_cast<int>(*request.vsync))
                        {
                            restore_vsync = SDL_SetRenderVSync(state->renderer, *request.vsync);
                            if (!restore_vsync)
                            {
                                SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Cannot set presentation vsync: %s", SDL_GetError());
                            }
                        }

                        update_surface_texture(*state, request.surface);
                        render_window(*state);

                        if (restore_vsync && !SDL_SetRenderVSync(state->renderer, current_vsync))
                        {
                            SDL_LogWarn(SDL_LOG_CATEGORY_RENDER, "Cannot restore renderer vsync: %s", SDL_GetError());
                        }

                        if (state->popup)
                        {
                            state->popup_surface = request.surface;
                            state->popup_pixels = std::move(pixels);
                        }
                    }
                });
            }

            void set_cursor_position(const hwnd window, const int32_t screen_x, const int32_t screen_y) override
            {
                this->queue_or_run([this, window, screen_x, screen_y] {
                    if (auto* state = this->resolve_window(this->get_top_level_ancestor(window)); state && state->window)
                    {
                        const auto [window_x, window_y] = screen_to_window_point(*state, screen_x, screen_y);
                        SDL_WarpMouseInWindow(state->window, window_x, window_y);
                    }
                });
            }

            void set_cursor_clip(const hwnd window, const std::optional<ui_rect>& screen_rect, const bool relative) override
            {
                this->queue_or_run([this, window, screen_rect, relative] {
                    this->cursor_capture_ = cursor_capture{.window = window, .screen_rect = screen_rect, .relative = relative};
                    this->relative_remainder_ = {};
                    this->apply_cursor_capture();
                });
            }

            void set_system_cursor(const uint32_t idc) override
            {
                const std::lock_guard lock(this->command_mutex_);
                const auto generation = this->cursor_generation_.load();
                this->commands_.emplace_back([this, idc, generation] {
                    if (generation != this->cursor_generation_.load())
                    {
                        return;
                    }
                    if (!this->ensure_initialized())
                    {
                        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Cannot initialize video for system cursor: %s", SDL_GetError());
                        return;
                    }
                    SDL_SystemCursor id{SDL_SYSTEM_CURSOR_DEFAULT};
                    switch (idc)
                    {
                    case 32513:
                        id = SDL_SYSTEM_CURSOR_TEXT;
                        break;
                    case 32514:
                        id = SDL_SYSTEM_CURSOR_WAIT;
                        break;
                    case 32515:
                        id = SDL_SYSTEM_CURSOR_CROSSHAIR;
                        break;
                    case 32642:
                        id = SDL_SYSTEM_CURSOR_NWSE_RESIZE;
                        break;
                    case 32643:
                        id = SDL_SYSTEM_CURSOR_NESW_RESIZE;
                        break;
                    case 32644:
                        id = SDL_SYSTEM_CURSOR_EW_RESIZE;
                        break;
                    case 32645:
                        id = SDL_SYSTEM_CURSOR_NS_RESIZE;
                        break;
                    case 32646:
                        id = SDL_SYSTEM_CURSOR_MOVE;
                        break;
                    case 32648:
                        id = SDL_SYSTEM_CURSOR_NOT_ALLOWED;
                        break;
                    case 32649:
                        id = SDL_SYSTEM_CURSOR_POINTER;
                        break;
                    case 32650:
                        id = SDL_SYSTEM_CURSOR_PROGRESS;
                        break;
                    default:
                        break;
                    }
                    const auto [entry, inserted] = this->system_cursors_.try_emplace(id);
                    if (inserted)
                    {
                        entry->second.reset(SDL_CreateSystemCursor(id));
                        if (!entry->second)
                        {
                            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Cannot create system cursor: %s", SDL_GetError());
                        }
                    }
                    if (auto* cursor = entry->second.get(); cursor)
                    {
                        if (SDL_SetCursor(cursor))
                        {
                            return;
                        }
                        SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Cannot select system cursor: %s", SDL_GetError());
                    }
                    if (auto* fallback = SDL_GetDefaultCursor())
                    {
                        SDL_SetCursor(fallback);
                    }
                });
            }

            void set_cursor_visibility(const bool visible) override
            {
                this->queue_or_run([visible] {
                    // SDL cursor visibility is process-global, which matches the single foreground guest game.
                    if (visible)
                    {
                        SDL_ShowCursor();
                    }
                    else
                    {
                        SDL_HideCursor();
                    }
                });
            }

          private:
            struct cursor_deleter
            {
                void operator()(SDL_Cursor* cursor) const
                {
                    SDL_DestroyCursor(cursor);
                }
            };

            void clear_system_cursors()
            {
                if (this->system_cursors_.empty())
                {
                    return;
                }
                assert(this->ui_thread_known_ && this->ui_thread_id_ == std::this_thread::get_id());
                if (auto* cursor = SDL_GetDefaultCursor())
                {
                    SDL_SetCursor(cursor);
                }
                this->system_cursors_.clear();
            }

            // SDL windows are thread-affine. Operations from vCPU workers are queued to the UI thread;
            // the synchronous variant is reserved for Vulkan setup that must return a native handle.
            void queue_or_run(std::function<void()> task)
            {
                {
                    const std::lock_guard lock(this->command_mutex_);
                    if (this->ui_thread_known_ && this->ui_thread_id_ != std::this_thread::get_id())
                    {
                        this->commands_.emplace_back(std::move(task));
                        return;
                    }
                }

                task();
            }

            template <typename Fn>
            auto run_sync(Fn task) -> std::invoke_result_t<Fn>
            {
                using result_type = std::invoke_result_t<Fn>;
                static_assert(!std::is_void_v<result_type>);

                auto task_ptr = std::make_shared<Fn>(std::move(task));
                std::future<result_type> future;
                bool run_direct{};
                {
                    const std::lock_guard lock(this->command_mutex_);
                    run_direct = !this->ui_thread_known_ || this->ui_thread_id_ == std::this_thread::get_id();
                    if (!run_direct)
                    {
                        auto promise = std::make_shared<std::promise<result_type>>();
                        future = promise->get_future();
                        this->commands_.emplace_back([task_ptr, promise = std::move(promise)]() mutable {
                            try
                            {
                                promise->set_value((*task_ptr)());
                            }
                            catch (...)
                            {
                                promise->set_exception(std::current_exception());
                            }
                        });
                    }
                }

                return run_direct ? (*task_ptr)() : future.get();
            }

            void drain_commands()
            {
                std::vector<std::function<void()>> pending;
                {
                    const std::lock_guard lock(this->command_mutex_);
                    pending.swap(this->commands_);
                }

                for (auto& task : pending)
                {
                    task();
                }
            }

            void deliver_pending_key_releases(const std::optional<size_t> forced_scancode = std::nullopt)
            {
                if (!minimum_key_press_duration_enabled())
                {
                    return;
                }

                const auto now = std::chrono::steady_clock::now();
                std::erase_if(this->pending_key_releases_, [this, now, forced_scancode](const pending_key_release& release) {
                    if (forced_scancode.has_value() ? release.scancode_index != *forced_scancode : release.due > now)
                    {
                        return false;
                    }

                    if (release.scancode_index < this->key_down_.size())
                    {
                        this->key_down_[release.scancode_index] = false;
                    }
                    this->post_event(release.window, release.message, release.virtual_key, release.scan_code);
                    return true;
                });
            }

            void record_key_press_start(const size_t scancode_index)
            {
                if (!minimum_key_press_duration_enabled())
                {
                    return;
                }

                if (!this->key_down_[scancode_index])
                {
                    this->key_down_since_[scancode_index] = std::chrono::steady_clock::now();
                }
            }

            bool enforce_minimum_key_press_duration(const hwnd window, const uint32_t message, const uint64_t virtual_key,
                                                    const uint64_t scan_code, const size_t scancode_index)
            {
                if (!minimum_key_press_duration_enabled())
                {
                    return false;
                }

                constexpr auto minimum_key_press_duration = std::chrono::milliseconds{50};
                const auto due = this->key_down_since_[scancode_index] + minimum_key_press_duration;
                if (std::chrono::steady_clock::now() >= due)
                {
                    return false;
                }

                this->pending_key_releases_.push_back({.window = window,
                                                       .message = message,
                                                       .virtual_key = virtual_key,
                                                       .scan_code = scan_code,
                                                       .scancode_index = scancode_index,
                                                       .due = due});
                return true;
            }

            static constexpr bool minimum_key_press_duration_enabled()
            {
#ifdef __ANDROID__
                return true;
#else
                return false;
#endif
            }

            bool ensure_initialized()
            {
                if (!this->initialized_)
                {
                    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
                    this->initialized_ = SDL_InitSubSystem(SDL_INIT_VIDEO);
                }

                return this->initialized_;
            }

            window_state* resolve_window(const hwnd window)
            {
                const auto it = this->windows_.find(window);
                return it == this->windows_.end() ? nullptr : &it->second;
            }

            const window_state* resolve_window(const hwnd window) const
            {
                const auto it = this->windows_.find(window);
                return it == this->windows_.end() ? nullptr : &it->second;
            }

            SDL_Window* find_focus_fallback(const window_state& state)
            {
                if (state.desc.owner != 0)
                {
                    const auto owner = this->get_top_level_ancestor(state.desc.owner);
                    if (auto* owner_state = this->resolve_window(owner); owner_state && owner_state->window && owner_state->desc.visible)
                    {
                        return owner_state->window;
                    }
                }

                return nullptr;
            }

            bool is_popup(const hwnd window) const
            {
                const auto* state = this->resolve_window(window);
                return state && state->popup;
            }

            hwnd get_top_level_ancestor(hwnd window) const
            {
                // Bound the walk so a malformed parent chain (stale handles, a cycle) can't loop forever.
                constexpr auto max_depth = 32;
                for (auto depth = 0; depth < max_depth; ++depth)
                {
                    const auto* state = this->resolve_window(window);
                    if (!state)
                    {
                        return 0;
                    }
                    if (state->desc.top_level || state->desc.parent == 0)
                    {
                        return window;
                    }
                    window = state->desc.parent;
                }

                return window;
            }

            void redraw_related(const hwnd window)
            {
                if (const auto top = this->get_top_level_ancestor(window); top != 0)
                {
                    if (auto* top_state = this->resolve_window(top))
                    {
                        render_window(*top_state);
                    }
                }
            }

            static SDL_PixelFormat get_sdl_pixel_format(const ui_surface_format format)
            {
                switch (format)
                {
                case ui_surface_format::rgba8:
                    return SDL_PIXELFORMAT_RGBA32;
                case ui_surface_format::bgra8:
                default:
                    return SDL_PIXELFORMAT_BGRA32;
                }
            }

            // On Windows each SDL renderer is a Direct3D 11 device of its own, and every device loads and opens the GPU's
            // user-mode driver, which takes tens of milliseconds. Most hidden guest windows are never shown or drawn into, so
            // a host window gets its renderer when it first is. A window a Vulkan surface presents into never gets one again:
            // it would bind that window to a DXGI swap chain (see create_vulkan_surface).
            static bool ensure_renderer(window_state& state)
            {
                if (!state.renderer && state.window && !state.vulkan_surface)
                {
                    state.renderer = SDL_CreateRenderer(state.window, nullptr);
                }
                return state.renderer != nullptr;
            }

            static void destroy_window_resources(window_state& state)
            {
                if (state.texture)
                {
                    SDL_DestroyTexture(state.texture);
                    state.texture = nullptr;
                }
                if (state.renderer)
                {
                    SDL_DestroyRenderer(state.renderer);
                    state.renderer = nullptr;
                }
                if (state.window)
                {
                    SDL_DestroyWindow(state.window);
                    state.window = nullptr;
                }
                state.texture_width = 0;
                state.texture_height = 0;
            }

            static void ensure_texture(window_state& state, const ui_surface_desc& surface)
            {
                if (state.texture && state.texture_width == surface.width && state.texture_height == surface.height &&
                    state.texture_format == surface.format)
                {
                    return;
                }

                if (state.texture)
                {
                    SDL_DestroyTexture(state.texture);
                    state.texture = nullptr;
                }

                state.texture = SDL_CreateTexture(state.renderer, get_sdl_pixel_format(surface.format), SDL_TEXTUREACCESS_STREAMING,
                                                  surface.width, surface.height);
                if (state.texture)
                {
                    // Nearest-neighbour keeps the guest frame crisp when the window is resized larger than the
                    // guest resolution (the letterbox fit would otherwise blur it with linear filtering). At the
                    // default 1:1 size this is identical to linear.
                    SDL_SetTextureScaleMode(state.texture, SDL_SCALEMODE_NEAREST);
                    state.texture_width = surface.width;
                    state.texture_height = surface.height;
                    state.texture_format = surface.format;
                }
            }

            static void update_surface_texture(window_state& state, const ui_surface_desc& surface)
            {
                state.has_surface = true;
                if (!surface.pixels || surface.width <= 0 || surface.height <= 0 || surface.stride <= 0)
                {
                    return;
                }

                ensure_texture(state, surface);
                if (!state.texture)
                {
                    return;
                }

                state.translucent = surface.layered;
                SDL_SetTextureBlendMode(state.texture, state.translucent ? SDL_BLENDMODE_BLEND_PREMULTIPLIED : SDL_BLENDMODE_NONE);

                if (!state.translucent)
                {
                    SDL_UpdateTexture(state.texture, nullptr, surface.pixels, surface.stride);
                    return;
                }

                const auto width = static_cast<size_t>(surface.width);
                const auto row_stride = static_cast<size_t>(surface.stride);
                state.blended_pixels.resize(width * static_cast<size_t>(surface.height));

                const auto* source = static_cast<const uint8_t*>(surface.pixels);
                for (size_t row = 0; row < static_cast<size_t>(surface.height); ++row)
                {
                    const auto destination = std::span{state.blended_pixels}.subspan(row * width, width);
                    memcpy(destination.data(), source + (row * row_stride), width * sizeof(uint32_t));
                    apply_layered_blend(destination, surface.premultiplied_alpha, surface.constant_alpha);
                }

                SDL_UpdateTexture(state.texture, nullptr, state.blended_pixels.data(), static_cast<int>(width * sizeof(uint32_t)));
            }

            static void render_window(window_state& state)
            {
                if (!state.renderer)
                {
                    return;
                }
                if (state.has_surface && state.texture)
                {
                    // The guest renders at a fixed resolution; fit it into the (independently sized) host window
                    // preserving aspect ratio, with black bars on the mismatched axis. Letterbox presentation also
                    // makes SDL_RenderCoordinatesFromWindow map host mouse positions back to guest pixels.
                    SDL_SetRenderLogicalPresentation(state.renderer, state.texture_width, state.texture_height,
                                                     SDL_LOGICAL_PRESENTATION_LETTERBOX);
                    SDL_SetRenderDrawColor(state.renderer, 0, 0, 0, state.translucent ? 0 : 255);
                    SDL_RenderClear(state.renderer);
                    SDL_RenderTexture(state.renderer, state.texture, nullptr, nullptr);
                    SDL_RenderPresent(state.renderer);
                    return;
                }

                SDL_SetRenderLogicalPresentation(state.renderer, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
                SDL_SetRenderDrawColor(state.renderer, 224, 224, 224, 255);
                SDL_RenderClear(state.renderer);
                SDL_RenderPresent(state.renderer);
            }

            static void present_test_pattern(window_state& state, const int width, const int height)
            {
                std::vector<uint32_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height));
                for (int y = 0; y < height; ++y)
                {
                    for (int x = 0; x < width; ++x)
                    {
                        const auto index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
                        const bool checker = ((x / 32) + (y / 32)) % 2 == 0;
                        pixels[index] = checker ? 0xFF204060u : 0xFF4060A0u;
                    }
                }

                update_surface_texture(state, ui_surface_desc{.width = width,
                                                              .height = height,
                                                              .stride = width * static_cast<int>(sizeof(uint32_t)),
                                                              .format = ui_surface_format::bgra8,
                                                              .pixels = pixels.data()});
                SDL_SetRenderLogicalPresentation(state.renderer, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
                SDL_SetRenderDrawColor(state.renderer, 0, 0, 0, 255);
                SDL_RenderClear(state.renderer);
                if (state.texture)
                {
                    SDL_RenderTexture(state.renderer, state.texture, nullptr, nullptr);
                }
                SDL_RenderPresent(state.renderer);
            }

            hwnd resolve_guest(const SDL_WindowID window_id) const
            {
                const auto it = this->guest_by_window_id_.find(window_id);
                return it == this->guest_by_window_id_.end() ? 0 : it->second;
            }

            // Map a host-window mouse position to guest client coordinates. With letterbox logical presentation,
            // SDL_RenderCoordinatesFromWindow undoes the fit-and-center transform so clicks land on the right pixel.
            uint64_t map_window_point(const hwnd guest, const float window_x, const float window_y) const
            {
                float render_x = window_x;
                float render_y = window_y;
                if (const auto* state = this->resolve_window(guest); state && state->renderer)
                {
                    SDL_RenderCoordinatesFromWindow(state->renderer, window_x, window_y, &render_x, &render_y);
                }
                return pack_point(static_cast<int>(render_x), static_cast<int>(render_y));
            }

            void set_window_active(const hwnd window, const bool active)
            {
                if (window == 0)
                {
                    return;
                }

                if (active)
                {
                    if (this->active_window_ == window)
                    {
                        return;
                    }
                    if (const auto* state = this->resolve_window(window); state && is_never_activated(state->desc))
                    {
                        return;
                    }
                    this->active_window_ = window;
                    this->post_event(window, WM_ACTIVATE, WA_ACTIVE, 0);
                }
                else
                {
                    if (this->active_window_ != window)
                    {
                        return;
                    }
                    this->active_window_ = 0;
                    this->post_event(window, WM_ACTIVATE, WA_INACTIVE, 0);
                }
            }

            // A window the user can resize takes the host size as its new client size, like a sizing border on Windows.
            // Fixed-size windows keep their size and are scaled to fit.
            void post_host_resize(const hwnd guest, const window_state& state) const
            {
                const auto flags = SDL_GetWindowFlags(state.window);
                if ((flags & SDL_WINDOW_RESIZABLE) == 0 || (flags & SDL_WINDOW_MINIMIZED) != 0)
                {
                    return;
                }

                int width{};
                int height{};
                if (!SDL_GetWindowSize(state.window, &width, &height))
                {
                    return;
                }

                const uint64_t size = (static_cast<uint64_t>(static_cast<uint16_t>(height)) << 16) | static_cast<uint16_t>(width);
                this->post_event(guest, WM_SIZE, (flags & SDL_WINDOW_MAXIMIZED) != 0 ? SIZE_MAXIMIZED : SIZE_RESTORED, size);
            }

            void post_event(const hwnd window, const uint32_t message, const uint64_t w_param, const uint64_t l_param,
                            const std::optional<std::pair<int32_t, int32_t>>& relative = std::nullopt,
                            const std::optional<std::pair<int32_t, int32_t>>& host_position = std::nullopt) const
            {
                if (this->sink_)
                {
                    this->sink_(ui_event{.window = window,
                                         .message = message,
                                         .wParam = w_param,
                                         .lParam = l_param,
                                         .relative_motion = relative,
                                         .host_position = host_position});
                }
            }

            // The host may put a window elsewhere than asked while placing or showing it (macOS keeps a titled window
            // below the menu bar) and reports that as a move. Windows would have kept the guest's position, so that
            // move is the answer to the guest's own request, not a user or window manager move to follow.
            template <typename Placement>
            static void place_host_window(SDL_Window* window, std::optional<std::pair<int, int>>& placed_position,
                                          const Placement& placement)
            {
                const auto before = host_window_position(window);
                placement();
                if (const auto after = host_window_position(window); after != before)
                {
                    placed_position = after;
                }
            }

            static std::pair<int, int> host_window_position(SDL_Window* window)
            {
                std::pair<int, int> position{};
                SDL_GetWindowPosition(window, &position.first, &position.second);
                return position;
            }

            bool consume_own_placement(const hwnd window, const int x, const int y)
            {
                auto* state = this->resolve_window(window);
                if (!state || !state->placed_position)
                {
                    return false;
                }
                if (*state->placed_position == std::pair{x, y})
                {
                    state->placed_position.reset();
                    return true;
                }
                return host_window_position(state->window) == *state->placed_position;
            }

            // The user moved the host window, so the frame origin this backend converts screen coordinates against has
            // to follow, without calling SDL_SetWindowPosition again. A screen-space cursor clip is re-applied so it
            // stays where it is on screen instead of travelling with the window.
            void track_host_window_move(const hwnd window, const int32_t x, const int32_t y)
            {
                auto* state = this->resolve_window(window);
                if (!state)
                {
                    return;
                }

                move_window_origin(state->desc.rect, x, y);
                this->apply_cursor_capture();
            }

            // SDL exposes only the drawable client area, while emulated screen coordinates include the guest frame.
            static std::pair<float, float> screen_to_window_point(const window_state& state, const int32_t screen_x, const int32_t screen_y)
            {
                auto [window_x, window_y] = screen_point_in_window(state.desc, screen_x, screen_y);
                // The frame is letterboxed into the window, so guest pixels are not at the same position in
                // the host window; map through the same transform map_window_point inverts.
                if (state.renderer)
                {
                    SDL_RenderCoordinatesToWindow(state.renderer, window_x, window_y, &window_x, &window_y);
                }
                return {window_x, window_y};
            }

            // In relative mode the host cursor stays put and SDL reports sub-pixel motion; carry the fractions over so
            // slow movement is not lost.
            std::optional<std::pair<int32_t, int32_t>> relative_motion(const SDL_WindowID window_id, const float dx, const float dy)
            {
                auto* window = SDL_GetWindowFromID(window_id);
                if (!window || !SDL_GetWindowRelativeMouseMode(window))
                {
                    this->relative_remainder_ = {};
                    return std::nullopt;
                }

                this->relative_remainder_.first += dx;
                this->relative_remainder_.second += dy;
                const auto x = static_cast<int32_t>(this->relative_remainder_.first);
                const auto y = static_cast<int32_t>(this->relative_remainder_.second);
                this->relative_remainder_.first -= static_cast<float>(x);
                this->relative_remainder_.second -= static_cast<float>(y);
                return std::pair{x, y};
            }

            event_sink sink_{};
            std::function<void()> snapshot_request_sink_{};
            bool snapshot_key_held_{};
            bool initialized_{};
            bool vulkan_library_loaded_{};
            hwnd active_window_{};
            uint16_t mouse_button_state_{};
            std::pair<float, float> relative_remainder_{};

            struct cursor_capture
            {
                hwnd window{};
                std::optional<ui_rect> screen_rect{};
                bool relative{};
            };

            cursor_capture cursor_capture_{};
            SDL_WindowID captured_window_id_{};

            void apply_cursor_capture()
            {
                auto* state = this->resolve_window(this->get_top_level_ancestor(this->cursor_capture_.window));
                const bool captured = this->cursor_capture_.screen_rect.has_value() || this->cursor_capture_.relative;
                auto* target = (state && state->window && captured) ? state->window : nullptr;

                if (auto* previous = SDL_GetWindowFromID(this->captured_window_id_); previous && previous != target)
                {
                    SDL_SetWindowMouseRect(previous, nullptr);
                    SDL_SetWindowRelativeMouseMode(previous, false);
                }

                this->captured_window_id_ = target ? SDL_GetWindowID(target) : 0;
                if (!target)
                {
                    return;
                }

                if (!this->cursor_capture_.screen_rect)
                {
                    SDL_SetWindowMouseRect(target, nullptr);
                    SDL_SetWindowRelativeMouseMode(target, true);
                    return;
                }

                const auto& clip = *this->cursor_capture_.screen_rect;
                const auto [left, top] = screen_to_window_point(*state, clip.left, clip.top);
                const auto [right, bottom] = screen_to_window_point(*state, clip.right, clip.bottom);
                const SDL_Rect rect{
                    .x = static_cast<int>(left),
                    .y = static_cast<int>(top),
                    .w = std::max(1, static_cast<int>(right - left)),
                    .h = std::max(1, static_cast<int>(bottom - top)),
                };
                SDL_SetWindowMouseRect(target, &rect);
                SDL_SetWindowRelativeMouseMode(target, this->cursor_capture_.relative);
            }

            std::map<SDL_SystemCursor, std::unique_ptr<SDL_Cursor, cursor_deleter>> system_cursors_{};
            std::atomic<uint64_t> cursor_generation_{};
            std::atomic<uint64_t> presentation_generation_{};
            std::array<bool, SDL_SCANCODE_COUNT> key_down_{};
            std::array<std::chrono::steady_clock::time_point, SDL_SCANCODE_COUNT> key_down_since_{};
            std::vector<pending_key_release> pending_key_releases_{};
            std::unordered_map<hwnd, window_state> windows_{};
            std::unordered_map<SDL_WindowID, hwnd> guest_by_window_id_{};

            std::mutex command_mutex_{};
            std::vector<std::function<void()>> commands_{};
            std::thread::id ui_thread_id_{};
            bool ui_thread_known_{false};
        };
    }

    std::unique_ptr<ui_backend> create_sdl_ui_backend()
    {
        return std::make_unique<sdl_ui_backend>();
    }
}
