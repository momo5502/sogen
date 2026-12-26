#pragma once

#include "windows_emulator.hpp"
#include "arch/syscall_abi.hpp"
#include <algorithm>
#include <bit>
#include <ctime>
#include <platform/primitives.hpp>
#include "devices/named_pipe.hpp"

namespace sogen
{

    template <typename Traits>
    NTSTATUS validate_object_attributes(const emulator_object<OBJECT_ATTRIBUTES<Traits>>& object_attributes)
    {
        constexpr uint32_t valid_object_attributes = 0x00001FF2;
        if (object_attributes && (object_attributes.read().Attributes & ~valid_object_attributes) != 0)
        {
            return STATUS_INVALID_PARAMETER;
        }

        return STATUS_SUCCESS;
    }

    template <typename Traits>
    handle_attributes get_handle_attributes(const emulator_object<OBJECT_ATTRIBUTES<Traits>>& object_attributes)
    {
        handle_attributes attributes{};
        if (object_attributes)
        {
            attributes.inherit = (object_attributes.read().Attributes & OBJ_INHERIT) != 0;
        }

        return attributes;
    }

    struct completion_state;

    struct user_callback_result
    {
        uint64_t value{};
        uint32_t output_size{};
        uint64_t output{};
    };

    static_assert(sizeof(user_callback_result) == 24);
    static_assert(offsetof(user_callback_result, output) == 16);

    struct syscall_context
    {
        windows_emulator& win_emu;
        // The virtual CPU that issued this syscall. Register and memory access must go
        // through this CPU, not windows_emulator::emu() (which always resolves vCPU 0).
        guest_cpu& emu;
        vcpu_context& vcpu;
        process_context& proc;
        mutable bool write_status{true};
        mutable bool retrigger_syscall{false};

        mutable bool run_callback{false};
        bool is_callback_completion{false};
        completion_state* current_completion_state{};
        user_callback_result previous_callback_result{};
        // The stack pointer at the syscall instruction, as the kernel's trap frame keeps it through the callbacks the call
        // makes: guest structures pushed for a callback sit below it.
        uint64_t trap_stack_pointer{};

        emulator_thread& thread() const
        {
            return this->vcpu.thread();
        }

        x86_64_cpu& x64_cpu() const
        {
            auto* cpu = dynamic_cast<x86_64_cpu*>(&this->emu);
            if (!cpu)
            {
                throw std::runtime_error("This operation is only implemented for x86-64 guest CPUs");
            }

            return *cpu;
        }

        template <typename T>
        T get_callback_result() const
        {
            if (!this->is_callback_completion)
            {
                throw std::runtime_error("Attempted to get callback result in a non-completion context");
            }
            return static_cast<T>(this->previous_callback_result.value);
        }

        const user_callback_result& get_callback_result_object() const
        {
            if (!this->is_callback_completion)
            {
                throw std::runtime_error("Attempted to get callback result in a non-completion context");
            }
            return this->previous_callback_result;
        }

        template <typename T>
        T& get_completion_state() const
        {
            if (!this->is_callback_completion)
            {
                throw std::runtime_error("Attempted to get callback state in a non-completion context");
            }
            if (!this->current_completion_state)
            {
                throw std::runtime_error("No state object was assigned to this completion");
            }
            return dynamic_cast<T&>(*this->current_completion_state);
        }
    };

    // The ZeroBits of NtAllocateVirtualMemory/NtMapViewOfSection as the highest address an allocator-chosen range may end at.
    // Below 32 it counts zero bits on top of the 32 high-order bits that are always zero, so 1 keeps a range below 2 GB,
    // which 64-bit LuaJIT relies on (checked on Windows 11). From 32 it is a mask, of which only the leading zero bits
    // count (Wine's tests confirm this on Windows with 0x1aaaaaaa). The WoW64 thunks pass 0xFFFEFFFF for every request of
    // 32-bit code, which keeps that code's memory where its pointers reach.
    inline uint64_t highest_address_for_zero_bits(const uint64_t zero_bits)
    {
        constexpr uint64_t unrestricted = MAX_ALLOCATION_END_EXCL - 1;
        if (zero_bits == 0)
        {
            return unrestricted;
        }

        const auto high_zero_bits = zero_bits < 32 ? 32 + static_cast<int>(zero_bits) : std::countl_zero(zero_bits);
        return std::min(~uint64_t{0} >> high_zero_bits, unrestricted);
    }

