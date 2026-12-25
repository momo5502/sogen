#include "std_include.hpp"
#include "process_context.hpp"
#include "code_page.hpp"

#include "emulator_utils.hpp"
#include "registry/registry_utils.hpp"
#include "sxs/activation_context.hpp"
#include "syscall_utils.hpp"
#include "token.hpp"
#include "user_profile.hpp"
#include "windows_emulator.hpp"
#include "version/windows_version_manager.hpp"

#include <utils/io.hpp>
#include <utils/buffer_accessor.hpp>
#include <regex>
#include <sstream>

namespace sogen
{

    namespace
    {

        std::vector<uint8_t> sid_string_to_bytes(const std::string& sid_string)
        {
            if (!sid_string.starts_with("S-"))
            {
                throw std::invalid_argument("invalid SID string");
            }

            std::string token{};
            std::vector<std::string> parts{};
            std::stringstream ss(sid_string.substr(2));

            while (std::getline(ss, token, '-'))
            {
                parts.push_back(token);
            }

            if (parts.size() < 2)
            {
                throw std::invalid_argument("invalid SID string");
            }

            const auto revision = static_cast<uint8_t>(std::stoul(parts[0]));
            const auto authority = std::stoull(parts[1]);
            const auto sub_authority_count = static_cast<uint8_t>(parts.size() - 2);

            std::vector<uint8_t> result;
            result.push_back(revision);
            result.push_back(sub_authority_count);

            for (int i = 5; i >= 0; --i)
            {
                result.push_back((authority >> (i * 8)) & 0xFF);
            }

            for (size_t i = 2; i < parts.size(); ++i)
            {
                uint32_t sub = std::stoul(parts[i]);
                result.push_back((sub >> 0) & 0xFF);
                result.push_back((sub >> 8) & 0xFF);
                result.push_back((sub >> 16) & 0xFF);
                result.push_back((sub >> 24) & 0xFF);
            }

            return result;
        }

        std::vector<uint8_t> get_sid(registry_manager& registry)
        {
            const auto sid_string = registry_utils::get_user_sid_string(registry);
            return sid_string_to_bytes(sid_string);
        }

        emulator_allocator create_allocator(memory_manager& memory, const size_t size, const bool is_wow64_process)
        {
            uint64_t default_allocation_base =
                (is_wow64_process == true) ? DEFAULT_ALLOCATION_ADDRESS_32BIT : DEFAULT_ALLOCATION_ADDRESS_64BIT;
            const uint64_t base = memory.allocate_memory(size, memory_permission::read_write, false, default_allocation_base);

            if (!base)
            {
                throw std::runtime_error("Failed to allocate memory for process structure");
            }

            return emulator_allocator{memory, base, size};
        }

        void append_command_line_argument(std::u16string& command_line, const std::u16string_view argument)
        {
            if (!argument.empty() && argument.find_first_of(u" \t\"") == std::u16string_view::npos)
            {
                command_line.append(argument);
                return;
            }

            command_line.push_back(u'"');
            size_t backslashes{};
            for (const auto character : argument)
            {
                if (character == u'\\')
                {
                    ++backslashes;
                    continue;
                }
                if (character == u'"')
                {
                    command_line.append(backslashes * 2 + 1, u'\\');
                }
                else
                {
                    command_line.append(backslashes, u'\\');
                }
                backslashes = 0;
                command_line.push_back(character);
            }
            command_line.append(backslashes * 2, u'\\');
            command_line.push_back(u'"');
        }

        // Above 4 GiB, where backends sharing the address space with the guest keep memory they can claim again in a
        // new process; nothing reads the GDT through a 32-bit address.
        uint64_t setup_gdt(x86_64_emulator& emu, memory_manager& memory)
        {
            const auto vcpu_count = emu.vcpu_count();

            const auto base = memory.allocate_memory(static_cast<size_t>(page_align_up(vcpu_count * GDT_LIMIT)),
                                                     memory_permission::read_write, false, DEFAULT_ALLOCATION_ADDRESS_64BIT);
            if (base == 0)
            {
                throw std::runtime_error("Failed to allocate memory for GDT");
            }

            for (size_t i = 0; i < vcpu_count; ++i)
            {
                const auto gdt_base = base + i * GDT_LIMIT;

                // Index 1 (0x08) - 64-bit kernel code (Ring 0): P=1, DPL=0, S=1, Type=0xA, L=1
                emu.write_memory<uint64_t>(gdt_base + (1 * sizeof(uint64_t)), 0x00AF9B000000FFFF);
                // Index 2 (0x10) - 64-bit kernel data (Ring 0): P=1, DPL=0, S=1, Type=0x2, L=1
                emu.write_memory<uint64_t>(gdt_base + (2 * sizeof(uint64_t)), 0x00CF93000000FFFF);
                // Index 3 (0x18) - 32-bit compatibility code (Ring 0): P=1, DPL=0, S=1, Type=0xA, DB=1, G=1
                emu.write_memory<uint64_t>(gdt_base + (3 * sizeof(uint64_t)), 0x00CF9B000000FFFF);
                // Index 4 (0x23) - 32-bit WOW64 code (Ring 3): P=1, DPL=3, S=1, Type=0xA, DB=1, G=1
                emu.write_memory<uint64_t>(gdt_base + (4 * sizeof(uint64_t)), 0x00CFFB000000FFFF);
                // Index 5 (0x2B) - user data (Ring 3): P=1, DPL=3, S=1, Type=0x2, G=1
                emu.write_memory<uint64_t>(gdt_base + (5 * sizeof(uint64_t)), 0x00CFF3000000FFFF);
                // Index 6 (0x33) - 64-bit user code (Ring 3): P=1, DPL=3, S=1, Type=0xA, L=1
                emu.write_memory<uint64_t>(gdt_base + (6 * sizeof(uint64_t)), 0x00AFFB000000FFFF);
                // Index 10 (0x53) - WOW64 FS/TEB (Ring 3, byte granularity). The base is filled in
                // per-thread by emulator_thread::refresh_execution_context.
                emu.write_memory<uint64_t>(gdt_base + (10 * sizeof(uint64_t)), 0x0040F3000000FFFF);

                emu.get_cpu(i).load_gdt(gdt_base, GDT_LIMIT);
            }

            // Initial selectors for the primary thread on the primary vCPU (per-thread bases applied later).
            emu.reg<uint16_t>(x86_register::ss, 0x2B);
            emu.reg<uint16_t>(x86_register::ds, 0x2B);
            emu.reg<uint16_t>(x86_register::es, 0x2B);
            emu.reg<uint16_t>(x86_register::gs, 0x2B);
            emu.reg<uint16_t>(x86_register::cs, 0x33);
            emu.reg<uint16_t>(x86_register::fs, 0x53);
            return base;
        }

        std::u16string expand_environment_string(const std::u16string& input,
                                                 const utils::unordered_insensitive_u16string_map<std::u16string>& env_map)
        {
            std::u16string result;
            result.reserve(input.length());
            size_t pos = 0;

            while (pos < input.length())
            {
                size_t start = input.find(u'%', pos);
                if (start == std::u16string::npos)
                {
                    result.append(input.substr(pos));
                    break;
                }

                result.append(input.substr(pos, start - pos));

                size_t end = input.find(u'%', start + 1);
                if (end == std::u16string::npos)
                {
                    result.append(input.substr(start));
                    break;
                }

                std::u16string var_name = input.substr(start + 1, end - start - 1);

                if (var_name.empty())
                {
                    result.append(u"%%");
                }
                else
                {
                    auto it = env_map.find(var_name);
                    result.append(it != env_map.end() ? it->second : input.substr(start, end - start + 1));
                }

                pos = end + 1;
            }
            return result;
        }

        utils::unordered_insensitive_u16string_map<std::u16string> get_environment_variables(registry_manager& registry,
                                                                                             const windows_version_manager& version,
                                                                                             const application_settings& app_settings)
        {
            utils::unordered_insensitive_u16string_map<std::u16string> env_map;
            std::unordered_set<std::u16string_view> keys_to_expand;

            const auto env_key = registry.get_key({R"(\Registry\Machine\System\CurrentControlSet\Control\Session Manager\Environment)"});
            if (env_key)
            {
                for (size_t i = 0; const auto value_opt = registry.get_value(*env_key, i); i++)
                {
                    const auto& value = *value_opt;
                    const auto decoded = registry_utils::decode_registry_string(value);
                    if (!decoded)
                    {
                        continue;
                    }

                    const auto [it, inserted] = env_map.emplace(u8_to_u16(value.name), *decoded);
                    if (inserted && value.type == REG_EXPAND_SZ)
                    {
                        keys_to_expand.insert(it->first);
                    }
                }
            }

            env_map[u"EMULATOR"] = u"1";

            const auto* env = getenv("EMULATOR_ICICLE");
            if (env && (env == "1"sv || env == "true"sv))
            {
                env_map[u"EMULATOR_ICICLE"] = u"1";
            }

            const auto system_root = version.get_system_root().u16string();

            std::u16string system_drive = u"C:";
            if (system_root.size() >= 2 && system_root[1] == u':')
            {
                system_drive = system_root.substr(0, 2);
            }

            auto system_temp = system_root;
            if (!system_temp.empty() && system_temp.back() != u'\\')
            {
                system_temp.push_back(u'\\');
            }
            system_temp += u"SystemTemp";

            const auto user_profile = registry_utils::get_user_profile_path(registry);
            env_map[u"COMPUTERNAME"] = registry_utils::get_account_domain(registry);
            env_map[u"USERNAME"] = registry_utils::get_user_name(registry);
            env_map[u"SystemDrive"] = system_drive;
            env_map[u"SystemRoot"] = system_root;
            env_map[u"SystemTemp"] = system_temp;
            env_map[u"TMP"] = user_profile + u"\\AppData\\Local\\Temp";
            env_map[u"TEMP"] = user_profile + u"\\AppData\\Local\\Temp";
            env_map[u"USERPROFILE"] = user_profile;

            const auto profile_on_drive = user_profile.size() >= 2 && user_profile[1] == u':';
            const auto home_drive = profile_on_drive ? user_profile.substr(0, 2) : system_drive;
            const auto home_path = profile_on_drive ? user_profile.substr(2) : user_profile;
            const auto program_files = system_drive + u"\\Program Files";
            const auto program_files_x86 = program_files + u" (x86)";
            const auto program_data = system_drive + u"\\ProgramData";
            env_map.try_emplace(u"APPDATA", user_profile + u"\\AppData\\Roaming");
            env_map.try_emplace(u"LOCALAPPDATA", user_profile + u"\\AppData\\Local");
            env_map.try_emplace(u"HOMEDRIVE", home_drive);
            env_map.try_emplace(u"HOMEPATH", home_path);
            env_map.try_emplace(u"ProgramData", program_data);
            env_map.try_emplace(u"ALLUSERSPROFILE", program_data);
            env_map.try_emplace(u"PUBLIC", system_drive + u"\\Users\\Public");
            env_map.try_emplace(u"ProgramFiles", program_files);
            env_map.try_emplace(u"ProgramFiles(x86)", program_files_x86);
            env_map.try_emplace(u"ProgramW6432", program_files);
            env_map.try_emplace(u"CommonProgramFiles", program_files + u"\\Common Files");
            env_map.try_emplace(u"CommonProgramFiles(x86)", program_files_x86 + u"\\Common Files");
            env_map.try_emplace(u"CommonProgramW6432", program_files + u"\\Common Files");
            env_map.try_emplace(u"USERDOMAIN", env_map[u"COMPUTERNAME"]);

            for (const auto& [key, value] : app_settings.environment)
            {
                env_map[key] = value;
            }

            for (const auto& key : keys_to_expand)
            {
                auto it = env_map.find(key);
                if (it != env_map.end())
                {
                    std::u16string expanded = expand_environment_string(it->second, env_map);
                    if (expanded != it->second)
                    {
                        it->second = expanded;
                    }
                }
            }

            return env_map;
        }

