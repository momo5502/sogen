#include "../std_include.hpp"
#include "../cpu_context.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"
#include "../thread_context.hpp"
#include "../exception_dispatch.hpp"
#include "segment_utils.hpp"

#include <algorithm>
#include <utils/finally.hpp>

namespace sogen
{

    namespace syscalls
    {
        namespace
        {
            // The child answers with its whole context; the caller's buffer keeps the ContextFlags it asked with.
            NTSTATUS get_child_thread_context(const syscall_context& c, const managed_process_thread& thread, const uint64_t context,
                                              const bool wow64)
            {
                auto* manager = c.win_emu.processes();
                if (!manager)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                const auto result = manager->get_thread_context(thread.process, thread.thread_id, wow64);
                if (!result || result.context.size() < sizeof(DWORD) * 13)
                {
                    return STATUS_UNSUCCESSFUL;
                }

                size_t flags_offset = offsetof(CONTEXT64, ContextFlags);
                if (wow64)
                {
                    flags_offset = offsetof(WOW64_CONTEXT, ContextFlags);
                }
                else if (dynamic_cast<arm64_cpu*>(&c.emu))
                {
                    flags_offset = offsetof(arm64_context, ContextFlags);
                }

                const auto flags = c.emu.read_memory<DWORD>(context + flags_offset);
                c.emu.write_memory(context, result.context.data(), result.context.size());
                c.emu.write_memory(context + flags_offset, flags);
                return STATUS_SUCCESS;
            }

            NTSTATUS set_child_thread_context(const syscall_context& c, const managed_process_thread& thread, const uint64_t context,
                                              const bool wow64)
            {
                auto* manager = c.win_emu.processes();
                if (!manager)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                size_t size = sizeof(CONTEXT64);
                if (wow64)
                {
                    size = sizeof(WOW64_CONTEXT);
                }
                else if (dynamic_cast<arm64_cpu*>(&c.emu))
                {
                    size = sizeof(arm64_context);
                }

                std::vector<uint8_t> bytes(size);
                c.emu.read_memory(context, bytes.data(), bytes.size());
                return manager->set_thread_context(thread.process, thread.thread_id, bytes, wow64) == process_error::none
                           ? STATUS_SUCCESS
                           : STATUS_UNSUCCESSFUL;
            }

            // KxContextToKframes writes a context into the thread's trap frame, whose values its context shows until
            // it returns to user mode. PspSetContextThreadInternal writes the calling thread's own context inline, and
            // its system call then returns to user mode, so the system calls keep no frame for the calling thread.
            void keep_trap_frame(const syscall_context& c, emulator_thread& thread, const CONTEXT64& context)
            {
                auto& cpu = c.x64_cpu();
                auto frame = thread.trap_frame.value_or(trap_frame_registers{
                    .eflags = cpu.reg<uint32_t>(x86_register::eflags),
                    .dr6 = cpu.reg(x86_register::dr6),
                    .dr7 = cpu.reg(x86_register::dr7),
                });

                if ((context.ContextFlags & CONTEXT_CONTROL_64) == CONTEXT_CONTROL_64)
                {
                    frame.eflags = (context.EFlags & cpu_context::eflags_user_legal) | cpu_context::eflags_interrupt;
                }

                if ((context.ContextFlags & CONTEXT_DEBUG_REGISTERS_64) == CONTEXT_DEBUG_REGISTERS_64)
                {
                    frame.dr6 = 0;
                    frame.dr7 = static_cast<uint32_t>(context.Dr7) & cpu_context::dr7_legal;
                }

                thread.trap_frame = frame;
            }

            void keep_trap_frame(const syscall_context&, emulator_thread&, const arm64_context&)
            {
            }

            void remember_branch_step_after_context_write(const syscall_context& c, emulator_thread& thread, const CONTEXT64&)
            {
                auto& cpu = c.x64_cpu();
                remember_branch_step(c.win_emu, thread, cpu, cpu.read_instruction_pointer());
            }

            void remember_branch_step_after_context_write(const syscall_context&, emulator_thread&, const arm64_context&)
            {
            }

            // RtlpWow64CtxToAmd64 widens a 32-bit context's debug registers and sets DR7.LE when DR7 enables none of L0-L3
            // while DR0-DR3 hold an address, so a breakpoint staged before it is enabled reads back: RtlpWow64CtxFromAmd64
            // reports them only while DR7 sets an L, LE or GE bit.
            uint32_t widened_wow64_dr7(const WOW64_CONTEXT& context)
            {
                constexpr uint32_t dr7_local_enables = 0x55; // L0-L3
                constexpr uint32_t dr7_local_exact = 0x100;  // LE
                const bool holds_address = context.Dr0 != 0 || context.Dr1 != 0 || context.Dr2 != 0 || context.Dr3 != 0;
                return (context.Dr7 & dr7_local_enables) == 0 && holds_address ? context.Dr7 | dr7_local_exact : context.Dr7;
            }

            // A 32-bit context's debug registers as RtlpWow64CtxToAmd64 widens them, for cpu_context::restore to keep what
            // PspSetContextThreadInternal keeps.
            CONTEXT64 widened_wow64_debug_registers(const WOW64_CONTEXT& context)
            {
                CONTEXT64 debug_registers{};
                debug_registers.ContextFlags = CONTEXT_DEBUG_REGISTERS_64;
                debug_registers.Dr0 = context.Dr0;
                debug_registers.Dr1 = context.Dr1;
                debug_registers.Dr2 = context.Dr2;
                debug_registers.Dr3 = context.Dr3;
                debug_registers.Dr7 = widened_wow64_dr7(context);
                return debug_registers;
            }

            // Takes the parts of new_wow64_context that its ContextFlags select, as SetThreadContext does. The saved
            // ContextFlags stay as they are, as in PspWow64SetContextThread and RtlpWow64SetContextOnAmd64.
            void merge_wow64_context(WOW64_CONTEXT& merged_context, const WOW64_CONTEXT& new_wow64_context)
            {
                // PspWow64SetContextThread sets them through PspSetContextThreadInternal, as a 64-bit context's
                // (cpu_context::restore); a 32-bit breakpoint address is always a user one.
                if ((new_wow64_context.ContextFlags & CONTEXT_DEBUG_REGISTERS_32) == CONTEXT_DEBUG_REGISTERS_32)
                {
                    merged_context.Dr0 = new_wow64_context.Dr0;
                    merged_context.Dr1 = new_wow64_context.Dr1;
                    merged_context.Dr2 = new_wow64_context.Dr2;
                    merged_context.Dr3 = new_wow64_context.Dr3;
                    merged_context.Dr6 = 0;
                    merged_context.Dr7 = widened_wow64_dr7(new_wow64_context) & cpu_context::dr7_legal;
                }

                if ((new_wow64_context.ContextFlags & CONTEXT_FLOATING_POINT_32) == CONTEXT_FLOATING_POINT_32 &&
                    (new_wow64_context.FloatSave.ControlWord & 0x3F) == 0x3F)
                {
                    merged_context.FloatSave = new_wow64_context.FloatSave;
                }

                if ((new_wow64_context.ContextFlags & CONTEXT_SEGMENTS_32) == CONTEXT_SEGMENTS_32)
                {
                    merged_context.SegGs = new_wow64_context.SegGs;
                    merged_context.SegFs = new_wow64_context.SegFs;
                    merged_context.SegEs = new_wow64_context.SegEs;
                    merged_context.SegDs = new_wow64_context.SegDs;
                }

                if ((new_wow64_context.ContextFlags & CONTEXT_INTEGER_32) == CONTEXT_INTEGER_32)
                {
                    merged_context.Edi = new_wow64_context.Edi;
                    merged_context.Esi = new_wow64_context.Esi;
                    merged_context.Ebx = new_wow64_context.Ebx;
                    merged_context.Edx = new_wow64_context.Edx;
                    merged_context.Ecx = new_wow64_context.Ecx;
                    merged_context.Eax = new_wow64_context.Eax;
                }

                if ((new_wow64_context.ContextFlags & CONTEXT_CONTROL_32) == CONTEXT_CONTROL_32)
                {
                    merged_context.Ebp = new_wow64_context.Ebp;
                    merged_context.Eip = new_wow64_context.Eip;
                    merged_context.SegCs = new_wow64_context.SegCs;
                    merged_context.EFlags = new_wow64_context.EFlags;
                    merged_context.Esp = new_wow64_context.Esp;
                    merged_context.SegSs = new_wow64_context.SegSs;
                }

                if ((new_wow64_context.ContextFlags & CONTEXT_EXTENDED_REGISTERS_32) == CONTEXT_EXTENDED_REGISTERS_32)
                {
                    const uint16_t incoming_ext_cw = static_cast<uint16_t>(new_wow64_context.ExtendedRegisters[0]) |
                                                     (static_cast<uint16_t>(new_wow64_context.ExtendedRegisters[1]) << 8);
                    if ((incoming_ext_cw & 0x3F) == 0x3F)
                    {
                        memcpy(merged_context.ExtendedRegisters, new_wow64_context.ExtendedRegisters,
                               sizeof(merged_context.ExtendedRegisters));
                    }
                }
            }

