#pragma once

#include "mount_provider.hpp"

namespace sogen
{

    class host_file final : public i_file
    {
      public:
        explicit host_file(FILE* file);
        ~host_file() override;

        host_file(const host_file&) = delete;
        host_file& operator=(const host_file&) = delete;
        host_file(host_file&&) = delete;
        host_file& operator=(host_file&&) = delete;

        size_t read(std::span<std::byte> buffer) override;
        size_t write(std::span<const std::byte> buffer) override;
        bool flush() override;

        bool seek(int64_t offset, int origin) override;
        int64_t tell() override;
        int64_t size() override;
        bool resize(uint64_t size) override;

        std::optional<struct compat_stat> stat() override;

      private:
        FILE* file_{};
    };

    // Whether host symlinks below the target are followed, or treated as absent so that every access stays inside it.
    enum class host_links
    {
        follow,
        refuse,
    };

    class host_directory_provider final : public mount_provider
    {
      public:
        explicit host_directory_provider(std::filesystem::path target, host_links links = host_links::follow);

        std::optional<struct compat_stat> stat(const windows_path& path) const override;
        std::vector<directory_entry> list(const windows_path& path) const override;
        std::vector<std::u16string> list_names(const windows_path& path) const override;
        std::optional<windows_path> find_path_by_file_id(uint64_t file_id) const override;
        open_result open(const windows_path& path, const std::u16string& mode) override;
        NTSTATUS create_directory(const windows_path& path) override;
        NTSTATUS rename(const windows_path& from, const windows_path& to) override;
        NTSTATUS remove(const windows_path& path) override;

      private:
        struct cached_directory_entries
        {
            int64_t mtime_sec{};
            int64_t mtime_nsec{};
            bool populated{false};
            std::unordered_map<std::u16string, std::u16string> lower_to_actual{};
        };

        std::optional<std::filesystem::path> get_host_path(const windows_path& path) const override;
        std::optional<std::filesystem::path> resolve_host_path(const windows_path& path,
                                                               std::optional<struct compat_stat>* resolved_stat = nullptr) const;
        std::optional<std::filesystem::path> find_entry_ignoring_case(const std::filesystem::path& directory,
                                                                      const std::filesystem::path& name) const;
        std::optional<std::filesystem::path> recover_host_case(const std::filesystem::path& root, const std::filesystem::path& candidate,
                                                               std::optional<struct compat_stat>* resolved_stat = nullptr) const;
        void invalidate_dir_cache(const std::filesystem::path& host_path);
        static bool avoids_links(const std::filesystem::path& root, const std::filesystem::path& host_path);

        std::filesystem::path target_{};
        host_links links_{};
        bool lookup_ignores_case_{};
        mutable std::unordered_map<std::string, cached_directory_entries> dir_case_cache_{};
    };

} // namespace sogen
