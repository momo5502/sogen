#pragma once
#include "section_view_manager.hpp"
#include "display_modes.hpp"
#include "arch/windows_abi.hpp"

#include "emulator_utils.hpp"
#include "handles.hpp"
#include "registry/registry_manager.hpp"

#include "module/module_manager.hpp"
#include <utils/nt_handle.hpp>
#include <utils/shared_host_buffer.hpp>
#include <process_manager.hpp>

#include <arch_emulator.hpp>
#include <platform/ui_backend.hpp>

#include "io_device.hpp"
#include "kusd_mmio.hpp"
#include "windows_objects.hpp"
#include "emulator_thread.hpp"
#include "port.hpp"
#include "user_handle_table.hpp"
#include "wnf_state.hpp"
#include "clipboard.hpp"
#include "system_parameters.hpp"

#include "apiset/apiset.hpp"

#include <array>

namespace sogen
{

    struct fake_environment_config;

#define PEB_SEGMENT_SIZE        (20 << 20) // 20 MB
#define GS_SEGMENT_SIZE         (1 << 20)  // 1 MB

#define STACK_SIZE              0x40000ULL // 256KB

#define GDT_LIMIT               0x1000
#define GDT_ENTRY_SIZE          0x8

// TODO: Get rid of that
#define WOW64_NATIVE_STACK_SIZE 0x40000ULL
#define WOW64_32BIT_STACK_SIZE  (1 << 20)

    struct emulator_settings;
    struct application_settings;
    class windows_version_manager;

    using knowndlls_map = std::map<std::u16string, section>;

