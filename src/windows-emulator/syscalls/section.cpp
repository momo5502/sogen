#include "../std_include.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"
#include "../memory_manager.hpp"
#include "../module/module_mapping.hpp"

#include <utils/finally.hpp>
#include <utils/io.hpp>

#include <utility>

namespace sogen
{

    namespace syscalls
    {
        using namespace std::string_view_literals;

        namespace
        {
            // From syswow64 kernel32:
            // - _BaseDllInitialize reads ReadOnlyStaticServerData[2]
            // - _BaseDllInitializeIniFileMappings / BaseDllCaptureIniFileParameters read +0x170 and +0x9e8
            constexpr uint64_t k_base_static_server_data_table_index = 2;
            constexpr uint64_t k_base_static_server_data_ini_file_mapping_offset = 0x170;
            constexpr uint64_t k_base_static_server_data_bias_offset = 0x9e8;
            constexpr uint64_t k_base_static_server_data_legacy_time_zone_id_offset = 0x9c8;
            constexpr uint64_t k_base_static_server_data_win2019_time_zone_id_offset = 0xa70;
            constexpr uint32_t k_time_zone_id_invalid = 0xFFFFFFFF;

            struct ini_file_mapping64
            {
                uint64_t file_names;
                uint64_t default_file_name_mapping;
                uint64_t win_ini_file_mapping;
                uint32_t reserved;
                uint32_t padding;
            };

            static_assert(sizeof(ini_file_mapping64) == 0x20);

            template <typename Pointer>
            bool loader_list_contains_image(const syscall_context& c, const uint64_t ldr_address, const uint64_t image_base)
            {
                if (!ldr_address)
                {
                    return false;
                }

                using ldr_data = std::conditional_t<sizeof(Pointer) == sizeof(uint32_t), PEB_LDR_DATA32, PEB_LDR_DATA64>;
                constexpr auto dll_base_offset = sizeof(Pointer) == sizeof(uint32_t) ? 0x18 : 0x30;
                const auto list_head = ldr_address + offsetof(ldr_data, InLoadOrderModuleList);
                Pointer current{};
                if (!c.win_emu.memory.try_read_memory(list_head, &current, sizeof(current)))
                {
                    return false;
                }

                for (size_t i = 0; i < 1024 && current != list_head; ++i)
                {
                    if (!current)
                    {
                        return false;
                    }

                    Pointer dll_base{};
                    if (!c.win_emu.memory.try_read_memory(static_cast<uint64_t>(current) + dll_base_offset, &dll_base, sizeof(dll_base)))
                    {
                        return false;
                    }

                    if (dll_base == image_base)
                    {
                        return true;
                    }

                    if (!c.win_emu.memory.try_read_memory(current, &current, sizeof(current)))
                    {
                        return false;
                    }
                }

                return false;
            }

            bool loader_list_contains_image(const syscall_context& c, const mapped_module& module)
            {
                if (module.machine == IMAGE_FILE_MACHINE_I386 && c.proc.peb32)
                {
                    const auto ldr = c.proc.peb32->read().Ldr;
                    return loader_list_contains_image<uint32_t>(c, ldr, module.image_base);
                }

                if (module.machine != IMAGE_FILE_MACHINE_AMD64)
                {
                    return false;
                }

                const auto ldr = c.proc.peb64.read().Ldr;
                return loader_list_contains_image<uint64_t>(c, ldr, module.image_base);
            }

            NTSTATUS initialize_shared_section_base_static_server_data_mapping(const syscall_context& c,
                                                                               const uint64_t shared_section_address,
                                                                               const uint64_t shared_section_size, uint64_t& obj_address)
            {
                // BaseStaticServerData starts after shared pointer table entries
                const auto base_static_server_data_offset =
                    align_up((k_base_static_server_data_table_index + 1) * sizeof(uint32_t), sizeof(uint64_t));

                // Emulator-owned ini mapping object at the end
                const auto ini_file_mapping_offset =
                    align_up(shared_section_size - sizeof(ini_file_mapping64), alignof(ini_file_mapping64));

                const auto has_room = [&](const uint64_t offset, const uint64_t size) {
                    return size <= shared_section_size && offset <= shared_section_size - size;
                };

                const bool table_index_has_room = has_room(sizeof(uint32_t) * k_base_static_server_data_table_index, sizeof(uint32_t));
                const bool ini_mapping_has_room =
                    has_room(base_static_server_data_offset + k_base_static_server_data_ini_file_mapping_offset, sizeof(uint64_t));
                const bool bias_has_room =
                    has_room(base_static_server_data_offset + k_base_static_server_data_bias_offset, sizeof(uint64_t));
                const bool legacy_tz_id_has_room =
                    has_room(base_static_server_data_offset + k_base_static_server_data_legacy_time_zone_id_offset, sizeof(uint32_t));
                const bool win2019_tz_id_has_room =
                    has_room(base_static_server_data_offset + k_base_static_server_data_win2019_time_zone_id_offset, sizeof(uint32_t));
                const bool ini_file_mapping_has_room = has_room(ini_file_mapping_offset, sizeof(ini_file_mapping64));

                if (!table_index_has_room || !ini_mapping_has_room || !bias_has_room || !legacy_tz_id_has_room || !win2019_tz_id_has_room ||
                    !ini_file_mapping_has_room)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                c.emu.write_memory<uint32_t>(shared_section_address + (sizeof(uint32_t) * k_base_static_server_data_table_index),
                                             static_cast<uint32_t>(base_static_server_data_offset));

                // BaseStaticServerData (BASE_STATIC_SERVER_DATA)
                obj_address = shared_section_address + base_static_server_data_offset;

                const auto ini_file_mapping_address = shared_section_address + ini_file_mapping_offset;
                const auto ini_file_mapping_relative = ini_file_mapping_address - obj_address;

                c.emu.write_memory<uint64_t>(obj_address + k_base_static_server_data_ini_file_mapping_offset, ini_file_mapping_relative);
                c.emu.write_memory<uint64_t>(obj_address + k_base_static_server_data_bias_offset, 0);

                c.emu.write_memory<uint32_t>(obj_address + k_base_static_server_data_legacy_time_zone_id_offset, k_time_zone_id_invalid);
                c.emu.write_memory<uint32_t>(obj_address + k_base_static_server_data_win2019_time_zone_id_offset, k_time_zone_id_invalid);

                const ini_file_mapping64 zero_ini_file_mapping{};
                c.emu.write_memory(ini_file_mapping_address, &zero_ini_file_mapping, sizeof(zero_ini_file_mapping));

                return STATUS_SUCCESS;
            }

