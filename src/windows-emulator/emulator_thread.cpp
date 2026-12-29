#include "std_include.hpp"
#include "emulator_thread.hpp"

#include "cpu_context.hpp"
#include "process_context.hpp"
#include "io_completion_wait.hpp"
#include "worker_factory_support.hpp"
#include "debug_object.hpp"
#include "object_wait_list.hpp"
#include "syscall_utils.hpp"
#include "window_hooks.hpp"
#include <limits>

namespace sogen
{
    emulator_process make_emulator_process(const managed_process_identity& process)
    {
        emulator_process result{};
        result.process = process.handle;
        result.id = process.identity.process_id;
        result.parent_id = process.identity.parent_process_id;
        result.is_wow64_process = process.identity.compatibility_environment != 0;
        result.native_environment = process.identity.native_environment;
        result.compatibility_environment = process.identity.compatibility_environment;
        result.command_line = u8_to_u16(process.identity.command_line);
        return result;
    }

    namespace
    {
        constexpr uint32_t k_client_thread_info_sending_message = 0x2;
        constexpr size_t k_client_info_fs_hooks_offset = 7 * sizeof(uint64_t);

        enum class wait_state
        {
            not_signaled,
            signaled,
            abandoned,
        };

        void setup_wow64_fs_segment(memory_manager& memory, uint64_t teb32_addr, uint64_t gdt_base)
        {
            const uint64_t base = teb32_addr;
            const uint32_t limit = 0xFFF; // 4 KiB - 1 (Windows WOW64 FS limit).

            // Build the GDT descriptor matching Windows format exactly
            // Format: | Base[31:24] | G|D|L|AVL | Limit[19:16] | P|DPL|S|Type | Base[23:16] | Base[15:0] | Limit[15:0] |
            uint64_t descriptor = 0;
            descriptor |= (limit & 0xFFFF);                                       // Limit[15:0]
            descriptor |= ((base & 0xFFFF) << 16);                                // Base[15:0]
            descriptor |= ((base & 0xFF0000) << 16);                              // Base[23:16]
            descriptor |= (0xF3ULL << 40);                                        // P=1, DPL=3, S=1, Type=3 (Data RW Accessed)
            descriptor |= (static_cast<uint64_t>((limit & 0xF0000) >> 16) << 48); // Limit[19:16]
            descriptor |= (0x40ULL << 48);                                        // G=0 (byte), D=1 (32-bit), L=0, AVL=0
            descriptor |= ((base & 0xFF000000) << 32);                            // Base[31:24]

            // Write the updated descriptor to GDT index 10 (selector 0x53) of this vCPU's own GDT.
            const uint64_t fs_gdt_offset = gdt_base + 10 * sizeof(uint64_t);
            memory.write_memory(fs_gdt_offset, &descriptor, sizeof(descriptor));
        }

        template <typename T>
        emulator_object<T> allocate_object_on_stack(x86_64_cpu& emu)
        {
            const auto old_sp = emu.reg(x86_register::rsp);
            const auto new_sp = align_down(old_sp - sizeof(T), std::max(alignof(T), alignof(x86_64_cpu::pointer_type)));
            emu.reg(x86_register::rsp, new_sp);
            return {emu.memory(), new_sp};
        }

        void unalign_stack(x86_64_cpu& emu)
        {
            auto sp = emu.reg(x86_register::rsp);
            sp = align_down(sp - 0x10, 0x10) + 8;
            emu.reg(x86_register::rsp, sp);
        }

        constexpr uint64_t stack_page_size = 0x1000;

        // Windows 11 keeps a guard region of three pages below the committed part of a native thread stack and of
        // two pages below the 32-bit stack of a WoW64 thread.
        constexpr uint64_t native_stack_guard_size = 3 * stack_page_size;
        constexpr uint64_t wow64_stack_guard_size = 2 * stack_page_size;

        constexpr nt_memory_permission stack_guard_permission{memory_permission::read_write, memory_permission_ext::guard};

        struct thread_stack
        {
            uint64_t deallocation{};
            uint64_t base{};
            uint64_t guard_size{};
            uint64_t limit_address{};
            bool is_32bit{};

            bool contains(const uint64_t address) const
            {
                return address >= this->deallocation && address < this->base;
            }

            bool guard_reaches_first_page(const uint64_t page) const
            {
                return page - this->deallocation <= this->guard_size;
            }
        };

        template <typename Teb>
        thread_stack read_thread_stack(memory_manager& memory, const uint64_t teb, const uint64_t default_guard_size, const bool is_32bit)
        {
            using tib = decltype(Teb::NtTib);
            const auto tib_address = teb + offsetof(Teb, NtTib);
            const auto guaranteed = memory.read_memory<decltype(Teb::GuaranteedStackBytes)>(teb + offsetof(Teb, GuaranteedStackBytes));

            return {
                .deallocation = memory.read_memory<decltype(Teb::DeallocationStack)>(teb + offsetof(Teb, DeallocationStack)),
                .base = memory.read_memory<decltype(tib::StackBase)>(tib_address + offsetof(tib, StackBase)),
                .guard_size = std::max(default_guard_size, page_align_up(static_cast<uint64_t>(guaranteed)) + stack_page_size),
                .limit_address = tib_address + offsetof(tib, StackLimit),
                .is_32bit = is_32bit,
            };
        }

        std::optional<thread_stack> find_thread_stack(const emulator_thread& thread, const uint64_t address)
        {
            auto& memory = *thread.memory_ptr;
            if (thread.teb64)
            {
                const auto stack = read_thread_stack<TEB64>(memory, thread.teb64->value(), native_stack_guard_size, false);
                if (stack.contains(address))
                {
                    return stack;
                }
            }

            if (thread.teb32)
            {
                const auto stack = read_thread_stack<TEB32>(memory, thread.teb32->value(), wow64_stack_guard_size, true);
                if (stack.contains(address))
                {
                    return stack;
                }
            }

            return std::nullopt;
        }

        void set_stack_limit(memory_manager& memory, const thread_stack& stack, const uint64_t limit)
        {
            if (stack.is_32bit)
            {
                memory.write_memory(stack.limit_address, static_cast<uint32_t>(limit));
            }
            else
            {
                memory.write_memory(stack.limit_address, limit);
            }
        }

        uint64_t read_stack_limit(const memory_manager& memory, const thread_stack& stack)
        {
            if (stack.is_32bit)
            {
                return memory.read_memory<uint32_t>(stack.limit_address);
            }

            return memory.read_memory<uint64_t>(stack.limit_address);
        }

        void commit_stack_in_full(memory_manager& memory, const thread_stack& stack)
        {
            const auto limit = read_stack_limit(memory, stack);
            if (limit <= stack.deallocation || limit > stack.base)
            {
                return;
            }

            memory.commit_memory(stack.deallocation, static_cast<size_t>(limit - stack.deallocation), memory_permission::read_write);
            set_stack_limit(memory, stack, stack.deallocation);
        }

        void commit_reserved_and_guard_pages(memory_manager& memory, const uint64_t begin, const uint64_t end)
        {
            for (auto page = begin; page < end; page += stack_page_size)
            {
                const auto region = memory.get_region_info(page);
                if (!region.is_committed || region.permissions.is_guarded())
                {
                    memory.commit_memory(page, stack_page_size, memory_permission::read_write);
                }
            }
        }

        void move_stack_guard_below(memory_manager& memory, const thread_stack& stack, const uint64_t page)
        {
            memory.commit_memory(page - stack.guard_size, static_cast<size_t>(stack.guard_size), stack_guard_permission);
            set_stack_limit(memory, stack, page);
        }

        void commit_overflowed_stack(memory_manager& memory, const thread_stack& stack, const uint64_t page)
        {
            const auto limit = stack.deallocation + stack_page_size;
            if (page > limit)
            {
                memory.commit_memory(limit, static_cast<size_t>(page - limit), memory_permission::read_write);
            }

            set_stack_limit(memory, stack, limit);
        }

        struct allocated_stack
        {
            uint64_t base{};
            uint64_t limit{};
        };

        allocated_stack allocate_thread_stack(memory_manager& memory, const uint64_t reserve_size, const uint64_t commit_size,
                                              const uint64_t guard_size)
        {
            // A guard page that never faults would let the stack run into reserved memory, and one whose faulting access
            // cannot run again would repeat part of it, so such a backend gets the stack committed in full.
            if (!memory.supports_guarded_stack_growth())
            {
                const auto base = memory.allocate_memory(static_cast<size_t>(reserve_size), memory_permission::read_write);
                return {.base = base, .limit = base};
            }

            const auto base = memory.allocate_memory(static_cast<size_t>(reserve_size), memory_permission::read_write, true);
            if (base == 0)
            {
                return {};
            }

            const auto committed =
                std::min(page_align_up(std::max(commit_size, stack_page_size)), reserve_size - guard_size - stack_page_size);
            const auto limit = base + reserve_size - committed;
            memory.commit_memory(limit, static_cast<size_t>(committed), memory_permission::read_write);
            memory.commit_memory(limit - guard_size, static_cast<size_t>(guard_size), stack_guard_permission);

            return {.base = base, .limit = limit};
        }

        void setup_stack(x86_64_cpu& emu, const process_context& context, const uint64_t stack_base, const size_t stack_size)
        {
            if (!context.is_wow64_process)
            {
                const uint64_t stack_end = stack_base + stack_size;
                emu.reg(x86_register::rsp, stack_end);
            }
            else
            {
                const uint64_t stack_end = stack_base + stack_size - sizeof(WOW64_CPURESERVED) - 0x1578;
                emu.reg(x86_register::rsp, stack_end);
            }
        }

        wait_state observe_object_signal(windows_emulator& win_emu, const object_reference& ref, const uint32_t current_thread_id)
        {
            auto& c = win_emu.process;

            switch (ref.object_type())
            {
            case handle_types::device: {
                const auto* container = c.devices.get_by_index(ref.index);
                const auto* pipe = container ? container->get_internal_device<named_pipe>() : nullptr;
                return pipe && pipe->signaled ? wait_state::signaled : wait_state::not_signaled;
            }
            default:
                break;

            case handle_types::process:
                if (ref == c.reference_of(GUEST_PROCESS_HANDLE) && c.exit_status.has_value())
                {
                    return wait_state::signaled;
                }

                if (const auto* process = c.processes.get_by_index(ref.index); process && process->process && win_emu.processes())
                {
                    const auto status = win_emu.processes()->poll_exit_status(process->process);
                    if (status && status.status.has_value())
                    {
                        return wait_state::signaled;
                    }
                }

                break;

            case handle_types::managed_thread:
                if (const auto* thread = c.managed_threads.get_by_index(ref.index); thread && win_emu.processes())
                {
                    const auto status = win_emu.processes()->poll_exit_status(thread->process);
                    if (status && status.status.has_value())
                    {
                        return wait_state::signaled;
                    }
                }

                break;

            case handle_types::event: {
                if (ref.is_pseudo())
                {
                    return wait_state::signaled;
                }

                const auto* e = c.events.get_by_index(ref.index);
                if (e && e->is_signaled())
                {
                    return wait_state::signaled;
                }

                break;
            }

            case handle_types::file: {
                if (ref.is_pseudo())
                {
                    if (ref.pseudo == STDIN_HANDLE)
                    {
                        return win_emu.console().input_available() ? wait_state::signaled : wait_state::not_signaled;
                    }

                    return wait_state::signaled;
                }

                if (const auto* f = c.files.get_by_index(ref.index))
                {
                    return f->change_watches.empty() ? wait_state::signaled : wait_state::not_signaled;
                }

                break;
            }

            case handle_types::mutant: {
                const auto* e = c.mutants.get_by_index(ref.index);
                if (e && e->is_signaled(mutant::make_owner(c.process_id, current_thread_id)))
                {
                    return e->is_abandoned() ? wait_state::abandoned : wait_state::signaled;
                }

                break;
            }

            case handle_types::timer: {
                auto* entry = c.timers.get_by_index(ref.index);
                return entry && entry->is_signaled(win_emu.clock()) ? wait_state::signaled : wait_state::not_signaled;
            }

            case handle_types::semaphore: {
                const auto* s = c.semaphores.get_by_index(ref.index);
                if (s && s->current_count > 0)
                {
                    return wait_state::signaled;
                }

                break;
            }

            case handle_types::port: {
                const auto* p = c.ports.get_by_index(ref.index);
                if (p && p->has_pending_reply())
                {
                    return wait_state::signaled;
                }

                break;
            }

            case handle_types::io_completion: {
                io_completion_wait::materialize_signaled_wait_packets(win_emu, ref);
                const auto* completion = c.io_completions.get_by_index(ref.index);
                if (completion && !completion->queue.empty())
                {
                    return wait_state::signaled;
                }

                break;
            }

            case handle_types::thread: {
                const auto* t = c.threads.get_by_index(ref.index);
                // A reaped thread is gone from the store, but its handle stays signaled (it terminated),
                // so a missing thread counts the same as a terminated one.
                if (!t || t->is_terminated())
                {
                    return wait_state::signaled;
                }

                break;
            }
            }

            return wait_state::not_signaled;
        }

