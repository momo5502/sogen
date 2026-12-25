#include "std_include.hpp"
#include "io_completion_wait.hpp"
#include "windows_emulator.hpp"
#include "worker_factory_support.hpp"
#include "syscall_utils.hpp"

namespace sogen
{
    namespace io_completion_wait
    {
        namespace
        {
            bool is_wait_completion_target_signaled(windows_emulator& win_emu, const object_reference& target)
            {
                auto& process = win_emu.process;
                const auto type = target.object_type();

                if (target.is_pseudo())
                {
                    if (type == handle_types::process)
                    {
                        return target.pseudo == GUEST_PROCESS_HANDLE && process.exit_status.has_value();
                    }

                    if (type == handle_types::file)
                    {
                        return target.pseudo == STDIN_HANDLE ? win_emu.console().input_available() : true;
                    }

                    return false;
                }

                switch (type)
                {
                case handle_types::process: {
                    const auto* entry = process.processes.get_by_index(target.index);
                    if (!entry || !entry->process || !win_emu.processes())
                    {
                        return false;
                    }
                    const auto status = win_emu.processes()->exit_status(entry->process);
                    return status && status.status.has_value();
                }
                case handle_types::managed_thread: {
                    const auto* entry = process.managed_threads.get_by_index(target.index);
                    if (!entry || !win_emu.processes())
                    {
                        return false;
                    }
                    const auto status = win_emu.processes()->exit_status(entry->process);
                    return status && status.status.has_value();
                }

                case handle_types::event: {
                    const auto* e = process.events.get_by_index(target.index);
                    return e && e->is_signaled();
                }
                case handle_types::thread: {
                    const auto* thread = process.threads.get_by_index(target.index);
                    return thread && thread->is_terminated();
                }

                case handle_types::semaphore: {
                    const auto* semaphore = process.semaphores.get_by_index(target.index);
                    return semaphore && semaphore->current_count > 0;
                }

                case handle_types::port: {
                    const auto* port = process.ports.get_by_index(target.index);
                    return port != nullptr && port->has_pending_reply();
                }

                case handle_types::mutant: {
                    const auto* mutant = process.mutants.get_by_index(target.index);
                    return mutant && !mutant->is_locked();
                }

                case handle_types::timer: {
                    auto* entry = process.timers.get_by_index(target.index);
                    return entry && entry->is_signaled(win_emu.clock());
                }

                default:
                    return false;
                }
            }

            // Delivering a wait-completion-packet completion is a satisfied wait, so it must consume the
            // target's signal exactly like NtWaitForSingleObject would: an auto-reset event resets and a
            // semaphore decrements. Without this, an edge-triggered target stays signaled and floods the
            // completion port with spurious packets (e.g. a games's async scheduler busy-spins forever).
            // False when the signal was gone: a shared event can be taken by a thread of another process between the
            // check and the take, and that one signal must satisfy only one wait.
            bool consume_wait_completion_target(process_context& process, const object_reference& target)
            {
                if (target.is_pseudo())
                {
                    return true;
                }

                switch (target.object_type())
                {
                case handle_types::event: {
                    auto* entry = process.events.get_by_index(target.index);
                    return entry && entry->try_acquire();
                }

                case handle_types::semaphore: {
                    auto* semaphore = process.semaphores.get_by_index(target.index);
                    return semaphore && semaphore->try_lock();
                }

                case handle_types::timer: {
                    if (auto* entry = process.timers.get_by_index(target.index))
                    {
                        entry->consume_signal();
                    }
                    return true;
                }

                default:
                    // process/thread are terminal; ports and mutants are left
                    // untouched (a wait packet does not take mutant ownership).
                    return true;
                }
            }

            // Every scheduler pass checks the armed packets, so a packet keeps its target's object and looks it up in the store
            // again only once the store's generation has moved.
            template <handle_types::type Type, typename T>
            T* wait_packet_target(handle_store<Type, T>& store, wait_completion_packet& wait_packet)
            {
                return store.get_cached(wait_packet.target_object_reference, wait_packet.target_object, wait_packet.target_generation);
            }

