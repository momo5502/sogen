#include "../std_include.hpp"
#include "hive_parser.hpp"
#include <utils/string.hpp>

// Based on this implementation: https://github.com/reahly/windows-hive-parser

namespace sogen
{

    namespace
    {
        constexpr uint64_t MAIN_ROOT_OFFSET = 0x1000;
        constexpr uint64_t MAIN_KEY_BLOCK_OFFSET = MAIN_ROOT_OFFSET + 0x20;

        // NOLINTBEGIN(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays)

        struct offset_entry_t
        {
            int32_t offset;
            int32_t hash;
        };

        struct offsets_t
        {
            int32_t block_size;
            char block_type[2];
            int16_t count;
            offset_entry_t entries[1];
        };

        struct key_block_t
        {
            int32_t block_size;
            char block_type[2];
            uint8_t dummya[18];
            int32_t subkey_count;
            uint8_t dummyb[4];
            int32_t subkeys;
            uint8_t dummyc[4];
            int32_t value_count;
            int32_t offsets;
            uint8_t dummyd[4];
            int32_t class_offset;
            uint8_t dummye[4];
            uint32_t max_class_length;
            uint8_t dummyf[12];
            int16_t len;
            uint16_t class_length;
            char name[255];
        };

        struct value_block_t
        {
            int32_t block_size;
            char block_type[2];
            int16_t name_len;
            int32_t size;
            int32_t offset;
            int32_t value_type;
            int16_t flags;
            int16_t dummy;
            char name[255];
        };

        // NOLINTEND(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays)

        hive_key make_hive_key(const key_block_t& block)
        {
            return {block.subkeys, block.value_count, block.offsets,
                    hive_key_class{
                        .offset = block.class_offset,
                        .length = block.class_length,
                        .max_sub_key_class_length = block.max_class_length,
                    }};
        }

        bool read_file_data_safe(std::ifstream& file, const uint64_t offset, void* buffer, const size_t size)
        {
            // The parser maps fixed-size structs (key/value/subkey-list blocks) onto variable-size hive
            // cells, so a full-size read of a cell near the end of the hive legitimately runs past EOF --
            // uncompacted hives leave trailing slack that absorbs it, but a compacted hive (e.g. produced
            // by REG SAVE, which drops that slack) does not. Read whatever is available and zero-fill the
            // remainder; callers only consume the real cell fields, and an offset wholly past EOF yields a
            // zeroed block that parses as empty rather than crashing.
            std::memset(buffer, 0, size);

            if (file.bad())
            {
                return false;
            }

            file.clear();

            file.seekg(0, std::ios::end);
            if (!file.good())
            {
                return false;
            }

            const auto file_size = static_cast<uint64_t>(file.tellg());
            if (offset >= file_size)
            {
                return true; // wholly past EOF: leave the buffer zero-filled
            }

            const auto available = static_cast<size_t>(file_size - offset);
            const auto to_read = size < available ? size : available;

            file.seekg(static_cast<std::streamoff>(offset));
            if (!file.good())
            {
                return false;
            }

            file.read(static_cast<char*>(buffer), static_cast<std::streamsize>(to_read));

            return !file.bad();
        }

        void read_file_data(std::ifstream& file, const uint64_t offset, void* buffer, const size_t size)
        {
            if (!read_file_data_safe(file, offset, buffer, size))
            {
                throw std::runtime_error("Failed to read file data");
            }
        }

        std::vector<std::byte> read_file_data(std::ifstream& file, const uint64_t offset, const size_t size)
        {
            std::vector<std::byte> result{};
            result.resize(size);

            read_file_data(file, offset, result.data(), size);
            return result;
        }

        std::string read_file_data_string(std::ifstream& file, const uint64_t offset, const size_t size)
        {
            std::string result{};
            result.resize(size);

            read_file_data(file, offset, result.data(), size);
            return result;
        }

        template <typename T>
            requires(std::is_trivially_copyable_v<T>)
        T read_file_object(std::ifstream& file, const uint64_t offset, const size_t array_index = 0)
        {
            T obj{};
            read_file_data(file, offset + (array_index * sizeof(T)), &obj, sizeof(T));
            return obj;
        }

        // Values longer than CM_KEY_VALUE_BIG are stored as a "db" cell that lists segment cells of
        // up to that many bytes each.
        constexpr size_t big_data_segment_size = 0x3FD8;

        struct big_data_block_t
        {
            char signature[2]; // NOLINT(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays)
            uint16_t segment_count;
            int32_t segment_list;
        };

        std::vector<std::byte> read_value_data(std::ifstream& file, const int data_offset, const size_t data_length)
        {
            const auto data_address = MAIN_ROOT_OFFSET + data_offset;
            if (data_length <= big_data_segment_size)
            {
                return read_file_data(file, data_address, data_length);
            }

            const auto big_data = read_file_object<big_data_block_t>(file, data_address);
            if (big_data.signature[0] != 'd' || big_data.signature[1] != 'b')
            {
                return read_file_data(file, data_address, data_length);
            }

            std::vector<std::byte> result{};
            result.reserve(data_length);

            const auto segment_list_address = MAIN_ROOT_OFFSET + big_data.segment_list + 4;
            for (uint16_t i = 0; i < big_data.segment_count && result.size() < data_length; ++i)
            {
                const auto segment_offset = read_file_object<int32_t>(file, segment_list_address, i);
                const auto segment_length = std::min(data_length - result.size(), big_data_segment_size);
                const auto segment = read_file_data(file, MAIN_ROOT_OFFSET + segment_offset + 4, segment_length);
                result.insert(result.end(), segment.begin(), segment.end());
            }

            result.resize(data_length);
            return result;
        }