    // What NtAllocateVirtualMemory answers, when it chooses the address, a ZeroBits that leaves no room below the first 64 KiB:
    // a ceiling of exactly 64 KiB finds no free range, anything lower is rejected outright (measured on Windows 11 for every
    // value up to 0x30000). With an explicit base address Windows ignores most of these values.
    inline NTSTATUS check_zero_bits_of_allocation(const uint64_t zero_bits)
    {
        constexpr uint64_t lowest_allocation_end = 0x10000;
        const auto highest_address = highest_address_for_zero_bits(zero_bits);
        if (highest_address + 1 < lowest_allocation_end)
        {
            return STATUS_INVALID_PARAMETER;
        }

        return highest_address + 1 == lowest_allocation_end ? STATUS_CONFLICTING_ADDRESSES : STATUS_SUCCESS;
    }

    // NtMapViewOfSection accepts up to 21 effective ZeroBits, even when the resulting range cannot hold an allocation.
    inline NTSTATUS check_zero_bits_of_section(const uint64_t zero_bits)
    {
        return highest_address_for_zero_bits(zero_bits) < highest_address_for_zero_bits(21) ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
    }

    // [address, address + size) as a kernel access to it from the thread (none: outside every stack) finds it, page by page in address
    // order (19041's MiAccessCheck, then MiCheckForUserStackOverflow for a guard page): memory that is not committed or does not allow the
    // access's first touch faults with STATUS_ACCESS_VIOLATION. A guard page then loses its guard and grows the thread's stack, which lets
    // the access go on, overflows it (STATUS_STACK_OVERFLOW) or, outside its stacks, faults with STATUS_GUARD_PAGE_VIOLATION. The page
    // must then allow the whole access. The code under try returns that status.
    inline NTSTATUS access_range(memory_manager& memory, const emulator_thread* thread, const uint64_t address, const uint64_t size,
                                 const memory_permission touch, const memory_permission access)
    {
        const auto end = address + size;
        if (address == 0 || end < address)
        {
            return STATUS_ACCESS_VIOLATION;
        }

        for (auto current = address; current < end;)
        {
            const auto region = memory.get_region_info(current);
            if (!region.is_committed || (region.permissions.common & touch) != touch)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            if (region.permissions.is_guarded())
            {
                const auto page = page_align_down(current);
                if (!memory.release_guard_page(page))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                const auto fault = thread ? thread->handle_stack_guard_fault(page) : stack_guard_fault::outside_stack;
                if (fault != stack_guard_fault::grown)
                {
                    return fault == stack_guard_fault::overflow ? STATUS_STACK_OVERFLOW : STATUS_GUARD_PAGE_VIOLATION;
                }

                continue;
            }

            if ((region.permissions.common & access) != access)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            current = region.start + region.length;
        }

        return STATUS_SUCCESS;
    }

    // A probe touches each page by reading it, also when it probes for writing, which writes the page back after that.
    inline NTSTATUS probe_range(memory_manager& memory, const emulator_thread* thread, const uint64_t address, const uint64_t size,
                                const memory_permission access)
    {
        return access_range(memory, thread, address, size, memory_permission::read, access);
    }

    // A plain store, as a copy-out under try makes one: a page the thread may not write faults before its guard is looked at.
    inline NTSTATUS store_range(memory_manager& memory, const emulator_thread* thread, const uint64_t address, const uint64_t size)
    {
        return access_range(memory, thread, address, size, memory_permission::write, memory_permission::write);
    }

