#include "std_include.hpp"
#include "file_system.hpp"
#include "filesystem/host_directory_provider.hpp"
#include "filesystem/layered_provider.hpp"

#include <sys/stat.h>

namespace sogen
{

    namespace
    {
        bool is_directory(const struct compat_stat& file_stat)
        {
            return (file_stat.st_mode & S_IFMT) == S_IFDIR;
        }

        bool is_protected_mount_root(const mount_provider& provider, const windows_path& relative)
        {
            if (!relative.empty())
            {
                return false;
            }

            const auto root_stat = provider.stat({});
            return !root_stat || is_directory(*root_stat);
        }

        // Folders above a mount have no file of their own, so their stable file ID comes from their path.
        uint64_t folder_file_id(const windows_path& folder)
        {
            uint64_t hash = 0xcbf29ce484222325;
            for (const auto c : folder.u16string())
            {
                hash ^= c;
                hash *= 0x100000001b3;
            }

            return hash;
        }

        NTSTATUS copy_file(i_file& source, i_file& destination)
        {
            std::vector<std::byte> buffer(0x10000);

            while (true)
            {
                const auto bytes_read = source.read(buffer);
                if (bytes_read == 0)
                {
                    break;
                }

                if (destination.write(std::span(buffer).first(bytes_read)) != bytes_read)
                {
                    return STATUS_ACCESS_DENIED;
                }
            }

            return destination.flush() ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;
        }

        void validate_root_layer(const std::filesystem::path& root, const filesystem_mode root_mode,
                                 const std::filesystem::path& root_layer)
        {
            if (root_mode != filesystem_mode::copy_on_write)
            {
                if (!root_layer.empty())
                {
                    throw std::runtime_error("A root layer is only used by a copy-on-write root");
                }

                return;
            }

            if (root.empty() || root_layer.empty())
            {
                throw std::runtime_error("A copy-on-write root needs an emulation root and a root layer");
            }
        }

        std::unique_ptr<mount_provider> create_drive_provider(const std::filesystem::path& drive_root, const filesystem_mode root_mode,
                                                              const std::filesystem::path& drive_layer)
        {
            auto provider = std::make_unique<host_directory_provider>(drive_root);
            if (root_mode != filesystem_mode::copy_on_write)
            {
                return provider;
            }

            return std::make_unique<layered_provider>(std::move(provider), drive_layer / "upper", drive_layer / "state");
        }
    }

    file_system::file_system(const std::filesystem::path& root, const filesystem_mode root_mode, const std::filesystem::path& root_layer)
    {
        validate_root_layer(root, root_mode, root_layer);

        if (root.empty())
        {
#ifdef OS_WINDOWS
            this->host_passthrough_ = true;

            const auto drive_bits = GetLogicalDrives();
            for (char drive = 'a'; drive <= 'z'; ++drive)
            {
                if (drive_bits & (1 << (drive - 'a')))
                {
                    const std::array<char, 4> drive_root{drive, ':', '\\', '\0'};
                    this->mount(windows_path{drive, {}}, std::make_unique<host_directory_provider>(drive_root.data()), root_mode);
                }
            }
#endif
            return;
        }

        const auto canonical_root = canonical(root);

        std::error_code ec{};
        for (const auto& entry : std::filesystem::directory_iterator(canonical_root, ec))
        {
            const auto filename = entry.path().filename().string();
            if (filename.size() != 1 || !entry.is_directory(ec))
            {
                continue;
            }

            const windows_path drive{filename.front(), {}};
            if (this->mounts_.contains(drive))
            {
                throw std::runtime_error("The emulation root holds drive " + filename + " twice");
            }

            const auto drive_layer = root_layer / std::string(1, utils::string::char_to_lower(filename.front()));
            this->mount(drive, create_drive_provider(entry.path(), root_mode, drive_layer), root_mode);
        }
    }

    void file_system::mount(const windows_path& guest_path, std::unique_ptr<mount_provider> provider, const filesystem_mode mode)
    {
        if (!guest_path.is_absolute())
        {
            throw std::runtime_error("Only absolute paths can be mounted: " + guest_path.string());
        }

        this->mounts_[guest_path.lexically_normal()] = mount_entry{
            .provider = std::move(provider),
            .mode = mode,
        };
    }

    void file_system::map(const windows_path& guest_path, std::filesystem::path host_path, const filesystem_mode mode)
    {
        if (mode == filesystem_mode::copy_on_write)
        {
            throw std::runtime_error("A copy-on-write mount needs a layered provider: " + guest_path.string());
        }

        this->mount(guest_path, std::make_unique<host_directory_provider>(std::move(host_path)), mode);
    }

