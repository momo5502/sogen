#include "std_include.hpp"
#include "section_view_manager.hpp"
#include "memory_manager.hpp"

#include <array>
#include <cstring>

namespace sogen
{
    namespace
    {
        constexpr size_t snapshot_block_size = 0x10000;

        bool is_zero_block(const std::span<const uint8_t> block)
        {
            static constexpr std::array<uint8_t, snapshot_block_size> zero_block{};
            return std::memcmp(block.data(), zero_block.data(), block.size()) == 0;
        }
    }

    uint64_t section_view_manager::create_storage(const size_t size, const bool shareable)
    {
        return this->adopt_storage(shareable ? utils::shared_host_buffer::create_named(size) : utils::shared_host_buffer{size});
    }

    uint64_t section_view_manager::adopt_storage(utils::shared_host_buffer memory)
    {
        const auto id = this->next_storage_id_++;
        this->storages_.emplace(id, storage{
                                        .memory = std::move(memory),
                                        .references = 1,
                                    });
        return id;
    }

    section_view_manager::file_stamp section_view_manager::get_file_stamp(const struct compat_stat& info)
    {
        const auto write_time = std::chrono::seconds{info.st_mtimespec.tv_sec} + std::chrono::nanoseconds{info.st_mtimespec.tv_nsec};
        return {
            .size = static_cast<uint64_t>(std::max<int64_t>(info.st_size, 0)),
            .write_time = std::chrono::duration_cast<std::chrono::nanoseconds>(write_time).count(),
        };
    }

    uint64_t section_view_manager::adopt_file_storage(utils::shared_host_buffer memory, file_identity file, std::u16string file_name,
                                                      const file_stamp stamp)
    {
        const auto previous = this->storages_.find(this->find_file_storage(file));
        auto& file_storage = this->file_storages_[file];
        const auto id = this->adopt_private_copy(std::move(memory), std::move(file_name));
        auto& stored = this->storages_.at(id);
        stored.file = std::move(file);
        stored.stamp = stamp;
        file_storage = id;

        if (previous != this->storages_.end() && previous->second.references == 0)
        {
            this->erase_storage(previous);
        }
        return id;
    }

    uint64_t section_view_manager::adopt_private_copy(utils::shared_host_buffer memory, std::u16string file_name)
    {
        const auto id = this->adopt_storage(std::move(memory));
        this->storages_.at(id).file_name = std::move(file_name);
        return id;
    }

    uint64_t section_view_manager::find_file_storage(const file_identity& file) const
    {
        const auto entry = this->file_storages_.find(file);
        return entry == this->file_storages_.end() ? 0 : entry->second;
    }

    uint64_t section_view_manager::find_reusable_file_storage(const file_identity& file, const file_stamp& stamp, const size_t minimum_size)
    {
        const auto entry = this->storages_.find(this->find_file_storage(file));
        if (entry == this->storages_.end())
        {
            return 0;
        }

        if (entry->second.references == 0 && (stamp != entry->second.stamp || entry->second.memory.size() < minimum_size))
        {
            this->erase_storage(entry);
            return 0;
        }

        return entry->first;
    }

    void section_view_manager::grow_storage(memory_manager& memory, const uint64_t storage_id, utils::shared_host_buffer larger)
    {
        auto& stored = this->storages_.at(storage_id);
        std::memcpy(larger.data(), stored.memory.data(), stored.memory.size());

        struct moving_view
        {
            uint64_t address{};
            view mapped{};
            std::vector<basic_memory_region<nt_memory_permission>> protections{};
        };

        std::vector<moving_view> moving{};
        for (const auto& [address, mapped] : this->views_)
        {
            if (mapped.storage_id == storage_id)
            {
                moving.push_back({.address = address, .mapped = mapped, .protections = memory.get_committed_regions(address)});
            }
        }

        const auto move_view = [&](const moving_view& view, const utils::shared_host_buffer& host_memory) {
            if (memory.get_region_kind(view.address) != memory_region_kind::free && !memory.release_memory(view.address, 0))
            {
                throw std::runtime_error("Cannot release a section view to move it");
            }

            alias_view(memory, view.address, view.mapped, host_memory, stored.file_name, view.protections);
        };

        size_t current = 0;
        try
        {
            for (; current < moving.size(); ++current)
            {
                move_view(moving[current], larger);
            }
        }
        catch (...)
        {
            // A view left on the larger copy would map freed memory once it is gone, so failing to move one back is fatal.
            const auto move_back = [&]() noexcept {
                for (size_t i = 0; i <= current; ++i)
                {
                    move_view(moving[i], stored.memory);
                }
            };
            move_back();
            throw;
        }

        stored.memory = std::move(larger);
        stored.snapshot_dirty = true;
    }