        // Every scheduler pass checks every waiting thread, so a wait keeps its objects as their stores gave them and looks
        // each up again only once its store has changed (handle_store::get_cached). It reads what observe_object_signal
        // reads; anything else, a missing object and a pseudo handle's included, goes to observe_object_signal itself.
        wait_state observe_cached_object_signal(windows_emulator& win_emu, const object_reference& ref, cached_wait_object& cached,
                                                const uint32_t current_thread_id)
        {
            if (!(cached.reference == ref))
            {
                cached = {.reference = ref};
            }

            const auto get = [&](auto& store) {
                return ref.is_pseudo() ? nullptr : store.get_cached(ref, cached.object, cached.generation);
            };

            auto& c = win_emu.process;
            switch (ref.object_type())
            {
            case handle_types::event:
                if (const auto* e = get(c.events))
                {
                    return e->is_signaled() ? wait_state::signaled : wait_state::not_signaled;
                }
                break;

            case handle_types::semaphore:
                if (const auto* s = get(c.semaphores))
                {
                    return s->current_count > 0 ? wait_state::signaled : wait_state::not_signaled;
                }
                break;

            case handle_types::mutant:
                if (const auto* m = get(c.mutants))
                {
                    if (!m->is_signaled(mutant::make_owner(c.process_id, current_thread_id)))
                    {
                        return wait_state::not_signaled;
                    }

                    return m->is_abandoned() ? wait_state::abandoned : wait_state::signaled;
                }
                break;

            case handle_types::timer:
                if (auto* t = get(c.timers))
                {
                    return t->is_signaled(win_emu.clock()) ? wait_state::signaled : wait_state::not_signaled;
                }
                break;

            case handle_types::thread:
                if (const auto* t = get(c.threads))
                {
                    return t->is_terminated() ? wait_state::signaled : wait_state::not_signaled;
                }
                break;

            default:
                break;
            }

            return observe_object_signal(win_emu, ref, current_thread_id);
        }

        // Puts back what consume_object_signal took. A wait-all that has already taken some objects and then finds a
        // later one gone, because another process took it, has to leave all of them as it found them and keep waiting.
        void release_consumed_signal(windows_emulator& win_emu, const object_reference& ref, const uint32_t current_thread_id,
                                     const wait_state taken_as)
        {
            auto& c = win_emu.process;
            if (ref.is_pseudo())
            {
                return;
            }

            switch (ref.object_type())
            {
            case handle_types::event:
                // Only a synchronization event is reset by taking it; consuming a notification event changes
                // nothing, so re-signaling one would undo another process's reset.
                if (auto* event = c.events.get_by_index(ref.index); event && event->type == SynchronizationEvent)
                {
                    win_emu.signal_event(*event);
                }
                break;

            case handle_types::mutant:
                if (auto* mutant = c.mutants.get_by_index(ref.index))
                {
                    mutant->unlock_and_restore(mutant::make_owner(c.process_id, current_thread_id), taken_as == wait_state::abandoned);
                    win_emu.hand_over_mutant(*mutant);
                }
                break;

            case handle_types::semaphore:
                if (auto* semaphore = c.semaphores.get_by_index(ref.index))
                {
                    win_emu.wake_idle_vcpus(release_semaphore_units(win_emu, *semaphore, semaphore->release(1).first));
                }
                break;

            case handle_types::timer:
                if (auto* timer = c.timers.get_by_index(ref.index))
                {
                    timer->restore_signal();
                }
                break;

            default:
                // Nothing else takes anything: consuming them only reads their state.
                break;
            }
        }

        std::optional<wait_state> consume_object_signal(windows_emulator& win_emu, const object_reference& ref,
                                                        const uint32_t current_thread_id)
        {
            auto& c = win_emu.process;
            switch (ref.object_type())
            {
            case handle_types::device: {
                const auto* container = c.devices.get_by_index(ref.index);
                const auto* pipe = container ? container->get_internal_device<named_pipe>() : nullptr;
                return pipe && pipe->signaled ? std::optional{wait_state::signaled} : std::nullopt;
            }
            case handle_types::process: {
                if (ref == c.reference_of(GUEST_PROCESS_HANDLE))
                {
                    return c.exit_status.has_value() ? std::optional{wait_state::signaled} : std::nullopt;
                }

                const auto* process = c.processes.get_by_index(ref.index);
                if (!process || !process->process || !win_emu.processes())
                {
                    return std::nullopt;
                }

                const auto status = win_emu.processes()->poll_exit_status(process->process);
                return status && status.status.has_value() ? std::optional{wait_state::signaled} : std::nullopt;
            }

            case handle_types::managed_thread: {
                const auto* thread = c.managed_threads.get_by_index(ref.index);
                if (!thread || !win_emu.processes())
                {
                    return std::nullopt;
                }

                const auto status = win_emu.processes()->poll_exit_status(thread->process);
                return status && status.status.has_value() ? std::optional{wait_state::signaled} : std::nullopt;
            }

            case handle_types::event: {
                if (ref.is_pseudo())
                {
                    return wait_state::signaled;
                }

                auto* event = c.events.get_by_index(ref.index);
                if (!event || !event->try_acquire())
                {
                    return std::nullopt;
                }

                return wait_state::signaled;
            }

            case handle_types::file: {
                if (ref.is_pseudo())
                {
                    return wait_state::signaled;
                }

                const auto* f = c.files.get_by_index(ref.index);
                if (!f || !f->change_watches.empty())
                {
                    return std::nullopt;
                }

                return wait_state::signaled;
            }

            case handle_types::mutant: {
                auto* mutant = c.mutants.get_by_index(ref.index);
                if (!mutant)
                {
                    return std::nullopt;
                }

                const auto acquired = mutant->try_lock(mutant::make_owner(c.process_id, current_thread_id));
                if (!acquired.has_value())
                {
                    return std::nullopt;
                }

                return *acquired ? wait_state::abandoned : wait_state::signaled;
            }

            case handle_types::timer: {
                auto* entry = c.timers.get_by_index(ref.index);
                if (!entry || !entry->is_signaled(win_emu.clock()))
                {
                    return std::nullopt;
                }
                entry->consume_signal();
                return wait_state::signaled;
            }

            case handle_types::semaphore: {
                auto* semaphore = c.semaphores.get_by_index(ref.index);
                if (!semaphore || !semaphore->try_lock())
                {
                    return std::nullopt;
                }

                return wait_state::signaled;
            }

            case handle_types::port: {
                auto* port = c.ports.get_by_index(ref.index);
                if (!port || !port->has_pending_reply())
                {
                    return std::nullopt;
                }

                return wait_state::signaled;
            }

            case handle_types::io_completion: {
                io_completion_wait::materialize_signaled_wait_packets(win_emu, ref);
                const auto* completion = c.io_completions.get_by_index(ref.index);
                if (!completion || completion->queue.empty())
                {
                    return std::nullopt;
                }

                // Waiting on the port only observes the signaled state; packets are dequeued via
                // NtRemoveIoCompletion, so the queue is left untouched here.
                return wait_state::signaled;
            }

            case handle_types::thread: {
                const auto* thread = c.threads.get_by_index(ref.index);
                // A missing (reaped) thread counts as terminated; its signal is sticky, so consuming it
                // is a no-op.
                if (thread && !thread->is_terminated())
                {
                    return std::nullopt;
                }

                return wait_state::signaled;
            }

            default:
                throw std::runtime_error("Bad object: " + std::to_string(ref.object_type()));
            }
        }

        uint32_t get_message_queue_status_bits(const emulator_thread::queued_message& queued_message)
        {
            const uint32_t posted = QS_POSTMESSAGE | QS_ALLPOSTMESSAGE | (queued_message.message == WM_HOTKEY ? QS_HOTKEY : 0);
            if (!queued_message.generated)
            {
                return posted;
            }

            switch (queued_message.message)
            {
            case WM_TIMER:
            case WM_SYSTIMER:
                return QS_TIMER;

            case WM_PAINT:
                return QS_PAINT;

            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP:
                return QS_KEY;

            case WM_INPUT:
            case WM_INPUT_DEVICE_CHANGE:
                return QS_RAWINPUT;

            case WM_MOUSEMOVE:
            case WM_NCMOUSEMOVE:
                return QS_MOUSEMOVE;

            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_LBUTTONDBLCLK:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
            case WM_RBUTTONDBLCLK:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONUP:
            case WM_MBUTTONDBLCLK:
            case WM_XBUTTONDOWN:
            case WM_XBUTTONUP:
            case WM_XBUTTONDBLCLK:
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:
            case WM_NCLBUTTONDOWN:
            case WM_NCLBUTTONUP:
            case WM_NCLBUTTONDBLCLK:
            case WM_NCRBUTTONDOWN:
            case WM_NCRBUTTONUP:
            case WM_NCRBUTTONDBLCLK:
            case WM_NCMBUTTONDOWN:
            case WM_NCMBUTTONUP:
            case WM_NCMBUTTONDBLCLK:
            case WM_NCXBUTTONDOWN:
            case WM_NCXBUTTONUP:
            case WM_NCXBUTTONDBLCLK:
                return QS_MOUSEBUTTON;

            default:
                return posted;
            }
        }

        UINT get_message_retrieval_mask(UINT mask)
        {
            if (!mask)
            {
                return QS_ALLEVENTS | QS_ALLPOSTMESSAGE;
            }

            constexpr UINT posted = QS_POSTMESSAGE | QS_TIMER | QS_HOTKEY;
            if (mask & posted)
            {
                mask |= posted;
            }
            if (mask & QS_INPUT)
            {
                mask |= QS_INPUT;
            }
            return mask & ~QS_SENDMESSAGE;
        }

        constexpr UINT message_filter_upper_bound(const UINT last)
        {
            return last != 0 ? last : std::numeric_limits<UINT>::max();
        }

        constexpr bool message_matches_filter(const UINT message, const UINT first, const UINT last)
        {
            return first <= message && message <= message_filter_upper_bound(last);
        }

        UINT get_filter_queue_status_bits(const UINT first, const UINT last, const UINT mask)
        {
            if (!first && !last)
            {
                return mask;
            }

            const auto upper_bound = message_filter_upper_bound(last);
            const auto overlaps = [=](const UINT low, const UINT high) { return first <= high && upper_bound >= low; };
            UINT bits = QS_POSTMESSAGE | QS_HOTKEY;
            if (overlaps(WM_KEYDOWN, WM_UNICHAR))
            {
                bits |= QS_KEY;
            }
            if (overlaps(WM_MOUSEMOVE, WM_MOUSEMOVE) || overlaps(WM_NCMOUSEMOVE, WM_NCMOUSEMOVE))
            {
                bits |= QS_MOUSEMOVE;
            }
            if (overlaps(WM_LBUTTONDOWN, WM_MOUSEHWHEEL) || overlaps(WM_NCLBUTTONDOWN, WM_NCMBUTTONDBLCLK))
            {
                bits |= QS_MOUSEBUTTON;
            }
            if (overlaps(WM_INPUT, WM_INPUT))
            {
                bits |= QS_RAWINPUT;
            }
            if (overlaps(WM_PAINT, WM_PAINT))
            {
                bits |= QS_PAINT;
            }
            if (overlaps(WM_TIMER, WM_TIMER) || overlaps(WM_SYSTIMER, WM_SYSTIMER))
            {
                bits |= QS_TIMER;
            }
            return mask & bits;
        }