        // RtlpWaitOnCriticalSection waits PEB->CriticalSectionTimeout; zero times out immediately instead of blocking. Windows seeds it
        // from MmCritsectTimeout (30 days).
        constexpr auto critical_section_timeout = static_cast<uint64_t>(-25920000000000LL);
    }

    std::function<std::u16string(std::u16string_view)> windows_emulator::environment_string_expander()
    {
        return [environment = get_environment_variables(this->registry, this->version, this->application_settings_)](
                   const std::u16string_view text) { return expand_environment_string(std::u16string{text}, environment); };
    }

    void process_context::setup(windows_emulator& win_emu, const application_settings& app_settings, const mapped_module& executable,
                                const mapped_module& ntdll, const apiset::container& apiset_container, const mapped_module* ntdll32)
    {
        this->process_id = app_settings.process_id;
        this->initial_thread_id = app_settings.thread_id;
        this->processes.get(GUEST_PROCESS_HANDLE)->id = this->process_id;

        const auto initial_mode = win_emu.max_display_mode().value_or(default_display_mode);
        this->display_width = initial_mode.width;
        this->display_height = initial_mode.height;
        this->registry_display_width = initial_mode.width;
        this->registry_display_height = initial_mode.height;

        auto& emu = win_emu.emu();
        const auto& version = win_emu.version;
        const auto& fake_env = win_emu.fake_env;

        initialize_process_code_pages(win_emu);

        io_device_container console{u"Console", win_emu, {}};
        this->console_handle = this->devices.store(std::move(console));

        this->sid = get_sid(win_emu.registry);

        if (this->native_architecture == windows_guest_architecture::x86_64)
        {
            this->gdt_base = setup_gdt(win_emu.x64_emu(), win_emu.memory);
        }

        this->kusd.setup(version, fake_env, win_emu.native_timestamp_counter_frequency(), win_emu.intercepts_timestamp_counter());

        if (auto* arm64 = dynamic_cast<arm64_cpu*>(&emu.get_guest_cpu(0)))
        {
            const auto isar0 = arm64->reg(arm64_register::id_aa64isar0_el1);
            const auto isar1 = arm64->reg(arm64_register::id_aa64isar1_el1);
            this->kusd.access([&](KUSER_SHARED_DATA64& kusd) { apply_arm64_processor(kusd, isar0, isar1); });
        }

        this->base_allocator = create_allocator(win_emu.memory, PEB_SEGMENT_SIZE, this->is_wow64_process);
        auto& allocator = this->base_allocator;

        this->peb64 = allocator.reserve_page_aligned<PEB64>();

        /* Values of the following fields must be
         * allocated relative to the process_params themselves
         * and included in the length:
         *
         * CurrentDirectory
         * DllPath
         * ImagePathName
         * CommandLine
         * WindowTitle
         * DesktopInfo
         * ShellInfo
         * RuntimeData
         * RedirectionDllName
         */

        this->process_params64 = allocator.reserve<RTL_USER_PROCESS_PARAMETERS64>();
        // Clone the API set for PEB64 and PEB32
        uint64_t apiset_map_address_32 = 0;
        [[maybe_unused]] const auto apiset_map_address = apiset::clone(emu, allocator, apiset_container).value();
        if (this->is_wow64_process)
        {
            apiset_map_address_32 = apiset::clone(emu, allocator, apiset_container).value();
        }

        this->process_params64.access([&](RTL_USER_PROCESS_PARAMETERS64& proc_params) {
            proc_params.Flags = 0x6001; //| 0x80000000; // Prevent CsrClientConnectToServer

            proc_params.ConsoleHandle = CONSOLE_HANDLE.h;
            proc_params.StandardOutput = STDOUT_HANDLE.h;
            proc_params.StandardInput = STDIN_HANDLE.h;
            proc_params.StandardError = proc_params.StandardOutput;

            proc_params.Environment = allocator.copy_string(u"=::=::\\");

            const auto env_map = get_environment_variables(win_emu.registry, version, app_settings);
            for (const auto& [name, value] : env_map)
            {
                std::u16string entry;
                entry += name;
                entry += u"=";
                entry += value;
                allocator.copy_string(entry);
            }

            allocator.copy_string(u"");

            const auto application_str = app_settings.application.u16string();

            const auto& argument0 = app_settings.argument0.empty() ? application_str : app_settings.argument0;
            auto command_line = app_settings.command_line.value_or(std::u16string{});
            if (!app_settings.command_line)
            {
                append_command_line_argument(command_line, argument0);
                for (const auto& arg : app_settings.arguments)
                {
                    command_line.push_back(u' ');
                    append_command_line_argument(command_line, arg);
                }
            }

            allocator.make_unicode_string(proc_params.CommandLine, command_line);
            allocator.make_unicode_string(proc_params.CurrentDirectory.DosPath, app_settings.working_directory.u16string() + u"\\", 1024);
            allocator.make_unicode_string(proc_params.ImagePathName, application_str);

            const auto total_length = allocator.get_next_address() - this->process_params64.value();

            proc_params.Length = static_cast<uint32_t>(std::max(static_cast<uint64_t>(sizeof(proc_params)), total_length));
            proc_params.MaximumLength = proc_params.Length;
        });

        const auto ansi_code_page_data = map_nls_data(win_emu, this->ansi_code_page.data());
        const auto oem_code_page_data = this->oem_code_page->id() == this->ansi_code_page.id()
                                            ? ansi_code_page_data
                                            : map_nls_data(win_emu, this->oem_code_page->data());
        if (ansi_code_page_data == 0 || oem_code_page_data == 0)
        {
            throw std::runtime_error("Cannot map ANSI/OEM NLS data");
        }

        this->peb64.access([&](PEB64& p) {
            p.BeingDebugged = 0;
            p.ImageBaseAddress = executable.image_base;
            p.ProcessParameters = this->process_params64.value();
            p.ApiSetMap = apiset::clone(emu, allocator, apiset_container).value();

            p.ProcessHeap = 0;
            p.ProcessHeaps = 0;
            p.HeapSegmentReserve = executable.size_of_heap_reserve;
            p.HeapSegmentCommit = executable.size_of_heap_commit;
            p.HeapDeCommitTotalFreeThreshold = 0x0000000000010000;
            p.HeapDeCommitFreeBlockThreshold = 0x0000000000001000;
            p.NumberOfHeaps = 0x00000000;
            p.MaximumNumberOfHeaps = 0x00000010;
            p.NumberOfProcessors = fake_env.number_of_processors;
            p.CriticalSectionTimeout.QuadPart = critical_section_timeout;
            p.ImageSubsystemMajorVersion = 6;

            p.SessionId = token_session_id;
            p.OSPlatformId = 2;
            p.OSMajorVersion = version.get_major_version();
            p.OSMinorVersion = version.get_minor_version();
            p.OSBuildNumber = static_cast<USHORT>(version.get_windows_build_number());

            p.AnsiCodePageData = ansi_code_page_data;
            p.OemCodePageData = oem_code_page_data;
            p.UnicodeCaseTableData = allocator.reserve<NLSTABLEINFO>().value();

            // ntdll only requests the l_intl.nls case tables (NtGetNlsSectionPtr type 14) when this is non-zero.
            p.UseCaseMapping = 1;
        });

        if (this->is_wow64_process)
        {
            this->peb32 = allocator.reserve_page_aligned<PEB32>();

            // Initialize RTL_USER_PROCESS_PARAMETERS32 structure
            this->process_params32 = allocator.reserve<RTL_USER_PROCESS_PARAMETERS32>();

            this->process_params32->access([&](RTL_USER_PROCESS_PARAMETERS32& params32) {
                params32.Flags = RTL_USER_PROCESS_PARAMETERS_IMAGE_KEY_MISSING | RTL_USER_PROCESS_PARAMETERS_APP_MANIFEST_PRESENT |
                                 RTL_USER_PROCESS_PARAMETERS_NORMALIZED;

                params32.ConsoleHandle = static_cast<uint32_t>(CONSOLE_HANDLE.h);
                params32.StandardOutput = static_cast<uint32_t>(STDOUT_HANDLE.h);
                params32.StandardInput = static_cast<uint32_t>(STDIN_HANDLE.h);
                params32.StandardError = params32.StandardOutput;

                this->process_params64.access([&](const RTL_USER_PROCESS_PARAMETERS64& params64) {
                    // Copy strings from params64
                    allocator.make_unicode_string(params32.ImagePathName, read_unicode_string(emu, params64.ImagePathName));
                    allocator.make_unicode_string(params32.CommandLine, read_unicode_string(emu, params64.CommandLine));
                    allocator.make_unicode_string(params32.DllPath, read_unicode_string(emu, params64.DllPath));
                    allocator.make_unicode_string(params32.CurrentDirectory.DosPath,
                                                  read_unicode_string(emu, params64.CurrentDirectory.DosPath), 1024);
                    allocator.make_unicode_string(params32.WindowTitle, read_unicode_string(emu, params64.WindowTitle));
                    allocator.make_unicode_string(params32.DesktopInfo, read_unicode_string(emu, params64.DesktopInfo));
                    allocator.make_unicode_string(params32.ShellInfo, read_unicode_string(emu, params64.ShellInfo));
                    allocator.make_unicode_string(params32.RuntimeData, read_unicode_string(emu, params64.RuntimeData));
                    allocator.make_unicode_string(params32.RedirectionDllName, read_unicode_string(emu, params64.RedirectionDllName));

                    // Copy other fields
                    params32.CurrentDirectory.Handle = static_cast<uint32_t>(params64.CurrentDirectory.Handle);
                    params32.ShowWindowFlags = params64.ShowWindowFlags;
                    params32.ConsoleHandle = static_cast<uint32_t>(params64.ConsoleHandle);
                    params32.ConsoleFlags = params64.ConsoleFlags;
                    params32.StandardInput = static_cast<uint32_t>(params64.StandardInput);
                    params32.StandardOutput = static_cast<uint32_t>(params64.StandardOutput);
                    params32.StandardError = static_cast<uint32_t>(params64.StandardError);
                    params32.StartingX = params64.StartingX;
                    params32.StartingY = params64.StartingY;
                    params32.CountX = params64.CountX;
                    params32.CountY = params64.CountY;
                    params32.CountCharsX = params64.CountCharsX;
                    params32.CountCharsY = params64.CountCharsY;
                    params32.FillAttribute = params64.FillAttribute;
                    params32.WindowFlags = params64.WindowFlags;
                    params32.DebugFlags = params64.DebugFlags;
                    params32.ProcessGroupId = params64.ProcessGroupId;
                    params32.LoaderThreads = params64.LoaderThreads;

                    // Environment - copy the pointer value (both processes share the same environment)
                    params32.Environment = static_cast<uint32_t>(params64.Environment);
                    params32.EnvironmentSize = static_cast<uint32_t>(params64.EnvironmentSize);
                    params32.EnvironmentVersion = static_cast<uint32_t>(params64.EnvironmentVersion);

                    const auto total_length = allocator.get_next_address() - this->process_params32->value();

                    params32.Length = static_cast<uint32_t>(std::max(static_cast<uint64_t>(sizeof(params32)), total_length));
                    params32.MaximumLength = params32.Length;
                });
            });

            // Update PEB32 to point to the ProcessParameters32
            this->peb32->access([&](PEB32& p32) {
                p32.BeingDebugged = 0;
                p32.ImageBaseAddress = static_cast<uint32_t>(executable.image_base);
                p32.ProcessParameters = static_cast<uint32_t>(this->process_params32->value());

                // Use the dedicated 32-bit ApiSetMap for PEB32
                p32.ApiSetMap = static_cast<uint32_t>(apiset_map_address_32);

                // Copy similar settings from PEB64
                p32.ProcessHeap = 0;
                p32.ProcessHeaps = 0;
                p32.HeapSegmentReserve = static_cast<uint32_t>(executable.size_of_heap_reserve);
                p32.HeapSegmentCommit = static_cast<uint32_t>(executable.size_of_heap_commit);
                p32.HeapDeCommitTotalFreeThreshold = 0x00010000;
                p32.HeapDeCommitFreeBlockThreshold = 0x00001000;
                p32.NumberOfHeaps = 0;
                p32.MaximumNumberOfHeaps = 0x10;
                p32.NumberOfProcessors = fake_env.number_of_processors;
                p32.CriticalSectionTimeout.QuadPart = critical_section_timeout;
                p32.ImageSubsystemMajorVersion = 6;

                p32.SessionId = token_session_id;
                p32.OSPlatformId = 2;
                p32.OSMajorVersion = version.get_major_version();
                p32.OSMinorVersion = version.get_minor_version();
                p32.OSBuildNumber = static_cast<USHORT>(version.get_windows_build_number());

                p32.AnsiCodePageData = static_cast<uint32_t>(ansi_code_page_data);
                p32.OemCodePageData = static_cast<uint32_t>(oem_code_page_data);

                // Initialize NLS tables for 32-bit processes
                // These need to be in 32-bit addressable space
                p32.UnicodeCaseTableData = static_cast<uint32_t>(allocator.reserve<NLSTABLEINFO>().value());
                p32.UseCaseMapping = 1;

                // TODO: Initialize other PEB32 fields as needed
            });

            if (ntdll32 != nullptr)
            {
                this->rtl_user_thread_start32 = ntdll32->find_export("RtlUserThreadStart");
            }
        }

        const auto preferred_language =
            registry_utils::read_registry_string(win_emu.registry, R"(\Registry\User\Control Panel\International)", "LocaleName")
                .value_or(u"");
        const auto write_activation_context = [&](const std::vector<std::byte>& activation_context) {
            const auto address = allocator.reserve(activation_context.size(), alignof(uint32_t));
            emu.write_memory(address, activation_context.data(), activation_context.size());
            return address;
        };

        const auto system_default_activation_context = sxs::obtain_system_default_activation_context(
            win_emu.emulation_root, this->peb32 ? sxs::system_default_architecture::x86 : sxs::system_default_architecture::amd64);
        if (!system_default_activation_context.empty())
        {
            const auto system_default_address = write_activation_context(system_default_activation_context);
            this->peb64.access([&](PEB64& peb) { peb.SystemDefaultActivationContextData = system_default_address; });
        }

        const auto activation_context = sxs::build_process_activation_context(
            win_emu.file_sys, executable, windows_path(version.get_system_root()), u16_to_u8(preferred_language));
        if (!activation_context.empty())
        {
            const auto activation_context_address = write_activation_context(activation_context);
            this->peb64.access([&](PEB64& peb) { peb.ActivationContextData = activation_context_address; });
            if (this->peb32)
            {
                this->peb32->access([&](PEB32& peb) { peb.ActivationContextData = static_cast<uint32_t>(activation_context_address); });
            }
        }

        this->apiset = apiset::get_namespace_table(reinterpret_cast<const API_SET_NAMESPACE*>(apiset_container.data.data()));
        const auto& system_root = version.get_system_root();
        this->build_knowndlls_section_table<uint64_t>(win_emu.registry, win_emu.file_sys, apiset, system_root, false);
        this->build_knowndlls_section_table<uint32_t>(win_emu.registry, win_emu.file_sys, apiset, system_root, true);

        this->ntdll_image_base = ntdll.image_base;
        this->ldr_initialize_thunk = ntdll.find_export("LdrInitializeThunk");
        this->rtl_user_thread_start = ntdll.find_export("RtlUserThreadStart");
        this->ki_user_apc_dispatcher = ntdll.find_export("KiUserApcDispatcher");
        this->ki_user_exception_dispatcher = ntdll.find_export("KiUserExceptionDispatcher");
        this->ki_user_callback_dispatcher = ntdll.find_export("KiUserCallbackDispatcher");
        this->instrumentation_callback = 0;
        this->zw_callback_return = ntdll.find_export("ZwCallbackReturn");
        this->gdi_default_dc_handle = 0;
        this->gdi_memory_dc_default_bitmap_handle = 0;
        this->gdi_objects_peak = 0;
        this->user_objects_peak = 0;
        this->gdi_dc_states.clear();
        this->gdi_dc_save_states.clear();
        this->gdi_bitmap_surfaces.clear();
        this->gdi_fonts.clear();
        this->gdi_font_resources.clear();
        this->gdi_regions.clear();
        this->gdi_palettes.clear();
        this->gdi_window_surfaces.clear();
        this->dxgk = {};
        this->etw_notification_event.reset();

        const auto gdi_shared_table = this->base_allocator.reserve<GDI_SHARED_MEMORY64>();
        gdi_shared_table.access([](GDI_SHARED_MEMORY64& table) { memset(&table, 0, sizeof(table)); });

        this->peb64.access([&](PEB64& peb64) {
            peb64.GdiSharedHandleTable = gdi_shared_table.value();
            peb64.GdiDCAttributeList = 0;
        });

        if (this->peb32)
        {
            uint32_t gdi_shared_table32 = 0;
            if (gdi_shared_table.value() <= std::numeric_limits<uint32_t>::max())
            {
                gdi_shared_table32 = static_cast<uint32_t>(gdi_shared_table.value());
            }

            this->peb32->access([&](PEB32& peb32) {
                peb32.GdiSharedHandleTable = gdi_shared_table32;
                peb32.GdiDCAttributeList = 0;
            });
        }

        this->default_register_set = emu.get_guest_cpu(0).save_registers();

        this->user_handles.setup(is_wow64_process);
        initialize_user_code_page_tables(win_emu);

        this->accessibility.load(user_profile{win_emu.registry}, this->key_state);
        this->user_handles.get_server_info().access([&](USER_SERVERINFO& server_info) { this->accessibility.publish(server_info); });

        auto [mh, monitor_obj] = this->user_handles.allocate_object<USER_MONITOR>(handle_types::monitor);
        this->default_monitor_handle = mh;
        monitor_obj.access([&](USER_MONITOR& monitor) {
            monitor.hmon = mh.bits;
            if (version.is_build_before(26040))
            {
                monitor.b20.monitorDpi = 96;
                monitor.b20.nativeDpi = monitor.b20.monitorDpi;
                monitor.b20.cachedDpi = monitor.b20.monitorDpi;
            }
            else
            {
                monitor.b26.monitorDpi = 96;
                monitor.b26.nativeDpi = monitor.b26.monitorDpi;
            }
        });

        auto [wh, desktop_win] = this->windows.create(win_emu.memory);
        this->default_desktop_window_handle = wh;
        desktop_win.handle = wh.bits;
        desktop_win.class_name = u"#32769";
        desktop_win.style = WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
        desktop_win.width = static_cast<int32_t>(this->display_width);
        desktop_win.height = static_cast<int32_t>(this->display_height);
        const auto desktop_class = allocate_user_class(win_emu.memory, desktop_win.class_name);
        desktop_win.guest.access([&](USER_WINDOW& window) {
            window.hWnd = wh.bits;
            window.ptrBase = desktop_win.guest.value();
            window.pcls = desktop_class;
            window.dwStyle = desktop_win.style;
            window.rcWindow = {.left = 0, .top = 0, .right = desktop_win.width, .bottom = desktop_win.height};
            window.rcClient = window.rcWindow;
            window.fnid = 0x29D;   // FNID_DESKTOP
            window.windowBand = 1; // ZBID_DESKTOP
            window.dpi = USER_DEFAULT_WINDOW_DPI;
            window.dpiContext = USER_DEFAULT_DPI_CONTEXT;
            window.processId = this->process_id;
        });

        // Seed the shared foreground window with the desktop so the guest's client-side GetForegroundWindow
        // never returns null before an app window activates (UI activation events later refine it).
        this->user_handles.get_server_info().access([&](USER_SERVERINFO& server_info) {
            server_info.foregroundWindow = this->default_desktop_window_handle.bits; //
        });

        const auto create_shell_window = [&](const std::u16string_view class_name, const std::u16string_view title, const int32_t x,
                                             const int32_t y, const int32_t width, const int32_t height) {
            auto [handle, shell_win] = this->windows.create(win_emu.memory);
            shell_win.handle = handle.bits;
            shell_win.parent_handle = this->default_desktop_window_handle.bits;
            shell_win.class_name = class_name;
            shell_win.name = title;
            shell_win.style = WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
            shell_win.x = x;
            shell_win.y = y;
            shell_win.width = width;
            shell_win.height = height;
            shell_win.host_surface_window = false;
            const auto shell_class = allocate_user_class(win_emu.memory, class_name);
            shell_win.guest.access([&](USER_WINDOW& window) {
                window.hWnd = handle.bits;
                window.ptrBase = shell_win.guest.value();
                window.pcls = shell_class;
                window.spwndParent = desktop_win.guest.value();
                window.dwStyle = shell_win.style;
                window.rcWindow = {.left = x, .top = y, .right = x + width, .bottom = y + height};
                window.rcClient = window.rcWindow;
                window.windowBand = 1; // ZBID_DESKTOP
                window.dpi = USER_DEFAULT_WINDOW_DPI;
                window.dpiContext = USER_DEFAULT_DPI_CONTEXT;
                window.processId = this->process_id;
            });
            return handle;
        };

        create_shell_window(u"Progman", u"Program Manager", 0, 0, desktop_win.width, desktop_win.height);
        create_shell_window(u"Shell_TrayWnd", u"", 0, desktop_win.height - 40, desktop_win.width, 40);

        const auto user_display_info = this->user_handles.get_display_info();
        user_display_info.access([&](USER_DISPINFO& display_info) {
            display_info.dwMonitorCount = 1;
            display_info.pPrimaryMonitor = monitor_obj.value();
        });

        this->cursor_x = static_cast<int32_t>(this->display_width / 2);
        this->cursor_y = static_cast<int32_t>(this->display_height / 2);
        this->set_display_mode(win_emu, this->display_width, this->display_height);
    }

