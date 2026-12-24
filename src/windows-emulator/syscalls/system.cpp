#include "../std_include.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"
#include "../smbios.hpp"
#include "../token.hpp"

namespace sogen
{

    namespace syscalls
    {
        namespace
        {
            // SYSTEM_FIRMWARE_TABLE_INFORMATION, followed by the table. Only the raw SMBIOS provider exists, and it has one
            // table that it returns for any table ID, like ntoskrnl's.
            NTSTATUS query_firmware_table(const syscall_context& c, const uint64_t system_information,
                                          const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
            {
                struct firmware_table_information
                {
                    uint32_t provider_signature;
                    uint32_t action;
                    uint32_t table_id;
                    uint32_t table_buffer_length;
                };

                constexpr uint32_t raw_smbios_provider = 0x52534D42; // 'RSMB'
                constexpr uint32_t enumerate_action = 0;
                constexpr uint32_t get_action = 1;
                constexpr uint32_t smbios_table_id = 0;

                const auto write_return_length = [&](const uint32_t length) { return !return_length || return_length.try_write(length); };

                firmware_table_information header{};
                if (system_information_length < sizeof(header))
                {
                    return write_return_length(sizeof(header)) ? STATUS_INFO_LENGTH_MISMATCH : STATUS_ACCESS_VIOLATION;
                }
                if (!c.emu.try_read_memory(system_information, &header, sizeof(header)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                if (header.provider_signature != raw_smbios_provider)
                {
                    return write_return_length(0) ? STATUS_NOT_IMPLEMENTED : STATUS_ACCESS_VIOLATION;
                }
                if (header.action != enumerate_action && header.action != get_action)
                {
                    return write_return_length(system_information_length) ? STATUS_INVALID_PARAMETER_1 : STATUS_ACCESS_VIOLATION;
                }

                const auto& smbios = smbios::raw_smbios_data();
                const std::span<const uint8_t> table =
                    header.action == get_action ? std::span{smbios}
                                                : std::span{reinterpret_cast<const uint8_t*>(&smbios_table_id), sizeof(smbios_table_id)};

                header.table_buffer_length = static_cast<uint32_t>(table.size());
                const auto required = static_cast<uint32_t>(sizeof(header) + table.size());
                if (!write_return_length(required) || !c.emu.try_write_memory(system_information, &header, sizeof(header)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                if (system_information_length < required)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                return c.emu.try_write_memory(system_information + sizeof(header), table.data(), table.size()) ? STATUS_SUCCESS
                                                                                                               : STATUS_ACCESS_VIOLATION;
            }

            // Physical memory has holes, so the page numbers span more than the simulated page count.
            constexpr uint32_t lowest_physical_page = 0x00000001;
            constexpr uint32_t highest_physical_page = 0x00c9c7ff;
            constexpr uint32_t physical_page_count = simulated_physical_page_count;

            constexpr uint64_t wow64_large_address_aware_maximum = 0xFFFEFFFF;

            // Windows 11 26200 still answers class 0x100, one past the last class SYSTEM_INFORMATION_CLASS names.
            constexpr uint32_t last_system_information_class = 0x100;

            // The alignment ExpQuerySystemInformation's probe asks of a class's buffer (19041).
            uint32_t system_information_alignment(const uint32_t info_class)
            {
                switch (info_class)
                {
                case SystemLocksInformation:
                    return sizeof(uint64_t);
                case SystemKernelDebuggerInformation:
                case SystemSecureBootInformation:
                case SystemPortableWorkspaceEfiLauncherInformation:
                case SystemKernelDebuggerInformationEx:
                case SystemEnergyEstimationConfigInformation:
                case SystemKernelDebuggerFlags:
                case SystemVsmProtectionInformation:
                case SystemDmaGuardPolicyInformation:
                case SystemPoolZeroingInformation:
                    return sizeof(uint8_t);
                default:
                    return sizeof(ULONG);
                }
            }

            // ExpQuerySystemInformation probes a user-mode caller's buffers under try before it looks at the class: the buffer
            // with ProbeForWrite at the class's alignment, each of its pages read and written back unless it is empty, then the
            // returned length, all of it read and then written back, with no alignment of its own. A probe that faults ends the
            // query with the fault's code, and a guard page it reaches loses its guard (19041).
            NTSTATUS probe_system_information(const syscall_context& c, const uint32_t info_class, const uint64_t system_information,
                                              const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
            {
                if (system_information_length != 0)
                {
                    if (system_information % system_information_alignment(info_class) != 0)
                    {
                        return STATUS_DATATYPE_MISALIGNMENT;
                    }

                    if (const auto status = probe_range(c.win_emu, system_information, system_information_length, memory_permission::write);
                        status != STATUS_SUCCESS)
                    {
                        return status;
                    }
                }

                if (!return_length)
                {
                    return STATUS_SUCCESS;
                }

                if (const auto status = probe_range(c.win_emu, return_length.value(), sizeof(ULONG), memory_permission::read);
                    status != STATUS_SUCCESS)
                {
                    return status;
                }

                return store_range(c.win_emu.memory, c.win_emu.active_thread(), return_length.value(), sizeof(ULONG));
            }

            // MM_USER_PROBE_ADDRESS: ProbeForRead on behalf of user mode fails a range that reaches it.
            constexpr uint64_t user_probe_address = 0x7FFFFFFF0000;

            // The classes NtQuerySystemInformation turns away before ExpQuerySystemInformation, so it probes none of their
            // buffers: they take an input, which only NtQuerySystemInformationEx passes (19041).
            bool takes_input_only(const uint32_t info_class)
            {
                switch (info_class)
                {
                case SystemLogicalProcessorAndGroupInformation:
                case SystemNodeDistanceInformation:
                case SystemInterruptSteeringInformation:
                case SystemFeatureConfigurationInformation:
                case SystemFeatureConfigurationSectionInformation:
                    return true;
                default:
                    return false;
                }
            }

            // The classes NtQuerySystemInformationEx takes, with the alignment it asks of each one's input; it turns any other
            // away (19041). SystemSupportedProcessorArchitectures2, which 19041 does not have, takes a process handle as
            // SystemSupportedProcessorArchitectures does.
            std::optional<size_t> system_information_input_alignment(const uint32_t info_class)
            {
                switch (info_class)
                {
                case SystemProcessorPerformanceInformation:
                case SystemInterruptInformation:
                case SystemProcessorIdleInformation:
                case SystemProcessorPowerInformation:
                case SystemLogicalProcessorInformation:
                case SystemProcessorIdleCycleTimeInformation:
                case SystemProcessorPerformanceDistribution:
                case SystemProcessorCycleTimeInformation:
                case SystemNodeDistanceInformation:
                case SystemProcessorPerformanceInformationEx:
                case SystemProcessorCycleStatsInformation:
                    return sizeof(USHORT);
                case SystemWatchdogTimerInformation:
                case SystemLogicalProcessorAndGroupInformation:
                case SystemInterruptSteeringInformation:
                case SystemFeatureConfigurationInformation:
                    return sizeof(ULONG);
                case SystemIsolatedUserModeInformation:
                case SystemCpuSetInformation:
                case SystemSecureKernelProfileInformation:
                case SystemSupportedProcessorArchitectures:
                case SystemCodeIntegritySyntheticCacheInformation:
                case SystemFeatureConfigurationSectionInformation:
                case SystemSupportedProcessorArchitectures2:
                    return sizeof(uint64_t);
                default:
                    return std::nullopt;
                }
            }

            // ExpQuerySystemInformation reads the processor group these classes answer for from their input (19041).
            bool answers_for_one_processor_group(const uint32_t info_class)
            {
                switch (info_class)
                {
                case SystemProcessorPerformanceInformation:
                case SystemInterruptInformation:
                case SystemProcessorIdleInformation:
                case SystemProcessorPowerInformation:
                case SystemLogicalProcessorInformation:
                case SystemProcessorIdleCycleTimeInformation:
                case SystemProcessorPerformanceDistribution:
                case SystemProcessorCycleTimeInformation:
                case SystemProcessorPerformanceInformationEx:
                case SystemProcessorCycleStatsInformation:
                    return true;
                default:
                    return false;
                }
            }

            // NtQuerySystemInformation passes these classes a processor group from its own stack as their input: group 0 for
            // SystemLogicalProcessorInformation, the group of the processor the caller runs on for the others (19041). Every vCPU
            // is in group 0.
            std::optional<USHORT> own_processor_group(const uint32_t info_class)
            {
                constexpr USHORT current_processor_group = 0;

                switch (info_class)
                {
                case SystemLogicalProcessorInformation:
                    return USHORT{0};
                case SystemProcessorPerformanceInformation:
                case SystemInterruptInformation:
                case SystemProcessorIdleInformation:
                case SystemProcessorPowerInformation:
                case SystemProcessorIdleCycleTimeInformation:
                case SystemProcessorPerformanceDistribution:
                case SystemProcessorCycleTimeInformation:
                case SystemProcessorPerformanceInformationEx:
                    return current_processor_group;
                default:
                    return std::nullopt;
                }
            }

            // The group is the syscall's own, or the first two bytes of the caller's input, read under try. A NULL input, which
            // NtQuerySystemInformationEx turns away before it looks at the class, a shorter one or a group past the active ones
            // fails with STATUS_INVALID_PARAMETER (19041).
            NTSTATUS check_processor_group(const syscall_context& c, const std::optional<USHORT> own_group, const uint64_t input_buffer,
                                           const uint32_t input_buffer_length)
            {
                USHORT group = 0;
                if (own_group)
                {
                    group = *own_group;
                }
                else
                {
                    if (!input_buffer || input_buffer_length < sizeof(group))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }

                    if (const auto status = probe_range(c.win_emu, input_buffer, sizeof(group), memory_permission::read);
                        status != STATUS_SUCCESS)
                    {
                        return status;
                    }

                    group = c.emu.read_memory<USHORT>(input_buffer);
                }

                const auto active_group_count = c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveGroupCount; });
                return group < active_group_count ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
            }

            NTSTATUS handle_system_memory_usage_information(const syscall_context& c, const uint32_t info_class,
                                                            const uint64_t system_information, const uint32_t system_information_length,
                                                            const emulator_object<uint32_t> return_length)
            {
                struct basic_memory_status_information
                {
                    uint64_t total_physical_bytes;
                    uint64_t available_physical_bytes;
                    uint64_t reserved0;
                    uint64_t committed_bytes;
                    uint64_t reserved1;
                    uint64_t commit_limit_bytes;
                    uint64_t reserved2;
                };

                if (info_class == SystemMemoryUsageInformation && system_information_length == sizeof(basic_memory_status_information))
                {
                    constexpr uint64_t total_physical_bytes = static_cast<uint64_t>(physical_page_count) * 0x1000;

                    const basic_memory_status_information info{
                        .total_physical_bytes = total_physical_bytes,
                        .available_physical_bytes = total_physical_bytes / 2,
                        .reserved0 = 0,
                        .committed_bytes = total_physical_bytes / 4,
                        .reserved1 = 0,
                        .commit_limit_bytes = total_physical_bytes + total_physical_bytes / 2,
                        .reserved2 = 0,
                    };

                    c.emu.write_memory(system_information, &info, sizeof(info));
                    if (return_length)
                    {
                        return_length.write(sizeof(info));
                    }

                    return STATUS_SUCCESS;
                }

                using Traits = EmulatorTraits<Emu64>;
                using info_t = SYSTEM_MEMORY_USAGE_INFORMATION<Traits>;
                using usage_t = SYSTEM_MEMORY_USAGE<Traits>;

                constexpr auto header_size = static_cast<uint32_t>(offsetof(info_t, MemoryUsage));
                constexpr auto usage_name = std::to_array(u"System Memory");
                constexpr auto required_length = header_size + static_cast<uint32_t>(sizeof(usage_t) + sizeof(usage_name));

                if (return_length)
                {
                    return_length.write(required_length);
                }

                if (system_information_length < required_length)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const info_t header{.Reserved = 0, .EndOfData = system_information + header_size + sizeof(usage_t), .MemoryUsage = {}};
                c.emu.write_memory(system_information, &header, header_size);

                const USHORT base_valid = info_class == SystemFullMemoryInformation ? 0x2000 : 0x1000;
                const usage_t usage{
                    .Name = system_information + header_size + sizeof(usage_t),
                    .Valid = base_valid,
                    .Standby = static_cast<USHORT>(base_valid / 2),
                    .Modified = static_cast<USHORT>(base_valid / 8),
                    .PageTables = static_cast<USHORT>(base_valid / 16),
                };

                c.emu.write_memory(system_information + header_size, &usage, sizeof(usage));
                c.emu.write_memory(system_information + header_size + sizeof(usage), usage_name.data(), sizeof(usage_name));
                return STATUS_SUCCESS;
            }

            // Windows assigns CPU set IDs starting at 0x100, one per logical processor.
            NTSTATUS handle_cpu_set_information(const syscall_context& c, const uint64_t system_information,
                                                const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
            {
                constexpr uint32_t first_cpu_set_id = 0x100;

                const auto processor_count =
                    std::min<uint32_t>(c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; }), 64);
                const auto required_size = static_cast<uint32_t>(processor_count * sizeof(EMU_SYSTEM_CPU_SET_INFORMATION));

                if (return_length)
                {
                    return_length.write(required_size);
                }

                if (system_information_length < required_size)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                for (uint32_t processor = 0; processor < processor_count; ++processor)
                {
                    EMU_SYSTEM_CPU_SET_INFORMATION cpu_set{};
                    cpu_set.Size = sizeof(EMU_SYSTEM_CPU_SET_INFORMATION);
                    cpu_set.Id = first_cpu_set_id + processor;
                    cpu_set.LogicalProcessorIndex = static_cast<BYTE>(processor);
                    cpu_set.CoreIndex = static_cast<BYTE>(processor);
                    c.emu.write_memory(system_information + processor * sizeof(cpu_set), cpu_set);
                }

                return STATUS_SUCCESS;
            }

            NTSTATUS handle_logical_processor_and_group_information(const syscall_context& c, const uint64_t input_buffer,
                                                                    const uint32_t input_buffer_length, const uint64_t system_information,
                                                                    const uint32_t system_information_length,
                                                                    const emulator_object<uint32_t> return_length)
            {
                constexpr auto group_root_size = offsetof(EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64, Group);
                constexpr auto group_size = group_root_size + sizeof(EMU_GROUP_RELATIONSHIP64);
                constexpr auto numa_root_size = offsetof(EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64, NumaNode);
                constexpr auto numa_size = numa_root_size + sizeof(EMU_NUMA_NODE_RELATIONSHIP64);
                constexpr auto core_root_size = offsetof(EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64, Processor);
                constexpr auto core_size = core_root_size + sizeof(EMU_PROCESSOR_RELATIONSHIP64);

                const auto active_processor_count =
                    std::min<uint32_t>(c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; }), 64);
                const auto active_processor_mask =
                    active_processor_count == 64 ? ~uint64_t{0} : (uint64_t{1} << active_processor_count) - 1;

                const auto write_group = [&](const uint64_t output_buffer) {
                    EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64 proc_info{};
                    proc_info.Size = group_size;
                    proc_info.Relationship = RelationGroup;

                    c.emu.write_memory(output_buffer, &proc_info, group_root_size);

                    EMU_GROUP_RELATIONSHIP64 group{};
                    group.ActiveGroupCount = 1;
                    group.MaximumGroupCount = 1;

                    auto& group_info = group.GroupInfo[0];
                    group_info.ActiveProcessorCount = static_cast<uint8_t>(active_processor_count);
                    group_info.ActiveProcessorMask = active_processor_mask;
                    group_info.MaximumProcessorCount = group_info.ActiveProcessorCount;

                    c.emu.write_memory(output_buffer + group_root_size, group);
                };

                const auto write_numa = [&](const uint64_t output_buffer) {
                    EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64 proc_info{};
                    proc_info.Size = numa_size;
                    proc_info.Relationship = RelationNumaNode;

                    c.emu.write_memory(output_buffer, &proc_info, numa_root_size);

                    EMU_NUMA_NODE_RELATIONSHIP64 numa_node{};
                    memset(&numa_node, 0, sizeof(numa_node));
                    numa_node.GroupCount = 1;
                    numa_node.GroupMask.Mask = active_processor_mask;

                    c.emu.write_memory(output_buffer + numa_root_size, numa_node);
                };

                const auto write_cores = [&](const uint64_t output_buffer) {
                    for (uint32_t processor = 0; processor < active_processor_count; ++processor)
                    {
                        const auto entry_buffer = output_buffer + processor * core_size;

                        EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64 proc_info{};
                        proc_info.Size = core_size;
                        proc_info.Relationship = RelationProcessorCore;
                        c.emu.write_memory(entry_buffer, &proc_info, core_root_size);

                        EMU_PROCESSOR_RELATIONSHIP64 core{};
                        core.GroupCount = 1;
                        core.GroupMask[0].Mask = uint64_t{1} << processor;
                        c.emu.write_memory(entry_buffer + core_root_size, core);
                    }
                };

                const auto write_package = [&](const uint64_t output_buffer) {
                    EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX64 proc_info{};
                    proc_info.Size = core_size;
                    proc_info.Relationship = RelationProcessorPackage;
                    c.emu.write_memory(output_buffer, &proc_info, core_root_size);

                    EMU_PROCESSOR_RELATIONSHIP64 package{};
                    package.GroupCount = 1;
                    package.GroupMask[0].Mask = active_processor_mask;
                    c.emu.write_memory(output_buffer + core_root_size, package);
                };

                if (input_buffer_length != sizeof(LOGICAL_PROCESSOR_RELATIONSHIP))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto request = c.emu.read_memory<LOGICAL_PROCESSOR_RELATIONSHIP>(input_buffer);

                if (request == RelationAll)
                {
                    const auto core_total_size = static_cast<uint32_t>(core_size * active_processor_count);
                    const auto required_size = static_cast<uint32_t>(core_total_size + core_size + group_size + numa_size);

                    if (return_length)
                    {
                        return_length.write(required_size);
                    }

                    if (system_information_length < required_size)
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }

                    write_cores(system_information);
                    write_package(system_information + core_total_size);
                    write_numa(system_information + core_total_size + core_size);
                    write_group(system_information + core_total_size + core_size + numa_size);
                    return STATUS_SUCCESS;
                }