        template <typename F>
        void for_each_queue_status_bit(uint32_t mask, F&& callback)
        {
            while (mask != 0)
            {
                const auto bit = mask & (0 - mask);
                const auto index = std::countr_zero(bit);
                callback(bit, index);
                mask &= ~bit;
            }
        }

        DWORD get_current_message_time(utils::clock& clock)
        {
            const auto now = clock.steady_now().time_since_epoch();
            const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
            return static_cast<DWORD>(now_ms);
        }
    }

    emulator_thread::emulator_thread(memory_manager& memory, const process_context& context, const uint64_t start_address,
                                     const uint64_t argument, const uint64_t stack_size, const uint32_t create_flags, const uint32_t id,
                                     const bool initial_thread, const uint64_t stack_commit_size)
        : memory_ptr(&memory),
          // stack_size(page_align_up(std::max(stack_size, static_cast<uint64_t>(STACK_SIZE)))),
          start_address(start_address),
          argument(argument),
          id(id),
          create_flags(create_flags),
          last_registers(context.default_register_set),
          alignment_fault_fixup(context.alignment_fault_fixup)
    {
        if (context.is_wow64_process && context.native_architecture != windows_guest_architecture::x86_64)
        {
            throw std::invalid_argument("WoW64 thread setup requires an x86-64 Windows guest");
        }
        this->suspended = create_flags & THREAD_CREATE_FLAGS_CREATE_SUSPENDED;

        const auto initialize_client_info = [&](TEB64& teb) {
            const auto desktop = this->gs_segment->reserve<USER_DESKTOPINFO>();
            desktop.access([&](USER_DESKTOPINFO& info) {
                if (const auto* wnd = context.windows.get(context.default_desktop_window_handle))
                {
                    info.spwndDesktop = wnd->guest.value();
                    info.flags = 0x1;
                }
            });
            teb.Win32ClientInfo.arr[4] = desktop.value();
            teb.Win32ClientInfo.arr[29] = USER_DEFAULT_DPI_CONTEXT;

            // x64 user32 follows TEB+0x918 for a pointer, two nesting counters and another pointer at +0x10.
            static_assert(offsetof(TEB64, Win32ClientInfo) + 35 * sizeof(uint64_t) == 0x918);
            teb.Win32ClientInfo.arr[35] = this->gs_segment->reserve<std::array<uint64_t, 3>>().value();
            this->client_thread_info = this->gs_segment->reserve<USER_CLIENTTHREADINFO>();
            teb.Win32ClientInfo.arr[12] = this->client_thread_info->value();
            this->publish_client_thread_info();
        };

        // native 64-bit
        if (!context.is_wow64_process)
        {
            this->stack_size = page_align_up(std::max(stack_size, static_cast<uint64_t>(STACK_SIZE)));
            const auto stack = allocate_thread_stack(memory, this->stack_size, stack_commit_size, native_stack_guard_size);
            this->stack_base = stack.base;

            this->gs_segment = emulator_allocator{
                memory,
                memory.allocate_memory(GS_SEGMENT_SIZE, memory_permission::read_write),
                GS_SEGMENT_SIZE,
            };

            this->teb64 = this->gs_segment->reserve<TEB64>();

            this->teb64->access([&](TEB64& teb_obj) {
                teb_obj.ClientId.UniqueProcess = context.process_id;
                teb_obj.ClientId.UniqueThread = static_cast<uint64_t>(this->id);
                teb_obj.DeallocationStack = this->stack_base;
                teb_obj.NtTib.StackLimit = stack.limit;
                teb_obj.NtTib.StackBase = this->stack_base + this->stack_size;
                teb_obj.NtTib.Self = this->teb64->value();
                teb_obj.CurrentLocale = 0x409;
                teb_obj.ProcessEnvironmentBlock = context.peb64.value();
                teb_obj.SameTebFlags.InitialThread = initial_thread;
                teb_obj.SameTebFlags.SkipThreadAttach = (create_flags & THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH) ? 1 : 0;
                teb_obj.SameTebFlags.LoaderWorker = (create_flags & THREAD_CREATE_FLAGS_LOADER_WORKER) ? 1 : 0;
                teb_obj.SameTebFlags.SkipLoaderInit = (create_flags & THREAD_CREATE_FLAGS_SKIP_LOADER_INIT) ? 1 : 0;
                teb_obj.StaticUnicodeString.Length = 0;
                teb_obj.StaticUnicodeString.MaximumLength = sizeof(teb_obj.StaticUnicodeBuffer);
                teb_obj.StaticUnicodeString.Buffer = this->teb64->value() + offsetof(TEB64, StaticUnicodeBuffer);

                initialize_client_info(teb_obj);
            });

            return;
        }

        // Default native size of wow64 is 256KB
        this->stack_size = WOW64_NATIVE_STACK_SIZE;
        this->wow64_stack_size = page_align_up(std::max(stack_size, static_cast<uint64_t>(STACK_SIZE)));

        // Set the default memory allocation address to the specified 32-bit address
        memory.set_default_allocation_address(DEFAULT_ALLOCATION_ADDRESS_32BIT);

        // Calculate required GS segment size for WOW64 (64-bit TEB + 32-bit TEB)
        constexpr auto teb64_size = sizeof(TEB64);
        constexpr auto teb32_size = sizeof(TEB32);
        constexpr auto wow_teb_offset = page_align_up(teb64_size);
        const uint64_t required_gs_size = teb64_size + wow_teb_offset + teb32_size; // Need space for both TEBs
        const auto actual_gs_size =
            static_cast<size_t>((required_gs_size > GS_SEGMENT_SIZE) ? page_align_up(required_gs_size) : GS_SEGMENT_SIZE);

        // Allocate GS segment to hold both TEB32 and TEB64 for WOW64 process
        this->gs_segment = emulator_allocator{
            memory,
            memory.allocate_memory(actual_gs_size, memory_permission::read_write),
            actual_gs_size,
        };

        // Reserve and initialize 64-bit TEB first
        this->teb64 = this->gs_segment->reserve<TEB64>();

        // Allocate memory for native stack + WOW64_CPURESERVED structure
        this->stack_base = memory.allocate_memory(WOW64_NATIVE_STACK_SIZE, memory_permission::read_write);
        if (this->stack_base == 0)
        {
            throw std::runtime_error("Failed to allocate native stack + WOW64_CPURESERVED memory region");
            return;
        }

        const uint64_t wow64_cpureserved_base = this->stack_base + this->stack_size - sizeof(WOW64_CPURESERVED) - 0x1030;

        // Initialize 64-bit TEB first
        this->teb64->access([&](TEB64& teb_obj) {
            // Skips GetCurrentNlsCache
            // This hack can be removed once this is fixed:
            // https://github.com/momo5502/emulator/issues/128
            reinterpret_cast<uint8_t*>(&teb_obj)[0x179C] = 1;

            teb_obj.ClientId.UniqueProcess = context.process_id;
            teb_obj.ClientId.UniqueThread = static_cast<uint64_t>(this->id);

            // Native 64-bit stack
            teb_obj.DeallocationStack = this->stack_base;
            teb_obj.NtTib.StackLimit = this->stack_base;
            teb_obj.NtTib.StackBase = wow64_cpureserved_base;
            teb_obj.NtTib.Self = this->teb64->value();
            teb_obj.CurrentLocale = 0x409;

            teb_obj.ProcessEnvironmentBlock = context.peb64.value();
            teb_obj.SameTebFlags.InitialThread = initial_thread;
            teb_obj.SameTebFlags.SkipThreadAttach = (create_flags & THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH) ? 1 : 0;
            teb_obj.SameTebFlags.LoaderWorker = (create_flags & THREAD_CREATE_FLAGS_LOADER_WORKER) ? 1 : 0;
            teb_obj.SameTebFlags.SkipLoaderInit = (create_flags & THREAD_CREATE_FLAGS_SKIP_LOADER_INIT) ? 1 : 0;
            teb_obj.StaticUnicodeString.Length = 0;
            teb_obj.StaticUnicodeString.MaximumLength = sizeof(teb_obj.StaticUnicodeBuffer);
            teb_obj.StaticUnicodeString.Buffer = this->teb64->value() + offsetof(TEB64, StaticUnicodeBuffer);

            // Set WowTebOffset to point to 32-bit TEB offset
            teb_obj.WowTebOffset = static_cast<int32_t>(wow_teb_offset); // 0x2000

            // Set TLS slot [1] to point to WOW64_CPURESERVED structure
            teb_obj.TlsSlots.arr[1 /* WOW64_TLS_CPURESERVED */] = wow64_cpureserved_base;

            // Note: TLS slot [10] (WOW64_INFO_PTR) will be set by wow64.dll during initialization

            // WoW64 user32 also reads CLIENTINFO through the native TEB.
            initialize_client_info(teb_obj);
        });

        // Allocate dynamic 32-bit stack for WOW64 thread
        const auto wow64_stack = allocate_thread_stack(memory, this->wow64_stack_size.value(), stack_commit_size, wow64_stack_guard_size);
        this->wow64_stack_base = wow64_stack.base;

        // Create and initialize 32-bit TEB for WOW64
        // According to WinDbg: 32-bit TEB = 64-bit TEB + WowTebOffset (0x2000)
        const uint64_t teb64_addr = this->teb64->value(); // Base address of the 64-bit TEB.
        const uint64_t teb32_addr = teb64_addr + wow_teb_offset;
        uint64_t teb32_peb = 0;
        uint64_t nttib32_stack_base = this->wow64_stack_base.value() + this->wow64_stack_size.value();
        uint64_t nttib32_stack_limit = wow64_stack.limit;

        // Create 32-bit TEB at the calculated offset within GS segment
        // We need to create it as an emulator_object at a specific address
        this->teb32 = emulator_object<TEB32>{memory, teb32_addr};

        // Initialize 32-bit TEB
        this->teb32->access([&](TEB32& teb32_obj) {
            // Set NT_TIB32 fields
            teb32_obj.DeallocationStack = static_cast<uint32_t>(this->wow64_stack_base.value());
            teb32_obj.NtTib.Self = static_cast<uint32_t>(teb32_addr);                // Self pointer to 32-bit TEB
            teb32_obj.NtTib.StackBase = static_cast<uint32_t>(nttib32_stack_base);   // Top of 32-bit stack (High address)
            teb32_obj.NtTib.StackLimit = static_cast<uint32_t>(nttib32_stack_limit); // Bottom of 32-bit stack (Low address)
            teb32_obj.NtTib.ExceptionList = static_cast<uint32_t>(0xffffffff);       // Must be 0xffffffff on 32-bit TEB
            teb32_obj.NtTib.SubSystemTib = static_cast<uint32_t>(0x0);
            teb32_obj.NtTib.FiberData = static_cast<uint32_t>(0x1e00);
            teb32_obj.NtTib.ArbitraryUserPointer = static_cast<uint32_t>(0x0);

            // Set ClientId for 32-bit TEB
            teb32_obj.ClientId.UniqueProcess = context.process_id;
            teb32_obj.ClientId.UniqueThread = this->id;

            // Set 32-bit PEB pointer
            if (context.peb32.has_value())
            {
                teb32_obj.ProcessEnvironmentBlock = static_cast<uint32_t>(context.peb32->value());
                teb32_peb = teb32_obj.ProcessEnvironmentBlock;
            }
            else
            {
                // Fallback: WOW64 initialization will set this
                teb32_obj.ProcessEnvironmentBlock = 0;
            }

            teb32_obj.WowTebOffset = -static_cast<int32_t>(wow_teb_offset);
            teb32_obj.InitialThread = initial_thread;
            teb32_obj.SkipThreadAttach = (create_flags & THREAD_CREATE_FLAGS_SKIP_THREAD_ATTACH) ? 1 : 0;
            teb32_obj.LoaderWorker = (create_flags & THREAD_CREATE_FLAGS_LOADER_WORKER) ? 1 : 0;
            teb32_obj.SkipLoaderInit = (create_flags & THREAD_CREATE_FLAGS_SKIP_LOADER_INIT) ? 1 : 0;
            teb32_obj.StaticUnicodeString.Length = 0;
            teb32_obj.StaticUnicodeString.MaximumLength = sizeof(teb32_obj.StaticUnicodeBuffer);
            teb32_obj.StaticUnicodeString.Buffer = static_cast<uint32_t>(teb32_addr + offsetof(TEB32, StaticUnicodeBuffer));

            // Note: CurrentLocale and other fields will be initialized by WOW64 runtime
        });

        this->teb64->access([&](TEB64& teb_obj) {
            // teb64.ExceptionList initially points to teb32
            teb_obj.NtTib.ExceptionList = teb32_addr;
        });

        // Use the allocator to reserve memory for CONTEXT64
        this->wow64_cpu_reserved = emulator_object<WOW64_CPURESERVED>{memory, wow64_cpureserved_base};

        // Initialize with a WOW64_CONTEXT that represents the WOW64 initial state
        this->wow64_cpu_reserved->access([&](WOW64_CPURESERVED& ctx) {
            memset(&ctx, 0, sizeof(ctx));

            ctx.Flags = 0;
            ctx.MachineType = IMAGE_FILE_MACHINE_I386;

            // Set context flags for all state
            ctx.Context.ContextFlags = CONTEXT32_ALL;

            // Debug registers - all zero for initial state
            ctx.Context.Dr0 = 0;
            ctx.Context.Dr1 = 0;
            ctx.Context.Dr2 = 0;
            ctx.Context.Dr3 = 0;
            ctx.Context.Dr6 = 0;
            ctx.Context.Dr7 = 0;

            // Segment registers - WOW64 values
            ctx.Context.SegGs = 0x2b; // Standard 32-bit data segment
            ctx.Context.SegFs = 0x53; // WOW64 FS selector pointing to TEB32
            ctx.Context.SegEs = 0x2b; // Standard 32-bit data segment
            ctx.Context.SegDs = 0x2b; // Standard 32-bit data segment
            ctx.Context.SegCs = 0x23; // Standard 32-bit code segment
            ctx.Context.SegSs = 0x2b; // Standard 32-bit stack segment

            // General purpose registers - zero-extended 32-bit values
            ctx.Context.Edi = 0;
            ctx.Context.Esi = 0;
            ctx.Context.Edx = 0;
            ctx.Context.Ecx = 0;
            ctx.Context.Ebp = 0;

            // EBX - 32-bit PEB address
            ctx.Context.Ebx = static_cast<uint32_t>(teb32_peb);

            // EAX - thread entry point
            ctx.Context.Eax = static_cast<uint32_t>(this->start_address);

            // ESP - Fixed stack pointer at top of allocated stack
            ctx.Context.Esp = static_cast<uint32_t>(nttib32_stack_base - 0x10); // Leaving 0x10 bytes at top as per WinDbg

            // EIP - will be set to RtlUserThreadStart during setup_registers()
            ctx.Context.Eip = 0;

            // EFlags - standard initial flags
            ctx.Context.EFlags = 0x202; // IF (Interrupt Flag) set

            memset(&ctx.Context.FloatSave, 0, sizeof(ctx.Context.FloatSave));
            ctx.Context.FloatSave.ControlWord = cpu_context::initial_x87_control;
            ctx.Context.FloatSave.StatusWord = 0;
            ctx.Context.FloatSave.TagWord = 0xFFFF;
            ctx.Context.FloatSave.Cr0NpxState = 0;

            XMM_SAVE_AREA32 xmm_state{};
            xmm_state.ControlWord = cpu_context::initial_x87_control;
            xmm_state.StatusWord = 0;
            // FXSAVE abridged x87 tag: 1 bit per register, 1=valid, 0=empty. A fresh FPU has an empty stack,
            // so this must be 0x00. 0xFF marks all 8 registers valid (a full stack), which makes the first
            // guest x87 FLD overflow and produce the x87 indefinite (NaN) under hardware (WHP) execution.
            xmm_state.TagWord = 0x00;
            xmm_state.MxCsr = cpu_context::initial_mxcsr;
            xmm_state.MxCsr_Mask = 0xFFFFFFFF;

            memset(&ctx.Context.ExtendedRegisters, 0, sizeof(ctx.Context.ExtendedRegisters));
            static_assert(sizeof(xmm_state) <= sizeof(ctx.Context.ExtendedRegisters));
            memcpy(ctx.Context.ExtendedRegisters, &xmm_state, sizeof(xmm_state));
        });
    }