    std::set<char> file_system::list_drives() const
    {
        std::set<char> drives{};

        for (const auto& mount_point : this->mounts_ | std::views::keys)
        {
            drives.insert(*mount_point.get_drive());
        }

        return drives;
    }

    uint8_t file_system::drive_type(const char drive) const
    {
        const auto drives = this->list_drives();
        if (!drives.contains(utils::string::char_to_lower(drive)))
        {
            constexpr uint8_t no_root_directory = 1;
            return no_root_directory;
        }

#ifdef OS_WINDOWS
        if (this->host_passthrough_)
        {
            const std::array<wchar_t, 4> path{static_cast<wchar_t>(drive), L':', L'\\', L'\0'};
            return static_cast<uint8_t>(GetDriveTypeW(path.data()));
        }
#endif

        constexpr uint8_t fixed_drive_type = 3;
        return fixed_drive_type;
    }

    std::optional<file_system::resolved_path> file_system::resolve(const windows_path& path) const
    {
        const auto normalized = path.lexically_normal();

        std::optional<resolved_path> best{};

        for (const auto& [mount_point, entry] : this->mounts_)
        {
            auto relative = normalized.relative_to(mount_point);
            if (relative && (!best || mount_point.depth() > best->mount_point.depth()))
            {
                best = resolved_path{
                    .provider = entry.provider.get(),
                    .mode = entry.mode,
                    .mount_point = mount_point,
                    .relative = std::move(*relative),
                };
            }
        }

        return best;
    }

    std::optional<struct compat_stat> file_system::stat(const windows_path& path) const
    {
        if (const auto resolved = this->resolve(path))
        {
            if (auto result = resolved->provider->stat(resolved->relative))
            {
                return result;
            }
        }

        const auto normalized = path.lexically_normal();
        const auto folders = this->folders_above_mounts(normalized.parent());
        const auto folder = folders.find(normalized.leaf());
        return folder != folders.end() ? std::optional{folder->second} : std::nullopt;
    }

    std::map<std::u16string, struct compat_stat> file_system::folders_above_mounts(const windows_path& directory) const
    {
        std::map<std::u16string, struct compat_stat> folders{};

        for (const auto& [mount_point, entry] : this->mounts_)
        {
            const auto below = mount_point.relative_to(directory);
            if (!below || below->depth() < 2)
            {
                continue;
            }

            auto folder_stat = entry.provider->stat({});
            if (!folder_stat)
            {
                continue;
            }

            folder_stat->st_mode = S_IFDIR | 0755;
            folder_stat->st_size = 0;

            auto folder = mount_point;
            while (folder.depth() > directory.depth() + 1)
            {
                folder = folder.parent();
            }

            folder_stat->st_ino = folder_file_id(folder);
            folders.try_emplace(folder.leaf(), *folder_stat);
        }

        return folders;
    }

    std::optional<file_identity> file_system::get_file_identity(const windows_path& path, i_file& file) const
    {
        const auto resolved = this->resolve(path);
        if (!resolved)
        {
            return std::nullopt;
        }

        const auto number = resolved->provider->get_file_number(resolved->relative, file);
        if (!number)
        {
            return std::nullopt;
        }

        return file_identity{.mount = resolved->mount_point.u16string(), .number = *number};
    }

    std::optional<windows_path> file_system::find_by_file_id(const char drive, const uint64_t file_id) const
    {
        const auto drive_letter = utils::string::char_to_lower(drive);

        std::optional<windows_path> best{};
        for (const auto& [mount_point, entry] : this->mounts_)
        {
            if (mount_point.get_drive() != drive_letter)
            {
                continue;
            }

            const auto relative = entry.provider->find_path_by_file_id(file_id);
            if (!relative)
            {
                continue;
            }

            auto candidate = mount_point / *relative;
            const auto resolved = this->resolve(candidate);
            if (!resolved || resolved->provider != entry.provider.get())
            {
                continue;
            }

            if (!best || candidate.depth() < best->depth() ||
                (candidate.depth() == best->depth() && candidate.u16string() < best->u16string()))
            {
                best = std::move(candidate);
            }
        }

        return best;
    }