            bool is_wait_packet_target_signaled(windows_emulator& win_emu, wait_completion_packet& wait_packet)
            {
                auto& process = win_emu.process;
                if (!wait_packet.target_object_reference)
                {
                    wait_packet.target_object = nullptr;
                    return false;
                }

                switch (wait_packet.target_object_reference.object_type())
                {
                case handle_types::event:
                    if (const auto* target = wait_packet_target(process.events, wait_packet))
                    {
                        return target->is_signaled();
                    }
                    break;
                case handle_types::semaphore:
                    if (const auto* target = wait_packet_target(process.semaphores, wait_packet))
                    {
                        return target->current_count > 0;
                    }
                    break;
                case handle_types::mutant:
                    if (const auto* target = wait_packet_target(process.mutants, wait_packet))
                    {
                        return !target->is_locked();
                    }
                    break;
                case handle_types::timer:
                    if (auto* target = wait_packet_target(process.timers, wait_packet))
                    {
                        return target->is_signaled(win_emu.clock());
                    }
                    break;
                case handle_types::thread:
                    if (const auto* target = wait_packet_target(process.threads, wait_packet))
                    {
                        return target->is_terminated();
                    }
                    break;
                default:
                    break;
                }

                return is_wait_completion_target_signaled(win_emu, wait_packet.target_object_reference);
            }

            object_wait_list* target_wait_list(process_context& process, const wait_completion_packet& wait_packet)
            {
                if (auto* e = process.get_object_as<event>(wait_packet.target_object_reference))
                {
                    return e->shared ? nullptr : &e->waiters;
                }

                auto* s = process.get_object_as<semaphore>(wait_packet.target_object_reference);
                return s ? &s->waiters : nullptr;
            }

            void release_wait_packet_association(process_context& process, const object_reference& wait_packet_reference,
                                                 wait_completion_packet& wait_packet)
            {
                if (auto* waiters = target_wait_list(process, wait_packet))
                {
                    waiters->unlink(wait_packet_reference);
                }

                release_reference(process, wait_packet.io_completion);
                release_reference(process, wait_packet.target_object_reference);
                wait_packet.target_object = nullptr;
                wait_packet.associated = false;
            }

            void enqueue_wait_packet_completion(windows_emulator& win_emu, const object_reference& wait_packet_reference,
                                                const wait_completion_packet& wait_packet)
            {
                auto& process = win_emu.process;
                auto* completion = process.get_object_as<sogen::io_completion>(wait_packet.io_completion);
                if (!completion)
                {
                    return;
                }

                io_completion_message message{};
                message.key_context = wait_packet.key_context;
                message.apc_context = wait_packet.apc_context;
                message.io_status_block = wait_packet.io_status_block;
                message.io_status_block.Information = wait_packet.io_status_information;

                if (const auto retained_wait_packet = process.retain_object(wait_packet_reference))
                {
                    message.wait_packet_reference = *retained_wait_packet;
                }

                insert(win_emu, wait_packet.io_completion, *completion, message);
            }

            // Queues the completion of each signaled wait packet on the port, or on any port without one.
            void queue_signaled_wait_packets(windows_emulator& win_emu, const std::optional<object_reference>& io_completion)
            {
                auto& process = win_emu.process;
                std::vector<std::pair<object_reference, wait_completion_packet*>> signaled{};

                for (auto& [packet_id, wait_packet] : process.wait_completion_packets)
                {
                    if (!wait_packet.associated || wait_packet.queued_completion)
                    {
                        continue;
                    }

                    if (io_completion && wait_packet.io_completion != *io_completion)
                    {
                        continue;
                    }

                    if (!is_wait_packet_target_signaled(win_emu, wait_packet))
                    {
                        continue;
                    }

                    if (!consume_wait_completion_target(process, wait_packet.target_object_reference))
                    {
                        continue;
                    }

                    wait_packet.queued_completion = true;
                    signaled.emplace_back(object_reference{.type = handle_types::wait_completion_packet, .index = packet_id}, &wait_packet);
                }

                // Queued once the walk is done: a completion handed to a waiter can release its packet.
                for (const auto& [wait_packet_reference, wait_packet] : signaled)
                {
                    enqueue_wait_packet_completion(win_emu, wait_packet_reference, *wait_packet);
                }
            }