    // A probe from the calling thread.
    inline NTSTATUS probe_range(windows_emulator& win_emu, const uint64_t address, const uint64_t size, const memory_permission access)
    {
        return probe_range(win_emu.memory, win_emu.active_thread(), address, size, access);
    }

    inline bool is_readable_range(windows_emulator& win_emu, const uint64_t address, const uint64_t size)
    {
        return probe_range(win_emu, address, size, memory_permission::read) == STATUS_SUCCESS;
    }

    inline bool is_writable_range(windows_emulator& win_emu, const uint64_t address, const uint64_t size)
    {
        return probe_range(win_emu, address, size, memory_permission::write) == STATUS_SUCCESS;
    }

    inline NTSTATUS check_handle_type(const handle h, const handle_types::type expected_type)
    {
        if (h.value.type == expected_type)
        {
            return STATUS_SUCCESS;
        }

        return h.value.type == handle_types::reserved ? STATUS_INVALID_HANDLE : STATUS_OBJECT_TYPE_MISMATCH;
    }

    inline void attach_wow64_io_status_block(const syscall_context& c, io_device_context& context)
    {
        if (c.proc.is_wow64_process && context.io_status_block)
        {
            const auto native_iosb = context.io_status_block.read();
            if (native_iosb.Pointer != 0)
            {
                context.wow64_io_status_block.set_address(static_cast<emulator_pointer>(native_iosb.Pointer));
            }
        }
    }

    inline uint64_t get_syscall_argument(const syscall_context& context, const size_t index)
    {
        const auto argument_stack_pointer = context.is_callback_completion ? std::optional{context.trap_stack_pointer} : std::nullopt;
        return context.win_emu.abi().syscall_argument(context.emu, index, argument_stack_pointer);
    }

    inline void set_engine_last_error(const syscall_context& c, uint32_t last_error)
    {
        c.vcpu.active_thread->teb64->field<ULONG>(offsetof(TEB64, LastErrorValue)).write(static_cast<ULONG>(last_error));
    }

    inline void set_guest_last_error(const syscall_context& c, uint32_t last_error)
    {
        set_engine_last_error(c, last_error);

        if (const auto& teb32 = c.vcpu.active_thread->teb32)
        {
            teb32->field<ULONG>(offsetof(TEB32, LastErrorValue)).write(static_cast<ULONG>(last_error));
        }
    }

    inline bool is_uppercase(const char character)
    {
        return toupper(character) == character;
    }

    inline bool is_syscall(const std::string_view name)
    {
        return name.starts_with("Nt") && name.size() > 3 && is_uppercase(name[2]);
    }

    constexpr std::array<std::u16string_view, 2> dos_named_pipe_prefixes{u"\\??\\Pipe\\", u"\\DosDevices\\Pipe\\"};

    inline bool is_named_pipe_path(const std::u16string_view& filename)
    {
        return utils::string::starts_with_ignore_case(filename, {u"\\Device\\NamedPipe\\"}) ||
               std::ranges::any_of(dos_named_pipe_prefixes, [&](const std::u16string_view prefix) {
                   return utils::string::starts_with_ignore_case(filename, prefix);
               });
    }

    inline std::optional<uint32_t> extract_syscall_id(const exported_symbol& symbol, std::span<const std::byte> data)
    {
        return x86_64_syscall_abi_instance().scan_syscall_id(symbol, data);
    }

    inline std::map<uint64_t, std::string> find_syscalls(const exported_symbols& exports, std::span<const std::byte> data,
                                                         const arch_syscall_abi& abi = x86_64_syscall_abi_instance())
    {
        std::map<uint64_t, std::string> syscalls{};

        for (const auto& symbol : exports)
        {
            const auto id = abi.scan_syscall_id(symbol, data);
            if (id)
            {
                auto& entry = syscalls[*id];

                if (!entry.empty())
                {
                    throw std::runtime_error("Syscall with id " + std::to_string(*id) + ", which is mapping to " + symbol.name +
                                             ", was already mapped to " + entry);
                }

                entry = symbol.name;
            }
        }

        return syscalls;
    }

