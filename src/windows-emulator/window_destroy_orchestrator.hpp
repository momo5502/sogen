#pragma once

#include <arch_emulator.hpp>

#include "syscall_dispatcher.hpp"

// NOLINTBEGIN(cppcoreguidelines-avoid-const-or-ref-data-members)

namespace sogen
{

    struct syscall_context;
    class ui_backend;
    struct process_context;
    class emulator_thread;

    struct window_destroy_step
    {
        hwnd handle{};
        qmsg message{};
    };

    class window_destroy_orchestrator
    {
      public:
        window_destroy_orchestrator(window_destroy_data& state, const syscall_context& c);

        void start(window& root) const;
        std::optional<window_destroy_step> advance() const;

      private:
        std::optional<window_destroy_step> advance_nc_destroy() const;
        const window* next_owned_window(const window& owner) const;
        hwnd find_window_by_guest_pointer(uint64_t window_ptr) const;
        void unlink_window_from_parent_and_siblings(const window& win) const;
        window_destroy_frame make_frame(const window& win, bool is_direct_target) const;
        void push_frame(const window& win, bool is_direct_target) const;
        void pop_frame_allocation(window_destroy_frame& frame) const;
        std::vector<hwnd> collect_dependents(const window& win) const;
        void finalize_frame(window_destroy_frame& frame, const window& win) const;

        window_destroy_data& state_;
        guest_cpu& emu_;
        process_context& proc_;
        emulator_thread& thread_;
        ui_backend& ui_;
    };

} // namespace sogen

// NOLINTEND(cppcoreguidelines-avoid-const-or-ref-data-members)
