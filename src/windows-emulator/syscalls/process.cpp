#include "../std_include.hpp"
#include "../emulator_utils.hpp"
#include "../cpu_context.hpp"
#include "../syscall_utils.hpp"
#include "../devices/named_pipe.hpp"
#include "../module/module_mapping.hpp"
#include "../token.hpp"

#include <utils/finally.hpp>

#include <sys/stat.h>

namespace sogen
{

    namespace syscalls
    {
        NTSTATUS handle_NtAllocateVirtualMemory(const syscall_context& c, handle process_handle, emulator_object<uint64_t> base_address,
                                                uint64_t zero_bits, emulator_object<uint64_t> bytes_to_allocate, uint32_t allocation_type,
                                                uint32_t page_protection);

        namespace
        {
            constexpr ULONG windows_cui_subsystem = 3;
            constexpr USHORT executable_large_address_aware_image = 0x0022;
            constexpr ULONG process_create_flags_inherit_handles = 4;
            constexpr ULONG hard_error_mode_alignment_fault_fixup = 4;

            struct process_io_counters
            {
                uint64_t read_operation_count;
                uint64_t write_operation_count;
                uint64_t other_operation_count;
                uint64_t read_transfer_count;
                uint64_t write_transfer_count;
                uint64_t other_transfer_count;
            };

            static_assert(sizeof(process_io_counters) == 48);

            struct process_handle_information
            {
                ULONG handle_count;
                ULONG handle_count_high_watermark;
            };

            static_assert(sizeof(process_handle_information) == 8);

            NTSTATUS probe_output_buffer(const syscall_context& c, const uint64_t buffer, const uint32_t length)
            {
                return probe_range(c.win_emu, buffer, length, memory_permission::write);
            }

            template <typename T, typename Fill>
            NTSTATUS query_exact_size(const syscall_context& c, const uint64_t buffer, const uint32_t length,
                                      const emulator_object<uint32_t> return_length, const Fill& fill)
            {
                if (length != sizeof(T))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, buffer, length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                T value{};
                fill(value);
                c.emu.write_memory(buffer, &value, sizeof(value));

                if (return_length)
                {
                    return_length.try_write(static_cast<uint32_t>(sizeof(T)));
                }

                return STATUS_SUCCESS;
            }

            // The defaults of a process without a job: unlimited pools, page file and time. GlobalMemoryStatusEx caps the
            // available page file at PagefileLimit, so zero would report no memory at all.
            template <typename Traits>
            EMU_QUOTA_LIMITS<Traits> default_quota_limits()
            {
                using size_type = Traits::SIZE_T;
                constexpr auto unlimited = static_cast<size_type>(~0ULL);

                return {
                    .PagedPoolLimit = unlimited,
                    .NonPagedPoolLimit = unlimited,
                    .MinimumWorkingSetSize = 0xC8000,
                    .MaximumWorkingSetSize = 0x159000,
                    .PagefileLimit = unlimited,
                    .TimeLimit = -1,
                };
            }

            std::vector<std::u16string> parse_command_line(const std::u16string_view command_line)
            {
                std::vector<std::u16string> arguments{};
                size_t offset = 0;

                while (offset < command_line.size())
                {
                    while (offset < command_line.size() && (command_line[offset] == u' ' || command_line[offset] == u'\t'))
                    {
                        ++offset;
                    }

                    if (offset == command_line.size())
                    {
                        break;
                    }

                    std::u16string argument{};
                    bool quoted = false;
                    while (offset < command_line.size() && (quoted || (command_line[offset] != u' ' && command_line[offset] != u'\t')))
                    {
                        size_t slash_count = 0;
                        while (offset < command_line.size() && command_line[offset] == u'\\')
                        {
                            ++slash_count;
                            ++offset;
                        }

                        if (offset < command_line.size() && command_line[offset] == u'"')
                        {
                            argument.append(slash_count / 2, u'\\');
                            if ((slash_count % 2) != 0)
                            {
                                argument.push_back(u'"');
                            }
                            else
                            {
                                quoted = !quoted;
                            }
                            ++offset;
                            continue;
                        }

                        argument.append(slash_count, u'\\');
                        if (offset < command_line.size() && (quoted || (command_line[offset] != u' ' && command_line[offset] != u'\t')))
                        {
                            argument.push_back(command_line[offset++]);
                        }
                    }

                    arguments.push_back(std::move(argument));
                }

                return arguments;
            }

            std::unordered_map<std::string, std::string> read_environment(const syscall_context& c,
                                                                          const RTL_USER_PROCESS_PARAMETERS64& parameters)
            {
                std::unordered_map<std::string, std::string> environment{};
                if (parameters.Environment == 0 || parameters.EnvironmentSize == 0 || (parameters.EnvironmentSize % sizeof(char16_t)) != 0)
                {
                    return environment;
                }

                constexpr uint64_t maximum_environment_size = 16ULL << 20;
                if (parameters.EnvironmentSize > maximum_environment_size)
                {
                    throw std::runtime_error("Process environment is too large");
                }

                const auto environment_size = static_cast<size_t>(parameters.EnvironmentSize);
                std::u16string block(environment_size / sizeof(char16_t), u'\0');
                c.emu.read_memory(parameters.Environment, block.data(), environment_size);

                for (size_t offset = 0; offset < block.size() && block[offset] != u'\0';)
                {
                    const auto end = block.find(u'\0', offset);
                    if (end == std::u16string::npos)
                    {
                        break;
                    }

                    const std::u16string_view entry{block.data() + offset, end - offset};
                    const auto separator = entry.find(u'=', entry.starts_with(u'=') ? 1 : 0);
                    if (separator != std::u16string_view::npos)
                    {
                        environment.insert_or_assign(u16_to_u8(entry.substr(0, separator)), u16_to_u8(entry.substr(separator + 1)));
                    }

                    offset = end + 1;
                }

                return environment;
            }

            NTSTATUS process_exit_code(const process_exit& exit)
            {
                return exit.kind == process_exit_kind::runtime_failure ? STATUS_UNSUCCESSFUL : static_cast<NTSTATUS>(exit.code);
            }

            NTSTATUS reserve_thread_stack(const syscall_context& c, const handle process_handle, const uint64_t allocation_address)
            {
                const emulator_object<PROCESS_STACK_ALLOCATION_INFORMATION> allocation{c.emu, allocation_address};
                const auto requested = allocation.read();
                const emulator_object<uint64_t> stack_base{c.emu,
                                                           allocation_address + offsetof(PROCESS_STACK_ALLOCATION_INFORMATION, StackBase)};
                const emulator_object<uint64_t> reserve_size{c.emu, allocation_address +
                                                                        offsetof(PROCESS_STACK_ALLOCATION_INFORMATION, ReserveSize)};

                stack_base.write(0);
                const auto status = handle_NtAllocateVirtualMemory(c, process_handle, stack_base, requested.ZeroBits, reserve_size,
                                                                   MEM_RESERVE, PAGE_READWRITE);

                // Windows reports only the stack base and leaves the requested size as the caller passed it.
                reserve_size.write(requested.ReserveSize);
                return status;
            }