    inline void map_syscalls(std::map<uint64_t, syscall_handler_entry>& handlers, std::map<uint64_t, std::string> syscalls)
    {
        for (auto& [id, name] : syscalls)
        {
            auto& entry = handlers[id];

            if (!entry.name.empty())
            {
                throw std::runtime_error("Syscall with id " + std::to_string(id) + ", which is mapping to " + name +
                                         ", was previously mapped to " + entry.name);
            }

            entry.name = std::move(name);
            entry.handler = nullptr;
        }
    }

    template <typename T>
        requires(std::is_integral_v<T> || std::is_enum_v<T>)
    T resolve_argument(const syscall_context& context, const size_t index)
    {
        const auto arg = get_syscall_argument(context, index);
        return static_cast<T>(arg);
    }

    template <typename T>
        requires(std::is_same_v<std::remove_cvref_t<T>, handle>)
    handle resolve_argument(const syscall_context& context, const size_t index)
    {
        handle h{};
        h.bits = resolve_argument<uint64_t>(context, index);
        return h;
    }

    template <typename T>
        requires(std::is_same_v<T, emulator_object<typename T::value_type>>)
    T resolve_argument(const syscall_context& context, const size_t index)
    {
        const auto arg = get_syscall_argument(context, index);
        return T(context.emu.memory(), arg);
    }

    template <typename T>
    T resolve_indexed_argument(const syscall_context& context, size_t& index)
    {
        return resolve_argument<T>(context, index++);
    }

    // The token object a handle names, which is the impersonated one for the thread's pseudo handles.
    inline handle resolve_token_object(const syscall_context& c, const handle token)
    {
        if (token != CURRENT_THREAD_TOKEN && token != CURRENT_THREAD_EFFECTIVE_TOKEN)
        {
            return token;
        }

        const auto impersonation = c.vcpu.active_thread ? c.vcpu.active_thread->impersonation_token : handle{};
        if (impersonation == 0 && token == CURRENT_THREAD_EFFECTIVE_TOKEN)
        {
            return CURRENT_PROCESS_TOKEN;
        }

        return impersonation;
    }

    inline handle resolve_token(const syscall_context& c, const handle token)
    {
        const auto requested = resolve_token_object(c, token);
        if (const auto* opened = c.proc.tokens.get(requested))
        {
            return opened->identity;
        }
        return requested;
    }

    inline handle open_token(const syscall_context& c, const handle identity,
                             std::optional<std::vector<token_privilege>> privileges = std::nullopt)
    {
        token_object token{};
        token.identity = identity;
        token.privileges = std::move(privileges);
        return c.proc.tokens.store(std::move(token));
    }

    inline handle open_token(const syscall_context& c, const process_token& token)
    {
        std::optional<std::vector<token_privilege>> privileges{};
        if (token.privileges)
        {
            auto& imported = privileges.emplace();
            imported.reserve(token.privileges->size());
            for (const auto& privilege : *token.privileges)
            {
                imported.push_back({.luid = privilege.luid, .attributes = privilege.attributes});
            }
        }

        return open_token(c, handle{.bits = token.identity}, std::move(privileges));
    }

    inline NTSTATUS map_process_error(const process_error error)
    {
        switch (error)
        {
        case process_error::none:
            return STATUS_SUCCESS;
        case process_error::invalid_process:
            return STATUS_INVALID_CID;
        case process_error::permission_denied:
            return STATUS_ACCESS_DENIED;
        case process_error::resource_limit:
            return STATUS_INSUFFICIENT_RESOURCES;
        case process_error::unavailable:
            return STATUS_NOT_SUPPORTED;
        case process_error::communication_failure:
        case process_error::internal_failure:
            return STATUS_INTERNAL_ERROR;
        }

        return STATUS_INTERNAL_ERROR;
    }