    void emulator_thread::remember_message_wait(cpu_interface& emu, const windows_arch_abi& abi)
    {
        // Syscall returns overwrite RAX's service ID on x64, but X0's first argument on ARM64.
        this->message_wait_return_register = abi.return_value(emu);
    }

    // GetMessage dispatches pending sent messages before retrieving a queued message, and a WH_GETMESSAGE hook sees
    // the queued message before GetMessage returns it. Both cases require a waiting GetMessage to run again instead
    // of being completed by the scheduler.
    bool emulator_thread::needs_message_wait_restart(windows_emulator& win_emu)
    {
        if (!this->await_msg)
        {
            return false;
        }

        const auto* click = this->pending_hit_test();
        if (!this->pending_sent_messages.empty() || (click && click->hit_test == hit_test_state::pending))
        {
            return true;
        }

        if (this->newest_hook(k_wh_getmessage))
        {
            const auto& wait = *this->await_msg;
            return this->has_pending_message(win_emu, wait.hwnd_filter, wait.filter_min, wait.filter_max);
        }

        return false;
    }

    // A parked thread resumes right after its syscall instruction.
    void emulator_thread::restart_message_wait(cpu_interface& emu, const windows_arch_abi& abi)
    {
        const auto return_register = *this->message_wait_return_register;
        this->message_wait_deadline = this->await_time;
        this->mark_as_ready(STATUS_SUCCESS);
        this->pending_status.reset();

        abi.rewind_syscall(emu, abi.instruction_pointer(emu));
        abi.return_value(emu, return_register);
    }

    std::optional<NTSTATUS> emulator_thread::input_idle_result(const process_exit_status_result& process)
    {
        if (!process || process.status)
        {
            return static_cast<NTSTATUS>(-1);
        }
        if (process.console_process)
        {
            constexpr ULONG not_gui_process = 1471;
            this->teb64->field<ULONG>(offsetof(TEB64, LastErrorValue)).write(not_gui_process);
            if (this->teb32)
            {
                this->teb32->field<ULONG>(offsetof(TEB32, LastErrorValue)).write(not_gui_process);
            }
            return static_cast<NTSTATUS>(-1);
        }
        if (process.input_idle)
        {
            return STATUS_SUCCESS;
        }
        return std::nullopt;
    }

    void emulator_thread::mark_as_ready(const NTSTATUS status)
    {
        ++this->ended_waits;
        this->pending_status = status;
        this->unlink_object_wait();
        this->user_apc_ended_wait = false;
        this->message_wait_return_register.reset();
        this->await_time = {};
        this->await_objects = {};
        this->await_msg = {};
        this->await_msg_mask = {};
        this->await_msg_mode = {};
        this->await_msg_ready_status = {};
        this->await_io_completion = {};
        this->await_debug_event = {};
        this->await_input_idle.reset();
        this->await_file_io = {};
        this->await_console_io = false;
        this->await_host_condition = {};
        this->awaits_restored_host_condition = false;

        // TODO: Find out if this is correct
        if (this->waiting_for_alert)
        {
            this->alerted = false;
        }

        this->waiting_for_alert = false;
    }

    void emulator_thread::end_wait_with_alert()
    {
        // KeRemoveQueueEx ends the wait with one entry, the alert's status, whose count NtRemoveIoCompletionEx stores under
        // try: a count it cannot store ends the call with the store's fault instead.
        const auto& wait = this->await_io_completion;
        const auto stored = wait && wait->type == io_completion_wait_type::remove_multiple && !wait->worker_factory
                                ? io_completion_wait::write_status_entry_count(*this->memory_ptr, this, wait->entries_removed_ptr)
                                : STATUS_SUCCESS;
        this->mark_as_ready(stored == STATUS_SUCCESS ? STATUS_ALERTED : stored);
    }

    user_timer* emulator_thread::find_user_timer(const hwnd hwnd, const uint64_t timer_id)
    {
        const auto it = this->user_timers.find(user_timer_key{
            .hwnd = hwnd,
            .timer_id = timer_id,
        });

        if (it == this->user_timers.end())
        {
            return nullptr;
        }

        return &it->second;
    }

    user_timer& emulator_thread::create_user_timer(process_context& process, const hwnd hwnd, uint64_t timer_id, const uint64_t timer_proc,
                                                   const std::chrono::milliseconds interval,
                                                   const std::chrono::steady_clock::time_point now, const bool is_system)
    {
        if (hwnd == 0)
        {
            timer_id = this->next_user_timer_id;
            while (this->user_timers.contains(user_timer_key{
                .hwnd = 0,
                .timer_id = timer_id,
            }))
            {
                ++timer_id;
                if (timer_id == 0)
                {
                    timer_id = 1;
                }
            }
            this->next_user_timer_id = timer_id + 1;
            if (this->next_user_timer_id == 0)
            {
                this->next_user_timer_id = 1;
            }
        }
        else if (const auto* window = process.windows.get(hwnd); window->thread_id != this->id)
        {
            throw std::runtime_error("Attempted to create a user timer in a thread that doesn't own the target window");
        }

        user_timer timer{};
        timer.hwnd = hwnd;
        timer.timer_id = timer_id;
        timer.timer_proc = timer_proc;
        timer.is_system = is_system;
        timer.interval = interval;
        timer.due_time = now + interval;

        const auto [it, inserted] = this->user_timers.emplace(
            user_timer_key{
                .hwnd = hwnd,
                .timer_id = timer_id,
            },
            std::move(timer));

        if (!inserted)
        {
            throw std::runtime_error("User timer already exists");
        }

        return it->second;
    }

    bool emulator_thread::delete_user_timer(const hwnd hwnd, const uint64_t timer_id)
    {
        const auto it = this->user_timers.find(user_timer_key{
            .hwnd = hwnd,
            .timer_id = timer_id,
        });

        if (it == this->user_timers.end())
        {
            return false;
        }

        this->user_timers.erase(it);
        return true;
    }

    bool emulator_thread::synthesize_due_user_timer(windows_emulator& win_emu, const hwnd hwnd_filter, const UINT filter_min,
                                                    const UINT filter_max)
    {
        const auto now = win_emu.clock().steady_now();
        for (auto& user_timer : this->user_timers | std::views::values)
        {
            if (!user_timer.due_time.has_value() || user_timer.due_time.value() > now)
            {
                continue;
            }

            msg timer_message{};
            timer_message.window = user_timer.hwnd;
            timer_message.message = user_timer.is_system ? WM_SYSTIMER : WM_TIMER;
            timer_message.wParam = user_timer.timer_id;
            timer_message.lParam = user_timer.timer_proc;

            if (hwnd_filter != 0 && hwnd_filter != static_cast<hwnd>(-1) && timer_message.window != hwnd_filter)
            {
                continue;
            }

            if (hwnd_filter == static_cast<hwnd>(-1) && timer_message.window != 0)
            {
                continue;
            }

            if (!message_matches_filter(timer_message.message, filter_min, filter_max))
            {
                continue;
            }

            this->post_message(win_emu, timer_message, true);
            user_timer.due_time = now + user_timer.interval;
            return true;
        }

        return false;
    }