            NTSTATUS allocate_thread_stack(const syscall_context& c, const handle process_handle, const uint64_t information,
                                           const uint32_t length)
            {
                if (length == sizeof(PROCESS_STACK_ALLOCATION_INFORMATION))
                {
                    return reserve_thread_stack(c, process_handle, information);
                }

                if (length != sizeof(PROCESS_STACK_ALLOCATION_INFORMATION_EX))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const auto extended = c.emu.read_memory<PROCESS_STACK_ALLOCATION_INFORMATION_EX>(information);
                if (extended.PreferredNode != 0 || extended.Reserved0 != 0 || extended.Reserved1 != 0 || extended.Reserved2 != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                return reserve_thread_stack(c, process_handle, information + offsetof(PROCESS_STACK_ALLOCATION_INFORMATION_EX, AllocInfo));
            }

            // 19041's IoCreateFileEx, then MiCreateImageFileMap's checks.
            NTSTATUS image_section_status(const file_system& file_sys, const windows_path& path)
            {
                if (const auto file_stat = file_sys.stat(path); file_stat && (file_stat->st_mode & S_IFMT) == S_IFDIR)
                {
                    return STATUS_FILE_IS_A_DIRECTORY;
                }

                const auto input = file_sys.open_read(path);
                if (!input.file)
                {
                    return input.status;
                }

                std::vector<std::byte> image{};
                return file_system::read_file(*input.file, &image) ? check_image(image) : STATUS_INVALID_FILE_FOR_SECTION;
            }
        }