        hive_key parse_root_block(std::ifstream& file, const std::filesystem::path& file_path)
        {
            try
            {
                if (read_file_data_string(file, 0, 4) != "regf")
                {
                    throw std::runtime_error("Invalid signature");
                }

                const auto key_block = read_file_object<key_block_t>(file, MAIN_KEY_BLOCK_OFFSET);

                return make_hive_key(key_block);
            }
            catch (const std::exception& e)
            {
                throw std::runtime_error("Bad hive file '" + file_path.string() + "': " + e.what());
            }
        }
    }

    std::vector<std::byte> hive_key::get_class_name(std::ifstream& file) const
    {
        if (this->class_.offset < 0 || this->class_.length == 0)
        {
            return {};
        }

        return read_file_data(file, MAIN_ROOT_OFFSET + static_cast<uint64_t>(this->class_.offset) + 4, this->class_.length);
    }

    const hive_value* hive_key::get_value(std::ifstream& file, const std::string_view name)
    {
        this->parse(file);

        const auto entry = this->values_.find(name);
        if (entry == this->values_.end())
        {
            return nullptr;
        }

        auto& value = entry->second;

        if (!value.parsed)
        {
            value.data = read_value_data(file, value.data_offset, value.data_length);
            value.parsed = true;
        }

        return &value;
    }

    const hive_value* hive_key::get_value(std::ifstream& file, const size_t index)
    {
        this->parse(file);

        if (index >= values_by_index_.size())
        {
            return nullptr;
        }

        return get_value(file, values_by_index_[index]);
    }

    void hive_key::parse_subkey_list(std::ifstream& file, const int32_t block_offset, const bool allow_root_index)
    {
        const auto item = read_file_object<offsets_t>(file, MAIN_ROOT_OFFSET + block_offset);

        const bool simple_block = item.block_type[1] == 'f' || item.block_type[1] == 'h';
        if (!simple_block && (!allow_root_index || (item.block_type[0] != 'r' && item.block_type[1] != 'i')))
        {
            return;
        }

        const auto entry_offsets = block_offset + offsetof(offsets_t, entries);

        for (int16_t i = 0; i < item.count; ++i)
        {
            if (simple_block)
            {
                const auto offset_entry = read_file_object<offset_entry_t>(file, MAIN_ROOT_OFFSET + entry_offsets, i);
                const auto subkey_block_offset = MAIN_ROOT_OFFSET + offset_entry.offset;
                const auto subkey = read_file_object<key_block_t>(file, subkey_block_offset);
                const auto subkey_name_len = subkey.len < 0 ? size_t{0} : std::min(static_cast<size_t>(subkey.len), sizeof(subkey.name));
                std::string subkey_name(subkey.name, subkey_name_len);

                const auto [it, inserted] = this->sub_keys_.emplace(std::move(subkey_name), make_hive_key(subkey));
                if (inserted)
                {
                    this->sub_keys_by_index_.emplace_back(it->first);
                }
            }
            else
            {
                const auto offset_entry = read_file_object<int32_t>(file, MAIN_ROOT_OFFSET + entry_offsets, i);
                parse_subkey_list(file, offset_entry, false);
            }
        }
    }

    void hive_key::parse(std::ifstream& file)
    {
        if (this->parsed_)
        {
            return;
        }

        this->parsed_ = true;

        // Values

        for (auto i = 0; i < this->value_count_; i++)
        {
            const auto offset = read_file_object<int>(file, MAIN_ROOT_OFFSET + this->value_offsets_ + 4, i);
            const auto value = read_file_object<value_block_t>(file, MAIN_ROOT_OFFSET + offset);

            const auto value_name_len = value.name_len < 0 ? size_t{0} : std::min(static_cast<size_t>(value.name_len), sizeof(value.name));
            std::string value_name(value.name, value_name_len);

            raw_hive_value raw_value{};
            raw_value.parsed = false;
            raw_value.type = value.value_type;
            raw_value.name_u16 = u8_to_u16(value_name);
            raw_value.name = value_name;
            raw_value.data_length = static_cast<uint32_t>(value.size);
            raw_value.data_offset = value.offset + 4;

            if (value.size & 1 << 31)
            {
                raw_value.data_length = value.size & 0xffff;
                raw_value.data_offset = offset + static_cast<int>(offsetof(value_block_t, offset));
            }

            const auto [it, inserted] = this->values_.emplace(std::move(value_name), std::move(raw_value));
            if (inserted)
            {
                this->values_by_index_.emplace_back(it->first);
            }
        }

        // Subkeys

        parse_subkey_list(file, this->subkey_block_offset_, true);
    }

    hive_parser::hive_parser(const std::filesystem::path& file_path)
        : file_(file_path, std::ios::binary),
          root_key_(parse_root_block(file_, file_path))
    {
    }

} // namespace sogen
