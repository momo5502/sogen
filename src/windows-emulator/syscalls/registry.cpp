#include "../std_include.hpp"
#include "../syscall_dispatcher.hpp"
#include "../cpu_context.hpp"
#include "../emulator_utils.hpp"
#include "../syscall_utils.hpp"

namespace sogen
{

    namespace syscalls
    {
        namespace
        {
            // Keys are stored in canonical lower case, but Windows reports a key's name as it was created. Activating a WinRT
            // class fails when combase reads its class key's name back in lower case.
            std::u16string get_key_name(windows_emulator& win_emu, const registry_key& key)
            {
                const auto& path = key.path.get();
                auto name = path.filename().u16string();
                if (name.empty())
                {
                    return key.hive.get().filename().u16string();
                }

                const auto parent = win_emu.registry.get_key(utils::path_key{key.hive.get() / path.parent_path()});
                if (!parent)
                {
                    return name;
                }

                const auto lower_name = utils::string::to_lower(name);
                for (size_t index = 0; index < win_emu.registry.get_sub_key_count(*parent); ++index)
                {
                    const auto sub_key_name = win_emu.registry.get_sub_key_name(*parent, index);
                    if (!sub_key_name)
                    {
                        continue;
                    }

                    auto display_name = u8_to_u16(*sub_key_name);
                    if (utils::string::to_lower(display_name) == lower_name)
                    {
                        return display_name;
                    }
                }

                return name;
            }

            // Windows copies only whole characters and zeroes an odd trailing byte instead of writing half a character.
            void write_truncated_name(const syscall_context& c, const uint64_t address, const std::u16string_view name,
                                      const size_t available_size)
            {
                const auto whole_characters_size = available_size & ~size_t{1};
                if (whole_characters_size > 0)
                {
                    c.emu.write_memory(address, name.data(), whole_characters_size);
                }

                if (available_size != whole_characters_size)
                {
                    c.emu.set_memory(address + whole_characters_size, 0, 1);
                }
            }

            NTSTATUS write_key_node_information(const syscall_context& c, const uint64_t key_information, const ULONG length,
                                                const emulator_object<ULONG> result_length, const std::u16string_view name,
                                                const std::span<const std::byte> class_name)
            {
                constexpr auto header_size = offsetof(KEY_NODE_INFORMATION, Name);
                const auto name_size = name.size() * sizeof(char16_t);
                const auto name_end = header_size + name_size;
                const auto class_offset = static_cast<size_t>(align_up(name_end, sizeof(ULONG)));
                const auto required_size = class_name.empty() ? name_end : class_offset + class_name.size();
                result_length.write(static_cast<ULONG>(required_size));

                if (header_size > length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                KEY_NODE_INFORMATION info{};
                info.ClassOffset = class_name.empty() ? 0xFFFFFFFFu : static_cast<ULONG>(class_offset);
                info.ClassLength = static_cast<ULONG>(class_name.size());
                info.NameLength = static_cast<ULONG>(name_size);
                c.emu.write_memory(key_information, &info, header_size);

                if (name_end > length)
                {
                    write_truncated_name(c, key_information + header_size, name, length - header_size);
                    return STATUS_BUFFER_OVERFLOW;
                }

                if (!name.empty())
                {
                    c.emu.write_memory(key_information + header_size, name.data(), name_size);
                }

                if (class_name.empty())
                {
                    return STATUS_SUCCESS;
                }

                if (const auto padding_size = std::min<size_t>(class_offset, length) - name_end; padding_size > 0)
                {
                    c.emu.set_memory(key_information + name_end, 0, padding_size);
                }

                if (length > class_offset)
                {
                    c.emu.write_memory(key_information + class_offset, class_name.data(),
                                       std::min<size_t>(class_name.size(), length - class_offset));
                }

                return required_size > length ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
            }

            NTSTATUS validate_key(const syscall_context& c, const registry_key* key)
            {
                if (!key)
                {
                    return STATUS_INVALID_HANDLE;
                }

                if (!c.win_emu.registry.key_exists(*key))
                {
                    return STATUS_KEY_DELETED;
                }

                return STATUS_SUCCESS;
            }

            std::u16string_view get_value_name_u16(const registry_value& value, std::u16string& storage)
            {
                if (!value.name_u16.empty() || value.name.empty())
                {
                    return value.name_u16;
                }

                storage = u8_to_u16(value.name);
                return storage;
            }
        }