    std::vector<directory_entry> file_system::list_directory(const windows_path& path) const
    {
        std::vector<directory_entry> entries{};

        if (const auto resolved = this->resolve(path))
        {
            entries = resolved->provider->list(resolved->relative);
        }

        const auto normalized = path.lexically_normal();

        for (const auto& [mount_point, entry] : this->mounts_)
        {
            if (mount_point.depth() == 0 || mount_point.parent() != normalized)
            {
                continue;
            }

            const auto mount_stat = entry.provider->stat({});
            if (!mount_stat)
            {
                continue;
            }

            auto name = mount_point.leaf();

            std::erase_if(entries, [&](const directory_entry& existing) {
                return utils::string::to_lower(existing.name) == name; //
            });

            entries.emplace_back(directory_entry{
                .name = std::move(name),
                .is_directory = is_directory(*mount_stat),
                .stat = mount_stat,
            });
        }

        for (const auto& [name, folder_stat] : this->folders_above_mounts(normalized))
        {
            if (std::ranges::none_of(entries, [&](const directory_entry& existing) {
                    return utils::string::to_lower(existing.name) == name; //
                }))
            {
                entries.emplace_back(directory_entry{.name = name, .is_directory = true, .stat = folder_stat});
            }
        }

        return entries;
    }

    std::vector<std::u16string> file_system::list_directory_names(const windows_path& path) const
    {
        std::vector<std::u16string> names{};
        if (const auto resolved = this->resolve(path))
        {
            names = resolved->provider->list_names(resolved->relative);
        }

        const auto normalized = path.lexically_normal();
        for (const auto& [mount_point, entry] : this->mounts_)
        {
            if (mount_point.depth() == 0 || mount_point.parent() != normalized || !entry.provider->stat({}))
            {
                continue;
            }

            auto name = mount_point.leaf();
            std::erase_if(names, [&](const std::u16string& existing) { return utils::string::to_lower(existing) == name; });
            names.push_back(std::move(name));
        }

        for (const auto& name : this->folders_above_mounts(normalized) | std::views::keys)
        {
            if (std::ranges::none_of(names, [&](const std::u16string& existing) { return utils::string::to_lower(existing) == name; }))
            {
                names.push_back(name);
            }
        }

        return names;
    }

    bool file_system::is_writable(const windows_path& path) const
    {
        const auto resolved = this->resolve(path);
        return resolved && allows_writes(resolved->mode);
    }

    open_result file_system::open(const windows_path& path, const std::u16string& mode)
    {
        const auto resolved = this->resolve(path);
        if (!resolved)
        {
            return {.status = STATUS_OBJECT_PATH_NOT_FOUND};
        }

        if (is_write_open_mode(mode) && !allows_writes(resolved->mode))
        {
            return {.status = STATUS_ACCESS_DENIED};
        }

        return resolved->provider->open(resolved->relative, mode);
    }

    open_result file_system::open_read(const windows_path& path) const
    {
        const auto resolved = this->resolve(path);
        if (!resolved)
        {
            return {.status = STATUS_OBJECT_PATH_NOT_FOUND};
        }

        return resolved->provider->open(resolved->relative, u"rb");
    }

    NTSTATUS file_system::create_directory(const windows_path& path)
    {
        const auto resolved = this->resolve(path);
        if (!resolved)
        {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }

        if (!allows_writes(resolved->mode))
        {
            return STATUS_ACCESS_DENIED;
        }

        return resolved->provider->create_directory(resolved->relative);
    }

    NTSTATUS file_system::create_directories(const windows_path& path)
    {
        std::vector<windows_path> missing;
        auto current = path;
        while (true)
        {
            if (const auto existing = this->stat(current))
            {
                if (!is_directory(*existing))
                {
                    return STATUS_OBJECT_PATH_NOT_FOUND;
                }
                break;
            }
            if (current.depth() == 0)
            {
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }
            missing.push_back(current);
            current = current.parent();
        }

        for (const auto& directory : std::views::reverse(missing))
        {
            const auto status = this->create_directory(directory);
            if (status == STATUS_OBJECT_NAME_COLLISION)
            {
                const auto existing = this->stat(directory);
                if (existing && is_directory(*existing))
                {
                    continue;
                }
            }
            if (status != STATUS_SUCCESS)
            {
                return status;
            }
        }
        return STATUS_SUCCESS;
    }

    NTSTATUS file_system::rename(const windows_path& from, const windows_path& to)
    {
        const auto source = this->resolve(from);
        const auto destination = this->resolve(to);
        if (!source || !destination)
        {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }

        if (is_protected_mount_root(*source->provider, source->relative) ||
            is_protected_mount_root(*destination->provider, destination->relative) || !allows_writes(source->mode) ||
            !allows_writes(destination->mode))
        {
            return STATUS_ACCESS_DENIED;
        }

        if (source->mount_point.get_drive() != destination->mount_point.get_drive())
        {
            return STATUS_NOT_SAME_DEVICE;
        }

        if (source->provider == destination->provider)
        {
            return source->provider->rename(source->relative, destination->relative);
        }

        const auto source_stat = source->provider->stat(source->relative);
        if (!source_stat)
        {
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }

        if (is_directory(*source_stat))
        {
            return STATUS_NOT_SAME_DEVICE;
        }

        {
            const auto input = source->provider->open(source->relative, u"rb");
            if (!input.file)
            {
                return input.status;
            }

            const auto output = destination->provider->open(destination->relative, u"wb");
            if (!output.file)
            {
                return output.status;
            }

            const auto status = copy_file(*input.file, *output.file);
            if (status != STATUS_SUCCESS)
            {
                return status;
            }
        }

        return source->provider->remove(source->relative);
    }