    inline void write_syscall_result(const syscall_context& c, const uint64_t result, const uint64_t initial_ip)
    {
        if (c.write_status && !c.retrigger_syscall && !c.run_callback)
        {
            c.win_emu.abi().return_value(c.emu, result);
        }

        const auto new_ip = c.emu.read_instruction_pointer();
        if ((initial_ip != new_ip || c.retrigger_syscall || c.run_callback) && !c.is_callback_completion)
        {
            c.win_emu.abi().rewind_syscall(c.emu, new_ip);
        }
    }

    template <typename Result>
    void forward_syscall(const syscall_context& c, Result (*handler)())
    {
        const auto ip = c.emu.read_instruction_pointer();

        const auto ret = handler();
        write_syscall_result(c, static_cast<uint64_t>(ret), ip);
    }

    template <typename Result, typename... Args>
    void forward_syscall(const syscall_context& c, Result (*handler)(const syscall_context&, Args...))
    {
        const auto ip = c.emu.read_instruction_pointer();

        size_t index = 0;
        std::tuple<const syscall_context&, Args...> func_args{
            c, resolve_indexed_argument<std::remove_cv_t<std::remove_reference_t<Args>>>(c, index)...};

        (void)index;

        const auto ret = std::apply(handler, std::move(func_args));
        write_syscall_result(c, ret, ip);
    }

    template <auto Handler>
    syscall_handler make_syscall_handler()
    {
        return +[](const syscall_context& c) { forward_syscall(c, Handler); };
    }

    template <typename T, typename Traits>
    void write_attribute(memory_interface& emu, const PS_ATTRIBUTE<Traits>& attribute, const T& value)
    {
        if (attribute.ReturnLength)
        {
            emulator_object<typename Traits::SIZE_T>{emu, attribute.ReturnLength}.write(sizeof(T));
        }

        if (attribute.Size >= sizeof(T))
        {
            emulator_object<T>{emu, attribute.Value}.write(value);
        }
    }

    template <typename ResponseType, typename Action, typename ReturnLengthSetter>
    NTSTATUS handle_query_internal(guest_cpu& emu, const uint64_t buffer, const uint32_t length,
                                   const ReturnLengthSetter& return_length_setter, const Action& action)
    {
        constexpr auto required_size = sizeof(ResponseType);
        return_length_setter(required_size);

        if (length < required_size)
        {
            return STATUS_BUFFER_TOO_SMALL;
        }

        ResponseType obj{};
        NTSTATUS result = STATUS_SUCCESS;

        using action_result = std::invoke_result_t<Action, ResponseType&>;

        if constexpr (std::is_same_v<NTSTATUS, action_result>)
        {
            result = action(obj);
        }
        else
        {
            action(obj);
        }

        if (result == STATUS_SUCCESS && !emu.try_write_memory(buffer, &obj, sizeof(obj)))
        {
            return STATUS_ACCESS_VIOLATION;
        }

        return result;
    }

    template <typename ResponseType, typename Action, typename LengthType>
        requires(std::is_integral_v<LengthType>)
    NTSTATUS handle_query(guest_cpu& emu, const uint64_t buffer, const uint32_t length, const emulator_object<LengthType> return_length,
                          const Action& action)
    {
        const auto length_setter = [&](const size_t required_size) {
            if (return_length)
            {
                return_length.try_write(static_cast<LengthType>(required_size));
            }
        };

        return handle_query_internal<ResponseType>(emu, buffer, length, length_setter, action);
    }

    template <typename ResponseType, typename Action>
    NTSTATUS handle_query(guest_cpu& emu, const uint64_t buffer, const uint32_t length,
                          const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const Action& action)
    {
        IO_STATUS_BLOCK<EmulatorTraits<Emu64>> status_block{};

        const auto length_setter = [&](const EmulatorTraits<Emu64>::ULONG_PTR required_size) {
            status_block.Information = required_size; //
        };

        status_block.Status = handle_query_internal<ResponseType>(emu, buffer, length, length_setter, action);

        if (io_status_block)
        {
            io_status_block.write(status_block);
        }

        return status_block.Status;
    }

} // namespace sogen