            // KiWakeQueueWaiter: the packet is the result of the waiter's wait, written where its syscall asked for it. The
            // buffers were probed before the wait but can have been freed or reprotected since, and the kernel copies the
            // packet out after taking it off the queue (write_message, write_entries).
            void deliver(windows_emulator& win_emu, emulator_thread& thread, const io_completion_message& message)
            {
                const auto wait = *thread.await_io_completion;
                thread.mark_as_ready(
                    wait.type == io_completion_wait_type::remove_single
                        ? write_message(win_emu.memory, &thread, wait.key_context_ptr, wait.apc_context_ptr, wait.io_status_block_ptr,
                                        message)
                        : write_entries(win_emu.memory, &thread, wait.completion_entries_ptr, wait.entries_removed_ptr, {&message, 1}));
                worker_factory_support::on_io_completion_message_dequeued(win_emu, message, wait.worker_factory);

                // NtWaitForWorkViaWorkerFactory checks for more work after its wait, and a packet handed straight to its worker
                // does not go back through that syscall.
                worker_factory_support::check_for_more_work(win_emu, wait.worker_factory);
                clear_wait_packet_completion_state(win_emu.process, message.wait_packet_reference);
                win_emu.wake_idle_vcpu();
            }
        }

        void link_wait_packet(process_context& process, const handle wait_packet_handle)
        {
            const auto wait_packet_reference = process.wait_completion_packets.reference_of(wait_packet_handle);
            const auto* wait_packet = process.wait_completion_packets.get(wait_packet_handle);
            if (!wait_packet_reference || !wait_packet || !wait_packet->associated || wait_packet->queued_completion)
            {
                return;
            }

            if (auto* waiters = target_wait_list(process, *wait_packet))
            {
                waiters->link(*wait_packet_reference);
            }
        }

        void queue_wait_packet_completions(windows_emulator& win_emu, const std::span<const object_reference> wait_packets)
        {
            for (const auto& reference : wait_packets)
            {
                if (const auto* wait_packet = win_emu.process.get_object_as<wait_completion_packet>(reference))
                {
                    enqueue_wait_packet_completion(win_emu, reference, *wait_packet);
                }
            }
        }

        void add_waiter(io_completion& completion, const uint32_t thread_id)
        {
            std::erase(completion.waiters, thread_id);
            completion.waiters.push_back(thread_id);
        }

        void insert(windows_emulator& win_emu, const object_reference& io_completion_reference, io_completion& completion,
                    const io_completion_message& message)
        {
            // With packets queued, a later one waits behind them: a waiter that resumed from a suspension is not back in the
            // wait list until its KeRemoveQueueEx runs again, and that takes the queue's first packet.
            for (auto i = completion.waiters.size(); completion.queue.empty() && i-- > 0;)
            {
                auto* thread = win_emu.process.find_thread_by_id(completion.waiters[i]);
                const auto waits_here = thread && !thread->is_terminated() && thread->await_io_completion &&
                                        thread->await_io_completion->io_completion == io_completion_reference;

                // A suspended waiter is out of the wait list until it resumes; one whose wait ended is gone.
                if (waits_here && thread->suspended != 0)
                {
                    continue;
                }

                completion.waiters.erase(completion.waiters.begin() + static_cast<ptrdiff_t>(i));
                if (waits_here)
                {
                    deliver(win_emu, *thread, message);
                    return;
                }
            }

            completion.enqueue(message);
            worker_factory_support::on_io_completion_queued(win_emu, completion);
        }

        void insert(windows_emulator& win_emu, const handle io_completion_handle, io_completion& completion,
                    const io_completion_message& message)
        {
            const auto reference = win_emu.process.io_completions.reference_of(io_completion_handle);
            if (reference)
            {
                insert(win_emu, *reference, completion, message);
            }
        }

        NTSTATUS probe_completion_entries(memory_manager& memory, const emulator_thread* thread, const uint64_t entries, const ULONG count,
                                          const uint64_t entries_removed)
        {
            constexpr auto entry_size = sizeof(FILE_IO_COMPLETION_INFORMATION<EmulatorTraits<Emu64>>);
            if (entries % 8 != 0)
            {
                return STATUS_DATATYPE_MISALIGNMENT;
            }

            if (const auto status = probe_range(memory, thread, entries, entry_size * count, memory_permission::write);
                status != STATUS_SUCCESS)
            {
                return status;
            }

            return probe_range(memory, thread, entries_removed, sizeof(ULONG), memory_permission::write);
        }

        NTSTATUS write_message(memory_manager& memory, const emulator_thread* thread, const uint64_t key_context,
                               const uint64_t apc_context, const uint64_t io_status_block, const io_completion_message& message)
        {
            const auto store = [&]<typename T>(const uint64_t address, const T& value) {
                const auto status = store_range(memory, thread, address, sizeof(T));
                if (status == STATUS_SUCCESS)
                {
                    emulator_object<T>{memory, address}.write(value);
                }

                return status;
            };

            // The copy ends at its first fault, whose code it returns.
            auto status = store(key_context, message.key_context);
            if (status == STATUS_SUCCESS)
            {
                status = store(apc_context, message.apc_context);
            }

            if (status == STATUS_SUCCESS)
            {
                status = store(io_status_block, message.io_status_block);
            }

            return status;
        }