            void initialize_shared_section_base_static_server_data_paths(const syscall_context& c, const uint64_t obj_address,
                                                                         std::u16string_view windows_dir)
            {
                const auto windows_dir_size = windows_dir.size() * 2;
                const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> windir_obj{c.emu, obj_address};
                windir_obj.access([&](UNICODE_STRING<EmulatorTraits<Emu64>>& ucs) {
                    const auto dir_address = kusd_mmio::address() + offsetof(KUSER_SHARED_DATA64, NtSystemRoot);

                    ucs.Buffer = dir_address - obj_address;
                    ucs.Length = static_cast<uint16_t>(windows_dir_size);
                    ucs.MaximumLength = ucs.Length;
                });

                std::u16string system32_path{windows_dir};
                if (!system32_path.empty() && system32_path.back() != u'\\')
                {
                    system32_path.push_back(u'\\');
                }
                system32_path += u"System32";

                const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> sysdir_obj{c.emu, windir_obj.value() + windir_obj.size()};
                sysdir_obj.access([&](UNICODE_STRING<EmulatorTraits<Emu64>>& ucs) {
                    c.proc.base_allocator.make_unicode_string(ucs, system32_path);
                    ucs.Buffer = ucs.Buffer - obj_address;
                });

                const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> base_dir_obj{c.emu, sysdir_obj.value() + sysdir_obj.size()};
                base_dir_obj.access([&](UNICODE_STRING<EmulatorTraits<Emu64>>& ucs) {
                    c.proc.base_allocator.make_unicode_string(ucs, u"\\Sessions\\1\\BaseNamedObjects");
                    ucs.Buffer = ucs.Buffer - obj_address;
                });
            }

            NTSTATUS validate_section_extended_parameters(const syscall_context& c,
                                                          const emulator_object<MEM_EXTENDED_PARAMETER64> extended_parameters,
                                                          const ULONG extended_parameter_count)
            {
                if (!extended_parameters != (extended_parameter_count == 0))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                // Windows captures the whole array before validating it, so an unreadable entry anywhere wins over an invalid one.
                bool all_valid = extended_parameter_count <= 1;
                for (ULONG i = 0; i < extended_parameter_count; ++i)
                {
                    const auto parameter = extended_parameters.try_read(i);
                    if (!parameter)
                    {
                        return STATUS_ACCESS_VIOLATION;
                    }

                    if (parameter->Type == MemSectionExtendedParameterUserPhysicalFlags ||
                        parameter->Type == MemSectionExtendedParameterSigningLevel)
                    {
                        c.win_emu.log.error("NtCreateSectionEx: Unsupported section parameter type %u\n",
                                            static_cast<uint32_t>(parameter->Type));
                    }

                    all_valid = all_valid && parameter->Type == MemSectionExtendedParameterNumaNode && parameter->Reserved == 0 &&
                                parameter->ULong64 == 0;
                }

                return all_valid ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
            }