    void process_context::set_display_mode(windows_emulator& win_emu, const uint32_t width, const uint32_t height)
    {
        this->display_width = width;
        this->display_height = height;

        const RECT screen{.left = 0, .top = 0, .right = static_cast<LONG>(width), .bottom = static_cast<LONG>(height)};

        this->user_handles.get_server_info().access([&](USER_SERVERINFO& server_info) {
            constexpr size_t sm_cxscreen = 0;
            constexpr size_t sm_cyscreen = 1;
            constexpr size_t sm_cxvirtualscreen = 78;
            constexpr size_t sm_cyvirtualscreen = 79;
            server_info.systemMetrics[sm_cxscreen] = static_cast<int32_t>(width);
            server_info.systemMetrics[sm_cyscreen] = static_cast<int32_t>(height);
            server_info.systemMetrics[sm_cxvirtualscreen] = static_cast<int32_t>(width);
            server_info.systemMetrics[sm_cyvirtualscreen] = static_cast<int32_t>(height);
        });

        const auto display_info = this->user_handles.get_display_info();
        display_info.access([&](USER_DISPINFO& info) { info.rcScreen = screen; });

        const emulator_object<USER_MONITOR> monitor(win_emu.memory, display_info.read().pPrimaryMonitor);
        monitor.access([&](USER_MONITOR& info) {
            info.rcMonitor = screen;
            info.rcWork = screen;
            if (win_emu.version.is_build_before(26040))
            {
                info.b20.rcMonitorDpiAware = screen;
            }
        });

        if (auto* desktop = this->windows.get(this->default_desktop_window_handle))
        {
            desktop->width = static_cast<int32_t>(width);
            desktop->height = static_cast<int32_t>(height);
            desktop->guest.access([&](USER_WINDOW& window) {
                window.rcWindow = screen;
                window.rcClient = screen;
            });
        }

        this->cursor_x = std::clamp(this->cursor_x, 0, static_cast<int32_t>(width) - 1);
        this->cursor_y = std::clamp(this->cursor_y, 0, static_cast<int32_t>(height) - 1);
        if (this->cursor_clip)
        {
            auto& clip = *this->cursor_clip;
            clip.left = std::clamp(clip.left, screen.left, screen.right);
            clip.right = std::clamp(clip.right, screen.left, screen.right);
            clip.top = std::clamp(clip.top, screen.top, screen.bottom);
            clip.bottom = std::clamp(clip.bottom, screen.top, screen.bottom);
            if (clip.left >= clip.right || clip.top >= clip.bottom)
            {
                this->cursor_clip.reset();
            }
        }
    }