        NTSTATUS handle_NtCreateUserProcess(const syscall_context& c, const emulator_object<handle> process_handle,
                                            const emulator_object<handle> thread_handle, const ACCESS_MASK /*process_desired_access*/,
                                            const ACCESS_MASK /*thread_desired_access*/,
                                            const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> process_object_attributes,
                                            const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> thread_object_attributes,
                                            const ULONG process_flags, const ULONG /*thread_flags*/,
                                            const emulator_object<RTL_USER_PROCESS_PARAMETERS64> process_parameters,
                                            const emulator_object<PS_CREATE_INFO<EmulatorTraits<Emu64>>> create_info,
                                            const emulator_object<PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>> attribute_list)
        {
            if (const auto status = validate_object_attributes(process_object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (const auto status = validate_object_attributes(thread_object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            auto* manager = c.win_emu.processes();
            if (!manager)
            {
                return STATUS_NOT_SUPPORTED;
            }

            if (!process_handle || !thread_handle || !process_parameters || !create_info)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto parameters = process_parameters.read();
            auto creation = create_info.read();
            if (creation.Size < sizeof(creation))
            {
                return STATUS_INVALID_PARAMETER;
            }

            size_t attribute_count = 0;
            if (attribute_list)
            {
                constexpr auto entry_size = sizeof(PS_ATTRIBUTE<EmulatorTraits<Emu64>>);
                constexpr auto header_size = sizeof(PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>) - entry_size;
                const auto total_length = attribute_list.read().TotalLength;
                if (total_length < header_size || (total_length - header_size) % entry_size != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                attribute_count = static_cast<size_t>((total_length - header_size) / entry_size);
            }

            const auto original_command_line = read_unicode_string(c.emu, parameters.CommandLine);
            auto command_line = parse_command_line(original_command_line);

            process_create_request request{};
            request.command_line = u16_to_u8(original_command_line);
            request.parent_process_id = c.proc.process_id;
            utils::buffer_serializer registry_state{};
            c.win_emu.registry.serialize_runtime_state(registry_state);
            const auto& bytes = registry_state.get_buffer();
            request.registry_state.assign(reinterpret_cast<const uint8_t*>(bytes.data()),
                                          reinterpret_cast<const uint8_t*>(bytes.data()) + bytes.size());
            const windows_path application_path{read_unicode_string(c.emu, parameters.ImagePathName)};
            request.application = u16_to_u8(application_path.u16string());
            request.working_directory =
                u16_to_u8(windows_path(read_unicode_string(c.emu, parameters.CurrentDirectory.DosPath)).u16string());
            request.environment = read_environment(c, parameters);
            request.standard_input = parameters.StandardInput;
            request.standard_output = parameters.StandardOutput;
            request.standard_error = parameters.StandardError;
            std::unordered_map<const io_device*, uint64_t> inherited_files;
            const auto inherit_object = [&](const handle h) {
                if (std::ranges::any_of(request.inherited_objects, [&](const auto& entry) { return entry.guest_handle == h.bits; }))
                {
                    return;
                }
                if (auto shared = c.proc.share_object(h, c.win_emu.memory.can_alias_host_memory_anywhere()))
                {
                    request.inherited_objects.push_back(std::move(*shared));
                }
            };
            const auto inherit_pipe = [&](const handle h) -> NTSTATUS {
                inherit_object(h);
                if (std::ranges::any_of(request.inherited_pipes, [&](const auto& entry) { return entry.guest_handle == h.bits; }))
                {
                    return STATUS_SUCCESS;
                }
                const auto* container = c.proc.devices.get(h);
                const auto* pipe = container ? container->get_internal_device<named_pipe>() : nullptr;
                if (pipe && pipe->endpoint)
                {
                    if (pipe->read_mode != 0)
                    {
                        return STATUS_NOT_SUPPORTED;
                    }
                    const auto [file, inserted] = inherited_files.try_emplace(pipe, h.bits);
                    const auto inheritable = c.proc.devices.attributes_of(h).inherit;
                    request.inherited_pipes.push_back(
                        {.guest_handle = h.bits,
                         .file_id = file->second,
                         .endpoint = pipe->endpoint,
                         .name = u16_to_u8(pipe->name),
                         .access = container->granted_access,
                         .pipe_type = pipe->pipe_type,
                         .read_mode = pipe->read_mode,
                         .completion_mode = pipe->completion_mode,
                         .create_options = pipe->create_options,
                         .completion_notification_flags =
                             container->prepare_io_context(io_device_context{c.emu}).completion_notification_flags,
                         .inherit = inheritable});
                }
                return STATUS_SUCCESS;
            };
            handle debug_object_handle{};
            for (size_t i = 0; i < attribute_count; ++i)
            {
                const emulator_object<PS_ATTRIBUTE<EmulatorTraits<Emu64>>> attributes{
                    c.emu, attribute_list.value() + offsetof(PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>, Attributes)};
                const auto attribute = attributes.read(i);
                if ((attribute.Attribute & PS_ATTRIBUTE_NUMBER_MASK) == PsAttributeDebugObject)
                {
                    debug_object_handle.bits = attribute.Value;
                }
            }

            if (debug_object_handle.bits)
            {
                if (!c.proc.debug_objects.get(debug_object_handle))
                {
                    return STATUS_INVALID_HANDLE;
                }
                request.debugged = true;
            }

            bool explicit_handle_list{};
            for (size_t i = 0; i < attribute_count; ++i)
            {
                const emulator_object<PS_ATTRIBUTE<EmulatorTraits<Emu64>>> attributes{
                    c.emu, attribute_list.value() + offsetof(PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>, Attributes)};
                const auto attribute = attributes.read(i);
                if ((attribute.Attribute & PS_ATTRIBUTE_NUMBER_MASK) != PsAttributeHandleList)
                {
                    continue;
                }
                if (!(process_flags & process_create_flags_inherit_handles))
                {
                    continue;
                }
                explicit_handle_list = true;
                if (attribute.Size % sizeof(handle) != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const emulator_object<handle> handles{c.emu, attribute.ValuePtr};
                for (size_t j = 0; j < attribute.Size / sizeof(handle); ++j)
                {
                    const auto status = inherit_pipe(handles.read(j));
                    if (!NT_SUCCESS(status))
                    {
                        return status;
                    }
                }
            }
            if (!explicit_handle_list && (process_flags & process_create_flags_inherit_handles))
            {
                for (const auto& [handle, device] : c.proc.devices.handle_entries())
                {
                    if (device->get_internal_device<named_pipe>() && c.proc.devices.attributes_of(handle).inherit)
                    {
                        const auto status = inherit_pipe(handle);
                        if (!NT_SUCCESS(status))
                        {
                            return status;
                        }
                    }
                }
                std::vector<handle> inheritable_objects{};
                // Inheritance is a property of the handle, so each value is asked rather than each object.
                const auto collect_inheritable = [&](auto& objects) {
                    for (const auto& [object_handle, object] : objects.handle_entries())
                    {
                        if (objects.attributes_of(object_handle).inherit)
                        {
                            inheritable_objects.push_back(object_handle);
                        }
                    }
                };
                collect_inheritable(c.proc.sections);
                collect_inheritable(c.proc.events);
                collect_inheritable(c.proc.mutants);
                for (const auto object_handle : inheritable_objects)
                {
                    inherit_object(object_handle);
                }
            }
            for (auto* standard : {&request.standard_input, &request.standard_output, &request.standard_error})
            {
                const auto* device = c.proc.devices.get(*standard);
                if (device && device->get_internal_device<named_pipe>() &&
                    std::ranges::none_of(request.inherited_pipes, [&](const auto& pipe) { return pipe.guest_handle == *standard; }))
                {
                    *standard = 0;
                }
            }

            if (!command_line.empty())
            {
                request.argument0 = u16_to_u8(command_line.front());
                command_line.erase(command_line.begin());
            }
            request.arguments.reserve(command_line.size());
            for (const auto& argument : command_line)
            {
                request.arguments.push_back(u16_to_u8(argument));
            }

            if (request.application.empty())
            {
                return STATUS_INVALID_PARAMETER;
            }

            // 19041's NtCreateUserProcess opens the image and creates its section before SeSubProcessToken checks the policy.
            if (!c.win_emu.child_processes_allowed())
            {
                const auto status = image_section_status(c.win_emu.file_sys, application_path);
                return status == STATUS_SUCCESS ? STATUS_CHILD_PROCESS_BLOCKED : status;
            }

            const auto image = pe_architecture_detector::detect_from_file(c.win_emu.file_sys, application_path);
            const auto child_is_wow64 = image.is_valid() && image.architecture == winpe::pe_arch::pe32;

            const auto result = manager->create_process(std::move(request));
            if (!result)
            {
                return map_process_error(result.error);
            }
            const auto process_id = result.process.identity.process_id;
            const auto thread_id = result.thread_id;

            const auto child_process_handle =
                c.proc.processes.store(make_emulator_process(result.process), get_handle_attributes(process_object_attributes));

            if (auto* debugger = c.proc.debug_objects.get(debug_object_handle))
            {
                debugger->debuggees.push_back(
                    {.process = result.process.handle.value, .identity = result.process.identity, .thread_ids = {thread_id}});
            }

            managed_process_thread initial_thread{};
            initial_thread.process = result.process.handle;
            initial_thread.process_id = process_id;
            initial_thread.thread_id = thread_id;
            const auto child_thread_handle = c.proc.managed_threads.store(std::move(initial_thread));
            (void)c.proc.managed_threads.set_attributes(child_thread_handle, get_handle_attributes(thread_object_attributes));

            process_handle.write(child_process_handle);
            thread_handle.write(child_thread_handle);

            creation.State = PsCreateSuccess;
            creation.SuccessState = {};
            creation.SuccessState.CurrentParameterFlags = parameters.Flags;
            creation.SuccessState.PebAddressNative = result.process.identity.native_environment;
            creation.SuccessState.PebAddressWow64 = static_cast<uint32_t>(result.process.identity.compatibility_environment);
            creation.SuccessState.UserProcessParametersNative = result.native_parameters;
            creation.SuccessState.UserProcessParametersWow64 = static_cast<uint32_t>(result.compatibility_parameters);
            create_info.write(creation);

            if (attribute_list)
            {
                const emulator_object<PS_ATTRIBUTE<EmulatorTraits<Emu64>>> attributes{
                    c.emu, attribute_list.value() + offsetof(PS_ATTRIBUTE_LIST<EmulatorTraits<Emu64>>, Attributes)};
                for (size_t i = 0; i < attribute_count; ++i)
                {
                    const auto attribute = attributes.read(i);
                    const auto type = attribute.Attribute & PS_ATTRIBUTE_NUMBER_MASK;
                    if (type == PsAttributeClientId && attribute.ValuePtr && attribute.Size >= sizeof(CLIENT_ID64))
                    {
                        c.emu.write_memory<CLIENT_ID64>(attribute.ValuePtr, {.UniqueProcess = process_id, .UniqueThread = thread_id});
                        if (attribute.ReturnLength)
                        {
                            c.emu.write_memory<EmulatorTraits<Emu64>::SIZE_T>(attribute.ReturnLength, sizeof(CLIENT_ID64));
                        }
                    }
                    else if (type == PsAttributeImageInfo && attribute.ValuePtr &&
                             attribute.Size >= sizeof(SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>>))
                    {
                        SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>> image_info{};
                        image_info.MaximumStackSize = 1ULL << 20;
                        image_info.CommittedStackSize = 0x1000;
                        image_info.SubSystemType = windows_cui_subsystem;
                        image_info.SubSystemMajorVersion = 6;
                        image_info.MajorOperatingSystemVersion = 6;
                        image_info.ImageCharacteristics = executable_large_address_aware_image;
                        image_info.Machine = child_is_wow64 ? PEMachineType::I386 : PEMachineType::AMD64;
                        image_info.ImageContainsCode = TRUE;
                        c.emu.write_memory(attribute.ValuePtr, &image_info, sizeof(image_info));
                        if (attribute.ReturnLength)
                        {
                            c.emu.write_memory<EmulatorTraits<Emu64>::SIZE_T>(attribute.ReturnLength, sizeof(image_info));
                        }
                    }
                }
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQueryInformationProcess(const syscall_context& c, const handle process_handle, const uint32_t info_class,
                                                  const uint64_t process_information, const uint32_t process_information_length,
                                                  const emulator_object<uint32_t> return_length)
        {
            if (info_class >= MaxProcessInfoClass)
            {
                c.win_emu.log.error("Unsupported NtQueryInformationProcess info class: 0x%X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            if (return_length)
            {
                if (const auto status = probe_range(c.win_emu, return_length.value(), sizeof(uint32_t), memory_permission::write);
                    status != STATUS_SUCCESS)
                {
                    return status;
                }
            }

            if (!c.proc.is_current_process_handle(process_handle))
            {
                const auto* managed = c.proc.processes.get(process_handle);
                if (managed && managed->process)
                {
                    if (!c.win_emu.processes())
                    {
                        return STATUS_NOT_SUPPORTED;
                    }

                    if (info_class == ProcessWow64Information)
                    {
                        return handle_query<EmulatorTraits<Emu64>::ULONG_PTR>(
                            c.emu, process_information, process_information_length, return_length,
                            [&](EmulatorTraits<Emu64>::ULONG_PTR& peb32) { peb32 = managed->compatibility_environment; });
                    }

                    if (info_class == ProcessCommandLineInformation)
                    {
                        if (managed->command_line.empty())
                        {
                            return STATUS_NOT_FOUND;
                        }

                        const auto length = static_cast<USHORT>(managed->command_line.size() * sizeof(char16_t));
                        const auto max_length = static_cast<USHORT>(length + sizeof(char16_t));
                        const auto required_length = static_cast<uint32_t>(max_length + sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>));
                        if (return_length)
                        {
                            return_length.write(required_length);
                        }
                        if (process_information_length < required_length)
                        {
                            return STATUS_INFO_LENGTH_MISMATCH;
                        }

                        if (const auto status = probe_output_buffer(c, process_information, required_length); status != STATUS_SUCCESS)
                        {
                            return status;
                        }

                        const auto buffer_start = process_information + sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>);
                        c.emu.write_memory(process_information, UNICODE_STRING<EmulatorTraits<Emu64>>{
                                                                    .Length = length, .MaximumLength = max_length, .Buffer = buffer_start});
                        c.emu.write_memory(buffer_start, managed->command_line.c_str(), max_length);
                        return STATUS_SUCCESS;
                    }

                    if (info_class == ProcessTimes)
                    {
                        return handle_query<KERNEL_USER_TIMES>(c.emu, process_information, process_information_length, return_length,
                                                               [](KERNEL_USER_TIMES& times) { times = {}; });
                    }

                    if (info_class == ProcessCycleTime)
                    {
                        const auto cycles = c.win_emu.processes()->cycle_time(managed->process);
                        if (cycles.error != process_error::none)
                        {
                            return map_process_error(cycles.error);
                        }
                        return handle_query<PROCESS_CYCLE_TIME_INFORMATION>(c.emu, process_information, process_information_length,
                                                                            return_length, [&](PROCESS_CYCLE_TIME_INFORMATION& info) {
                                                                                info = {.AccumulatedCycles = cycles.cycles,
                                                                                        .CurrentCycleCount = 0};
                                                                            });
                    }

                    if (info_class != ProcessBasicInformation)
                    {
                        return STATUS_NOT_SUPPORTED;
                    }

                    const auto status = c.win_emu.processes()->exit_status(managed->process);
                    if (!status)
                    {
                        return map_process_error(status.error);
                    }

                    const auto init_process_info = [&](PROCESS_BASIC_INFORMATION64& basic_info) {
                        basic_info = {};
                        basic_info.ExitStatus = status.status ? process_exit_code(*status.status) : STATUS_PENDING;
                        basic_info.PebBaseAddress = managed->native_environment;
                        basic_info.UniqueProcessId = managed->id;
                        basic_info.InheritedFromUniqueProcessId = managed->parent_id;
                    };

                    switch (process_information_length)
                    {
                    case sizeof(PROCESS_BASIC_INFORMATION64):
                        return handle_query<PROCESS_BASIC_INFORMATION64>(c.emu, process_information, process_information_length,
                                                                         return_length, init_process_info);
                    case sizeof(PROCESS_EXTENDED_BASIC_INFORMATION):
                        return handle_query<PROCESS_EXTENDED_BASIC_INFORMATION>(c.emu, process_information, process_information_length,
                                                                                return_length,
                                                                                [&](PROCESS_EXTENDED_BASIC_INFORMATION& ext) {
                                                                                    ext = {};
                                                                                    ext.Size = sizeof(PROCESS_EXTENDED_BASIC_INFORMATION);
                                                                                    init_process_info(ext.BasicInfo);
                                                                                });
                    default:
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }
                }

                // Both handles are synthetic and report an active process; Steam's guest API relies on this for
                // its GetExitCodeProcess liveness check. Only ProcessBasicInformation is supported, as falling
                // through to the default for other classes would stop the emulator.
                if (process_handle == STEAM_PROCESS_HANDLE || process_handle == PARENT_PROCESS_HANDLE)
                {
                    if (info_class != ProcessBasicInformation)
                    {
                        return STATUS_NOT_SUPPORTED;
                    }

                    const auto init_external_process_info = [&](PROCESS_BASIC_INFORMATION64& basic_info) {
                        basic_info = {};
                        basic_info.ExitStatus = STATUS_PENDING; // STILL_ACTIVE
                        basic_info.UniqueProcessId =
                            process_handle == PARENT_PROCESS_HANDLE ? c.proc.parent_process_id : STEAM_FAKE_PROCESS_ID;
                    };

                    switch (process_information_length)
                    {
                    case sizeof(PROCESS_BASIC_INFORMATION64):
                        return handle_query<PROCESS_BASIC_INFORMATION64>(c.emu, process_information, process_information_length,
                                                                         return_length, init_external_process_info);
                    case sizeof(PROCESS_EXTENDED_BASIC_INFORMATION):
                        return handle_query<PROCESS_EXTENDED_BASIC_INFORMATION>(c.emu, process_information, process_information_length,
                                                                                return_length,
                                                                                [&](PROCESS_EXTENDED_BASIC_INFORMATION& ext) {
                                                                                    ext = {};
                                                                                    ext.Size = sizeof(PROCESS_EXTENDED_BASIC_INFORMATION);
                                                                                    init_external_process_info(ext.BasicInfo);
                                                                                });
                    default:
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }
                }

                auto* store = c.proc.get_handle_store(process_handle);
                const auto is_object = c.proc.is_object_pseudo_handle(process_handle) || (store && store->get_object(process_handle));
                if (!is_object)
                {
                    return STATUS_INVALID_HANDLE;
                }

                return process_handle.value.type == handle_types::process ? STATUS_NOT_SUPPORTED : STATUS_OBJECT_TYPE_MISMATCH;
            }

            switch (info_class)
            {
            case ProcessExecuteFlags:
                return handle_query<ULONG>(c.emu, process_information, process_information_length, return_length, [&](ULONG& flags) {
                    constexpr ULONG dep_enabled_execute_flags = 0x0D;
                    constexpr ULONG dep_disabled_execute_flags = 0x32;
                    flags = c.win_emu.memory.is_dep_enabled() ? dep_enabled_execute_flags : dep_disabled_execute_flags;
                });
            case ProcessGroupInformation: {
                constexpr uint32_t group_count = 1;
                constexpr uint32_t required_length = group_count * sizeof(USHORT);

                if (return_length)
                {
                    return_length.write(required_length);
                }

                // ProcessGroupInformation is a variable-length USHORT array,
                // so a larger buffer is valid.
                if (process_information_length < required_length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                if (const auto status = probe_output_buffer(c, process_information, required_length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                const emulator_object<USHORT> info{c.emu, process_information};
                info.access([](USHORT& group) {
                    group = 0; // The process belongs to processor group 0.
                });

                return STATUS_SUCCESS;
            }
            case ProcessMitigationPolicy: {
                // ProcessMitigationPolicy requires special handling because the caller
                // specifies which policy to query via the Policy field in the input buffer.
                // We need to read this field first to determine what's being queried.

                // Ensure we have at least enough space to read the Policy field
                if (process_information_length < sizeof(PROCESS_MITIGATION_POLICY))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                // Read the policy type from the input buffer using safe emulator memory access
                PROCESS_MITIGATION_POLICY policy{};
                if (!c.emu.try_read_memory(process_information, &policy, sizeof(policy)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                if (policy != ProcessDynamicCodePolicy && policy != ProcessChildProcessPolicy && policy != ProcessUserShadowStackPolicy)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                PROCESS_MITIGATION_CHILD_PROCESS_POLICY child_process_policy{};
                child_process_policy.NoChildProcessCreation = c.win_emu.child_processes_allowed() ? 0 : 1;
                const auto value = policy == ProcessChildProcessPolicy ? child_process_policy.Flags : 0;

                return handle_query<PROCESS_MITIGATION_POLICY_RAW_DATA>(c.emu, process_information, process_information_length,
                                                                        return_length,
                                                                        [policy, value](PROCESS_MITIGATION_POLICY_RAW_DATA& policy_data) {
                                                                            policy_data.Policy = policy;
                                                                            policy_data.Value = value;
                                                                        });
            }
            case ProcessChildProcessInformation:
                return handle_query<PROCESS_CHILD_PROCESS_INFORMATION>(
                    c.emu, process_information, process_information_length, return_length, [&](PROCESS_CHILD_PROCESS_INFORMATION& info) {
                        info = {.ProhibitChildProcesses = static_cast<BOOLEAN>(c.win_emu.child_processes_allowed() ? FALSE : TRUE),
                                .AlwaysAllowSecureChildProcess = FALSE,
                                .AuditProhibitChildProcesses = FALSE};
                    });
            case ProcessEnclaveInformation:
            case ProcessTelemetryIdInformation:
                return STATUS_NOT_SUPPORTED;

            case ProcessTimes:
                return handle_query<KERNEL_USER_TIMES>(c.emu, process_information, process_information_length, return_length,
                                                       [](KERNEL_USER_TIMES& t) {
                                                           t = {}; //
                                                       });

            case ProcessCycleTime:
                return handle_query<PROCESS_CYCLE_TIME_INFORMATION>(
                    c.emu, process_information, process_information_length, return_length, [&](PROCESS_CYCLE_TIME_INFORMATION& info) {
                        info = {.AccumulatedCycles = c.proc.get_accumulated_cycles(), .CurrentCycleCount = 0};
                    });

            case ProcessIoCounters:
                return query_exact_size<process_io_counters>(c, process_information, process_information_length, return_length,
                                                             [](process_io_counters&) {});

            case ProcessHandleCount: {
                const auto count = static_cast<ULONG>(c.proc.handle_count());

                if (process_information_length == sizeof(process_handle_information))
                {
                    if (const auto status = probe_output_buffer(c, process_information, process_information_length);
                        status != STATUS_SUCCESS)
                    {
                        return status;
                    }

                    // Windows reports the size of the count alone, although both fields are written.
                    c.emu.write_memory<process_handle_information>(process_information,
                                                                   {.handle_count = count, .handle_count_high_watermark = count});

                    if (return_length)
                    {
                        return_length.try_write(static_cast<uint32_t>(sizeof(ULONG)));
                    }

                    return STATUS_SUCCESS;
                }

                return query_exact_size<ULONG>(c, process_information, process_information_length, return_length,
                                               [&](ULONG& value) { value = count; });
            }

            case ProcessSessionInformation:
                return query_exact_size<ULONG>(c, process_information, process_information_length, return_length,
                                               [](ULONG& session_id) { session_id = token_session_id; });

            case ProcessProtectionInformation: {
                if (return_length)
                {
                    if (const auto status = probe_output_buffer(c, return_length.value(), sizeof(uint32_t)); status != STATUS_SUCCESS)
                    {
                        return status;
                    }
                }

                constexpr uint8_t unprotected = 0;
                if (process_information_length < sizeof(unprotected))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                if (const auto status = probe_output_buffer(c, process_information, sizeof(unprotected)); status != STATUS_SUCCESS)
                {
                    return status;
                }

                c.emu.write_memory(process_information, unprotected);
                if (return_length)
                {
                    return_length.write(sizeof(unprotected));
                }
                return STATUS_SUCCESS;
            }

            case ProcessBreakOnTermination:
                return query_exact_size<ULONG>(c, process_information, process_information_length, return_length, [](ULONG&) {});

            case ProcessCookie:
                return handle_query<uint32_t>(c.emu, process_information, process_information_length, return_length, [](uint32_t& cookie) {
                    cookie = 0x01234567; //
                });

            case ProcessDebugObjectHandle: {
                const auto& proc_name = c.win_emu.mod_manager.executable->name;
                c.win_emu.callbacks.on_suspicious_activity(std::string("Anti-debug check with ProcessDebugObjectHandle [") + proc_name +
                                                           "]");

                if (process_information_length != 0 && (process_information & 3) != 0)
                {
                    return STATUS_DATATYPE_MISALIGNMENT;
                }

                if (process_information_length != sizeof(handle))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, process_information, process_information_length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                if (return_length && !return_length.try_write(static_cast<uint32_t>(sizeof(handle))))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                const auto no_debug_object = NULL_HANDLE;
                c.emu.write_memory(process_information, &no_debug_object, sizeof(no_debug_object));
                return STATUS_PORT_NOT_SET;
            }

            case ProcessDebugFlags:
            case ProcessWx86Information:
                return handle_query<ULONG>(c.emu, process_information, process_information_length, return_length, [&](ULONG& res) {
                    res = (info_class == ProcessDebugFlags ? 1 : 0); //
                });

            case ProcessDefaultHardErrorMode:
                return handle_query<ULONG>(c.emu, process_information, process_information_length, return_length,
                                           [&](ULONG& res) { res = c.proc.hard_error_mode; });

            case ProcessDebugPort: {
                const auto& proc_name = c.win_emu.mod_manager.executable->name;
                c.win_emu.callbacks.on_suspicious_activity(std::string("Anti-debug check with ProcessDebugPort [") + proc_name + "]");

                return handle_query<EmulatorTraits<Emu64>::PVOID>(c.emu, process_information, process_information_length, return_length,
                                                                  [](EmulatorTraits<Emu64>::PVOID& ptr) {
                                                                      ptr = 0; //
                                                                  });
            }

            case ProcessDeviceMap: {
                struct device_map_query
                {
                    ULONG drive_map;
                    std::array<uint8_t, 32> drive_types;
                };

                struct device_map_query_ex
                {
                    device_map_query query;
                    ULONG reserved;
                    ULONG flags;
                    ULONG padding;
                };

                static_assert(sizeof(device_map_query) == 36);
                static_assert(sizeof(device_map_query_ex) == 48);
                if (process_information_length != sizeof(device_map_query) && process_information_length != sizeof(device_map_query_ex))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, process_information, process_information_length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                device_map_query_ex response{};
                if (process_information_length == sizeof(response))
                {
                    response.flags = emulator_object<ULONG>{c.emu, process_information + offsetof(device_map_query_ex, flags)}.read();
                    if (response.flags & ~1u)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
                for (const auto drive : c.win_emu.file_sys.list_drives())
                {
                    if (drive < 'a' || drive > 'z')
                    {
                        continue;
                    }
                    const auto index = static_cast<size_t>(drive - 'a');
                    response.query.drive_map |= 1u << index;
                    response.query.drive_types[index] = c.win_emu.file_sys.drive_type(drive);
                }
                c.emu.write_memory(process_information, &response, process_information_length);
                return_length.write_if_valid(process_information_length);
                return STATUS_SUCCESS;
            }

            case ProcessEnableAlignmentFaultFixup:
                return STATUS_INVALID_INFO_CLASS;

            case ProcessPriorityClass:
                return handle_query<PROCESS_PRIORITY_CLASS>(c.emu, process_information, process_information_length, return_length,
                                                            [](PROCESS_PRIORITY_CLASS& c) {
                                                                c.Foreground = 1;
                                                                c.PriorityClass = 32; // Normal
                                                            });

            case ProcessWow64Information:
                return handle_query<EmulatorTraits<Emu64>::ULONG_PTR>(
                    c.emu, process_information, process_information_length, return_length,
                    [&](EmulatorTraits<Emu64>::ULONG_PTR& peb32) { peb32 = c.proc.peb32 ? c.proc.peb32->value() : 0; });

            case ProcessConsoleHostProcess:
                return handle_query<EmulatorTraits<Emu64>::ULONG_PTR>(
                    c.emu, process_information, process_information_length, return_length,
                    [&](EmulatorTraits<Emu64>::ULONG_PTR& process_id) { process_id = c.proc.process_id; });

            case ProcessBasicInformation: {
                const auto init_basic_info = [&](PROCESS_BASIC_INFORMATION64& basic_info) {
                    basic_info.ExitStatus = STATUS_PENDING;
                    basic_info.PebBaseAddress = c.proc.peb64.value();
                    const auto processor_count =
                        c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; });
                    basic_info.AffinityMask = processor_count >= 64 ? ~0ull : ((1ull << processor_count) - 1);
                    basic_info.UniqueProcessId = c.proc.process_id;
                    basic_info.InheritedFromUniqueProcessId = c.proc.parent_process_id;
                };

                switch (process_information_length)
                {
                case sizeof(PROCESS_BASIC_INFORMATION64):
                    return handle_query<PROCESS_BASIC_INFORMATION64>(c.emu, process_information, process_information_length, return_length,
                                                                     init_basic_info);
                case sizeof(PROCESS_EXTENDED_BASIC_INFORMATION):
                    return handle_query<PROCESS_EXTENDED_BASIC_INFORMATION>(
                        c.emu, process_information, process_information_length, return_length,
                        [&](PROCESS_EXTENDED_BASIC_INFORMATION& ext_basic_info) {
                            ext_basic_info.Size = sizeof(PROCESS_EXTENDED_BASIC_INFORMATION);
                            init_basic_info(ext_basic_info.BasicInfo);
                        });
                default:
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
            }

            case ProcessImageInformation:
                return handle_query<SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>>>(
                    c.emu, process_information, process_information_length, return_length,
                    [&](SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>>& i) {
                        const auto& mod = *c.win_emu.mod_manager.executable;

                        const emulator_object<PEDosHeader_t> dos_header_obj{c.emu, mod.image_base};
                        const auto dos_header = dos_header_obj.read();

                        const auto header_address = mod.image_base + dos_header.e_lfanew;
                        const auto magic = c.emu.read_memory<uint16_t>(header_address + sizeof(uint32_t) + sizeof(PEFileHeader_t));
                        const auto fill = [&](const auto& headers) {
                            const auto& file_header = headers.FileHeader;
                            const auto& optional_header = headers.OptionalHeader;
                            i.TransferAddress = 0;
                            i.MaximumStackSize = optional_header.SizeOfStackReserve;
                            i.CommittedStackSize = optional_header.SizeOfStackCommit;
                            i.SubSystemType = optional_header.Subsystem;
                            i.SubSystemMajorVersion = optional_header.MajorSubsystemVersion;
                            i.SubSystemMinorVersion = optional_header.MinorSubsystemVersion;
                            i.MajorOperatingSystemVersion = optional_header.MajorOperatingSystemVersion;
                            i.MinorOperatingSystemVersion = optional_header.MinorOperatingSystemVersion;
                            i.ImageCharacteristics = file_header.Characteristics;
                            i.DllCharacteristics = optional_header.DllCharacteristics;
                            i.Machine = file_header.Machine;
                            i.ImageContainsCode = TRUE;
                            i.ImageFlags = 0;
                            i.ImageFileSize = optional_header.SizeOfImage;
                            i.LoaderFlags = optional_header.LoaderFlags;
                            i.CheckSum = optional_header.CheckSum;
                        };
                        if (magic == PEOptionalHeader_t<uint32_t>::k_Magic)
                        {
                            fill(emulator_object<PENTHeaders_t<uint32_t>>{c.emu, header_address}.read());
                        }
                        else
                        {
                            fill(emulator_object<PENTHeaders_t<uint64_t>>{c.emu, header_address}.read());
                        }
                    });

            case ProcessQuotaLimits: {
                constexpr uint32_t quota_limits32_size = sizeof(EMU_QUOTA_LIMITS<EmulatorTraits<Emu32>>);
                constexpr uint32_t quota_limits64_size = sizeof(EMU_QUOTA_LIMITS<EmulatorTraits<Emu64>>);

                if (process_information_length != quota_limits32_size && process_information_length != quota_limits64_size)
                {
                    if (return_length)
                    {
                        return_length.write(quota_limits64_size);
                    }
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, process_information, process_information_length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                if (process_information_length == quota_limits64_size)
                {
                    const auto limits = default_quota_limits<EmulatorTraits<Emu64>>();
                    c.emu.write_memory(process_information, &limits, sizeof(limits));
                }
                else
                {
                    const auto limits = default_quota_limits<EmulatorTraits<Emu32>>();
                    c.emu.write_memory(process_information, &limits, sizeof(limits));
                }

                if (return_length)
                {
                    return_length.write(process_information_length);
                }

                return STATUS_SUCCESS;
            }

            case ProcessVmCounters: {
                constexpr uint32_t vm_counters_size = 88;
                constexpr uint32_t vm_counters_ex_size = 96;
                constexpr uint32_t vm_counters_ex2_size = 112;

                if (process_information_length != vm_counters_size && process_information_length != vm_counters_ex_size &&
                    process_information_length != vm_counters_ex2_size)
                {
                    if (return_length)
                    {
                        return_length.write(vm_counters_ex_size);
                    }
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, process_information, process_information_length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                const std::vector<std::byte> zeroed(process_information_length, std::byte{0});
                c.emu.write_memory(process_information, zeroed.data(), zeroed.size());

                if (return_length)
                {
                    return_length.write(process_information_length);
                }

                return STATUS_SUCCESS;
            }

            case ProcessJobMemoryInformation:
                // The emulated process never belongs to a job.
                return process_information_length == sizeof(PROCESS_JOB_MEMORY_INFO) ? STATUS_ERROR_PROCESS_NOT_IN_JOB
                                                                                     : STATUS_INFO_LENGTH_MISMATCH;

            case ProcessImageFileName: {
                const auto image_path = c.win_emu.mod_manager.executable->module_path.to_device_path();
                const auto string_length = image_path.size() * sizeof(char16_t);
                const auto required_length = sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>) + string_length + sizeof(char16_t);

                if (return_length)
                {
                    return_length.write(static_cast<uint32_t>(required_length));
                }

                if (process_information_length < required_length)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, process_information, static_cast<uint32_t>(required_length));
                    status != STATUS_SUCCESS)
                {
                    return status;
                }

                write_unicode_string(c.emu, process_information, image_path);

                return STATUS_SUCCESS;
            }

            case ProcessImageFileNameWin32: {
                const auto image_path = c.win_emu.mod_manager.executable->module_path.u16string();
                const auto length = sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>) + (image_path.size() + 1) * sizeof(char16_t);

                if (return_length)
                {
                    return_length.write(static_cast<uint32_t>(length));
                }

                if (process_information_length < length)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_output_buffer(c, process_information, static_cast<uint32_t>(length));
                    status != STATUS_SUCCESS)
                {
                    return status;
                }

                write_unicode_string(c.emu, process_information, image_path);

                return STATUS_SUCCESS;
            }

            case ProcessCommandLineInformation: {
                USHORT length = 0;
                USHORT max_length = 0;
                uint64_t buffer = 0;

                if (c.proc.is_wow64_process && c.proc.peb32.has_value())
                {
                    const auto peb = c.proc.peb32->read();
                    emulator_object<RTL_USER_PROCESS_PARAMETERS32> proc_params{c.emu, peb.ProcessParameters};
                    const auto params = proc_params.read();

                    length = params.CommandLine.Length;
                    max_length = params.CommandLine.MaximumLength;
                    buffer = params.CommandLine.Buffer;
                }
                else
                {
                    const auto peb = c.proc.peb64.read();
                    emulator_object<RTL_USER_PROCESS_PARAMETERS64> proc_params{c.emu, peb.ProcessParameters};
                    const auto params = proc_params.read();

                    length = params.CommandLine.Length;
                    max_length = params.CommandLine.MaximumLength;
                    buffer = params.CommandLine.Buffer;
                }

                if (length == 0 || length > max_length || buffer == 0 || (length % 2) != 0 || (max_length % 2) != 0)
                {
                    return STATUS_NOT_FOUND;
                }

                const auto required_length = static_cast<uint32_t>(max_length + sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>));

                if (return_length)
                {
                    return_length.write(required_length);
                }

                if (process_information_length < required_length)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const auto buffer_start = process_information + sizeof(UNICODE_STRING<EmulatorTraits<Emu64>>);
                UNICODE_STRING<EmulatorTraits<Emu64>> info = {.Length = length, .MaximumLength = max_length, .Buffer = buffer_start};

                if (const auto status = probe_output_buffer(c, process_information, required_length); status != STATUS_SUCCESS)
                {
                    return status;
                }

                c.emu.write_memory(process_information, info);
                try
                {
                    c.emu.move_memory(buffer_start, buffer, max_length);
                }
                catch (...)
                {
                    return STATUS_PARTIAL_COPY;
                }

                return STATUS_SUCCESS;
            }

            default:
                c.win_emu.log.error("Unsupported process info class: 0x%X\n", info_class);
                c.emu.stop();

                return STATUS_NOT_SUPPORTED;
            }
        }

        NTSTATUS handle_NtSetInformationProcess(const syscall_context& c, const handle process_handle, const uint32_t info_class,
                                                const uint64_t process_information, const uint32_t process_information_length)
        {
            if (info_class >= MaxProcessInfoClass)
            {
                c.win_emu.log.error("Unsupported NtSetInformationProcess info class: 0x%X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            if (!c.proc.is_current_process_handle(process_handle))
            {
                // kernelbase enables UAC virtualization on a legacy image's child. NtSetInformationToken already
                // accepts this flag; Sogen does not model UAC redirection.
                if (info_class == ProcessTokenVirtualizationEnabled)
                {
                    if (!c.proc.processes.get(process_handle))
                    {
                        return STATUS_INVALID_HANDLE;
                    }
                    if (process_information_length != sizeof(ULONG))
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }
                    ULONG enabled{};
                    if (!c.emu.try_read_memory(process_information, &enabled, sizeof(enabled)))
                    {
                        return STATUS_ACCESS_VIOLATION;
                    }
                    return STATUS_SUCCESS;
                }

                return STATUS_NOT_SUPPORTED;
            }

            if (info_class == ProcessSchedulerSharedData                     //
                || info_class == ProcessConsoleHostProcess                   //
                || info_class == ProcessFaultInformation                     //
                || info_class == ProcessRaiseUMExceptionOnInvalidHandleClose //
                || info_class == ProcessDynamicFunctionTableInformation      //
                || info_class == ProcessPriorityBoost                        //
                || info_class == ProcessPriorityClassEx                      //
                || info_class == ProcessQuotaLimits                          //
                || info_class == ProcessPriorityClass                        //
                || info_class == ProcessAffinityMask                         //
                || info_class == ProcessMitigationPolicy                     //
                || info_class == ProcessTelemetryCoverage)
            {
                return STATUS_SUCCESS;
            }

            if (info_class == ProcessEnableAlignmentFaultFixup)
            {
                BOOLEAN enabled{};
                if (process_information_length != sizeof(enabled))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                if (!c.emu.try_read_memory(process_information, &enabled, sizeof(enabled)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                c.proc.hard_error_mode = enabled != FALSE ? c.proc.hard_error_mode | hard_error_mode_alignment_fault_fixup
                                                          : c.proc.hard_error_mode & ~hard_error_mode_alignment_fault_fixup;
                c.proc.alignment_fault_fixup = enabled != FALSE || c.proc.is_wow64_process;
                return STATUS_SUCCESS;
            }

            if (info_class == ProcessDefaultHardErrorMode)
            {
                if (process_information_length < sizeof(ULONG))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                ULONG mode{};
                c.emu.read_memory(process_information, &mode, sizeof(mode));
                if (c.proc.hard_error_mode != mode)
                {
                    c.proc.hard_error_mode = mode;
                    c.proc.alignment_fault_fixup = c.proc.is_wow64_process || (mode & hard_error_mode_alignment_fault_fixup) != 0;
                }
                return STATUS_SUCCESS;
            }

            if (info_class == ProcessExecuteFlags)
            {
                return STATUS_NOT_SUPPORTED;
            }

            if (info_class == ProcessTlsInformation)
            {
                constexpr auto thread_data_offset = offsetof(PROCESS_TLS_INFORMATION, ThreadData);
                const auto total_thread_data_size = process_information_length - thread_data_offset;

                if (process_information_length < sizeof(PROCESS_TLS_INFORMATION) || total_thread_data_size % sizeof(THREAD_TLS_INFORMATION))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                PROCESS_TLS_INFORMATION tls_info{};
                c.emu.read_memory(process_information, &tls_info, thread_data_offset);

                if (tls_info.OperationType >= MaxProcessTlsOperation || tls_info.Flags & ~PROCESS_TLS_FLAG_VALID_MASK ||
                    tls_info.ThreadDataCount == 0 || total_thread_data_size / sizeof(THREAD_TLS_INFORMATION) != tls_info.ThreadDataCount)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                auto use_teb32 = false;

                if (tls_info.Flags & PROCESS_TLS_FLAG_USE_TEB32)
                {
                    if (!c.win_emu.process.is_wow64_process)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                    use_teb32 = true;
                }

                const emulator_object<THREAD_TLS_INFORMATION> data{c.emu, process_information + thread_data_offset};

                for (uint32_t i = 0; i < tls_info.ThreadDataCount; i++)
                {
                    const auto entry = data.read(i);

                    if (entry.Flags)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }

                for (size_t i = 0; const auto& cur_thread : c.proc.threads | std::views::values)
                {
                    if (cur_thread.is_terminated())
                    {
                        continue;
                    }

                    if (i >= tls_info.ThreadDataCount)
                    {
                        break;
                    }

                    size_t pointer_size{};
                    uint64_t tls_vector{};
                    uint64_t tls_vector_address{};

                    if (use_teb32)
                    {
                        pointer_size = sizeof(EmulatorTraits<Emu32>::PVOID);
                        tls_vector_address = cur_thread.teb32->value() + offsetof(TEB32, ThreadLocalStoragePointer);
                        tls_vector = cur_thread.teb32->field<std::uint32_t>(offsetof(TEB32, ThreadLocalStoragePointer)).read();
                    }
                    else
                    {
                        pointer_size = sizeof(EmulatorTraits<Emu64>::PVOID);
                        tls_vector_address = cur_thread.teb64->value() + offsetof(TEB64, ThreadLocalStoragePointer);
                        tls_vector = cur_thread.teb64->field<std::uint64_t>(offsetof(TEB64, ThreadLocalStoragePointer)).read();
                    }

                    if (!tls_vector)
                    {
                        continue;
                    }

                    uint64_t previous_tls_vector = tls_vector;
                    auto entry = data.read(i);

                    if (tls_info.OperationType == ProcessTlsReplaceVector)
                    {
                        const auto new_tls_vector = entry.NewTlsData;

                        if (tls_vector == tls_vector_address)
                        {
                            previous_tls_vector = 0;
                        }
                        else
                        {
                            if ((pointer_size - 1) & tls_vector)
                            {
                                return STATUS_DATATYPE_MISALIGNMENT;
                            }

                            c.emu.move_memory(new_tls_vector, tls_vector, pointer_size * tls_info.PreviousCount);
                        }

                        if (use_teb32)
                        {
                            cur_thread.teb32->field<std::uint32_t>(offsetof(TEB32, ThreadLocalStoragePointer))
                                .write(static_cast<uint32_t>(new_tls_vector));
                        }
                        else
                        {
                            cur_thread.teb64->field<std::uint64_t>(offsetof(TEB64, ThreadLocalStoragePointer)).write(new_tls_vector);
                        }

                        entry.ThreadId = cur_thread.teb64->field<CLIENT_ID64>(offsetof(TEB64, ClientId)).read().UniqueThread;
                        entry.OldTlsData = previous_tls_vector;
                    }
                    else if (tls_info.OperationType == ProcessTlsReplaceIndex)
                    {
                        const auto tls_entry_ptr = tls_vector + (tls_info.TlsIndex * pointer_size);
                        uint64_t old_entry{};

                        if (use_teb32)
                        {
                            old_entry = c.emu.read_memory<EmulatorTraits<Emu32>::PVOID>(tls_entry_ptr);
                            c.emu.write_memory<EmulatorTraits<Emu32>::PVOID>(tls_entry_ptr, static_cast<uint32_t>(entry.NewTlsData));
                        }
                        else
                        {
                            old_entry = c.emu.read_memory<EmulatorTraits<Emu64>::PVOID>(tls_entry_ptr);
                            c.emu.write_memory<EmulatorTraits<Emu64>::PVOID>(tls_entry_ptr, entry.NewTlsData);
                        }

                        entry.OldTlsData = old_entry;
                    }

                    entry.Flags = 2;
                    data.write(entry, i++);
                }

                return STATUS_SUCCESS;
            }

            if (info_class == ProcessInstrumentationCallback)
            {
                // x64 Windows also takes the bare callback pointer, the form it accepted before the structure existed.
                uint64_t callback{};
                if (process_information_length == sizeof(PROCESS_INSTRUMENTATION_CALLBACK_INFORMATION))
                {
                    callback = c.emu.read_memory<PROCESS_INSTRUMENTATION_CALLBACK_INFORMATION>(process_information).Callback;
                }
                else if (process_information_length == sizeof(callback))
                {
                    callback = c.emu.read_memory<uint64_t>(process_information);
                }
                else
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                if (cpu_context::canonical_address(callback) != callback)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                c.win_emu.callbacks.on_suspicious_activity("Setting ProcessInstrumentationCallback");

                c.proc.instrumentation_callback = callback;

                return STATUS_SUCCESS;
            }

            if (info_class == ProcessThreadStackAllocation)
            {
                return allocate_thread_stack(c, process_handle, process_information, process_information_length);
            }

            c.win_emu.log.error("Unsupported info process class: 0x%X\n", info_class);
            c.emu.stop();

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtOpenProcess(const syscall_context& c, const emulator_object<handle> process_handle,
                                      const ACCESS_MASK /*desired_access*/,
                                      const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                      const emulator_object<CLIENT_ID64> client_id)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!process_handle || !client_id)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto id = client_id.read();

            // The guest opening its own pid resolves to the real guest process handle.
            if (id.UniqueProcess == c.proc.process_id)
            {
                process_handle.write(GUEST_PROCESS_HANDLE);
                return STATUS_SUCCESS;
            }

            if (auto* manager = c.win_emu.processes(); manager && id.UniqueProcess <= std::numeric_limits<uint32_t>::max())
            {
                const auto result = manager->open_process(static_cast<uint32_t>(id.UniqueProcess));
                if (result)
                {
                    for (const auto& [index, process] : c.proc.processes)
                    {
                        if (process.process == result.process.handle)
                        {
                            process_handle.write(c.proc.processes.open_by_index(index, get_handle_attributes(object_attributes)));
                            return STATUS_SUCCESS;
                        }
                    }
                    const auto opened =
                        c.proc.processes.store(make_emulator_process(result.process), get_handle_attributes(object_attributes));
                    process_handle.write(opened);
                    return STATUS_SUCCESS;
                }
                if (result.error != process_error::invalid_process)
                {
                    return map_process_error(result.error);
                }
            }

            for (const auto& [index, process] : c.proc.processes)
            {
                if (!c.win_emu.processes() && process.process && process.id == id.UniqueProcess)
                {
                    process_handle.write(c.proc.processes.open_by_index(index, get_handle_attributes(object_attributes)));
                    return STATUS_SUCCESS;
                }
            }

            if (c.proc.parent_process_id != 0 && id.UniqueProcess == c.proc.parent_process_id)
            {
                process_handle.write(PARENT_PROCESS_HANDLE);
                return STATUS_SUCCESS;
            }

            // The one synthetic external process we vouch for: the Steam client. A guest steam_api reads
            // this pid from HKCU\...\Valve\Steam\ActiveProcess and opens it to confirm Steam is running.
            if (id.UniqueProcess == STEAM_FAKE_PROCESS_ID)
            {
                process_handle.write(STEAM_PROCESS_HANDLE);
                return STATUS_SUCCESS;
            }

            return STATUS_INVALID_CID;
        }

        NTSTATUS handle_NtOpenProcessToken(const syscall_context& c, const handle process_handle, const ACCESS_MASK /*desired_access*/,
                                           const emulator_object<handle> token_handle)
        {
            if (!c.proc.is_current_process_handle(process_handle))
            {
                return STATUS_NOT_SUPPORTED;
            }

            token_handle.write(open_token(c, CURRENT_PROCESS_TOKEN));

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtOpenProcessTokenEx(const syscall_context& c, const handle process_handle, const ACCESS_MASK desired_access,
                                             const ULONG /*handle_attributes*/, const emulator_object<handle> token_handle)
        {
            return handle_NtOpenProcessToken(c, process_handle, desired_access, token_handle);
        }

        NTSTATUS handle_NtTerminateProcess(const syscall_context& c, const handle process_handle, NTSTATUS exit_status)
        {
            if (process_handle == 0)
            {
                for (auto& thread : c.proc.threads | std::views::values)
                {
                    if (&thread != c.vcpu.active_thread)
                    {
                        c.proc.terminate_thread(c.win_emu, thread, exit_status);
                        registry_notification::end_thread_requests(c, thread.id);
                    }
                }

                return STATUS_SUCCESS;
            }

            if (c.proc.is_current_process_handle(process_handle))
            {
                c.win_emu.report_debug_event({
                    .kind = process_debug_event_kind::exit_process,
                    .thread_id = c.thread().id,
                    .exit_status = static_cast<uint32_t>(exit_status),
                });

                c.proc.mark_exited(c.win_emu, exit_status);
                c.win_emu.stop();
                return STATUS_SUCCESS;
            }

            const auto* managed = c.proc.processes.get(process_handle);
            if (managed && managed->process && c.win_emu.processes())
            {
                return map_process_error(c.win_emu.processes()->terminate_process(managed->process, static_cast<uint32_t>(exit_status)));
            }

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtFlushProcessWriteBuffers(const syscall_context& /*c*/)
        {
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtFlushInstructionCache(const syscall_context& c, const handle process_handle,
                                                const emulator_object<uint64_t> base_address, const uint64_t region_size)
        {
            (void)c;
            (void)process_handle;
            (void)base_address;
            (void)region_size;
            return STATUS_SUCCESS;
        }
    }

} // namespace sogen