    uint32_t emulator_thread::get_message_queue_status(windows_emulator& win_emu)
    {
        if (this->await_msg_mask && (*this->await_msg_mask & QS_TIMER) != 0)
        {
            (void)this->synthesize_due_user_timer(win_emu);
        }

        auto status = this->message_queue_status_bits;
        if (!this->pending_sent_messages.empty())
        {
            status |= QS_SENDMESSAGE;
        }
        const auto has_pending_paint = std::ranges::any_of(win_emu.process.windows, [this, &win_emu](const auto& entry) {
            const auto& win = entry.second;
            return win.thread_id == this->id && (win.update_pending || win.internal_paint_pending) &&
                   win_emu.process.is_window_effectively_visible(win.handle);
        });
        if (has_pending_paint)
        {
            status |= QS_PAINT;
        }

        return status;
    }

    void emulator_thread::acknowledge_message_retrieval_changes(const UINT filter_min, const UINT filter_max, const UINT queue_mask)
    {
        if (const auto changed = this->queue_status_changed_bits & get_message_retrieval_mask(queue_mask))
        {
            this->clear_queue_status_changed(get_filter_queue_status_bits(filter_min, filter_max, changed));
        }
    }

    namespace
    {
        bool window_matches_filter(const process_context& process, const hwnd target, const hwnd filter)
        {
            auto current = target;
            while (current != 0)
            {
                if (current == filter)
                {
                    return true;
                }

                const auto* win = process.windows.get(current);
                if (!win)
                {
                    break;
                }

                current = win->parent_handle;
            }

            return false;
        }
    }

    void emulator_thread::untrack_queued_message(const queued_message& message)
    {
        for_each_queue_status_bit(get_message_queue_status_bits(message), [this](const uint32_t bit, const size_t index) {
            if (this->message_queue_status_bit_counts[index] <= 1)
            {
                this->message_queue_status_bit_counts[index] = 0;
                this->message_queue_status_bits &= ~bit;
                this->queue_status_changed_bits &= ~bit;
            }
            else
            {
                --this->message_queue_status_bit_counts[index];
            }
        });
    }

    std::optional<POINT> emulator_thread::take_caption_release(const process_context& process, const hwnd window)
    {
        const auto button = std::ranges::find_if(this->message_queue, [&](const queued_message& entry) {
            return entry.generated &&
                   (entry.message == WM_LBUTTONUP || entry.message == WM_LBUTTONDOWN || entry.message == WM_NCLBUTTONDOWN) &&
                   window_matches_filter(process, entry.window, window);
        });
        if (button == this->message_queue.end() || button->message != WM_LBUTTONUP)
        {
            return std::nullopt;
        }

        const auto point = button->pt;
        const auto end = std::remove_if(this->message_queue.begin(), button, [&](const queued_message& entry) {
            if (!entry.generated || entry.message != WM_MOUSEMOVE || !(entry.wParam & MK_LBUTTON) ||
                !window_matches_filter(process, entry.window, window))
            {
                return false;
            }
            this->untrack_queued_message(entry);
            return true;
        });
        this->untrack_queued_message(*button);
        this->message_queue.erase(end, std::next(button));
        this->publish_client_thread_info();
        return point;
    }

    std::optional<emulator_thread::queued_message> emulator_thread::peek_queued_message(const process_context& process,
                                                                                        const hwnd hwnd_filter, const UINT filter_min,
                                                                                        const UINT filter_max, const UINT queue_mask,
                                                                                        const bool remove)
    {
        for (auto it = message_queue.begin(); it != message_queue.end(); ++it)
        {
            if (it->hit_test != hit_test_state::none)
            {
                continue;
            }

            if (hwnd_filter == static_cast<hwnd>(-1))
            {
                if (it->window != 0)
                {
                    continue;
                }
            }
            else if (hwnd_filter != 0 && !window_matches_filter(process, it->window, hwnd_filter))
            {
                continue;
            }

            if (!message_matches_filter(it->message, filter_min, filter_max))
            {
                continue;
            }

            const auto msg = *it;

            const auto queue_status = get_message_queue_status_bits(msg) & ~QS_ALLPOSTMESSAGE;
            if ((queue_status & queue_mask) == 0)
            {
                continue;
            }

            if (remove)
            {
                this->untrack_queued_message(msg);
                message_queue.erase(it);
                this->publish_client_thread_info();
            }

            return msg;
        }

        return std::nullopt;
    }

    std::optional<emulator_thread::queued_message> emulator_thread::select_pending_message(windows_emulator& win_emu, hwnd hwnd_filter,
                                                                                           UINT filter_min, UINT filter_max,
                                                                                           UINT queue_mask, bool remove)
    {
        if (auto queued_message = this->peek_queued_message(win_emu.process, hwnd_filter, filter_min, filter_max, queue_mask, remove))
        {
            return queued_message;
        }

        if ((queue_mask & QS_PAINT) && message_matches_filter(WM_PAINT, filter_min, filter_max))
        {
            for (auto& [index, win] : win_emu.process.windows)
            {
                (void)index;
                if (win.thread_id != this->id || (!win.update_pending && !win.internal_paint_pending) ||
                    !win_emu.process.is_window_effectively_visible(win.handle))
                {
                    continue;
                }

                if (hwnd_filter == static_cast<hwnd>(-1))
                {
                    continue;
                }
                if (hwnd_filter != 0 && !window_matches_filter(win_emu.process, win.handle, hwnd_filter))
                {
                    continue;
                }

                win.internal_paint_pending = false;
                const msg paint{
                    .window = win.handle,
                    .message = WM_PAINT,
                    .wParam = 0,
                    .lParam = 0,
                    .time = get_current_message_time(win_emu.clock()),
                    .pt = {.x = win_emu.process.cursor_x, .y = win_emu.process.cursor_y},
                };
                return queued_message{paint, true};
            }
        }

        if ((queue_mask & QS_TIMER) && this->synthesize_due_user_timer(win_emu, hwnd_filter, filter_min, filter_max))
        {
            return this->peek_queued_message(win_emu.process, hwnd_filter, filter_min, filter_max, queue_mask, remove);
        }

        return std::nullopt;
    }

    bool emulator_thread::has_pending_message(windows_emulator& win_emu, hwnd hwnd_filter, UINT filter_min, UINT filter_max)
    {
        return this->select_pending_message(win_emu, hwnd_filter, filter_min, filter_max, get_message_retrieval_mask(0), false).has_value();
    }

    std::optional<msg> emulator_thread::peek_pending_message(windows_emulator& win_emu, hwnd hwnd_filter, UINT filter_min, UINT filter_max,
                                                             message_retrieval_mode mode)
    {
        return this->peek_pending_message(win_emu, hwnd_filter, filter_min, filter_max, 0, mode);
    }

    std::optional<msg> emulator_thread::peek_pending_message(windows_emulator& win_emu, hwnd hwnd_filter, UINT filter_min, UINT filter_max,
                                                             UINT queue_mask, message_retrieval_mode mode)
    {
        const auto mask = get_message_retrieval_mask(queue_mask);
        const bool remove = mode != message_retrieval_mode::peek;
        const auto message = this->select_pending_message(win_emu, hwnd_filter, filter_min, filter_max, mask, remove);
        this->acknowledge_message_retrieval_changes(filter_min, filter_max, queue_mask);

        // Native Windows keeps this token through dispatch, but invalidates it on the next removal,
        // except when GetMessage retrieves WM_QUIT.
        if (message && remove && !(mode == message_retrieval_mode::get && message->message == WM_QUIT))
        {
            this->last_raw_input_.reset();
            if (message->generated && message->message == WM_INPUT)
            {
                const auto input = this->queued_raw_inputs_.extract(message->lParam);
                if (input)
                {
                    this->last_raw_input_ = retrieved_raw_input{.token = input.key(), .payload = input.mapped()};
                }
            }
        }

        return message;
    }

    bool emulator_thread::can_coalesce_message(const msg& msg) const
    {
        if (message_queue.empty())
        {
            return false;
        }

        const auto& tail_msg = message_queue.back();
        if (!tail_msg.generated || tail_msg.message != msg.message || tail_msg.window != msg.window)
        {
            return false;
        }

        switch (msg.message)
        {
        case WM_MOUSEMOVE:
        case WM_NCMOUSEMOVE:
            return true;

        case WM_TIMER:
        case WM_SYSTIMER:
            return tail_msg.wParam == msg.wParam && tail_msg.lParam == msg.lParam;

        default:
            return false;
        }
    }

    emulator_thread::queued_message* emulator_thread::pending_hit_test()
    {
        if ((this->message_queue_status_bits & QS_MOUSEBUTTON) == 0)
        {
            return nullptr;
        }
        for (auto& entry : this->message_queue)
        {
            if (entry.hit_test != hit_test_state::none)
            {
                return &entry;
            }
        }
        return nullptr;
    }

    void emulator_thread::post_message(windows_emulator& win_emu, msg msg, const bool generated)
    {
        msg.time = get_current_message_time(win_emu.clock());
        msg.pt = {.x = win_emu.process.cursor_x, .y = win_emu.process.cursor_y};
        const queued_message entry{msg, generated};
        const auto bits = get_message_queue_status_bits(entry);

        if (generated && this->can_coalesce_message(msg))
        {
            message_queue.back() = entry;
            this->mark_queue_status_changed(bits);
            return;
        }

        for_each_queue_status_bit(bits, [this](const uint32_t /*bit*/, const size_t index) { //
            ++this->message_queue_status_bit_counts[index];
        });

        this->message_queue_status_bits |= bits;
        message_queue.push_back(entry);
        this->mark_queue_status_changed(bits);
        win_emu.wake_idle_vcpu();
    }

    void emulator_thread::post_raw_input(windows_emulator& win_emu, const hwnd window, const uint32_t token,
                                         const raw_input_payload& payload)
    {
        if (this->is_terminated() || (this->last_raw_input_ && this->last_raw_input_->token == token))
        {
            return;
        }

        if (this->queued_raw_inputs_.try_emplace(token, payload).second)
        {
            this->post_message(win_emu, {.window = window, .message = WM_INPUT, .wParam = RIM_INPUT, .lParam = token}, true);
        }
    }

    const raw_input_payload* emulator_thread::find_raw_input(const emulator_pointer token) const
    {
        if (this->last_raw_input_ && this->last_raw_input_->token == token)
        {
            return &this->last_raw_input_->payload;
        }

        const auto input = this->queued_raw_inputs_.find(token);
        return input != this->queued_raw_inputs_.end() ? &input->second : nullptr;
    }

    void emulator_thread::clear_raw_input()
    {
        this->queued_raw_inputs_.clear();
        this->last_raw_input_.reset();
    }

    void emulator_thread::set_active_window(const hwnd window, const bool update_focus)
    {
        this->active_window = window;
        if (update_focus)
        {
            this->focus_window = window;
        }

        // Windows gives this thread's queue the foreground as soon as the host activates (xxxSetForegroundWindow2), so a
        // window the thread activates itself before reading its messages keeps it.
        if (window != 0 && this->pending_input_activation != 0)
        {
            this->pending_input_activation = window;
        }

        this->publish_client_thread_info();
    }

    void emulator_thread::set_focus_window(const hwnd window)
    {
        this->focus_window = window;
        this->publish_client_thread_info();
    }

    const user_thread_hook* emulator_thread::newest_hook(const int hook_id) const
    {
        for (const auto& hook : this->thread_hooks | std::views::reverse)
        {
            if (hook.id == hook_id && !hook.destroyed)
            {
                return &hook;
            }
        }

        return nullptr;
    }

    bool emulator_thread::chains_hooks(const int hook_id) const
    {
        return std::ranges::find(this->thread_hooks, hook_id, &user_thread_hook::id) != this->thread_hooks.end();
    }

    const user_thread_hook* emulator_thread::find_hook(const uint64_t handle) const
    {
        const auto it = std::ranges::find(this->thread_hooks, handle, &user_thread_hook::handle);
        return it != this->thread_hooks.end() ? &*it : nullptr;
    }

    const user_thread_hook* emulator_thread::next_older_hook(const user_thread_hook& hook) const
    {
        const std::span older(this->thread_hooks.data(), static_cast<size_t>(&hook - this->thread_hooks.data()));
        for (const auto& candidate : older | std::views::reverse)
        {
            if (candidate.id == hook.id && !candidate.destroyed)
            {
                return &candidate;
            }
        }

        return nullptr;
    }