    emulator_pointer process_context::allocate_user_class(memory_manager& memory, const std::u16string_view class_name,
                                                          const uint32_t class_extra) const
    {
        // The zeroed extra bytes start at user_class_extra_offset, inside USER_CLASS's padding for small ones; the ANSI name
        // comes after both.
        const auto ansi_class_name = this->ansi_code_page.encode(class_name);
        const auto name_offset = std::max<uint64_t>(sizeof(USER_CLASS), user_class_extra_offset + class_extra);
        const auto cls_size = static_cast<size_t>(page_align_up(name_offset + ansi_class_name.size() + 1));
        const auto start = this->is_wow64_process ? DEFAULT_ALLOCATION_ADDRESS_32BIT : 0;
        const auto highest_address = this->is_wow64_process ? uint64_t{0xFFFFFFFF} : MAX_ALLOCATION_ADDRESS;
        const auto cls_ptr = memory.allocate_memory(cls_size, memory_permission::read, false, start, memory_region_kind::private_allocation,
                                                    highest_address);
        if (!cls_ptr)
        {
            return 0;
        }

        const auto ansi_class_name_ptr = cls_ptr + name_offset;

        memory.write_memory(ansi_class_name_ptr, ansi_class_name.c_str(), ansi_class_name.size() + 1);

        const emulator_object<USER_CLASS> cls{memory, cls_ptr};
        cls.access([&](USER_CLASS& value) { value.lpszAnsiClassName = ansi_class_name_ptr; });

        return cls_ptr;
    }

    void process_context::set_mouse_capture(const hwnd window)
    {
        if (window != this->mouse_capture_window)
        {
            this->moving_window.reset();
        }
        this->mouse_capture_window = window;
        this->user_handles.get_server_info().access([&](USER_SERVERINFO& server_info) { server_info.captureCount = window != 0 ? 1 : 0; });
    }

    void process_context::key_state_changed() const
    {
        this->user_handles.get_server_info().access([](USER_SERVERINFO& server_info) { ++server_info.keyStateGeneration; });
    }

    void process_context::release_mouse_capture(const hwnd window)
    {
        if (this->mouse_capture_window == window)
        {
            this->set_mouse_capture(0);
        }
    }

    std::vector<process_context::working_device>& process_context::working_devices()
    {
        if (this->working_device_list_generation != this->devices.generation() || this->working_device_list_size != this->devices.size())
        {
            this->working_device_list.clear();
            for (auto& [index, device] : this->devices)
            {
                if (device.does_work())
                {
                    this->working_device_list.push_back({
                        .reference = {.type = handle_types::device, .index = index},
                        .object = &device,
                        .generation = this->devices.generation(),
                    });
                }
            }

            this->working_device_list_generation = this->devices.generation();
            this->working_device_list_size = this->devices.size();
        }

        return this->working_device_list;
    }

    void process_context::release_update_lock(const hwnd window)
    {
        if (this->update_locked_window == window)
        {
            this->update_locked_window = 0;
            this->update_lock_thread_id = 0;
        }
    }

    void process_context::release_update_lock_of_thread(const uint32_t locking_thread_id)
    {
        if (this->update_locked_window != 0 && this->update_lock_thread_id == locking_thread_id)
        {
            this->release_update_lock(this->update_locked_window);
        }
    }