            bool is_impersonation_token(const handle token)
            {
                return token == 0 || token == DUMMY_IMPERSONATION_TOKEN || token == ANONYMOUS_IMPERSONATION_TOKEN;
            }

            NTSTATUS set_child_thread_token(const syscall_context& c, const managed_process_thread& thread,
                                            const uint64_t token_information, const uint32_t token_information_length)
            {
                if (token_information_length != sizeof(handle))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                auto* manager = c.win_emu.processes();
                if (!manager)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                const auto requested_token = c.emu.read_memory<handle>(token_information);
                const auto token = requested_token == 0 ? requested_token : resolve_token(c, requested_token);
                if (!is_impersonation_token(token))
                {
                    return token == CURRENT_PROCESS_TOKEN ? STATUS_BAD_TOKEN_TYPE : STATUS_INVALID_HANDLE;
                }

                const auto exported = token == 0 ? process_token{} : c.proc.export_token(resolve_token_object(c, requested_token));
                return map_process_error(manager->set_thread_token(thread.process, thread.thread_id, exported));
            }

            void suspend_thread_once(const syscall_context& c, emulator_thread& thread)
            {
                thread.suspended += 1;
                thread.unlink_object_wait();

                if (&thread == c.vcpu.active_thread)
                {
                    c.win_emu.yield_thread(c.vcpu);
                }
            }

            void resume_thread_once(const syscall_context& c, emulator_thread& thread)
            {
                if (thread.suspended == 0)
                {
                    return;
                }

                thread.suspended -= 1;
                if (thread.suspended == 0)
                {
                    thread.resume_object_wait(c.win_emu);
                    c.win_emu.wake_idle_vcpu();
                }
            }

            NTSTATUS check_process_suspend_target(const syscall_context& c, const handle process_handle)
            {
                if (c.proc.is_current_process_handle(process_handle))
                {
                    return STATUS_SUCCESS;
                }

                if (process_handle == STEAM_PROCESS_HANDLE || process_handle == PARENT_PROCESS_HANDLE)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                auto* store = c.proc.get_handle_store(process_handle);
                const auto is_object = c.proc.is_object_pseudo_handle(process_handle) || (store && store->get_object(process_handle));
                if (!is_object)
                {
                    return STATUS_INVALID_HANDLE;
                }

                return process_handle.value.type == handle_types::process ? STATUS_NOT_SUPPORTED : STATUS_OBJECT_TYPE_MISMATCH;
            }

            NTSTATUS get_unresolved_handle_status(const handle h, const handle_types::type expected_type)
            {
                return h.value.type == expected_type || h.value.type == handle_types::reserved ? STATUS_INVALID_HANDLE
                                                                                               : STATUS_OBJECT_TYPE_MISMATCH;
            }
        }

        std::optional<CONTEXT64> read_native_debug_registers(const syscall_context& c, emulator_thread& thread);

        NTSTATUS handle_NtSetInformationThread(const syscall_context& c, const handle thread_handle, const THREADINFOCLASS info_class,
                                               const uint64_t thread_information, const uint32_t thread_information_length)
        {
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                if (info_class == ThreadImpersonationToken)
                {
                    return set_child_thread_token(c, *managed, thread_information, thread_information_length);
                }
                if (info_class != ThreadWow64Context)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                if (thread_information_length != sizeof(WOW64_CONTEXT))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                return set_child_thread_context(c, *managed, thread_information, true);
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (info_class == ThreadWow64Context)
            {
                // ThreadWow64Context is only valid for WOW64 processes
                if (!c.proc.is_wow64_process)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                if (thread_information_length != sizeof(WOW64_CONTEXT))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                // Check if thread has persistent WOW64 context
                if (!thread->wow64_cpu_reserved.has_value())
                {
                    c.win_emu.log.print(color::red, "Error: WOW64 saved context not initialized for thread %d\n", thread->id);
                    return STATUS_INTERNAL_ERROR;
                }

                const emulator_object<WOW64_CONTEXT> context_obj{c.emu, thread_information};
                const auto new_wow64_context = context_obj.read();

                const bool sets_debug_registers =
                    (new_wow64_context.ContextFlags & CONTEXT_DEBUG_REGISTERS_32) == CONTEXT_DEBUG_REGISTERS_32;
                const bool needs_switch = sets_debug_registers && thread != c.vcpu.active_thread;
                if (needs_switch)
                {
                    c.vcpu.active_thread->save(c.emu);
                    if (!c.win_emu.wait_for_thread_registers(c.vcpu, *thread))
                    {
                        c.vcpu.active_thread->restore(c.emu, c.proc.gdt_base);
                        c.retrigger_syscall = true;
                        return STATUS_UNSUCCESSFUL;
                    }
                }

                // Update the persistent context for future queries
                thread->wow64_cpu_reserved->access([&](WOW64_CPURESERVED& ctx) {
                    ctx.Flags |= WOW64_CPURESERVED_FLAG_RESET_STATE;
                    auto merged_context = ctx.Context;
                    merge_wow64_context(merged_context, new_wow64_context);
                    ctx.Context = merged_context;
                    // c.win_emu.callbacks.on_suspicious_activity("WOW64 CONTEXT");
                });

                // Debug registers are real CPU state (shared between 32/64-bit), not part of the
                // WOW64_CPURESERVED block that wow64cpu reloads on resume. They must be programmed into
                // the VP directly, otherwise a 32-bit hardware breakpoint armed via the thread context
                // (e.g. t6r's CEG single-step trick) never arms and never fires.
                if (sets_debug_registers)
                {
                    if (needs_switch)
                    {
                        thread->restore(c.emu, c.proc.gdt_base);
                    }

                    const auto debug_registers = widened_wow64_debug_registers(new_wow64_context);
                    cpu_context::restore(c.x64_cpu(), debug_registers, c.proc.is_wow64_process);
                    if (thread != c.vcpu.active_thread)
                    {
                        keep_trap_frame(c, *thread, debug_registers);
                    }
                    remember_branch_step_after_context_write(c, *thread, debug_registers);

                    if (needs_switch)
                    {
                        thread->save(c.emu);
                        c.vcpu.active_thread->restore(c.emu, c.proc.gdt_base);
                    }
                }

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadSchedulerSharedDataSlot || info_class == ThreadBasePriority || info_class == ThreadActualBasePriority ||
                info_class == ThreadAffinityMask || info_class == ThreadPriorityBoost)
            {
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadEnableAlignmentFaultFixup)
            {
                BOOLEAN enabled{};
                if (thread_information_length != sizeof(enabled))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                if (!c.win_emu.memory.try_read_memory(thread_information, &enabled, sizeof(enabled)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                thread->alignment_fault_fixup = enabled != FALSE;
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadPowerThrottlingState)
            {
                // THREAD_POWER_THROTTLING_STATE: Version, ControlMask, StateMask. Throttling is only a scheduling hint.
                constexpr ULONG state_size = 3 * sizeof(ULONG);
                if (thread_information_length != state_size)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                constexpr ULONG current_version = 1;
                if (emulator_object<ULONG>{c.emu, thread_information}.read() != current_version)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadHideFromDebugger)
            {
                BOOLEAN hide = true;

                if (thread_information_length != 0 && thread_information != 0 && thread_information % 4 != 0)
                {
                    return STATUS_DATATYPE_MISALIGNMENT;
                }

                if (thread_information_length == 0 || thread_information_length == sizeof(hide))
                {
                    if (thread_information_length == sizeof(hide))
                    {
                        if (thread_information == 0 || !c.win_emu.memory.try_read_memory(thread_information, &hide, sizeof(hide)))
                        {
                            return STATUS_INTERNAL_ERROR;
                        }
                    }

                    c.thread().debugger_hide = hide;
                    c.win_emu.callbacks.on_suspicious_activity("Hiding thread from debugger");
                    return STATUS_SUCCESS;
                }

                return STATUS_INFO_LENGTH_MISMATCH;
            }

            if (info_class == ThreadNameInformation)
            {
                if (thread_information_length != sizeof(THREAD_NAME_INFORMATION<EmulatorTraits<Emu64>>))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<THREAD_NAME_INFORMATION<EmulatorTraits<Emu64>>> info{c.emu, thread_information};
                const auto i = info.read();
                thread->name = read_unicode_string(c.emu, i.ThreadName);

                c.win_emu.callbacks.on_thread_set_name(*thread);

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadImpersonationToken)
            {
                if (thread_information_length != sizeof(handle))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const emulator_object<handle> info{c.emu, thread_information};
                const auto requested_token = info.read();
                const auto token = requested_token == 0 ? requested_token : resolve_token(c, requested_token);
                if (!is_impersonation_token(token))
                {
                    return token == CURRENT_PROCESS_TOKEN ? STATUS_BAD_TOKEN_TYPE : STATUS_INVALID_HANDLE;
                }

                c.proc.impersonate_token(*thread, c.proc.tokens.get(requested_token) ? requested_token : token);
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadZeroTlsCell)
            {
                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const auto tls_cell = c.emu.read_memory<ULONG>(thread_information);

                for (const auto& t : c.proc.threads | std::views::values)
                {
                    if (tls_cell < TLS_MINIMUM_AVAILABLE)
                    {
                        if (c.proc.is_wow64_process)
                        {
                            if (t.teb32.has_value())
                            {
                                t.teb32->field<std::uint32_t>(offsetof(TEB32, TlsSlots) + tls_cell * sizeof(std::uint32_t)).write(0);
                            }
                        }
                        else
                        {
                            t.teb64->field<std::uint64_t>(offsetof(TEB64, TlsSlots) + tls_cell * sizeof(std::uint64_t)).write(0);
                        }
                    }
                    else if (tls_cell < TLS_MINIMUM_AVAILABLE + TLS_EXPANSION_SLOTS)
                    {
                        if (c.proc.is_wow64_process)
                        {
                            if (t.teb32.has_value())
                            {
                                const auto expansion_slots = t.teb32->field<std::uint32_t>(offsetof(TEB32, TlsExpansionSlots)).read();
                                if (expansion_slots)
                                {
                                    c.emu.write_memory<uint32_t>(expansion_slots + (tls_cell - TLS_MINIMUM_AVAILABLE) * sizeof(uint32_t),
                                                                 0);
                                }
                            }
                        }
                        else
                        {
                            const auto expansion_slots = t.teb64->field<std::uint64_t>(offsetof(TEB64, TlsExpansionSlots)).read();
                            if (expansion_slots)
                            {
                                c.emu.write_memory<uint64_t>(expansion_slots + (tls_cell - TLS_MINIMUM_AVAILABLE) * sizeof(uint64_t), 0);
                            }
                        }
                    }
                }

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadIoPriority)
            {
                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                // IO_PRIORITY_HINT stops at IoPriorityCritical.
                const auto priority = emulator_object<ULONG>{c.emu, thread_information}.read();
                if (priority > 4)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                thread->io_priority = priority;
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadPagePriority)
            {
                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadIdealProcessor)
            {
                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                // MAXIMUM_PROCESSORS leaves the ideal processor as it is. The previous one is returned as the status.
                constexpr ULONG maximum_processors = 64;
                const auto processor = c.emu.read_memory<ULONG>(thread_information);
                const auto processor_count = c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; });
                if (processor != maximum_processors && processor >= processor_count)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto previous = thread->ideal_processor;
                if (processor != maximum_processors)
                {
                    thread->ideal_processor = processor;
                }

                return static_cast<NTSTATUS>(previous);
            }

            c.win_emu.log.error("Unsupported thread set info class: %X\n", info_class);
            return STATUS_INVALID_INFO_CLASS;
        }