        NTSTATUS handle_NtOpenKey(const syscall_context& c, const emulator_object<handle> key_handle, const ACCESS_MASK /*desired_access*/,
                                  const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto attributes = object_attributes.read();
            auto key = read_unicode_string(c.emu, attributes.ObjectName);

            const registry_key* parent_handle = nullptr;
            std::u16string relative_key{};
            if (attributes.RootDirectory)
            {
                parent_handle = c.proc.registry_keys.get(attributes.RootDirectory);
                if (const auto status = validate_key(c, parent_handle); status != STATUS_SUCCESS)
                {
                    return status;
                }

                relative_key = std::move(key);
                if (c.win_emu.callbacks.on_generic_access)
                {
                    auto full_path = (parent_handle->hive.get() / parent_handle->path.get() / relative_key).u16string();
                    std::ranges::replace(full_path, u'/', u'\\');
                    c.win_emu.callbacks.on_generic_access("Registry key", full_path);
                }
            }
            else if (c.win_emu.callbacks.on_generic_access)
            {
                c.win_emu.callbacks.on_generic_access("Registry key", key);
            }

            auto entry = parent_handle ? c.win_emu.registry.get_sub_key(*parent_handle, relative_key) : c.win_emu.registry.get_key({key});
            if (!entry.has_value())
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            entry->inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
            const auto handle = c.proc.registry_keys.store(std::move(entry.value()));
            key_handle.write(handle);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtOpenKeyEx(const syscall_context& c, const emulator_object<handle> key_handle, const ACCESS_MASK desired_access,
                                    const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                    ULONG /*open_options*/)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            return handle_NtOpenKey(c, key_handle, desired_access, object_attributes);
        }