    void process_context::terminate_job_processes(windows_emulator& win_emu, const job_object& job)
    {
        constexpr uint32_t kill_on_job_close = 0x2000;
#ifdef _WIN32
        static_assert(kill_on_job_close == JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
#endif
        if ((job.limit_flags() & kill_on_job_close) == 0 || !win_emu.processes())
        {
            return;
        }

        for (const auto& member : job.processes)
        {
            (void)win_emu.processes()->terminate_process(managed_process{.value = member.process}, 0);
        }
    }

    void process_context::post_job_notification(job_object& job, const uint32_t message, const uint32_t member_process_id)
    {
        auto* port = this->get_object_as<io_completion>(job.completion_port);
        if (!port)
        {
            return;
        }

        io_completion_message notification{};
        notification.key_context = job.completion_key;
        notification.apc_context = member_process_id;
        notification.io_status_block.Information = message;
        port->enqueue(notification);
    }

    // Asking the process manager for a member's exit costs a host call, so only the jobs posting to a port that a thread
    // waits on are checked.
    void process_context::post_exited_job_processes(windows_emulator& win_emu, const object_reference& io_completion)
    {
        constexpr uint32_t job_object_msg_active_process_zero = 4;
        constexpr uint32_t job_object_msg_exit_process = 7;
        constexpr uint32_t job_object_msg_abnormal_exit_process = 8;

        auto* manager = win_emu.processes();
        if (!manager)
        {
            return;
        }

        for (auto& job : this->jobs | std::views::values)
        {
            if (job.processes.empty() || job.completion_port != io_completion)
            {
                continue;
            }

            for (auto& member : job.processes)
            {
                if (member.exit_reported)
                {
                    continue;
                }

                const auto exit = manager->exit_status(managed_process{.value = member.process});
                if (!exit || !exit.status)
                {
                    continue;
                }

                member.exit_reported = true;
                const auto abnormal = exit.status->kind == process_exit_kind::runtime_failure;
                this->post_job_notification(job, abnormal ? job_object_msg_abnormal_exit_process : job_object_msg_exit_process,
                                            member.process_id);
            }

            if (!job.active_process_zero_reported &&
                std::ranges::all_of(job.processes, [](const job_object::member& member) { return member.exit_reported; }))
            {
                job.active_process_zero_reported = true;
                this->post_job_notification(job, job_object_msg_active_process_zero, 0);
            }
        }
    }

    void process_context::terminate_kill_on_close_jobs(windows_emulator& win_emu) const
    {
        for (const auto& job : this->jobs | std::views::values)
        {
            terminate_job_processes(win_emu, job);
        }
    }

    void process_context::abandon_shared_mutants()
    {
        for (auto& entry : this->mutants | std::views::values)
        {
            if (entry.shared)
            {
                entry.abandon_if_owned_by_process(this->process_id);
            }
        }
    }

    void process_context::mark_exited(windows_emulator& win_emu, const NTSTATUS status)
    {
        this->exit_status = status;
        // Closing a kill-on-close job's last handle terminates its processes however their owner exits, so every exit
        // route reaches the teardown here.
        this->terminate_kill_on_close_jobs(win_emu);
        this->abandon_shared_mutants();
    }

    ACCESS_MASK process_context::section_access(const handle section_handle) const
    {
        const auto* section_entry = this->sections.get(section_handle);
        if (!section_entry)
        {
            return 0;
        }

        return this->sections.granted_access_of(section_handle).value_or(section_entry->granted_access);
    }

    uint64_t process_context::section_view_storage(section& section_entry, const bool can_alias_host_memory, const bool shareable)
    {
        if (section_entry.view_storage_id != 0)
        {
            return section_entry.view_storage_id;
        }

        const auto size = static_cast<size_t>(page_align_up(section_entry.maximum_size));
        if (!section_entry.file_name.empty() || size == 0 || section_entry.backing_address != 0 ||
            section_entry.allocation_attributes == SEC_RESERVE || !can_alias_host_memory)
        {
            return 0;
        }

        section_entry.view_storage_id = this->section_views.create_storage(size, shareable);
        return section_entry.view_storage_id;
    }

    std::optional<process_shared_object> process_context::share_section(const handle section_handle, const bool can_alias_host_memory)
    {
        auto* section_entry = this->sections.get(section_handle);
        if (!section_entry)
        {
            return std::nullopt;
        }

        const auto storage = this->section_view_storage(*section_entry, can_alias_host_memory, true);
        const auto* memory = storage ? this->section_views.storage_memory(storage) : nullptr;
        if (!memory || memory->name().empty())
        {
            return std::nullopt;
        }

        const auto section_attributes = this->sections.attributes_of(section_handle);
        return process_shared_object{
            .kind = process_shared_object_kind::section,
            .guest_handle = section_handle.bits,
            .memory = memory->name(),
            .size = memory->size(),
            .protection = section_entry->section_page_protection,
            .attributes = section_entry->allocation_attributes,
            .access = this->section_access(section_handle),
            .inherit = section_attributes.inherit,
            .protect_from_close = section_attributes.protect_from_close,
        };
    }

    std::optional<process_shared_object> process_context::share_object(const handle object_handle, const bool can_alias_host_memory)
    {
        switch (object_handle.value.type)
        {
        case handle_types::section:
            return this->share_section(object_handle, can_alias_host_memory);
        case handle_types::event: {
            auto* entry = this->events.get(object_handle);
            if (!entry || entry->share().empty())
            {
                return std::nullopt;
            }

            entry->waiters.clear();

            const auto attributes = this->events.attributes_of(object_handle);
            return process_shared_object{
                .kind = process_shared_object_kind::event,
                .guest_handle = object_handle.bits,
                .memory = entry->shared->name(),
                .event_type = static_cast<uint32_t>(entry->type),
                .inherit = attributes.inherit,
                .protect_from_close = attributes.protect_from_close,
            };
        }
        case handle_types::mutant: {
            auto* entry = this->mutants.get(object_handle);
            if (!entry || entry->share().empty())
            {
                return std::nullopt;
            }

            entry->waiters.clear();

            const auto attributes = this->mutants.attributes_of(object_handle);
            return process_shared_object{
                .kind = process_shared_object_kind::mutant,
                .guest_handle = object_handle.bits,
                .memory = entry->shared->name(),
                .inherit = attributes.inherit,
                .protect_from_close = attributes.protect_from_close,
            };
        }
        default:
            return std::nullopt;
        }
    }

    std::optional<handle> process_context::install_shared_object(const process_shared_object& shared, const std::optional<handle> at)
    {
        const auto store = [&](auto& objects, auto object) -> std::optional<handle> {
            object.inherit = shared.inherit;
            object.protect_from_close = shared.protect_from_close;
            if (!at)
            {
                return objects.store(std::move(object));
            }
            if (!objects.store_at(*at, std::move(object)))
            {
                return std::nullopt;
            }
            return at;
        };

        // A process keeps one local object per shared one, so a second value for an object it already has is another
        // handle over that entry: a WaitAll naming both then sees one object, and one signal satisfies it once.
        const auto duplicate_installed = [&](auto& objects) -> std::optional<handle> {
            for (const auto& [index, object] : objects)
            {
                if (!object.shared || object.shared->name() != shared.memory)
                {
                    continue;
                }

                const handle_attributes attributes{.inherit = shared.inherit, .protect_from_close = shared.protect_from_close};
                const auto duplicate = at ? objects.open_by_index_at(index, *at, attributes) : objects.open_by_index(index, attributes);
                if (!duplicate.bits)
                {
                    return std::nullopt;
                }

                return duplicate;
            }

            return std::nullopt;
        };

        if (shared.kind == process_shared_object_kind::event || shared.kind == process_shared_object_kind::mutant)
        {
            if (const auto installed = shared.kind == process_shared_object_kind::event ? duplicate_installed(this->events)
                                                                                        : duplicate_installed(this->mutants))
            {
                return installed;
            }

            auto state = shared_sync_state::open(shared.memory);
            if (!state)
            {
                return std::nullopt;
            }

            if (shared.kind == process_shared_object_kind::event)
            {
                event entry{};
                entry.type = static_cast<EVENT_TYPE>(shared.event_type);
                entry.shared = std::move(*state);
                return store(this->events, std::move(entry));
            }

            mutant entry{};
            entry.shared = std::move(*state);
            return store(this->mutants, std::move(entry));
        }

        // A section this process already imported or created over the same memory is the same section object, so another
        // handle to it shares its views and needs no second host mapping.
        for (const auto& [index, existing] : this->sections)
        {
            const auto* memory = existing.view_storage_id ? this->section_views.storage_memory(existing.view_storage_id) : nullptr;
            if (!memory || memory->name() != shared.memory)
            {
                continue;
            }

            const handle_attributes attributes{.inherit = shared.inherit, .protect_from_close = shared.protect_from_close};
            const auto opened =
                at ? this->sections.open_by_index_at(index, *at, attributes) : this->sections.open_by_index(index, attributes);
            if (!opened.bits)
            {
                return std::nullopt;
            }

            (void)this->sections.set_granted_access(opened, shared.access);
            return opened;
        }

        auto backing = utils::shared_host_buffer::open_named(shared.memory, static_cast<size_t>(shared.size));
        if (!backing)
        {
            return std::nullopt;
        }

        section section_entry{};
        section_entry.maximum_size = shared.size;
        section_entry.section_page_protection = shared.protection;
        section_entry.allocation_attributes = shared.attributes;
        section_entry.view_storage_id = this->section_views.adopt_storage(std::move(*backing));
        section_entry.granted_access = shared.access;

        const auto storage = section_entry.view_storage_id;
        const auto installed = store(this->sections, std::move(section_entry));
        if (!installed)
        {
            this->section_views.release_storage(storage);
        }
        return installed;
    }

    void process_context::serialize(utils::buffer_serializer& buffer, const emulator_thread* active_thread) const
    {
        buffer.write_vector(this->sid);
        buffer.write(this->shared_section_address);
        buffer.write(this->shared_section_size);
        buffer.write(this->dbwin_buffer);
        buffer.write(this->dbwin_buffer_size);
        buffer.write_map(this->orphaned_section_backings);
        buffer.write_optional(this->exit_status);
        buffer.write(this->base_allocator);
        buffer.write(this->peb64);
        buffer.write_optional(this->peb32);
        buffer.write(this->process_params64);
        buffer.write_optional(this->process_params32);
        buffer.write(this->kusd);
        buffer.write(this->ansi_code_page);
        buffer.write_optional(this->oem_code_page);

        buffer.write(this->is_wow64_process);
        buffer.write(this->gdt_base);
        buffer.write(this->hard_error_mode);
        buffer.write(this->alignment_fault_fixup);
        buffer.write(this->native_architecture);
        buffer.write(this->ntdll_image_base);
        buffer.write(this->ldr_initialize_thunk);
        buffer.write(this->rtl_user_thread_start);
        buffer.write_optional(this->rtl_user_thread_start32);
        buffer.write(this->ki_user_apc_dispatcher);
        buffer.write(this->ki_user_exception_dispatcher);
        buffer.write(this->ki_user_callback_dispatcher);
        buffer.write(this->instrumentation_callback);
        buffer.write(this->zw_callback_return);
        buffer.write(this->dispatch_client_message);
        buffer.write(this->gdi_default_dc_handle);
        buffer.write(this->gdi_memory_dc_default_bitmap_handle);
        buffer.write(this->gdi_objects_peak);
        buffer.write(this->user_objects_peak);
        buffer.write_map(this->pending_alpc_reply_views);
        buffer.write_map(this->gdi_dc_states);
        buffer.write_map(this->gdi_dc_save_states);
        buffer.write_map(this->gdi_bitmap_surfaces);
        buffer.write_map(this->gdi_fonts);
        buffer.write(this->gdi_font_resources);
        buffer.write_map(this->gdi_regions);
        buffer.write_map(this->gdi_palettes);
        buffer.write_map(this->gdi_window_surfaces);
        buffer.write(this->dxgk);
        buffer.write_optional(this->etw_notification_event);
        buffer.write(this->mouse_capture_window);
        buffer.write_optional(this->moving_window);
        buffer.write(this->update_locked_window);
        buffer.write(this->update_lock_thread_id);
        buffer.write(this->foreground_window);
        buffer.write(this->foreground_activation_allowed);
        buffer.write_optional(this->timer_resolution_request);
        buffer.write_optional(this->cursor_clip);
        buffer.write(this->cursor_x);
        buffer.write(this->cursor_y);
        buffer.write(this->current_cursor);
        buffer.write(this->cursor_show_count);
        buffer.write(this->cursor_shape_visible);
        buffer.write(this->key_state);
        buffer.write(this->async_key_state);
        buffer.write_vector(this->raw_input_registrations);
        buffer.write_vector(this->pending_low_level_input);
        buffer.write(this->next_low_level_input_id);
        buffer.write(this->next_hook_uniqueness);
        buffer.write(this->drop_low_level_characters);
        buffer.write(this->next_raw_input_token);
        buffer.write_map(this->audio_render_events_by_stream);
        buffer.write_map(this->pending_audio_render_events);
        buffer.write(this->next_audio_stream_id);
        buffer.write_map(this->wnf_states);
        buffer.write_map(this->service_status_state_names);

        buffer.write(this->user_handles);
        buffer.write(this->default_monitor_handle);
        buffer.write(this->default_desktop_window_handle);
        buffer.write(this->display_width);
        buffer.write(this->display_height);
        buffer.write(this->display_refresh_rate);
        buffer.write(this->registry_display_width);
        buffer.write(this->registry_display_height);
        buffer.write(this->events);
        buffer.write(this->dxgk_shared_objects);
        buffer.write(this->composition_surfaces);
        buffer.write(this->next_dcomposition_channel_id);
        buffer.write_map(this->dcomposition_channel_buffers);
        buffer.write(this->files);
        buffer.write_map(this->file_locks);
        buffer.write(this->sections);
        buffer.write(this->devices);
        buffer.write(this->console_handle);
        buffer.write(this->semaphores);
        buffer.write(this->io_completions);
        buffer.write(this->wait_completion_packets);
        buffer.write(this->worker_factories);
        buffer.write(this->jobs);
        buffer.write(this->thread_state_changes);
        buffer.write(this->ports);
        buffer.write(this->mutants);
        buffer.write(this->default_desktop);
        buffer.write(this->desktops);
        buffer.write(this->tokens);
        buffer.write_vector(this->token_privileges);
        buffer.write(this->window_stations);
        buffer.write(this->process_window_station);
        buffer.write(this->windows);
        buffer.write(this->menus);
        buffer.write(this->timers);
        buffer.write(this->accelerator_tables);
        buffer.write(this->cursor_icons);
        buffer.write(this->deferred_window_position_batches);
        buffer.write(this->registry_keys);
        buffer.write(this->private_namespaces);
        buffer.write(this->processes);
        buffer.write(this->managed_threads);
        buffer.write(this->debug_objects);
        buffer.write_map(this->atoms);
        buffer.write(this->clipboard);
        buffer.write(this->accessibility);
        buffer.write_map(this->classes);

        buffer.write_map(this->apiset);
        buffer.write_map(this->knowndlls32_sections);
        buffer.write_map(this->knowndlls64_sections);

        buffer.write(this->last_extended_params_numa_node);
        buffer.write(this->last_extended_params_attributes);
        buffer.write(this->last_extended_params_image_machine);

        buffer.write(this->next_luid);
        buffer.write(this->uuid_seed);
        buffer.write(this->next_uuid_time);
        buffer.write(this->uuid_sequence);

        buffer.write_vector(this->default_register_set);
        buffer.write(this->process_id);
        buffer.write(this->parent_process_id);
        buffer.write(this->initial_thread_id);
        buffer.write(this->spawned_thread_count);
        buffer.write(this->accumulated_thread_cycles);
        buffer.write(this->initial_thread_handle);
        buffer.write(this->threads);

        buffer.write(active_thread ? this->threads.index_of(*active_thread).value_or(0) : 0);
    }

    void process_context::deserialize(utils::buffer_deserializer& buffer, emulator_thread*& active_thread)
    {
        buffer.read_vector(this->sid);
        buffer.read(this->shared_section_address);
        buffer.read(this->shared_section_size);
        buffer.read(this->dbwin_buffer);
        buffer.read(this->dbwin_buffer_size);
        buffer.read_map(this->orphaned_section_backings);
        buffer.read_optional(this->exit_status);
        buffer.read(this->base_allocator);
        buffer.read(this->peb64);
        buffer.read_optional(this->peb32);
        buffer.read(this->process_params64);
        buffer.read_optional(this->process_params32);
        buffer.read(this->kusd);
        buffer.read(this->ansi_code_page);
        buffer.read_optional(this->oem_code_page);

        buffer.read(this->is_wow64_process);
        buffer.read(this->gdt_base);
        buffer.read(this->hard_error_mode);
        buffer.read(this->alignment_fault_fixup);
        buffer.read(this->native_architecture);
        (void)windows_abi_for(this->native_architecture);
        if (this->is_wow64_process && this->native_architecture != windows_guest_architecture::x86_64)
        {
            throw std::invalid_argument("Serialized WoW64 process does not have an x86-64 guest architecture");
        }
        buffer.read(this->ntdll_image_base);
        buffer.read(this->ldr_initialize_thunk);
        buffer.read(this->rtl_user_thread_start);
        buffer.read_optional(this->rtl_user_thread_start32);
        buffer.read(this->ki_user_apc_dispatcher);
        buffer.read(this->ki_user_exception_dispatcher);
        buffer.read(this->ki_user_callback_dispatcher);
        buffer.read(this->instrumentation_callback);
        buffer.read(this->zw_callback_return);
        buffer.read(this->dispatch_client_message);
        buffer.read(this->gdi_default_dc_handle);
        buffer.read(this->gdi_memory_dc_default_bitmap_handle);
        buffer.read(this->gdi_objects_peak);
        buffer.read(this->user_objects_peak);
        buffer.read_map(this->pending_alpc_reply_views);
        buffer.read_map(this->gdi_dc_states);
        buffer.read_map(this->gdi_dc_save_states);
        buffer.read_map(this->gdi_bitmap_surfaces);
        buffer.read_map(this->gdi_fonts);
        buffer.read(this->gdi_font_resources);
        buffer.read_map(this->gdi_regions);
        buffer.read_map(this->gdi_palettes);
        buffer.read_map(this->gdi_window_surfaces);
        buffer.read(this->dxgk);
        buffer.read_optional(this->etw_notification_event);
        buffer.read(this->mouse_capture_window);
        buffer.read_optional(this->moving_window);
        buffer.read(this->update_locked_window);
        buffer.read(this->update_lock_thread_id);
        buffer.read(this->foreground_window);
        buffer.read(this->foreground_activation_allowed);
        buffer.read_optional(this->timer_resolution_request);
        buffer.read_optional(this->cursor_clip);
        buffer.read(this->cursor_x);
        buffer.read(this->cursor_y);
        buffer.read(this->current_cursor);
        buffer.read(this->cursor_show_count);
        buffer.read(this->cursor_shape_visible);
        buffer.read(this->key_state);
        buffer.read(this->async_key_state);
        buffer.read_vector(this->raw_input_registrations);
        buffer.read_vector(this->pending_low_level_input);
        buffer.read(this->next_low_level_input_id);
        buffer.read(this->next_hook_uniqueness);
        buffer.read(this->drop_low_level_characters);
        buffer.read(this->next_raw_input_token);
        buffer.read_map(this->audio_render_events_by_stream);
        buffer.read_map(this->pending_audio_render_events);
        buffer.read(this->next_audio_stream_id);
        buffer.read_map(this->wnf_states);
        buffer.read_map(this->service_status_state_names);

        buffer.read(this->user_handles);
        buffer.read(this->default_monitor_handle);
        buffer.read(this->default_desktop_window_handle);
        buffer.read(this->display_width);
        buffer.read(this->display_height);
        buffer.read(this->display_refresh_rate);
        buffer.read(this->registry_display_width);
        buffer.read(this->registry_display_height);
        buffer.read(this->events);
        buffer.read(this->dxgk_shared_objects);
        buffer.read(this->composition_surfaces);
        buffer.read(this->next_dcomposition_channel_id);
        buffer.read_map(this->dcomposition_channel_buffers);
        buffer.read(this->files);
        buffer.read_map(this->file_locks);
        buffer.read(this->sections);
        buffer.read(this->devices);
        buffer.read(this->console_handle);
        buffer.read(this->semaphores);
        buffer.read(this->io_completions);
        buffer.read(this->wait_completion_packets);
        buffer.read(this->worker_factories);
        buffer.read(this->jobs);
        buffer.read(this->thread_state_changes);
        buffer.read(this->ports);
        buffer.read(this->mutants);
        buffer.read(this->default_desktop);
        buffer.read(this->desktops);
        buffer.read(this->tokens);
        buffer.read_vector(this->token_privileges);
        buffer.read(this->window_stations);
        buffer.read(this->process_window_station);
        buffer.read(this->windows);
        buffer.read(this->menus);
        buffer.read(this->timers);
        buffer.read(this->accelerator_tables);
        buffer.read(this->cursor_icons);
        buffer.read(this->deferred_window_position_batches);
        buffer.read(this->registry_keys);
        buffer.read(this->private_namespaces);
        buffer.read(this->processes);
        buffer.read(this->managed_threads);
        buffer.read(this->debug_objects);
        buffer.read_map(this->atoms);
        buffer.read(this->clipboard);
        buffer.read(this->accessibility);
        buffer.read_map(this->classes);

        buffer.read_map(this->apiset);
        buffer.read_map(this->knowndlls32_sections);
        buffer.read_map(this->knowndlls64_sections);

        buffer.read(this->last_extended_params_numa_node);
        buffer.read(this->last_extended_params_attributes);
        buffer.read(this->last_extended_params_image_machine);

        buffer.read(this->next_luid);
        buffer.read(this->uuid_seed);
        buffer.read(this->next_uuid_time);
        buffer.read(this->uuid_sequence);

        buffer.read_vector(this->default_register_set);
        buffer.read(this->process_id);
        buffer.read(this->parent_process_id);
        buffer.read(this->initial_thread_id);
        buffer.read(this->spawned_thread_count);
        buffer.read(this->accumulated_thread_cycles);
        buffer.read(this->initial_thread_handle);

        for (auto& thread : this->threads | std::views::values)
        {
            thread.leak_memory();
        }

        buffer.read(this->threads);
        this->thread_handles_by_id.clear();
        this->terminated_thread_count = 0;
        for (const auto& [index, thread] : this->threads)
        {
            this->thread_handles_by_id[thread.id] = this->threads.make_handle(index);
            this->terminated_thread_count += thread.is_terminated() ? 1 : 0;
        }

        for (auto& e : this->events | std::views::values)
        {
            e.waiters.restore_links(*this);
        }

        for (auto& s : this->semaphores | std::views::values)
        {
            s.waiters.restore_links(*this);
        }

        for (auto& m : this->mutants | std::views::values)
        {
            m.waiters.restore_links(*this);
        }

        active_thread = this->threads.get_by_index(buffer.read<uint64_t>());

        for (auto& entry : this->mutants | std::views::values)
        {
            entry.adopt_restored_lock(this->process_id);
        }
    }

    void process_context::prepare_for_state_restore(windows_emulator& win_emu)
    {
        for (auto& device : this->devices | std::views::values)
        {
            device.prepare_for_state_restore(win_emu);
        }

        for (auto& port : this->ports | std::views::values)
        {
            port.prepare_for_state_restore(win_emu);
        }
    }

    void process_context::restore_after_state_restore(windows_emulator& win_emu)
    {
        // A restored thread runs on without the thread switch that otherwise loads its vCPU's GDT.
        for (uint32_t i = 0; i < win_emu.vcpu_count(); ++i)
        {
            if (auto* cpu = dynamic_cast<x86_64_cpu*>(&win_emu.vcpu(i).cpu))
            {
                cpu->load_gdt(this->gdt_base + i * GDT_LIMIT, GDT_LIMIT);
            }
        }

        this->section_views.restore_views(win_emu.memory);

        // captureCount lives in guest memory, which a snapshot taken before it was maintained restores as 0 while
        // mouse_capture_window is set. user32 reads the count to decide whether to ask for the capture window at all.
        // A process that never created a user object has no server info to write to, so only a real capture is
        // reestablished.
        if (this->mouse_capture_window != 0)
        {
            this->set_mouse_capture(this->mouse_capture_window);
        }

        restore_windows_after_state_restore(win_emu);

        for (auto& device : this->devices | std::views::values)
        {
            device.restore_after_state_restore(win_emu);
        }

        for (auto& port : this->ports | std::views::values)
        {
            port.restore_after_state_restore(win_emu);
        }
    }

    void process_context::move_absolute_deadlines(const std::chrono::steady_clock::duration system_time_ahead)
    {
        for (auto& thread : this->threads | std::views::values)
        {
            thread.move_absolute_deadlines(system_time_ahead);
        }

        for (auto& timer : this->timers | std::views::values)
        {
            utils::follow_system_time(timer.due_time, timer.absolute, system_time_ahead);
        }

        // The handles of one file share its device (a duplicated handle), whose deadlines move once.
        std::unordered_set<const io_device*> moved{};
        for (const auto& container : this->devices | std::views::values)
        {
            auto* device = container.get_internal_device();
            if (device && moved.insert(device).second)
            {
                device->move_absolute_deadlines(system_time_ahead);
            }
        }
    }

    void process_context::restore_windows_after_state_restore(windows_emulator& win_emu)
    {
        std::vector<const window*> pending{};
        pending.reserve(this->windows.size());
        for (const auto& [index, win] : this->windows)
        {
            (void)index;
            if (win.host_surface_window)
            {
                pending.push_back(&win);
            }
        }

        std::unordered_set<hwnd> created{};
        const auto dependency_ready = [&](const hwnd handle) {
            if (handle == 0)
            {
                return true;
            }

            const auto* dependency = this->windows.get(handle);
            return !dependency || !dependency->host_surface_window || created.contains(handle);
        };

        const auto create_window = [&](const window& win) {
            const auto child = !this->is_surface_root(win);
            uint32_t control_id = 0;
            if (child)
            {
                if (const auto guest_window = win.guest.try_read())
                {
                    control_id = static_cast<uint32_t>(guest_window->wID);
                }
            }

            win_emu.ui().create_window(ui_window_desc{
                .handle = win.handle,
                .parent = child ? win.parent_handle : 0,
                .owner = child ? 0 : win.owner_handle,
                .rect = {.left = win.x, .top = win.y, .right = win.x + win.width, .bottom = win.y + win.height},
                .client_insets = {},
                .class_name = std::u16string{normalize_builtin_window_class_name(win.class_name)},
                .title = win.name,
                .style = win.style,
                .ex_style = win.ex_style,
                .control_id = control_id,
                .visible = (win.style & WS_VISIBLE) != 0,
                .enabled = (win.style & WS_DISABLED) == 0,
                .top_level = !child,
                .nonclient_rendering = win.nonclient_rendering_enabled(),
            });
            created.insert(win.handle);
        };

        while (!pending.empty())
        {
            bool made_progress = false;
            for (auto it = pending.begin(); it != pending.end();)
            {
                const auto& win = **it;
                if (dependency_ready(win.parent_handle) && dependency_ready(win.owner_handle))
                {
                    create_window(win);
                    it = pending.erase(it);
                    made_progress = true;
                }
                else
                {
                    ++it;
                }
            }

            if (!made_progress)
            {
                create_window(*pending.front());
                pending.erase(pending.begin());
            }
        }

        for (const auto& [index, win] : this->windows)
        {
            (void)index;
            if (!win.host_surface_window || !this->is_surface_root(win))
            {
                continue;
            }

            const auto surface = this->gdi_window_surfaces.find(static_cast<uint32_t>(win.handle));
            if (surface == this->gdi_window_surfaces.end() || surface->second.width == 0 || surface->second.height == 0 ||
                surface->second.pixels.empty())
            {
                continue;
            }

            win_emu.ui().present_surface(win.handle, make_window_surface_desc(surface->second, &win));
        }
    }

    generic_handle_store* process_context::get_handle_store(const handle handle)
    {
        return this->get_handle_store(static_cast<handle_types::type>(handle.value.type));
    }

    generic_handle_store* process_context::get_handle_store(const handle_types::type type)
    {
        switch (type)
        {
        case handle_types::process:
            return &this->processes;
        case handle_types::managed_thread:
            return &this->managed_threads;
        case handle_types::debug_object:
            return &this->debug_objects;
        case handle_types::thread:
            return &threads;
        case handle_types::event:
            return &events;
        case handle_types::dxgk_shared_object:
            return &dxgk_shared_objects;
        case handle_types::composition_surface:
            return &composition_surfaces;
        case handle_types::file:
            return &files;
        case handle_types::device:
            return &devices;
        case handle_types::semaphore:
            return &semaphores;
        case handle_types::io_completion:
            return &io_completions;
        case handle_types::wait_completion_packet:
            return &wait_completion_packets;
        case handle_types::worker_factory:
            return &worker_factories;
        case handle_types::job:
            return &jobs;
        case handle_types::thread_state_change:
            return &thread_state_changes;
        case handle_types::registry:
            return &registry_keys;
        case handle_types::mutant:
            return &mutants;
        case handle_types::timer:
            return &timers;
        case handle_types::desktop:
            return &desktops;
        case handle_types::token:
            return &tokens;
        case handle_types::window_station:
            return &window_stations;
        case handle_types::port:
            return &ports;
        case handle_types::section:
            return &sections;
        case handle_types::private_namespace:
            return &private_namespaces;
        case handle_types::deferred_window_positions:
            return &deferred_window_position_batches;
        default:
            return nullptr;
        }
    }

    object_reference process_context::reference_of(const handle h)
    {
        if (h.bits == 0)
        {
            return {};
        }

        if (h.value.is_pseudo)
        {
            return object_reference{.type = static_cast<handle_types::type>(h.value.type), .pseudo = h};
        }

        auto* store = this->get_handle_store(static_cast<handle_types::type>(h.value.type));
        if (!store)
        {
            return {};
        }

        const auto reference = store->reference_of(h);
        return reference.value_or(object_reference{});
    }

    std::optional<object_reference> process_context::retain_object(const handle h)
    {
        if (h.bits == 0)
        {
            return std::nullopt;
        }

        if (h.value.is_pseudo)
        {
            return object_reference{.type = static_cast<handle_types::type>(h.value.type), .pseudo = h};
        }

        auto* store = this->get_handle_store(static_cast<handle_types::type>(h.value.type));
        return store ? store->retain(h) : std::nullopt;
    }

    std::optional<object_reference> process_context::retain_object(const object_reference& reference)
    {
        if (!reference)
        {
            return std::nullopt;
        }

        if (reference.is_pseudo())
        {
            return reference;
        }

        auto* store = this->get_handle_store(reference.type);
        if (!store)
        {
            return std::nullopt;
        }

        return store->retain(reference.index);
    }

    void process_context::release_object(object_reference& reference)
    {
        if (reference.is_pseudo())
        {
            reference = {};
            return;
        }

        if (auto* store = this->get_handle_store(reference.type))
        {
            store->release(reference);
        }
        else
        {
            reference = {};
        }
    }

    ref_counted_object* process_context::get_object(const object_reference& reference)
    {
        if (reference.is_pseudo())
        {
            return nullptr;
        }

        auto* store = this->get_handle_store(reference.type);
        return store ? store->get_object(reference) : nullptr;
    }

    size_t process_context::handle_count() const
    {
        auto thread_handles = this->threads.handle_count();
        if (const auto* thread = this->threads.get(this->initial_thread_handle);
            thread && thread->id == this->initial_thread_id && thread_handles > 0)
        {
            --thread_handles;
        }

        return thread_handles + this->processes.handle_count() + this->managed_threads.handle_count() + this->debug_objects.handle_count() +
               this->events.handle_count() + this->dxgk_shared_objects.handle_count() + this->composition_surfaces.handle_count() +
               this->files.handle_count() + this->devices.handle_count() + this->semaphores.handle_count() +
               this->io_completions.handle_count() + this->wait_completion_packets.handle_count() + this->worker_factories.handle_count() +
               this->jobs.handle_count() + this->thread_state_changes.handle_count() + this->registry_keys.handle_count() +
               this->mutants.handle_count() + this->timers.handle_count() + this->desktops.handle_count() +
               this->window_stations.handle_count() + this->ports.handle_count() + this->sections.handle_count() +
               this->private_namespaces.handle_count() + this->deferred_window_position_batches.handle_count() +
               this->tokens.handle_count();
    }

    emulator_thread* process_context::find_thread_by_id(const uint32_t thread_id)
    {
        if (const auto cached = this->thread_handles_by_id.find(thread_id); cached != this->thread_handles_by_id.end())
        {
            if (auto* thread = this->threads.get(cached->second))
            {
                if (thread->id == thread_id)
                {
                    return thread;
                }
            }

            this->thread_handles_by_id.erase(cached);
        }

        for (auto& [index, thread] : this->threads)
        {
            if (thread.id == thread_id)
            {
                this->thread_handles_by_id[thread_id] = this->threads.make_handle(index);
                return &thread;
            }
        }

        return nullptr;
    }

    const emulator_thread* process_context::find_thread_by_id(const uint32_t thread_id) const
    {
        for (const auto& thread : this->threads | std::views::values)
        {
            if (thread.id == thread_id)
            {
                return &thread;
            }
        }

        return nullptr;
    }

    bool process_context::is_surface_root(const window& win) const
    {
        const bool child_style = (win.style & WS_CHILD) != 0 && (win.style & WS_POPUP) == 0;
        return !child_style || win.parent_handle == 0 || win.parent_handle == this->default_desktop_window_handle.bits;
    }

    POINT process_context::window_screen_origin(const window& win) const
    {
        POINT origin{.x = win.x, .y = win.y};
        const auto* current = &win;
        for (size_t depth = 0; depth < this->windows.size() && !this->is_surface_root(*current); ++depth)
        {
            const auto* parent = this->windows.get(current->parent_handle);
            if (!parent)
            {
                break;
            }

            origin.x += parent->client_x();
            origin.y += parent->client_y();
            current = parent;
        }
        return origin;
    }

    void process_context::sync_guest_window_rects(window& win)
    {
        win.sync_guest_rects(this->window_screen_origin(win));

        const auto descends_from_win = [&](const window& candidate) {
            const auto* current = &candidate;
            for (size_t depth = 0; current && depth < this->windows.size(); ++depth)
            {
                if (current->parent_handle == win.handle)
                {
                    return true;
                }
                current = this->windows.get(current->parent_handle);
            }
            return false;
        };

        for (auto& [index, candidate] : this->windows)
        {
            (void)index;
            if (&candidate != &win && descends_from_win(candidate))
            {
                candidate.sync_guest_rects(this->window_screen_origin(candidate));
            }
        }
    }

    bool process_context::is_window_effectively_visible(const hwnd window) const
    {
        const auto* current = this->windows.get(window);
        if (!current)
        {
            return false;
        }

        for (size_t guard = 0; current && guard < this->windows.size(); ++guard)
        {
            if (current->message_only || (current->style & WS_VISIBLE) == 0)
            {
                return false;
            }

            current = current->parent_handle != 0 ? this->windows.get(current->parent_handle) : nullptr;
        }

        return current == nullptr;
    }

    bool process_context::is_current_process_handle(const handle handle) const
    {
        if (handle == CURRENT_PROCESS)
        {
            return true;
        }

        const auto* process = this->processes.get(handle);
        return process && !process->process;
    }

    bool process_context::is_current_thread_handle(const handle handle, const emulator_thread* active_thread) const
    {
        return handle == CURRENT_THREAD ||
               (handle.value.type == handle_types::thread && active_thread && this->threads.get(handle) == active_thread);
    }

    // NOLINTNEXTLINE(cert-dcl50-cpp,readability-convert-member-functions-to-static)
    bool process_context::is_object_pseudo_handle(const handle handle) const
    {
        return handle == CURRENT_PROCESS || handle == CURRENT_THREAD;
    }

    handle process_context::resolve_object_pseudo_handle(const handle handle, const emulator_thread* active_thread)
    {
        if (handle == CURRENT_PROCESS)
        {
            return GUEST_PROCESS_HANDLE;
        }

        if (handle == CURRENT_THREAD)
        {
            return active_thread ? this->threads.internal_handle(*active_thread) : sogen::handle{};
        }

        if (handle == CONSOLE_HANDLE)
        {
            return this->console_handle;
        }

        return handle;
    }

    uint64_t process_context::get_accumulated_cycles() const
    {
        return this->accumulated_thread_cycles;
    }

    ULONG process_context::current_timer_resolution() const
    {
        // In 100 ns units: the resolution without this process' request.
        constexpr ULONG default_timer_resolution = 0x00002710;
        return std::min(this->timer_resolution_request.value_or(default_timer_resolution), default_timer_resolution);
    }

    size_t process_context::get_live_thread_count() const
    {
        return std::count_if(threads.begin(), threads.end(), [](auto& item) { return !item.second.is_terminated(); });
    }

    void process_context::commit_thread_stacks_in_full() const
    {
        for (const auto& thread : this->threads | std::views::values)
        {
            if (!thread.is_terminated())
            {
                thread.commit_stacks_in_full();
            }
        }
    }

    handle process_context::create_thread(memory_manager& memory, const uint64_t start_address, const uint64_t argument,
                                          const uint64_t stack_size, const uint32_t create_flags, const bool initial_thread,
                                          const uint64_t stack_commit_size)
    {
        uint32_t thread_id = this->initial_thread_id;
        if (!initial_thread)
        {
            const auto allocated = this->process_manager_ ? this->process_manager_->allocate_thread_id() : std::nullopt;
            if (allocated)
            {
                if (!*allocated)
                {
                    return {};
                }
                thread_id = allocated->id;
            }
            else
            {
                const auto next_id = static_cast<uint64_t>(this->initial_thread_id) + static_cast<uint64_t>(this->spawned_thread_count) * 4;
                if (next_id > UINT32_MAX)
                {
                    return {};
                }
                thread_id = static_cast<uint32_t>(next_id);
            }
        }
        ++this->spawned_thread_count;
        emulator_thread t{memory, *this, start_address, argument, stack_size, create_flags, thread_id, initial_thread, stack_commit_size};
        auto [h, thr] = this->threads.store_and_get(std::move(t));
        this->thread_handles_by_id[thr->id] = h;
        if (initial_thread)
        {
            this->initial_thread_handle = h;
        }

        // The desktop window is created during process setup, before any thread exists, so it has no owning
        // thread. GetWindowThreadProcessId(GetDesktopWindow()) must return a real thread id (DirectSound, for
        // one, stores it as the buffer's focus thread and rejects a zero id), so attribute the desktop window
        // to the initial thread once it exists.
        if (initial_thread)
        {
            if (auto* desktop = this->windows.get(this->default_desktop_window_handle))
            {
                desktop->thread_id = thread_id;
            }
            this->user_handles.set_owner(static_cast<uint32_t>(this->default_desktop_window_handle.value.id), thread_id);
        }

        this->callbacks_->on_thread_create(h, *thr);
        return h;
    }

    // PsImpersonateClient keeps the token object on the thread, not a handle, so the thread holds a reference to it and
    // names it by an internal value the guest neither sees in its handle count nor can close.
    void process_context::impersonate_token(emulator_thread& thread, const handle token)
    {
        const auto previous = this->tokens.reference_of(thread.impersonation_token);

        auto impersonated = token;
        if (const auto retained = this->tokens.retain(token))
        {
            impersonated = this->tokens.internal_handle(retained->index);
        }
        thread.set_impersonation_token(impersonated);

        if (previous)
        {
            auto released = *previous;
            this->tokens.release(released);
        }
    }

    // A token without privileges of its own shares its process's, which are this process's and not the other one's, so
    // they are sent along.
    process_token process_context::export_token(const handle token) const
    {
        const auto* opened = this->tokens.get(token);
        const auto identity = opened ? opened->identity : token;

        const std::vector<token_privilege>* privileges = nullptr;
        if (opened && opened->privileges)
        {
            privileges = &*opened->privileges;
        }
        else if (identity == CURRENT_PROCESS_TOKEN || identity == DUMMY_IMPERSONATION_TOKEN)
        {
            privileges = &this->token_privileges;
        }

        process_token exported{.identity = identity.bits};
        if (privileges)
        {
            auto& copied = exported.privileges.emplace();
            copied.reserve(privileges->size());
            for (const auto& privilege : *privileges)
            {
                copied.push_back({.luid = privilege.luid, .attributes = privilege.attributes});
            }
        }
        return exported;
    }

    bool process_context::reply_to_sent_message(sent_window_message& message, const uint64_t result)
    {
        if (std::exchange(message.replied, true))
        {
            return false;
        }
        auto* sender = this->find_thread_by_id(message.sender_thread_id);
        if (!sender || sender->is_terminated())
        {
            return false;
        }

        auto& waits = sender->sent_message_waits;
        const auto wait = std::ranges::find(waits, message.sender_callback_depth, &sent_message_wait::callback_depth);
        if (wait == waits.end())
        {
            return false;
        }
        wait->result = result;
        return true;
    }

    void process_context::terminate_thread(windows_emulator& win_emu, emulator_thread& thread, const NTSTATUS thread_exit_status)
    {
        if (!thread.is_terminated())
        {
            ++this->terminated_thread_count;
        }

        thread.exit_status = thread_exit_status;
        for (auto& other : this->threads | std::views::values)
        {
            other.destroy_hooks_installed_by(thread.id);
        }
        thread.clear_raw_input();

        size_t readied = 0;
        for (auto& sent : thread.pending_sent_messages)
        {
            if (this->reply_to_sent_message(sent, 0))
            {
                ++readied;
            }
        }
        for (auto& sent : thread.active_sent_messages)
        {
            if (this->reply_to_sent_message(sent, 0))
            {
                ++readied;
            }
            if (sent.text.scratch_text != 0)
            {
                thread.memory_ptr->release_memory(sent.text.scratch_text, 0);
            }
        }
        thread.pending_sent_messages.clear();
        thread.active_sent_messages.clear();
        thread.sent_message_waits.clear();
        this->impersonate_token(thread, {});
        thread.unlink_object_wait();

        for (auto& entry : this->mutants | std::views::values)
        {
            entry.abandon_if_owned_by(mutant::make_owner(this->process_id, thread.id));
            win_emu.hand_over_mutant(entry);
        }

        this->release_update_lock_of_thread(thread.id);

        for (auto i = this->windows.begin(); i != this->windows.end();)
        {
            if (i->second.thread_id != thread.id)
            {
                ++i;
                continue;
            }

            i->second.ref_count = 1;
            this->release_mouse_capture(i->second.handle);
            this->release_update_lock(i->second.handle);
            this->gdi_window_surfaces.erase(static_cast<uint32_t>(i->second.handle));
            i = this->windows.erase(i).first;
        }

        readied += win_emu.ready_unlisted_waiters(thread);
        win_emu.wake_idle_vcpus(readied);
    }

    std::optional<uint16_t> process_context::find_atom(const std::u16string_view name)
    {
        for (auto& entry : this->atoms)
        {
            if (utils::string::equals_ignore_case(std::u16string_view{entry.second.name}, name))
            {
                ++entry.second.ref_count;
                return entry.first;
            }
        }

        return {};
    }

    uint16_t process_context::add_or_find_atom(std::u16string name)
    {
        constexpr uint32_t max_atom = std::numeric_limits<uint16_t>::max();

        uint32_t index = MAXINTATOM;
        if (this->atoms.lower_bound(MAXINTATOM) != this->atoms.end())
        {
            auto i = this->atoms.end();
            --i;
            index = static_cast<uint32_t>(i->first) + 1;
        }

        std::optional<uint16_t> last_entry{};

        for (auto& entry : this->atoms)
        {
            if (utils::string::equals_ignore_case(entry.second.name, name))
            {
                ++entry.second.ref_count;
                return entry.first;
            }

            if (entry.first >= MAXINTATOM)
            {
                if (!last_entry)
                {
                    if (entry.first > MAXINTATOM)
                    {
                        index = MAXINTATOM;
                    }
                }
                else
                {
                    const auto diff = entry.first - *last_entry;
                    if (diff > 1)
                    {
                        index = static_cast<uint32_t>(*last_entry) + 1;
                    }
                }

                last_entry = entry.first;
            }
        }

        if (index > max_atom)
        {
            throw std::runtime_error("No slots are available for adding new atoms");
        }

        const auto atom = static_cast<uint16_t>(index);
        atoms[atom] = {.name = std::move(name), .ref_count = 1};

        return atom;
    }

    bool process_context::delete_atom(const std::u16string& name)
    {
        if (name.empty())
        {
            return false;
        }

        for (auto it = atoms.begin(); it != atoms.end(); ++it)
        {
            if (utils::string::equals_ignore_case(it->second.name, name))
            {
                if (--it->second.ref_count == 0)
                {
                    atoms.erase(it);
                }
                return true;
            }
        }

        return false;
    }

    bool process_context::delete_atom(const uint16_t atom_id)
    {
        const auto it = atoms.find(atom_id);
        if (it == atoms.end())
        {
            return false;
        }

        if (--it->second.ref_count == 0)
        {
            atoms.erase(it);
        }

        return true;
    }

    std::optional<std::u16string> process_context::get_atom_name(const uint16_t atom_id) const
    {
        if (atom_id && atom_id < MAXINTATOM)
        {
            std::u16string name = u"#";

            for (const char ch : std::to_string(atom_id))
            {
                name.push_back(static_cast<char16_t>(ch));
            }

            return name;
        }

        const auto it = atoms.find(atom_id);
        if (it == atoms.end())
        {
            return std::nullopt;
        }

        return it->second.name;
    }

    template <typename T>
    void process_context::build_knowndlls_section_table(registry_manager& registry, const file_system& file_system,
                                                        const apiset_map& apiset, const windows_path& system_root, bool is_32bit)
    {
        windows_path system_root_path;
        std::set<std::u16string> visisted;
        std::queue<std::u16string> q;

        system_root_path = is_32bit ? (system_root / "SysWOW64") : (system_root / "System32");

        std::optional<registry_key> knowndlls_key =
            registry.get_key({R"(\Registry\Machine\System\CurrentControlSet\Control\Session Manager\KnownDLLs)"});
        if (!knowndlls_key)
        {
            return;
        }

        size_t i = 0;
        for (;;)
        {
            auto known_dll_name_opt = registry.read_u16string(knowndlls_key.value(), i++);

            if (!known_dll_name_opt)
            {
                break;
            }

            auto known_dll_name = known_dll_name_opt.value();
            utils::string::to_lower_inplace(known_dll_name);

            q.push(known_dll_name);
            visisted.insert(known_dll_name);
        }

        while (!q.empty())
        {
            auto knowndll_filename = q.front();
            q.pop();

            std::vector<std::byte> file;
            if (!file_system.read_file(system_root_path / knowndll_filename, &file))
            {
                continue;
            }

            section s;
            s.file_name = (system_root_path / knowndll_filename).u16string();
            s.maximum_size = 0;
            s.allocation_attributes = SEC_IMAGE;
            s.section_page_protection = PAGE_EXECUTE;
            s.cache_image_info_from_filedata(file);
            add_knowndll_section(knowndll_filename, s, is_32bit);

            utils::safe_buffer_accessor<const std::byte> buffer{file};
            const auto dos_header = buffer.as<PEDosHeader_t>(0).get();
            const auto nt_headers_offset = dos_header.e_lfanew;
            const auto nt_headers = buffer.as<PENTHeaders_t<T>>(static_cast<size_t>(nt_headers_offset)).get();

            const auto& import_directory_entry = winpe::get_data_directory_by_index(nt_headers, IMAGE_DIRECTORY_ENTRY_IMPORT);
            if (!import_directory_entry.VirtualAddress)
            {
                continue;
            }

            const auto section_with_import_descs =
                winpe::get_section_header_by_rva(buffer, nt_headers, nt_headers_offset, import_directory_entry.VirtualAddress);
            auto import_directory_vbase = section_with_import_descs.VirtualAddress;
            auto import_directory_rbase = section_with_import_descs.PointerToRawData;

            uint64_t import_directory_raw =
                rva_to_file_offset(import_directory_vbase, import_directory_rbase, import_directory_entry.VirtualAddress);
            auto import_descriptors = buffer.as<IMAGE_IMPORT_DESCRIPTOR>(static_cast<size_t>(import_directory_raw));

            for (size_t import_desc_index = 0;; import_desc_index++)
            {
                const auto descriptor = import_descriptors.get(import_desc_index);
                if (!descriptor.Name)
                {
                    break;
                }

                auto known_dll_dep_name = u8_to_u16(buffer.as_string(
                    static_cast<size_t>(rva_to_file_offset(import_directory_vbase, import_directory_rbase, descriptor.Name))));
                utils::string::to_lower_inplace(known_dll_dep_name);

                if (known_dll_dep_name.starts_with(u"api-") || known_dll_dep_name.starts_with(u"ext-"))
                {
                    if (auto apiset_entry = apiset.find(known_dll_dep_name); apiset_entry != apiset.end())
                    {
                        known_dll_dep_name = apiset_entry->second;
                    }
                    else
                    {
                        continue;
                    }
                }

                if (!visisted.contains(known_dll_dep_name))
                {
                    q.push(known_dll_dep_name);
                    visisted.insert(known_dll_dep_name);
                }
            }
        }
    }

    bool process_context::has_knowndll_section(const std::u16string& name, bool is_32bit) const
    {
        auto lname = utils::string::to_lower(name);

        if (is_32bit)
        {
            return knowndlls32_sections.contains(lname);
        }

        return knowndlls64_sections.contains(lname);
    }

    std::optional<section> process_context::get_knowndll_section_by_name(const std::u16string& name, bool is_32bit) const
    {
        auto lname = utils::string::to_lower(name);

        if (is_32bit)
        {
            if (auto section = knowndlls32_sections.find(lname); section != knowndlls32_sections.end())
            {
                return section->second;
            }
        }
        else
        {
            if (auto section = knowndlls64_sections.find(lname); section != knowndlls64_sections.end())
            {
                return section->second;
            }
        }

        return {};
    }

    void process_context::add_knowndll_section(const std::u16string& name, const section& section, bool is_32bit)
    {
        auto lname = utils::string::to_lower(name);

        if (is_32bit)
        {
            knowndlls32_sections[lname] = section;
        }
        else
        {
            knowndlls64_sections[lname] = section;
        }
    }

    const process_context::raw_input_registration* process_context::find_raw_input_registration(const uint16_t usage_page,
                                                                                                const uint16_t usage) const
    {
        const auto registration = std::ranges::find_if(this->raw_input_registrations, [&](const raw_input_registration& entry) {
            return entry.usage_page == usage_page && entry.usage == usage;
        });
        return registration == this->raw_input_registrations.end() ? nullptr : &*registration;
    }

    const process_context::raw_input_registration* process_context::raw_mouse_registration() const
    {
        constexpr uint16_t hid_usage_page_generic = 0x01;
        constexpr uint16_t hid_usage_generic_mouse = 0x02;
        return this->find_raw_input_registration(hid_usage_page_generic, hid_usage_generic_mouse);
    }

    const process_context::raw_input_registration* process_context::raw_keyboard_registration() const
    {
        constexpr uint16_t hid_usage_page_generic = 0x01;
        constexpr uint16_t hid_usage_generic_keyboard = 0x06;
        return this->find_raw_input_registration(hid_usage_page_generic, hid_usage_generic_keyboard);
    }

} // namespace sogen