    struct file_lock_range
    {
        uint64_t offset{};
        uint64_t length{};
        ULONG key{};
        bool exclusive{};
        object_reference owner{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->offset);
            buffer.write(this->length);
            buffer.write(this->key);
            buffer.write(this->exclusive);
            buffer.write(this->owner);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->offset);
            buffer.read(this->length);
            buffer.read(this->key);
            buffer.read(this->exclusive);
            buffer.read(this->owner);
        }
    };

    struct file_lock_ranges
    {
        std::vector<file_lock_range> locks{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write_vector(this->locks);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read_vector(this->locks);
        }
    };

    struct gdi_bitmap_surface
    {
        uint32_t width{};
        uint32_t height{};
        std::vector<uint32_t> pixels{};

        emulator_pointer guest_bits{};
        uint32_t guest_stride{};
        uint32_t guest_bpp{32};
        bool guest_top_down{};
        bool guest_owns_memory{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->width);
            buffer.write(this->height);
            buffer.write_vector(this->pixels);
            buffer.write(this->guest_bits);
            buffer.write(this->guest_stride);
            buffer.write(this->guest_bpp);
            buffer.write(this->guest_top_down);
            buffer.write(this->guest_owns_memory);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->width);
            buffer.read(this->height);
            buffer.read_vector(this->pixels);
            buffer.read(this->guest_bits);
            buffer.read(this->guest_stride);
            buffer.read(this->guest_bpp);
            buffer.read(this->guest_top_down);
            buffer.read(this->guest_owns_memory);
        }
    };

    // Every path that presents a window surface goes through this, so none of them can drop the layered-window
    // alpha and have the compositor show a layered window opaque.
    inline ui_surface_desc make_window_surface_desc(const gdi_bitmap_surface& surface, const window* win)
    {
        return ui_surface_desc{
            .width = static_cast<int>(surface.width),
            .height = static_cast<int>(surface.height),
            .stride = static_cast<int>(surface.width * sizeof(uint32_t)),
            .format = ui_surface_format::bgra8,
            .pixels = surface.pixels.data(),
            .layered = win && win->layered_blend,
            .premultiplied_alpha = win && win->layered_premultiplied_alpha,
            .constant_alpha = win ? win->layered_constant_alpha : uint8_t{255},
        };
    }

    // A DC that was never reset starts as an empty rectangle at the origin that every accumulation extends; DCB_RESET
    // empties it, and the next accumulation then takes the new rectangle as it is.
    struct gdi_dc_bounds
    {
        int32_t left{};
        int32_t top{};
        int32_t right{};
        int32_t bottom{};
        bool emptied{};
        bool enabled{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->left);
            buffer.write(this->top);
            buffer.write(this->right);
            buffer.write(this->bottom);
            buffer.write(this->emptied);
            buffer.write(this->enabled);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->left);
            buffer.read(this->top);
            buffer.read(this->right);
            buffer.read(this->bottom);
            buffer.read(this->emptied);
            buffer.read(this->enabled);
        }
    };

    struct gdi_dc_state
    {
        uint32_t selected_bitmap{};
        hwnd target_window{};
        int32_t current_x{};
        int32_t current_y{};
        bool is_memory_dc{};
        // Retrieved with GetDC and friends, which hand out the desktop window's DC for no window.
        bool is_window_dc{};
        gdi_dc_bounds application_bounds{};
        gdi_dc_bounds window_manager_bounds{};

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write(this->selected_bitmap);
            buffer.write(this->target_window);
            buffer.write(this->current_x);
            buffer.write(this->current_y);
            buffer.write(this->is_memory_dc);
            buffer.write(this->is_window_dc);
            this->application_bounds.serialize(buffer);
            this->window_manager_bounds.serialize(buffer);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read(this->selected_bitmap);
            buffer.read(this->target_window);
            buffer.read(this->current_x);
            buffer.read(this->current_y);
            buffer.read(this->is_memory_dc);
            buffer.read(this->is_window_dc);
            this->application_bounds.deserialize(buffer);
            this->window_manager_bounds.deserialize(buffer);
        }
    };

    struct process_context
    {
        struct callbacks
        {
            utils::optional_function<void(handle h, emulator_thread& thr)> on_thread_create{};
            utils::optional_function<void(handle h, emulator_thread& thr)> on_thread_terminated{};
            utils::optional_function<void(emulator_thread& current_thread, emulator_thread& new_thread)> on_thread_switch{};
            utils::optional_function<void(emulator_thread& current_thread)> on_thread_set_name{};
        };

        struct atom_entry
        {
            std::u16string name{};
            uint32_t ref_count = 0;

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->name);
                buffer.write(this->ref_count);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->name);
                buffer.read(this->ref_count);
            }
        };

        struct class_entry
        {
            emulator_pointer guest_obj_addr{};
            EMU_WNDCLASSEX wnd_class{};
            CLSMENUNAME<EmulatorTraits<Emu64>> menu_name{};
            bool ansi_proc{};
            uint16_t atom{};
            std::u16string name{};
            bool synthesised{};

            class_entry() = default;

            class_entry(const emulator_pointer guest_obj, const EMU_WNDCLASSEX& wnd_class,
                        const CLSMENUNAME<EmulatorTraits<Emu64>>& menu_name, const uint16_t atom, std::u16string name,
                        const bool ansi_proc = false)
                : guest_obj_addr(guest_obj),
                  wnd_class(wnd_class),
                  menu_name(menu_name),
                  ansi_proc(ansi_proc),
                  atom(atom),
                  name(std::move(name))
            {
            }

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->guest_obj_addr);
                buffer.write(this->wnd_class);
                buffer.write(this->menu_name);
                buffer.write(this->ansi_proc);
                buffer.write(this->atom);
                buffer.write(this->name);
                buffer.write(this->synthesised);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->guest_obj_addr);
                buffer.read(this->wnd_class);
                buffer.read(this->menu_name);
                buffer.read(this->ansi_proc);
                buffer.read(this->atom);
                buffer.read(this->name);
                buffer.read(this->synthesised);
            }
        };

        struct dxgk_state
        {
            struct surface_layout
            {
                uint32_t width{};
                uint32_t height{};
                uint32_t pitch{};
            };

            struct dxgk_allocation
            {
                uint32_t resource_handle{};
                uint64_t backing_memory{};
                uint64_t backing_size{};
                surface_layout surface{};

                void serialize(utils::buffer_serializer& buffer) const
                {
                    buffer.write(this->resource_handle);
                    buffer.write(this->backing_memory);
                    buffer.write(this->backing_size);
                    buffer.write(this->surface.width);
                    buffer.write(this->surface.height);
                    buffer.write(this->surface.pitch);
                }

                void deserialize(utils::buffer_deserializer& buffer)
                {
                    buffer.read(this->resource_handle);
                    buffer.read(this->backing_memory);
                    buffer.read(this->backing_size);
                    buffer.read(this->surface.width);
                    buffer.read(this->surface.height);
                    buffer.read(this->surface.pitch);
                }
            };

            struct dxgk_buffer
            {
                uint64_t address{};
                uint32_t size{};

                void serialize(utils::buffer_serializer& buffer) const
                {
                    buffer.write(this->address);
                    buffer.write(this->size);
                }

                void deserialize(utils::buffer_deserializer& buffer)
                {
                    buffer.read(this->address);
                    buffer.read(this->size);
                }
            };

            uint32_t next_resource_handle{0x8000};
            uint32_t next_allocation_handle{0x9000};
            bool properties_set{};
            std::map<uint32_t, dxgk_allocation> allocations{};

            dxgk_buffer command_buffer{};
            dxgk_buffer allocation_list{};
            dxgk_buffer patch_location_list{};
            dxgk_buffer paging_fence_value{};
            dxgk_buffer monitored_fence_value{};

            static void reserve_buffer(memory_manager& memory, dxgk_buffer& buffer, const uint32_t size)
            {
                if (buffer.address != 0 && buffer.size >= size)
                {
                    return;
                }

                if (buffer.address != 0)
                {
                    memory.release_memory(buffer.address, 0);
                }

                const auto aligned_size = static_cast<uint32_t>(page_align_up(size));

                buffer.address = memory.allocate_memory(aligned_size, memory_permission::read_write);
                buffer.size = aligned_size;

                const std::vector<uint8_t> zeros(aligned_size, 0);
                memory.write_memory(buffer.address, zeros.data(), zeros.size());
            }

            uint32_t create_resource()
            {
                return ++this->next_resource_handle;
            }

            uint32_t create_allocation(memory_manager& memory, const uint32_t resource_handle, uint64_t backing_size,
                                       const surface_layout surface)
            {
                if (backing_size == 0)
                {
                    backing_size = 0x1000; // fallback size
                }

                const auto aligned_size = static_cast<uint64_t>(page_align_up(backing_size));
                const auto backing_memory = memory.allocate_memory(static_cast<size_t>(aligned_size), memory_permission::read_write);

                const uint32_t handle = ++this->next_allocation_handle;

                this->allocations[handle] = {
                    .resource_handle = resource_handle,
                    .backing_memory = backing_memory,
                    .backing_size = aligned_size,
                    .surface = surface,
                };

                return handle;
            }

            const dxgk_allocation* get_allocation(const uint32_t handle) const
            {
                const auto it = this->allocations.find(handle);
                if (it == this->allocations.end())
                {
                    return nullptr;
                }

                return &it->second;
            }

            bool destroy_allocation(memory_manager& memory, const uint32_t handle)
            {
                const auto it = this->allocations.find(handle);
                if (it == this->allocations.end())
                {
                    return false;
                }

                if (it->second.backing_memory != 0)
                {
                    memory.release_memory(it->second.backing_memory, 0);
                }

                this->allocations.erase(it);
                return true;
            }

            size_t destroy_resource_allocations(memory_manager& memory, const uint32_t resource_handle)
            {
                size_t destroy_count = 0;

                for (auto it = this->allocations.begin(); it != this->allocations.end();)
                {
                    if (it->second.resource_handle != resource_handle)
                    {
                        ++it;
                        continue;
                    }

                    if (it->second.backing_memory != 0)
                    {
                        memory.release_memory(it->second.backing_memory, 0);
                    }

                    it = this->allocations.erase(it);
                    ++destroy_count;
                }

                return destroy_count;
            }

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->next_resource_handle);
                buffer.write(this->next_allocation_handle);
                buffer.write(this->properties_set);
                buffer.write_map(this->allocations);
                buffer.write(this->command_buffer);
                buffer.write(this->allocation_list);
                buffer.write(this->patch_location_list);
                buffer.write(this->paging_fence_value);
                buffer.write(this->monitored_fence_value);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->next_resource_handle);
                buffer.read(this->next_allocation_handle);
                buffer.read(this->properties_set);
                buffer.read_map(this->allocations);
                buffer.read(this->command_buffer);
                buffer.read(this->allocation_list);
                buffer.read(this->patch_location_list);
                buffer.read(this->paging_fence_value);
                buffer.read(this->monitored_fence_value);
            }
        };

        process_context(memory_interface& emu, memory_manager& memory, utils::clock& clock, callbacks& cb, const bool intercept_kusd,
                        const windows_guest_architecture architecture = windows_guest_architecture::x86_64,
                        std::function<std::optional<native_tsc>()> read_tsc = {}, process_manager* manager = nullptr)
            : callbacks_(&cb),
              process_manager_(manager),
              base_allocator(emu),
              peb64(emu),
              process_params64(emu),
              kusd(memory, clock, intercept_kusd, std::move(read_tsc)),
              user_handles(memory)
        {
            (void)windows_abi_for(architecture);
            this->native_architecture = architecture;
            emulator_process current_process{};
            current_process.id = process_id;
            [[maybe_unused]] const auto process_handle = this->processes.store(std::move(current_process));
            assert(process_handle == GUEST_PROCESS_HANDLE);
        }

        void setup(windows_emulator& win_emu, const application_settings& app_settings, const mapped_module& executable,
                   const mapped_module& ntdll, const apiset::container& apiset_container, const mapped_module* ntdll32 = nullptr);

        // A class's extra bytes follow its 0x58-byte tagCLS (win32kfull's InternalRegisterClassEx allocates 0x58 + cbClsExtra),
        // where user32's GetClassLongPtr reads positive indexes and xxxSetClassLongPtr writes them.
        static constexpr uint64_t user_class_extra_offset = 0x58;
        static emulator_pointer allocate_user_class(memory_manager& memory, std::u16string_view class_name, uint32_t class_extra = 0);

        handle create_thread(memory_manager& memory, uint64_t start_address, uint64_t argument, uint64_t stack_size, uint32_t create_flags,
                             bool initial_thread = false, uint64_t stack_commit_size = 0);
        void terminate_thread(windows_emulator& win_emu, emulator_thread& thread, NTSTATUS thread_exit_status);
        bool reply_to_sent_message(sent_window_message& message, uint64_t result);

        // PsImpersonateClient keeps the token object itself, so the thread keeps the privileges of the token it was
        // given and the guest closing that handle does not end the impersonation. A token identity is not an object
        // and is kept as it is.
        void impersonate_token(emulator_thread& thread, handle token);
        // What another process needs to recreate the token: its identity and, for an opened token, its own privileges.
        process_token export_token(handle token) const;

        std::optional<uint16_t> find_atom(std::u16string_view name);
        uint16_t add_or_find_atom(std::u16string name);
        bool delete_atom(const std::u16string& name);
        bool delete_atom(uint16_t atom_id);
        std::optional<std::u16string> get_atom_name(uint16_t atom_id) const;

        template <typename T>
        void build_knowndlls_section_table(registry_manager& registry, const file_system& file_system, const apiset_map& apiset,
                                           const windows_path& system_root, bool is_32bit);

        std::optional<section> get_knowndll_section_by_name(const std::u16string& name, bool is_32bit) const;
        void add_knowndll_section(const std::u16string& name, const section& section, bool is_32bit);
        bool has_knowndll_section(const std::u16string& name, bool is_32bit) const;

        void serialize(utils::buffer_serializer& buffer, const emulator_thread* active_thread) const;
        void deserialize(utils::buffer_deserializer& buffer, emulator_thread*& active_thread);
        void prepare_for_state_restore(windows_emulator& win_emu);
        void restore_after_state_restore(windows_emulator& win_emu);
        void restore_windows_after_state_restore(windows_emulator& win_emu);
        // Deadlines the guest gave as absolute system times move earlier by the system time that went on while steady
        // time did not.
        void move_absolute_deadlines(std::chrono::steady_clock::duration system_time_ahead);

        generic_handle_store* get_handle_store(handle handle);
        generic_handle_store* get_handle_store(handle_types::type type);
        // Identifies the object a handle names without keeping it alive.
        object_reference reference_of(handle handle);
        // Retains an object without handing out a handle value. Pseudo handles, which cannot close, stay values.
        std::optional<object_reference> retain_object(handle handle);
        std::optional<object_reference> retain_object(const object_reference& reference);
        void release_object(object_reference& reference);
        ref_counted_object* get_object(const object_reference& reference);

        template <typename T>
        T* get_object_as(const object_reference& reference)
        {
            return dynamic_cast<T*>(this->get_object(reference));
        }

        size_t handle_count() const;
        emulator_thread* find_thread_by_id(uint32_t thread_id);
        const emulator_thread* find_thread_by_id(uint32_t thread_id) const;
        bool is_window_effectively_visible(hwnd window) const;

        // Whether the window draws into a surface of its own rather than its parent's. SetParent keeps WS_CHILD, so a child
        // moved under the desktop window, like a combo box's drop-down list, becomes a top-level window that keeps the style.
        bool is_surface_root(const window& win) const;

        // Where the window's top-left corner is on the screen: a child's x and y are relative to its parent's client area.
        POINT window_screen_origin(const window& win) const;

        // Updates the guest's screen rectangles of the window and everything inside it, which move along with it.
        void sync_guest_window_rects(window& win);
        bool is_current_process_handle(handle handle) const;
        bool is_current_thread_handle(handle handle, const emulator_thread* active_thread) const;
        bool is_object_pseudo_handle(handle handle) const;
        handle resolve_object_pseudo_handle(handle handle, const emulator_thread* active_thread);

        size_t get_live_thread_count() const;
        // CPU cycles are not modeled; executed instructions are the closest measure.
        uint64_t get_accumulated_cycles() const;
        // The clock interval in 100 ns units, which NtQueryTimerResolution reports: a request can only make it finer than the
        // system's resolution without one, never coarser.
        ULONG current_timer_resolution() const;
        void commit_thread_stacks_in_full() const;

        // WOW64 support flag - set during process setup based on executable architecture
        bool is_wow64_process{false};

        // Each vCPU gets its own GDT page. Most descriptors are identical, but the WOW64 FS descriptor
        // (selector 0x53) holds a per-thread 32-bit TEB base that the guest reloads on every 64<->32
        // transition, so a shared GDT would let a WOW64 thread on one vCPU read another vCPU's TEB base.
        uint64_t gdt_base{};

        windows_guest_architecture native_architecture{windows_guest_architecture::x86_64};

        const windows_arch_abi& abi() const
        {
            return windows_abi_for(this->native_architecture);
        }

        uint32_t hard_error_mode{0};

        callbacks* callbacks_{};
        process_manager* process_manager_{};

        std::vector<uint8_t> sid{};

        uint64_t shared_section_address{0};
        uint64_t shared_section_size{0};
        uint64_t dbwin_buffer{0};
        uint64_t dbwin_buffer_size{0};
        std::map<uint64_t, uint32_t> orphaned_section_backings{};
        section_view_manager section_views{};

        std::optional<NTSTATUS> exit_status{};

        emulator_allocator base_allocator;

        emulator_object<PEB64> peb64;
        emulator_object<RTL_USER_PROCESS_PARAMETERS64> process_params64;
        kusd_mmio kusd;

        uint64_t ntdll_image_base{};
        uint64_t ldr_initialize_thunk{};
        uint64_t rtl_user_thread_start{};
        uint64_t ki_user_apc_dispatcher{};
        uint64_t ki_user_exception_dispatcher{};
        uint64_t ki_user_callback_dispatcher{};
        uint64_t instrumentation_callback{};
        uint64_t zw_callback_return{};
        uint64_t dispatch_client_message{};
        uint32_t gdi_default_dc_handle{};
        uint32_t gdi_memory_dc_default_bitmap_handle{};
        uint32_t gdi_objects_peak{};
        uint32_t user_objects_peak{};
        std::map<uint32_t, gdi_dc_state> gdi_dc_states{};
        // Per-DC stack of states pushed by NtGdiSaveDC and popped by NtGdiRestoreDC.
        std::map<uint32_t, std::vector<gdi_dc_state>> gdi_dc_save_states{};
        std::map<uint32_t, gdi_bitmap_surface> gdi_bitmap_surfaces{};
        std::map<uint32_t, EMU_LOGFONTW> gdi_fonts{};
        std::map<uint32_t, std::vector<RECT>> gdi_regions{};
        std::map<uint32_t, std::vector<EMU_PALETTEENTRY>> gdi_palettes{};
        // Persistent per-top-level-window paint surface; child controls composite into it at their offset.
        std::map<uint32_t, gdi_bitmap_surface> gdi_window_surfaces{};
        dxgk_state dxgk{};
        std::optional<handle> etw_notification_event{};
        hwnd mouse_capture_window{};
        hwnd update_locked_window{};
        uint32_t update_lock_thread_id{};
        std::optional<ULONG> timer_resolution_request{};
        // The window that currently holds keyboard focus / is the foreground window, and the last known
        // cursor position in screen coordinates. Games poll these via GetForegroundWindow/GetActiveWindow
        // and GetCursorPos to drive menu cursors and gate their input loop on the window being active.
        hwnd foreground_window{};
        // W32PF_ALLOWFOREGROUNDACTIVATE: a process started from the foreground may bring the first window it activates
        // to the foreground.
        bool foreground_activation_allowed{true};
        int32_t cursor_x{};
        int32_t cursor_y{};
        hcursor current_cursor{};
        int32_t cursor_show_count{};
        // Whether the current cursor has a visible shape. SetCursor(NULL) clears it to hide the pointer
        // without touching the show count (some games hide the cursor that way). Defaults to true since a
        // window without an explicit SetCursor still shows its class cursor. The host pointer is shown only
        // when cursor_show_count >= 0 and this is set.
        bool cursor_shape_visible{true};
        std::optional<RECT> cursor_clip{};
        // Per-virtual-key pressed state (0x80 = down), updated from key/mouse-button events and reported by
        // GetKeyState; games poll this for in-game input (movement, etc.) rather than window messages.
        std::array<uint8_t, 256> key_state{};
        // Per-virtual-key transition state for GetAsyncKeyState's low bit. A value of 1 means the key or
        // mouse button was pressed since the last GetAsyncKeyState query for that virtual key.
        std::array<uint8_t, 256> async_key_state{};

        struct raw_input_registration
        {
            uint16_t usage_page{};
            uint16_t usage{};
            uint32_t flags{};
            // 0 follows the keyboard focus, which is resolved at delivery time so that a registration made before any
            // window is in the foreground still works.
            hwnd target{};
        };

        // The devices registered for raw input, in the order of usage page and usage that NtUserGetRegisteredRawInputDevices
        // reports them in. A registered mouse or keyboard has its input also arrive as WM_INPUT, which games read for
        // mouse-look and key presses.
        std::vector<raw_input_registration> raw_input_registrations{};

        const raw_input_registration* find_raw_input_registration(uint16_t usage_page, uint16_t usage) const;
        const raw_input_registration* raw_mouse_registration() const;
        const raw_input_registration* raw_keyboard_registration() const;

        // Keyboard and mouse input held back until every low-level hook it is due for has seen it, in arrival order.
        struct low_level_input
        {
            uint64_t id{};
            ui_event event{};
            int32_t screen_x{};
            int32_t screen_y{};
            DWORD time{};
            std::vector<uint64_t> hooks{};
            utils::clock::steady_time_point waiting_since{};
            bool in_progress{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->id);
                buffer.write(this->event.window);
                buffer.write(this->event.message);
                buffer.write(this->event.wParam);
                buffer.write(this->event.lParam);
                buffer.write(this->event.relative_motion.has_value());
                if (this->event.relative_motion)
                {
                    buffer.write(this->event.relative_motion->first);
                    buffer.write(this->event.relative_motion->second);
                }
                buffer.write(this->event.cursor_target.has_value());
                if (this->event.cursor_target)
                {
                    buffer.write(this->event.cursor_target->first);
                    buffer.write(this->event.cursor_target->second);
                }
                buffer.write(this->event.injected);
                buffer.write(this->event.extra_info);
                buffer.write(this->event.injected_character);
                buffer.write(this->screen_x);
                buffer.write(this->screen_y);
                buffer.write(this->time);
                buffer.write_vector(this->hooks);
                buffer.write(this->waiting_since.time_since_epoch().count());
                buffer.write(this->in_progress);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->id);
                buffer.read(this->event.window);
                buffer.read(this->event.message);
                buffer.read(this->event.wParam);
                buffer.read(this->event.lParam);
                bool has_relative_motion{};
                buffer.read(has_relative_motion);
                if (has_relative_motion)
                {
                    std::pair<int32_t, int32_t> relative_motion{};
                    buffer.read(relative_motion.first);
                    buffer.read(relative_motion.second);
                    this->event.relative_motion = relative_motion;
                }
                else
                {
                    this->event.relative_motion.reset();
                }
                bool has_cursor_target{};
                buffer.read(has_cursor_target);
                if (has_cursor_target)
                {
                    std::pair<int32_t, int32_t> cursor_target{};
                    buffer.read(cursor_target.first);
                    buffer.read(cursor_target.second);
                    this->event.cursor_target = cursor_target;
                }
                else
                {
                    this->event.cursor_target.reset();
                }
                buffer.read(this->event.injected);
                buffer.read(this->event.extra_info);
                buffer.read(this->event.injected_character);
                buffer.read(this->screen_x);
                buffer.read(this->screen_y);
                buffer.read(this->time);
                buffer.read_vector(this->hooks);
                utils::clock::steady_duration::rep waiting_since_ticks{};
                buffer.read(waiting_since_ticks);
                this->waiting_since = utils::clock::steady_time_point{utils::clock::steady_duration{waiting_since_ticks}};
                buffer.read(this->in_progress);
            }
        };

        std::vector<low_level_input> pending_low_level_input{};
        uint64_t next_low_level_input_id{1};
        uint32_t next_hook_uniqueness{1};
        // The host sends the character of a key as its own event, so it has to be dropped with a swallowed key press.
        bool drop_low_level_characters{};

        uint32_t next_raw_input_token{1};

        // For WOW64 processes
        std::optional<emulator_object<PEB32>> peb32;
        std::optional<emulator_object<RTL_USER_PROCESS_PARAMETERS32>> process_params32;
        std::optional<uint64_t> rtl_user_thread_start32{};

        user_handle_table user_handles;
        handle default_monitor_handle{};
        handle default_desktop_window_handle{};

        uint32_t display_width{default_display_mode.width};
        uint32_t display_height{default_display_mode.height};
        uint32_t registry_display_width{default_display_mode.width};
        uint32_t registry_display_height{default_display_mode.height};

        void set_display_mode(windows_emulator& win_emu, uint32_t width, uint32_t height);
        void set_mouse_capture(hwnd window);
        void release_mouse_capture(hwnd window);
        void release_update_lock(hwnd window);
        void release_update_lock_of_thread(uint32_t locking_thread_id);
        // The storage a pagefile section's views alias, created on first use. 0 when the section's views share one guest
        // backing instead, because they cannot alias host memory or the section only reserves.
        uint64_t section_view_storage(section& section_entry, bool can_alias_host_memory, bool shareable);
        ACCESS_MASK section_access(handle section_handle) const;
        std::optional<process_shared_object> share_section(handle section_handle, bool can_alias_host_memory);
        // Describes a pagefile section, event or mutant so another process can open the same object. Fails for objects that
        // cannot be shared, such as file-backed sections or sections whose views share one guest backing.
        std::optional<process_shared_object> share_object(handle object_handle, bool can_alias_host_memory);
        // Mutants other processes hold handles to stay owned after this process ends unless they are abandoned, as Windows
        // does when the owning thread exits.
        void abandon_shared_mutants();
        void post_job_notification(job_object& job, uint32_t message, uint32_t member_process_id);
        // Posts the exit notifications of jobs associated with the completion port, whose member processes run elsewhere.
        void post_exited_job_processes(windows_emulator& win_emu, const object_reference& io_completion);
        void mark_exited(windows_emulator& win_emu, NTSTATUS status);
        std::optional<handle> install_shared_object(const process_shared_object& shared, std::optional<handle> at = std::nullopt);
        // A job that kills its processes on close does so when its last handle is closed, which includes the owning
        // process exiting.
        static void terminate_job_processes(windows_emulator& win_emu, const job_object& job);
        void terminate_kill_on_close_jobs(windows_emulator& win_emu) const;
        // Like win32k's ApplyKeyStateToQueue, after key_state changes: advances the key-state generation, so user32's
        // GetKeyState stops answering keys below 0x20 from a thread's CLIENTINFO cache until NtUserGetKeyState
        // refreshes it.
        void key_state_changed() const;

        // process_context::handle_count() adds up these kernel object stores by hand: a store added here has to be added there too.
        handle_store<handle_types::event, event> events{};
        handle_store<handle_types::file, file> files{};
        utils::insensitive_u16string_map<file_lock_ranges> file_locks{};
        handle_store<handle_types::section, section> sections{};
        handle_store<handle_types::device, io_device_container> devices{};

        struct working_device
        {
            object_reference reference{};
            ref_counted_object* object{};
            uint64_t generation{};
        };

        std::vector<working_device>& working_devices();
        std::vector<working_device> working_device_list{};
        uint64_t working_device_list_generation{};
        size_t working_device_list_size{};
        handle console_handle{};
        handle_store<handle_types::semaphore, semaphore> semaphores{};
        handle_store<handle_types::io_completion, io_completion> io_completions{};
        handle_store<handle_types::wait_completion_packet, wait_completion_packet> wait_completion_packets{};
        handle_store<handle_types::worker_factory, worker_factory> worker_factories{};
        handle_store<handle_types::job, job_object> jobs{};
        handle_store<handle_types::thread_state_change, thread_state_change> thread_state_changes{};
        handle_store<handle_types::port, port_container> ports{};
        handle_store<handle_types::mutant, mutant> mutants{};
        handle_store<handle_types::private_namespace, private_namespace> private_namespaces{};
        object_reference default_desktop{};
        handle_store<handle_types::desktop, desktop> desktops{};
        handle_store<handle_types::token, token_object> tokens{};
        std::vector<token_privilege> token_privileges{};
        handle_store<handle_types::window_station, window_station> window_stations{};
        // WinSta0, the interactive window station every process starts in, is the fixed handle 1.
        uint64_t process_window_station{1};
        user_handle_store<handle_types::window, window> windows{user_handles};
        user_handle_store<handle_types::type::menu, menu> menus{user_handles};
        handle_store<handle_types::timer, timer> timers{};
        user_handle_store<handle_types::accelerator_table, accelerator_table> accelerator_tables{user_handles};
        user_handle_store<handle_types::cursor, cursor_icon> cursor_icons{user_handles};
        handle_store<handle_types::deferred_window_positions, deferred_window_positions> deferred_window_position_batches{};
        handle_store<handle_types::registry, registry_key> registry_keys{};
        handle_store<handle_types::process, emulator_process> processes{};
        handle_store<handle_types::managed_thread, managed_process_thread> managed_threads{};
        handle_store<handle_types::debug_object, debug_object> debug_objects{};
        std::map<uint32_t, handle> thread_handles_by_id{};
        handle initial_thread_handle{};
        std::map<uint16_t, atom_entry> atoms{};
        clipboard_state clipboard{};
        accessibility_settings accessibility{};
        utils::insensitive_u16string_map<class_entry> classes{};

        apiset_map apiset;
        knowndlls_map knowndlls32_sections;
        knowndlls_map knowndlls64_sections;

        std::vector<std::byte> default_register_set{};

        // Process and thread ids share Windows' 4-aligned client ID space.
        uint32_t process_id{default_guest_process_id};
        uint32_t parent_process_id{};
        uint32_t initial_thread_id{8};
        uint32_t spawned_thread_count{0};
        handle_store<handle_types::thread, emulator_thread> threads{};
        // Terminated threads that may still be in threads, the only ones the scheduler can delete.
        size_t terminated_thread_count{0};
        // Every instruction a thread of this process runs, counted as it runs: PsQueryTotalCycleTimeProcess answers
        // from a process total that keeps its exited threads, and a thread is removed by several paths.
        uint64_t accumulated_thread_cycles{0};

        // Handles delivered with the most recent ALPC reply message (NtAlpcSendWaitReceivePort). rpcrt4's
        // system-handle import retrieves them via NtAlpcQueryInformationMessage(AlpcMessageHandleInformation)
        // rather than reading the handle attribute directly. Transient (valid only until the next reply).
        std::vector<alpc_reply_handle> pending_alpc_message_handles{};
        std::map<uint64_t, std::vector<std::array<uint64_t, 2>>> pending_alpc_reply_views{};

        // Guest events WASAPI EVENTCALLBACK clients registered via SetEventHandle, keyed by the stream whose endpoint
        // port received them. The audio service hands each to its stream when the stream starts.
        std::map<uint32_t, uint64_t> audio_render_events_by_stream{};

        // Events registered through an unnamed endpoint port, keyed by the registering thread instead, which also
        // starts the stream. An entry whose stream is never started stays until that thread registers again.
        std::map<uint32_t, uint64_t> pending_audio_render_events{};

        // Audio streams are numbered per process, so an endpoint port name identifies one stream across every
        // audio-service connection.
        uint32_t next_audio_stream_id{1};

        std::map<uint64_t, wnf_state> wnf_states{};
        utils::insensitive_u16string_map<uint64_t> service_status_state_names{};

        // Extended parameters from last NtMapViewOfSectionEx call
        // These can be used by other syscalls like NtAllocateVirtualMemoryEx
        uint64_t last_extended_params_numa_node{0};
        uint32_t last_extended_params_attributes{0};
        uint16_t last_extended_params_image_machine{IMAGE_FILE_MACHINE_UNKNOWN};

        uint64_t next_luid{0x1001};
        std::array<uint8_t, 6> uuid_seed{};
        uint64_t next_uuid_time{};
        uint32_t uuid_sequence{};
    };

    // A change watch keeps a reference of its own to the event it reports through: the handle the guest armed it with
    // can be closed while other handles keep the event alive, and its value can then name another event.

} // namespace sogen
