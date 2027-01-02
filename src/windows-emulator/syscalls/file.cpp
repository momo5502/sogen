#include "../std_include.hpp"
#include "../emulator_utils.hpp"
#include "../io_completion_wait.hpp"
#include "../syscall_utils.hpp"
#include "utils/io.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <utils/finally.hpp>
#include <utils/wildcard.hpp>
#include "utils/stat.hpp"

#include <sys/stat.h>

#include "../devices/named_pipe.hpp"
#include "../devices/console.hpp"
#include "../devices/mountmgr.hpp"

namespace sogen
{

    namespace syscalls
    {
        namespace
        {
            struct file_completion_information
            {
                handle completion_port;
                uint64_t completion_key;
            };

            constexpr ULONG file_io_completion_notification_modes = 0x7;

            ULONG file_attributes_for(const bool is_directory)
            {
                return is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
            }

            bool is_synchronous(const file& f)
            {
                return (f.file_mode & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)) != 0;
            }

            bool is_completion_information_class(const FILE_INFORMATION_CLASS info_class)
            {
                return info_class == FileCompletionInformation || info_class == FileReplaceCompletionInformation ||
                       info_class == FileIoCompletionNotificationInformation;
            }

            NTSTATUS apply_completion_information(const syscall_context& c, file& f, const uint64_t file_information, const ULONG length,
                                                  const FILE_INFORMATION_CLASS info_class)
            {
                if (info_class == FileIoCompletionNotificationInformation)
                {
                    if (length < sizeof(ULONG))
                    {
                        return STATUS_INFO_LENGTH_MISMATCH;
                    }

                    const auto modes = emulator_object<ULONG>{c.emu, file_information}.try_read();
                    if (!modes)
                    {
                        return STATUS_ACCESS_VIOLATION;
                    }

                    if (is_synchronous(f))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }

                    // Windows only ever adds modes: unknown bits are ignored and a set mode cannot be cleared.
                    f.completion_notification_flags |= *modes & file_io_completion_notification_modes;
                    return STATUS_SUCCESS;
                }

                if (length < sizeof(file_completion_information))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                const auto info = emulator_object<file_completion_information>{c.emu, file_information}.try_read();
                if (!info)
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                if (is_synchronous(f))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (info_class == FileReplaceCompletionInformation)
                {
                    return replace_completion_port(c.proc, c.vcpu.active_thread, f.completion_association, info->completion_port,
                                                   info->completion_key);
                }

                return associate_completion_port(c.proc, c.vcpu.active_thread, f.completion_association, info->completion_port,
                                                 info->completion_key);
            }

            bool is_file_information_class(const uint32_t info_class)
            {
                return info_class != 0 && info_class < FileMaximumInformation;
            }

            std::u16string normalize_named_pipe_path(const std::u16string_view filename)
            {
                for (const auto prefix : dos_named_pipe_prefixes)
                {
                    if (utils::string::starts_with_ignore_case(filename, prefix))
                    {
                        return u"\\Device\\NamedPipe\\" + std::u16string(filename.substr(prefix.size()));
                    }
                }
                return std::u16string(filename);
            }

            bool has_valid_filename_characters(const std::u16string_view path)
            {
                constexpr std::u16string_view invalid_characters = u"\"<>|*?";
                return path.find_first_of(invalid_characters) == std::u16string_view::npos;
            }

            std::u16string resolve_system_root_path(const syscall_context& c, std::u16string filename)
            {
                auto filename_upper = filename;
                std::ranges::transform(filename_upper, filename_upper.begin(), ::towupper);

                constexpr std::u16string_view system_root_prefix = u"\\SYSTEMROOT";
                if (filename_upper != system_root_prefix &&
                    !(filename_upper.size() > system_root_prefix.size() && filename_upper.starts_with(system_root_prefix) &&
                      windows_path_detail::is_slash(filename_upper[system_root_prefix.size()])))
                {
                    return filename;
                }

                const auto system_root =
                    c.proc.kusd.access([](const KUSER_SHARED_DATA64& kusd) { return std::u16string{kusd.NtSystemRoot.arr}; });
                const auto suffix = std::u16string_view{filename}.substr(system_root_prefix.size());
                filename = system_root;

                if (!suffix.empty() && windows_path_detail::is_slash(filename.back()) && windows_path_detail::is_slash(suffix.front()))
                {
                    filename.append(suffix.substr(1));
                }
                else
                {
                    filename.append(suffix);
                }

                return filename;
            }

            // The counterpart of windows_path::to_device_path. Sogen reports file names in volume-device form
            // (NtQueryObject, NtQueryVirtualMemory, ...) and code that consumes them - ntmarta walking a
            // directory's parents for an ACL check, for one - opens them again as-is. Rewrite the volume back
            // into its drive letter so the path reaches the file system instead of the device registry. A bare
            // volume with no path behind it is a real volume handle and stays a device.
            std::u16string resolve_volume_device_path(std::u16string filename)
            {
                constexpr std::u16string_view volume_prefix = u"\\Device\\HarddiskVolume";
                if (!filename.starts_with(volume_prefix))
                {
                    return filename;
                }

                const std::u16string_view remainder{filename};
                const auto separator = remainder.find(u'\\', volume_prefix.size());
                if (separator == std::u16string_view::npos)
                {
                    return filename;
                }

                const auto number = u16_to_u8(remainder.substr(volume_prefix.size(), separator - volume_prefix.size()));

                int volume_index{};
                const auto* number_start = number.data();
                const auto* number_end = number_start + number.size();
                const auto [parse_end, parse_error] = std::from_chars(number_start, number_end, volume_index);
                if (parse_error != std::errc{} || parse_end != number_end || volume_index < 1 || volume_index > 26)
                {
                    return filename;
                }

                std::u16string path = u"\\??\\";
                path.push_back(static_cast<char16_t>(u'a' + volume_index - 1));
                path.push_back(u':');
                path.append(remainder.substr(separator));

                return path;
            }

            constexpr ULONG supported_disposition_flags = FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS |
                                                          FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK |
                                                          FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE;

            NTSTATUS set_delete_disposition(const syscall_context& c, file& f, const bool wants_delete, const bool posix_semantics)
            {
                if (!wants_delete)
                {
                    f.handle.cancel_delete();
                    f.handle.set_delete_on_close(false);
                    return STATUS_SUCCESS;
                }

                if (f.is_directory() && !c.win_emu.file_sys.list_directory(f.handle.path()).empty())
                {
                    return STATUS_DIRECTORY_NOT_EMPTY;
                }

                f.handle.mark_delete_pending(posix_semantics);
                return STATUS_SUCCESS;
            }

            bool read_file_stat(const guest_file& handle, struct compat_stat& file_stat)
            {
                const auto result = handle.stat();
                if (!result)
                {
                    return false;
                }

                file_stat = *result;
                return true;
            }

            NTSTATUS parse_file_id(const std::u16string_view name, uint64_t& file_id)
            {
                constexpr size_t id_chars = sizeof(uint64_t) / sizeof(char16_t);

                if (name.empty())
                {
                    return STATUS_OBJECT_NAME_INVALID;
                }

                const size_t leading_chars = name.size() % id_chars == 1 ? 1 : 0;
                const auto id_part = name.substr(leading_chars);
                if (id_part.size() != id_chars && id_part.size() != 2 * id_chars)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::array<uint64_t, 2> id{};
                std::memcpy(id.data(), id_part.data(), id_part.size() * sizeof(char16_t));

                if (id[1] != 0)
                {
                    return STATUS_OBJECT_NAME_NOT_FOUND;
                }

                if (id[0] == 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                file_id = id[0];
                return STATUS_SUCCESS;
            }

            NTSTATUS validate_object_name_length(const syscall_context& c, const OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>& attributes)
            {
                constexpr USHORT rejected_name_length = 0xFFFE;

                const auto name = emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>>{c.emu, attributes.ObjectName}.try_read();
                if (name && (name->Length % sizeof(char16_t) != 0 || name->Length == rejected_name_length))
                {
                    return STATUS_OBJECT_NAME_INVALID;
                }

                return STATUS_SUCCESS;
            }

            NTSTATUS resolve_file_id_name(const syscall_context& c, const OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>& attributes,
                                          std::u16string& filename)
            {
                char drive{};
                if (attributes.RootDirectory)
                {
                    const auto* volume = c.proc.files.get(attributes.RootDirectory);
                    if (!volume)
                    {
                        handle hint{};
                        hint.bits = attributes.RootDirectory;
                        return c.proc.reference_of(hint) ? STATUS_OBJECT_TYPE_MISMATCH : STATUS_INVALID_HANDLE;
                    }

                    drive = static_cast<char>('a' + volume->drive_number - 1);
                }

                const auto name = emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>>{c.emu, attributes.ObjectName}.try_read();
                if (!name)
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                std::u16string text(name->Length / sizeof(char16_t), u'\0');
                if (!text.empty() && !c.emu.try_read_memory(name->Buffer, text.data(), text.size() * sizeof(char16_t)))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                std::u16string_view ntfs_name = text;
                if (!attributes.RootDirectory)
                {
                    constexpr std::u16string_view dos_device_prefix = u"\\??\\";
                    constexpr size_t drive_prefix_chars = dos_device_prefix.size() + 2;

                    if (!ntfs_name.starts_with(dos_device_prefix) || ntfs_name.size() <= drive_prefix_chars ||
                        ntfs_name[drive_prefix_chars - 1] != u':' || ntfs_name[drive_prefix_chars] != u'\\')
                    {
                        return STATUS_OBJECT_PATH_SYNTAX_BAD;
                    }

                    const auto letter = ntfs_name[drive_prefix_chars - 2] | 0x20;
                    if (letter < u'a' || letter > u'z')
                    {
                        return STATUS_OBJECT_PATH_SYNTAX_BAD;
                    }

                    drive = static_cast<char>(letter);
                    ntfs_name.remove_prefix(drive_prefix_chars);
                }

                uint64_t file_id{};
                if (const auto status = parse_file_id(ntfs_name, file_id); status != STATUS_SUCCESS)
                {
                    return status;
                }

                const auto path = c.win_emu.file_sys.find_by_file_id(drive, file_id);
                if (!path)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                filename = path->to_spelled_unc_path();
                return STATUS_SUCCESS;
            }
        }