    void section_view_manager::write_file_storage(const file_identity& file, const uint64_t offset, const std::span<const std::byte> data,
                                                  const file_stamp& stamp)
    {
        const auto entry = this->storages_.find(this->find_file_storage(file));
        if (entry == this->storages_.end())
        {
            return;
        }

        if (offset < entry->second.memory.size())
        {
            const auto size = std::min(static_cast<uint64_t>(data.size()), entry->second.memory.size() - offset);
            std::memcpy(entry->second.memory.data() + offset, data.data(), static_cast<size_t>(size));
            entry->second.snapshot_dirty = true;
        }
        entry->second.stamp = stamp;
    }

    void section_view_manager::add_reference(const uint64_t storage_id)
    {
        auto& stored = this->storages_.at(storage_id);
        if (stored.references++ == 0 && std::erase(this->kept_storages_, storage_id) != 0)
        {
            this->kept_bytes_ -= stored.memory.size();
        }
    }

    void section_view_manager::release_storage(const uint64_t storage_id)
    {
        const auto entry = this->storages_.find(storage_id);
        if (entry != this->storages_.end())
        {
            this->drop_reference(entry);
        }
    }

    size_t section_view_manager::storage_size(const uint64_t storage_id) const
    {
        const auto entry = this->storages_.find(storage_id);
        return entry == this->storages_.end() ? 0 : entry->second.memory.size();
    }

    std::optional<std::span<const uint8_t>> section_view_manager::storage_data(const uint64_t storage_id) const
    {
        const auto entry = this->storages_.find(storage_id);
        if (entry == this->storages_.end())
        {
            return std::nullopt;
        }
        return std::span<const uint8_t>{entry->second.memory.data(), entry->second.memory.size()};
    }

    std::string_view section_view_manager::storage_name(const uint64_t storage_id) const
    {
        const auto entry = this->storages_.find(storage_id);
        return entry == this->storages_.end() ? std::string_view{} : entry->second.memory.name();
    }

    uint64_t section_view_manager::map_view(memory_manager& memory, const uint64_t storage_id, const uint64_t offset, const size_t size,
                                            const nt_memory_permission permissions, const uint64_t highest_address,
                                            const uint64_t requested_address)
    {
        const auto entry = this->storages_.find(storage_id);
        if (entry == this->storages_.end() || size == 0 || offset > entry->second.memory.size() ||
            size > entry->second.memory.size() - offset)
        {
            return 0;
        }

        const host_memory_view source{entry->second.memory, static_cast<size_t>(offset)};
        uint64_t address = requested_address;
        if (address != 0 && (address < MIN_ALLOCATION_ADDRESS || address >= MAX_ALLOCATION_END_EXCL ||
                             size > MAX_ALLOCATION_END_EXCL - address || address + size - 1 > highest_address))
        {
            return 0;
        }

        // Copied before the view exists: once it is recorded and its storage referenced, nothing may throw.
        auto file_name = entry->second.file_name;
        const auto replaces_placeholder = address != 0 && memory.get_region_kind(address) == memory_region_kind::placeholder;
        if (address == 0)
        {
            address = memory.allocate_host_memory(size, source, permissions, highest_address);
        }
        else if (replaces_placeholder ? !memory.replace_placeholder_with_host_memory(address, size, source, permissions)
                                      : !memory.allocate_host_memory_at(address, size, source, permissions))
        {
            address = 0;
        }

        if (address == 0)
        {
            return 0;
        }

        try
        {
            this->views_.emplace(address, view{
                                              .storage_id = storage_id,
                                              .offset = offset,
                                              .size = size,
                                              .permissions = permissions,
                                          });
        }
        catch (...)
        {
            memory.release_memory(address, 0);

            // A view that fails to map leaves the placeholder it was to replace, as on Windows.
            if (replaces_placeholder)
            {
                (void)memory.allocate_memory(address, size, memory_permission::none, true, memory_region_kind::placeholder);
            }
            throw;
        }

        ++entry->second.references;
        entry->second.snapshot_dirty = true;
        if (!file_name.empty())
        {
            memory.set_region_mapped_filename(address, std::move(file_name));
        }
        return address;
    }

    std::map<uint64_t, section_view_manager::view>::const_iterator section_view_manager::find_view(const uint64_t address) const
    {
        auto entry = this->views_.upper_bound(address);
        if (entry == this->views_.begin())
        {
            return this->views_.end();
        }

        --entry;
        return address - entry->first < entry->second.size ? entry : this->views_.end();
    }