                if (request == RelationProcessorPackage)
                {
                    if (return_length)
                    {
                        return_length.write(core_size);
                    }

                    if (system_information_length < core_size)
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }

                    write_package(system_information);
                    return STATUS_SUCCESS;
                }

                if (request == RelationProcessorCore)
                {
                    const auto required_size = static_cast<uint32_t>(core_size * active_processor_count);

                    if (return_length)
                    {
                        return_length.write(required_size);
                    }

                    if (system_information_length < required_size)
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }

                    write_cores(system_information);
                    return STATUS_SUCCESS;
                }

                if (request == RelationGroup)
                {
                    if (return_length)
                    {
                        return_length.write(group_size);
                    }

                    if (system_information_length < group_size)
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }

                    write_group(system_information);
                    return STATUS_SUCCESS;
                }

                if (request == RelationNumaNode || request == RelationNumaNodeEx)
                {
                    if (return_length)
                    {
                        return_length.write(numa_size);
                    }

                    if (system_information_length < numa_size)
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }

                    write_numa(system_information);
                    return STATUS_SUCCESS;
                }

                c.win_emu.log.error("Unsupported processor relationship: 0x%X\n", static_cast<uint32_t>(request));

                if (static_cast<uint32_t>(request) > RelationProcessorModule)
                {
                    if (return_length)
                    {
                        return_length.write(0);
                    }

                    return STATUS_UNSUCCESSFUL;
                }

                c.emu.stop();
                return STATUS_NOT_SUPPORTED;
            }
        }

        constexpr uint64_t FAKE_KERNEL_BASE = 0xFFFFF80000000000ULL;
        constexpr uint32_t FAKE_KERNEL_SIZE = 0x00A00000;
        constexpr uint64_t PROCESSOR_FEATURE_BITS = 0x421993DFEULL;
        // Observed on Windows on ARM; the bits describe the kernel rather than optional CPU features.
        constexpr ULONG ARM64_PROCESSOR_FEATURE_BITS = 0xA0000000;

        template <typename Traits>
        void fill_ntoskrnl_module(RTL_PROCESS_MODULE_INFORMATION<Traits>& m)
        {
            memset(&m, 0, sizeof(m));
            m.ImageBase = static_cast<Traits::PVOID>(FAKE_KERNEL_BASE);
            m.MappedBase = m.ImageBase;
            m.ImageSize = FAKE_KERNEL_SIZE;
            m.LoadCount = 1;

            constexpr std::string_view directory = R"(\SystemRoot\system32\)";
            constexpr std::string_view full_path = R"(\SystemRoot\system32\ntoskrnl.exe)";
            m.OffsetToFileName = static_cast<USHORT>(directory.size());
            memcpy(m.FullPathName, full_path.data(), full_path.size() + 1);
        }

        NTSTATUS handle_system_module_information(const syscall_context& c, const uint64_t system_information,
                                                  const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
        {
            using Traits = EmulatorTraits<Emu64>;
            using modules_t = RTL_PROCESS_MODULES<Traits>;
            using module_t = RTL_PROCESS_MODULE_INFORMATION<Traits>;

            constexpr auto header_size = offsetof(modules_t, Modules);
            constexpr auto required = static_cast<uint32_t>(header_size + sizeof(module_t));

            if (return_length)
            {
                return_length.write(required);
            }

            if (system_information_length < required)
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            modules_t header{};
            memset(&header, 0, sizeof(header));
            header.NumberOfModules = 1;
            c.emu.write_memory(system_information, &header, header_size);

            module_t mod{};
            fill_ntoskrnl_module<Traits>(mod);
            c.emu.write_memory(system_information + header_size, &mod, sizeof(mod));

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_system_module_information_ex(const syscall_context& c, const uint64_t system_information,
                                                     const uint32_t system_information_length,
                                                     const emulator_object<uint32_t> return_length)
        {
            using Traits = EmulatorTraits<Emu64>;
            using module_ex_t = RTL_PROCESS_MODULE_INFORMATION_EX<Traits>;

            constexpr auto required = static_cast<uint32_t>(sizeof(module_ex_t));

            if (return_length)
            {
                return_length.write(required);
            }

            if (system_information_length < required)
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            module_ex_t entry{};
            memset(&entry, 0, sizeof(entry));
            entry.NextOffset = 0;
            fill_ntoskrnl_module<Traits>(entry.BaseInfo);
            entry.DefaultBase = entry.BaseInfo.ImageBase;

            c.emu.write_memory(system_information, &entry, sizeof(entry));
            return STATUS_SUCCESS;
        }

        struct kernel_object_type
        {
            USHORT index{};
            ACCESS_MASK generic_all{};
        };

        // Object type indices and GENERIC_ALL mappings that NtQueryObject(ObjectTypesInformation) reports on
        // ntoskrnl 10.0.19041.7417. Window, menu and other USER objects are not kernel objects.
        std::optional<kernel_object_type> get_kernel_object_type(const handle_types::type type)
        {
            switch (type)
            {
            case handle_types::file:
            case handle_types::device:
                return kernel_object_type{.index = 37, .generic_all = 0x1F01FF};
            case handle_types::event:
                return kernel_object_type{.index = 16, .generic_all = 0x1F0003};
            case handle_types::section:
                return kernel_object_type{.index = 42, .generic_all = 0xF001F};
            case handle_types::semaphore:
                return kernel_object_type{.index = 19, .generic_all = 0x1F0003};
            case handle_types::port:
                return kernel_object_type{.index = 46, .generic_all = 0x1F0001};
            case handle_types::thread:
            case handle_types::managed_thread:
                return kernel_object_type{.index = 8, .generic_all = 0x1FFFFF};
            case handle_types::registry:
                return kernel_object_type{.index = 44, .generic_all = 0xF003F};
            case handle_types::mutant:
                return kernel_object_type{.index = 17, .generic_all = 0x1F0001};
            case handle_types::timer:
                return kernel_object_type{.index = 20, .generic_all = 0x1F0003};
            case handle_types::desktop:
                return kernel_object_type{.index = 25, .generic_all = 0xF01FF};
            case handle_types::io_completion:
                return kernel_object_type{.index = 35, .generic_all = 0x1F0003};
            case handle_types::wait_completion_packet:
                return kernel_object_type{.index = 36, .generic_all = 0xF0001};
            case handle_types::worker_factory:
                return kernel_object_type{.index = 30, .generic_all = 0xF00FF};
            case handle_types::token:
                return kernel_object_type{.index = 5, .generic_all = 0xF01FF};
            case handle_types::job:
                return kernel_object_type{.index = 6, .generic_all = 0x1F003F};
            case handle_types::private_namespace:
                return kernel_object_type{.index = 3, .generic_all = 0xF000F};
            case handle_types::process:
                return kernel_object_type{.index = 7, .generic_all = 0x1FFFFF};
            case handle_types::window_station:
                return kernel_object_type{.index = 24, .generic_all = 0xF037F};
            case handle_types::debug_object:
                return kernel_object_type{.index = 15, .generic_all = 0x1F000F};
            default:
                return std::nullopt;
            }
        }

        struct kernel_handle
        {
            handle guest_handle{};
            handle_types::type type{};
            // The object's identity; the interactive window station lives in no store and keeps a pseudo reference.
            object_reference reference{};
            handle_attributes attributes{};
        };

        template <handle_types::type Type, typename T>
        void collect_kernel_handles(std::vector<kernel_handle>& handles, const handle_store<Type, T>& store)
        {
            for (const auto& entry : store.handle_entries())
            {
                const auto handle = entry.first;
                handles.push_back({.guest_handle = handle,
                                   .type = Type,
                                   .reference = store.reference_of(handle).value_or(object_reference{}),
                                   .attributes = store.attributes_of(handle)});
            }
        }

        std::vector<kernel_handle> collect_kernel_handles(const process_context& proc)
        {
            std::vector<kernel_handle> handles{};
            collect_kernel_handles(handles, proc.events);
            collect_kernel_handles(handles, proc.files);
            collect_kernel_handles(handles, proc.sections);
            collect_kernel_handles(handles, proc.devices);
            collect_kernel_handles(handles, proc.semaphores);
            collect_kernel_handles(handles, proc.io_completions);
            collect_kernel_handles(handles, proc.wait_completion_packets);
            collect_kernel_handles(handles, proc.worker_factories);
            collect_kernel_handles(handles, proc.jobs);
            collect_kernel_handles(handles, proc.ports);
            collect_kernel_handles(handles, proc.mutants);
            collect_kernel_handles(handles, proc.private_namespaces);
            collect_kernel_handles(handles, proc.window_stations);
            collect_kernel_handles(handles, proc.desktops);
            collect_kernel_handles(handles, proc.debug_objects);
            collect_kernel_handles(handles, proc.timers);
            collect_kernel_handles(handles, proc.registry_keys);
            collect_kernel_handles(handles, proc.processes);
            collect_kernel_handles(handles, proc.managed_threads);
            collect_kernel_handles(handles, proc.threads);
            collect_kernel_handles(handles, proc.tokens);

            // Until the process sets another one, NtUserGetProcessWindowStation returns the interactive window station as
            // the fixed handle 1. It is the process's window station handle like any other, but it lives in no store.
            if (proc.process_window_station != 0 && make_handle(proc.process_window_station).value.type != handle_types::window_station)
            {
                handles.push_back({.guest_handle = make_handle(proc.process_window_station),
                                   .type = handle_types::window_station,
                                   .reference = object_reference{.type = handle_types::window_station,
                                                                 .pseudo = make_pseudo_handle(1, handle_types::window_station)}});
            }

            std::ranges::sort(handles, {}, [](const kernel_handle& h) { return static_cast<uint32_t>(h.guest_handle.bits); });
            return handles;
        }

        constexpr uint64_t FAKE_KERNEL_OBJECT_BASE = 0xFFFFB00000000000ULL;

        uint64_t get_fake_kernel_object_address(const object_reference& reference)
        {
            // ObpCaptureHandleInformationEx takes Object from the handle table entry's object header, so every handle to one
            // object reports the same address: key by the object's identity, not by the handle value. The key stays compact
            // (a per-store ordinal plus the type) so the shifted address does not overflow the fake kernel range.
            constexpr uint64_t first_object_index = 1ULL << 32;
            constexpr uint64_t ordinal_mask = (1ULL << 30) - 1;
            // The interactive station lives in no store; a reserved ordinal keeps it apart from any real station.
            const auto ordinal = reference.is_pseudo() ? ordinal_mask : (reference.index - first_object_index) & ordinal_mask;
            const auto object_key = (static_cast<uint64_t>(reference.object_type()) << 30) | ordinal;
            return FAKE_KERNEL_OBJECT_BASE + (object_key << 6);
        }

        NTSTATUS handle_system_extended_handle_information(const syscall_context& c, const uint64_t system_information,
                                                           const uint32_t system_information_length,
                                                           const emulator_object<uint32_t> return_length)
        {
            using Traits = EmulatorTraits<Emu64>;
            using information_t = SYSTEM_HANDLE_INFORMATION_EX<Traits>;
            using entry_t = SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX<Traits>;

            constexpr auto header_size = offsetof(information_t, Handles);
            constexpr auto minimum_size = static_cast<uint32_t>(header_size + sizeof(entry_t));

            if (system_information_length < minimum_size)
            {
                return_length.write_if_valid(minimum_size);
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            if (system_information % alignof(Traits::ULONG_PTR) != 0)
            {
                return STATUS_DATATYPE_MISALIGNMENT;
            }

            std::vector<std::pair<kernel_handle, kernel_object_type>> entries{};
            for (const auto& h : collect_kernel_handles(c.proc))
            {
                if (const auto type = get_kernel_object_type(h.type))
                {
                    entries.emplace_back(h, *type);
                }
            }

            // NumberOfHandles counts every handle even when the buffer holds fewer entries. The kernel never
            // writes the header's Reserved field or the Reserved field of an entry.
            const Traits::ULONG_PTR number_of_handles = entries.size();
            c.emu.write_memory(system_information, &number_of_handles, sizeof(number_of_handles));

            const auto required_size = static_cast<uint32_t>(header_size + entries.size() * sizeof(entry_t));
            const auto end = system_information + system_information_length;
            auto next_entry = system_information + header_size;

            for (const auto& [h, type] : entries)
            {
                if (next_entry + sizeof(entry_t) > end)
                {
                    break;
                }

                entry_t entry{};
                entry.Object = get_fake_kernel_object_address(h.reference);
                entry.UniqueProcessId = c.proc.process_id;
                entry.HandleValue = static_cast<uint32_t>(h.guest_handle.bits);
                entry.GrantedAccess = type.generic_all;
                entry.ObjectTypeIndex = type.index;
                entry.HandleAttributes =
                    (h.attributes.protect_from_close ? OBJ_PROTECT_CLOSE : 0) | (h.attributes.inherit ? OBJ_INHERIT : 0);
                c.emu.write_memory(next_entry, &entry, offsetof(entry_t, Reserved));
                next_entry += sizeof(entry_t);
            }

            return_length.write_if_valid(required_size);
            return required_size > system_information_length ? STATUS_INFO_LENGTH_MISMATCH : STATUS_SUCCESS;
        }

        NTSTATUS handle_system_basicprocess_information(const syscall_context& c, const uint64_t system_information,
                                                        const uint32_t system_information_length,
                                                        const emulator_object<uint32_t> return_length)
        {
            using Traits = EmulatorTraits<Emu64>;
            using proc_t = SYSTEM_BASICPROCESS_INFORMATION<Traits>;

            uint64_t process_id = c.proc.process_id;

            if (c.vcpu.active_thread && c.vcpu.active_thread->teb64)
            {
                process_id = c.vcpu.active_thread->teb64->field<CLIENT_ID64>(offsetof(TEB64, ClientId)).read().UniqueProcess;
            }

            const auto image_name = u8_to_u16(c.win_emu.mod_manager.executable->name);
            const auto image_name_length = image_name.size() * sizeof(char16_t);
            const auto image_name_buffer_length = image_name_length + sizeof(char16_t);
            const auto required = static_cast<uint32_t>(sizeof(proc_t) + image_name_buffer_length);

            if (return_length)
            {
                return_length.write(required);
            }

            if (system_information_length < required)
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            proc_t proc{};

            proc.NextEntryOffset = 0; // Single process; terminator
            proc.UniqueProcessId = process_id;
            proc.InheritedFromUniqueProcessId = c.proc.parent_process_id;

            // Ideally this should be a monotonically increasing value assigned when
            // the emulated process is created. The process ID is a reasonable fallback
            // when no separate sequence number is available.
            proc.SequenceNumber = process_id;

            const auto image_name_buffer = system_information + sizeof(proc);
            proc.ImageName.Length = static_cast<USHORT>(image_name_length);
            proc.ImageName.MaximumLength = static_cast<USHORT>(image_name_buffer_length);
            proc.ImageName.Buffer = image_name_buffer;

            c.emu.write_memory(system_information, &proc, sizeof(proc));
            c.emu.write_memory(image_name_buffer, image_name.c_str(), image_name_buffer_length);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_system_process_information(const syscall_context& c, const uint64_t system_information,
                                                   const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
        {
            using Traits = EmulatorTraits<Emu64>;
            using proc_t = SYSTEM_PROCESS_INFORMATION<Traits>;
            using thread_t = SYSTEM_THREAD_INFORMATION<Traits>;

            uint64_t process_id = c.proc.process_id;
            uint64_t active_tid = 0;
            if (c.vcpu.active_thread && c.vcpu.active_thread->teb64)
            {
                const auto client_id = c.vcpu.active_thread->teb64->field<CLIENT_ID64>(offsetof(TEB64, ClientId)).read();
                process_id = client_id.UniqueProcess;
                active_tid = client_id.UniqueThread;
            }

            std::vector<uint64_t> thread_ids;
            for (const auto& t : c.proc.threads | std::views::values)
            {
                if (t.is_terminated() || !t.teb64)
                {
                    continue;
                }
                thread_ids.push_back(t.teb64->field<CLIENT_ID64>(offsetof(TEB64, ClientId)).read().UniqueThread);
            }

            if (thread_ids.empty())
            {
                thread_ids.push_back(active_tid);
            }

            const auto image_name = u8_to_u16(c.win_emu.mod_manager.executable->name);
            const auto image_name_length = image_name.size() * sizeof(char16_t);
            const auto image_name_buffer_length = image_name_length + sizeof(char16_t);
            const auto thread_information_length = thread_ids.size() * sizeof(thread_t);
            const auto required = static_cast<uint32_t>(sizeof(proc_t) + thread_information_length + image_name_buffer_length);

            if (return_length)
            {
                return_length.write(required);
            }

            if (system_information_length < required)
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            proc_t proc{};
            memset(&proc, 0, sizeof(proc));
            proc.NextEntryOffset = 0; // single process; terminator
            proc.NumberOfThreads = static_cast<ULONG>(thread_ids.size());
            proc.BasePriority = 8;
            proc.UniqueProcessId = process_id;
            proc.InheritedFromUniqueProcessId = c.proc.parent_process_id;
            proc.HandleCount = 0;
            proc.SessionId = token_session_id;

            const auto image_name_buffer = system_information + sizeof(proc) + thread_information_length;
            proc.ImageName.Length = static_cast<USHORT>(image_name_length);
            proc.ImageName.MaximumLength = static_cast<USHORT>(image_name_buffer_length);
            proc.ImageName.Buffer = image_name_buffer;

            c.emu.write_memory(system_information, &proc, sizeof(proc));

            for (size_t i = 0; i < thread_ids.size(); ++i)
            {
                thread_t info{};
                memset(&info, 0, sizeof(info));
                info.ClientId.UniqueProcess = process_id;
                info.ClientId.UniqueThread = thread_ids[i];
                info.Priority = 8;
                info.BasePriority = 8;
                info.ThreadState = 5; // Waiting
                info.WaitReason = 6;  // WrQueue
                c.emu.write_memory(system_information + sizeof(proc_t) + i * sizeof(thread_t), &info, sizeof(info));
            }

            c.emu.write_memory(image_name_buffer, image_name.c_str(), image_name_buffer_length);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_system_pagefile_information(const syscall_context& c, const uint64_t system_information,
                                                    const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
        {
            using info_t = SYSTEM_PAGEFILE_INFORMATION<EmulatorTraits<Emu64>>;

            constexpr std::u16string_view page_file_name{u"\\??\\C:\\pagefile.sys"};
            constexpr auto page_file_name_size = static_cast<uint32_t>(page_file_name.size() * sizeof(char16_t));
            constexpr auto required_length = static_cast<uint32_t>(sizeof(info_t)) + page_file_name_size;

            if (return_length)
            {
                return_length.write(required_length);
            }

            if (system_information_length < required_length)
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            info_t info{};
            info.TotalSize = 0x100000;
            info.TotalInUse = 0x1000;
            info.PeakUsage = 0x2000;
            info.PageFileName.Length = page_file_name_size;
            info.PageFileName.MaximumLength = page_file_name_size;
            info.PageFileName.Buffer = system_information + sizeof(info);

            c.emu.write_memory(system_information, info);
            c.emu.write_memory(info.PageFileName.Buffer, page_file_name.data(), page_file_name_size);
            return STATUS_SUCCESS;
        }

        // ExpQuerySystemInformation: what both syscalls ask once their own checks pass.
        static NTSTATUS query_system_information(const syscall_context& c, const uint32_t info_class, const uint64_t input_buffer,
                                                 const uint32_t input_buffer_length, const std::optional<USHORT> own_group,
                                                 const uint64_t system_information, const uint32_t system_information_length,
                                                 const emulator_object<uint32_t> return_length)
        {
            if (const auto status = probe_system_information(c, info_class, system_information, system_information_length, return_length);
                status != STATUS_SUCCESS)
            {
                return status;
            }

            if (info_class > last_system_information_class)
            {
                c.win_emu.log.error("Unsupported NtQuerySystemInformation(Ex) info class: 0x%X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            if (answers_for_one_processor_group(info_class))
            {
                if (const auto status = check_processor_group(c, own_group, input_buffer, input_buffer_length); status != STATUS_SUCCESS)
                {
                    return status;
                }
            }

            switch (info_class)
            {
            case SystemBasicProcessInformation:
                return handle_system_basicprocess_information(c, system_information, system_information_length, return_length);

            case SystemProcessInformation:
                return handle_system_process_information(c, system_information, system_information_length, return_length);

            case SystemHandleCountInformation:
                return handle_query<SYSTEM_HANDLECOUNT_INFORMATION>(
                    c.emu, system_information, system_information_length, return_length, [&](SYSTEM_HANDLECOUNT_INFORMATION& info) {
                        info.ProcessCount = 1;
                        info.ThreadCount = static_cast<ULONG>(std::max<size_t>(c.proc.get_live_thread_count(), 1));
                        info.HandleCount = static_cast<ULONG>(c.proc.handle_count());
                    });

            case SystemHypervisorSharedPageInformation:
                // ntdll keeps this address and computes QueryPerformanceCounter from the page in user mode.
                if (const auto page = c.proc.kusd.reference_tsc_page())
                {
                    return handle_query<uint64_t>(c.emu, system_information, system_information_length, return_length,
                                                  [&](uint64_t& address) { address = *page; });
                }

                return STATUS_NOT_SUPPORTED;

            case SystemFlushInformation:
            case SystemSecureBootPolicyInformation:
            case SystemCodeIntegrityPoliciesFullInformation:
            case SystemFeatureConfigurationInformation:
            case SystemFeatureConfigurationSectionInformation:
            case SystemPolicyInformation:
                return STATUS_NOT_SUPPORTED;

            case SystemFirmwareTableInformation:
                return query_firmware_table(c, system_information, system_information_length, return_length);

            case SystemControlFlowTransition:
                c.win_emu.callbacks.on_suspicious_activity("Warbird control flow transition");
                return STATUS_NOT_SUPPORTED;

            case SystemModuleInformation:
                return handle_system_module_information(c, system_information, system_information_length, return_length);

            case SystemModuleInformationEx:
                return handle_system_module_information_ex(c, system_information, system_information_length, return_length);

            case SystemLeapSecondInformation: {
                struct system_leap_second_information
                {
                    BOOLEAN enabled;
                    std::array<uint8_t, 3> reserved;
                    ULONG flags;
                };

                static_assert(sizeof(system_leap_second_information) == 8);
                if (return_length)
                {
                    return_length.write(sizeof(system_leap_second_information));
                }
                if (system_information_length != sizeof(system_leap_second_information))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                c.emu.write_memory(system_information, system_leap_second_information{});
                return STATUS_SUCCESS;
            }

            case SystemTimeOfDayInformation:
                return handle_query<SYSTEM_TIMEOFDAY_INFORMATION64>(c.emu, system_information, system_information_length, return_length,
                                                                    [&](SYSTEM_TIMEOFDAY_INFORMATION64& info) {
                                                                        memset(&info, 0, sizeof(info));
                                                                        info.BootTime.QuadPart = 0;
                                                                        info.TimeZoneId = 0x00000002;
                                                                        // TODO: Fill
                                                                    });

            case SystemTimeZoneInformation:
            case SystemCurrentTimeZoneInformation:
                return handle_query<SYSTEM_TIMEZONE_INFORMATION>(
                    c.emu, system_information, system_information_length, return_length, [&](SYSTEM_TIMEZONE_INFORMATION& tzi) {
                        memset(&tzi, 0, sizeof(tzi));

                        tzi.Bias = -60;
                        tzi.StandardBias = 0;
                        tzi.DaylightBias = -60;

                        constexpr std::u16string_view std_name{u"W. Europe Standard Time"};
                        memcpy(&tzi.StandardName.arr[0], std_name.data(), std_name.size() * sizeof(char16_t));

                        constexpr std::u16string_view dlt_name{u"W. Europe Daylight Time"};
                        memcpy(&tzi.DaylightName.arr[0], dlt_name.data(), dlt_name.size() * sizeof(char16_t));

                        // Standard Time: Last Sunday in October, 03:00
                        tzi.StandardDate.wMonth = 10;
                        tzi.StandardDate.wDayOfWeek = 0;
                        tzi.StandardDate.wDay = 5;
                        tzi.StandardDate.wHour = 3;
                        tzi.StandardDate.wMinute = 0;
                        tzi.StandardDate.wSecond = 0;
                        tzi.StandardDate.wMilliseconds = 0;

                        // Daylight Time: Last Sunday in March, 02:00
                        tzi.DaylightDate.wMonth = 3;
                        tzi.DaylightDate.wDayOfWeek = 0;
                        tzi.DaylightDate.wDay = 5;
                        tzi.DaylightDate.wHour = 2;
                        tzi.DaylightDate.wMinute = 0;
                        tzi.DaylightDate.wSecond = 0;
                        tzi.DaylightDate.wMilliseconds = 0;
                    });

            case SystemDynamicTimeZoneInformation:
                return handle_query<SYSTEM_DYNAMIC_TIMEZONE_INFORMATION>(
                    c.emu, system_information, system_information_length, return_length, [&](SYSTEM_DYNAMIC_TIMEZONE_INFORMATION& dtzi) {
                        memset(&dtzi, 0, sizeof(dtzi));

                        dtzi.Bias = -60;
                        dtzi.StandardBias = 0;
                        dtzi.DaylightBias = -60;

                        constexpr std::u16string_view std_name{u"W. Europe Standard Time"};
                        memcpy(&dtzi.StandardName.arr[0], std_name.data(), std_name.size() * sizeof(char16_t));

                        constexpr std::u16string_view dlt_name{u"W. Europe Daylight Time"};
                        memcpy(&dtzi.DaylightName.arr[0], dlt_name.data(), dlt_name.size() * sizeof(char16_t));

                        constexpr std::u16string_view key_name{u"W. Europe Standard Time"};
                        memcpy(&dtzi.TimeZoneKeyName.arr[0], key_name.data(), key_name.size() * sizeof(char16_t));

                        // Standard Time: Last Sunday in October, 03:00
                        dtzi.StandardDate.wMonth = 10;
                        dtzi.StandardDate.wDayOfWeek = 0;
                        dtzi.StandardDate.wDay = 5;
                        dtzi.StandardDate.wHour = 3;
                        dtzi.StandardDate.wMinute = 0;
                        dtzi.StandardDate.wSecond = 0;
                        dtzi.StandardDate.wMilliseconds = 0;

                        // Daylight Time: Last Sunday in March, 02:00
                        dtzi.DaylightDate.wMonth = 3;
                        dtzi.DaylightDate.wDayOfWeek = 0;
                        dtzi.DaylightDate.wDay = 5;
                        dtzi.DaylightDate.wHour = 2;
                        dtzi.DaylightDate.wMinute = 0;
                        dtzi.DaylightDate.wSecond = 0;
                        dtzi.DaylightDate.wMilliseconds = 0;

                        dtzi.DynamicDaylightTimeDisabled = FALSE;
                    });

            case SystemMemoryUsageInformation:
            case SystemFullMemoryInformation:
            case SystemSummaryMemoryInformation:
                return handle_system_memory_usage_information(c, info_class, system_information, system_information_length, return_length);

            case SystemRangeStartInformation:
                return handle_query<SYSTEM_RANGE_START_INFORMATION64>(c.emu, system_information, system_information_length, return_length,
                                                                      [&](SYSTEM_RANGE_START_INFORMATION64& info) {
                                                                          info.SystemRangeStart = 0xFFFF800000000000; //
                                                                      });

            case SystemProcessorPerformanceInformation: {
                // Per-processor CPU time counters. We don't track real CPU time, so report an idle system:
                // IdleTime == KernelTime (Windows kernel time includes idle), UserTime == 0. Use the
                // executed-instruction tick as a monotonic clock so consecutive samples differ and callers
                // computing usage from deltas don't divide by zero.
                const auto processor_count = c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; });
                constexpr auto entry_size = sizeof(SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION);
                const auto required = static_cast<uint32_t>(processor_count * entry_size);

                if (return_length)
                {
                    return_length.try_write(required);
                }

                if (system_information_length < required)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const auto tick = static_cast<int64_t>(c.win_emu.get_executed_instructions());
                std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> entries(processor_count);
                for (auto& entry : entries)
                {
                    memset(&entry, 0, sizeof(entry));
                    entry.IdleTime.QuadPart = tick;
                    entry.KernelTime.QuadPart = tick;
                }

                c.emu.write_memory(system_information, entries.data(), entries.size() * entry_size);
                return STATUS_SUCCESS;
            }

            case SystemProcessorInformation:
            case SystemEmulationProcessorInformation:
                return handle_query<SYSTEM_PROCESSOR_INFORMATION64>(
                    c.emu, system_information, system_information_length, return_length, [&](SYSTEM_PROCESSOR_INFORMATION64& info) {
                        memset(&info, 0, sizeof(info));
                        info.MaximumProcessors = 2;
                        auto* arm64 = dynamic_cast<arm64_cpu*>(&c.emu);
                        if (arm64 && info_class == SystemProcessorInformation)
                        {
                            // Windows on ARM reports the MIDR part number as the level and variant/revision as the revision.
                            const auto midr = arm64->reg(arm64_register::midr_el1);
                            info.ProcessorArchitecture = PROCESSOR_ARCHITECTURE_ARM64;
                            info.ProcessorLevel = static_cast<USHORT>((midr >> 4) & 0xFFF);
                            info.ProcessorRevision = static_cast<USHORT>((((midr >> 20) & 0xF) << 8) | (midr & 0xF));
                            info.ProcessorFeatureBits = ARM64_PROCESSOR_FEATURE_BITS;
                            return;
                        }

                        info.ProcessorArchitecture =
                            (info_class == SystemProcessorInformation ? PROCESSOR_ARCHITECTURE_AMD64 : PROCESSOR_ARCHITECTURE_INTEL);
                        // TODO: Figure out the best way to derive this from 'kusd.ProcessorFeatures'
                        info.ProcessorFeatureBits = static_cast<ULONG>(PROCESSOR_FEATURE_BITS);
                    });

            case SystemProcessorFeaturesInformation:
                return handle_query<SYSTEM_PROCESSOR_FEATURES_INFORMATION64>(c.emu, system_information, system_information_length,
                                                                             return_length,
                                                                             [&](SYSTEM_PROCESSOR_FEATURES_INFORMATION64& info) {
                                                                                 // TODO: Figure out the best way to derive this from
                                                                                 //       'kusd.ProcessorFeatures'
                                                                                 info.ProcessorFeatureBits = PROCESSOR_FEATURE_BITS;
                                                                             });

            case SystemProcessorFeaturesBitMapInformation:
                return handle_query<std::array<ULONG64, 2>>(
                    c.emu, system_information, system_information_length, return_length, [&](std::array<ULONG64, 2>& bitmap) {
                        bitmap = {};

                        c.proc.kusd.access([&](KUSER_SHARED_DATA64& kusd) {
                            const auto& features = kusd.ProcessorFeatures.arr;
                            const std::size_t count = std::min<std::size_t>(128, std::size(features));

                            for (std::size_t index = 0; index < count; ++index)
                            {
                                if (features[index])
                                {
                                    bitmap[index / 64] |= ULONG64{1} << (index % 64);
                                }
                            }
                        });
                    });

            case SystemNumaProcessorMap:
                return handle_query<SYSTEM_NUMA_INFORMATION64>(c.emu, system_information, system_information_length, return_length,
                                                               [&](SYSTEM_NUMA_INFORMATION64& info) {
                                                                   memset(&info, 0, sizeof(info));
                                                                   info.ActiveProcessorsGroupAffinity->Mask = 0xFFF;
                                                                   info.AvailableMemory[0] = 0xFFF;
                                                                   info.Pad[0] = 0xFFF;
                                                               });

            case SystemErrorPortTimeouts:
                return handle_query<SYSTEM_ERROR_PORT_TIMEOUTS>(c.emu, system_information, system_information_length, return_length,
                                                                [&](SYSTEM_ERROR_PORT_TIMEOUTS& info) {
                                                                    info.StartTimeout = 0;
                                                                    info.CommTimeout = 0;
                                                                });

            case SystemKernelDebuggerInformation:
                return handle_query<SYSTEM_KERNEL_DEBUGGER_INFORMATION>(c.emu, system_information, system_information_length, return_length,
                                                                        [&](SYSTEM_KERNEL_DEBUGGER_INFORMATION& info) {
                                                                            info.KernelDebuggerEnabled = FALSE;
                                                                            info.KernelDebuggerNotPresent = TRUE;
                                                                        });

            case SystemLogicalProcessorAndGroupInformation:
                return handle_logical_processor_and_group_information(c, input_buffer, input_buffer_length, system_information,
                                                                      system_information_length, return_length);

            case SystemCpuSetInformation:
                return handle_cpu_set_information(c, system_information, system_information_length, return_length);

            case SystemLogicalProcessorInformation: {
                using info_type = EMU_SYSTEM_LOGICAL_PROCESSOR_INFORMATION<EmulatorTraits<Emu64>>;

                return handle_query<info_type>(c.emu, system_information, system_information_length, return_length, [&](info_type& info) {
                    info.Relationship = RelationProcessorCore;

                    using mask_type = decltype(info.ProcessorMask);
                    const auto active_processor_count =
                        c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; });
                    info.ProcessorMask = (static_cast<mask_type>(1) << active_processor_count) - 1;
                });
            }

            case SystemBasicInformation:
            case SystemEmulationBasicInformation:
                return handle_query<SYSTEM_BASIC_INFORMATION64>(
                    c.emu, system_information, system_information_length, return_length, [&](SYSTEM_BASIC_INFORMATION64& basic_info) {
                        basic_info.Reserved = 0;
                        basic_info.TimerResolution = 0x0002625a;
                        basic_info.PageSize = 0x1000;
                        basic_info.NumberOfPhysicalPages = physical_page_count;
                        basic_info.LowestPhysicalPageNumber = lowest_physical_page;
                        basic_info.HighestPhysicalPageNumber = highest_physical_page;
                        basic_info.AllocationGranularity = ALLOCATION_GRANULARITY;
                        basic_info.MinimumUserModeAddress = MIN_ALLOCATION_ADDRESS;
                        // WoW64 converts this for 32-bit code, whose images are all reported as large address aware.
                        basic_info.MaximumUserModeAddress = info_class == SystemEmulationBasicInformation && c.proc.is_wow64_process
                                                                ? wow64_large_address_aware_maximum
                                                                : MAX_ALLOCATION_ADDRESS;
                        const auto processor_count =
                            c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return kusd.ActiveProcessorCount; });
                        basic_info.ActiveProcessorsAffinityMask = (processor_count >= 64) ? ~0ull : ((1ull << processor_count) - 1);
                        basic_info.NumberOfProcessors = static_cast<char>(processor_count);
                    });

            case SystemDeviceInformation:
                return handle_query<SYSTEM_DEVICE_INFORMATION>(c.emu, system_information, system_information_length, return_length,
                                                               [&](SYSTEM_DEVICE_INFORMATION& info) {
                                                                   memset(&info, 0, sizeof(info));
                                                                   info.NumberOfDisks = 1;
                                                               });

            case SystemExceptionInformation:
                return handle_query<SYSTEM_EXCEPTION_INFORMATION>(
                    c.emu, system_information, system_information_length, return_length,
                    [&](SYSTEM_EXCEPTION_INFORMATION& info) { memset(&info, 0, sizeof(info)); });

            case SystemLookasideInformation:
                if (return_length)
                {
                    return_length.try_write(0);
                }
                return STATUS_SUCCESS;

            case SystemPageFileInformation:
                return handle_system_pagefile_information(c, system_information, system_information_length, return_length);

            case SystemMemoryListInformation:
                return handle_query<SYSTEM_MEMORY_LIST_INFORMATION64>(
                    c.emu, system_information, system_information_length, return_length,
                    [&](SYSTEM_MEMORY_LIST_INFORMATION64& info) { memset(&info, 0, sizeof(info)); });

            case SystemFileCacheInformation:
            case SystemFileCacheInformationEx:
                return handle_query<SYSTEM_FILECACHE_INFORMATION64>(
                    c.emu, system_information, system_information_length, return_length,
                    [&](SYSTEM_FILECACHE_INFORMATION64& info) { memset(&info, 0, sizeof(info)); });

            case SystemPerformanceInformation:
                if (system_information_length < sizeof(SYSTEM_PERFORMANCE_MEMORY_INFORMATION64))
                {
                    if (return_length)
                    {
                        return_length.try_write(static_cast<ULONG>(sizeof(SYSTEM_PERFORMANCE_MEMORY_INFORMATION64)));
                    }
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                c.emu.set_memory(system_information, 0, system_information_length);
                emulator_object<SYSTEM_PERFORMANCE_MEMORY_INFORMATION64>{c.emu, system_information}.access(
                    [](SYSTEM_PERFORMANCE_MEMORY_INFORMATION64& info) {
                        info.AvailablePages = physical_page_count / 2;
                        info.CommittedPages = physical_page_count / 4;
                        info.CommitLimit = physical_page_count + physical_page_count / 2;
                        info.PeakCommitment = info.CommittedPages;
                    });
                if (return_length)
                {
                    return_length.try_write(system_information_length);
                }
                return STATUS_SUCCESS;

            case SystemBasicPerformanceInformation:
                if (system_information_length != sizeof(SYSTEM_BASIC_PERFORMANCE_INFORMATION64))
                {
                    if (return_length)
                    {
                        return_length.try_write(sizeof(SYSTEM_BASIC_PERFORMANCE_INFORMATION64));
                    }
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                return handle_query<SYSTEM_BASIC_PERFORMANCE_INFORMATION64>(
                    c.emu, system_information, system_information_length, return_length, [](SYSTEM_BASIC_PERFORMANCE_INFORMATION64& info) {
                        info.AvailablePages = physical_page_count / 2;
                        info.CommittedPages = physical_page_count / 4;
                        info.CommitLimit = physical_page_count + physical_page_count / 2;
                        info.PeakCommitment = info.CommittedPages;
                    });

            case SystemProcessorPowerInformation:
            case SystemInterruptInformation:
            case SystemProcessorIdleInformation:
                // Per-processor arrays we don't model: report no activity by zeroing exactly the caller's buffer, which
                // keeps any processor count happy instead of rejecting an unexpected size.
                if (system_information)
                {
                    c.emu.set_memory(system_information, 0, system_information_length);
                }
                if (return_length)
                {
                    return_length.try_write(system_information_length);
                }
                return STATUS_SUCCESS;

            case SystemRecommendedSharedDataAlignment:
                return handle_query<ULONG>(c.emu, system_information, system_information_length, return_length,
                                           [&](ULONG& alignment) { alignment = 64; });

            case SystemNumaAvailableMemory:
                return handle_query<SYSTEM_NUMA_INFORMATION64>(c.emu, system_information, system_information_length, return_length,
                                                               [&](SYSTEM_NUMA_INFORMATION64& info) {
                                                                   memset(&info, 0, sizeof(info));
                                                                   info.AvailableMemory[0] = 0x80000000ull;
                                                               });

            // The second class only differs in what newer ntdll builds ask it with, as IsWow64Process does.
            case SystemSupportedProcessorArchitectures:
            case SystemSupportedProcessorArchitectures2: {
                constexpr auto num_arch = 2;

                // The input is the process whose machine Windows marks with the Process flag; NULL marks none.
                if (input_buffer_length != sizeof(handle))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                handle process{};
                if (!c.emu.try_read_memory(input_buffer, &process, sizeof(process)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
                const auto is_current_process = process.bits != 0 && c.proc.is_current_process_handle(process);
                const auto* other_process =
                    !is_current_process && process.value.type == handle_types::process ? c.proc.processes.get(process) : nullptr;
                const auto is_other_process = other_process != nullptr;
                const auto process_is_wow64 =
                    is_current_process ? c.proc.is_wow64_process : is_other_process && other_process->is_wow64_process;
                if (process.bits != 0 && !is_current_process && !is_other_process)
                {
                    return process == CURRENT_THREAD || process.value.type == handle_types::thread ? STATUS_OBJECT_TYPE_MISMATCH
                                                                                                   : STATUS_INVALID_HANDLE;
                }

                const auto required_length = sizeof(SYSTEM_SUPPORTED_PROCESSOR_ARCHITECTURES_INFORMATION) * (num_arch + 1);
                if (system_information_length < required_length)
                {
                    if (return_length)
                    {
                        return_length.try_write(required_length);
                    }

                    return STATUS_BUFFER_TOO_SMALL;
                }

                std::array<SYSTEM_SUPPORTED_PROCESSOR_ARCHITECTURES_INFORMATION, num_arch + 1> supported_arch{};
                const auto is_arm64 = c.proc.native_architecture == windows_guest_architecture::arm64;
                supported_arch[0].Machine = is_arm64 ? IMAGE_FILE_MACHINE_ARM64 : IMAGE_FILE_MACHINE_AMD64;
                supported_arch[0].KernelMode = 1;
                supported_arch[0].UserMode = 1;
                supported_arch[0].Native = 1;
                supported_arch[0].Process = (is_current_process || is_other_process) && !process_is_wow64 ? 1 : 0;
                supported_arch[1].Machine = IMAGE_FILE_MACHINE_I386;
                supported_arch[1].UserMode = 1;
                supported_arch[1].Process = process_is_wow64 ? 1 : 0;
                supported_arch[1].WoW64Container = 1;

                c.emu.write_memory(system_information, supported_arch);
                if (return_length)
                {
                    return_length.try_write(required_length);
                }
                return STATUS_SUCCESS;
            }

            case SystemCodeIntegrityInformation: {
                // Report a normal retail configuration: code integrity (driver signature enforcement) enabled,
                // test-signing/debug off, so anti-tamper checks observe a non-tampered system.
                constexpr ULONG CODEINTEGRITY_OPTION_ENABLED = 0x1;
                return handle_query<SYSTEM_CODEINTEGRITY_INFORMATION>(c.emu, system_information, system_information_length, return_length,
                                                                      [&](SYSTEM_CODEINTEGRITY_INFORMATION& ci) {
                                                                          ci.Length = sizeof(ci);
                                                                          ci.CodeIntegrityOptions = CODEINTEGRITY_OPTION_ENABLED;
                                                                      });
            }

            case SystemCodeIntegrityPolicyInformation: {
                struct system_code_integrity_policy_information
                {
                    ULONG options;
                    ULONG hvci_options;
                    ULONGLONG version;
                    GUID policy_guid;
                };

                static_assert(sizeof(system_code_integrity_policy_information) == 32);
                if (return_length)
                {
                    if (!return_length.try_write(sizeof(system_code_integrity_policy_information)))
                    {
                        return STATUS_ACCESS_VIOLATION;
                    }
                }
                if (system_information_length != sizeof(system_code_integrity_policy_information))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }
                const system_code_integrity_policy_information information{};
                return c.emu.try_write_memory(system_information, &information, sizeof(information)) ? STATUS_SUCCESS
                                                                                                     : STATUS_ACCESS_VIOLATION;
            }

            case SystemBootEnvironmentInformation:
                return handle_query<SYSTEM_BOOT_ENVIRONMENT_INFORMATION>(
                    c.emu, system_information, system_information_length, return_length, [&](SYSTEM_BOOT_ENVIRONMENT_INFORMATION& info) {
                        info.BootIdentifier = {.Data1 = 0x7B5E10A1,
                                               .Data2 = 0xF859,
                                               .Data3 = 0x4BD4,
                                               .Data4 = {0xA6, 0x35, 0x15, 0xC2, 0xA4, 0x4D, 0xD1, 0xE3}};
                        info.FirmwareType = 2; // FirmwareTypeUefi
                        info.BootFlags = 0;
                    });

            case SystemExtendedHandleInformation:
                if (c.win_emu.version.is_build_within(19041, 19046))
                {
                    return handle_system_extended_handle_information(c, system_information, system_information_length, return_length);
                }
                [[fallthrough]];

            default:
                c.win_emu.log.error("Unsupported system info class: 0x%X\n", info_class);
                c.emu.stop();
                return STATUS_NOT_SUPPORTED;
            }
        }

        // NtQuerySystemInformationEx's own checks come before ExpQuerySystemInformation's probe: an input, a class it takes, then
        // the input's alignment for that class and its range, which it does not touch (19041).
        NTSTATUS handle_NtQuerySystemInformationEx(const syscall_context& c, const uint32_t info_class, const uint64_t input_buffer,
                                                   const uint32_t input_buffer_length, const uint64_t system_information,
                                                   const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
        {
            if (!input_buffer || input_buffer_length == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto alignment = system_information_input_alignment(info_class);
            if (!alignment)
            {
                return STATUS_INVALID_INFO_CLASS;
            }

            if (input_buffer % *alignment != 0)
            {
                return STATUS_DATATYPE_MISALIGNMENT;
            }

            const auto input_end = input_buffer + input_buffer_length;
            if (input_end > user_probe_address || input_end < input_buffer)
            {
                return STATUS_ACCESS_VIOLATION;
            }

            return query_system_information(c, info_class, input_buffer, input_buffer_length, std::nullopt, system_information,
                                            system_information_length, return_length);
        }

        NTSTATUS handle_NtQuerySystemInformation(const syscall_context& c, const uint32_t info_class, const uint64_t system_information,
                                                 const uint32_t system_information_length, const emulator_object<uint32_t> return_length)
        {
            if (takes_input_only(info_class))
            {
                return STATUS_INVALID_INFO_CLASS;
            }

            return query_system_information(c, info_class, 0, 0, own_processor_group(info_class), system_information,
                                            system_information_length, return_length);
        }

        NTSTATUS handle_NtSetSystemInformation()
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtPowerInformation(const syscall_context& c, const uint32_t information_level, const uint64_t /*input_buffer*/,
                                           const uint32_t /*input_buffer_length*/, const uint64_t output_buffer,
                                           const uint32_t output_buffer_length)
        {
            // POWER_INFORMATION_LEVEL: ProcessorInformation = 11 (per-CPU PROCESSOR_POWER_INFORMATION).
            // Games measure CPU speed by spinning until CurrentMhz/MhzLimit reports the CPU at full clock,
            // so CurrentMhz and MhzLimit are reported equal below (ratio 1.0) to let that loop converge.
            constexpr uint32_t processor_information = 11;

            struct processor_power_information
            {
                uint32_t number;
                uint32_t max_mhz;
                uint32_t current_mhz;
                uint32_t mhz_limit;
                uint32_t max_idle_state;
                uint32_t current_idle_state;
            };

            if (information_level == processor_information)
            {
                const uint32_t count =
                    output_buffer ? output_buffer_length / static_cast<uint32_t>(sizeof(processor_power_information)) : 0;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const processor_power_information info{
                        .number = i,
                        .max_mhz = 3000,
                        .current_mhz = 3000,
                        .mhz_limit = 3000,
                        .max_idle_state = 0,
                        .current_idle_state = 0,
                    };
                    c.emu.write_memory(output_buffer + static_cast<uint64_t>(i) * sizeof(info), &info, sizeof(info));
                }

                return STATUS_SUCCESS;
            }

            // Other levels (SystemPowerInformation, battery/power policy/state, ...): report a defined,
            // idle/AC-powered state by zeroing the caller's buffer. This satisfies the typical polled
            // "power/idle status" queries without modeling the full power subsystem.
            if (output_buffer && output_buffer_length > 0)
            {
                c.emu.set_memory(output_buffer, 0, output_buffer_length);
            }

            return STATUS_SUCCESS;
        }
    }

} // namespace sogen