            NTSTATUS map_section_storage_view(const syscall_context& c, const section& section_entry, const uint64_t offset,
                                              const nt_memory_permission protection, const uint64_t highest_address,
                                              const emulator_object<uint64_t> base_address,
                                              const emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                              const ULONG allocation_type)
            {
                const auto storage_size = c.proc.section_views.storage_size(section_entry.view_storage_id);
                if (offset >= storage_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto aligned_offset = page_align_down(offset);
                uint64_t size = storage_size - aligned_offset;
                if (const auto requested_size = view_size ? static_cast<uint64_t>(view_size.read()) : 0; requested_size != 0)
                {
                    if (requested_size > storage_size - offset)
                    {
                        return STATUS_INVALID_VIEW_SIZE;
                    }
                    size = page_align_up(offset + requested_size) - aligned_offset;
                }

                const auto requested_address = base_address ? base_address.read() : 0;
                if ((allocation_type & MEM_REPLACE_PLACEHOLDER) != 0 &&
                    (requested_address == 0 || c.win_emu.memory.get_region_kind(requested_address) != memory_region_kind::placeholder))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto address =
                    c.proc.section_views.map_view(c.win_emu.memory, section_entry.view_storage_id, aligned_offset,
                                                  static_cast<size_t>(size), protection, highest_address, requested_address);
                if (address == 0)
                {
                    return requested_address != 0 ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY;
                }

                if (view_size)
                {
                    view_size.write(size);
                }
                base_address.write(address);
                return STATUS_SUCCESS;
            }

            struct data_view_range
            {
                uint64_t offset{};
                uint64_t size{};
            };

            // MiMapViewOfSection.
            std::optional<data_view_range> get_data_view_range(const uint64_t section_size, const uint64_t offset,
                                                               const uint64_t requested_size)
            {
                if (offset > section_size || requested_size > section_size - offset)
                {
                    return std::nullopt;
                }

                const auto aligned_offset = align_down(offset, ALLOCATION_GRANULARITY);
                const auto size = (requested_size != 0 ? requested_size : section_size - offset) + (offset - aligned_offset);
                if (size == 0)
                {
                    return std::nullopt;
                }

                return data_view_range{.offset = aligned_offset, .size = page_align_up(size)};
            }

            constexpr ULONG page_protection_modifiers = PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE;

            // MmCompatibleProtectionMask: the views a section's protection allows.
            ULONG get_compatible_view_protections(const ULONG section_protection)
            {
                switch (section_protection & ~page_protection_modifiers)
                {
                case PAGE_NOACCESS:
                    return PAGE_NOACCESS;
                case PAGE_READONLY:
                case PAGE_WRITECOPY:
                    return PAGE_NOACCESS | PAGE_READONLY | PAGE_WRITECOPY;
                case PAGE_READWRITE:
                    return PAGE_NOACCESS | PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY;
                case PAGE_EXECUTE:
                    return PAGE_NOACCESS | PAGE_EXECUTE;
                case PAGE_EXECUTE_READ:
                case PAGE_EXECUTE_WRITECOPY:
                    return PAGE_NOACCESS | PAGE_READONLY | PAGE_WRITECOPY | PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_WRITECOPY;
                case PAGE_EXECUTE_READWRITE:
                    return PAGE_NOACCESS | PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
                default:
                    return 0;
                }
            }

            bool is_copy_on_write(const ULONG view_protection)
            {
                const auto base_protection = view_protection & ~page_protection_modifiers;
                return base_protection == PAGE_WRITECOPY || base_protection == PAGE_EXECUTE_WRITECOPY;
            }

            bool read_file_range(const guest_file& file, const uint64_t offset, const std::span<std::byte> buffer)
            {
                const auto position = file.tell();
                const auto restore_position = utils::finally([&] { file.seek_to(position); });
                if (!file.seek_to(static_cast<int64_t>(offset)))
                {
                    return false;
                }

                for (size_t read = 0; read < buffer.size();)
                {
                    const auto chunk = file.read(buffer.subspan(read));
                    if (chunk == 0)
                    {
                        return false;
                    }
                    read += chunk;
                }

                return true;
            }

            std::span<std::byte> storage_bytes(utils::shared_host_buffer& memory, const uint64_t offset, const uint64_t end)
            {
                return {reinterpret_cast<std::byte*>(memory.data()) + offset, static_cast<size_t>(end - offset)};
            }

            // The section keeps the copy of the file object it was created for, as Windows ties a section to the file's
            // control area: a later rename or replacement of the file at that name does not change what it maps.
            NTSTATUS attach_file_storage(const syscall_context& c, section& section_entry, const guest_file& file)
            {
                const auto identity = file.get_identity();
                const auto info = file.stat();
                if (!identity || !info)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto stamp = section_view_manager::get_file_stamp(*info);
                const auto section_size = page_align_up(std::max(stamp.size, section_entry.maximum_size));
                if (!std::in_range<size_t>(section_size))
                {
                    return STATUS_NO_MEMORY;
                }

                const auto storage_size = static_cast<size_t>(section_size);
                auto& views = c.proc.section_views;
                auto storage = views.find_reusable_file_storage(*identity, stamp, storage_size);
                if (storage == 0)
                {
                    utils::shared_host_buffer memory{storage_size};
                    if (!read_file_range(file, 0, storage_bytes(memory, 0, stamp.size)))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                    storage = views.adopt_file_storage(std::move(memory), *identity, section_entry.file_name, stamp);
                }
                else
                {
                    if (const auto current_size = views.storage_size(storage); current_size < storage_size)
                    {
                        utils::shared_host_buffer larger{storage_size};
                        if (stamp.size > current_size &&
                            !read_file_range(file, current_size, storage_bytes(larger, current_size, stamp.size)))
                        {
                            return STATUS_INVALID_PARAMETER;
                        }
                        views.grow_storage(c.win_emu.memory, storage, std::move(larger));
                    }
                    views.add_reference(storage);
                }

                section_entry.view_storage_id = storage;
                return STATUS_SUCCESS;
            }

            NTSTATUS map_file_view_copy(const syscall_context& c, const section& section_entry, const data_view_range& range,
                                        const nt_memory_permission protection, const uint64_t highest_address, uint64_t& address)
            {
                const auto reserve_only = section_entry.allocation_attributes == SEC_RESERVE;
                std::span<const std::byte> data{};
                if (const auto* memory = c.proc.section_views.storage_memory(section_entry.view_storage_id);
                    memory && !reserve_only && range.offset < memory->size())
                {
                    data = {reinterpret_cast<const std::byte*>(memory->data()) + range.offset,
                            static_cast<size_t>(std::min(range.size, memory->size() - range.offset))};
                }

                const auto requested_address = address;
                if (requested_address != 0)
                {
                    address = c.win_emu.memory.allocate_memory(requested_address, static_cast<size_t>(range.size), protection, reserve_only,
                                                               memory_region_kind::file_section_view)
                                  ? requested_address
                                  : 0;
                }
                else
                {
                    address = c.win_emu.memory.allocate_memory(static_cast<size_t>(range.size), protection, reserve_only, 0,
                                                               memory_region_kind::file_section_view, highest_address);
                }

                if (address == 0)
                {
                    return requested_address != 0 ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY;
                }
                c.win_emu.memory.set_region_mapped_filename(address, section_entry.file_name);

                if (!data.empty())
                {
                    c.emu.write_memory(address, data.data(), data.size());
                }

                return STATUS_SUCCESS;
            }

            uint64_t map_file_storage_view(const syscall_context& c, const section& section_entry, const data_view_range& range,
                                           const ULONG view_protection, const nt_memory_permission protection,
                                           const uint64_t highest_address, const uint64_t requested_address)
            {
                auto& views = c.proc.section_views;
                if (!is_copy_on_write(view_protection))
                {
                    return views.map_view(c.win_emu.memory, section_entry.view_storage_id, range.offset, static_cast<size_t>(range.size),
                                          protection, highest_address, requested_address);
                }

                const auto& shared = *views.storage_memory(section_entry.view_storage_id);
                utils::shared_host_buffer copy{static_cast<size_t>(range.size)};
                std::memcpy(copy.data(), shared.data() + range.offset, static_cast<size_t>(range.size));

                const auto private_storage = views.adopt_private_copy(std::move(copy), section_entry.file_name);
                const auto release_private_storage = utils::finally([&] { views.release_storage(private_storage); });
                return views.map_view(c.win_emu.memory, private_storage, 0, static_cast<size_t>(range.size), protection, highest_address,
                                      requested_address);
            }

            NTSTATUS map_file_section_view(const syscall_context& c, const section& section_entry, const uint64_t offset,
                                           const ULONG view_protection, const ULONG allocation_type, const uint64_t highest_address,
                                           const emulator_object<uint64_t> base_address,
                                           const emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                           const emulator_object<LARGE_INTEGER> section_offset)
            {
                const auto allowed_protections =
                    get_compatible_view_protections(section_entry.section_page_protection) | page_protection_modifiers;
                if ((view_protection & ~allowed_protections) != 0)
                {
                    return STATUS_SECTION_PROTECTION;
                }

                const auto requested_size = view_size ? static_cast<uint64_t>(view_size.read()) : 0;
                const auto range = get_data_view_range(section_entry.maximum_size, offset, requested_size);
                if (!range)
                {
                    return STATUS_INVALID_VIEW_SIZE;
                }

                const auto protection = try_map_nt_to_emulator_protection(view_protection);
                if (!protection)
                {
                    return STATUS_INVALID_PAGE_PROTECTION;
                }

                auto address = align_down(base_address.read(), ALLOCATION_GRANULARITY);
                const auto requested_address = address;
                const auto replaces_placeholder = (allocation_type & MEM_REPLACE_PLACEHOLDER) != 0;
                const auto at_placeholder =
                    requested_address != 0 && c.win_emu.memory.get_region_kind(requested_address) == memory_region_kind::placeholder;
                if (replaces_placeholder != at_placeholder)
                {
                    return replaces_placeholder ? STATUS_INVALID_PARAMETER : STATUS_CONFLICTING_ADDRESSES;
                }

                if (c.win_emu.memory.can_alias_host_memory_anywhere() && section_entry.view_storage_id != 0)
                {
                    try
                    {
                        address = map_file_storage_view(c, section_entry, *range, view_protection, *protection, highest_address,
                                                        requested_address);
                    }
                    catch (const std::bad_alloc&)
                    {
                        return STATUS_NO_MEMORY;
                    }

                    if (address == 0)
                    {
                        return requested_address != 0 ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY;
                    }
                }
                else if (replaces_placeholder)
                {
                    return STATUS_NOT_SUPPORTED;
                }
                else if (const auto status = map_file_view_copy(c, section_entry, *range, *protection, highest_address, address);
                         status != STATUS_SUCCESS)
                {
                    return status;
                }

                if (view_size)
                {
                    view_size.write(range->size);
                }
                if (section_offset)
                {
                    section_offset.write(LARGE_INTEGER{.QuadPart = static_cast<int64_t>(range->offset)});
                }
                base_address.write(address);
                return STATUS_SUCCESS;
            }

            void release_pagefile_view(const syscall_context& c, const uint64_t backing)
            {
                for (auto& [_, section_entry] : c.proc.sections)
                {
                    if (section_entry.backing_address == backing)
                    {
                        if (section_entry.mapped_view_count > 0)
                        {
                            --section_entry.mapped_view_count;
                        }
                        return;
                    }
                }

                const auto orphan = c.proc.orphaned_section_backings.find(backing);
                if (orphan != c.proc.orphaned_section_backings.end() && --orphan->second == 0)
                {
                    c.proc.orphaned_section_backings.erase(orphan);
                    c.win_emu.memory.release_memory(backing, 0);
                }
            }

            std::optional<std::filesystem::path> get_mapped_file_identity(const syscall_context& c, const region_info& region,
                                                                          const uint64_t address)
            {
                if (const auto filename = c.win_emu.memory.get_region_mapped_filename(address))
                {
                    return module_manager::module_identity(windows_path{*filename});
                }

                if (region.kind == memory_region_kind::section_image)
                {
                    const auto* mod = c.win_emu.mod_manager.find_by_address(address);
                    if (mod && !mod->module_path.empty())
                    {
                        return module_manager::module_identity(mod->module_path);
                    }
                }

                return std::nullopt;
            }
        }

