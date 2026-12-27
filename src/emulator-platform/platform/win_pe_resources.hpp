#pragma once

#include "win_pefile.hpp"

#include <algorithm>
#include <optional>
#include <span>

namespace sogen::winpe
{
    enum class resource_position
    {
        first,
        first_numeric,
    };

    using resource_key = std::variant<uint32_t, resource_position>;

    class resource_reader
    {
      public:
        explicit resource_reader(const std::span<const std::byte> image)
            : image_(image)
        {
            PEDosHeader_t dos{};
            if (!read(image, 0, dos) || dos.e_magic != PEDosHeader_t::k_Magic)
            {
                return;
            }

            uint32_t signature{};
            PEFileHeader_t file{};
            const uint64_t file_offset = uint64_t{dos.e_lfanew} + sizeof(signature);
            const auto optional_offset = file_offset + sizeof(file);
            if (!read(image, dos.e_lfanew, signature) || signature != PENTHeaders_t<uint32_t>::k_Signature ||
                !read(image, file_offset, file) || file.SizeOfOptionalHeader > image.size() - optional_offset)
            {
                return;
            }

            const auto optional = image.subspan(static_cast<size_t>(optional_offset), file.SizeOfOptionalHeader);
            const auto sections_offset = static_cast<size_t>(optional_offset) + optional.size();
            const auto sections_size = file.NumberOfSections * sizeof(IMAGE_SECTION_HEADER);
            if (sections_size > image.size() - sections_offset)
            {
                return;
            }
            sections_ = image.subspan(sections_offset, sections_size);
            uint16_t magic{};
            if (!read(optional, 0, magic))
            {
                return;
            }
            if (magic == PEOptionalHeader_t<uint32_t>::k_Magic)
            {
                load_directory<uint32_t>(optional);
            }
            else if (magic == PEOptionalHeader_t<uint64_t>::k_Magic)
            {
                load_directory<uint64_t>(optional);
            }
        }

        struct directory
        {
            uint32_t offset{};
        };

        std::optional<directory> subdirectory(const directory parent, const resource_key key) const
        {
            const auto target = find_entry(parent, key);
            if (!target || !(*target & directory_bit))
            {
                return {};
            }
            return directory{*target & ~directory_bit};
        }

        std::optional<std::span<const std::byte>> data(const directory parent, const resource_key key) const
        {
            const auto target = find_entry(parent, key);
            PEDirectory_t2 entry{};
            if (!target || !*target || (*target & directory_bit) || !read(resources_, *target, entry))
            {
                return {};
            }
            return file_range(entry.VirtualAddress, entry.Size);
        }

        std::optional<std::span<const std::byte>> find(const resource_key type, const resource_key name, const resource_key language) const
        {
            const auto names = subdirectory({}, type);
            if (!names)
            {
                return {};
            }
            const auto languages = subdirectory(*names, name);
            return languages ? data(*languages, language) : std::nullopt;
        }

      private:
        static constexpr uint32_t directory_bit = 0x80000000;

        struct directory_counts
        {
            uint16_t named;
            uint16_t numeric;
        };

        struct directory_entry
        {
            uint32_t name;
            uint32_t target;
        };

        std::span<const std::byte> image_;
        std::span<const std::byte> sections_;
        std::span<const std::byte> resources_;
        uint32_t header_size_{};

        template <typename T>
        static bool read(const std::span<const std::byte> bytes, const uint64_t offset, T& value)
        {
            if (offset > bytes.size() || sizeof(value) > bytes.size() - offset)
            {
                return false;
            }
            std::memcpy(&value, bytes.data() + offset, sizeof(value));
            return true;
        }

        template <typename T>
        void load_directory(const std::span<const std::byte> bytes)
        {
            PEOptionalHeader_t<T> header{};
            constexpr auto index = IMAGE_DIRECTORY_ENTRY_RESOURCE;
            constexpr auto minimum_size = sizeof(header) - sizeof(header.DataDirectory) + (index + 1) * sizeof(PEDirectory_t2);
            if (bytes.size() < minimum_size)
            {
                return;
            }
            std::memcpy(&header, bytes.data(), std::min(bytes.size(), sizeof(header)));
            const auto& entry = header.DataDirectory[index];
            if (header.NumberOfRvaAndSizes <= index || !entry.VirtualAddress)
            {
                return;
            }
            header_size_ = header.SizeOfHeaders;
            resources_ = file_range(entry.VirtualAddress, entry.Size).value_or(std::span<const std::byte>{});
        }

        std::optional<std::span<const std::byte>> file_range(const uint32_t rva, const uint32_t size) const
        {
            if (rva < header_size_ && size <= header_size_ - rva && rva <= image_.size() && size <= image_.size() - rva)
            {
                return image_.subspan(rva, size);
            }
            for (size_t i = 0; i < sections_.size(); i += sizeof(IMAGE_SECTION_HEADER))
            {
                IMAGE_SECTION_HEADER section{};
                std::memcpy(&section, sections_.data() + i, sizeof(section));
                if (rva < section.VirtualAddress)
                {
                    continue;
                }
                const auto delta = rva - section.VirtualAddress;
                if (delta >= section.SizeOfRawData || size > section.SizeOfRawData - delta)
                {
                    continue;
                }
                const auto offset = uint64_t{section.PointerToRawData} + delta;
                if (offset <= image_.size() && size <= image_.size() - offset)
                {
                    return image_.subspan(static_cast<size_t>(offset), size);
                }
            }
            return {};
        }

        std::optional<uint32_t> find_entry(const directory parent, const resource_key key) const
        {
            const uint64_t offset = parent.offset;
            directory_counts counts{};
            if (!read(resources_, offset + 12, counts))
            {
                return {};
            }

            const auto* id = std::get_if<uint32_t>(&key);
            const auto* position = std::get_if<resource_position>(&key);
            const auto end = static_cast<uint32_t>(counts.named) + counts.numeric;
            const uint32_t start = position && *position == resource_position::first ? 0 : counts.named;
            for (uint32_t i = start; i < end; ++i)
            {
                directory_entry entry{};
                if (!read(resources_, offset + 16 + i * sizeof(entry), entry))
                {
                    return {};
                }
                if (!id || entry.name == *id)
                {
                    return entry.target;
                }
            }
            return {};
        }
    };
}