        NTSTATUS handle_NtGetCachedSigningLevel(const syscall_context&, handle, emulator_object<ULONG>, emulator_object<UCHAR>, uint64_t,
                                                emulator_object<ULONG>, emulator_object<ULONG>)
        {
            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtSetCachedSigningLevel()
        {
            return STATUS_NOT_SUPPORTED;
        }

        bool changes_file_state(const FILE_INFORMATION_CLASS info_class)
        {
            return info_class != FilePositionInformation;
        }

        NTSTATUS read_target_path(const syscall_context& c, const file& f, const uint64_t file_information,
                                  const FILE_RENAME_INFORMATION& info, windows_path& target)
        {
            auto name =
                read_string<char16_t>(c.emu, file_information + offsetof(FILE_RENAME_INFORMATION, FileName), info.FileNameLength / 2);

            if (info.RootDirectory)
            {
                const auto* root = c.proc.files.get(info.RootDirectory);
                if (!root)
                {
                    return STATUS_INVALID_HANDLE;
                }

                const auto has_separator = root->name.ends_with(u"\\") || root->name.ends_with(u"/");
                name = root->name + (has_separator ? u"" : u"\\") + name;
            }

            target = windows_path{name};
            if (target.is_relative())
            {
                target = f.handle.path().parent() / target;
            }

            return STATUS_SUCCESS;
        }

        // FILE_LINK_INFORMATION has the layout of FILE_RENAME_INFORMATION.
        NTSTATUS create_hard_link(const syscall_context& c, const file& f, const uint64_t file_information, const ULONG length)
        {
            if (length < sizeof(FILE_RENAME_INFORMATION))
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            if (const auto status = probe_range(c.win_emu, file_information, length, memory_permission::read); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto info = c.emu.read_memory<FILE_RENAME_INFORMATION>(file_information);
            if (info.FileNameLength == 0 || info.FileNameLength % sizeof(char16_t) != 0 ||
                info.FileNameLength > length - offsetof(FILE_RENAME_INFORMATION, FileName))
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (f.is_directory())
            {
                return STATUS_FILE_IS_A_DIRECTORY;
            }

            windows_path target{};
            if (const auto status = read_target_path(c, f, file_information, info, target); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto parent_stat = c.win_emu.file_sys.stat(target.parent());
            if (!parent_stat || (parent_stat->st_mode & S_IFMT) != S_IFDIR)
            {
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }

            auto& file_sys = c.win_emu.file_sys;
            if (file_sys.is_delete_pending(target))
            {
                return STATUS_DELETE_PENDING;
            }

            const auto source_stat = file_sys.stat(f.handle.path());
            if (!source_stat || !f.handle.is_path_current())
            {
                return STATUS_ACCESS_DENIED;
            }

            const auto replace_if_exists = info.ReplaceIfExists != FALSE;
            const auto target_stat = file_sys.stat(target);
            if (replace_if_exists && target_stat && to_file_number(*target_stat) != to_file_number(*source_stat))
            {
                // Replacing a file that has open handles takes FILE_LINK_POSIX_SEMANTICS, which only FileLinkInformationEx has.
                // A delete or rename that such a handle does when it closes would also hit the new link.
                if ((target_stat->st_mode & S_IFMT) == S_IFDIR || file_sys.is_open(target))
                {
                    return STATUS_ACCESS_DENIED;
                }
            }

            return file_sys.link(f.handle.path(), target, replace_if_exists);
        }

        NTSTATUS handle_NtSetInformationFile(const syscall_context& c, const handle file_handle,
                                             const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                             const uint64_t file_information, const ULONG length, const FILE_INFORMATION_CLASS info_class)
        {
            if (!is_file_information_class(static_cast<uint32_t>(info_class)))
            {
                c.win_emu.log.error("Unsupported NtSetInformationFile info class: 0x%X\n", static_cast<uint32_t>(info_class));
                return STATUS_INVALID_INFO_CLASS;
            }

            auto* f = c.proc.files.get(file_handle);
            if (!f)
            {
                auto* device = c.proc.devices.get(file_handle);
                if (device)
                {
                    if (info_class == FileCompletionInformation || info_class == FileReplaceCompletionInformation)
                    {
                        if (length < sizeof(file_completion_information))
                        {
                            return STATUS_INFO_LENGTH_MISMATCH;
                        }

                        const auto info = emulator_object<file_completion_information>{c.emu, file_information}.try_read();
                        if (!info)
                        {
                            return STATUS_ACCESS_VIOLATION;
                        }

                        const auto status = info_class == FileCompletionInformation
                                                ? device->set_completion_association(c.proc, c.vcpu.active_thread, info->completion_port,
                                                                                     info->completion_key)
                                                : device->replace_completion_association(c.proc, c.vcpu.active_thread,
                                                                                         info->completion_port, info->completion_key);
                        if (status == STATUS_SUCCESS && io_status_block)
                        {
                            io_status_block.write({});
                        }

                        return status;
                    }

                    if (info_class == FileIoCompletionNotificationInformation)
                    {
                        if (length < sizeof(ULONG))
                        {
                            return STATUS_INFO_LENGTH_MISMATCH;
                        }

                        device->set_completion_notification_flags(c.emu.read_memory<ULONG>(file_information));
                    }

                    return STATUS_SUCCESS;
                }

                return STATUS_INVALID_HANDLE;
            }

            if (is_completion_information_class(info_class))
            {
                const auto status = apply_completion_information(c, *f, file_information, length, info_class);
                if (status == STATUS_SUCCESS && io_status_block)
                {
                    io_status_block.write({});
                }

                return status;
            }

            if (changes_file_state(info_class) && !c.win_emu.file_sys.is_writable(f->handle.path()))
            {
                return STATUS_ACCESS_DENIED;
            }

            if (info_class == FileShortNameInformation)
            {
                if (length < sizeof(FILE_NAME_INFORMATION))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (!(f->access_mask & (DELETE | GENERIC_ALL)))
                {
                    return STATUS_ACCESS_DENIED;
                }

                const auto info = emulator_object<FILE_NAME_INFORMATION>{c.emu, file_information}.try_read();
                if (!info)
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                // The guest filesystem does not generate short-name aliases to remove.
                return info->FileNameLength == 0 ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
            }

            if (info_class == FileBasicInformation)
            {
                return STATUS_SUCCESS;
            }

            if (info_class == FileStorageReserveIdInformation)
            {
                if (length < sizeof(FILE_STORAGE_RESERVE_ID_INFORMATION))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (!(f->access_mask & (FILE_WRITE_ATTRIBUTES | GENERIC_WRITE | GENERIC_ALL)))
                {
                    return STATUS_ACCESS_DENIED;
                }

                const auto info = emulator_object<FILE_STORAGE_RESERVE_ID_INFORMATION>{c.emu, file_information}.try_read();
                if (!info)
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                if (info->StorageReserveId >= StorageReserveIdMax)
                {
                    constexpr NTSTATUS storage_reserve_id_invalid{0xC00004AD};
                    return storage_reserve_id_invalid;
                }

                if (io_status_block && !io_status_block.try_write({}))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                return STATUS_SUCCESS;
            }

            if (info_class == FileRenameInformation)
            {
                if (length < sizeof(FILE_RENAME_INFORMATION))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const auto info = c.emu.read_memory<FILE_RENAME_INFORMATION>(file_information);
                windows_path new_path{};
                if (const auto status = read_target_path(c, *f, file_information, info, new_path); status != STATUS_SUCCESS)
                {
                    return status;
                }

                c.win_emu.log.warn("--> File rename requested: %s --> %s\n", u16_to_u8(f->name).c_str(),
                                   u16_to_u8(new_path.u16string()).c_str());

                if (!c.win_emu.file_sys.is_writable(new_path))
                {
                    return STATUS_ACCESS_DENIED;
                }

                if (!info.ReplaceIfExists && new_path.lexically_normal() != f->handle.path() && c.win_emu.file_sys.stat(new_path))
                {
                    return STATUS_OBJECT_NAME_COLLISION;
                }

                const auto parent_stat = c.win_emu.file_sys.stat(new_path.parent());
                if (!parent_stat || (parent_stat->st_mode & S_IFMT) != S_IFDIR)
                {
                    return STATUS_OBJECT_PATH_NOT_FOUND;
                }

                f->handle.defer_rename(new_path);

                return STATUS_SUCCESS;
            }

            if (info_class == FileLinkInformation)
            {
                const auto status = create_hard_link(c, *f, file_information, length);
                if (status == STATUS_SUCCESS && io_status_block && !io_status_block.try_write({}))
                {
                    return STATUS_ACCESS_VIOLATION;
                }

                return status;
            }

            if (info_class == FileDispositionInformation)
            {
                if (length < sizeof(FILE_DISPOSITION_INFORMATION))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_range(c.win_emu, file_information, length, memory_permission::read); status != STATUS_SUCCESS)
                {
                    return status;
                }

                if (!(f->access_mask & DELETE))
                {
                    return STATUS_ACCESS_DENIED;
                }

                const auto info = c.emu.read_memory<FILE_DISPOSITION_INFORMATION>(file_information);

                return set_delete_disposition(c, *f, info.DeleteFile != FALSE, false);
            }

            if (info_class == FileDispositionInformationEx)
            {
                if (length < sizeof(FILE_DISPOSITION_INFORMATION_EX))
                {
                    return STATUS_INFO_LENGTH_MISMATCH;
                }

                if (const auto status = probe_range(c.win_emu, file_information, length, memory_permission::read); status != STATUS_SUCCESS)
                {
                    return status;
                }

                const auto info = c.emu.read_memory<FILE_DISPOSITION_INFORMATION_EX>(file_information);
                if (info.Flags & ~supported_disposition_flags)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                const bool wants_delete = (info.Flags & FILE_DISPOSITION_DELETE) != 0;

                if (wants_delete && !(f->access_mask & DELETE))
                {
                    return STATUS_ACCESS_DENIED;
                }

                return set_delete_disposition(c, *f, wants_delete, (info.Flags & FILE_DISPOSITION_POSIX_SEMANTICS) != 0);
            }

            if (info_class == FilePositionInformation)
            {
                if (!f->handle)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                if (io_status_block)
                {
                    IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                    block.Information = sizeof(FILE_POSITION_INFORMATION);
                    io_status_block.write(block);
                }

                if (length != sizeof(FILE_POSITION_INFORMATION))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                const emulator_object<FILE_POSITION_INFORMATION> info{c.emu, file_information};
                const auto i = info.read();

                if (!f->handle.seek_to(i.CurrentByteOffset.QuadPart))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                return STATUS_SUCCESS;
            }

            if (info_class == FileEndOfFileInformation)
            {
                if (!f->handle)
                {
                    return STATUS_NOT_SUPPORTED;
                }

                if (length < sizeof(FILE_END_OF_FILE_INFORMATION))
                {
                    return STATUS_BUFFER_OVERFLOW;
                }

                if (!f->handle.is_writable())
                {
                    return STATUS_ACCESS_DENIED;
                }

                const auto info = c.emu.read_memory<FILE_END_OF_FILE_INFORMATION>(file_information);

                if (!f->handle.resize(info.EndOfFile.QuadPart))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                return STATUS_SUCCESS;
            }

            if (info_class == FileAllocationInformation)
            {
                return STATUS_SUCCESS;
            }

            c.win_emu.log.error("Unsupported set file info class: 0x%X\n", info_class);
            c.emu.stop();

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtQueryVolumeInformationFile(const syscall_context& c, const handle file_handle,
                                                     const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                                     const uint64_t fs_information, const ULONG length,
                                                     const FS_INFORMATION_CLASS fs_information_class)
        {
            if (const auto info_class = static_cast<uint32_t>(fs_information_class);
                info_class == 0 || info_class >= FileFsMaximumInformation)
            {
                c.win_emu.log.error("Unsupported NtQueryVolumeInformationFile info class: 0x%X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            switch (fs_information_class)
            {
            case FileFsDeviceInformation:
                return handle_query<FILE_FS_DEVICE_INFORMATION>(
                    c.emu, fs_information, length, io_status_block, [&](FILE_FS_DEVICE_INFORMATION& info) {
                        const auto* device = c.proc.devices.get(file_handle);
                        if (device && device->get_internal_device<named_pipe>())
                        {
                            info.DeviceType = FILE_DEVICE_NAMED_PIPE;
                            info.Characteristics = 0;
                        }
                        else if (file_handle == STDOUT_HANDLE || file_handle == STDIN_HANDLE || file_handle == CONSOLE_HANDLE)
                        {
                            info.DeviceType = FILE_DEVICE_CONSOLE;
                            info.Characteristics = 0x20000;
                        }
                        else if (file_handle == NUL_HANDLE)
                        {
                            info.DeviceType = FILE_DEVICE_NULL;
                            info.Characteristics = FILE_DEVICE_SECURE_OPEN;
                        }
                        else
                        {
                            info.DeviceType = FILE_DEVICE_DISK;
                            info.Characteristics = 0x20020;
                        }
                    });

            case FileFsSizeInformation:
                return handle_query<FILE_FS_SIZE_INFORMATION>(c.emu, fs_information, length, io_status_block,
                                                              [&](FILE_FS_SIZE_INFORMATION& info) {
                                                                  info.BytesPerSector = 0x1000;
                                                                  info.SectorsPerAllocationUnit = 0x1000;
                                                                  info.TotalAllocationUnits.QuadPart = 0x10000;
                                                                  info.AvailableAllocationUnits.QuadPart = 0x1000;
                                                              });

            case FileFsFullSizeInformation:
                return handle_query<FILE_FS_FULL_SIZE_INFORMATION>(c.emu, fs_information, length, io_status_block,
                                                                   [&](FILE_FS_FULL_SIZE_INFORMATION& info) {
                                                                       info.BytesPerSector = 0x1000;
                                                                       info.SectorsPerAllocationUnit = 0x1000;
                                                                       info.TotalAllocationUnits.QuadPart = 0x10000;
                                                                       info.CallerAvailableAllocationUnits.QuadPart = 0x1000;
                                                                       info.ActualAvailableAllocationUnits.QuadPart = 0x1000;
                                                                   });

            case FileFsVolumeInformation:
                return handle_query<FILE_FS_VOLUME_INFORMATION>(c.emu, fs_information, length, io_status_block,
                                                                [&](FILE_FS_VOLUME_INFORMATION&) {});

            case FileFsAttributeInformation:
                return handle_query<_FILE_FS_ATTRIBUTE_INFORMATION>(
                    c.emu, fs_information, length, io_status_block, [&](_FILE_FS_ATTRIBUTE_INFORMATION& info) {
                        info.FileSystemAttributes = 0x40006; // FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK | FILE_NAMED_STREAMS
                        info.MaximumComponentNameLength = 255;
                        constexpr auto name = u"NTFS"sv;
                        info.FileSystemNameLength = static_cast<ULONG>(name.size() * sizeof(char16_t));
                        memcpy(info.FileSystemName, name.data(), info.FileSystemNameLength);
                    });

            case FileFsSectorSizeInformation:
                return handle_query<FILE_FS_SECTOR_SIZE_INFORMATION>(
                    c.emu, fs_information, length, io_status_block, [&](FILE_FS_SECTOR_SIZE_INFORMATION& info) {
                        info.LogicalBytesPerSector = 0x1000;
                        info.PhysicalBytesPerSectorForAtomicity = 0x1000;
                        info.PhysicalBytesPerSectorForPerformance = 0x1000;
                        info.FileSystemEffectivePhysicalBytesPerSectorForAtomicity = 0x1000;
                        info.Flags = 0x3; // SSINFO_FLAGS_ALIGNED_DEVICE | SSINFO_FLAGS_PARTITION_ALIGNED_ON_DEVICE
                        info.ByteOffsetForSectorAlignment = 0;
                        info.ByteOffsetForPartitionAlignment = 0;
                    });

            default:
                c.win_emu.log.error("Unsupported fs info class: 0x%X\n", fs_information_class);
                c.emu.stop();
                return write_io_status(io_status_block, STATUS_NOT_SUPPORTED, true);
            }
        }

        // Host filesystem timestamps are real wall-clock time, not virtualized like KUSER_SHARED_DATA's clock -
        // under the deterministic instruction-tick clock (windows_emulator::uses_relative_time), two runs that
        // touch the same file at different real moments would otherwise observe different values. Substitute a
        // fixed point in time instead of zeroing: a zero FILETIME is the 1601 epoch, and some directory
        // enumeration consumers reject entries with a timestamp older than 1970 (see PR #1210).
        LARGE_INTEGER get_file_time(const bool deterministic, const timespec ts)
        {
            if (deterministic)
            {
                return utils::convert_unix_to_windows_time(1700000000); // 2023-11-14, arbitrary but fixed
            }

            return convert_timespec_to_filetime(ts);
        }

        LONGLONG file_allocation_size(const LONGLONG end_of_file)
        {
            return static_cast<LONGLONG>(align_up(end_of_file, 512));
        }

        void fill_network_open_information(FILE_NETWORK_OPEN_INFORMATION& info, const struct compat_stat& file_stat,
                                           const bool deterministic)
        {
            info.CreationTime = get_file_time(deterministic, file_stat.st_ctimespec);
            info.LastAccessTime = get_file_time(deterministic, file_stat.st_atimespec);
            info.LastWriteTime = get_file_time(deterministic, file_stat.st_mtimespec);
            info.ChangeTime = info.LastWriteTime;
            info.FileAttributes = file_attributes_for((file_stat.st_mode & S_IFDIR) != 0);
        }

        std::vector<file_entry> scan_directory(const file_system& file_sys, const windows_path& win_path,
                                               const std::u16string_view file_mask, const bool deterministic_time)
        {
            std::vector<file_entry> files{};

            const auto make_file_entry = [deterministic_time](const std::filesystem::path& file_path, const bool is_directory,
                                                              const std::optional<struct compat_stat>& file_stat) {
                file_entry entry{.file_path = file_path, .is_directory = is_directory};

                if (file_stat)
                {
                    entry.file_size = is_directory ? 0 : static_cast<uint64_t>(file_stat->st_size);
                    entry.creation_time = get_file_time(deterministic_time, file_stat->st_ctimespec);
                    entry.last_access_time = get_file_time(deterministic_time, file_stat->st_atimespec);
                    entry.last_write_time = get_file_time(deterministic_time, file_stat->st_mtimespec);
                }

                return entry;
            };

            if (file_mask.empty() || file_mask == u"*")
            {
                const auto normalized = win_path.lexically_normal();
                files.emplace_back(make_file_entry(".", true, file_sys.stat(normalized)));
                files.emplace_back(make_file_entry("..", true, file_sys.stat(normalized.parent())));
            }

            for (const auto& entry : file_sys.list_directory(win_path))
            {
                if (!file_mask.empty() && !utils::wildcard::match_filename(entry.name, file_mask) &&
                    !utils::wildcard::match_filename(entry.short_name, file_mask))
                {
                    continue;
                }

                auto file = make_file_entry(entry.name, entry.is_directory, entry.stat);
                file.short_name = entry.short_name;
                files.emplace_back(std::move(file));
            }

            return files;
        }

        template <typename T>
        NTSTATUS handle_file_enumeration(const syscall_context& c,
                                         const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                         const uint64_t file_information, const uint32_t length, const ULONG query_flags,
                                         const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> file_mask, file* f)
        {
            if (!f->enumeration_state || query_flags & SL_RESTART_SCAN)
            {
                const auto mask = file_mask ? read_unicode_string(c.emu, file_mask) : u"";
                c.win_emu.callbacks.on_generic_access("Enumerating directory", f->name + mask);

                f->enumeration_state.emplace(file_enumeration_state{});
                f->enumeration_state->files = scan_directory(c.win_emu.file_sys, f->name, mask, c.win_emu.uses_relative_time());
            }

            auto& enum_state = *f->enumeration_state;

            uint64_t current_offset{0};
            emulator_object<T> object{c.emu.memory()};

            size_t current_index = enum_state.current_index;

            if (current_index >= enum_state.files.size())
            {
                IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                block.Information = 0;
                io_status_block.write(block);

                return STATUS_NO_MORE_FILES;
            }

            do
            {
                const auto new_offset = align_up(current_offset, 8);
                const auto& current_file = enum_state.files[current_index];
                const auto file_name = current_file.file_path.u16string();
                const auto required_size = sizeof(T) + (file_name.size() * 2) - 2;
                const auto end_offset = new_offset + required_size;

                if (end_offset > length)
                {
                    if (current_offset == 0)
                    {
                        IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                        block.Information = end_offset;
                        io_status_block.write(block);

                        return STATUS_BUFFER_OVERFLOW;
                    }

                    break;
                }

                if (object)
                {
                    const auto object_offset = object.value() - file_information;

                    object.access([&](T& dir_info) {
                        dir_info.NextEntryOffset = static_cast<ULONG>(new_offset - object_offset); //
                    });
                }

                T info{};
                info.NextEntryOffset = 0;
                info.FileIndex = static_cast<ULONG>(current_index);

                info.CreationTime = current_file.creation_time;
                info.LastAccessTime = current_file.last_access_time;
                info.LastWriteTime = current_file.last_write_time;
                info.ChangeTime = info.LastWriteTime;

                info.FileAttributes = file_attributes_for(current_file.is_directory);
                info.FileNameLength = static_cast<ULONG>(file_name.size() * 2);
                info.EndOfFile.QuadPart = current_file.file_size;

                if constexpr (std::is_same_v<T, FILE_BOTH_DIR_INFORMATION> || std::is_same_v<T, FILE_ID_BOTH_DIR_INFORMATION>)
                {
                    const auto short_name_length = std::min(current_file.short_name.size(), std::size(info.ShortName));
                    info.ShortNameLength = static_cast<char>(short_name_length * sizeof(char16_t));
                    std::ranges::copy_n(current_file.short_name.begin(), short_name_length, info.ShortName);
                }

                object.set_address(file_information + new_offset);
                object.write(info);

                c.emu.write_memory(object.value() + offsetof(T, FileName), file_name.data(), info.FileNameLength);

                ++current_index;
                current_offset = end_offset;
            } while ((query_flags & SL_RETURN_SINGLE_ENTRY) == 0 && current_index < enum_state.files.size());

            if ((query_flags & SL_NO_CURSOR_UPDATE) == 0)
            {
                enum_state.current_index = current_index;
            }

            IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
            block.Information = current_offset;
            io_status_block.write(block);

            return current_index <= enum_state.files.size() ? STATUS_SUCCESS : STATUS_NO_MORE_FILES;
        }

        NTSTATUS handle_NtQueryDirectoryFileEx(const syscall_context& c, const handle file_handle, const handle /*event_handle*/,
                                               const EMULATOR_CAST(emulator_pointer, PIO_APC_ROUTINE) /*apc_routine*/,
                                               const emulator_pointer /*apc_context*/,
                                               const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                               const uint64_t file_information, const uint32_t length, const uint32_t info_class,
                                               const ULONG query_flags,
                                               const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> file_name)
        {
            if (!is_file_information_class(info_class))
            {
                c.win_emu.log.error("Unsupported NtQueryDirectoryFile info class: 0x%X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            auto* f = c.proc.files.get(file_handle);
            if (!f || !f->is_directory())
            {
                return STATUS_INVALID_HANDLE;
            }

            if (info_class == FileDirectoryInformation)
            {
                return handle_file_enumeration<FILE_DIRECTORY_INFORMATION>(c, io_status_block, file_information, length, query_flags,
                                                                           file_name, f);
            }

            if (info_class == FileFullDirectoryInformation)
            {
                return handle_file_enumeration<FILE_FULL_DIR_INFORMATION>(c, io_status_block, file_information, length, query_flags,
                                                                          file_name, f);
            }

            if (info_class == FileBothDirectoryInformation)
            {
                return handle_file_enumeration<FILE_BOTH_DIR_INFORMATION>(c, io_status_block, file_information, length, query_flags,
                                                                          file_name, f);
            }

            if (info_class == FileIdBothDirectoryInformation)
            {
                return handle_file_enumeration<FILE_ID_BOTH_DIR_INFORMATION>(c, io_status_block, file_information, length, query_flags,
                                                                             file_name, f);
            }

            c.win_emu.log.error("Unsupported query directory file info class: %X\n", info_class);
            c.emu.stop();

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtQueryDirectoryFile(const syscall_context& c, const handle file_handle, const handle event_handle,
                                             const EMULATOR_CAST(emulator_pointer, PIO_APC_ROUTINE) apc_routine,
                                             const emulator_pointer apc_context,
                                             const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                             const uint64_t file_information, const uint32_t length, const uint32_t info_class,
                                             const BOOLEAN return_single_entry,
                                             const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> file_name,
                                             const BOOLEAN restart_scan)
        {
            ULONG query_flags = 0;
            if (return_single_entry)
            {
                query_flags |= SL_RETURN_SINGLE_ENTRY;
            }
            if (restart_scan)
            {
                query_flags |= SL_RESTART_SCAN;
            }
            return handle_NtQueryDirectoryFileEx(c, file_handle, event_handle, apc_routine, apc_context, io_status_block, file_information,
                                                 length, info_class, query_flags, file_name);
        }

        NTSTATUS handle_NtQueryInformationFile(const syscall_context& c, const handle file_handle,
                                               const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                               const uint64_t file_information, uint32_t length, const uint32_t info_class)
        {
            if (!is_file_information_class(info_class))
            {
                return STATUS_INVALID_INFO_CLASS;
            }

            if ((info_class == FileCompressionInformation && length < sizeof(FILE_COMPRESSION_INFORMATION)) ||
                (info_class == FileNetworkOpenInformation && length < sizeof(FILE_NETWORK_OPEN_INFORMATION)))
            {
                return STATUS_INFO_LENGTH_MISMATCH;
            }

            auto block = io_status_block.try_read();
            if (!block.has_value())
            {
                return STATUS_ACCESS_VIOLATION;
            }

            const auto _ = utils::finally([&] {
                if (io_status_block)
                {
                    (void)io_status_block.try_write(block.value());
                }
            });

            const auto ret = [&](const NTSTATUS status, uint64_t size = 0) {
                block->Status = status;
                block->Information = size;
                return status;
            };

            const auto write_information = [&](const uint64_t address, const void* information, const size_t information_size,
                                               const NTSTATUS status = STATUS_SUCCESS) {
                if (length < information_size)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                c.emu.write_memory(address, information, information_size);
                return ret(status, information_size);
            };

            const auto write_name_information = [&](const std::u16string_view name, const uint64_t address) {
                if (length < sizeof(FILE_NAME_INFORMATION))
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                constexpr auto name_offset = offsetof(FILE_NAME_INFORMATION, FileName);
                const auto name_length = static_cast<ULONG>(name.size() * sizeof(char16_t));
                const auto copy_length = std::min<size_t>(name_length, length - name_offset);
                std::vector<std::byte> information(name_offset + copy_length);
                std::memcpy(information.data(), &name_length, sizeof(name_length));
                if (copy_length)
                {
                    std::memcpy(information.data() + name_offset, name.data(), copy_length);
                }

                const auto status = copy_length == name_length ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
                return write_information(address, information.data(), information.size(), status);
            };

            if (const auto* container = c.proc.devices.get(file_handle))
            {
                if (const auto* pipe = container->get_internal_device<named_pipe>())
                {
                    switch (info_class)
                    {
                    case FileModeInformation: {
                        const auto information = FILE_MODE_INFORMATION{pipe->create_options & FILE_MODE_MASK};
                        return write_information(file_information, &information, sizeof(information));
                    }
                    case FileAccessInformation: {
                        const auto information = FILE_ACCESS_INFORMATION{container->granted_access};
                        return write_information(file_information, &information, sizeof(information));
                    }
                    case FilePipeInformation: {
                        const auto information = std::array<ULONG, 2>{pipe->read_mode, pipe->completion_mode};
                        return write_information(file_information, &information, sizeof(information));
                    }
                    case FileNameInformation: {
                        if (length < sizeof(FILE_NAME_INFORMATION))
                        {
                            return ret(STATUS_INFO_LENGTH_MISMATCH);
                        }
                        if (pipe->is_directory())
                        {
                            return ret(STATUS_INVALID_PARAMETER);
                        }
                        if (!pipe->server_end && pipe->is_disconnected())
                        {
                            return ret(STATUS_PIPE_DISCONNECTED);
                        }

                        constexpr std::u16string_view prefix = u"\\Device\\NamedPipe\\";
                        std::u16string_view name = pipe->name;
                        if (utils::string::starts_with_ignore_case(name, prefix))
                        {
                            name.remove_prefix(prefix.size() - 1);
                        }

                        return write_name_information(name, file_information);
                    }
                    case FileStandardInformation: {
                        FILE_STANDARD_INFORMATION information{};
                        information.NumberOfLinks = 1;
                        return write_information(file_information, &information, sizeof(information));
                    }
                    default:
                        return ret(STATUS_INVALID_INFO_CLASS);
                    }
                }
            }

            const auto* f = c.proc.files.get(file_handle);
            if (!f)
            {
                const auto object_handle = c.proc.resolve_object_pseudo_handle(file_handle, c.vcpu.active_thread);
                auto* store = c.proc.get_handle_store(object_handle);
                const auto is_other_object = object_handle.value.type != handle_types::device && store && store->get_object(object_handle);
                return ret(is_other_object ? STATUS_OBJECT_TYPE_MISMATCH : STATUS_INVALID_HANDLE);
            }

            if (info_class == FileAttributeTagInformation)
            {
                if (!f->handle && !f->is_directory())
                {
                    return ret(STATUS_NOT_SUPPORTED);
                }

                constexpr auto required_length = sizeof(FILE_ATTRIBUTE_TAG_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                const emulator_object<FILE_ATTRIBUTE_TAG_INFORMATION> info{c.emu, file_information};
                FILE_ATTRIBUTE_TAG_INFORMATION i{};

                i.FileAttributes = file_attributes_for(f->is_directory());

                info.write(i);

                return ret(STATUS_SUCCESS, required_length);
            }

            if (info_class == FileIsRemoteDeviceInformation)
            {
                if (!f->handle)
                {
                    return ret(STATUS_NOT_SUPPORTED);
                }

                constexpr auto required_length = sizeof(FILE_IS_REMOTE_DEVICE_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                const emulator_object<FILE_IS_REMOTE_DEVICE_INFORMATION> info{c.emu, file_information};
                FILE_IS_REMOTE_DEVICE_INFORMATION i{};

                i.IsRemote = FALSE;

                info.write(i);

                return ret(STATUS_SUCCESS, required_length);
            }

            if (info_class == FileRemoteProtocolInformation)
            {
                return ret(STATUS_INVALID_PARAMETER);
            }

            if (info_class == FileCaseSensitiveInformation)
            {
                constexpr auto required_length = sizeof(FILE_CASE_SENSITIVE_INFORMATION);
                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                c.emu.write_memory(file_information, FILE_CASE_SENSITIVE_INFORMATION{});
                return ret(STATUS_SUCCESS, required_length);
            }

            if (info_class == FileStorageReserveIdInformation || info_class == FileNetworkOpenInformation)
            {
                if (!(f->access_mask & (FILE_READ_ATTRIBUTES | GENERIC_READ | GENERIC_ALL)))
                {
                    return ret(STATUS_ACCESS_DENIED);
                }

                if (info_class == FileNetworkOpenInformation)
                {
                    const auto file_stat = f->handle.stat();
                    if (!file_stat)
                    {
                        return ret(STATUS_INVALID_HANDLE);
                    }

                    FILE_NETWORK_OPEN_INFORMATION info{};
                    fill_network_open_information(info, *file_stat, c.win_emu.uses_relative_time());
                    info.EndOfFile.QuadPart = f->is_directory() ? 0LL : file_stat->st_size;
                    info.AllocationSize.QuadPart = file_allocation_size(info.EndOfFile.QuadPart);
                    return write_information(file_information, &info, sizeof(info));
                }

                const FILE_STORAGE_RESERVE_ID_INFORMATION info{StorageReserveIdNone};
                return write_information(file_information, &info, sizeof(info));
            }

            if (info_class == FileCompressionInformation)
            {
                FILE_COMPRESSION_INFORMATION info{};
                if (f->handle)
                {
                    info.CompressedFileSize.QuadPart = f->handle.size();
                }

                c.emu.write_memory(file_information, info);
                return ret(STATUS_SUCCESS, sizeof(info));
            }

            if (info_class == FileIdInformation)
            {
                constexpr auto required_length = sizeof(FILE_ID_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                struct compat_stat file_stat{};
                if (!read_file_stat(f->handle, file_stat))
                {
                    return ret(STATUS_INVALID_HANDLE);
                }

                const emulator_object<FILE_ID_INFORMATION> info{c.emu, file_information};
                FILE_ID_INFORMATION i{};

                i.VolumeSerialNumber = f->drive_number;
                memset(&i.FileId, 0, sizeof(i.FileId));
                memcpy(&i.FileId.Identifier[0], &file_stat.st_ino, sizeof(file_stat.st_ino));

                info.write(i);

                return ret(STATUS_SUCCESS, required_length);
            }

            if (info_class == FileStreamInformation)
            {
                const std::u16string stream_name = u"::$DATA";
                const auto stream_name_len = static_cast<uint32_t>(stream_name.size() * sizeof(char16_t));

                const uint32_t required_length = offsetof(FILE_STREAM_INFORMATION, StreamName) + stream_name_len;

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                struct compat_stat file_stat{};
                if (f->handle && !read_file_stat(f->handle, file_stat))
                {
                    return ret(STATUS_INVALID_HANDLE);
                }

                FILE_STREAM_INFORMATION info{};
                info.NextEntryOffset = 0;
                info.StreamNameLength = stream_name_len;

                if (f->is_directory())
                {
                    info.StreamSize.QuadPart = 0;
                    info.StreamAllocationSize.QuadPart = 0;
                }
                else
                {
                    info.StreamSize.QuadPart = file_stat.st_size;
                    info.StreamAllocationSize.QuadPart = file_stat.st_size;
                }

                c.emu.write_memory(file_information, info);
                c.emu.write_memory(file_information + offsetof(FILE_STREAM_INFORMATION, StreamName), stream_name.c_str(), stream_name_len);

                return ret(STATUS_SUCCESS, required_length);
            }

            if (info_class == FileVolumeNameInformation)
            {
                const auto volume_name = f->volume_device_name();
                const auto name_bytes = static_cast<uint32_t>(volume_name.size() * sizeof(char16_t));

                const uint32_t required_length = offsetof(FILE_VOLUME_NAME_INFORMATION, DeviceName) + name_bytes;

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                FILE_VOLUME_NAME_INFORMATION vni{};
                vni.DeviceNameLength = name_bytes;

                c.emu.write_memory(file_information, vni);
                c.emu.write_memory(file_information + offsetof(FILE_VOLUME_NAME_INFORMATION, DeviceName), volume_name.c_str(), name_bytes);

                return ret(STATUS_SUCCESS, required_length);
            }

            const auto all_info = info_class == FileAllInformation;
            size_t all_length = 0;

            if (all_info && length < sizeof(FILE_ALL_INFORMATION))
            {
                return ret(STATUS_INFO_LENGTH_MISMATCH);
            }

            if (info_class == FileBasicInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_BASIC_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                struct compat_stat file_stat{};
                if (f->handle && !read_file_stat(f->handle, file_stat))
                {
                    return STATUS_INVALID_HANDLE;
                }

                const bool is_directory = f->handle ? (file_stat.st_mode & S_IFDIR) != 0 : f->is_directory();

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, BasicInformation);
                }

                const emulator_object<FILE_BASIC_INFORMATION> info{c.emu, address};
                FILE_BASIC_INFORMATION i{};
                i.CreationTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_ctimespec);
                i.LastAccessTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_atimespec);
                i.LastWriteTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_mtimespec);
                i.ChangeTime = i.LastWriteTime;
                i.FileAttributes = file_attributes_for(is_directory);

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileStandardInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_STANDARD_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, StandardInformation);
                }

                const emulator_object<FILE_STANDARD_INFORMATION> info{c.emu, address};
                FILE_STANDARD_INFORMATION i{};
                i.Directory = f->is_directory() ? TRUE : FALSE;
                i.NumberOfLinks = 1;
                if (struct compat_stat file_stat{}; !f->is_directory() && read_file_stat(f->handle, file_stat))
                {
                    i.NumberOfLinks = file_stat.st_nlink;
                }
                i.DeletePending = f->handle.is_delete_pending() ? TRUE : FALSE;

                if (f->handle)
                {
                    i.EndOfFile.QuadPart = f->handle.size();
                    i.AllocationSize.QuadPart = file_allocation_size(i.EndOfFile.QuadPart);
                }

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileInternalInformation || all_info)
            {
                const uint32_t required_length = sizeof(FILE_INTERNAL_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                struct compat_stat file_stat{};
                if (!read_file_stat(f->handle, file_stat) && f->handle)
                {
                    return STATUS_INVALID_HANDLE;
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, InternalInformation);
                }

                const emulator_object<FILE_INTERNAL_INFORMATION> info{c.emu, address};
                FILE_INTERNAL_INFORMATION i{};

                i.IndexNumber.QuadPart = static_cast<LONGLONG>(file_stat.st_ino);

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileEaInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_EA_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, EaInformation);
                }
                const emulator_object<FILE_EA_INFORMATION> info{c.emu, address};
                FILE_EA_INFORMATION i{};

                i.EaSize = 0;

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileAccessInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_ACCESS_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, AccessInformation);
                }

                const emulator_object<FILE_ACCESS_INFORMATION> info{c.emu, address};
                FILE_ACCESS_INFORMATION i{};

                i.AccessFlags = f->access_mask;

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FilePositionInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_POSITION_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, PositionInformation);
                }