        NTSTATUS handle_NtQueryKey(const syscall_context& c, const handle key_handle, const KEY_INFORMATION_CLASS key_information_class,
                                   const uint64_t key_information, const ULONG length, const emulator_object<ULONG> result_length)
        {
            // Windows refuses an out-of-range key or value query class with STATUS_INVALID_PARAMETER, before the handle.
            if (static_cast<uint32_t>(key_information_class) >= MaxKeyInfoClass)
            {
                c.win_emu.log.error("Unsupported NtQueryKey info class: 0x%X\n", static_cast<uint32_t>(key_information_class));
                return STATUS_INVALID_PARAMETER;
            }

            const auto* key = c.proc.registry_keys.get(key_handle);
            if (!key)
            {
                return STATUS_INVALID_HANDLE;
            }

            // Handle tags belong to the handle, so Windows still reports them after the key is deleted.
            if (key_information_class != KeyHandleTagsInformation && !c.win_emu.registry.key_exists(*key))
            {
                return STATUS_KEY_DELETED;
            }

            const auto get_maximum_lengths = [&] {
                ULONG max_sub_key_name_length{};
                ULONG max_value_name_length{};
                ULONG max_value_data_length{};
                for (size_t index = 0; index < c.win_emu.registry.get_sub_key_count(*key); ++index)
                {
                    const auto name = c.win_emu.registry.get_sub_key_name(*key, index);
                    if (name)
                    {
                        max_sub_key_name_length =
                            std::max(max_sub_key_name_length, static_cast<ULONG>(u8_to_u16(*name).size() * sizeof(char16_t)));
                    }
                }
                std::u16string value_name_storage{};
                c.win_emu.registry.for_each_value(*key, [&](const registry_value& value) {
                    const auto value_name_u16 = get_value_name_u16(value, value_name_storage);
                    max_value_name_length = std::max(max_value_name_length, static_cast<ULONG>(value_name_u16.size() * sizeof(char16_t)));
                    max_value_data_length = std::max(max_value_data_length, static_cast<ULONG>(value.data.size()));
                    return true;
                });
                return std::tuple{max_sub_key_name_length, max_value_name_length, max_value_data_length};
            };

            if (key_information_class == KeyBasicInformation)
            {
                const auto key_name = get_key_name(c.win_emu, *key);

                const auto required_size = offsetof(KEY_BASIC_INFORMATION, Name) + (key_name.size() * 2);
                result_length.write(static_cast<ULONG>(required_size));

                if (required_size > length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                KEY_BASIC_INFORMATION info{};
                info.LastWriteTime.QuadPart = 0;
                info.TitleIndex = 0;
                info.NameLength = static_cast<ULONG>(key_name.size() * 2);

                c.emu.write_memory(key_information, &info, offsetof(KEY_BASIC_INFORMATION, Name));
                if (!key_name.empty())
                {
                    c.emu.write_memory(key_information + offsetof(KEY_BASIC_INFORMATION, Name), key_name.data(), info.NameLength);
                }

                return STATUS_SUCCESS;
            }

            if (key_information_class == KeyNodeInformation)
            {
                return write_key_node_information(c, key_information, length, result_length, get_key_name(c.win_emu, *key),
                                                  c.win_emu.registry.get_class_name(*key));
            }

            if (key_information_class == KeyNameInformation)
            {
                auto key_name = (key->hive.get() / key->path.get()).u16string();
                std::ranges::replace(key_name, u'/', u'\\');

                while (key_name.ends_with(u'\\'))
                {
                    key_name.pop_back();
                }

                std::ranges::transform(key_name, key_name.begin(), std::towupper);

                const auto required_size = sizeof(KEY_NAME_INFORMATION) + (key_name.size() * 2) - 1;
                result_length.write(static_cast<ULONG>(required_size));

                if (required_size > length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                KEY_NAME_INFORMATION info{};
                info.NameLength = static_cast<ULONG>(key_name.size() * 2);

                const emulator_object<KEY_NAME_INFORMATION> info_obj{c.emu, key_information};
                info_obj.write(info);

                c.emu.write_memory(key_information + offsetof(KEY_NAME_INFORMATION, Name), key_name.data(), info.NameLength);

                return STATUS_SUCCESS;
            }

            if (key_information_class == KeyFullInformation)
            {
                constexpr auto header_size = offsetof(KEY_FULL_INFORMATION, Class);
                const auto class_name = c.win_emu.registry.get_class_name(*key);
                const auto required_size = header_size + class_name.size();
                result_length.write(static_cast<ULONG>(required_size));

                if (header_size > length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                KEY_FULL_INFORMATION info{};
                const auto [max_sub_key_name_length, max_value_name_length, max_value_data_length] = get_maximum_lengths();
                info.ClassOffset = class_name.empty() ? 0xFFFFFFFFu : static_cast<ULONG>(header_size);
                info.ClassLength = static_cast<ULONG>(class_name.size());
                info.MaxClassLength = c.win_emu.registry.get_max_sub_key_class_length(*key);
                info.SubKeys = static_cast<ULONG>(c.win_emu.registry.get_sub_key_count(*key));
                info.Values = static_cast<ULONG>(c.win_emu.registry.get_value_count(*key));
                info.MaxNameLength = max_sub_key_name_length;
                info.MaxValueNameLength = max_value_name_length;
                info.MaxValueDataLength = max_value_data_length;

                c.emu.write_memory(key_information, &info, header_size);

                const auto written_class_size = std::min(class_name.size(), static_cast<size_t>(length) - header_size);
                if (written_class_size > 0)
                {
                    c.emu.write_memory(key_information + header_size, class_name.data(), written_class_size);
                }

                return required_size > length ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
            }

            if (key_information_class == KeyCachedInformation)
            {
                auto key_name = (key->hive.get() / key->path.get()).u16string();
                std::ranges::replace(key_name, u'/', u'\\');

                while (key_name.ends_with(u'\\'))
                {
                    key_name.pop_back();
                }

                constexpr auto required_size = sizeof(KEY_CACHED_INFORMATION);
                result_length.write(required_size);

                if (required_size > length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                KEY_CACHED_INFORMATION info{};
                const auto [max_sub_key_name_length, max_value_name_length, max_value_data_length] = get_maximum_lengths();
                info.SubKeys = static_cast<ULONG>(c.win_emu.registry.get_sub_key_count(*key));
                info.Values = static_cast<ULONG>(c.win_emu.registry.get_value_count(*key));
                info.NameLength = static_cast<ULONG>(key_name.size() * 2);
                info.MaxValueDataLen = max_value_data_length;
                info.MaxValueNameLen = max_value_name_length;
                info.MaxNameLen = max_sub_key_name_length;

                c.emu.write_memory(key_information, info);
                return STATUS_SUCCESS;
            }

            if (key_information_class == KeyHandleTagsInformation)
            {
                constexpr auto required_size = sizeof(KEY_HANDLE_TAGS_INFORMATION);
                result_length.write(required_size);

                if (required_size > length)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                KEY_HANDLE_TAGS_INFORMATION info{};
                info.HandleTags = key->tag;

                const emulator_object<KEY_HANDLE_TAGS_INFORMATION> info_obj{c.emu, key_information};
                info_obj.write(info);

                return STATUS_SUCCESS;
            }

            c.win_emu.log.warn("Unsupported registry class: %X\n", key_information_class);
            c.emu.stop();
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtQueryValueKey(const syscall_context& c, const handle key_handle,
                                        const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name,
                                        const KEY_VALUE_INFORMATION_CLASS key_value_information_class, const uint64_t key_value_information,
                                        const ULONG length, const emulator_object<ULONG> result_length)
        {
            if (static_cast<uint32_t>(key_value_information_class) >= MaxKeyValueInfoClass)
            {
                c.win_emu.log.error("Unsupported NtQueryValueKey info class: 0x%X\n", static_cast<uint32_t>(key_value_information_class));
                return STATUS_INVALID_PARAMETER;
            }

            const auto* key = c.proc.registry_keys.get(key_handle);
            if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto query_name = read_unicode_string(c.emu, value_name);

            if (c.win_emu.callbacks.on_generic_access)
            {
                // TODO: Find a better way to log this
                c.win_emu.callbacks.on_generic_access("Querying value key", query_name + u" (" + key->to_string() + u")");
            }

            const auto value = c.win_emu.registry.get_value(*key, u16_to_u8(query_name));
            if (!value)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            if (key_value_information_class == KeyValueBasicInformation)
            {
                std::u16string name_storage{};
                const auto original_name = get_value_name_u16(*value, name_storage);
                constexpr auto base_size = offsetof(KEY_VALUE_BASIC_INFORMATION, Name);
                const auto required_size = base_size + (original_name.size() * 2) - 1;
                result_length.write(static_cast<ULONG>(required_size));

                KEY_VALUE_BASIC_INFORMATION info{};
                info.TitleIndex = 0;
                info.Type = value->type;
                info.NameLength = static_cast<ULONG>(original_name.size() * 2);

                if (base_size <= length)
                {
                    c.emu.write_memory(key_value_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_value_information + base_size, original_name.data(), info.NameLength);

                return STATUS_SUCCESS;
            }

            if (key_value_information_class == KeyValuePartialInformation)
            {
                constexpr auto base_size = offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data);
                const auto required_size = base_size + value->data.size();
                result_length.write(static_cast<ULONG>(required_size));

                KEY_VALUE_PARTIAL_INFORMATION info{};
                info.TitleIndex = 0;
                info.Type = value->type;
                info.DataLength = static_cast<ULONG>(value->data.size());

                if (base_size <= length)
                {
                    c.emu.write_memory(key_value_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_value_information + base_size, value->data.data(), value->data.size());

                return STATUS_SUCCESS;
            }

            if (key_value_information_class == KeyValueFullInformation)
            {
                std::u16string name_storage{};
                const auto original_name = get_value_name_u16(*value, name_storage);
                constexpr auto base_size = offsetof(KEY_VALUE_FULL_INFORMATION, Name);
                const auto name_size = original_name.size() * 2;
                const auto value_size = value->data.size();
                const auto data_offset =
                    value_size == 0 ? base_size + name_size : align_up(base_size + name_size, c.proc.is_wow64_process ? 4 : 8);
                const auto required_size = data_offset + value_size;
                result_length.write(static_cast<ULONG>(required_size));

                KEY_VALUE_FULL_INFORMATION info{};
                info.TitleIndex = 0;
                info.Type = value->type;
                info.DataOffset = static_cast<ULONG>(data_offset);
                info.DataLength = static_cast<ULONG>(value->data.size());
                info.NameLength = static_cast<ULONG>(original_name.size() * 2);

                if (base_size <= length)
                {
                    c.emu.write_memory(key_value_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_value_information + base_size, original_name.data(), info.NameLength);

                c.emu.write_memory(key_value_information + data_offset, value->data.data(), value->data.size());

                return STATUS_SUCCESS;
            }

            c.win_emu.log.warn("Unsupported registry value class: %X\n", key_value_information_class);
            c.emu.stop();
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtQueryMultipleValueKey(const syscall_context& c, const handle key_handle,
                                                const emulator_object<KEY_VALUE_ENTRY> value_entries, const ULONG entry_count,
                                                const uint64_t value_buffer, const emulator_object<ULONG> buffer_length,
                                                const emulator_object<ULONG> required_buffer_length)
        {
            if (entry_count > 0x10000)
            {
                return STATUS_INSUFFICIENT_RESOURCES;
            }

            const auto* key = c.proc.registry_keys.get(key_handle);
            if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
            {
                return status;
            }

            NTSTATUS status = STATUS_SUCCESS;
            auto remaining_length = buffer_length.read();
            ULONG required_length = 0;
            ULONG written_bytes = 0;

            for (ULONG i = 0; i < entry_count; i++)
            {
                auto entry = value_entries.read(i);
                if (!entry.ValueName)
                {
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }

                const auto query_name = read_unicode_string(c.emu, entry.ValueName);

                if (c.win_emu.callbacks.on_generic_access)
                {
                    // TODO: Find a better way to log this
                    c.win_emu.callbacks.on_generic_access("Querying multiple value key ", query_name + u" (" + key->to_string() + u")");
                }

                const auto value = c.win_emu.registry.get_value(*key, u16_to_u8(query_name));
                if (!value)
                {
                    status = STATUS_OBJECT_NAME_NOT_FOUND;
                    break;
                }

                const auto data_length = static_cast<ULONG>(value->data.size());

                if (status == STATUS_SUCCESS)
                {
                    if (remaining_length >= data_length)
                    {
                        entry.DataOffset = written_bytes;
                        entry.DataLength = data_length;
                        entry.Type = value->type;

                        c.emu.write_memory(value_buffer + entry.DataOffset, value->data.data(), entry.DataLength);
                        value_entries.write(entry, i);

                        remaining_length -= data_length;
                        written_bytes += data_length;
                    }
                    else
                    {
                        status = STATUS_BUFFER_OVERFLOW;
                    }
                }

                required_length += data_length;
            }

            buffer_length.write(written_bytes);

            if (required_buffer_length.value())
            {
                required_buffer_length.write(required_length);
            }

            return status;
        }

        NTSTATUS handle_NtCreateKey(const syscall_context& c, const emulator_object<handle> key_handle, const ACCESS_MASK desired_access,
                                    const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                    const ULONG /*title_index*/, const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> /*class*/,
                                    const ULONG /*create_options*/, const emulator_object<ULONG> disposition)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto result = handle_NtOpenKey(c, key_handle, desired_access, object_attributes);

            if (result == STATUS_SUCCESS)
            {
                if (disposition.value())
                {
                    disposition.write(REG_OPENED_EXISTING_KEY);
                }

                return result;
            }

            if (result != STATUS_OBJECT_NAME_NOT_FOUND)
            {
                return result;
            }

            const auto attributes = object_attributes.read();
            auto key = read_unicode_string(c.emu, attributes.ObjectName);

            if (attributes.RootDirectory)
            {
                const auto* parent_handle = c.proc.registry_keys.get(attributes.RootDirectory);
                if (!parent_handle)
                {
                    return STATUS_INVALID_HANDLE;
                }

                const std::filesystem::path full_path = parent_handle->hive.get() / parent_handle->path.get() / key;
                key = full_path.u16string();
            }

            auto entry = c.win_emu.registry.create_key({key});
            if (!entry.has_value())
            {
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }

            if (registry_notification::has_watchers(c))
            {
                registry_notification::report_sub_key_change(c, *entry);
            }

            entry->inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
            const auto new_handle = c.proc.registry_keys.store(std::move(entry.value()));
            key_handle.write(new_handle);

            if (disposition.value())
            {
                disposition.write(REG_CREATED_NEW_KEY);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtSetValueKey(const syscall_context& c, const handle key_handle,
                                      const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name, const ULONG /*title_index*/,
                                      const ULONG type, const uint64_t data, const ULONG data_size)
        {
            const auto* key = c.proc.registry_keys.get(key_handle);
            if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
            {
                return status;
            }

            std::vector<std::byte> data_buffer{};
            data_buffer.resize(data_size);

            if (data_size > 0)
            {
                if (!data || !c.emu.try_read_memory(data, data_buffer.data(), data_size))
                {
                    return STATUS_ACCESS_VIOLATION;
                }
            }

            std::string name{};
            if (value_name.value())
            {
                name = u16_to_u8(read_unicode_string(c.emu, value_name));
            }

            registry_notification::set_value(c, *key, std::move(name), type, data_buffer);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtDeleteValueKey(const syscall_context& c, const handle key_handle,
                                         const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> value_name)
        {
            const auto* key = c.proc.registry_keys.get(key_handle);
            if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!value_name.value())
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto name = u16_to_u8(read_unicode_string(c.emu, value_name));
            if (!c.win_emu.registry.delete_value(*key, name))
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            if (registry_notification::has_watchers(c))
            {
                registry_notification::report_value_change(c, *key);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtDeleteKey(const syscall_context& c, const handle key_handle)
        {
            const auto* key = c.proc.registry_keys.get(key_handle);
            if (!key)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (!c.win_emu.registry.key_exists(*key))
            {
                return STATUS_SUCCESS;
            }

            if (registry_manager::is_root_key(*key) || c.win_emu.registry.get_sub_key_count(*key) != 0)
            {
                return STATUS_CANNOT_DELETE;
            }

            c.win_emu.registry.delete_key(*key);
            if (registry_notification::has_watchers(c))
            {
                registry_notification::report_sub_key_change(c, *key);
                registry_notification::end_deleted_key_requests(c);
            }

            return STATUS_SUCCESS;
        }

        namespace
        {
            NTSTATUS notify_change_keys(const syscall_context& c, const handle key_handle, const ULONG subordinate_count,
                                        const uint64_t subordinate_objects, const handle event, const uint64_t apc_routine,
                                        const uint64_t apc_context, const uint64_t io_status_block, const ULONG completion_filter,
                                        const BOOLEAN watch_tree, const uint64_t buffer, const ULONG buffer_size,
                                        const BOOLEAN asynchronous)
            {
                if (buffer_size != 0 && !buffer)
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                // Windows accepts a thread-agnostic request only when it is asynchronous and has an event but no APC, and
                // never writes its status block. Every other request gets STATUS_PENDING in its status block before the
                // remaining checks.
                const auto thread_agnostic = (completion_filter & reg_notify_thread_agnostic) != 0;
                if (thread_agnostic && (event.bits == 0 || apc_routine != 0 || !asynchronous))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!thread_agnostic && !registry_notification::write_pending_status(c, io_status_block))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                if ((completion_filter & ~reg_legal_change_filter) != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (const auto status = check_handle_type(key_handle, handle_types::registry); status != STATUS_SUCCESS)
                {
                    return status;
                }

                auto* key = c.proc.registry_keys.get(key_handle);
                if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
                {
                    return status;
                }

                if (event.bits != 0)
                {
                    if (const auto status = check_handle_type(event, handle_types::event); status != STATUS_SUCCESS)
                    {
                        return status;
                    }

                    if (!c.proc.events.get(event))
                    {
                        return STATUS_INVALID_HANDLE;
                    }
                }

                if (subordinate_count != 0)
                {
                    if (!subordinate_objects)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }

                    c.win_emu.log.error("NtNotifyChangeMultipleKeys with a subordinate key is not supported\n");
                    return STATUS_NOT_SUPPORTED;
                }

                // A synchronous request neither resets nor signals its event and queues no APC.
                const registry_notify_request request{
                    .thread_id = c.thread().id,
                    .thread_ended_waits = c.thread().ended_waits,
                    .event = asynchronous ? c.proc.reference_of(event) : object_reference{},
                    .apc_routine = asynchronous ? apc_routine : 0,
                    .apc_context = asynchronous ? apc_context : 0,
                    .io_status_block = thread_agnostic ? 0 : io_status_block,
                    .synchronous = !asynchronous,
                    .thread_agnostic = thread_agnostic,
                };

                const auto status = registry_notification::watch(c, *key, request, completion_filter, watch_tree);
                if (status == STATUS_PENDING && !asynchronous)
                {
                    c.thread().await_file_io = io_status_block;
                    c.win_emu.yield_thread(c.vcpu, true);
                }

                return status;
            }
        }

        NTSTATUS handle_NtNotifyChangeKey(const syscall_context& c, const handle key_handle, const handle event, const uint64_t apc_routine,
                                          const uint64_t apc_context, const uint64_t io_status_block, const ULONG completion_filter,
                                          const BOOLEAN watch_tree, const uint64_t buffer, const ULONG buffer_size,
                                          const BOOLEAN asynchronous)
        {
            return notify_change_keys(c, key_handle, 0, 0, event, apc_routine, apc_context, io_status_block, completion_filter, watch_tree,
                                      buffer, buffer_size, asynchronous);
        }

        NTSTATUS handle_NtNotifyChangeMultipleKeys(const syscall_context& c, const handle master_key_handle, const ULONG count,
                                                   const uint64_t subordinate_objects, const handle event, const uint64_t apc_routine,
                                                   const uint64_t apc_context, const uint64_t io_status_block,
                                                   const ULONG completion_filter, const BOOLEAN watch_tree, const uint64_t buffer,
                                                   const ULONG buffer_size, const BOOLEAN asynchronous)
        {
            if (count > 1)
            {
                return STATUS_INVALID_PARAMETER;
            }

            return notify_change_keys(c, master_key_handle, count, subordinate_objects, event, apc_routine, apc_context, io_status_block,
                                      completion_filter, watch_tree, buffer, buffer_size, asynchronous);
        }

        NTSTATUS handle_NtCreateRegistryTransaction(const syscall_context&, const emulator_object<handle> /*transaction_handle*/,
                                                    const ACCESS_MASK /*desired_access*/,
                                                    const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> /*object_attributes*/,
                                                    const ULONG /*create_options*/)
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtOpenRegistryTransaction(const syscall_context&, const emulator_object<handle> /*transaction_handle*/,
                                                  const ACCESS_MASK /*desired_access*/,
                                                  const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> /*object_attributes*/)
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtSetInformationKey(const syscall_context& c, const handle key_handle,
                                            const KEY_SET_INFORMATION_CLASS key_information_class, const uint64_t key_information,
                                            const ULONG length)
        {
            if (static_cast<uint32_t>(key_information_class) >= MaxKeySetInfoClass)
            {
                c.win_emu.log.error("Unsupported NtSetInformationKey info class: 0x%X\n", static_cast<uint32_t>(key_information_class));
                return STATUS_INVALID_INFO_CLASS;
            }

            auto* key = c.proc.registry_keys.get(key_handle);
            if (!key)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (key_information_class == KeySetHandleTagsInformation)
            {
                constexpr auto required_size = sizeof(KEY_HANDLE_TAGS_INFORMATION);

                if (length != required_size)
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const emulator_object<KEY_HANDLE_TAGS_INFORMATION> info_obj{c.emu, key_information};
                info_obj.access([&](KEY_HANDLE_TAGS_INFORMATION& info) { key->tag = static_cast<uint16_t>(info.HandleTags); });

                return STATUS_SUCCESS;
            }

            c.win_emu.log.warn("Unsupported registry information class: %X\n", key_information_class);
            c.emu.stop();
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtEnumerateKey(const syscall_context& c, const handle key_handle, const ULONG index,
                                       const KEY_INFORMATION_CLASS key_information_class, const uint64_t key_information,
                                       const ULONG length, const emulator_object<ULONG> result_length)
        {
            if (static_cast<uint32_t>(key_information_class) >= MaxKeyInfoClass)
            {
                c.win_emu.log.error("Unsupported NtEnumerateKey info class: 0x%X\n", static_cast<uint32_t>(key_information_class));
                return STATUS_INVALID_PARAMETER;
            }

            const auto* key = c.proc.registry_keys.get(key_handle);
            if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto subkey_name = c.win_emu.registry.get_sub_key_name(*key, index);
            if (!subkey_name)
            {
                return STATUS_NO_MORE_ENTRIES;
            }

            const auto subkey_name_u16 = u8_to_u16(*subkey_name);

            if (key_information_class == KeyBasicInformation)
            {
                constexpr auto base_size = offsetof(KEY_BASIC_INFORMATION, Name);
                const auto name_size = subkey_name_u16.size() * 2;
                const auto required_size = base_size + name_size;
                result_length.write(static_cast<ULONG>(required_size));

                KEY_BASIC_INFORMATION info{};
                info.LastWriteTime.QuadPart = 0;
                info.TitleIndex = 0;
                info.NameLength = static_cast<ULONG>(name_size);

                if (base_size <= length)
                {
                    c.emu.write_memory(key_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_information + base_size, subkey_name_u16.data(), name_size);

                return STATUS_SUCCESS;
            }

            if (key_information_class == KeyNodeInformation)
            {
                const auto sub_key = c.win_emu.registry.get_sub_key(*key, subkey_name_u16);
                const auto class_name = sub_key ? c.win_emu.registry.get_class_name(*sub_key) : std::vector<std::byte>{};
                return write_key_node_information(c, key_information, length, result_length, subkey_name_u16, class_name);
            }

            c.win_emu.log.warn("Unsupported registry enumeration class: %X\n", key_information_class);
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtEnumerateValueKey(const syscall_context& c, const handle key_handle, const ULONG index,
                                            const KEY_VALUE_INFORMATION_CLASS key_value_information_class,
                                            const uint64_t key_value_information, const ULONG length,
                                            const emulator_object<ULONG> result_length)
        {
            if (static_cast<uint32_t>(key_value_information_class) >= MaxKeyValueInfoClass)
            {
                c.win_emu.log.error("Unsupported NtEnumerateValueKey info class: 0x%X\n",
                                    static_cast<uint32_t>(key_value_information_class));
                return STATUS_INVALID_PARAMETER;
            }

            const auto* key = c.proc.registry_keys.get(key_handle);
            if (const auto status = validate_key(c, key); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto value = c.win_emu.registry.get_value(*key, index);
            if (!value)
            {
                return STATUS_NO_MORE_ENTRIES;
            }

            if (key_value_information_class == KeyValueBasicInformation)
            {
                std::u16string name_storage{};
                const auto value_name_u16 = get_value_name_u16(*value, name_storage);
                constexpr auto base_size = offsetof(KEY_VALUE_BASIC_INFORMATION, Name);
                const auto name_size = value_name_u16.size() * 2;
                const auto required_size = base_size + name_size;
                result_length.write(static_cast<ULONG>(required_size));

                KEY_VALUE_BASIC_INFORMATION info{};
                info.TitleIndex = 0;
                info.Type = value->type;
                info.NameLength = static_cast<ULONG>(name_size);

                if (base_size <= length)
                {
                    c.emu.write_memory(key_value_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_value_information + base_size, value_name_u16.data(), name_size);

                return STATUS_SUCCESS;
            }

            if (key_value_information_class == KeyValuePartialInformation)
            {
                constexpr auto base_size = offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data);
                const auto data_size = value->data.size();
                const auto required_size = base_size + data_size;
                result_length.write(static_cast<ULONG>(required_size));

                KEY_VALUE_PARTIAL_INFORMATION info{};
                info.TitleIndex = 0;
                info.Type = value->type;
                info.DataLength = static_cast<ULONG>(data_size);

                if (base_size <= length)
                {
                    c.emu.write_memory(key_value_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_value_information + base_size, value->data.data(), data_size);

                return STATUS_SUCCESS;
            }

            if (key_value_information_class == KeyValueFullInformation)
            {
                std::u16string name_storage{};
                const auto value_name_u16 = get_value_name_u16(*value, name_storage);
                constexpr auto base_size = offsetof(KEY_VALUE_FULL_INFORMATION, Name);
                const auto name_size = value_name_u16.size() * 2;
                const auto data_size = value->data.size();
                const auto data_offset = static_cast<ULONG>(
                    data_size == 0 ? base_size + name_size : align_up(base_size + name_size, c.proc.is_wow64_process ? 4 : 8));
                const auto required_size = data_offset + data_size;

                result_length.write(static_cast<ULONG>(required_size));

                KEY_VALUE_FULL_INFORMATION info{};
                info.TitleIndex = 0;
                info.Type = value->type;
                info.DataOffset = data_offset;
                info.DataLength = static_cast<ULONG>(data_size);
                info.NameLength = static_cast<ULONG>(name_size);

                if (base_size <= length)
                {
                    c.emu.write_memory(key_value_information, &info, base_size);
                }

                if (required_size > length)
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                c.emu.write_memory(key_value_information + base_size, value_name_u16.data(), name_size);

                c.emu.write_memory(key_value_information + data_offset, value->data.data(), data_size);

                return STATUS_SUCCESS;
            }

            c.win_emu.log.warn("Unsupported registry value enumeration class: %X\n", key_value_information_class);
            return STATUS_NOT_SUPPORTED;
        }
    }

} // namespace sogen
