#pragma once

#include "i_file.hpp"
#include "../windows_path.hpp"

namespace sogen
{

    class file_system;
    class layered_provider;

    struct directory_entry
    {
        std::u16string name{};
        std::u16string short_name{};
        bool is_directory{};
        std::optional<struct compat_stat> stat{};
    };

    struct open_result
    {
        std::unique_ptr<i_file> file{};
        NTSTATUS status{};
    };

    // Providers number their files independently, so two mounts can each have a file with the same number.
    struct file_number
    {
        uint64_t device{};
        uint64_t index{};

        auto operator<=>(const file_number&) const = default;
    };

    inline file_number to_file_number(const struct compat_stat& info)
    {
        return {.device = info.st_dev, .index = info.st_ino};
    }

    inline bool is_write_open_mode(const std::u16string_view mode)
    {
        return mode.find_first_of(u"wa+") != std::u16string_view::npos;
    }

    // Paths passed to a provider are relative to the mount point and contain no "." or ".." components.
    class mount_provider
    {
      public:
        virtual ~mount_provider() = default;

        virtual std::optional<struct compat_stat> stat(const windows_path& path) const = 0;
        virtual std::vector<directory_entry> list(const windows_path& path) const = 0;

        virtual std::vector<std::u16string> list_names(const windows_path& path) const
        {
            std::vector<std::u16string> names{};
            for (auto& entry : this->list(path))
            {
                names.push_back(std::move(entry.name));
            }
            return names;
        }

        virtual std::optional<windows_path> find_path_by_file_id(const uint64_t file_id) const
        {
            (void)file_id;
            return std::nullopt;
        }

        virtual open_result open(const windows_path& path, const std::u16string& mode) = 0;
        virtual NTSTATUS create_directory(const windows_path& path) = 0;
        virtual NTSTATUS rename(const windows_path& from, const windows_path& to) = 0;
        virtual NTSTATUS link(const windows_path& existing, const windows_path& name, bool replace_if_exists) = 0;
        virtual NTSTATUS remove(const windows_path& path) = 0;

      private:
        friend class file_system;
        friend class layered_provider;

        virtual std::optional<std::filesystem::path> get_host_path(const windows_path& path) const = 0;

        virtual std::optional<file_number> get_file_number(const windows_path& /*path*/, i_file& file) const
        {
            const auto info = file.stat();
            if (!info)
            {
                return std::nullopt;
            }

            return to_file_number(*info);
        }
    };

} // namespace sogen