    void section_view_manager::alias_view(memory_manager& memory, const uint64_t address, const view& mapped,
                                          const utils::shared_host_buffer& host_memory, const std::u16string& file_name,
                                          const std::span<const basic_memory_region<nt_memory_permission>> protections)
    {
        if (!memory.allocate_host_memory_at(address, static_cast<size_t>(mapped.size), {host_memory, static_cast<size_t>(mapped.offset)},
                                            mapped.permissions))
        {
            throw std::runtime_error("Cannot map a section view at its address");
        }

        if (!file_name.empty())
        {
            memory.set_region_mapped_filename(address, file_name);
        }

        for (const auto& region : protections)
        {
            if (region.permissions != mapped.permissions &&
                !memory.protect_memory(region.start, region.length, region.permissions, nullptr))
            {
                throw std::runtime_error("Cannot keep the protection of a section view");
            }
        }
    }

    bool section_view_manager::contains(const uint64_t address, const uint64_t size) const
    {
        const auto entry = this->find_view(address);
        return entry != this->views_.end() && size <= entry->second.size - (address - entry->first);
    }

    bool section_view_manager::unmap_view(memory_manager& memory, const uint64_t address, const bool preserve_placeholder)
    {
        const auto entry = this->find_view(address);
        if (entry == this->views_.end())
        {
            return false;
        }

        const auto [base, mapped] = *entry;

        if (!memory.release_memory(base, 0))
        {
            throw std::runtime_error("Failed to release a section view");
        }
        this->views_.erase(entry);
        this->release_storage(mapped.storage_id);

        if (preserve_placeholder &&
            !memory.allocate_memory(base, static_cast<size_t>(mapped.size), memory_permission::none, true, memory_region_kind::placeholder))
        {
            throw std::runtime_error("Failed to leave a placeholder where a section view was");
        }
        return true;
    }

    void section_view_manager::serialize(utils::buffer_serializer& buffer, const memory_manager& memory) const
    {
        buffer.write(this->next_storage_id_);
        buffer.write(this->storages_.size());
        for (const auto& [id, stored] : this->storages_)
        {
            buffer.write(id);
            buffer.write(stored.references);
            buffer.write_optional(stored.file);
            buffer.write(stored.file_name);
            buffer.write(stored.stamp.size);
            buffer.write(stored.stamp.write_time);
            buffer.write(stored.memory.size());

            std::vector<uint64_t> written_blocks{};
            for (size_t offset = 0; offset < stored.memory.size(); offset += snapshot_block_size)
            {
                const auto block = std::span(stored.memory.data() + offset, std::min(snapshot_block_size, stored.memory.size() - offset));
                if (!is_zero_block(block))
                {
                    written_blocks.push_back(offset);
                }
            }

            buffer.write_vector(written_blocks);
            for (const auto offset : written_blocks)
            {
                buffer.write(stored.memory.data() + offset,
                             std::min(snapshot_block_size, stored.memory.size() - static_cast<size_t>(offset)));
            }
        }

        buffer.write_map(this->views_);
        for (const auto address : this->views_ | std::views::keys)
        {
            buffer.write_vector(memory.get_committed_regions(address));
        }
    }

    void section_view_manager::capture_snapshot()
    {
        for (auto& stored : this->storages_ | std::views::values)
        {
            stored.snapshot_dirty = !stored.memory.name().empty();
        }
        for (const auto& mapped : this->views_ | std::views::values)
        {
            this->storages_.at(mapped.storage_id).snapshot_dirty = true;
        }
    }