                const emulator_object<FILE_POSITION_INFORMATION> info{c.emu, address};
                FILE_POSITION_INFORMATION i{};

                i.CurrentByteOffset.QuadPart = f->handle ? f->handle.tell() : 0;

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileModeInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_MODE_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, ModeInformation);
                }

                const emulator_object<FILE_MODE_INFORMATION> info{c.emu, address};
                FILE_MODE_INFORMATION i{};

                i.Mode = f->file_mode;

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileAlignmentInformation || all_info)
            {
                constexpr auto required_length = sizeof(FILE_ALIGNMENT_INFORMATION);

                if (length < required_length)
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                auto address = file_information;
                if (all_info)
                {
                    address += offsetof(FILE_ALL_INFORMATION, AlignmentInformation);
                }

                const emulator_object<FILE_ALIGNMENT_INFORMATION> info{c.emu, address};
                FILE_ALIGNMENT_INFORMATION i{};

                i.AlignmentRequirement = FILE_BYTE_ALIGNMENT;

                info.write(i);

                if (!all_info)
                {
                    return ret(STATUS_SUCCESS, required_length);
                }

                length -= required_length;
                all_length += required_length;
            }

            if (info_class == FileNameInformation || info_class == FileNormalizedNameInformation || all_info)
            {
                const auto relative_path = u"\\" + windows_path(f->name).without_drive().u16string();
                const auto address = file_information + (all_info ? offsetof(FILE_ALL_INFORMATION, NameInformation) : 0);
                const auto status = write_name_information(relative_path, address);
                if (all_info && (status == STATUS_SUCCESS || status == STATUS_BUFFER_OVERFLOW))
                {
                    return ret(STATUS_SUCCESS, all_length + block->Information);
                }
                return status;
            }

            if (info_class == FileIoCompletionNotificationInformation)
            {
                if (length < sizeof(ULONG))
                {
                    return ret(STATUS_INFO_LENGTH_MISMATCH);
                }

                c.emu.write_memory(file_information, f->completion_notification_flags);
                return ret(STATUS_SUCCESS, sizeof(ULONG));
            }

            c.win_emu.log.error("Unsupported query file info class: 0x%X\n", info_class);
            c.emu.stop();

            return ret(STATUS_NOT_SUPPORTED);
        }

        NTSTATUS handle_NtQueryInformationByName(const syscall_context& c,
                                                 const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                 const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                                 const uint64_t file_information, const uint32_t length, const uint32_t info_class)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!is_file_information_class(info_class))
            {
                c.win_emu.log.error("Unsupported NtQueryInformationByName info class: 0x%X\n", info_class);
                return STATUS_INVALID_INFO_CLASS;
            }

            IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
            block.Status = STATUS_SUCCESS;
            block.Information = 0;

            const auto _ = utils::finally([&] {
                if (io_status_block)
                {
                    (void)io_status_block.try_write(block);
                }
            });

            const auto attributes = object_attributes.read();
            auto filename = resolve_volume_device_path(resolve_system_root_path(c, read_unicode_string(c.emu, attributes.ObjectName)));

            c.win_emu.callbacks.on_generic_access("Query file info", filename);

            const auto ret = [&](const NTSTATUS status) {
                block.Status = status;
                return status;
            };

            if (info_class == FileStatBasicInformation)
            {
                block.Information = sizeof(EMU_FILE_STAT_BASIC_INFORMATION);

                if (length < block.Information)
                {
                    return ret(STATUS_BUFFER_OVERFLOW);
                }

                const auto filepath = windows_path(filename);
                if (filepath.is_relative())
                {
                    return ret(STATUS_OBJECT_NAME_NOT_FOUND);
                }

                const auto file_stat_result = c.win_emu.file_sys.stat(filepath);
                if (!file_stat_result)
                {
                    return ret(STATUS_OBJECT_NAME_NOT_FOUND);
                }

                const auto& file_stat = *file_stat_result;

                const auto is_directory = (file_stat.st_mode & S_IFDIR) != 0;

                EMU_FILE_STAT_BASIC_INFORMATION i{};

                i.CreationTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_ctimespec);
                i.LastAccessTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_atimespec);
                i.LastWriteTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_mtimespec);
                i.ChangeTime = i.LastWriteTime;
                i.FileAttributes = file_attributes_for(is_directory);

                const auto file_size = is_directory ? 0LL : file_stat.st_size;
                i.EndOfFile.QuadPart = file_size;
                i.AllocationSize.QuadPart = file_allocation_size(file_size);

                c.emu.write_memory(file_information, i);

                return ret(STATUS_SUCCESS);
            }

            c.win_emu.log.error("Unsupported query name info class: %X\n", info_class);
            c.emu.stop();

            return ret(STATUS_NOT_SUPPORTED);
        }

        void commit_file_data(const std::string_view data, memory_interface& emu,
                              const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const uint64_t buffer)
        {
            if (io_status_block)
            {
                IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                block.Information = data.size();
                io_status_block.write(block);
            }

            emu.write_memory(buffer, data.data(), data.size());
        }

        void write_lock_io_status(const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const NTSTATUS status,
                                  const uint64_t information = 0)
        {
            if (!io_status_block)
            {
                return;
            }

            IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
            block.Status = status;
            block.Information = information;
            io_status_block.write(block);
        }

        // Lock offsets are unsigned (LockFileEx takes them as two DWORDs), so a lock far past the end of the file, such as one at
        // 0xFFFFFFFF00000000, is valid.
        std::optional<uint64_t> get_lock_range_end(const LARGE_INTEGER& byte_offset, const LARGE_INTEGER& length)
        {
            if (length.QuadPart == 0)
            {
                return std::nullopt;
            }

            const auto offset = static_cast<uint64_t>(byte_offset.QuadPart);
            const auto range_length = static_cast<uint64_t>(length.QuadPart);
            if (offset > std::numeric_limits<uint64_t>::max() - range_length)
            {
                return std::nullopt;
            }

            return offset + range_length;
        }

        bool does_lock_range_overlap(const file_lock_range& existing, const uint64_t offset, const uint64_t end)
        {
            const auto existing_end = existing.offset + existing.length;
            return existing.offset < end && offset < existing_end;
        }

        // WoW64 hands the native syscall a scratch status block of its own and keeps the address of the caller's
        // 32-bit block in its Pointer field. That 32-bit block is what an overlapped caller and its completion routine
        // read, so it has to be fetched before the scratch block is written. Only calls through the WoW64 thunks follow
        // this convention; 64-bit code in the same process leaves Pointer undefined. wow64.dll does not export its
        // NtReadFile/NtWriteFile thunks, so a call counts as thunked when the 64-bit syscall stub returns into wow64.dll,
        // and the 32-bit block must still be writable memory the 32-bit side can reach.
        uint64_t wow64_io_status_block_address(const syscall_context& c,
                                               const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block)
        {
            auto* cpu = dynamic_cast<x86_64_cpu*>(&c.emu);
            if (!c.proc.is_wow64_process || !io_status_block || !cpu)
            {
                return 0;
            }

            uint64_t return_address{};
            if (!cpu->try_read_memory(cpu->read_stack_pointer(), &return_address, sizeof(return_address)))
            {
                return 0;
            }

            // wow64cpu's turbo thunks issue NtReadFile/NtWriteFile without an APC directly, with the same convention.
            const auto* caller = c.win_emu.mod_manager.find_by_address(return_address);
            if (!caller || (!utils::string::equals_ignore_case(std::string_view{caller->name}, std::string_view{"wow64.dll"}) &&
                            !utils::string::equals_ignore_case(std::string_view{caller->name}, std::string_view{"wow64cpu.dll"})))
            {
                return 0;
            }

            const uint64_t address = io_status_block.read().Pointer;
            constexpr uint64_t status_block_size = sizeof(IO_STATUS_BLOCK<EmulatorTraits<Emu32>>);
            if (address == 0 || address > std::numeric_limits<uint32_t>::max() - status_block_size + 1)
            {
                return 0;
            }

            const auto region = c.win_emu.memory.get_region_info(address);
            if (!region.is_committed || region.start + region.length < address + status_block_size ||
                !is_writable(region.permissions.common))
            {
                return 0;
            }

            return address;
        }

        // Completion of an asynchronous (overlapped) file operation: signal the optional completion event and,
        // for an APC-based request (ReadFileEx/WriteFileEx), queue the I/O completion APC on the issuing thread.
        // The APC routine follows the PIO_APC_ROUTINE contract (ApcContext, IoStatusBlock, Reserved); it is
        // delivered the next time the thread enters an alertable wait.
        void deliver_file_io_completion(const syscall_context& c, const uint64_t event, const uint64_t apc_routine,
                                        const uint64_t apc_context,
                                        const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                        const uint64_t wow64_io_status_block, const NTSTATUS status, const uint64_t information)
        {
            const auto status32 = static_cast<uint32_t>(static_cast<ULONG>(status));
            const auto information32 = static_cast<uint32_t>(information);
            if (wow64_io_status_block)
            {
                c.emu.write_memory(wow64_io_status_block, &status32, sizeof(status32));
                c.emu.write_memory(wow64_io_status_block + sizeof(status32), &information32, sizeof(information32));
            }

            if (event)
            {
                if (auto* e = c.proc.events.get(event))
                {
                    c.win_emu.signal_event(*e);
                }
            }

            if (apc_routine)
            {
                c.thread().queue_user_apc({
                    .flags = 0,
                    .apc_routine = apc_routine,
                    .apc_argument1 = apc_context,
                    .apc_argument2 = wow64_io_status_block ? wow64_io_status_block : io_status_block.value(),
                    .apc_argument3 = 0,
                    .restamp_io_status_block = wow64_io_status_block != 0,
                    .io_status = static_cast<int32_t>(status32),
                    .io_information = information32,
                });
                c.win_emu.wake_idle_vcpu();
            }
        }

        // Windows completes I/O on a file bound to a completion port asynchronously: even a read served from the
        // cache returns STATUS_PENDING, and success or end of file reaches the caller through the packet.
        NTSTATUS complete_file_io(const syscall_context& c, const file& f, const uint64_t event, const uint64_t apc_routine,
                                  const uint64_t apc_context, const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                  const uint64_t wow64_io_status_block, const NTSTATUS status, const uint64_t information)
        {
            deliver_file_io_completion(c, event, apc_routine, apc_context, io_status_block, wow64_io_status_block, status, information);
            if (!f.completion_association)
            {
                return status;
            }

            io_device_context context{c.emu};
            context.event = c.proc.reference_of(make_handle(event));
            context.event_low_bit = (event & 1) != 0;
            context.apc_context = apc_context;
            context.io_status_block = io_status_block;
            context.completion_port = f.completion_association->completion_port;
            context.completion_key = f.completion_association->key;
            io_device::queue_io_completion(c.win_emu, context);

            return STATUS_PENDING;
        }

        NTSTATUS handle_pipe_io(const syscall_context& c, const handle file_handle, const uint64_t event, const uint64_t apc_routine,
                                const uint64_t apc_context, const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                const uint64_t wow64_io_status_block, const uint64_t buffer, const ULONG length, const bool reading)
        {
            auto* container = c.proc.devices.get(file_handle);
            auto* pipe = container ? container->get_internal_device<named_pipe>() : nullptr;
            if (!pipe)
            {
                return STATUS_OBJECT_TYPE_MISMATCH;
            }
            io_device_context context{c.emu};
            context.source_handle = file_handle;
            context.event = c.proc.reference_of(make_handle(event));
            if (event != 0 && !context.event)
            {
                return STATUS_INVALID_HANDLE;
            }
            context.event_low_bit = (event & 1) != 0;
            context.apc_routine = apc_routine;
            context.apc_context = apc_context;
            context.io_status_block = io_status_block;
            context.input_buffer = buffer;
            context.input_buffer_length = length;
            context.output_buffer = buffer;
            context.output_buffer_length = length;
            context.vcpu = &c.vcpu;
            if (wow64_io_status_block)
            {
                context.wow64_io_status_block.set_address(wow64_io_status_block);
            }
            return pipe->start_io(c.win_emu, container->prepare_io_context(context), reading);
        }

        NTSTATUS check_completion_event(const syscall_context& c, handle event);

        NTSTATUS handle_NtReadFile(const syscall_context& c, const handle file_handle, const uint64_t event, const uint64_t apc_routine,
                                   const uint64_t apc_context,
                                   const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const uint64_t buffer,
                                   const ULONG length, const emulator_object<LARGE_INTEGER> byte_offset,
                                   const emulator_object<ULONG> /*key*/)
        {
            const auto wow64_io_status_block = wow64_io_status_block_address(c, io_status_block);

            if (file_handle == STDIN_HANDLE)
            {
                if (const auto status = probe_range(c.win_emu, io_status_block.value(), sizeof(IO_STATUS_BLOCK<EmulatorTraits<Emu64>>),
                                                    memory_permission::write);
                    status != STATUS_SUCCESS)
                {
                    return status;
                }
                if (length != 0)
                {
                    if (const auto status = probe_range(c.win_emu, buffer, length, memory_permission::write); status != STATUS_SUCCESS)
                    {
                        return status;
                    }
                }
                if (const auto status = check_completion_event(c, make_handle(event)); status != STATUS_SUCCESS)
                {
                    return status;
                }
                io_device_context context{c.emu};
                context.source_handle = file_handle;
                context.event = c.proc.reference_of(make_handle(event));
                if (event != 0 && !context.event)
                {
                    return STATUS_INVALID_HANDLE;
                }
                context.event_low_bit = (event & 1) != 0;
                context.apc_routine = apc_routine;
                context.apc_context = apc_context;
                context.io_status_block = io_status_block;
                context.output_buffer = buffer;
                context.output_buffer_length = length;
                context.vcpu = &c.vcpu;
                context.wow64_io_status_block.set_address(wow64_io_status_block);
                return read_console_input(c.win_emu, context);
            }

            if (const auto* container = c.proc.devices.get(file_handle); container && container->get_internal_device<named_pipe>())
            {
                return handle_pipe_io(c, file_handle, event, apc_routine, apc_context, io_status_block, wow64_io_status_block, buffer,
                                      length, true);
            }

            std::string temp_buffer{};
            temp_buffer.resize(length);

            if (file_handle == NUL_HANDLE)
            {
                if (io_status_block)
                {
                    IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                    block.Information = 0;
                    io_status_block.write(block);
                }

                return STATUS_SUCCESS;
            }

            const auto* f = c.proc.files.get(file_handle);
            if (!f)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (f->completion_association && apc_routine)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (byte_offset)
            {
                const auto offset = byte_offset.read();
                const bool use_current_file_pointer = offset.LowPart == FILE_USE_FILE_POINTER_POSITION && offset.HighPart == -1;

                if (!use_current_file_pointer)
                {
                    if (offset.QuadPart < 0)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }

                    if (!f->handle.seek_to(offset.QuadPart))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
            }

            const auto bytes_read = f->handle.read(std::as_writable_bytes(std::span(temp_buffer)));

            if (bytes_read > 0)
            {
                commit_file_data(std::string_view(temp_buffer.data(), bytes_read), c.emu, io_status_block, buffer);
                return complete_file_io(c, *f, event, apc_routine, apc_context, io_status_block, wow64_io_status_block, STATUS_SUCCESS,
                                        bytes_read);
            }

            const auto status = length > 0 ? STATUS_END_OF_FILE : STATUS_SUCCESS;

            if (io_status_block)
            {
                IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                block.Status = status;
                block.Information = 0;
                io_status_block.write(block);
            }

            return complete_file_io(c, *f, event, apc_routine, apc_context, io_status_block, wow64_io_status_block, status, 0);
        }

        namespace
        {
            void write_io_status_block(const syscall_context& c, const uint64_t address, const NTSTATUS status)
            {
                if (c.proc.is_wow64_process)
                {
                    emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu32>>>{c.emu, address}.write({.Status = status, .Information = 0});
                }
                else
                {
                    emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>>{c.emu, address}.write({.Status = status, .Information = 0});
                }
            }

            // Completes the matching change watches the way cancelled requests complete, so that waits on their events or
            // on the directory itself end.
            template <typename Predicate>
            size_t cancel_change_watches(const syscall_context& c, file& directory, const Predicate& matches)
            {
                std::vector<object_reference> completion_events{};
                const auto cancelled = std::erase_if(directory.change_watches, [&](directory_change_watch& watch) {
                    if (!matches(watch))
                    {
                        return false;
                    }

                    if (watch.io_status_block != 0)
                    {
                        write_io_status_block(c, watch.io_status_block, STATUS_CANCELLED);
                    }

                    completion_events.push_back(watch.event);
                    return true;
                });

                // Signaling evaluates the released waiters right away, so it runs once the cancelled watches are gone.
                for (auto& event_reference : completion_events)
                {
                    if (auto* event = c.proc.get_object_as<sogen::event>(event_reference))
                    {
                        c.win_emu.signal_event(*event);
                    }
                    io_completion_wait::release_reference(c.proc, event_reference);
                }

                if (cancelled != 0)
                {
                    c.win_emu.wake_idle_vcpus(c.win_emu.ready_unlisted_waiters(directory));
                }

                return cancelled;
            }

            // On Windows the file cache and the file's mapped views share pages, so a write shows in its views.
            void write_to_mapped_views(const syscall_context& c, const guest_file& file, const int64_t position,
                                       const std::span<const std::byte> written)
            {
                if (written.empty() || position < 0 || !c.proc.section_views.has_file_storages())
                {
                    return;
                }

                const auto identity = file.get_identity();
                const auto info = file.stat();
                if (identity && info)
                {
                    c.proc.section_views.write_file_storage(*identity, static_cast<uint64_t>(position), written,
                                                            section_view_manager::get_file_stamp(*info));
                }
            }
        }

        NTSTATUS handle_NtCancelIoFile(const syscall_context& c, const handle file_handle,
                                       const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block)
        {
            if (!io_status_block)
            {
                return STATUS_INVALID_PARAMETER;
            }
            const auto resolved = file_handle == STDIN_HANDLE && c.proc.console_handle.bits
                                      ? c.proc.console_handle
                                      : c.proc.resolve_object_pseudo_handle(file_handle, c.vcpu.active_thread);
            if (auto* device = c.proc.devices.get(resolved))
            {
                device->cancel_io(c.win_emu, 0, c.thread().id);
            }
            else if (auto* f = c.proc.files.get(resolved))
            {
                cancel_change_watches(c, *f, [&](const directory_change_watch& watch) { return watch.thread_id == c.thread().id; });
            }
            else if (resolved != STDIN_HANDLE && resolved != STDOUT_HANDLE && resolved != CONSOLE_HANDLE && resolved != NUL_HANDLE)
            {
                return STATUS_INVALID_HANDLE;
            }
            if (c.proc.is_wow64_process)
            {
                emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu32>>>{c.emu, io_status_block.value()}.write({});
            }
            else
            {
                io_status_block.write({});
            }
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCancelIoFileEx(const syscall_context& c, const handle file_handle,
                                         const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_request_to_cancel,
                                         const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block)
        {
            if (!io_status_block)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto resolved_handle = file_handle == STDIN_HANDLE
                                             ? c.proc.console_handle
                                             : c.proc.resolve_object_pseudo_handle(file_handle, c.vcpu.active_thread);
            auto* device = c.proc.devices.get(resolved_handle);
            if (!device)
            {
                auto* f = c.proc.files.get(resolved_handle);
                if (!f)
                {
                    return STATUS_INVALID_HANDLE;
                }

                const auto request = io_request_to_cancel.value();
                const auto cancelled = cancel_change_watches(
                    c, *f, [&](const directory_change_watch& watch) { return request == 0 || watch.io_status_block == request; });
                const auto status = cancelled != 0 ? STATUS_SUCCESS : STATUS_NOT_FOUND;
                write_io_status_block(c, io_status_block.value(), status);
                return status;
            }

            const auto status = device->cancel_io(c.win_emu, io_request_to_cancel.value()) ? STATUS_SUCCESS : STATUS_NOT_FOUND;
            write_io_status_block(c, io_status_block.value(), status);
            return status;
        }

        NTSTATUS handle_NtWriteFile(const syscall_context& c, const handle file_handle, const uint64_t event, const uint64_t apc_routine,
                                    const uint64_t apc_context,
                                    const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const uint64_t buffer,
                                    const ULONG length, const emulator_object<LARGE_INTEGER> byte_offset,
                                    const emulator_object<ULONG> /*key*/)
        {
            const auto wow64_io_status_block = wow64_io_status_block_address(c, io_status_block);

            if (const auto* container = c.proc.devices.get(file_handle); container && container->get_internal_device<named_pipe>())
            {
                return handle_pipe_io(c, file_handle, event, apc_routine, apc_context, io_status_block, wow64_io_status_block, buffer,
                                      length, false);
            }

            std::string temp_buffer{};
            temp_buffer.resize(length);
            c.emu.read_memory(buffer, temp_buffer.data(), temp_buffer.size());

            if (file_handle == STDOUT_HANDLE)
            {
                if (io_status_block)
                {
                    IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                    block.Information = length;
                    io_status_block.write(block);
                }

                c.win_emu.callbacks.on_stdout(temp_buffer);

                return STATUS_SUCCESS;
            }

            if (file_handle == NUL_HANDLE)
            {
                if (io_status_block)
                {
                    IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                    block.Information = length;
                    io_status_block.write(block);
                }

                return STATUS_SUCCESS;
            }

            const auto* f = c.proc.files.get(file_handle);
            if (!f)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (!f->handle.is_writable())
            {
                return STATUS_ACCESS_DENIED;
            }

            if (f->completion_association && apc_routine)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (byte_offset)
            {
                const auto offset = byte_offset.read();
                const bool use_end_of_file = offset.LowPart == FILE_WRITE_TO_END_OF_FILE && offset.HighPart == -1;
                const bool use_current_file_pointer = offset.LowPart == FILE_USE_FILE_POINTER_POSITION && offset.HighPart == -1;

                if (use_end_of_file)
                {
                    if (!f->handle.seek_to(0, SEEK_END))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
                else if (!use_current_file_pointer)
                {
                    if (offset.QuadPart < 0)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }

                    if (!f->handle.seek_to(offset.QuadPart))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }
            }

            const auto position = f->handle.tell();
            const auto data = std::as_bytes(std::span(temp_buffer));
            const auto bytes_written = f->handle.write(data);
            const auto flushed = f->handle.flush();
            const auto status = flushed && bytes_written == temp_buffer.size() ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
            write_to_mapped_views(c, f->handle, position, data.first(bytes_written));

            if (io_status_block)
            {
                IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                block.Status = status;
                block.Information = bytes_written;
                io_status_block.write(block);
            }

            return complete_file_io(c, *f, event, apc_routine, apc_context, io_status_block, wow64_io_status_block, status, bytes_written);
        }

        NTSTATUS handle_NtCopyFileChunk(const syscall_context& c, const handle source_handle, const handle destination_handle,
                                        const handle /*event_handle*/,
                                        const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const ULONG length,
                                        const emulator_object<LARGE_INTEGER> source_offset,
                                        const emulator_object<LARGE_INTEGER> destination_offset,
                                        const emulator_object<ULONG> /*source_key*/, const emulator_object<ULONG> /*destination_key*/,
                                        const ULONG /*flags*/)
        {
            const auto* source = c.proc.files.get(source_handle);
            const auto* destination = c.proc.files.get(destination_handle);
            if (!source || !destination || !source->handle || !destination->handle)
            {
                return STATUS_INVALID_HANDLE;
            }

            if (!destination->handle.is_writable())
            {
                return STATUS_ACCESS_DENIED;
            }

            if (source_offset)
            {
                const auto offset = source_offset.read();
                if (offset.QuadPart < 0 || !source->handle.seek_to(offset.QuadPart))
                {
                    return STATUS_INVALID_PARAMETER;
                }
            }

            std::string temp_buffer{};
            temp_buffer.resize(length);
            const auto bytes_read = source->handle.read(std::as_writable_bytes(std::span(temp_buffer)));

            if (destination_offset)
            {
                const auto offset = destination_offset.read();
                if (offset.QuadPart < 0 || !destination->handle.seek_to(offset.QuadPart))
                {
                    return STATUS_INVALID_PARAMETER;
                }
            }

            const auto position = destination->handle.tell();
            const auto chunk = std::as_bytes(std::span(temp_buffer).first(bytes_read));
            const auto bytes_written = destination->handle.write(chunk);
            (void)destination->handle.flush();
            write_to_mapped_views(c, destination->handle, position, chunk.first(bytes_written));

            if (io_status_block)
            {
                IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
                block.Information = bytes_written;
                io_status_block.write(block);
            }

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtLockFile(const syscall_context& c, const handle file_handle, const handle /*event_handle*/,
                                   const uint64_t /*apc_routine*/, const uint64_t /*apc_context*/,
                                   const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                   const emulator_object<LARGE_INTEGER> byte_offset, const emulator_object<LARGE_INTEGER> length,
                                   const ULONG key, const BOOLEAN fail_immediately, const BOOLEAN exclusive_lock)
        {
            if (!io_status_block || !byte_offset || !length)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto* f = c.proc.files.get(file_handle);
            if (!f || !f->is_file())
            {
                write_lock_io_status(io_status_block, STATUS_INVALID_HANDLE);
                return STATUS_INVALID_HANDLE;
            }

            const auto lock_offset = byte_offset.read();
            const auto lock_length = length.read();
            const auto lock_end = get_lock_range_end(lock_offset, lock_length);
            if (!lock_end)
            {
                write_lock_io_status(io_status_block, STATUS_INVALID_LOCK_RANGE);
                return STATUS_INVALID_LOCK_RANGE;
            }

            const auto offset = static_cast<uint64_t>(lock_offset.QuadPart);
            const auto range_length = static_cast<uint64_t>(lock_length.QuadPart);
            const auto is_exclusive = exclusive_lock != FALSE;
            const auto lock_key = f->handle.path().u16string();
            const auto owner = c.proc.reference_of(file_handle);

            if (const auto lock_it = c.proc.file_locks.find(lock_key); lock_it != c.proc.file_locks.end())
            {
                for (const auto& existing : lock_it->second.locks)
                {
                    if (existing.owner == owner || !does_lock_range_overlap(existing, offset, *lock_end))
                    {
                        continue;
                    }

                    if (!existing.exclusive && !is_exclusive)
                    {
                        continue;
                    }

                    // Blocking lock completion is not modeled yet; surface the conflict immediately.
                    (void)fail_immediately;
                    write_lock_io_status(io_status_block, STATUS_LOCK_NOT_GRANTED);
                    return STATUS_LOCK_NOT_GRANTED;
                }
            }

            c.proc.file_locks[lock_key].locks.push_back(file_lock_range{
                .offset = offset,
                .length = range_length,
                .key = key,
                .exclusive = is_exclusive,
                .owner = owner,
            });

            write_lock_io_status(io_status_block, STATUS_SUCCESS);
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtUnlockFile(const syscall_context& c, const handle file_handle,
                                     const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                     const emulator_object<LARGE_INTEGER> byte_offset, const emulator_object<LARGE_INTEGER> length,
                                     const ULONG key)
        {
            if (!io_status_block || !byte_offset || !length)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto* f = c.proc.files.get(file_handle);
            if (!f || !f->is_file())
            {
                write_lock_io_status(io_status_block, STATUS_INVALID_HANDLE);
                return STATUS_INVALID_HANDLE;
            }

            const auto lock_offset = byte_offset.read();
            const auto lock_length = length.read();
            if (!get_lock_range_end(lock_offset, lock_length))
            {
                write_lock_io_status(io_status_block, STATUS_INVALID_LOCK_RANGE);
                return STATUS_INVALID_LOCK_RANGE;
            }

            const auto offset = static_cast<uint64_t>(lock_offset.QuadPart);
            const auto range_length = static_cast<uint64_t>(lock_length.QuadPart);
            const auto lock_key = f->handle.path().u16string();
            const auto lock_it = c.proc.file_locks.find(lock_key);
            if (lock_it == c.proc.file_locks.end())
            {
                write_lock_io_status(io_status_block, STATUS_RANGE_NOT_LOCKED);
                return STATUS_RANGE_NOT_LOCKED;
            }

            auto& locks = lock_it->second.locks;
            const auto owner = c.proc.reference_of(file_handle);
            const auto entry = std::ranges::find_if(locks, [&](const file_lock_range& existing) {
                return existing.owner == owner && existing.offset == offset && existing.length == range_length && existing.key == key;
            });

            if (entry == locks.end())
            {
                write_lock_io_status(io_status_block, STATUS_RANGE_NOT_LOCKED);
                return STATUS_RANGE_NOT_LOCKED;
            }

            locks.erase(entry);
            if (locks.empty())
            {
                c.proc.file_locks.erase(lock_it);
            }

            write_lock_io_status(io_status_block, STATUS_SUCCESS);
            return STATUS_SUCCESS;
        }

        constexpr std::u16string map_mode(const ACCESS_MASK desired_access, const ULONG create_disposition)
        {
            const auto wants_write =
                (desired_access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA)) != 0;
            const auto wants_read =
                (desired_access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA | FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE)) != 0;

            // A handle only appends when it may append but not write: FILE_GENERIC_WRITE grants both, and its writes go to the
            // offset they name.
            const auto may_write_anywhere = (desired_access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA)) != 0;
            if ((desired_access & FILE_APPEND_DATA) != 0 && !may_write_anywhere)
            {
                return u"a+b";
            }

            switch (create_disposition)
            {
            case FILE_CREATE:
            case FILE_SUPERSEDE:
                if (wants_write)
                {
                    return wants_read ? u"w+b" : u"wb";
                }
                break;

            case FILE_OPEN:
            case FILE_OPEN_IF:
                if (wants_write)
                {
                    return u"r+b";
                }
                if (wants_read)
                {
                    return u"rb";
                }
                break;

            case FILE_OVERWRITE:
            case FILE_OVERWRITE_IF:
                if (wants_write)
                {
                    return u"w+b";
                }
                break;

            default:
                break;
            }

            return {};
        }

        std::optional<std::u16string_view> get_io_device_name(const std::u16string_view filename, const device_registry& registry)
        {
            constexpr std::u16string_view device_prefix = u"\\Device\\";
            if (filename.starts_with(device_prefix))
            {
                return filename.substr(device_prefix.size());
            }

            constexpr std::u16string_view unc_prefix = u"\\??\\";
            if (!filename.starts_with(unc_prefix))
            {
                return std::nullopt;
            }

            const auto path = filename.substr(unc_prefix.size());

            if (registry.is_dos_alias(path))
            {
                return path;
            }

            return std::nullopt;
        }

        NTSTATUS handle_named_pipe_create(const syscall_context& c, const emulator_object<handle>& out_handle,
                                          const std::u16string_view filename, const OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>& attributes,
                                          ACCESS_MASK desired_access, const ULONG create_options)
        {
            c.win_emu.callbacks.on_generic_access("Creating/opening named pipe", filename);

            io_device_creation_data data{};

            std::u16string device_name = u"NamedPipe";

            io_device_container container{device_name, c.win_emu, data};

            if (auto* pipe_device = container.get_internal_device<named_pipe>())
            {
                pipe_device->name = normalize_named_pipe_path(filename);
                container.granted_access = desired_access;
                pipe_device->create_options = create_options;
                container.inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
                if (windows_path(pipe_device->name) != windows_path(u"\\Device\\NamedPipe\\"))
                {
                    const auto instances = find_named_pipe_instances(c.proc, pipe_device->name);
                    if (!instances.listening)
                    {
                        return instances.any ? STATUS_PIPE_NOT_AVAILABLE : STATUS_OBJECT_NAME_NOT_FOUND;
                    }
                    pipe_device->copy_configuration(*instances.listening);
                    pipe_device->create_options = create_options;
                    pipe_device->endpoint = std::move(instances.listening->unopened_peer);
                }
            }

            const auto handle = c.proc.devices.store(std::move(container));
            out_handle.write(handle);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtCreateFile(const syscall_context& c, const emulator_object<handle> file_handle, ACCESS_MASK desired_access,
                                     const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                     const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                     const emulator_object<LARGE_INTEGER> /*allocation_size*/, ULONG /*file_attributes*/,
                                     ULONG /*share_access*/, ULONG create_disposition, ULONG create_options, uint64_t ea_buffer,
                                     ULONG ea_length)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            constexpr ULONG file_opened = 1;

            if (create_options & FILE_DELETE_ON_CLOSE && !(desired_access & DELETE))
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto attributes = object_attributes.read();
            if (attributes.ObjectName)
            {
                if (const auto status = validate_object_name_length(c, attributes); status != STATUS_SUCCESS)
                {
                    return status;
                }
            }

            std::u16string filename{};

            if (create_options & FILE_OPEN_BY_FILE_ID)
            {
                if (const auto status = resolve_file_id_name(c, attributes, filename); status != STATUS_SUCCESS)
                {
                    return status;
                }

                attributes.RootDirectory = 0;
            }
            else
            {
                filename = read_unicode_string(c.emu, attributes.ObjectName);
            }

            // Check for console device paths
            // Convert to uppercase for case-insensitive comparison
            std::u16string filename_upper = filename;
            std::ranges::transform(filename_upper, filename_upper.begin(), ::towupper);

            filename = resolve_volume_device_path(resolve_system_root_path(c, std::move(filename)));

            if (attributes.RootDirectory && filename.empty())
            {
                handle root_handle{};
                root_handle.bits = attributes.RootDirectory;
                const auto* root_container = c.proc.devices.get(root_handle);
                auto* root_pipe = root_container ? root_container->get_internal_device<named_pipe>() : nullptr;
                if (root_pipe)
                {
                    c.win_emu.callbacks.on_generic_access("Opening anonymous pipe", root_pipe->name);

                    io_device_creation_data data{};
                    io_device_container container{u"NamedPipe", c.win_emu, data};
                    auto* pipe_device = container.get_internal_device<named_pipe>();
                    if (!root_pipe->unopened_peer)
                    {
                        return STATUS_PIPE_NOT_AVAILABLE;
                    }
                    pipe_device->copy_configuration(*root_pipe);
                    container.granted_access = desired_access;
                    pipe_device->create_options = create_options;
                    container.inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
                    pipe_device->endpoint = std::move(root_pipe->unopened_peer);

                    file_handle.write(c.proc.devices.store(std::move(container)));

                    IO_STATUS_BLOCK<EmulatorTraits<Emu64>> iosb{};
                    iosb.Status = STATUS_SUCCESS;
                    iosb.Information = file_opened;
                    io_status_block.write(iosb);
                    return STATUS_SUCCESS;
                }
            }

            // Handle console output device
            if (filename_upper == u"\\??\\CONOUT$" || filename_upper == u"\\DEVICE\\CONOUT$" || filename_upper == u"CONOUT$" ||
                filename_upper == u"\\??\\CON" || filename_upper == u"\\DEVICE\\CONSOLE" || filename_upper == u"CON")
            {
                c.win_emu.callbacks.on_generic_access("Opening console output", filename);
                file_handle.write(STDOUT_HANDLE);
                return STATUS_SUCCESS;
            }

            // Handle console input device
            if (filename_upper == u"\\??\\CONIN$" || filename_upper == u"\\DEVICE\\CONIN$" || filename_upper == u"CONIN$")
            {
                c.win_emu.callbacks.on_generic_access("Opening console input", filename);
                file_handle.write(STDIN_HANDLE);
                return STATUS_SUCCESS;
            }

            // Handle NUL device
            if (filename_upper == u"\\??\\NUL" || filename_upper == u"NUL")
            {
                c.win_emu.callbacks.on_generic_access("Opening NUL", filename);
                file_handle.write(NUL_HANDLE);
                return STATUS_SUCCESS;
            }

            if (is_named_pipe_path(filename))
            {
                return handle_named_pipe_create(c, file_handle, filename, attributes, desired_access, create_options);
            }

            auto printer = utils::finally([&] {
                c.win_emu.callbacks.on_generic_access("Opening file", filename); //
            });

            const auto io_device_name = get_io_device_name(filename, c.win_emu.device_factories());
            if (io_device_name.has_value())
            {
                const auto* registration = c.win_emu.device_factories().find(*io_device_name);
                if (!registration)
                {
                    printer.cancel();
                    c.win_emu.callbacks.on_generic_access("Opening unsupported device", filename);
                    return STATUS_NO_SUCH_DEVICE;
                }

                if (registration->validate_open)
                {
                    const auto status =
                        registration->validate_open({.is_32_bit = needs_32_bit_devices(c.win_emu), .provider = registration->lifetime});
                    if (status != STATUS_SUCCESS)
                    {
                        return status;
                    }
                }

                const io_device_creation_data data{
                    .buffer = ea_buffer,
                    .length = ea_length,
                };

                io_device_container container{std::u16string(*io_device_name), c.win_emu, data};
                if (auto* pipe_device = container.get_internal_device<named_pipe>())
                {
                    pipe_device->create_options = create_options;
                }

                const auto handle = c.proc.devices.store(std::move(container));
                file_handle.write(handle);

                return STATUS_SUCCESS;
            }

            handle root_handle{};
            root_handle.bits = attributes.RootDirectory;
            if (root_handle.value.is_pseudo && (filename == u"\\Reference" || filename == u"\\Connect"))
            {
                file_handle.write(root_handle);
                return STATUS_SUCCESS;
            }

            if (filename == u"\\??\\CONOUT$")
            {
                file_handle.write(STDOUT_HANDLE);
                return STATUS_SUCCESS;
            }

            file f{};
            f.access_mask = desired_access;
            f.inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
            f.file_mode = create_options & FILE_MODE_MASK;
            f.name = std::move(filename);

            if (attributes.RootDirectory)
            {
                const auto* root = c.proc.files.get(attributes.RootDirectory);
                if (!root)
                {
                    return STATUS_INVALID_HANDLE;
                }

                const auto has_separator = root->name.ends_with(u"\\") || root->name.ends_with(u"/");
                f.name = root->name + (has_separator ? u"" : u"\\") + f.name;
            }

            printer.cancel();

            const windows_path path = f.name;

            if (!path.is_absolute())
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            f.drive_number = path.get_drive().value() - 'a' + 1;

            auto& file_sys = c.win_emu.file_sys;

            if (file_sys.is_delete_pending(path))
            {
                return STATUS_DELETE_PENDING;
            }

            if ((create_options & FILE_DELETE_ON_CLOSE) && !file_sys.is_writable(path))
            {
                return STATUS_ACCESS_DENIED;
            }
            const auto existing_stat = file_sys.stat(path);
            const bool file_exists = existing_stat.has_value();

            if (file_exists && (existing_stat->st_mode & S_IFMT) == S_IFDIR)
            {
                if (create_options & FILE_NON_DIRECTORY_FILE)
                {
                    return STATUS_FILE_IS_A_DIRECTORY;
                }

                if (create_disposition == FILE_CREATE)
                {
                    return STATUS_OBJECT_NAME_COLLISION;
                }

                if (create_disposition != FILE_OPEN && create_disposition != FILE_OPEN_IF)
                {
                    return STATUS_ACCESS_DENIED;
                }

                c.win_emu.callbacks.on_generic_access("Opening folder", f.name);

                f.handle = guest_file{file_sys, path};

                const auto handle = c.proc.files.store(std::move(f));
                file_handle.write(handle);

                return STATUS_SUCCESS;
            }

            if (create_options & FILE_DIRECTORY_FILE)
            {
                c.win_emu.callbacks.on_generic_access("Opening folder", f.name);

                if (file_exists)
                {
                    return STATUS_NOT_A_DIRECTORY;
                }

                if (create_disposition != FILE_CREATE && create_disposition != FILE_OPEN_IF)
                {
                    return STATUS_OBJECT_NAME_NOT_FOUND;
                }

                const auto status = file_sys.create_directory(path);
                if (status != STATUS_SUCCESS)
                {
                    return status;
                }

                f.handle = guest_file{file_sys, path};

                const auto handle = c.proc.files.store(std::move(f));
                file_handle.write(handle);

                return STATUS_SUCCESS;
            }

            c.win_emu.callbacks.on_generic_access("Opening file", f.name);

            if (create_disposition == FILE_CREATE && file_exists)
            {
                return STATUS_OBJECT_NAME_COLLISION;
            }

            if ((create_disposition == FILE_OVERWRITE || create_disposition == FILE_OPEN) && !file_exists)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            const auto touch = [&] {
                const auto result = file_sys.open(path, u"ab");
                return result.file ? STATUS_SUCCESS : result.status;
            };

            if (create_disposition == FILE_OPEN_IF && !file_exists)
            {
                if (const auto status = touch(); status != STATUS_SUCCESS)
                {
                    return status;
                }
            }

            std::u16string mode = map_mode(desired_access, create_disposition);

            if (mode.empty() && create_disposition == FILE_CREATE)
            {
                if (const auto status = touch(); status != STATUS_SUCCESS)
                {
                    return status;
                }

                mode = u"rb";
            }

            if (mode.empty() && (desired_access & DELETE))
            {
                mode = u"rb";
            }

            if (mode.empty())
            {
                return STATUS_NOT_SUPPORTED;
            }

            // An appending handle cannot also truncate, so an append-only overwrite empties the existing file first.
            const bool overwrites =
                create_disposition == FILE_SUPERSEDE || create_disposition == FILE_OVERWRITE || create_disposition == FILE_OVERWRITE_IF;
            if (file_exists && overwrites && mode == u"a+b")
            {
                if (const auto truncation = file_sys.open(path, u"wb"); !truncation.file)
                {
                    return truncation.status;
                }
            }

            auto [io, status] = file_sys.open(path, mode);
            if (status != STATUS_SUCCESS)
            {
                return status;
            }

            f.handle = guest_file{file_sys, path, std::move(mode), std::move(io)};
            f.handle.set_delete_on_close((create_options & FILE_DELETE_ON_CLOSE) != 0);

            const auto handle = c.proc.files.store(std::move(f));
            file_handle.write(handle);

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQueryFullAttributesFile(const syscall_context& c,
                                                  const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                                  const emulator_object<FILE_NETWORK_OPEN_INFORMATION> file_information)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!object_attributes)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto attributes = object_attributes.read();
            if (!attributes.ObjectName)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto filename =
                read_unicode_string(c.emu, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>>{c.emu, attributes.ObjectName});

            if (attributes.RootDirectory)
            {
                const auto* root = c.proc.files.get(attributes.RootDirectory);
                if (!root)
                {
                    return STATUS_INVALID_HANDLE;
                }

                const auto has_separator = root->name.ends_with(u"\\") || root->name.ends_with(u"/");
                filename = root->name + (has_separator ? u"" : u"\\") + filename;
            }

            filename = resolve_volume_device_path(resolve_system_root_path(c, std::move(filename)));

            c.win_emu.callbacks.on_generic_access("Querying file attributes", filename);

            const windows_path filepath(filename);
            if (!has_valid_filename_characters(filepath.u16string()))
            {
                return STATUS_OBJECT_NAME_INVALID;
            }

            if (filepath.is_relative())
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            if (c.win_emu.file_sys.is_delete_pending(filepath))
            {
                return STATUS_DELETE_PENDING;
            }

            const auto file_stat_result = c.win_emu.file_sys.stat(filepath);
            if (!file_stat_result)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            file_information.access([&](FILE_NETWORK_OPEN_INFORMATION& info) {
                fill_network_open_information(info, *file_stat_result, c.win_emu.uses_relative_time());
                info.EndOfFile.QuadPart = static_cast<LONGLONG>(file_stat_result->st_size);
                info.AllocationSize = info.EndOfFile;
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQueryAttributesFile(const syscall_context& c,
                                              const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                              const emulator_object<FILE_BASIC_INFORMATION> file_information)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (!object_attributes)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto attributes = object_attributes.read();
            if (!attributes.ObjectName)
            {
                return STATUS_INVALID_PARAMETER;
            }

            auto filename =
                read_unicode_string(c.emu, emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>>{c.emu, attributes.ObjectName});

            if (attributes.RootDirectory)
            {
                const auto* root = c.proc.files.get(attributes.RootDirectory);
                if (!root)
                {
                    return STATUS_INVALID_HANDLE;
                }

                const auto has_separator = root->name.ends_with(u"\\") || root->name.ends_with(u"/");
                filename = root->name + (has_separator ? u"" : u"\\") + filename;
            }

            filename = resolve_volume_device_path(resolve_system_root_path(c, std::move(filename)));

            c.win_emu.callbacks.on_generic_access("Querying file attributes", filename);

            const windows_path filepath(filename);
            if (!has_valid_filename_characters(filepath.u16string()))
            {
                return STATUS_OBJECT_NAME_INVALID;
            }

            if (filepath.is_relative())
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            if (c.win_emu.file_sys.is_delete_pending(filepath))
            {
                return STATUS_DELETE_PENDING;
            }

            const auto file_stat_result = c.win_emu.file_sys.stat(filepath);
            if (!file_stat_result)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            const auto& file_stat = *file_stat_result;

            file_information.access([&](FILE_BASIC_INFORMATION& info) {
                info.CreationTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_ctimespec);
                info.LastAccessTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_atimespec);
                info.LastWriteTime = get_file_time(c.win_emu.uses_relative_time(), file_stat.st_mtimespec);
                info.ChangeTime = info.LastWriteTime;
                info.FileAttributes = file_attributes_for((file_stat.st_mode & S_IFDIR) != 0);
            });

            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtOpenFile(const syscall_context& c, const emulator_object<handle> file_handle, const ACCESS_MASK desired_access,
                                   const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                   const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, const ULONG share_access,
                                   const ULONG open_options)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            return handle_NtCreateFile(c, file_handle, desired_access, object_attributes, io_status_block, {c.emu.memory()}, 0,
                                       share_access, FILE_OPEN, open_options, 0, 0);
        }

        NTSTATUS handle_NtOpenDirectoryObject(const syscall_context& c, const emulator_object<handle> directory_handle,
                                              const ACCESS_MASK /*desired_access*/,
                                              const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto attributes = object_attributes.read();
            const auto object_name = read_unicode_string(c.emu, attributes.ObjectName);

            if (object_name == u"\\KnownDlls")
            {
                directory_handle.write(KNOWN_DLLS_DIRECTORY);
                return STATUS_SUCCESS;
            }

            if (object_name == u"\\KnownDlls32")
            {
                directory_handle.write(KNOWN_DLLS32_DIRECTORY);
                return STATUS_SUCCESS;
            }

            if (object_name == u"\\Sessions\\1\\BaseNamedObjects")
            {
                directory_handle.write(BASE_NAMED_OBJECTS_DIRECTORY);
                return STATUS_SUCCESS;
            }

            if (object_name == u"\\RPC Control")
            {
                directory_handle.write(RPC_CONTROL_DIRECTORY);
                return STATUS_SUCCESS;
            }

            if (object_name == u"\\??" || object_name == u"\\GLOBAL??")
            {
                directory_handle.write(DOS_DEVICES_DIRECTORY);
                return STATUS_SUCCESS;
            }

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtCreateDirectoryObject(const syscall_context& /*c*/, const emulator_object<handle> /*directory_handle*/,
                                                const ACCESS_MASK /*desired_access*/,
                                                const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto attributes = object_attributes.read();

            if (attributes.ObjectName == 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtOpenSymbolicLinkObject(const syscall_context& c, const emulator_object<handle> link_handle,
                                                 ACCESS_MASK /*desired_access*/,
                                                 const emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            const auto attributes = object_attributes.read();
            const auto object_name = read_unicode_string(c.emu, attributes.ObjectName);

            if (object_name == u"KnownDllPath")
            {
                link_handle.write(KNOWN_DLLS_SYMLINK);
                return STATUS_SUCCESS;
            }

            // Drive letters are links in the DOS device directory to their volume device, which QueryDosDevice reads to map
            // NT device paths back to drives.
            std::u16string_view link_name = object_name;
            if (attributes.RootDirectory != DOS_DEVICES_DIRECTORY.bits)
            {
                for (const std::u16string_view prefix : {u"\\??\\", u"\\GLOBAL??\\"})
                {
                    if (link_name.starts_with(prefix))
                    {
                        link_name.remove_prefix(prefix.size());
                        break;
                    }
                }

                if (link_name.size() == object_name.size())
                {
                    return STATUS_NOT_SUPPORTED;
                }
            }

            if (link_name.size() != 2 || link_name[1] != u':' || link_name[0] > 0x7F)
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            const auto drive = utils::string::char_to_lower(static_cast<char>(link_name[0]));
            if (drive < 'a' || drive > 'z' || !c.win_emu.file_sys.list_drives().contains(drive))
            {
                return STATUS_OBJECT_NAME_NOT_FOUND;
            }

            link_handle.write(make_pseudo_handle(DRIVE_SYMLINK_BASE + static_cast<uint32_t>(drive - 'a'), handle_types::symlink));
            return STATUS_SUCCESS;
        }

        NTSTATUS handle_NtQuerySymbolicLinkObject(const syscall_context& c, const handle link_handle,
                                                  const emulator_object<UNICODE_STRING<EmulatorTraits<Emu64>>> link_target,
                                                  const emulator_object<ULONG> returned_length)
        {
            auto write_target = [&](const std::u16string& target) -> NTSTATUS {
                const auto str_length = static_cast<uint16_t>(target.size() * sizeof(char16_t));
                const auto max_length = static_cast<ULONG>(str_length + sizeof(char16_t));

                returned_length.write(max_length);

                bool too_small = false;
                link_target.access([&](UNICODE_STRING<EmulatorTraits<Emu64>>& str) {
                    if (str.MaximumLength < max_length)
                    {
                        too_small = true;
                        return;
                    }

                    str.Length = str_length;
                    c.emu.write_memory(str.Buffer, target.data(), max_length);
                });

                return too_small ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
            };

            const auto& system_root = c.win_emu.version.get_system_root();

            if (link_handle == KNOWN_DLLS_SYMLINK)
            {
                return write_target((system_root / "System32").u16string());
            }

            if (link_handle == KNOWN_DLLS32_SYMLINK)
            {
                return write_target((system_root / "SysWOW64").u16string());
            }

            if (link_handle.value.is_pseudo && link_handle.value.type == handle_types::symlink &&
                link_handle.value.id >= DRIVE_SYMLINK_BASE && link_handle.value.id < DRIVE_SYMLINK_BASE + 26)
            {
                const auto drive = static_cast<char>('a' + (link_handle.value.id - DRIVE_SYMLINK_BASE));
                return write_target(windows_path{drive, {}}.volume_device_name());
            }

            return STATUS_NOT_SUPPORTED;
        }

        NTSTATUS handle_NtCreateNamedPipeFile(const syscall_context& c, emulator_object<handle> file_handle, ULONG desired_access,
                                              emulator_object<OBJECT_ATTRIBUTES<EmulatorTraits<Emu64>>> object_attributes,
                                              emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, ULONG share_access,
                                              ULONG create_disposition, ULONG create_options, ULONG named_pipe_type, ULONG read_mode,
                                              ULONG completion_mode, ULONG maximum_instances, ULONG inbound_quota, ULONG outbound_quota,
                                              emulator_object<LARGE_INTEGER> default_timeout)
        {
            if (const auto status = validate_object_attributes(object_attributes); status != STATUS_SUCCESS)
            {
                return status;
            }

            constexpr ULONG file_created = 2;

            (void)share_access;
            (void)create_disposition;

            const auto attributes = object_attributes.read();
            const auto filename = read_unicode_string(c.emu, attributes.ObjectName);
            handle root_handle{};
            root_handle.bits = attributes.RootDirectory;
            const auto* root_container = attributes.RootDirectory ? c.proc.devices.get(root_handle) : nullptr;
            const auto* root_pipe = root_container ? root_container->get_internal_device<named_pipe>() : nullptr;
            const bool anonymous_pipe = filename.empty() && root_pipe;

            if (!is_named_pipe_path(filename) && !anonymous_pipe)
            {
                return STATUS_NOT_SUPPORTED;
            }

            const auto& pipe_name = anonymous_pipe ? root_pipe->name : filename;
            c.win_emu.callbacks.on_generic_access("Creating named pipe", pipe_name);

            io_device_creation_data data{};
            io_device_container container{u"NamedPipe", c.win_emu, data};

            if (auto* pipe_device = container.get_internal_device<named_pipe>())
            {
                pipe_device->name = normalize_named_pipe_path(pipe_name);
                container.granted_access = desired_access;
                pipe_device->pipe_type = named_pipe_type;
                pipe_device->read_mode = read_mode;
                pipe_device->completion_mode = completion_mode;
                pipe_device->max_instances = maximum_instances;
                pipe_device->inbound_quota = inbound_quota;
                pipe_device->outbound_quota = outbound_quota;
                pipe_device->create_options = create_options;
                pipe_device->server_end = true;
                container.inherit = (attributes.Attributes & OBJ_INHERIT) != 0;
                pipe_device->default_timeout = default_timeout.read();
                pipe_device->create_endpoints();
            }
            else
            {
                return STATUS_NOT_SUPPORTED;
            }

            handle pipe_handle = c.proc.devices.store(std::move(container));
            file_handle.write(pipe_handle);
            complete_named_pipe_waits(c.win_emu, normalize_named_pipe_path(pipe_name), STATUS_SUCCESS);

            IO_STATUS_BLOCK<EmulatorTraits<Emu64>> iosb{};
            iosb.Status = STATUS_SUCCESS;
            iosb.Information = file_created;
            io_status_block.write(iosb);

            return STATUS_SUCCESS;
        }

        NTSTATUS check_completion_event(const syscall_context& c, const handle event)
        {
            if (!event.bits)
            {
                return STATUS_SUCCESS;
            }

            // A nonzero event that names no object is invalid, not "no event": reference_of alone would collapse it to an
            // empty reference and the I/O would run as if Event were NULL.
            const auto reference = c.proc.reference_of(event);
            if (!reference)
            {
                return STATUS_INVALID_HANDLE;
            }

            return reference.object_type() == handle_types::event ? STATUS_SUCCESS : STATUS_OBJECT_TYPE_MISMATCH;
        }

        namespace
        {
            bool is_bare_drive(const file& f)
            {
                constexpr std::u16string_view prefix = u"\\??\\";
                return f.name.size() == prefix.size() + 2 && f.name.starts_with(prefix) && f.name.back() == u':';
            }

            // The I/O manager copies the input of every transfer method except METHOD_NEITHER into a system buffer before the
            // driver runs, so an unreadable input fails there; a NULL input is not copied and reaches the driver.
            bool is_control_input_readable(const syscall_context& c, const ULONG control_code, const emulator_pointer input_buffer,
                                           const ULONG input_buffer_length)
            {
                constexpr ULONG method_neither = 3;
                return (control_code & method_neither) == method_neither || !input_buffer ||
                       is_memory_readable(c.emu, input_buffer, input_buffer_length);
            }
        }

        NTSTATUS handle_file_io_control(const syscall_context& c, const file& f, const handle event, const emulator_pointer apc_routine,
                                        const emulator_pointer apc_context,
                                        const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                        const ULONG io_control_code, const emulator_pointer input_buffer, const ULONG input_buffer_length,
                                        const emulator_pointer output_buffer, const ULONG output_buffer_length)
        {
            if (io_control_code != IOCTL_MOUNTDEV_QUERY_DEVICE_NAME)
            {
                return STATUS_INVALID_HANDLE;
            }

            // IopXxxControlFile probes the status block, then every page of the declared output, before it looks at the handle.
            if (const auto status = probe_range(c.win_emu, io_status_block.value(), sizeof(IO_STATUS_BLOCK<EmulatorTraits<Emu64>>),
                                                memory_permission::write);
                status != STATUS_SUCCESS)
            {
                return status;
            }

            if (output_buffer && output_buffer_length != 0)
            {
                if (const auto status = probe_range(c.win_emu, output_buffer, output_buffer_length, memory_permission::write);
                    status != STATUS_SUCCESS)
                {
                    return status;
                }
            }

            if (f.completion_association && (apc_routine & ~uint64_t{1}) != 0)
            {
                return STATUS_INVALID_PARAMETER;
            }

            if (const auto status = check_completion_event(c, event); status != STATUS_SUCCESS)
            {
                return status;
            }

            auto* completion_event = c.proc.events.get(event);
            if (completion_event)
            {
                completion_event->set_signaled(false);
            }

            if (!is_control_input_readable(c, io_control_code, input_buffer, input_buffer_length))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            constexpr ULONG header_size = sizeof(USHORT) + sizeof(char16_t);
            if (!is_bare_drive(f) || !output_buffer || output_buffer_length < header_size)
            {
                return STATUS_INVALID_PARAMETER;
            }

            const auto device_name = f.volume_device_name();
            const auto name_length = static_cast<USHORT>(device_name.size() * sizeof(char16_t));
            c.emu.write_memory(output_buffer, &name_length, sizeof(name_length));

            auto status = STATUS_BUFFER_OVERFLOW;
            uint64_t information = sizeof(name_length);
            if (output_buffer_length >= sizeof(name_length) + name_length)
            {
                c.emu.write_memory(output_buffer + sizeof(name_length), device_name.data(), name_length);
                status = STATUS_SUCCESS;
                information += name_length;
            }

            io_device_context context{c.emu};
            context.io_status_block = io_status_block;
            attach_wow64_io_status_block(c, context);

            IO_STATUS_BLOCK<EmulatorTraits<Emu64>> block{};
            block.Status = status;
            block.Information = information;
            io_status_block.write(block);

            const auto user_apc_routine = f.completion_association ? 0 : apc_routine & ~uint64_t{1};
            deliver_file_io_completion(c, event.bits, user_apc_routine, apc_context, io_status_block, context.wow64_io_status_block.value(),
                                       status, information);

            if (!f.completion_association)
            {
                return status;
            }

            context.event = c.proc.reference_of(event);
            context.event_low_bit = (event.bits & 1) != 0;
            context.apc_context = apc_context;
            context.completion_port = f.completion_association->completion_port;
            context.completion_key = f.completion_association->key;

            constexpr ULONG skip_completion_port_on_success = 0x1;
            if (status == STATUS_BUFFER_OVERFLOW || !(f.completion_notification_flags & skip_completion_port_on_success))
            {
                io_device::queue_io_completion(c.win_emu, context);
            }

            return status == STATUS_BUFFER_OVERFLOW ? STATUS_PENDING : status;
        }

        NTSTATUS handle_NtFsControlFile(const syscall_context& c, const handle file_handle, const handle event,
                                        const emulator_pointer apc_routine, const emulator_pointer apc_context,
                                        const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block,
                                        const ULONG fs_control_code, const emulator_pointer input_buffer, const ULONG input_buffer_length,
                                        const emulator_pointer output_buffer, const ULONG output_buffer_length)
        {
            auto* device = c.proc.devices.get(file_handle);
            if (!device)
            {
                constexpr ULONG FSCTL_GET_REPARSE_POINT = 0x900A8;
                constexpr ULONG FSCTL_IS_VOLUME_MOUNTED = 0x90028;
                if (fs_control_code == FSCTL_GET_REPARSE_POINT && c.proc.files.get(file_handle))
                {
                    // The target is a regular file or directory, not a reparse point. Returning
                    // STATUS_INVALID_HANDLE here makes callers (e.g. path canonicalization) treat
                    // the buffer as populated; Windows reports STATUS_NOT_A_REPARSE_POINT instead.
                    return STATUS_NOT_A_REPARSE_POINT;
                }

                if (fs_control_code == FSCTL_IS_VOLUME_MOUNTED && c.proc.files.get(file_handle))
                {
                    IO_STATUS_BLOCK<EmulatorTraits<Emu64>> iosb{};
                    iosb.Status = STATUS_SUCCESS;
                    io_status_block.write(iosb);
                    return STATUS_SUCCESS;
                }

                c.win_emu.log.warn("NtFsControlFile on non-device handle (control code 0x%X)\n", static_cast<uint32_t>(fs_control_code));
                return c.proc.files.get(file_handle) ? STATUS_INVALID_DEVICE_REQUEST : STATUS_INVALID_HANDLE;
            }

            if (event.bits != 0 && !event.value.is_pseudo)
            {
                const auto reference = c.proc.reference_of(event);
                if (!reference)
                {
                    return STATUS_INVALID_HANDLE;
                }

                if (reference.object_type() != handle_types::event)
                {
                    return STATUS_OBJECT_TYPE_MISMATCH;
                }
            }

            if (const auto block = io_status_block.try_read(); !block || !io_status_block.try_write(*block))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            if (const auto status = check_completion_event(c, event); status != STATUS_SUCCESS)
            {
                return status;
            }

            if (auto* e = c.proc.events.get(event))
            {
                e->set_signaled(false);
            }

            if (!is_control_input_readable(c, fs_control_code, input_buffer, input_buffer_length))
            {
                return STATUS_ACCESS_VIOLATION;
            }

            io_device_context context{c.emu};
            context.event = c.proc.reference_of(event);
            context.event_low_bit = (event.bits & 1) != 0;
            context.apc_routine = apc_routine;
            context.apc_context = apc_context;
            context.io_status_block = io_status_block;
            context.io_control_code = fs_control_code;
            context.input_buffer = input_buffer;
            context.input_buffer_length = input_buffer_length;
            context.output_buffer = output_buffer;
            context.output_buffer_length = output_buffer_length;
            context.vcpu = &c.vcpu;

            return device->execute_ioctl(c.win_emu, context);
        }

        NTSTATUS handle_NtFlushBuffersFile(const syscall_context& c, const handle file_handle,
                                           const emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> /*io_status_block*/)
        {
            if (file_handle == STDOUT_HANDLE)
            {
                return STATUS_SUCCESS;
            }

            const auto* f = c.proc.files.get(file_handle);
            if (!f)
            {
                return STATUS_INVALID_HANDLE;
            }

            (void)f->handle.flush();
            return STATUS_SUCCESS;
        }
    }

} // namespace sogen