        NTSTATUS write_entries(memory_manager& memory, const emulator_thread* thread, const uint64_t entries,
                               const uint64_t entries_removed, const std::span<const io_completion_message> messages)
        {
            using entry_type = FILE_IO_COMPLETION_INFORMATION<EmulatorTraits<Emu64>>;

            auto status = STATUS_SUCCESS;
            for (size_t i = 0; i < messages.size(); ++i)
            {
                const auto entry = entries + i * sizeof(entry_type);
                // A faulting entry's code replaces any earlier one, and the copy goes on with the next entry.
                if (const auto entry_status =
                        write_message(memory, thread, entry + offsetof(entry_type, KeyContext), entry + offsetof(entry_type, ApcContext),
                                      entry + offsetof(entry_type, IoStatusBlock), messages[i]);
                    entry_status != STATUS_SUCCESS)
                {
                    status = entry_status;
                }
            }

            if (status == STATUS_SUCCESS)
            {
                status = store_range(memory, thread, entries_removed, sizeof(ULONG));
            }

            if (status == STATUS_SUCCESS)
            {
                emulator_object<ULONG>{memory, entries_removed}.write(static_cast<ULONG>(messages.size()));
            }

            return status;
        }

        NTSTATUS write_status_entry_count(memory_manager& memory, const emulator_thread* thread, const uint64_t entries_removed)
        {
            constexpr ULONG status_entries = 1;
            const auto status = store_range(memory, thread, entries_removed, sizeof(ULONG));
            if (status == STATUS_SUCCESS)
            {
                emulator_object<ULONG>{memory, entries_removed}.write(status_entries);
            }

            return status;
        }

        bool is_wait_completion_target_type(const handle target_object_handle)
        {
            switch (target_object_handle.value.type)
            {
            case handle_types::process:
            case handle_types::event:
            case handle_types::thread:
            case handle_types::managed_thread:
            case handle_types::semaphore:
            case handle_types::port:
            case handle_types::mutant:
            case handle_types::timer:
                return true;

            // libuv registers a thread-pool wait on the console input handle to read a raw TTY, so
            // without this a guest cannot start a terminal UI. Only console input and NUL are accepted:
            // a wait on console output never completes on Windows, and a real file object carries no
            // signal the emulator tracks.
            case handle_types::file:
                return target_object_handle == STDIN_HANDLE || target_object_handle == NUL_HANDLE;

            default:
                return false;
            }
        }

        bool retain_reference(process_context& process, const emulator_thread* active_thread, const handle source_handle,
                              object_reference& retained_reference)
        {
            if (source_handle.bits == 0)
            {
                retained_reference = {};
                return true;
            }

            const auto resolved_source_handle = process.resolve_object_pseudo_handle(source_handle, active_thread);

            if (resolved_source_handle.value.is_pseudo)
            {
                retained_reference = object_reference{.type = static_cast<handle_types::type>(resolved_source_handle.value.type),
                                                      .pseudo = resolved_source_handle};
                return true;
            }

            auto* store = process.get_handle_store(resolved_source_handle);
            if (!store)
            {
                return false;
            }

            const auto retained = store->retain(resolved_source_handle);
            if (!retained)
            {
                return false;
            }

            retained_reference = *retained;
            return true;
        }

        bool retain_reference(process_context& process, const object_reference& source_reference, object_reference& retained_reference)
        {
            if (!source_reference)
            {
                retained_reference = {};
                return true;
            }

            const auto retained = process.retain_object(source_reference);
            if (!retained)
            {
                return false;
            }

            retained_reference = *retained;
            return true;
        }

        void release_reference(process_context& process, object_reference& retained_reference)
        {
            process.release_object(retained_reference);
        }

        void clear_wait_packet_completion_state(process_context& process, object_reference wait_packet_reference)
        {
            if (!wait_packet_reference)
            {
                return;
            }

            if (auto* wait_packet = process.get_object_as<wait_completion_packet>(wait_packet_reference))
            {
                release_wait_packet_association(process, wait_packet_reference, *wait_packet);
                wait_packet->queued_completion = false;
            }

            // Each queued completion keeps an extra packet reference.
            process.release_object(wait_packet_reference);
        }