    void section_view_manager::deserialize(utils::buffer_deserializer& buffer, const bool is_snapshot)
    {
        std::map<uint64_t, storage> previous{};
        if (is_snapshot)
        {
            previous = std::move(this->storages_);
        }
        this->views_.clear();
        this->storages_.clear();
        this->file_storages_.clear();
        this->kept_storages_.clear();
        this->kept_bytes_ = 0;

        buffer.read(this->next_storage_id_);
        const auto storage_count = buffer.read<size_t>();
        for (size_t i = 0; i < storage_count; ++i)
        {
            const auto id = buffer.read<uint64_t>();
            const auto references = buffer.read<uint32_t>();

            auto& stored = this->storages_[id];
            buffer.read_optional(stored.file);
            buffer.read(stored.file_name);
            buffer.read(stored.stamp.size);
            buffer.read(stored.stamp.write_time);
            const auto size = buffer.read<size_t>();
            const auto existing = previous.find(id);
            const bool reused = existing != previous.end() && existing->second.memory.size() == size;
            const bool restore_data = !reused || existing->second.snapshot_dirty;
            stored.memory = reused ? std::move(existing->second.memory) : utils::shared_host_buffer{size};
            stored.references = references;
            if (stored.file)
            {
                this->file_storages_[*stored.file] = id;
            }
            if (references == 0)
            {
                this->kept_storages_.push_back(id);
                this->kept_bytes_ += size;
            }

            const auto clear_zero_range = [&](const size_t start, const size_t end) {
                if (!reused || !restore_data)
                {
                    return;
                }
                for (auto offset = start; offset < end; offset += snapshot_block_size)
                {
                    const auto length = std::min(snapshot_block_size, end - offset);
                    auto block = std::span(stored.memory.data() + offset, length);
                    if (!is_zero_block(block))
                    {
                        std::memset(block.data(), 0, length);
                    }
                }
            };
            size_t cursor = 0;
            for (const auto offset : buffer.read_vector<uint64_t>())
            {
                if (offset >= size)
                {
                    throw std::runtime_error("Saved section memory block lies outside its section");
                }
                clear_zero_range(cursor, static_cast<size_t>(offset));
                const auto data = buffer.read_data(std::min(snapshot_block_size, static_cast<size_t>(size - offset)));
                if (restore_data && (!reused || std::memcmp(stored.memory.data() + offset, data.data(), data.size()) != 0))
                {
                    std::memcpy(stored.memory.data() + offset, data.data(), data.size());
                }
                cursor = std::max(cursor, static_cast<size_t>(offset) + data.size());
            }
            clear_zero_range(cursor, size);
            stored.snapshot_dirty = !is_snapshot || !stored.memory.name().empty();
        }

        buffer.read_map(this->views_);
        this->restored_protections_.clear();
        for (const auto& [address, mapped] : this->views_)
        {
            auto regions = buffer.read_vector<basic_memory_region<nt_memory_permission>>();
            if (std::ranges::any_of(regions, [&](const basic_memory_region<nt_memory_permission>& region) {
                    return region.start < address || region.length == 0 || region.start - address >= mapped.size ||
                           region.length > mapped.size - (region.start - address);
                }))
            {
                throw std::runtime_error("Saved section view protection lies outside its view");
            }
            this->restored_protections_[address] = std::move(regions);
        }

        for (const auto& mapped : this->views_ | std::views::values)
        {
            const auto stored = this->storages_.find(mapped.storage_id);
            if (stored == this->storages_.end() || mapped.size == 0 || mapped.offset > stored->second.memory.size() ||
                mapped.size > stored->second.memory.size() - mapped.offset)
            {
                throw std::runtime_error("Section view does not fit its saved section memory");
            }
            stored->second.snapshot_dirty = true;
        }
    }

    void section_view_manager::restore_views(memory_manager& memory)
    {
        for (const auto& [address, mapped] : this->views_)
        {
            const auto& stored = this->storages_.at(mapped.storage_id);
            alias_view(memory, address, mapped, stored.memory, stored.file_name, this->restored_protections_[address]);
        }

        this->restored_protections_.clear();
    }

    void section_view_manager::drop_reference(const std::map<uint64_t, storage>::iterator entry)
    {
        if (--entry->second.references != 0)
        {
            return;
        }

        const auto is_file_storage = entry->second.file && this->find_file_storage(*entry->second.file) == entry->first;
        if (!is_file_storage || entry->second.memory.size() > unused_file_storage_limit)
        {
            this->erase_storage(entry);
            return;
        }

        this->kept_storages_.push_back(entry->first);
        this->kept_bytes_ += entry->second.memory.size();
        this->trim_kept_storages();
    }

    void section_view_manager::erase_storage(const std::map<uint64_t, storage>::iterator entry)
    {
        if (std::erase(this->kept_storages_, entry->first) != 0)
        {
            this->kept_bytes_ -= entry->second.memory.size();
        }

        if (entry->second.file)
        {
            const auto file = this->file_storages_.find(*entry->second.file);
            if (file != this->file_storages_.end() && file->second == entry->first)
            {
                this->file_storages_.erase(file);
            }
        }
        this->storages_.erase(entry);
    }

    void section_view_manager::trim_kept_storages()
    {
        while (this->kept_bytes_ > unused_file_storage_limit && !this->kept_storages_.empty())
        {
            this->erase_storage(this->storages_.find(this->kept_storages_.front()));
        }
    }
}