        NTSTATUS handle_NtCreateSection(const syscall_context& c, const emulator_object<handle> section_handle,
                                        const ACCESS_MASK desired_access,
                                        const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                        const emulator_object<ULARGE_INTEGER> maximum_size, const ULONG section_page_protection,
                                        const ULONG allocation_attributes, const handle file_handle)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            section s{};
            s.section_page_protection = section_page_protection;
            s.allocation_attributes = allocation_attributes;
            s.granted_access = section::map_generic_access(desired_access);

            const auto* file = c.proc.files.get(file_handle);
            if (file)
            {
                c.win_emu.callbacks.on_generic_access("Section for file", file->name);
                s.file_name = file->name;
            }

            if (object_attributes)
            {
                const auto attributes = object_attributes.read();
                s.inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
                if (attributes.ObjectName)
                {
                    auto name = read_unicode_string(c.emu, attributes.ObjectName);
                    c.win_emu.callbacks.on_generic_access("Section with name", name);
                    s.name = std::move(name);
                }
            }

            if (maximum_size)
            {
                maximum_size.access([&](ULARGE_INTEGER& large_int) {
                    large_int.QuadPart = page_align_up(large_int.QuadPart);
                    s.maximum_size = large_int.QuadPart;
                });
            }
            else if (!file)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (file && file->is_file() && s.maximum_size == 0 && !(allocation_attributes & SEC_IMAGE))
            {
                s.maximum_size = static_cast<uint64_t>(std::max<int64_t>(file->handle.size(), 0));
            }

            if (file && file->is_file() && s.maximum_size != 0 && !(allocation_attributes & SEC_IMAGE) &&
                allocation_attributes != SEC_RESERVE)
            {
                try
                {
                    if (const auto status = attach_file_storage(c, s, file->handle); status != STATUS_SUCCESS)
                    {
                        return status;
                    }
                }
                catch (const std::bad_alloc&)
                {
                    return STATUS_NO_MEMORY;
                }
            }

            // If this is an image section, parse PE headers
            if ((allocation_attributes & SEC_IMAGE) && !s.file_name.empty())
            {
                std::vector<std::byte> file_data;
                if (c.win_emu.file_sys.read_file(s.file_name, &file_data))
                {
                    if (const auto status = check_image(file_data); status != STATUS_SUCCESS)
                    {
                        return status;
                    }

                    s.cache_image_info_from_filedata(file_data);
                }
            }

            const auto h = c.proc.sections.store(std::move(s));
            section_handle.write(h);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCreateSectionEx(const syscall_context& c, const emulator_object<handle> section_handle,
                                          const ACCESS_MASK desired_access,
                                          const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                          const emulator_object<ULARGE_INTEGER> maximum_size, const ULONG section_page_protection,
                                          const ULONG allocation_attributes, const handle file_handle,
                                          const emulator_object<MEM_EXTENDED_PARAMETER64> extended_parameters,
                                          const ULONG extended_parameter_count)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (const auto status = validate_section_extended_parameters(c, extended_parameters, extended_parameter_count);
                status != STATUS_SUCCESS)
            {
                return status;
            }

            return handle_NtCreateSection(c, section_handle, desired_access, object_attributes, maximum_size, section_page_protection,
                                          allocation_attributes, file_handle);
        }