        NTSTATUS handle_NtQueryInformationThread(const syscall_context& c, const handle thread_handle, const uint32_t info_class,
                                                 const uint64_t thread_information, const uint32_t thread_information_length,
                                                 const emulator_object<uint32_t> return_length)
        {
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                if (info_class == ThreadWow64Context)
                {
                    return_length.write_if_valid(static_cast<uint32_t>(sizeof(WOW64_CONTEXT)));
                    if (thread_information_length < sizeof(WOW64_CONTEXT))
                    {
                        return STATUS_BUFFER_OVERFLOW;
                    }
                    return get_child_thread_context(c, *managed, thread_information, true);
                }

                if (info_class != ThreadBasicInformation || !c.win_emu.processes())
                {
                    return STATUS_NOT_SUPPORTED;
                }

                if (return_length)
                {
                    return_length.write(sizeof(THREAD_BASIC_INFORMATION64));
                }
                if (thread_information_length < sizeof(THREAD_BASIC_INFORMATION64))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const auto status = c.win_emu.processes()->exit_status(managed->process);
                if (!status)
                {
                    return STATUS_INVALID_HANDLE;
                }

                NTSTATUS exit_status = STATUS_PENDING;
                if (status.status)
                {
                    exit_status = status.status->kind == process_exit_kind::runtime_failure ? STATUS_UNSUCCESSFUL
                                                                                            : static_cast<NTSTATUS>(status.status->code);
                }

                const auto teb =
                    exit_status == STATUS_PENDING ? c.win_emu.processes()->thread_information(managed->process, managed->thread_id).teb : 0;

                const emulator_object<THREAD_BASIC_INFORMATION64> info{c.emu, thread_information};
                info.access([&](THREAD_BASIC_INFORMATION64& value) {
                    value = {};
                    value.ExitStatus = exit_status;
                    value.TebBaseAddress = teb;
                    value.ClientId = {.UniqueProcess = managed->process_id, .UniqueThread = managed->thread_id};
                });
                return STATUS_SUCCESS;
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            emulator_thread& cur_emulator_thread = c.thread();

            if (info_class == ThreadIsIoPending)
            {
                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                if (thread_information % alignof(ULONG) != 0)
                {
                    return STATUS_DATATYPE_MISALIGNMENT;
                }
                const auto pending = std::ranges::any_of(c.proc.devices | std::views::values,
                                                         [thread](const auto& device) { return device.has_pending_io(thread->id); });
                const emulator_object<ULONG> info{c.emu, thread_information};
                if (!info.try_write(pending) || (return_length && !return_length.try_write(sizeof(ULONG))))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadWow64Context)
            {
                // ThreadWow64Context is only valid for WOW64 processes
                if (!c.proc.is_wow64_process)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                if (return_length)
                {
                    return_length.write(sizeof(WOW64_CONTEXT));
                }

                if (thread_information_length < sizeof(WOW64_CONTEXT))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<WOW64_CONTEXT> context_obj{c.emu, thread_information};

                // Check if thread has persistent WOW64 context
                if (!thread->wow64_cpu_reserved.has_value())
                {
                    c.win_emu.log.print(color::red, "Error: WOW64 saved context not initialized for thread %d\n", thread->id);
                    return STATUS_INTERNAL_ERROR;
                }

                // Return the saved context (which was set by NtSetInformationThread)
                const auto requested_flags = context_obj.read().ContextFlags;
                auto wow64_context = thread->wow64_cpu_reserved->read().Context;

                // RtlpWow64GetContextOnAmd64 takes the debug registers from the thread's native context, and
                // RtlpWow64CtxFromAmd64 keeps L0-L3, LE and the breakpoint conditions of DR7.
                if ((requested_flags & CONTEXT_DEBUG_REGISTERS_32) == CONTEXT_DEBUG_REGISTERS_32)
                {
                    constexpr DWORD wow64_dr7_kept = 0xFFFF0155;
                    const auto native = read_native_debug_registers(c, *thread);
                    if (!native)
                    {
                        return STATUS_UNSUCCESSFUL;
                    }

                    wow64_context.Dr0 = static_cast<DWORD>(native->Dr0);
                    wow64_context.Dr1 = static_cast<DWORD>(native->Dr1);
                    wow64_context.Dr2 = static_cast<DWORD>(native->Dr2);
                    wow64_context.Dr3 = static_cast<DWORD>(native->Dr3);
                    wow64_context.Dr6 = static_cast<DWORD>(native->Dr6);
                    wow64_context.Dr7 = static_cast<DWORD>(native->Dr7) & wow64_dr7_kept;
                }

                context_obj.write(wow64_context);
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadTebInformation)
            {
                if (return_length)
                {
                    return_length.write(sizeof(THREAD_TEB_INFORMATION));
                }

                if (thread_information_length < sizeof(THREAD_TEB_INFORMATION))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const auto teb_info = c.emu.read_memory<THREAD_TEB_INFORMATION>(thread_information);
                const auto data = c.emu.read_memory(thread->teb64->value() + teb_info.TebOffset, teb_info.BytesToRead);
                c.emu.write_memory(teb_info.TebInformation, data.data(), data.size());

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadBasicInformation)
            {
                if (return_length)
                {
                    return_length.write(sizeof(THREAD_BASIC_INFORMATION64));
                }

                if (thread_information_length < sizeof(THREAD_BASIC_INFORMATION64))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<THREAD_BASIC_INFORMATION64> info{c.emu, thread_information};
                info.access([&](THREAD_BASIC_INFORMATION64& i) {
                    i.ExitStatus = thread->exit_status.value_or(STATUS_PENDING);
                    i.TebBaseAddress = thread->teb64->value();
                    i.ClientId = thread->teb64->read().ClientId;
                });

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadAmILastThread)
            {
                if (return_length)
                {
                    return_length.write(sizeof(ULONG));
                }

                if (thread_information_length < sizeof(ULONG))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<ULONG> info{c.emu, thread_information};
                info.write(c.proc.get_live_thread_count() <= 1);

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadQuerySetWin32StartAddress)
            {
                if (return_length)
                {
                    return_length.write(sizeof(EmulatorTraits<Emu64>::PVOID));
                }

                if (thread_information_length < sizeof(EmulatorTraits<Emu64>::PVOID))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<EmulatorTraits<Emu64>::PVOID> info{c.emu, thread_information};
                info.write(thread->start_address);

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadPerformanceCount)
            {
                if (return_length)
                {
                    return_length.write(sizeof(LARGE_INTEGER));
                }

                if (thread_information_length < sizeof(LARGE_INTEGER))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<LARGE_INTEGER> info{c.emu, thread_information};
                info.write({});

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadCycleTime)
            {
                if (return_length)
                {
                    return_length.write(sizeof(THREAD_CYCLE_TIME_INFORMATION));
                }

                if (thread_information_length != sizeof(THREAD_CYCLE_TIME_INFORMATION))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                // CPU cycles are not modeled; executed instructions are the closest measure.
                const emulator_object<THREAD_CYCLE_TIME_INFORMATION> info{c.emu, thread_information};
                info.write(THREAD_CYCLE_TIME_INFORMATION{.AccumulatedCycles = thread->executed_instructions, .CurrentCycleCount = 0});
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadSuspendCount)
            {
                if (thread_information_length >= sizeof(ULONG) && thread_information % sizeof(ULONG) != 0)
                {
                    return STATUS_DATATYPE_MISALIGNMENT;
                }

                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const emulator_object<ULONG> info{c.emu, thread_information};
                if (!info.try_write(thread->suspended) || (return_length && !return_length.try_write(sizeof(ULONG))))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadIoPriority)
            {
                if (return_length)
                {
                    return_length.write(sizeof(ULONG));
                }

                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                emulator_object<ULONG>{c.emu, thread_information}.write(thread->io_priority);
                return STATUS_SUCCESS;
            }

            if (info_class == ThreadHideFromDebugger)
            {
                // The kernel probes the buffer with the alignment of the length the caller passes: a wrong-sized ULONG
                // must be aligned, while ntdll's own BOOLEAN query (32-bit LdrpDoDebuggerBreak) uses an odd address.
                if (thread_information_length >= sizeof(ULONG) && thread_information % sizeof(ULONG) != 0)
                {
                    return STATUS_DATATYPE_MISALIGNMENT;
                }

                if (thread_information_length != sizeof(BOOLEAN))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (return_length)
                {
                    return_length.try_write(sizeof(BOOLEAN));
                }

                const emulator_object<BOOLEAN> info{c.emu, thread_information};
                info.try_write(cur_emulator_thread.debugger_hide);

                c.win_emu.callbacks.on_suspicious_activity("Checking if the thread is hidden from the debugger");

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadTimes)
            {
                if (return_length)
                {
                    return_length.write(sizeof(KERNEL_USER_TIMES));
                }

                if (thread_information_length != sizeof(KERNEL_USER_TIMES))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<KERNEL_USER_TIMES> info{c.emu, thread_information};
                info.write(KERNEL_USER_TIMES{});

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadPriority)
            {
                if (return_length)
                {
                    return_length.write(sizeof(LONG));
                }

                if (thread_information_length < sizeof(LONG))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                constexpr LONG normal_priority = 8;

                const emulator_object<LONG> info{c.emu, thread_information};
                info.write(normal_priority);

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadGroupInformation)
            {
                if (return_length)
                {
                    return_length.write(sizeof(GROUP_AFFINITY));
                }

                if (thread_information_length != sizeof(GROUP_AFFINITY))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<GROUP_AFFINITY> info{c.emu, thread_information};
                info.access([&](GROUP_AFFINITY& ga) {
                    const auto processor_count =
                        c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; });
                    ga.Mask = processor_count >= 64 ? ~0ull : ((1ull << processor_count) - 1);
                });

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadPagePriority)
            {
                constexpr ULONG normal_page_priority = 5; // MEMORY_NORMAL_PRIORITY

                if (return_length)
                {
                    return_length.write(sizeof(ULONG));
                }

                if (thread_information_length != sizeof(ULONG))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<ULONG> info{c.emu, thread_information};
                info.write(normal_page_priority);

                return STATUS_SUCCESS;
            }