    bool emulator_thread::runs_hook(const uint64_t handle) const
    {
        return std::ranges::find(this->running_hooks, handle, &running_hook::handle) != this->running_hooks.end();
    }

    void emulator_thread::publish_hook_flags() const
    {
        if (!this->teb64)
        {
            return;
        }

        ULONG flags = 0;
        for (const auto& hook : this->thread_hooks)
        {
            if (hook.id == k_wh_msgfilter && !hook.destroyed)
            {
                flags |= 1u << (hook.id + 1);
            }
        }

        this->teb64->field<ULONG>(offsetof(TEB64, Win32ClientInfo) + k_client_info_fs_hooks_offset).write(flags);
    }

    void emulator_thread::destroy_hook(const uint64_t handle)
    {
        const auto hook = std::ranges::find(this->thread_hooks, handle, &user_thread_hook::handle);
        if (hook == this->thread_hooks.end())
        {
            return;
        }

        // A hook whose procedure is running stays in its chain until the procedure returns, so that CallNextHookEx still
        // continues from it.
        if (this->runs_hook(handle))
        {
            hook->destroyed = true;
        }
        else
        {
            this->thread_hooks.erase(hook);
        }

        this->publish_hook_flags();
    }

    void emulator_thread::erase_destroyed_hook(const uint64_t handle)
    {
        if (this->runs_hook(handle))
        {
            return;
        }

        std::erase_if(this->thread_hooks, [&](const user_thread_hook& hook) { return hook.destroyed && hook.handle == handle; });
    }

    void emulator_thread::destroy_hooks_installed_by(const uint32_t installer)
    {
        std::vector<uint64_t> handles{};
        for (const auto& hook : this->thread_hooks)
        {
            if (hook.installer == installer && !hook.destroyed)
            {
                handles.push_back(hook.handle);
            }
        }

        for (const auto handle : handles)
        {
            this->destroy_hook(handle);
        }
    }

    void emulator_thread::forget_window(const hwnd window)
    {
        if (this->active_window == window)
        {
            this->active_window = 0;
        }

        if (this->focus_window == window)
        {
            this->focus_window = 0;
        }

        if (this->pending_input_activation == window)
        {
            this->pending_input_activation = 0;
        }

        this->publish_client_thread_info();
    }

    void emulator_thread::mark_queue_status_changed(const uint32_t bits)
    {
        this->queue_status_changed_bits |= bits;
        this->publish_client_thread_info();
    }

    void emulator_thread::clear_queue_status_changed(const uint32_t bits)
    {
        this->queue_status_changed_bits &= ~bits;
        this->publish_client_thread_info();
    }

    void emulator_thread::publish_client_thread_info() const
    {
        if (!this->client_thread_info)
        {
            return;
        }

        this->client_thread_info->access([&](USER_CLIENTTHREADINFO& info) {
            info.flags = (info.flags & ~k_client_thread_info_sending_message) |
                         (this->active_sent_messages.empty() ? 0 : k_client_thread_info_sending_message);
            info.change_bits = this->queue_status_changed_bits;
            info.wake_bits = this->message_queue_status_bits | (this->pending_sent_messages.empty() ? 0 : QS_SENDMESSAGE);
            // TODO: Keep this zero until the client queue bits reflect pending paint and due timers. With a recent
            // GetTickCount value, user32 can skip the PeekMessage syscall that synthesizes those messages. A timer
            // can also become due while the guest is running, so armed timers need a way to force a queue scan.
            info.last_message_read = 0;
            info.focus_window = this->focus_window;
            info.active_window = this->active_window;
        });
    }

    void emulator_thread::remove_window_messages(const hwnd window)
    {
        for (auto it = this->message_queue.begin(); it != this->message_queue.end();)
        {
            if (it->window != window)
            {
                ++it;
                continue;
            }

            if (it->generated && it->message == WM_INPUT)
            {
                this->queued_raw_inputs_.erase(it->lParam);
            }

            this->untrack_queued_message(*it);
            it = this->message_queue.erase(it);
            this->publish_client_thread_info();
        }
    }

    bool emulator_thread::is_terminated() const
    {
        return this->exit_status.has_value();
    }

    bool emulator_thread::can_be_deleted(const vcpu_context* unloading_vcpu) const
    {
        const auto loaded = this->last_vcpu && this->last_vcpu != unloading_vcpu && this->last_vcpu->active_thread == this;
        return this->ref_count == 0 && this->is_terminated() && !loaded && !this->registers_in_transit &&
               this->pending_register_accesses == 0;
    }

    bool emulator_thread::deleter(emulator_thread& t)
    {
        return ref_counted_object::deleter(t) && t.can_be_deleted();
    }

    bool emulator_thread::is_thread_ready(windows_emulator& win_emu)
    {
        if (this->is_terminated() || this->suspended > 0)
        {
            return false;
        }

        if (const auto* wait = this->current_sent_message_wait())
        {
            return wait->result.has_value() || !this->pending_sent_messages.empty();
        }

        // An alertable wait takes a pending user-mode alert before it looks at anything else, a queued user APC included: one
        // that starts with the alert pending, or that starts over once its thread resumes from a suspension
        // (KeWaitForSingleObject, KeRemoveQueueEx; 19041 on the host). A user APC queued during the wait ended it first.
        if (this->has_wait_alert() && !this->user_apc_ended_wait && this->is_in_alertable_wait())
        {
            this->consume_wait_alert();
            this->end_wait_with_alert();
            return true;
        }

        auto& process = win_emu.process;
        auto& clock = win_emu.clock();

        const auto complete_if_timed_out = [&](const NTSTATUS status) {
            if (!this->is_await_time_over(clock) || this->has_pending_alertable_apc())
            {
                return false;
            }

            this->mark_as_ready(status);
            return true;
        };

        if (this->waiting_for_alert)
        {
            if (this->alerted)
            {
                this->mark_as_ready(STATUS_ALERTED);
                return true;
            }

            return complete_if_timed_out(STATUS_TIMEOUT);
        }

        if (this->await_input_idle)
        {
            const auto* manager = win_emu.processes();
            const auto status = manager ? manager->poll_exit_status(managed_process{*this->await_input_idle})
                                        : process_exit_status_result{.error = process_error::invalid_process};
            if (const auto result = this->input_idle_result(status))
            {
                this->mark_as_ready(*result);
                return true;
            }
            return complete_if_timed_out(STATUS_TIMEOUT);
        }

        if (this->await_msg_mask.has_value() || !this->await_objects.empty())
        {
            bool all_signaled = this->await_objects.empty();

            if (!this->await_objects.empty())
            {
                all_signaled = true;
                this->await_object_cache.resize(this->await_objects.size());
                for (uint32_t i = 0; i < this->await_objects.size(); ++i)
                {
                    const auto& obj = this->await_objects[i];

                    const auto state = observe_cached_object_signal(win_emu, obj, this->await_object_cache[i], this->id);
                    const auto signaled = state != wait_state::not_signaled;
                    all_signaled &= signaled;

                    if (signaled && this->await_any)
                    {
                        const auto consumed_state = consume_object_signal(win_emu, obj, this->id);
                        if (!consumed_state.has_value())
                        {
                            // A shared object another process took between observing and taking it. It is not ours,
                            // so the wait goes on instead of ending the emulator.
                            all_signaled = false;
                            continue;
                        }

                        this->satisfy_object_wait(i, *consumed_state == wait_state::abandoned);
                        return true;
                    }
                }
            }

            bool message_ready = false;
            if (this->await_msg_mask.has_value())
            {
                const auto current_message_bits = this->get_message_queue_status(win_emu);
                auto eligible = this->await_msg_mode == message_wait_mode::changed ? 0u : current_message_bits;
                if (this->await_msg_mode != message_wait_mode::current)
                {
                    eligible |= this->queue_status_changed_bits;
                }
                message_ready = (eligible & *this->await_msg_mask) != 0;
            }

            if (this->await_msg_mask.has_value() && message_ready && (this->await_any || this->await_objects.empty()))
            {
                const auto status =
                    this->await_msg_ready_status.value_or(static_cast<NTSTATUS>(STATUS_WAIT_0 + this->await_objects.size()));
                this->mark_as_ready(status);
                return true;
            }

            if (!this->await_any && all_signaled && (!this->await_msg_mask.has_value() || message_ready))
            {
                // What was taken is always a prefix of the objects, so a count describes it, and a wait names at most
                // MAXIMUM_WAIT_OBJECTS of them, so one bit each records which came back abandoned.
                size_t consumed = 0;
                uint64_t abandoned_mask = 0;

                for (; consumed < this->await_objects.size(); ++consumed)
                {
                    const auto consumed_state = consume_object_signal(win_emu, this->await_objects[consumed], this->id);
                    if (!consumed_state.has_value())
                    {
                        break;
                    }

                    if (*consumed_state == wait_state::abandoned)
                    {
                        abandoned_mask |= uint64_t{1} << consumed;
                    }
                }

                const auto was_abandoned = [&](const size_t index) { return (abandoned_mask & (uint64_t{1} << index)) != 0; };

                if (consumed != this->await_objects.size())
                {
                    for (size_t i = 0; i < consumed; ++i)
                    {
                        release_consumed_signal(win_emu, this->await_objects[i], this->id,
                                                was_abandoned(i) ? wait_state::abandoned : wait_state::signaled);
                    }

                    return complete_if_timed_out(STATUS_TIMEOUT);
                }

                // The status describes what was taken here: an owner that died between the two passes turns a take
                // into an abandoned one the observing pass did not see.
                const auto first_abandoned = std::countr_zero(abandoned_mask);
                this->mark_as_ready(abandoned_mask != 0 ? (STATUS_ABANDONED_WAIT_0 + first_abandoned) : STATUS_SUCCESS);
                return true;
            }

            if (complete_if_timed_out(STATUS_TIMEOUT))
            {
                return true;
            }

            if (this->await_msg_mask && !message_ready && win_emu.processes())
            {
                win_emu.processes()->notify_input_idle();
            }
            this->link_object_wait(win_emu);
            return false;
        }

        if (this->await_console_io)
        {
            return false;
        }

        if (this->await_file_io)
        {
            const auto status = this->memory_ptr->read_memory<NTSTATUS>(*this->await_file_io);
            if (status == STATUS_PENDING)
            {
                return false;
            }
            this->mark_as_ready(status);
            return true;
        }

        if (this->await_time.has_value())
        {
            return complete_if_timed_out(STATUS_SUCCESS);
        }

        if (this->await_host_condition)
        {
            // Cooperative host wait (e.g. a GPU-bridge semaphore wait): ready when the predicate signals,
            // otherwise stay parked.
            if (this->await_host_condition())
            {
                this->mark_as_ready(STATUS_SUCCESS);
                return true;
            }

            return complete_if_timed_out(STATUS_TIMEOUT);
        }

        if (this->awaits_restored_host_condition)
        {
            return false;
        }

        if (this->await_debug_event.has_value())
        {
            const auto wait = *this->await_debug_event;
            if (deliver_debug_event(win_emu, wait.debug_object, wait.state_change))
            {
                this->mark_as_ready(STATUS_SUCCESS);
                return true;
            }

            constexpr auto infinite = std::chrono::steady_clock::time_point::min();
            if (wait.timeout.has_value() && wait.timeout.value() != infinite && wait.timeout.value() < clock.steady_now())
            {
                this->mark_as_ready(STATUS_TIMEOUT);
                return true;
            }

            return false;
        }

        if (this->await_io_completion.has_value())
        {
            auto timeout_expired = [&](const pending_io_completion_wait& wait) {
                constexpr auto infinite = std::chrono::steady_clock::time_point::min();
                return wait.timeout.has_value() && wait.timeout.value() != infinite && wait.timeout.value() < clock.steady_now();
            };

            auto& wait = *this->await_io_completion;
            auto* completion =
                process.io_completions.get_cached(wait.io_completion, wait.io_completion_object, wait.io_completion_generation);
            if (!completion)
            {
                this->mark_as_ready(STATUS_INVALID_HANDLE);
                return true;
            }

            // A packet queued while the thread waits is handed to it at once (io_completion_wait::insert), and signaled wait
            // packets are queued every scheduler pass. The port keeps a packet only when no waiter could take it then, as
            // when this one was suspended.
            if (completion->queue.empty())
            {
                if (timeout_expired(wait) && !this->has_pending_alertable_apc())
                {
                    if (wait.worker_factory && !worker_factory_support::end_worker_wait_by_timeout(win_emu, *this, wait))
                    {
                        return false;
                    }

                    // NtRemoveIoCompletionEx stores the count of KeRemoveQueueEx's one entry, STATUS_TIMEOUT, under try;
                    // NtWaitForWorkViaWorkerFactory stores its count only when it succeeds (19041).
                    auto status = STATUS_SUCCESS;
                    if (wait.type == io_completion_wait_type::remove_multiple && !wait.worker_factory)
                    {
                        status = io_completion_wait::write_status_entry_count(win_emu.memory, this, wait.entries_removed_ptr);
                    }

                    this->mark_as_ready(status == STATUS_SUCCESS ? STATUS_TIMEOUT : status);
                    return true;
                }

                return false;
            }

            // The thread's KeRemoveQueueEx takes what is queued before the thread is back in the port's wait list, so a packet
            // that taking one queues (the next worker factory release) is not handed to this thread too. The kernel copies the
            // packets out after taking them.
            std::erase(completion->waiters, this->id);
            if (wait.type == io_completion_wait_type::remove_single)
            {
                io_completion_message message{};
                if (!io_completion_wait::dequeue_io_completion_message(win_emu, wait.io_completion, message, wait.worker_factory))
                {
                    return false;
                }

                this->mark_as_ready(io_completion_wait::write_message(win_emu.memory, this, wait.key_context_ptr, wait.apc_context_ptr,
                                                                      wait.io_status_block_ptr, message));
                return true;
            }

            if (wait.type == io_completion_wait_type::remove_multiple)
            {
                const auto messages =
                    io_completion_wait::dequeue_io_completion_entries(win_emu, wait.io_completion, wait.max_entries, wait.worker_factory);
                if (messages.empty())
                {
                    return false;
                }

                this->mark_as_ready(io_completion_wait::write_entries(win_emu.memory, this, wait.completion_entries_ptr,
                                                                      wait.entries_removed_ptr, messages));
                return true;
            }

            this->mark_as_ready(STATUS_INVALID_PARAMETER);
            return true;
        }

        if (this->await_msg.has_value())
        {
            const auto* click = this->pending_hit_test();
            if (!this->pending_sent_messages.empty() || (click && click->hit_test == hit_test_state::pending))
            {
                return false;
            }

            // xxxRealInternalGetMessage runs the queue's events before it picks a message, so neither the wait's filter
            // nor a WH_GETMESSAGE hook, which only sees the picked message, holds the activation back.
            win_emu.apply_input_activation(*this);

            if (this->newest_hook(k_wh_getmessage))
            {
                return false;
            }

            if (const auto m = this->peek_pending_message(win_emu, this->await_msg->hwnd_filter, this->await_msg->filter_min,
                                                          this->await_msg->filter_max, message_retrieval_mode::get))
            {
                this->await_msg->message.write(*m);
                this->record_current_message(*m);

                uint64_t active_handle = 0;
                uint64_t active_window_ptr = 0;
                if (const auto* win = process.windows.get(m->window))
                {
                    active_handle = win->handle;
                    active_window_ptr = win->guest.value();
                }

                if (this->teb64)
                {
                    set_cached_window(*this->teb64, active_handle, active_window_ptr);
                }

                this->mark_as_ready(m->message != WM_QUIT ? TRUE : FALSE);
                return true;
            }

            if (auto* manager = win_emu.processes())
            {
                manager->notify_input_idle();
            }
            return false;
        }

        return true;
    }