        NTSTATUS handle_NtOpenSection(const syscall_context& c, const emulator_object<handle> section_handle,
                                      const ACCESS_MASK /*desired_access*/,
                                      const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto attributes = object_attributes.read();

            auto filename = read_unicode_string(c.emu, attributes.ObjectName);
            auto filename_sv = std::u16string_view(filename);
            c.win_emu.callbacks.on_generic_access("Opening section", filename);

            if (utils::string::equals_ignore_case(filename_sv, u"\\Windows\\SharedSection"sv) ||
                utils::string::equals_ignore_case(filename_sv, u"\\Sessions\\1\\Windows\\SharedSection"sv))
            {
                constexpr auto shared_section_size = 0x10000;

                const auto address = c.win_emu.memory.allocate_memory(shared_section_size, memory_permission::read_write, false, 0,
                                                                      memory_region_kind::pagefile_section_view);
                if (!address)
                {
                    return STATUS_NO_MEMORY;
                }
                c.proc.shared_section_address = address;
                c.proc.shared_section_size = shared_section_size;

                section_handle.write(SHARED_SECTION);
                return STATUS_SUCCESS;
            }

            if (utils::string::equals_ignore_case(filename_sv, u"DBWIN_BUFFER"sv))
            {
                constexpr auto dbwin_buffer_section_size = 0x1000;

                const auto address = c.win_emu.memory.allocate_memory(dbwin_buffer_section_size, memory_permission::read_write, false, 0,
                                                                      memory_region_kind::pagefile_section_view);
                if (!address)
                {
                    return STATUS_NO_MEMORY;
                }
                c.proc.dbwin_buffer = address;
                c.proc.dbwin_buffer_size = dbwin_buffer_section_size;

                section_handle.write(DBWIN_BUFFER);
                return STATUS_SUCCESS;
            }

            if (utils::string::equals_ignore_case(filename_sv, u"windows_shell_global_counters"sv) ||
                utils::string::equals_ignore_case(filename_sv, u"\\Windows\\ThemeSection"sv) ||
                utils::string::equals_ignore_case(filename_sv, u"\\Sessions\\1\\Windows\\ThemeSection"sv) ||
                utils::string::equals_ignore_case(filename_sv, u"Global\\__ComCatalogCache__"sv) ||
                utils::string::equals_ignore_case(filename_sv, u"{00020000-0000-1005-8005-0000C06B5161}"sv) ||
                utils::string::equals_ignore_case(filename_sv, u"Global\\{00020000-0000-1005-8005-0000C06B5161}"sv))
            {
                return STATUS_NOT_SUPPORTED;
            }

            bool is_knowndll = (attributes.RootDirectory == KNOWN_DLLS32_DIRECTORY ||
                                utils::string::starts_with_ignore_case(filename_sv, u"\\KnownDlls32\\"sv)) ||
                               attributes.RootDirectory == KNOWN_DLLS_DIRECTORY ||
                               utils::string::starts_with_ignore_case(filename_sv, u"\\KnownDlls\\"sv);

            if (!is_knowndll && !attributes.RootDirectory && !filename_sv.starts_with(u'\\'))
            {
                return STATUS_OBJECT_PATH_SYNTAX_BAD;
            }

            if (is_knowndll)
            {
                bool is_knowndll32 = attributes.RootDirectory == KNOWN_DLLS32_DIRECTORY ||
                                     utils::string::starts_with_ignore_case(filename_sv, u"\\KnownDlls32\\"sv);

                std::u16string knowndll_name = filename;

                if (utils::string::starts_with_ignore_case(filename_sv, u"\\KnownDlls32\\"sv))
                {
                    knowndll_name = filename.substr(13, filename.length() - 13);
                }

                else if (utils::string::starts_with_ignore_case(filename_sv, u"\\KnownDlls\\"sv))
                {
                    knowndll_name = filename.substr(11, filename.length() - 11);
                }

                auto section = c.win_emu.process.get_knowndll_section_by_name(knowndll_name, is_knowndll32);
                if (!section.has_value())
                {
                    return STATUS_OBJECT_NAME_NOT_FOUND;
                }

                section->inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
                section_handle.write(c.proc.sections.store(std::move(*section)));
                return STATUS_SUCCESS;
            }

            if (attributes.RootDirectory && attributes.RootDirectory != BASE_NAMED_OBJECTS_DIRECTORY)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            for (auto& [handle, section] : c.proc.sections)
            {
                if (!section.name.empty() && utils::string::equals_ignore_case(section.name, filename))
                {
                    section_handle.write(c.proc.sections.open_by_index(handle, get_handle_attributes(object_attributes)));
                    return STATUS_SUCCESS;
                }
            }

            return STATUS_OBJECT_NAME_NOT_FOUND;
        }

        NTSTATUS handle_NtMapViewOfSection(const syscall_context& c, const handle section_handle, const handle process_handle,
                                           const emulator_object<uint64_t> base_address,
                                           const EMULATOR_CAST(EmulatorTraits<Emu64>::ULONG_PTR, ULONG_PTR) zero_bits,
                                           const EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T) /*commit_size*/,
                                           const emulator_object<LARGE_INTEGER> section_offset,
                                           const emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                           const SECTION_INHERIT /*inherit_disposition*/, const ULONG allocation_type,
                                           const ULONG win32_protect)
        {
            if (!c.proc.is_current_process_handle(process_handle))
            {
                return STATUS_INVALID_HANDLE;
            }

            if (section_handle == SHARED_SECTION)
            {
                const auto shared_section_size = c.proc.shared_section_size;
                const auto address = c.proc.shared_section_address;

                const auto windows_dir =
                    c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return std::u16string{kusd.NtSystemRoot.arr}; });

                uint64_t obj_address{};
                if (const auto status =
                        initialize_shared_section_base_static_server_data_mapping(c, address, shared_section_size, obj_address);
                    !NT_SUCCESS(status))
                {
                    return status;
                }

                initialize_shared_section_base_static_server_data_paths(c, obj_address, windows_dir);

                if (view_size)
                {
                    view_size.write(shared_section_size);
                }

                base_address.write(address);