            if (info_class == ThreadNameInformation)
            {
                const auto name_bytes = static_cast<uint32_t>(thread->name.size() * sizeof(char16_t));
                const auto total_size = static_cast<uint32_t>(sizeof(THREAD_NAME_INFORMATION<EmulatorTraits<Emu64>>)) + name_bytes;

                if (return_length)
                {
                    return_length.write(total_size);
                }

                if (thread_information_length < total_size)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto name_buffer = thread_information + sizeof(THREAD_NAME_INFORMATION<EmulatorTraits<Emu64>>);
                if (name_bytes != 0)
                {
                    c.emu.write_memory(name_buffer, thread->name.data(), name_bytes);
                }

                const emulator_object<THREAD_NAME_INFORMATION<EmulatorTraits<Emu64>>> info{c.emu, thread_information};
                info.access([&](THREAD_NAME_INFORMATION<EmulatorTraits<Emu64>>& value) {
                    value.ThreadName.Length = static_cast<uint16_t>(name_bytes);
                    value.ThreadName.MaximumLength = static_cast<uint16_t>(name_bytes);
                    value.ThreadName.Buffer = name_buffer;
                });

                return STATUS_SUCCESS;
            }

            c.win_emu.log.error("Unsupported thread query info class: 0x%X\n", info_class);
            return STATUS_INVALID_INFO_CLASS;
        }

        NTSTATUS handle_NtOpenThread(const syscall_context& c, const emulator_object<handle> thread_handle, ACCESS_MASK /*desired_access*/,
                                     emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                     emulator_object<CLIENT_ID64> client_id)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!client_id)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto id = client_id.read();

            if (id.UniqueProcess == 0 || id.UniqueProcess == c.proc.process_id)
            {
                for (auto& [index, thread] : c.proc.threads)
                {
                    if (thread.id == id.UniqueThread)
                    {
                        thread_handle.write(c.proc.threads.open_by_index(index, get_handle_attributes(object_attributes)));
                        return STATUS_SUCCESS;
                    }
                }
            }

            for (auto& [index, thread] : c.proc.managed_threads)
            {
                if (thread.thread_id == id.UniqueThread && (id.UniqueProcess == 0 || thread.process_id == id.UniqueProcess))
                {
                    thread_handle.write(c.proc.managed_threads.open_by_index(index, get_handle_attributes(object_attributes)));
                    return STATUS_SUCCESS;
                }
            }

            return STATUS_INVALID_CID;
        }

        NTSTATUS handle_NtOpenThreadToken(const syscall_context& c, const handle thread_handle, const ACCESS_MASK /*desired_access*/,
                                          const BOOLEAN /*open_as_self*/, const emulator_object<handle> token_handle)
        {
            handle impersonation_token{};
            std::optional<process_token> remote_token{};
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                auto* manager = c.win_emu.processes();
                if (!manager)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                const auto result = manager->get_thread_token(managed->process, managed->thread_id);
                if (result.error != process_error::none)
                {
                    return map_process_error(result.error);
                }
                impersonation_token.bits = result.token.identity;
                remote_token = result.token;
            }
            else
            {
                const auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);
                if (!thread)
                {
                    return STATUS_INVALID_HANDLE;
                }
                impersonation_token = thread->impersonation_token;
            }

            if (impersonation_token == 0)
            {
                return STATUS_NO_TOKEN;
            }
            // NtOpenThreadTokenEx opens the token object the thread impersonates, so the privileges it reports and
            // adjusts are that token's own. Another process's token object can only be copied here.
            if (remote_token)
            {
                token_handle.write(open_token(c, *remote_token));
                return STATUS_SUCCESS;
            }

            if (const auto opened = c.proc.tokens.duplicate(impersonation_token))
            {
                token_handle.write(*opened);
                return STATUS_SUCCESS;
            }

            token_handle.write(open_token(c, impersonation_token));
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtOpenThreadTokenEx(const syscall_context& c, const handle thread_handle, const ACCESS_MASK desired_access,
                                            const BOOLEAN open_as_self, const ULONG /*handle_attributes*/,
                                            const emulator_object<handle> token_handle)
        {
            return handle_NtOpenThreadToken(c, thread_handle, desired_access, open_as_self, token_handle);
        }

        NTSTATUS handle_NtImpersonateAnonymousToken(const syscall_context& c, const handle thread_handle)
        {
            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);
            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }
            c.proc.impersonate_token(*thread, ANONYMOUS_IMPERSONATION_TOKEN);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtTerminateThread(const syscall_context& c, const handle thread_handle, const NTSTATUS exit_status)
        {
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                if (!c.win_emu.processes())
                {
                    return STATUS_NOT_SUPPORTED;
                }

                return c.win_emu.processes()->terminate_process(managed->process, static_cast<uint32_t>(exit_status)) == process_error::none
                           ? STATUS_SUCCESS
                           : STATUS_INVALID_HANDLE;
            }

            auto* thread = !thread_handle.bits ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            c.win_emu.report_debug_event({
                .kind = process_debug_event_kind::exit_thread,
                .thread_id = thread->id,
                .exit_status = static_cast<uint32_t>(exit_status),
            });

            c.proc.terminate_thread(c.win_emu, *thread, exit_status);
            registry_notification::end_thread_requests(c, thread->id);
            c.win_emu.callbacks.on_thread_terminated(thread_handle, *thread);

            if (thread == c.vcpu.active_thread)
            {
                c.win_emu.yield_thread(c.vcpu);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtDelayExecution(const syscall_context& c, const BOOLEAN alertable,
                                         const emulator_object<LARGE_INTEGER> delay_interval)
        {
            auto& t = c.thread();
            if (delay_interval.value())
            {
                const auto interval = delay_interval.read();
                t.await_time = interval.QuadPart == 0 ? std::chrono::steady_clock::time_point{}
                                                      : utils::convert_delay_interval_to_time_point(c.win_emu.clock(), interval);
                t.await_time_absolute = utils::is_absolute_due_time(interval);
            }
            c.win_emu.yield_thread(c.vcpu, alertable);

            return STATUS_SUCCESS;
        }

        static void alert_thread(const syscall_context& c, emulator_thread& thread, bool& alerted)
        {
            if (alerted)
            {
                return;
            }

            // A wait already ended by an object, timeout, or APC must finish before the new alert.
            if (thread.is_in_alertable_wait() && !thread.user_apc_ended_wait && !thread.is_thread_ready(c.win_emu))
            {
                thread.end_wait_with_alert();
            }
            else
            {
                alerted = true;
            }

            c.win_emu.wake_idle_vcpu();
        }

        NTSTATUS handle_NtAlertThread(const syscall_context& c, const handle thread_handle)
        {
            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);
            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            alert_thread(c, *thread, thread->user_alerted);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAlertThreadByThreadId(const syscall_context& c, const uint64_t thread_id)
        {
            for (auto& t : c.proc.threads | std::views::values)
            {
                if (t.id == thread_id)
                {
                    // The alert is sticky: it must be remembered even if the target is not waiting yet, so a
                    // subsequent NtWaitForAlertByThreadId consumes it instead of blocking forever. This race-free
                    // delivery is what ntdll's critical sections and SRW locks rely on.
                    t.alerted = true;
                    c.win_emu.wake_idle_vcpu();
                    return STATUS_SUCCESS;
                }
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtAlertThreadByThreadIdEx(const syscall_context& c, const uint64_t thread_id,
                                                  const emulator_object<EMU_RTL_SRWLOCK<EmulatorTraits<Emu64>>> /*lock*/)
        {
            // TODO: Support lock
            /*if (lock.value())
            {
                 c.win_emu.log.warn("NtAlertThreadByThreadIdEx with lock not supported yet!\n");
                //  c.emu.stop();
                //  return STATUS_NOT_SUPPORTED;
            }*/

            return handle_NtAlertThreadByThreadId(c, thread_id);
        }

        NTSTATUS handle_NtWaitForAlertByThreadId(const syscall_context& c, const uint64_t, const emulator_object<LARGE_INTEGER> timeout)
        {
            auto& t = c.thread();

            if (t.alerted)
            {
                // A pending alert was delivered before we started waiting; consume it without blocking.
                t.alerted = false;
                return STATUS_ALERTED;
            }

            t.waiting_for_alert = true;

            if (timeout.value() && !t.await_time.has_value())
            {
                const auto due = timeout.read();
                t.await_time = utils::convert_delay_interval_to_time_point(c.win_emu.clock(), due);
                t.await_time_absolute = utils::is_absolute_due_time(due);
            }

            c.win_emu.yield_thread(c.vcpu);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtYieldExecution(const syscall_context& c)
        {
            c.win_emu.yield_thread(c.vcpu);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSetThreadExecutionState(const syscall_context& /*c*/, const ULONG /*new_flags*/,
                                                  const emulator_object<ULONG> previous_flags)
        {
            // The emulator never sleeps the system; report the prior continuous state and accept the request.
            constexpr ULONG es_continuous = 0x80000000;
            previous_flags.write_if_valid(es_continuous);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSuspendThread(const syscall_context& c, const handle thread_handle,
                                        const emulator_object<ULONG> previous_suspend_count)
        {
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                auto* manager = c.win_emu.processes();
                const auto result = manager ? manager->suspend_thread(managed->process, managed->thread_id, false)
                                            : process_suspend_result{.error = process_error::unavailable};
                if (!result)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                previous_suspend_count.write_if_valid(result.previous_count);
                return STATUS_SUCCESS;
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto old_count = thread->suspended;
            if (previous_suspend_count)
            {
                previous_suspend_count.write(old_count);
            }

            if (thread->suspended >= 0x7F) // MAXIMUM_SUSPEND_COUNT
            {
                return STATUS_SUSPEND_COUNT_EXCEEDED;
            }

            suspend_thread_once(c, *thread);
            return STATUS_SUCCESS;
        }

        static NTSTATUS resume_thread(const syscall_context& c, const handle thread_handle,
                                      const emulator_object<ULONG> previous_suspend_count, const bool alert)
        {
            if (auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                if (alert)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                auto* manager = c.win_emu.processes();
                if (!manager)
                {
                    return STATUS_UNSUCCESSFUL;
                }

                if (managed->resume_observed)
                {
                    const auto result = manager->suspend_thread(managed->process, managed->thread_id, true);
                    previous_suspend_count.write_if_valid(result ? result.previous_count : 0);
                    return STATUS_SUCCESS;
                }

                previous_suspend_count.write_if_valid(1);
                if (manager->resume_process(managed->process) != process_error::none)
                {
                    return STATUS_UNSUCCESSFUL;
                }
                managed->resume_observed = true;
                return STATUS_SUCCESS;
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);
            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto old_count = thread->suspended;
            if (previous_suspend_count)
            {
                previous_suspend_count.write(old_count);
            }

            if (alert)
            {
                alert_thread(c, *thread, thread->kernel_alerted);
            }

            resume_thread_once(c, *thread);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtResumeThread(const syscall_context& c, const handle thread_handle,
                                       const emulator_object<ULONG> previous_suspend_count)
        {
            return resume_thread(c, thread_handle, previous_suspend_count, false);
        }

        NTSTATUS handle_NtAlertResumeThread(const syscall_context& c, const handle thread_handle,
                                            const emulator_object<ULONG> previous_suspend_count)
        {
            return resume_thread(c, thread_handle, previous_suspend_count, true);
        }

        NTSTATUS handle_NtSuspendProcess(const syscall_context& c, const handle process_handle)
        {
            if (const auto status = check_process_suspend_target(c, process_handle); status != STATUS_SUCCESS)
            {
                return status;
            }

            for (auto& thread : c.proc.threads | std::views::values)
            {
                if (!thread.is_terminated() && thread.suspended < 0x7F) // MAXIMUM_SUSPEND_COUNT
                {
                    suspend_thread_once(c, thread);
                }
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtResumeProcess(const syscall_context& c, const handle process_handle)
        {
            if (const auto status = check_process_suspend_target(c, process_handle); status != STATUS_SUCCESS)
            {
                return status;
            }

            for (auto& thread : c.proc.threads | std::views::values)
            {
                if (!thread.is_terminated())
                {
                    resume_thread_once(c, thread);
                }
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCreateThreadStateChange(const syscall_context& c, const emulator_object<handle> state_change_handle,
                                                  const ACCESS_MASK /*desired_access*/, const uint64_t /*object_attributes*/,
                                                  const handle thread_handle, const uint64_t /*reserved*/)
        {
            const auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);
            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            thread_state_change state{};
            state.thread_id = thread->id;
            state_change_handle.write(c.proc.thread_state_changes.store(std::move(state)));
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtChangeThreadState(const syscall_context& c, const handle state_change_handle, const handle thread_handle,
                                            const uint32_t state_change_type, const uint64_t /*extended_information*/,
                                            const uint64_t /*extended_information_length*/, const uint64_t /*reserved*/)
        {
            constexpr uint32_t thread_state_change_suspend = 0;
            constexpr uint32_t thread_state_change_resume = 1;

            auto* state = c.proc.thread_state_changes.get(state_change_handle);
            const auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);
            if (!state || !thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (thread->id != state->thread_id)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const emulator_object<ULONG> no_previous_count{c.emu, 0};
            if (state_change_type == thread_state_change_suspend)
            {
                const auto status = handle_NtSuspendThread(c, thread_handle, no_previous_count);
                if (NT_SUCCESS(status))
                {
                    ++state->suspend_count;
                }
                return status;
            }

            if (state_change_type == thread_state_change_resume)
            {
                // A state-change object only resumes what it suspended itself.
                if (state->suspend_count == 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto status = handle_NtResumeThread(c, thread_handle, no_previous_count);
                if (NT_SUCCESS(status))
                {
                    --state->suspend_count;
                }
                return status;
            }

            return STATUS_INVALID_INFO_CLASS;
        }

        NTSTATUS handle_NtContinueEx(const syscall_context& c, const uint64_t thread_context, const uint64_t continue_argument)
        {
            c.write_status = false;

            KCONTINUE_ARGUMENT argument{};
            if (continue_argument <= 0xFF)
            {
                // An inline TestAlert: KiContinueEx tests for an alert only when it is nonzero, so NtContinue(context, FALSE),
                // which exception dispatch uses, neither takes a pending alert nor delivers queued user APCs.
                argument.ContinueFlags = continue_argument != 0 ? KCONTINUE_FLAG_TEST_ALERT : 0;
            }
            else
            {
                argument = c.emu.read_memory<KCONTINUE_ARGUMENT>(continue_argument);
            }

            if (auto* arm64 = dynamic_cast<arm64_cpu*>(&c.emu))
            {
                cpu_context::restore(*arm64, c.emu.read_memory<arm64_context>(thread_context));
                // X18 always addresses the thread's TEB; the kernel does not take it from a user context.
                c.win_emu.abi().install_thread_environment(c.emu, c.thread().teb64->value());
            }
            else
            {
                const auto context = c.emu.read_memory<CONTEXT64>(thread_context);
                cpu_context::restore(c.x64_cpu(), context, c.proc.is_wow64_process);
                remember_branch_step_after_context_write(c, c.thread(), context);
            }

            // KeTestAlertThread takes a pending user-mode alert; only without one does it have queued user APCs delivered.
            if ((argument.ContinueFlags & KCONTINUE_FLAG_TEST_ALERT) && !std::exchange(c.thread().user_alerted, false))
            {
                c.win_emu.yield_thread(c.vcpu, true);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtContinue(const syscall_context& c, const uint64_t thread_context, const BOOLEAN raise_alert)
        {
            return handle_NtContinueEx(c, thread_context, raise_alert ? 1 : 0);
        }

        NTSTATUS handle_NtGetNextThread(const syscall_context& c, const handle process_handle, const handle thread_handle,
                                        const ACCESS_MASK /*desired_access*/, const ULONG handle_attributes, const ULONG flags,
                                        const emulator_object<handle> new_thread_handle)
        {
            if (!new_thread_handle.try_write(NULL_HANDLE))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            if (flags != 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (!c.proc.is_current_process_handle(process_handle))
            {
                return get_unresolved_handle_status(process_handle, handle_types::process);
            }

            const auto resolved_thread_handle = c.proc.resolve_object_pseudo_handle(thread_handle, c.vcpu.active_thread);

            if (resolved_thread_handle != NULL_HANDLE && resolved_thread_handle.value.type != handle_types::thread)
            {
                return get_unresolved_handle_status(resolved_thread_handle, handle_types::thread);
            }

            bool return_next_thread = resolved_thread_handle == NULL_HANDLE;
            const auto* reference_thread = return_next_thread ? nullptr : c.proc.threads.get(resolved_thread_handle);
            for (auto& t : c.proc.threads)
            {
                if (return_next_thread && !t.second.is_terminated())
                {
                    new_thread_handle.write(
                        c.proc.threads.open_by_index(t.first, {.inherit = (handle_attributes & OBJ_INHERIT) != 0,
                                                               .protect_from_close = (handle_attributes & OBJ_PROTECT_CLOSE) != 0}));
                    return STATUS_SUCCESS;
                }

                if (&t.second == reference_thread)
                {
                    return_next_thread = true;
                }
            }

            return STATUS_NO_MORE_ENTRIES;
        }

        void load_context(const syscall_context& c, const CONTEXT64& context)
        {
            cpu_context::restore(dynamic_cast<x86_64_cpu&>(c.emu), context, c.proc.is_wow64_process);
        }

        void load_context(const syscall_context& c, const arm64_context& context)
        {
            cpu_context::restore(dynamic_cast<arm64_cpu&>(c.emu), context);
        }

        // KeContextFromKframes reads the thread's trap frame, which keeps a context write's values until the thread runs.
        void store_context(const syscall_context& c, const emulator_thread& thread, CONTEXT64& context)
        {
            cpu_context::save(c.x64_cpu(), context);
            if (!thread.trap_frame)
            {
                return;
            }

            if ((context.ContextFlags & CONTEXT_CONTROL_64) == CONTEXT_CONTROL_64)
            {
                context.EFlags = thread.trap_frame->eflags;
            }

            if ((context.ContextFlags & CONTEXT_DEBUG_REGISTERS_64) == CONTEXT_DEBUG_REGISTERS_64)
            {
                const auto active = (thread.trap_frame->dr7 & cpu_context::dr7_active) != 0;
                context.Dr6 = active ? thread.trap_frame->dr6 : 0;
                context.Dr7 = active ? thread.trap_frame->dr7 : 0;
            }
        }

        void store_context(const syscall_context& c, const emulator_thread&, arm64_context& context)
        {
            cpu_context::save(dynamic_cast<arm64_cpu&>(c.emu), context);
        }

        bool is_saved_in_syscall(windows_emulator& win_emu, const emulator_thread& thread)
        {
            for (uint32_t i = 0; i < win_emu.vcpu_count(); ++i)
            {
                const auto& vcpu = win_emu.vcpu(i);
                if (vcpu.active_thread == &thread)
                {
                    return vcpu.active_thread_saved;
                }
            }

            return false;
        }

        // Runs access with the thread's user-mode registers on the calling vCPU and keeps any change it
        // reports. A thread that has not run yet is described, as on Windows, by its initial context
        // (RtlUserThreadStart with the start routine and argument) that LdrInitializeThunk continues into.
        template <typename Context, typename Access>
        bool access_thread_context(const syscall_context& c, emulator_thread& thread, Access&& access)
        {
            // An idle vCPU (the debugger asks between time slices) has no thread loaded.
            auto* active = c.vcpu.active_thread;
            if (&thread == active && !c.vcpu.active_thread_saved)
            {
                if (access())
                {
                    c.emu.discard_pending_exception();
                }
                return true;
            }

            // This vCPU's own thread, parked in a host call such as a debugger report, keeps its registers in its
            // saved state. Saving the CPU over them would lose them, and a change written to the CPU would be undone
            // when the saved state is reloaded, so the saved state is what gets restored, changed and written back.
            const bool parked_here = &thread == active;

            if (active && !parked_here)
            {
                active->save(c.emu);
            }
            const auto _ = utils::finally([&] {
                if (active && !parked_here)
                {
                    active->restore(c.emu, c.proc.gdt_base);
                }
            });

            if (!c.win_emu.wait_for_thread_registers(c.vcpu, thread))
            {
                c.retrigger_syscall = true;
                return false;
            }

            thread.restore(c.emu, c.proc.gdt_base);
            if (!thread.setup_done && !c.proc.is_wow64_process)
            {
                thread.setup_if_necessary(c.emu, c.proc);
                thread.save(c.emu);
            }

            // Until it runs, the thread sits at LdrInitializeThunk with its initial context as first argument.
            std::optional<uint64_t> initial_context{};
            if (!c.proc.is_wow64_process && c.win_emu.abi().instruction_pointer(c.emu) == c.proc.ldr_initialize_thunk)
            {
                initial_context = c.win_emu.abi().function_argument(c.emu, 0);
                load_context(c, c.emu.read_memory<Context>(*initial_context));
            }

            // Windows shows a thread inside a syscall after the syscall instruction. Its saved registers keep the
            // instruction itself, which its vCPU continues after and a retriggered syscall rewinds to.
            const auto& abi = c.win_emu.abi();
            const auto in_syscall = is_saved_in_syscall(c.win_emu, thread);
            const auto syscall_ip = abi.instruction_pointer(c.emu);
            const auto return_ip = syscall_ip + abi.syscall_abi().syscall_instruction_size();
            if (in_syscall)
            {
                abi.instruction_pointer(c.emu, return_ip);
            }

            if (!access())
            {
                return true;
            }

            if (in_syscall && abi.instruction_pointer(c.emu) == return_ip)
            {
                abi.instruction_pointer(c.emu, syscall_ip);
            }

            if (initial_context)
            {
                auto record = c.emu.read_memory<Context>(*initial_context);
                store_context(c, thread, record);
                c.emu.write_memory(*initial_context, record);
            }
            else
            {
                c.emu.discard_pending_exception();
                thread.save(c.emu);
            }

            return true;
        }

        std::optional<CONTEXT64> read_native_debug_registers(const syscall_context& c, emulator_thread& thread)
        {
            CONTEXT64 native{};
            native.ContextFlags = CONTEXT_DEBUG_REGISTERS_64;
            const auto accessed = access_thread_context<CONTEXT64>(c, thread, [&] {
                store_context(c, thread, native);
                return false;
            });
            if (!accessed)
            {
                return std::nullopt;
            }

            return native;
        }

        NTSTATUS handle_NtGetContextThread(const syscall_context& c, const handle thread_handle,
                                           const emulator_object<CONTEXT64> thread_context)
        {
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                return get_child_thread_context(c, *managed, thread_context.value(), false);
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (dynamic_cast<arm64_cpu*>(&c.emu))
            {
                auto context = c.emu.read_memory<arm64_context>(thread_context.value());
                if ((context.ContextFlags & 0x00FF0000) != arm64_context_architecture)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if ((context.ContextFlags & arm64_context_debug_registers) == arm64_context_debug_registers)
                {
                    c.win_emu.callbacks.on_suspicious_activity("Reading debug registers");
                }

                const auto accessed = access_thread_context<arm64_context>(c, *thread, [&] {
                    store_context(c, *thread, context);
                    return false;
                });
                if (!accessed)
                {
                    return STATUS_UNSUCCESSFUL;
                }

                c.emu.write_memory(thread_context.value(), context);
                return STATUS_SUCCESS;
            }

            auto context = thread_context.read();
            if ((context.ContextFlags & CONTEXT_DEBUG_REGISTERS_64) == CONTEXT_DEBUG_REGISTERS_64)
            {
                c.win_emu.callbacks.on_suspicious_activity("Reading debug registers");
            }

            const auto accessed = access_thread_context<CONTEXT64>(c, *thread, [&] {
                store_context(c, *thread, context);
                return false;
            });
            if (!accessed)
            {
                return STATUS_UNSUCCESSFUL;
            }

            thread_context.write(context);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSetContextThread(const syscall_context& c, const handle thread_handle,
                                           const emulator_object<CONTEXT64> thread_context)
        {
            if (const auto* managed = c.proc.managed_threads.get(thread_handle))
            {
                return set_child_thread_context(c, *managed, thread_context.value(), false);
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (dynamic_cast<arm64_cpu*>(&c.emu))
            {
                const auto context = c.emu.read_memory<arm64_context>(thread_context.value());
                if ((context.ContextFlags & 0x00FF0000) != arm64_context_architecture)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto accessed = access_thread_context<arm64_context>(c, *thread, [&] {
                    load_context(c, context);
                    // X18 always addresses the thread's TEB; the kernel does not take it from a user context.
                    c.win_emu.abi().install_thread_environment(c.emu, thread->teb64->value());
                    return true;
                });
                if (!accessed)
                {
                    return STATUS_UNSUCCESSFUL;
                }

                if ((context.ContextFlags & arm64_context_debug_registers) == arm64_context_debug_registers)
                {
                    c.win_emu.callbacks.on_suspicious_activity("Setting debug registers");
                }

                return STATUS_SUCCESS;
            }

            const auto context = thread_context.read();
            const auto accessed = access_thread_context<CONTEXT64>(c, *thread, [&] {
                load_context(c, context);
                if (thread != c.vcpu.active_thread)
                {
                    keep_trap_frame(c, *thread, context);
                }
                remember_branch_step_after_context_write(c, *thread, context);
                return true;
            });
            if (!accessed)
            {
                return STATUS_UNSUCCESSFUL;
            }

            if ((context.ContextFlags & CONTEXT_DEBUG_REGISTERS_64) == CONTEXT_DEBUG_REGISTERS_64)
            {
                c.win_emu.callbacks.on_suspicious_activity("Setting debug registers");
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCreateThreadEx(const syscall_context& c, const emulator_object<handle> thread_handle,
                                         const ACCESS_MASK /*desired_access*/,
                                         const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                         const handle process_handle, const uint64_t start_routine, const uint64_t argument,
                                         const ULONG create_flags, const EmulatorTraits<Emu64>::SIZE_T /*zero_bits*/,
                                         const EmulatorTraits<Emu64>::SIZE_T stack_size,
                                         const EmulatorTraits<Emu64>::SIZE_T maximum_stack_size,
                                         const emulator_object<PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>> attribute_list)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            constexpr ULONG valid_create_flags = 0x7F;
            if (create_flags & ~valid_create_flags)
            {
                return STATUS_INVALID_PARAMETER_7;
            }

            if (!c.proc.is_current_process_handle(process_handle))
            {
                return STATUS_NOT_SUPPORTED;
            }

            if (maximum_stack_size != 0 && stack_size > maximum_stack_size)
            {
                return STATUS_INVALID_PARAMETER;
            }

            constexpr auto entry_size = sizeof(PS_ATTRIBUTE<EmulatorTraits<Emu64>>);
            constexpr auto header_size = sizeof(PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>) - entry_size;

            size_t attribute_count = 0;

            if (attribute_list)
            {
                const auto total_length = attribute_list.read().TotalLength;

                if (total_length < header_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if ((total_length - header_size) % entry_size != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                attribute_count = static_cast<size_t>((total_length - header_size) / entry_size);
            }

            uint64_t actual_stack_size = maximum_stack_size;
            if (actual_stack_size == 0)
            {
                actual_stack_size = c.win_emu.mod_manager.executable->size_of_stack_reserve;
            }

            if (actual_stack_size == 0)
            {
                actual_stack_size = STACK_SIZE;
            }

            actual_stack_size = std::max(stack_size, actual_stack_size);
            actual_stack_size = align_up(actual_stack_size, ALLOCATION_GRANULARITY);

            const auto stack_commit_size = stack_size != 0 ? stack_size : c.win_emu.mod_manager.executable->size_of_stack_commit;
            const auto h =
                c.proc.create_thread(c.win_emu.memory, start_routine, argument, actual_stack_size, create_flags, false, stack_commit_size);
            if (h == 0)
            {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            const auto thread_attributes = get_handle_attributes(object_attributes);
            (void)c.proc.threads.set_attributes(h, thread_attributes);
            c.proc.threads.get(h)->inherit = thread_attributes.inherit;

            c.win_emu.report_debug_event({
                .kind = process_debug_event_kind::create_thread,
                .thread_id = c.proc.threads.get(h)->id,
                .start_address = start_routine,
            });

            if (!(create_flags & THREAD_CREATE_FLAGS_CREATE_SUSPENDED))
            {
                c.win_emu.wake_idle_vcpu();
            }

            thread_handle.write(h);

            if (!attribute_list)
            {
                return STATUS_SUCCESS;
            }

            const auto* thread = c.proc.threads.get(h);

            const emulator_object<PS_ATTRIBUTE<EmulatorTraits<Emu64>>> attributes{
                c.emu, attribute_list.value() + offsetof(PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>, Attributes)};

            for (size_t i = 0; i < attribute_count; ++i)
            {
                attributes.access(
                    [&](const PS_ATTRIBUTE<EmulatorTraits<Emu64>>& attribute) {
                        const auto type = attribute.Attribute & PS_ATTRIBUTE_NUMBER_MASK;

                        if (type == PsAttributeClientId)
                        {
                            const auto client_id = thread->teb64->read().ClientId;
                            write_attribute(c.emu, attribute, client_id);
                        }
                        else if (type == PsAttributeTebAddress)
                        {
                            write_attribute(c.emu, attribute, thread->teb64->value());
                        }
                        else if (type == PsAttributeGroupAffinity || type == PsAttributeIdealProcessor)
                        {
                            // Scheduling hints; not modeled by the emulator.
                        }
                        else
                        {
                            c.win_emu.log.error("Unsupported thread attribute type: %" PRIx64 "\n", type);
                        }
                    },
                    i);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtGetCurrentProcessorNumberEx(const syscall_context& c, const emulator_object<PROCESSOR_NUMBER> processor_number)
        {
            PROCESSOR_NUMBER number{};
            number.Number = static_cast<uint8_t>(c.vcpu.cpu.index());
            processor_number.write(number);
            return STATUS_SUCCESS;
        }

        ULONG handle_NtGetCurrentProcessorNumber(const syscall_context& c)
        {
            return static_cast<ULONG>(c.vcpu.cpu.index());
        }

        NTSTATUS handle_NtQueueApcThreadEx2(const syscall_context& c, const handle thread_handle, const handle /*reserve_handle*/,
                                            const uint32_t apc_flags, const uint64_t apc_routine, const uint64_t apc_argument1,
                                            const uint64_t apc_argument2, const uint64_t apc_argument3)
        {
            constexpr uint32_t known_apc_flags = QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC | apc_callback_data_context;
            if (const auto unknown_flags = apc_flags & ~known_apc_flags)
            {
                c.win_emu.log.warn("Unknown APC flags: %X\n", unknown_flags);
                return STATUS_INVALID_PARAMETER;
            }

            auto* thread = thread_handle == CURRENT_THREAD ? c.vcpu.active_thread : c.proc.threads.get(thread_handle);

            if (!thread)
            {
                return get_unresolved_handle_status(thread_handle, handle_types::thread);
            }

            // TODO: Deliver special user APCs without requiring an alertable wait.
            if (const auto unsupported_flags = apc_flags & QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC)
            {
                c.win_emu.log.warn("Unsupported APC flags: %X\n", unsupported_flags);
            }

            thread->queue_user_apc({
                .flags = apc_flags,
                .apc_routine = apc_routine,
                .apc_argument1 = apc_argument1,
                .apc_argument2 = apc_argument2,
                .apc_argument3 = apc_argument3,
            });

            c.win_emu.wake_idle_vcpu();
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQueueApcThreadEx(const syscall_context& c, const handle thread_handle, const handle reserve_handle,
                                           const uint64_t apc_routine, const uint64_t apc_argument1, const uint64_t apc_argument2,
                                           const uint64_t apc_argument3)
        {
            uint32_t flags{0};
            auto real_reserve_handle = reserve_handle;
            if (reserve_handle.bits == QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC)
            {
                real_reserve_handle.bits = 0;
                flags = QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC;
                static_assert(QUEUE_USER_APC_FLAGS_SPECIAL_USER_APC == 1);
            }

            return handle_NtQueueApcThreadEx2(c, thread_handle, real_reserve_handle, flags, apc_routine, apc_argument1, apc_argument2,
                                              apc_argument3);
        }

        NTSTATUS handle_NtQueueApcThread(const syscall_context& c, const handle thread_handle, const uint64_t apc_routine,
                                         const uint64_t apc_argument1, const uint64_t apc_argument2, const uint64_t apc_argument3)
        {
            return handle_NtQueueApcThreadEx(c, thread_handle, make_handle(0), apc_routine, apc_argument1, apc_argument2, apc_argument3);
        }

        NTSTATUS handle_NtCallbackReturn(const syscall_context& c, const emulator_pointer callback_result_ptr,
                                         const ULONG callback_result_length, const NTSTATUS /*callback_status*/)
        {
            auto& t = c.thread();

            if (t.callback_stack.empty())
            {
                throw std::runtime_error("Unexpected callback return");
            }

            // ARM64 KiUserCallbackDispatcher passes the callback's X0 as the status argument; x64 leaves it in RAX.
            const auto is_arm64 = c.win_emu.abi().architecture() == windows_guest_architecture::arm64;
            user_callback_result callback_result{
                .value = is_arm64 ? c.win_emu.abi().syscall_argument(c.emu, 2)
                                  : t.callback_return_rax.value_or(c.win_emu.abi().return_value(c.emu)),
            };
            t.callback_return_rax.reset();

            if (callback_result_ptr != 0 && callback_result_length != 0)
            {
                // When present, the callback result pointer always contains the actual callback result value!
                user_callback_result result_data{};
                const auto read_length = std::min<ULONG>(callback_result_length, sizeof(result_data));
                if (c.win_emu.memory.try_read_memory(callback_result_ptr, &result_data, read_length))
                {
                    callback_result.value = result_data.value;
                    if (callback_result_length >= sizeof(result_data))
                    {
                        callback_result.output_size = result_data.output_size;
                        callback_result.output = result_data.output;
                    }
                }
            }

            auto frame = std::move(t.callback_stack.back());
            t.callback_stack.pop_back();

            frame.restore_registers(c.emu);

            auto dispatch_result = c.win_emu.dispatcher.dispatch_completion(c.win_emu, c.vcpu, frame.handler_id, frame.state.get(),
                                                                            callback_result, frame.trap_stack_pointer);

            if (dispatch_result == dispatch_result::completed)
            {
                emulator_stack_leak_collector leak_collector{};
                frame.state.reset();
                leak_collector.throw_if_leaked();
            }

            if (dispatch_result != dispatch_result::new_callback)
            {
                // Move past syscall instruction
                const auto new_ip = c.emu.read_instruction_pointer();
                c.win_emu.abi().instruction_pointer(c.emu, new_ip + c.win_emu.abi().syscall_abi().syscall_instruction_size());
            }

            c.write_status = false;
            return {};
        }
    }

    std::vector<uint8_t> capture_thread_context(windows_emulator& win_emu, vcpu_context& vcpu, emulator_thread& thread)
    {
        const syscall_context c{.win_emu = win_emu, .emu = vcpu.cpu, .vcpu = vcpu, .proc = win_emu.process};
        const auto capture = [&]<typename Context>(Context context) {
            syscalls::access_thread_context<Context>(c, thread, [&] {
                syscalls::store_context(c, thread, context);
                return false;
            });
            std::vector<uint8_t> bytes(sizeof(context));
            memcpy(bytes.data(), &context, sizeof(context));
            return bytes;
        };

        if (dynamic_cast<arm64_cpu*>(&vcpu.cpu))
        {
            arm64_context context{};
            context.ContextFlags = arm64_context_all;
            return capture(context);
        }

        CONTEXT64 context{};
        context.ContextFlags = CONTEXT64_ALL;
        return capture(context);
    }

    bool apply_thread_context(windows_emulator& win_emu, vcpu_context& vcpu, emulator_thread& thread, const std::span<const uint8_t> bytes)
    {
        const syscall_context c{.win_emu = win_emu, .emu = vcpu.cpu, .vcpu = vcpu, .proc = win_emu.process};
        const auto apply = [&]<typename Context>(Context context) {
            if (bytes.size() < sizeof(context))
            {
                return false;
            }
            memcpy(&context, bytes.data(), sizeof(context));
            syscalls::access_thread_context<Context>(c, thread, [&] {
                syscalls::load_context(c, context);
                syscalls::keep_trap_frame(c, thread, context);
                syscalls::remember_branch_step_after_context_write(c, thread, context);
                if constexpr (std::is_same_v<Context, arm64_context>)
                {
                    // X18 always addresses the thread's TEB; the kernel does not take it from a user context.
                    c.win_emu.abi().install_thread_environment(c.emu, thread.teb64->value());
                }
                return true;
            });
            return true;
        };

        if (dynamic_cast<arm64_cpu*>(&vcpu.cpu))
        {
            return apply(arm64_context{});
        }

        return apply(CONTEXT64{});
    }

    namespace
    {
        bool runs_x86_code(guest_cpu& cpu)
        {
            auto* x64 = dynamic_cast<x86_64_cpu*>(&cpu);
            if (!x64)
            {
                return false;
            }

            const auto bitness = segment_utils::get_segment_bitness(*x64, x64->reg<uint16_t>(x86_register::cs));
            return bitness && *bitness == segment_utils::segment_bitness::bit32;
        }
    }

    std::vector<uint8_t> capture_wow64_thread_context(windows_emulator& win_emu, vcpu_context& vcpu, emulator_thread& thread)
    {
        if (!win_emu.process.is_wow64_process || !thread.wow64_cpu_reserved)
        {
            return {};
        }

        const syscall_context c{.win_emu = win_emu, .emu = vcpu.cpu, .vcpu = vcpu, .proc = win_emu.process};
        std::optional<WOW64_CONTEXT> context{};
        syscalls::access_thread_context<CONTEXT64>(c, thread, [&] {
            if (runs_x86_code(c.emu))
            {
                CONTEXT64 native{};
                native.ContextFlags = CONTEXT64_ALL;
                syscalls::store_context(c, thread, native);
                context = make_wow64_context(native);
            }
            return false;
        });

        if (!context)
        {
            context = thread.wow64_cpu_reserved->read().Context;
        }

        std::vector<uint8_t> bytes(sizeof(WOW64_CONTEXT));
        memcpy(bytes.data(), &*context, sizeof(WOW64_CONTEXT));
        return bytes;
    }

    bool apply_wow64_thread_context(windows_emulator& win_emu, vcpu_context& vcpu, emulator_thread& thread,
                                    const std::span<const uint8_t> bytes)
    {
        if (!win_emu.process.is_wow64_process || !thread.wow64_cpu_reserved || bytes.size() < sizeof(WOW64_CONTEXT))
        {
            return false;
        }

        WOW64_CONTEXT update{};
        memcpy(&update, bytes.data(), sizeof(update));

        const syscall_context c{.win_emu = win_emu, .emu = vcpu.cpu, .vcpu = vcpu, .proc = win_emu.process};
        bool in_registers = false;
        syscalls::access_thread_context<CONTEXT64>(c, thread, [&] {
            if (!runs_x86_code(c.emu))
            {
                // wow64cpu reloads the saved copy below without the debug registers, so PspWow64SetContextThread sets
                // them on the native context of a thread outside 32-bit code too, as the direct setter does.
                if ((update.ContextFlags & CONTEXT_DEBUG_REGISTERS_32) != CONTEXT_DEBUG_REGISTERS_32)
                {
                    return false;
                }

                const auto debug_registers = syscalls::widened_wow64_debug_registers(update);
                cpu_context::restore(c.x64_cpu(), debug_registers, c.proc.is_wow64_process);
                syscalls::keep_trap_frame(c, thread, debug_registers);
                syscalls::remember_branch_step_after_context_write(c, thread, debug_registers);
                return true;
            }

            CONTEXT64 native{};
            native.ContextFlags = CONTEXT64_ALL;
            syscalls::store_context(c, thread, native);
            auto merged = make_wow64_context(native);
            syscalls::merge_wow64_context(merged, update);

            native.Rax = merged.Eax;
            native.Rbx = merged.Ebx;
            native.Rcx = merged.Ecx;
            native.Rdx = merged.Edx;
            native.Rsi = merged.Esi;
            native.Rdi = merged.Edi;
            native.Rbp = merged.Ebp;
            native.Rsp = merged.Esp;
            native.Rip = merged.Eip;
            native.EFlags = merged.EFlags;
            native.Dr0 = merged.Dr0;
            native.Dr1 = merged.Dr1;
            native.Dr2 = merged.Dr2;
            native.Dr3 = merged.Dr3;
            native.Dr6 = merged.Dr6;
            native.Dr7 = merged.Dr7;
            syscalls::load_context(c, native);
            syscalls::keep_trap_frame(c, thread, native);
            syscalls::remember_branch_step_after_context_write(c, thread, native);
            in_registers = true;
            return true;
        });

        if (!in_registers)
        {
            thread.wow64_cpu_reserved->access([&](WOW64_CPURESERVED& reserved) {
                reserved.Flags |= WOW64_CPURESERVED_FLAG_RESET_STATE;
                syscalls::merge_wow64_context(reserved.Context, update);
            });
        }

        return true;
    }

} // namespace sogen