    bool emulator_thread::is_parked(const std::chrono::steady_clock::time_point now, const process_context& process) const
    {
        constexpr auto infinite = std::chrono::steady_clock::time_point::min();
        const auto is_due = [&](const std::optional<std::chrono::steady_clock::time_point>& due_time) {
            return due_time.has_value() && *due_time != infinite && *due_time < now;
        };

        // switch_to_thread runs a thread with an APC to deliver or a message hook to call, whatever it waits for, and
        // is_thread_ready ends an alertable wait whose alert is pending first.
        if (this->message_wait_return_register.has_value() || this->has_pending_alertable_apc() ||
            (this->has_wait_alert() && !this->user_apc_ended_wait && this->is_in_alertable_wait()))
        {
            return false;
        }

        // The waits in the order is_thread_ready checks them.
        if (this->waiting_for_alert)
        {
            return !this->alerted && !is_due(this->await_time);
        }

        if (this->await_msg_mask.has_value() || this->await_file_io.has_value() || this->await_input_idle.has_value())
        {
            return false;
        }

        if (!this->await_objects.empty())
        {
            const auto on_every_list = this->await_object_lists.size() == this->await_objects.size() &&
                                       std::ranges::none_of(this->await_object_lists, [](const object_wait_list* list) { return !list; });
            return on_every_list && !is_due(this->await_time);
        }

        if (this->await_time.has_value())
        {
            return !is_due(this->await_time);
        }

        if (this->await_host_condition || this->awaits_restored_host_condition || this->await_debug_event.has_value() ||
            !this->await_io_completion.has_value())
        {
            return false;
        }

        // The port as the last check found it: closing any port since has moved its store's generation.
        const auto& wait = *this->await_io_completion;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
        const auto* completion = static_cast<const io_completion*>(wait.io_completion_object);
        return completion && wait.io_completion_generation == process.io_completions.generation() && completion->queue.empty() &&
               !is_due(wait.timeout);
    }

    bool emulator_thread::try_unwait(windows_emulator& win_emu, const ref_counted_object& object)
    {
        if (this->is_terminated() || this->suspended > 0)
        {
            return false;
        }

        const auto refers_to_object = [&](const object_reference& ref) { return win_emu.process.get_object(ref) == &object; };
        const auto awaited = std::ranges::find_if(this->await_objects, refers_to_object);
        if (awaited == this->await_objects.end() || observe_object_signal(win_emu, *awaited, this->id) == wait_state::not_signaled)
        {
            return false;
        }

        return !this->ends_on_one_object() || this->is_thread_ready(win_emu);
    }

    void emulator_thread::link_object_wait(windows_emulator& win_emu)
    {
        for (auto i = this->await_objects.size(); i < this->await_object_lists.size(); ++i)
        {
            if (auto* list = this->await_object_lists[i])
            {
                list->unlink(*this, static_cast<uint32_t>(i));
            }
        }

        if (this->user_apc_ended_wait)
        {
            this->unlink_object_wait();
            return;
        }

        auto& process = win_emu.process;
        this->await_object_cache.resize(this->await_objects.size());
        this->await_object_lists.resize(this->await_objects.size());

        for (uint32_t i = 0; i < this->await_objects.size(); ++i)
        {
            const auto& ref = this->await_objects[i];
            auto& cached = this->await_object_cache[i];
            if (!(cached.reference == ref))
            {
                cached = {.reference = ref};
            }

            object_wait_list* list = nullptr;
            if (!ref.is_pseudo())
            {
                switch (ref.object_type())
                {
                case handle_types::event:
                    if (auto* e = process.events.get_cached(ref, cached.object, cached.generation); e && !e->shared)
                    {
                        list = &e->waiters;
                    }
                    break;

                case handle_types::semaphore:
                    if (auto* s = process.semaphores.get_cached(ref, cached.object, cached.generation))
                    {
                        list = &s->waiters;
                    }
                    break;

                case handle_types::mutant:
                    if (auto* m = process.mutants.get_cached(ref, cached.object, cached.generation); m && !m->shared)
                    {
                        list = &m->waiters;
                    }
                    break;

                default:
                    break;
                }
            }

            auto* linked = this->await_object_lists[i];
            if (linked == list)
            {
                continue;
            }

            if (linked)
            {
                linked->unlink(*this, i);
            }

            if (list)
            {
                list->link(*this, i);
            }
        }
    }

    void emulator_thread::unlink_object_wait()
    {
        for (uint32_t i = 0; i < this->await_object_lists.size(); ++i)
        {
            if (auto* list = this->await_object_lists[i])
            {
                list->unlink(*this, i);
            }
        }

        this->await_object_lists.clear();
    }

    void emulator_thread::satisfy_object_wait(const uint32_t index, const bool abandoned)
    {
        this->mark_as_ready(static_cast<NTSTATUS>((abandoned ? STATUS_ABANDONED_WAIT_0 : STATUS_WAIT_0) + index));
    }

    void emulator_thread::resume_object_wait(windows_emulator& win_emu)
    {
        if (this->suspended != 0 || this->is_terminated() || this->await_objects.empty() || this->is_await_time_over(win_emu.clock()))
        {
            return;
        }

        this->await_object_cache.resize(this->await_objects.size());
        for (uint32_t i = 0; i < this->await_objects.size(); ++i)
        {
            if (observe_cached_object_signal(win_emu, this->await_objects[i], this->await_object_cache[i], this->id) !=
                wait_state::not_signaled)
            {
                return;
            }
        }

        this->link_object_wait(win_emu);
    }

    void emulator_thread::setup_if_necessary(cpu_interface& emu, const process_context& context)
    {
        if (!this->setup_done)
        {
            this->setup_registers(emu, context);
            this->setup_done = true;

            // Until it runs, a new thread's context is the trap frame KiInitializeContextThread built: EFlags with IF
            // only, and no debug registers.
            if (dynamic_cast<x86_64_cpu*>(&emu))
            {
                this->trap_frame = trap_frame_registers{.eflags = cpu_context::eflags_interrupt};
            }
        }
        if (this->pending_status.has_value())
        {
            context.abi().return_value(emu, static_cast<uint64_t>(*this->pending_status));
            this->pending_status.reset();
        }
    }

    void emulator_thread::setup_registers(cpu_interface& emu, const process_context& context) const
    {
        if (context.is_wow64_process)
        {
            auto* x64 = dynamic_cast<x86_64_cpu*>(&emu);
            if (!x64 || context.native_architecture != windows_guest_architecture::x86_64)
            {
                throw std::invalid_argument("WoW64 thread bootstrap does not match the guest CPU");
            }
            this->setup_wow64_registers(*x64, context);
            return;
        }
        if (!this->teb64 || !this->gs_segment)
        {
            throw std::runtime_error("Missing native thread environment");
        }
        const native_thread_bootstrap bootstrap{
            .stack_base = this->stack_base,
            .stack_size = this->stack_size,
            .teb = this->teb64->value(),
            .start_address = this->start_address,
            .argument = this->argument,
            .rtl_user_thread_start = context.rtl_user_thread_start,
            .ldr_initialize_thunk = context.ldr_initialize_thunk,
            .ntdll_image_base = context.ntdll_image_base,
        };
        context.abi().initialize_native_thread(emu, bootstrap);
    }