                return STATUS_SUCCESS;
            }

            if (section_handle == DBWIN_BUFFER)
            {
                const auto dbwin_buffer_section_size = c.proc.dbwin_buffer_size;
                const auto address = c.proc.dbwin_buffer;

                if (view_size)
                {
                    view_size.write(dbwin_buffer_section_size);
                }

                base_address.write(address);

                return STATUS_SUCCESS;
            }

            auto* section_entry = c.proc.sections.get(section_handle);
            if (!section_entry)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (section_entry->is_image())
            {
                if (const auto status = check_zero_bits_of_section(zero_bits); status != STATUS_SUCCESS)
                {
                    return status;
                }
                if (base_address.read() > highest_address_for_zero_bits(zero_bits))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const auto file_path = module_manager::module_identity(section_entry->file_name);
                uint64_t relocation_base{};
                uint64_t existing_image_base{};
                for (const auto& loaded_module : c.win_emu.mod_manager.modules() | std::views::values)
                {
                    if (loaded_module.path != file_path)
                    {
                        continue;
                    }
                    if (!existing_image_base)
                    {
                        existing_image_base = loaded_module.image_base;
                    }
                    if (loader_list_contains_image(c, loaded_module))
                    {
                        relocation_base = loaded_module.image_base;
                        existing_image_base = loaded_module.image_base;
                        break;
                    }
                }

                const auto highest_address = highest_address_for_zero_bits(zero_bits);
                NTSTATUS mapping_status{};
                const auto* binary = c.win_emu.mod_manager.map_module(section_entry->file_name, c.win_emu.log, false, true, relocation_base,
                                                                      highest_address, &mapping_status);
                if (!binary)
                {
                    return mapping_status;
                }

                std::u16string wide_name(binary->name.begin(), binary->name.end());
                section_entry->name = utils::string::to_lower_consume(wide_name);

                if (view_size.value())
                {
                    view_size.write(binary->size_of_image);
                }

                base_address.write(binary->image_base);

                // Should return STATUS_IMAGE_MACHINE_TYPE_MISMATCH if a 64-bit process tried to map a 32-bit PE.
                if (!c.win_emu.process.is_wow64_process && binary->machine == IMAGE_FILE_MACHINE_I386)
                {
                    return STATUS_IMAGE_MACHINE_TYPE_MISMATCH;
                }

                return existing_image_base && existing_image_base != binary->image_base ? STATUS_IMAGE_NOT_AT_BASE : mapping_status;
            }

            int64_t offset = 0;
            if (section_offset)
            {
                offset = section_offset.read().QuadPart;
                offset = std::max<int64_t>(offset, 0);
            }

            const auto protection = map_nt_to_emulator_protection(section_entry->section_page_protection);
            // Views of host-backed sections otherwise go above 4 GiB, where 32-bit code cannot reach them.
            const auto highest_address = std::min(highest_address_for_zero_bits(zero_bits), c.win_emu.highest_user_address());

            if (section_entry->file_name.empty())
            {
                const auto backing_size = static_cast<size_t>(page_align_up(section_entry->maximum_size));
                if (backing_size == 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                try
                {
                    c.proc.section_view_storage(*section_entry, c.win_emu.memory.can_alias_host_memory_anywhere(),
                                                c.win_emu.processes() != nullptr);
                }
                catch (const std::bad_alloc&)
                {
                    return STATUS_NO_MEMORY;
                }

                if (section_entry->view_storage_id != 0)
                {
                    return map_section_storage_view(c, *section_entry, static_cast<uint64_t>(offset), protection, highest_address,
                                                    base_address, view_size, allocation_type);
                }

                // Without host memory that can be aliased anywhere, all views share ONE persistent guest backing
                // (view = backing + offset), which keeps them coherent at the cost of address space.
                if (section_entry->backing_address == 0)
                {
                    const auto reserve_only = section_entry->allocation_attributes == SEC_RESERVE;
                    const auto backing = c.win_emu.memory.allocate_memory(backing_size, protection, reserve_only, 0,
                                                                          memory_region_kind::pagefile_section_view, highest_address);
                    if (!backing)
                    {
                        return STATUS_NO_MEMORY;
                    }
                    section_entry->backing_address = backing;
                }

                // Every view shares the one backing, so a caller whose pointers cannot reach it gets no view at all.
                if (section_entry->backing_address + backing_size - 1 > highest_address)
                {
                    return STATUS_NO_MEMORY;
                }

                const auto aligned_offset = page_align_down(static_cast<uint64_t>(offset));
                if (aligned_offset >= backing_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (view_size)
                {
                    view_size.write(backing_size - aligned_offset);
                }
                base_address.write(section_entry->backing_address + aligned_offset);
                ++section_entry->mapped_view_count;
                return STATUS_SUCCESS;
            }

            return map_file_section_view(c, *section_entry, static_cast<uint64_t>(offset), win32_protect, allocation_type, highest_address,
                                         base_address, view_size, section_offset);
        }

        NTSTATUS handle_NtMapViewOfSectionEx(const syscall_context& c, const handle section_handle, const handle process_handle,
                                             const emulator_object<uint64_t> base_address,
                                             const emulator_object<LARGE_INTEGER> section_offset,
                                             const emulator_object<EMULATOR_CAST(EmulatorTraits<Emu64>::SIZE_T, SIZE_T)> view_size,
                                             const ULONG allocation_type, const ULONG page_protection,
                                             const uint64_t extended_parameters, // PMEM_EXTENDED_PARAMETER
                                             const ULONG extended_parameter_count)
        {
            struct ExtendedParamsInfo
            {
                uint64_t numa_node = 0;
                uint64_t lowest_address = 0;
                uint64_t highest_address = UINT64_MAX;
                uint64_t alignment = 0;
                uint32_t attribute_flags = 0;
                uint16_t image_machine = IMAGE_FILE_MACHINE_UNKNOWN;
                bool has_address_requirements = false;
                bool has_numa_node = false;
                bool has_attributes = false;
                bool has_image_machine = false;
            } ext_info;

            if (extended_parameters && extended_parameter_count > 0)
            {
                for (ULONG i = 0; i < extended_parameter_count; i++)
                {
                    const auto param_addr = extended_parameters + (i * sizeof(MEM_EXTENDED_PARAMETER64));
                    MEM_EXTENDED_PARAMETER64 param{};

                    if (!c.emu.try_read_memory(param_addr, &param, sizeof(param)))
                    {
                        c.win_emu.log.error("NtMapViewOfSectionEx: Failed to read extended parameter %u\n", static_cast<uint32_t>(i));
                        return STATUS_INVALID_PARAMETER;
                    }

                    const auto param_type = static_cast<MEM_EXTENDED_PARAMETER_TYPE>(param.Type & 0xFF);

                    switch (param_type)
                    {
                    case MemExtendedParameterAddressRequirements: {
                        MEM_ADDRESS_REQUIREMENTS64 addr_req{};
                        if (!c.emu.try_read_memory(param.Pointer, &addr_req, sizeof(addr_req)))
                        {
                            c.win_emu.log.error("NtMapViewOfSectionEx: Failed to read address requirements\n");
                            return STATUS_INVALID_PARAMETER;
                        }

                        ext_info.lowest_address = addr_req.LowestStartingAddress;
                        ext_info.highest_address = addr_req.HighestEndingAddress;
                        ext_info.alignment = addr_req.Alignment;
                        ext_info.has_address_requirements = true;
                    }
                    break;

                    case MemExtendedParameterNumaNode:
                        ext_info.numa_node = param.ULong64;
                        ext_info.has_numa_node = true;
                        break;

                    case MemExtendedParameterAttributeFlags:
                        ext_info.attribute_flags = static_cast<uint32_t>(param.ULong64);
                        ext_info.has_attributes = true;
                        break;

                    case MemExtendedParameterImageMachine:
                        ext_info.image_machine = static_cast<uint16_t>(param.ULong);
                        ext_info.has_image_machine = true;
                        break;

                    case MemExtendedParameterPartitionHandle:
                        break;

                    case MemExtendedParameterUserPhysicalHandle:
                        break;

                    default:
                        c.win_emu.log.warn("NtMapViewOfSectionEx: Unknown extended parameter type: %u\n", param_type);
                        break;
                    }
                }

                // Store extended parameters info in process context for other syscalls to use
                // This allows NtAllocateVirtualMemoryEx and other functions to access the same info
                c.proc.last_extended_params_numa_node = ext_info.numa_node;
                c.proc.last_extended_params_attributes = ext_info.attribute_flags;
            }

            if (ext_info.has_numa_node)
            {
                c.proc.last_extended_params_numa_node = ext_info.numa_node;
            }
            if (ext_info.has_attributes)
            {
                c.proc.last_extended_params_attributes = ext_info.attribute_flags;
            }
            if (ext_info.has_image_machine)
            {
                c.proc.last_extended_params_image_machine = ext_info.image_machine;
            }

            return handle_NtMapViewOfSection(c, section_handle, process_handle, base_address,
                                             0,                // zero_bits (not in Ex)
                                             0,                // commit_size (not in Ex)
                                             section_offset,   // section_offset
                                             view_size,        // view_size
                                             ViewUnmap,        // inherit_disposition (default)
                                             allocation_type,  // allocation_type
                                             page_protection); // page_protection

            // Note: In a full WOW64 implementation, we would check for Wow64Transition export here
        }

        NTSTATUS handle_NtUnmapViewOfSection(const syscall_context& c, const handle process_handle, const uint64_t base_address)
        {
            if (!c.proc.is_current_process_handle(process_handle))
            {
                return STATUS_NOT_SUPPORTED;
            }

            if (!base_address)
            {
                return STATUS_NOT_MAPPED_VIEW;
            }

            if (c.proc.shared_section_address && base_address >= c.proc.shared_section_address &&
                base_address < c.proc.shared_section_address + c.proc.shared_section_size)
            {
                const auto address = c.proc.shared_section_address;
                c.proc.shared_section_address = 0;
                c.win_emu.memory.release_memory(address, static_cast<size_t>(c.proc.shared_section_size));
                return STATUS_SUCCESS;
            }

            if (c.proc.dbwin_buffer && is_within_start_and_length(base_address, c.proc.dbwin_buffer, c.proc.dbwin_buffer_size))
            {
                const auto address = c.proc.dbwin_buffer;
                c.proc.dbwin_buffer = 0;
                c.win_emu.memory.release_memory(address, static_cast<size_t>(c.proc.dbwin_buffer_size));
                return STATUS_SUCCESS;
            }

            if (c.proc.section_views.unmap_view(c.win_emu.memory, base_address))
            {
                return STATUS_SUCCESS;
            }

            const auto* mod = c.win_emu.mod_manager.find_by_address(base_address);
            if (mod != nullptr)
            {
                if (c.win_emu.mod_manager.unmap(mod->image_base))
                {
                    return STATUS_SUCCESS;
                }

                return STATUS_INVALID_PARAMETER;
            }

            const auto region_info = c.win_emu.memory.get_region_info(base_address);
            if (region_info.is_reserved && memory_region_policy::is_section_kind(region_info.kind))
            {
                // A pagefile section keeps one persistent backing shared by every view, so unmapping a view
                // must not free it (other views and open section handles may still reference it); it is released
                // once the last section handle is closed and the last view is unmapped.
                if (region_info.kind == memory_region_kind::pagefile_section_view)
                {
                    release_pagefile_view(c, region_info.allocation_base);
                    return STATUS_SUCCESS;
                }

                if (c.win_emu.memory.release_memory(region_info.allocation_base, 0))
                {
                    return STATUS_SUCCESS;
                }
            }

            return STATUS_NOT_MAPPED_VIEW;
        }

        NTSTATUS handle_NtUnmapViewOfSectionEx(const syscall_context& c, const handle process_handle, const uint64_t base_address,
                                               const ULONG flags)
        {
            if (flags & ~(MEM_UNMAP_WITH_TRANSIENT_BOOST | MEM_PRESERVE_PLACEHOLDER))
            {
                return STATUS_INVALID_PARAMETER_3;
            }

            if ((flags & MEM_PRESERVE_PLACEHOLDER) != 0 && c.proc.is_current_process_handle(process_handle) &&
                c.proc.section_views.contains(base_address, 1))
            {
                return c.proc.section_views.unmap_view(c.win_emu.memory, base_address, true) ? STATUS_SUCCESS : STATUS_NOT_MAPPED_VIEW;
            }

            return handle_NtUnmapViewOfSection(c, process_handle, base_address);
        }

        NTSTATUS handle_NtAreMappedFilesTheSame(const syscall_context& c, const uint64_t file1_mapped_as_an_image,
                                                const uint64_t file2_mapped_as_file)
        {
            const auto first = c.win_emu.memory.get_region_info(file1_mapped_as_an_image);
            const auto second = c.win_emu.memory.get_region_info(file2_mapped_as_file);
            if (!first.is_reserved || !second.is_reserved)
            {
                return STATUS_INVALID_ADDRESS;
            }

            if (first.allocation_base == second.allocation_base)
            {
                return STATUS_SUCCESS;
            }

            const auto first_file = get_mapped_file_identity(c, first, file1_mapped_as_an_image);
            const auto second_file = get_mapped_file_identity(c, second, file2_mapped_as_file);
            if (!first_file || !second_file)
            {
                return STATUS_CONFLICTING_ADDRESSES;
            }

            if (first.kind == memory_region_kind::section_image && *first_file == *second_file)
            {
                return STATUS_SUCCESS;
            }

            return STATUS_NOT_SAME_DEVICE;
        }

        NTSTATUS handle_NtQuerySection(const syscall_context& c, const handle section_handle,
                                       const SECTION_INFORMATION_CLASS section_information_class, const uint64_t section_information,
                                       const EmulatorTraits<Emu64>::SIZE_T section_information_length,
                                       const emulator_object<EmulatorTraits<Emu64>::SIZE_T> result_length)
        {
            // Check if section handle is valid
            auto* section_entry = c.proc.sections.get(section_handle);

            // Handle special sections
            if (section_handle == SHARED_SECTION || section_handle == DBWIN_BUFFER)
            {
                // These special sections don't support querying
                return STATUS_INVALID_HANDLE;
            }

            if (!section_entry)
            {
                return STATUS_INVALID_HANDLE;
            }

            switch (section_information_class)
            {
            case SECTION_INFORMATION_CLASS::SectionBasicInformation: {
                // Check buffer size
                if (section_information_length < sizeof(SECTION_BASIC_INFORMATION<EmulatorTraits<Emu64>>))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                SECTION_BASIC_INFORMATION<EmulatorTraits<Emu64>> info{};

                // BaseAddress - typically NULL unless SEC_BASED is used
                info.BaseAddress = 0;

                // Attributes - combine the SEC_ flags
                info.Attributes = section_entry->allocation_attributes;

                // If it's an image section, ensure SEC_IMAGE is set
                if (section_entry->is_image())
                {
                    info.Attributes |= SEC_IMAGE;
                }

                // If it's file-backed, ensure SEC_FILE is set
                if (!section_entry->file_name.empty())
                {
                    info.Attributes |= SEC_FILE;
                }

                // Size - maximum size of the section
                info.Size.QuadPart = static_cast<LONGLONG>(section_entry->maximum_size);

                // Write the structure to user buffer
                c.emu.write_memory(section_information, &info, sizeof(info));

                // Set return length if requested
                if (result_length)
                {
                    result_length.write(sizeof(SECTION_BASIC_INFORMATION<EmulatorTraits<Emu64>>));
                }

                return STATUS_SUCCESS;
            }

            case SECTION_INFORMATION_CLASS::SectionImageInformation: {
                // Check buffer size
                if (section_information_length < sizeof(SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>>))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                // Only image sections support this query
                if (!section_entry->is_image())
                {
                    return STATUS_SECTION_NOT_IMAGE;
                }

                SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>> info{};

                // First check if we have cached PE information
                if (section_entry->cached_image_info.has_value())
                {
                    const auto& cached = section_entry->cached_image_info.value();

                    // TransferAddress - entry point address (image base + RVA)
                    info.TransferAddress = static_cast<std::uint64_t>(cached.image_base + cached.entry_point_rva);

                    // Machine type
                    info.Machine = static_cast<PEMachineType>(cached.machine);

                    // Subsystem information
                    info.SubSystemType = cached.subsystem;
                    info.SubSystemMajorVersion = cached.subsystem_major_version;
                    info.SubSystemMinorVersion = cached.subsystem_minor_version;

                    // Stack sizes
                    info.MaximumStackSize = cached.size_of_stack_reserve;
                    info.CommittedStackSize = cached.size_of_stack_commit;

                    // Image characteristics
                    info.ImageCharacteristics = cached.image_characteristics;
                    info.DllCharacteristics = cached.dll_characteristics;

                    // Image contains code
                    info.ImageContainsCode = cached.has_code ? TRUE : FALSE;

                    // Image flags
                    info.ImageMappedFlat = 1;
                    info.ImageDynamicallyRelocated = (cached.dll_characteristics & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) ? 1 : 0;

                    // Other fields
                    info.ZeroBits = 0;
                    info.LoaderFlags = cached.loader_flags;
                    info.CheckSum = cached.checksum;
                    info.ImageFileSize = static_cast<ULONG>(section_entry->maximum_size);
                }
                else
                {
                    // Try to get the mapped module to extract PE information
                    // Convert u16string to string for find_by_name
                    std::string narrow_name;
                    if (!section_entry->name.empty())
                    {
                        narrow_name = u16_to_u8(section_entry->name);
                    }
                    else if (!section_entry->file_name.empty())
                    {
                        narrow_name = u16_to_u8(section_entry->file_name);
                    }

                    const mapped_module* module = nullptr;
                    if (!narrow_name.empty())
                    {
                        module = c.win_emu.mod_manager.find_by_name(narrow_name);
                    }

                    if (module)
                    {
                        // TransferAddress - entry point address
                        info.TransferAddress = static_cast<std::uint64_t>(module->entry_point);

                        // Machine type and other fields would need to be extracted from PE headers
                        // For now, set reasonable defaults for x64
                        info.Machine = PEMachineType::AMD64;
                        info.SubSystemType = 3; // IMAGE_SUBSYSTEM_WINDOWS_CUI
                        info.SubSystemMajorVersion = 10;
                        info.SubSystemMinorVersion = 0;

                        // Stack sizes - typical defaults
                        info.MaximumStackSize = 0x100000;  // 1MB
                        info.CommittedStackSize = 0x10000; // 64KB

                        // Image characteristics
                        info.ImageCharacteristics = 0x0022; // IMAGE_FILE_EXECUTABLE_IMAGE | IMAGE_FILE_LARGE_ADDRESS_AWARE
                        info.DllCharacteristics = 0x8160;   // Common DLL characteristics including ASLR and DEP

                        // Check if it's a DLL
                        if (section_entry->name.find(u".dll") != std::u16string::npos)
                        {
                            info.ImageCharacteristics |= IMAGE_FILE_DLL;
                        }

                        // Image contains code
                        info.ImageContainsCode = TRUE;

                        // Image flags
                        info.ImageMappedFlat = 1;
                        info.ImageDynamicallyRelocated = 1; // ASLR enabled

                        // File size
                        info.ImageFileSize = static_cast<ULONG>(module->size_of_image);

                        // Other fields
                        info.ZeroBits = 0;
                        info.LoaderFlags = 0;
                        info.CheckSum = 0;
                    }
                    else
                    {
                        // If module is not mapped yet and no cached info, return minimal information
                        info.Machine = PEMachineType::AMD64;
                        info.SubSystemType = 3;
                        info.SubSystemMajorVersion = 10;
                        info.SubSystemMinorVersion = 0;
                        info.MaximumStackSize = 0x100000;
                        info.CommittedStackSize = 0x10000;
                        info.ImageCharacteristics = 0x0022;
                        info.DllCharacteristics = 0x8160;
                        info.ImageContainsCode = TRUE;
                        info.ImageMappedFlat = 1;
                        info.ImageDynamicallyRelocated = 1;
                        info.ImageFileSize = static_cast<ULONG>(section_entry->maximum_size);
                    }
                }

                // Write the structure to user buffer
                c.emu.write_memory(section_information, &info, sizeof(info));

                // Set return length if requested
                if (result_length)
                {
                    result_length.write(sizeof(SECTION_IMAGE_INFORMATION<EmulatorTraits<Emu64>>));
                }

                return STATUS_SUCCESS;
            }

            case SECTION_INFORMATION_CLASS::SectionRelocationInformation:
            case SECTION_INFORMATION_CLASS::SectionOriginalBaseInformation:
                if (section_information_length < sizeof(EmulatorTraits<Emu64>::ULONG_PTR))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (!section_entry->is_image())
                {
                    return STATUS_SECTION_NOT_IMAGE;
                }

                return STATUS_NOT_SUPPORTED;

            default:
                return STATUS_INVALID_INFO_CLASS;
            }
        }
    }

} // namespace sogen