    NTSTATUS file_system::link(const windows_path& existing, const windows_path& name, const bool replace_if_exists)
    {
        const auto source = this->resolve(existing);
        const auto destination = this->resolve(name);
        if (!source || !destination)
        {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }

        if (is_protected_mount_root(*destination->provider, destination->relative) || !allows_writes(source->mode) ||
            !allows_writes(destination->mode))
        {
            return STATUS_ACCESS_DENIED;
        }

        if (source->provider != destination->provider)
        {
            return STATUS_NOT_SAME_DEVICE;
        }

        return source->provider->link(source->relative, destination->relative, replace_if_exists);
    }

    NTSTATUS file_system::remove(const windows_path& path)
    {
        const auto resolved = this->resolve(path);
        if (!resolved)
        {
            return STATUS_OBJECT_PATH_NOT_FOUND;
        }

        if (is_protected_mount_root(*resolved->provider, resolved->relative) || !allows_writes(resolved->mode))
        {
            return STATUS_ACCESS_DENIED;
        }

        return resolved->provider->remove(resolved->relative);
    }

    std::shared_ptr<file_state> file_system::open_file_state(const windows_path& path)
    {
        auto& slot = this->open_files_[path.lexically_normal()];

        auto state = slot.lock();
        if (!state)
        {
            state = std::make_shared<file_state>();
            slot = state;
        }

        return state;
    }

    bool file_system::is_open(const windows_path& path) const
    {
        const auto entry = this->open_files_.find(path.lexically_normal());
        return entry != this->open_files_.end() && !entry->second.expired();
    }

    bool file_system::is_delete_pending(const windows_path& path) const
    {
        // Windows fails every open, create and query below a delete-pending directory, even of a missing child.
        for (auto current = path.lexically_normal();; current = current.parent())
        {
            const auto entry = this->open_files_.find(current);
            if (entry != this->open_files_.end())
            {
                const auto state = entry->second.lock();
                if (state && state->delete_pending)
                {
                    return true;
                }
            }

            if (current.depth() == 0)
            {
                return false;
            }
        }
    }

    bool file_system::close_file_state(const windows_path& path, const std::shared_ptr<file_state>& state, const uint64_t posix_owner)
    {
        if (!state)
        {
            return false;
        }

        const auto last_handle = state.use_count() == 1;
        const auto unlink = state->delete_pending && (last_handle || (posix_owner != 0 && state->posix_owner == posix_owner));

        if (unlink)
        {
            state->cancel_delete();
        }

        if (last_handle || unlink)
        {
            const auto entry = this->open_files_.find(path);
            if (entry != this->open_files_.end() && (entry->second.expired() || entry->second.lock() == state))
            {
                this->open_files_.erase(entry);
            }
        }

        return unlink;
    }

    bool file_system::read_file(const windows_path& path, std::vector<std::byte>* data) const
    {
        const auto input = this->open_read(path);
        return input.file && read_file(*input.file, data);
    }

    bool file_system::read_file(i_file& file, std::vector<std::byte>* data)
    {
        const auto size = file.size();
        if (size < 0 || !file.seek(0, SEEK_SET))
        {
            return false;
        }

        data->resize(static_cast<size_t>(size));

        size_t offset = 0;
        while (offset < data->size())
        {
            const auto read = file.read(std::span{*data}.subspan(offset));
            if (read == 0)
            {
                return false;
            }

            offset += read;
        }

        return true;
    }

    std::vector<std::byte> file_system::read_file(const windows_path& path) const
    {
        std::vector<std::byte> data{};
        if (!this->read_file(path, &data))
        {
            return {};
        }

        return data;
    }

    std::optional<std::filesystem::path> file_system::translate(const windows_path& path) const
    {
        if (!path.is_absolute())
        {
            return std::nullopt;
        }

        const auto resolved = this->resolve(path);
        return resolved ? resolved->provider->get_host_path(resolved->relative) : std::nullopt;
    }

} // namespace sogen