    void emulator_thread::setup_wow64_registers(x86_64_cpu& emu, const process_context& context) const
    {
        if (!this->gs_segment)
        {
            throw std::runtime_error("Missing GS segment");
        }

        // Handle WOW64 process setup
        if (context.is_wow64_process && this->wow64_cpu_reserved.has_value())
        {
            // Set up WOW64 context with proper EIP
            this->wow64_cpu_reserved->access([&](WOW64_CPURESERVED& ctx) {
                // Set EIP to RtlUserThreadStart in 32-bit ntdll if available
                if (context.rtl_user_thread_start32.has_value())
                {
                    ctx.Context.Eip = static_cast<uint32_t>(context.rtl_user_thread_start32.value());
                    ctx.Context.Ebx = static_cast<uint32_t>(this->argument);
                }
            });

            // For WOW64, also set FS segment base to point to 32-bit TEB
            // Windows kernel sets both GDT descriptor and FS_BASE MSR during thread creation
            if (this->teb32.has_value())
            {
                emu.set_segment_base(x86_register::fs, this->teb32->value());
            }
        }

        // Native 64-bit process setup
        setup_stack(emu, context, this->stack_base, static_cast<size_t>(this->stack_size));
        emu.set_segment_base(x86_register::gs, this->gs_segment->get_base());

        // Some backends initialise these registers to 0, leaving every floating-point exception unmasked - including the
        // near-ubiquitous inexact/precision condition - so guest code reading the live control word via fnstcw (e.g. the
        // CRT's pow/_except1 path) raises a STATUS_FLOAT_INEXACT_RESULT that never occurs on real Windows.
        emu.reg<uint16_t>(x86_register::fpcw, cpu_context::initial_x87_control);
        emu.reg<uint32_t>(x86_register::mxcsr, cpu_context::initial_mxcsr);
        emu.reg<uint16_t>(x86_register::fptag, cpu_context::x87_stack_empty);
        // KiInitializeContextThread puts a new thread's context, whose EFlags is 0, through KxContextToKframes: its
        // trap frame's EFlags holds IF only. PspInitializeThunkContext hands LdrInitializeThunk that frame as its CONTEXT.
        emu.reg<uint32_t>(x86_register::eflags, cpu_context::eflags_interrupt | cpu_context::eflags_always_one);

        CONTEXT64 ctx{};
        ctx.ContextFlags = CONTEXT64_ALL;

        unalign_stack(emu);
        cpu_context::save(emu, ctx);
        ctx.EFlags = cpu_context::eflags_interrupt;

        ctx.Rip = context.rtl_user_thread_start;
        ctx.Rcx = this->start_address;
        ctx.Rdx = this->argument;

        const auto ctx_obj = allocate_object_on_stack<CONTEXT64>(emu);
        ctx_obj.write(ctx);

        unalign_stack(emu);

        emu.reg(x86_register::rcx, ctx_obj.value());
        emu.reg(x86_register::rdx, context.ntdll_image_base);
        emu.reg(x86_register::rip, context.ldr_initialize_thunk);
    }

    stack_guard_fault emulator_thread::handle_stack_guard_fault(const uint64_t address) const
    {
        const auto stack = find_thread_stack(*this, address);
        if (!stack)
        {
            return stack_guard_fault::outside_stack;
        }

        const auto page = page_align_down(address);
        if (stack->guard_reaches_first_page(page))
        {
            commit_overflowed_stack(*this->memory_ptr, *stack, page);
            return stack_guard_fault::overflow;
        }

        move_stack_guard_below(*this->memory_ptr, *stack, page);
        return stack_guard_fault::grown;
    }

    // Frames written by the emulator grow the stack as a guest access would, except that a guard page whose growth
    // would overflow keeps its guard: STATUS_STACK_OVERFLOW is raised by the guest's next access to it.
    void emulator_thread::grow_stack_for_frame(const uint64_t address, const uint64_t end) const
    {
        auto& memory = *this->memory_ptr;
        const auto stack = find_thread_stack(*this, address);
        if (!stack || address >= end)
        {
            return;
        }

        const auto first_page = page_align_down(address);
        for (auto page = page_align_down(std::min(end, stack->base) - 1); page >= first_page; page -= stack_page_size)
        {
            if (!memory.is_guard_page(page))
            {
                continue;
            }

            if (stack->guard_reaches_first_page(page))
            {
                return;
            }

            memory.release_guard_page(page);
            move_stack_guard_below(memory, *stack, page);
        }
    }

    void emulator_thread::commit_stacks_in_full() const
    {
        auto& memory = *this->memory_ptr;
        if (this->teb64)
        {
            commit_stack_in_full(memory, read_thread_stack<TEB64>(memory, this->teb64->value(), native_stack_guard_size, false));
        }

        if (this->teb32)
        {
            commit_stack_in_full(memory, read_thread_stack<TEB32>(memory, this->teb32->value(), wow64_stack_guard_size, true));
        }

        // While the thread runs on a fiber, its TEB names the fiber's stack and SwitchToFiber keeps the thread's own
        // stack fields elsewhere, so the thread's own stacks are converted through their allocations.
        if (this->stack_base)
        {
            commit_reserved_and_guard_pages(memory, this->stack_base, this->stack_base + this->stack_size);
        }

        if (this->wow64_stack_base && this->wow64_stack_size)
        {
            commit_reserved_and_guard_pages(memory, *this->wow64_stack_base, *this->wow64_stack_base + *this->wow64_stack_size);
        }
    }

    void emulator_thread::refresh_execution_context(cpu_interface& cpu, const uint64_t gdt_base) const
    {
        if (dynamic_cast<arm64_cpu*>(&cpu))
        {
            return;
        }
        auto* x64 = dynamic_cast<x86_64_cpu*>(&cpu);
        if (!x64)
        {
            throw std::invalid_argument("Unsupported Windows thread CPU architecture");
        }
        auto& emu = *x64;
        // Point this vCPU's GDTR at its own per-vCPU GDT. The saved thread context restores whatever
        // GDTR the thread last ran with (possibly another vCPU's GDT), so re-assert it here on every
        // switch. Cheap and keeps each vCPU reading its own descriptors.
        const auto vcpu_gdt_base = gdt_base + emu.index() * GDT_LIMIT;
        emu.load_gdt(vcpu_gdt_base, GDT_LIMIT);

        if (this->teb32.has_value())
        {
            // Refresh this vCPU's WOW64 FS descriptor with this thread's 32-bit TEB base, so a 64<->32
            // transition that reloads FS reads the correct base regardless of which vCPU runs the thread.
            setup_wow64_fs_segment(*this->memory_ptr, this->teb32->value(), vcpu_gdt_base);
        }
    }

    callback_frame::callback_frame() = default;

    callback_frame::callback_frame(callback_id callback_id, std::unique_ptr<completion_state> completion_state)
    {
        this->handler_id = callback_id;
        this->state = std::move(completion_state);
    }

    callback_frame::callback_frame(callback_frame&& obj) noexcept = default;
    callback_frame& callback_frame::operator=(callback_frame&& obj) noexcept = default;

    callback_frame::~callback_frame() = default;

    void callback_frame::save_registers(guest_cpu& cpu)
    {
        if (this->rip != 0 || this->arm64_registers)
        {
            throw std::runtime_error("Attempt to overwrite callback frame register snapshot");
        }

        if (auto* arm64 = dynamic_cast<arm64_cpu*>(&cpu))
        {
            arm64_context context{};
            context.ContextFlags = arm64_context_all;
            cpu_context::save(*arm64, context);
            this->arm64_registers = context;
            return;
        }

        auto& emu = dynamic_cast<x86_64_cpu&>(cpu);

        this->rip = emu.reg(x86_register::rip);
        this->rbp = emu.reg(x86_register::rbp);
        this->rdi = emu.reg(x86_register::rdi);
        this->rsi = emu.reg(x86_register::rsi);
        this->rsp = emu.reg(x86_register::rsp);
        this->r10 = emu.reg(x86_register::r10);
        this->r11 = emu.reg(x86_register::r11);
        this->r12 = emu.reg(x86_register::r12);
        this->r13 = emu.reg(x86_register::r13);
        this->r14 = emu.reg(x86_register::r14);
        this->r15 = emu.reg(x86_register::r15);
        this->rax = emu.reg(x86_register::rax);
        this->rbx = emu.reg(x86_register::rbx);
        this->rcx = emu.reg(x86_register::rcx);
        this->rdx = emu.reg(x86_register::rdx);
        this->r8 = emu.reg(x86_register::r8);
        this->r9 = emu.reg(x86_register::r9);
        this->cs = emu.reg<uint16_t>(x86_register::cs);
        this->ss = emu.reg<uint16_t>(x86_register::ss);
        this->ds = emu.reg<uint16_t>(x86_register::ds);
        this->es = emu.reg<uint16_t>(x86_register::es);
        this->fs = emu.reg<uint16_t>(x86_register::fs);
        this->gs = emu.reg<uint16_t>(x86_register::gs);
    }

    void callback_frame::restore_registers(guest_cpu& cpu) const
    {
        if (auto* arm64 = dynamic_cast<arm64_cpu*>(&cpu))
        {
            if (!this->arm64_registers)
            {
                throw std::runtime_error("Attempt to restore registers from an uninitialized callback frame");
            }

            cpu_context::restore(*arm64, *this->arm64_registers);
            return;
        }

        if (this->rip == 0)
        {
            throw std::runtime_error("Attempt to restore registers from an uninitialized callback frame");
        }

        auto& emu = dynamic_cast<x86_64_cpu&>(cpu);

        emu.reg<uint16_t>(x86_register::cs, this->cs);
        emu.reg<uint16_t>(x86_register::ss, this->ss);
        emu.reg<uint16_t>(x86_register::ds, this->ds);
        emu.reg<uint16_t>(x86_register::es, this->es);
        emu.reg<uint16_t>(x86_register::fs, this->fs);
        emu.reg<uint16_t>(x86_register::gs, this->gs);
        emu.reg(x86_register::rip, this->rip);
        emu.reg(x86_register::rbp, this->rbp);
        emu.reg(x86_register::rdi, this->rdi);
        emu.reg(x86_register::rsi, this->rsi);
        emu.reg(x86_register::rsp, this->rsp);
        emu.reg(x86_register::r10, this->r10);
        emu.reg(x86_register::r11, this->r11);
        emu.reg(x86_register::r12, this->r12);
        emu.reg(x86_register::r13, this->r13);
        emu.reg(x86_register::r14, this->r14);
        emu.reg(x86_register::r15, this->r15);
        emu.reg(x86_register::rax, this->rax);
        emu.reg(x86_register::rbx, this->rbx);
        emu.reg(x86_register::rcx, this->rcx);
        emu.reg(x86_register::rdx, this->rdx);
        emu.reg(x86_register::r8, this->r8);
        emu.reg(x86_register::r9, this->r9);
    }

    void callback_frame::serialize(utils::buffer_serializer& buffer) const
    {
        buffer.write(this->handler_id);
        buffer.write(this->rip);
        buffer.write(this->rbp);
        buffer.write(this->rdi);
        buffer.write(this->rsi);
        buffer.write(this->rsp);
        buffer.write(this->r10);
        buffer.write(this->r11);
        buffer.write(this->r12);
        buffer.write(this->r13);
        buffer.write(this->r14);
        buffer.write(this->r15);
        buffer.write(this->rax);
        buffer.write(this->rbx);
        buffer.write(this->rcx);
        buffer.write(this->rdx);
        buffer.write(this->r8);
        buffer.write(this->r9);
        buffer.write(this->cs);
        buffer.write(this->ss);
        buffer.write(this->ds);
        buffer.write(this->es);
        buffer.write(this->fs);
        buffer.write(this->gs);
        buffer.write_optional(this->arm64_registers);
        buffer.write(this->trap_stack_pointer);

        buffer.write(static_cast<bool>(this->state));
        if (this->state)
        {
            buffer.write(*this->state);
        }
    }

    void callback_frame::deserialize(utils::buffer_deserializer& buffer)
    {
        buffer.read(this->handler_id);
        buffer.read(this->rip);
        buffer.read(this->rbp);
        buffer.read(this->rdi);
        buffer.read(this->rsi);
        buffer.read(this->rsp);
        buffer.read(this->r10);
        buffer.read(this->r11);
        buffer.read(this->r12);
        buffer.read(this->r13);
        buffer.read(this->r14);
        buffer.read(this->r15);
        buffer.read(this->rax);
        buffer.read(this->rbx);
        buffer.read(this->rcx);
        buffer.read(this->rdx);
        buffer.read(this->r8);
        buffer.read(this->r9);
        buffer.read(this->cs);
        buffer.read(this->ss);
        buffer.read(this->ds);
        buffer.read(this->es);
        buffer.read(this->fs);
        buffer.read(this->gs);
        buffer.read_optional(this->arm64_registers);
        buffer.read(this->trap_stack_pointer);

        bool has_state{};
        buffer.read(has_state);

        if (has_state)
        {
            this->state = syscall_dispatcher::create_completion_state(this->handler_id);
            if (!this->state)
            {
                throw std::runtime_error(
                    "Serialized data indicates a completion state is present, but state creation failed for this callback id");
            }
            buffer.read(*this->state);
        }
    }

} // namespace sogen