        void cancel_wait_packet(process_context& process, const handle wait_packet_handle)
        {
            auto* wait_packet = process.wait_completion_packets.get(wait_packet_handle);
            if (!wait_packet)
            {
                return;
            }

            const auto wait_packet_reference = process.wait_completion_packets.reference_of(wait_packet_handle);
            if (!wait_packet_reference)
            {
                return;
            }

            if (wait_packet->queued_completion)
            {
                if (auto* completion = process.get_object_as<sogen::io_completion>(wait_packet->io_completion))
                {
                    if (auto message = completion->remove_by_wait_packet(*wait_packet_reference))
                    {
                        process.release_object(message->wait_packet_reference);
                    }
                }
            }

            release_wait_packet_association(process, *wait_packet_reference, *wait_packet);
            wait_packet->queued_completion = false;
        }

        void materialize_signaled_wait_packets(windows_emulator& win_emu, const object_reference& io_completion)
        {
            if (win_emu.process.get_object_as<sogen::io_completion>(io_completion))
            {
                win_emu.process.post_exited_job_processes(win_emu, io_completion);
                queue_signaled_wait_packets(win_emu, io_completion);
            }
        }

        void materialize_signaled_wait_packets(windows_emulator& win_emu, const handle io_completion_handle)
        {
            const auto reference = win_emu.process.io_completions.reference_of(io_completion_handle);
            if (reference)
            {
                materialize_signaled_wait_packets(win_emu, *reference);
            }
        }

        void materialize_all_signaled_wait_packets(windows_emulator& win_emu)
        {
            auto& process = win_emu.process;
            for (const auto& [index, completion] : process.io_completions)
            {
                if (!completion.waiters.empty())
                {
                    process.post_exited_job_processes(win_emu, object_reference{.type = handle_types::io_completion, .index = index});
                }
            }

            queue_signaled_wait_packets(win_emu, std::nullopt);
        }

        bool dequeue_io_completion_message(windows_emulator& win_emu, const object_reference& io_completion,
                                           io_completion_message& out_message, const object_reference& waiting_worker_factory)
        {
            auto& process = win_emu.process;
            auto* completion = process.get_object_as<sogen::io_completion>(io_completion);
            if (!completion)
            {
                return false;
            }

            materialize_signaled_wait_packets(win_emu, io_completion);

            if (!completion->dequeue(out_message))
            {
                return false;
            }

            worker_factory_support::on_io_completion_message_dequeued(win_emu, out_message, waiting_worker_factory);
            clear_wait_packet_completion_state(process, out_message.wait_packet_reference);
            return true;
        }

        bool dequeue_io_completion_message(windows_emulator& win_emu, const handle io_completion_handle, io_completion_message& out_message)
        {
            const auto reference = win_emu.process.io_completions.reference_of(io_completion_handle);
            return reference && dequeue_io_completion_message(win_emu, *reference, out_message);
        }

        std::vector<io_completion_message> dequeue_io_completion_entries(windows_emulator& win_emu, const object_reference& io_completion,
                                                                         const ULONG max_count,
                                                                         const object_reference& waiting_worker_factory)
        {
            auto& process = win_emu.process;
            std::vector<io_completion_message> messages{};
            auto* completion = process.get_object_as<sogen::io_completion>(io_completion);
            if (!completion)
            {
                return messages;
            }

            materialize_signaled_wait_packets(win_emu, io_completion);

            io_completion_message message{};
            while (messages.size() < max_count && completion->dequeue(message))
            {
                messages.push_back(message);
            }

            // KeRemoveQueueEx takes the whole batch first; the packets are freed after it, so what that posts again waits for the next
            // call.
            for (const auto& taken : messages)
            {
                worker_factory_support::on_io_completion_message_dequeued(win_emu, taken, waiting_worker_factory);
                clear_wait_packet_completion_state(process, taken.wait_packet_reference);
            }

            return messages;
        }

        std::vector<io_completion_message> dequeue_io_completion_entries(windows_emulator& win_emu, const handle io_completion_handle,
                                                                         const ULONG max_count)
        {
            const auto reference = win_emu.process.io_completions.reference_of(io_completion_handle);
            return reference ? dequeue_io_completion_entries(win_emu, *reference, max_count) : std::vector<io_completion_message>{};
        }
    }

} // namespace sogen
