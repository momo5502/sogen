#include "std_include.hpp"
#include "memory_manager.hpp"

#include "memory_region.hpp"
#include "address_utils.hpp"
#include "memory_permission_ext.hpp"

#include <vector>
#include <optional>
#include <stdexcept>
#include <cassert>

namespace sogen
{

    namespace
    {
        void split_regions(memory_manager::committed_region_map& regions, const std::vector<uint64_t>& split_points)
        {
            for (auto i = regions.begin(); i != regions.end(); ++i)
            {
                for (const auto split_point : split_points)
                {
                    if (is_within_start_and_length(split_point, i->first, i->second.length) && i->first != split_point)
                    {
                        const auto first_length = split_point - i->first;
                        const auto second_length = i->second.length - first_length;

                        i->second.length = static_cast<size_t>(first_length);

                        regions[split_point] = memory_manager::committed_region{
                            .length = static_cast<size_t>(second_length),
                            .permissions = i->second.permissions,
                        };
                    }
                }
            }
        }

        void merge_regions(memory_manager::committed_region_map& regions)
        {
            for (auto i = regions.begin(); i != regions.end();)
            {
                assert(i->second.length > 0);

                auto next = i;
                std::advance(next, 1);

                if (next == regions.end())
                {
                    break;
                }

                assert(next->second.length > 0);

                const auto end = i->first + i->second.length;
                assert(end <= next->first);

                if (end != next->first || i->second.permissions != next->second.permissions)
                {
                    ++i;
                    continue;
                }

                i->second.length += next->second.length;
                regions.erase(next);
            }
        }
    }

    namespace utils
    {
        static void serialize(buffer_serializer& buffer, const memory_manager::committed_region& region)
        {
            buffer.write<uint64_t>(region.length);
            buffer.write(region.permissions);
        }

        static void deserialize(buffer_deserializer& buffer, memory_manager::committed_region& region)
        {
            region.length = static_cast<size_t>(buffer.read<uint64_t>());
            region.permissions = buffer.read<nt_memory_permission>();
        }

        static void serialize(buffer_serializer& buffer, const memory_manager::reserved_region& region)
        {
            buffer.write(region.kind);
            buffer.write(region.mapped_filename);
            buffer.write(region.initial_permission);
            buffer.write<uint64_t>(region.length);
            buffer.write_map(region.committed_regions);
        }

        static void deserialize(buffer_deserializer& buffer, memory_manager::reserved_region& region)
        {
            buffer.read(region.kind);
            buffer.read(region.mapped_filename);
            buffer.read(region.initial_permission);
            region.length = static_cast<size_t>(buffer.read<uint64_t>());
            buffer.read_map(region.committed_regions);
        }
    }

    void memory_manager::update_layout_version()
    {
#if SOGEN_REFLECTION_LEVEL > 0
        this->layout_version_.fetch_add(1, std::memory_order_relaxed);
#endif
    }

    memory_stats memory_manager::compute_memory_stats() const
    {
        memory_stats stats{};
        stats.reserved_memory = 0;
        stats.committed_memory = 0;

        for (const auto& reserved_region : this->reserved_regions_ | std::views::values)
        {
            stats.reserved_memory += reserved_region.length;

            for (const auto& committed_region : reserved_region.committed_regions | std::views::values)
            {
                stats.committed_memory += committed_region.length;
            }
        }

        return stats;
    }

    memory_permission memory_manager::get_effective_permissions(const nt_memory_permission permissions) const
    {
        if (permissions.is_guarded())
        {
            return memory_permission::none;
        }

        auto effective = permissions.common;
        if (!this->dep_enabled_ && effective != memory_permission::none)
        {
            effective |= memory_permission::exec;
        }

        // x86 paging cannot express execute-only pages: Windows reports PAGE_EXECUTE for them, but the code stays
        // readable, and some images have sections without IMAGE_SCN_MEM_READ.
        if (this->execute_implies_read_ && (effective & memory_permission::exec) != memory_permission::none)
        {
            effective |= memory_permission::read;
        }

        return effective;
    }

    void memory_manager::set_dep_enabled(const bool enabled)
    {
        if (this->dep_enabled_ == enabled)
        {
            return;
        }

        this->dep_enabled_ = enabled;
        this->reapply_memory_protections();
    }

    void memory_manager::set_execute_implies_read(const bool enabled)
    {
        if (this->execute_implies_read_ == enabled)
        {
            return;
        }

        this->execute_implies_read_ = enabled;
        this->reapply_memory_protections();
    }

    void memory_manager::reapply_memory_protections()
    {
        for (const auto& reserved : this->reserved_regions_ | std::views::values)
        {
            if (reserved.kind == memory_region_kind::mmio)
            {
                continue;
            }

            for (const auto& [address, region] : reserved.committed_regions)
            {
                this->apply_memory_protection(address, region.length, this->get_effective_permissions(region.permissions));
            }
        }
    }

    void memory_manager::serialize_memory_state(utils::buffer_serializer& buffer, const bool is_snapshot) const
    {
        buffer.write_atomic(this->layout_version_);
        buffer.write(this->default_allocation_address_);
        buffer.write(this->dep_enabled_);
        buffer.write_map(this->reserved_regions_);

        if (is_snapshot)
        {
            return;
        }

        for (const auto& reserved_region : this->reserved_regions_)
        {
            if (reserved_region.second.kind == memory_region_kind::mmio)
            {
                continue;
            }

            for (const auto& region : reserved_region.second.committed_regions)
            {
                buffer.write_chunked(region.second.length, [&](const size_t offset, const std::span<std::byte> chunk) {
                    this->read_memory(region.first + offset, chunk.data(), chunk.size());
                });
            }
        }
    }

    void memory_manager::deserialize_memory_state(utils::buffer_deserializer& buffer, const bool is_snapshot)
    {
        if (!is_snapshot)
        {
            assert(this->reserved_regions_.empty());
        }

        buffer.read_atomic(this->layout_version_);
        buffer.read(this->default_allocation_address_);
        buffer.read(this->dep_enabled_);
        buffer.read_map(this->reserved_regions_);

        if (is_snapshot)
        {
            return;
        }

        for (auto i = this->reserved_regions_.begin(); i != this->reserved_regions_.end();)
        {
            auto& reserved_region = i->second;
            if (reserved_region.kind == memory_region_kind::mmio)
            {
                i = this->reserved_regions_.erase(i);
                continue;
            }

            ++i;

            for (const auto& region : reserved_region.committed_regions)
            {
                const auto effective_permission = this->get_effective_permissions(region.second.permissions);
                this->map_memory(region.first, region.second.length, effective_permission);
                buffer.read_chunked(region.second.length, [&](const size_t offset, const std::span<const std::byte> chunk) {
                    this->write_memory(region.first + offset, chunk.data(), chunk.size());
                });
            }
        }
    }

    bool memory_manager::protect_memory(const uint64_t address, const size_t size, const nt_memory_permission permissions,
                                        nt_memory_permission* old_permissions)
    {
        const auto entry = this->find_reserved_region(address);
        if (entry == this->reserved_regions_.end())
        {
            return false;
        }

        const auto end = address + size;
        const auto region_end = entry->first + entry->second.length;

        if (region_end < end)
        {
            throw std::runtime_error("Cross region protect not supported yet!");
        }

        std::optional<nt_memory_permission> old_first_permissions{};

        auto& committed_regions = entry->second.committed_regions;
        split_regions(committed_regions, {address, end});

        const auto effective_permission = this->get_effective_permissions(permissions);

        for (auto& sub_region : committed_regions)
        {
            if (sub_region.first >= end)
            {
                break;
            }

            const auto sub_region_end = sub_region.first + sub_region.second.length;
            if (sub_region.first >= address && sub_region_end <= end)
            {
                if (!old_first_permissions.has_value())
                {
                    old_first_permissions = sub_region.second.permissions;
                }

                this->apply_memory_protection(sub_region.first, sub_region.second.length, effective_permission);
                sub_region.second.permissions = permissions;
            }
        }

        if (old_permissions)
        {
            *old_permissions = old_first_permissions.value_or(memory_permission::none);
        }

        merge_regions(committed_regions);

        this->update_layout_version();

        return true;
    }

    bool memory_manager::is_guard_page(const uint64_t address)
    {
        return this->get_region_info(address).permissions.is_guarded();
    }

    bool memory_manager::release_guard_page(const uint64_t address)
    {
        const auto region = this->get_region_info(address);
        if (!region.permissions.is_guarded())
        {
            return false;
        }

        constexpr size_t page_size = 0x1000;
        return this->protect_memory(page_align_down(address), page_size, region.permissions & ~memory_permission_ext::guard);
    }

    std::optional<uint64_t> memory_manager::find_guard_page_violation_address(const uint64_t address, const size_t size,
                                                                              const memory_permission operation)
    {
        constexpr uint64_t page_size = 0x1000;
        const auto first_page = page_align_down(address);
        const auto last_page = page_align_down(address + std::max<size_t>(size, 1) - 1);
        for (auto page = first_page;; page += page_size)
        {
            const auto permissions = this->get_region_info(page).permissions;
            if (permissions.is_guarded())
            {
                return page == first_page ? address : page;
            }

            if ((this->get_effective_permissions(permissions) & operation) != operation || page == last_page)
            {
                return std::nullopt;
            }
        }
    }

    bool memory_manager::allocate_mmio(const uint64_t address, const size_t size, mmio_read_callback read_cb, mmio_write_callback write_cb)
    {
        if (this->overlaps_reserved_region(address, size, true))
        {
            return false;
        }

        this->carve_host_reserved_hole(address, size);
        this->map_mmio(address, size, std::move(read_cb), std::move(write_cb));

        const auto entry = this->reserved_regions_
                               .try_emplace(address,
                                            reserved_region{
                                                .length = size,
                                                .kind = memory_region_kind::mmio,
                                            })
                               .first;

        entry->second.committed_regions[address] = committed_region{
            .length = size,
            .permissions = memory_permission::read_write,
        };

        this->update_layout_version();

        return true;
    }

    namespace
    {
        // Host memory for a native process goes above 4 GiB even where an older executable moves its default allocation
        // address down: backends sharing the address space with the guest can only hand memory there to a new process.
        uint64_t host_memory_start(const uint64_t highest_address)
        {
            return highest_address >= DEFAULT_ALLOCATION_ADDRESS_64BIT ? DEFAULT_ALLOCATION_ADDRESS_64BIT : 0;
        }
    }

    bool memory_manager::allocate_host_memory_at(const uint64_t address, const size_t size, const host_memory_view source,
                                                 const nt_memory_permission permissions)
    {
        if (size == 0 || address < MIN_ALLOCATION_ADDRESS || address >= MAX_ALLOCATION_END_EXCL || size > MAX_ALLOCATION_END_EXCL - address)
        {
            return false;
        }

        const bool uses_existing_host_mapping =
            this->memory_->host_memory_mapping_requires_identity() ||
            (this->memory_->host_memory_can_stay_in_place() && address == get_untagged_pointer_address(source.data));
        if (this->overlaps_reserved_region(address, size, uses_existing_host_mapping))
        {
            return false;
        }

        if (uses_existing_host_mapping)
        {
            this->carve_host_reserved_hole(address, size);
        }
        else
        {
            try
            {
                this->memory_->reserve_guest_address_range(address, size);
            }
            catch (const host_memory_collision&)
            {
                return false;
            }
        }

        if (!this->register_host_memory(address, size, source, permissions))
        {
            if (!uses_existing_host_mapping)
            {
                this->release_host_claims(address + size);
            }
            return false;
        }

        return true;
    }

    bool memory_manager::replace_placeholder_with_host_memory(const uint64_t address, const size_t size, const host_memory_view source,
                                                              const nt_memory_permission permissions)
    {
        const auto entry = this->reserved_regions_.find(address);
        if (entry == this->reserved_regions_.end() || entry->second.kind != memory_region_kind::placeholder || entry->second.length != size)
        {
            return false;
        }

        auto placeholder = this->reserved_regions_.extract(entry);
        if (this->register_host_memory(address, size, source, permissions))
        {
            return true;
        }

        this->reserved_regions_.insert(std::move(placeholder));
        this->update_layout_version();
        return false;
    }

    bool memory_manager::register_host_memory(const uint64_t address, const size_t size, const host_memory_view source,
                                              const nt_memory_permission permissions)
    {
        const auto effective = this->get_effective_permissions(permissions);
        const bool mapped = source.buffer ? this->memory_->map_shared_host_memory(address, size, *source.buffer, source.offset, effective)
                                          : this->map_host_memory(address, size, source.data, effective);
        if (!mapped)
        {
            return false;
        }

        const auto entry = this->reserved_regions_
                               .try_emplace(address,
                                            reserved_region{
                                                .length = size,
                                                .kind = memory_region_kind::mmio,
                                            })
                               .first;

        entry->second.committed_regions[address] = committed_region{
            .length = size,
            .permissions = permissions,
        };

        this->update_layout_version();

        return true;
    }

    uint64_t memory_manager::allocate_host_memory(const size_t size, const host_memory_view source, const nt_memory_permission permissions,
                                                  const uint64_t highest_address)
    {
        if (size == 0 || source.data == nullptr)
        {
            return 0;
        }

        const bool uses_existing_host_mapping = this->memory_->host_memory_mapping_requires_identity();
        uint64_t address = uses_existing_host_mapping
                               ? get_untagged_pointer_address(source.data)
                               : this->find_free_host_allocation_base(size, host_memory_start(highest_address), highest_address);
        if (source.buffer && !uses_existing_host_mapping)
        {
            while (address)
            {
                const auto end = this->memory_->shared_host_memory_conflict_end(address, size);
                if (!end)
                {
                    break;
                }
                if (end > highest_address || end > this->get_maximum_allocation_address())
                {
                    return 0;
                }
                address = this->find_free_host_allocation_base(size, end, highest_address);
            }
        }

        const auto within_guest_bounds = [&](const uint64_t candidate) {
            return candidate >= MIN_ALLOCATION_ADDRESS && candidate < MAX_ALLOCATION_END_EXCL &&
                   size <= MAX_ALLOCATION_END_EXCL - candidate && candidate + size - 1 <= highest_address;
        };

        if (!within_guest_bounds(address))
        {
            return 0;
        }

        if (!this->allocate_host_memory_at(address, size, source, permissions))
        {
            const uint64_t in_place = get_untagged_pointer_address(source.data);
            if (source.buffer || uses_existing_host_mapping || !this->memory_->host_memory_can_stay_in_place() ||
                !within_guest_bounds(in_place) || !this->allocate_host_memory_at(in_place, size, source, permissions))
            {
                return 0;
            }
            return in_place;
        }

        return address;
    }

    std::vector<basic_memory_region<nt_memory_permission>> memory_manager::get_committed_regions(const uint64_t region_base) const
    {
        std::vector<basic_memory_region<nt_memory_permission>> regions{};
        const auto entry = this->reserved_regions_.find(region_base);
        if (entry == this->reserved_regions_.end())
        {
            return regions;
        }

        for (const auto& [address, region] : entry->second.committed_regions)
        {
            regions.push_back({.start = address, .length = region.length, .permissions = region.permissions});
        }
        return regions;
    }

    bool memory_manager::host_memory_can_stay_in_place() const
    {
        return this->memory_->host_memory_can_stay_in_place();
    }

    // Sticky, because the layout of stacks created while it held stays as it is: a backend whose watchpoints come
    // back after a debugger detaches must not get new stacks with guard pages that could be lost again.
    bool memory_manager::supports_page_granular_protection() const
    {
        if (!this->page_granular_protection_lost_ && !this->memory_->supports_page_granular_protection())
        {
            this->page_granular_protection_lost_ = true;
        }

        return !this->page_granular_protection_lost_;
    }

    bool memory_manager::supports_restartable_faults() const
    {
        return this->memory_->supports_restartable_faults();
    }

    bool memory_manager::supports_guarded_stack_growth() const
    {
        return this->supports_page_granular_protection() && this->supports_restartable_faults();
    }

    bool memory_manager::can_alias_host_memory_anywhere() const
    {
        return this->memory_->supports_host_memory_mapping() && !this->memory_->host_memory_mapping_requires_identity();
    }

    uint64_t memory_manager::allocate_placed_host_memory(const size_t size, const nt_memory_permission permissions,
                                                         const uint64_t highest_address,
                                                         const std::function<bool(void* host_address)>& place)
    {
        if (size == 0 || this->memory_->host_placement_address(MIN_ALLOCATION_ADDRESS) == 0)
        {
            return 0;
        }

        const uint64_t address = this->find_free_host_allocation_base(size, host_memory_start(highest_address), highest_address);
        if (address == 0 || !this->allocate_placed_host_memory_at(address, size, permissions, place))
        {
            return 0;
        }

        return address;
    }

    bool memory_manager::allocate_placed_host_memory_at(const uint64_t address, const size_t size, const nt_memory_permission permissions,
                                                        const std::function<bool(void* host_address)>& place)
    {
        if (size == 0 || this->memory_->host_placement_address(address) == 0 || this->overlaps_reserved_region(address, size, false))
        {
            return false;
        }

        auto* host_address = reinterpret_cast<void*>(this->memory_->host_placement_address(address));
        this->memory_->reserve_guest_address_range(address, size);
        if (!place(host_address))
        {
            this->release_host_claims(address + size);
            return false;
        }

        if (!this->register_host_memory(address, size, host_address, permissions))
        {
            throw std::runtime_error("Failed to register placed host memory in a free guest range");
        }

        return true;
    }

    uint64_t memory_manager::host_placement_address(const uint64_t address) const
    {
        return this->memory_->host_placement_address(address);
    }

    void memory_manager::release_placed_host_range(const uint64_t address, const uint64_t size)
    {
        this->memory_->release_placed_host_range(address, size);
    }

    void memory_manager::reserve_host_memory_ranges()
    {
        for (const auto& range : this->memory_->reserved_host_ranges())
        {
            this->reserve_host_range_gaps(range.address, range.size);
        }
    }

    void memory_manager::reserve_host_memory_ranges_in(const uint64_t address, const size_t size)
    {
        for (const auto& range : this->memory_->reserved_host_ranges_in(address, size))
        {
            this->reserve_host_range_gaps(range.address, range.size);
        }
    }

    void memory_manager::reserve_host_range_gaps(const uint64_t address, const size_t size)
    {
        // A backend-reported range can partially overlap existing entries - its own earlier records,
        // guest allocations made since, or an MMIO hole carved by allocate_mmio - so each still
        // uncovered gap is recorded individually instead of failing the whole range. Tagged
        // host_reserved rather than private_allocation so allocate_mmio can still claim addresses in
        // here.
        const uint64_t end = address + size;
        uint64_t cursor = address;

        while (cursor < end)
        {
            const auto next = this->reserved_regions_.upper_bound(cursor);
            if (next != this->reserved_regions_.begin())
            {
                const auto& prev = *std::prev(next);
                const auto prev_end = prev.first + prev.second.length;
                if (prev_end > cursor)
                {
                    cursor = prev_end;
                    continue;
                }
            }

            const auto gap_end = next == this->reserved_regions_.end() ? end : std::min<uint64_t>(end, next->first);
            if (gap_end > cursor && this->allocate_memory_raw(cursor, static_cast<size_t>(gap_end - cursor), nt_memory_permission{}, true,
                                                              memory_region_kind::host_reserved))
            {
                this->host_reserved_addresses_.push_back(cursor);
            }

            cursor = gap_end;
        }
    }

    void memory_manager::carve_host_reserved_hole(const uint64_t address, const size_t size)
    {
        // allocate_mmio may claim addresses inside a host_reserved range (see
        // overlaps_reserved_region's ignore_host_reserved). Nesting the MMIO entry inside it would
        // break the pairwise-non-overlap invariant overlaps_reserved_region's fast path depends on,
        // so the surrounding host_reserved coverage is split around the hole instead.
        const uint64_t end = address + size;

        auto it = this->reserved_regions_.upper_bound(address);
        if (it != this->reserved_regions_.begin())
        {
            --it;
        }

        while (it != this->reserved_regions_.end() && it->first < end)
        {
            const auto region_start = it->first;
            const auto region_end = region_start + it->second.length;

            if (region_end <= address || it->second.kind != memory_region_kind::host_reserved)
            {
                ++it;
                continue;
            }

            assert(it->second.committed_regions.empty());
            const bool was_tracked = std::erase(this->host_reserved_addresses_, region_start) != 0;
            it = this->reserved_regions_.erase(it);

            if (region_start < address)
            {
                this->reserved_regions_.try_emplace(region_start, reserved_region{
                                                                      .length = static_cast<size_t>(address - region_start),
                                                                      .kind = memory_region_kind::host_reserved,
                                                                  });
                if (was_tracked)
                {
                    this->host_reserved_addresses_.push_back(region_start);
                }
            }

            if (region_end > end)
            {
                it = this->reserved_regions_
                         .try_emplace(end,
                                      reserved_region{
                                          .length = static_cast<size_t>(region_end - end),
                                          .kind = memory_region_kind::host_reserved,
                                      })
                         .first;
                if (was_tracked)
                {
                    this->host_reserved_addresses_.push_back(end);
                }
                ++it;
            }
        }
    }

    bool memory_manager::host_window_is_free(const uint64_t address, const size_t size) const
    {
        return this->memory_->reserved_host_ranges_in(address, size).empty();
    }

    void memory_manager::reset_host_memory_ranges()
    {
        for (const auto addr : this->host_reserved_addresses_)
        {
            this->release_memory(addr, 0);
        }
        this->host_reserved_addresses_.clear();

        this->reserve_host_memory_ranges();
    }

    bool memory_manager::allocate_memory(const uint64_t address, const size_t size, const nt_memory_permission permissions,
                                         const bool reserve_only, const memory_region_kind kind)
    {
        // On a backend sharing the address space with the guest (FEX on Apple), a host framework can
        // claim a guest-visible VA at any time - e.g. AppKit/SkyLight lazily vm_allocate'ing a
        // window-tag shared page into a gap freed by an earlier guest DLL unload - and a fixed-address
        // mmap over it would silently destroy that mapping, so the target window is confirmed against
        // the live host layout, not sogen's bookkeeping as of the last rescan. Module preferred-base
        // loads hit this on every DLL map/remap; a collision surfaces as an overlaps_reserved_region
        // hit, routing relocatable modules through the existing find_free_allocation_base fallback.
        // Only [address, size) is rescanned - the sole window this call could clobber - since a
        // full-address-space rescan grows costlier as the host map does, for no added safety.
        this->reserve_host_memory_ranges_in(address, size);

        try
        {
            if (!this->allocate_memory_raw(address, size, permissions, reserve_only, kind))
            {
                return false;
            }

            // A reserve-only range never reaches map_memory, so nothing else claims it at the host level:
            // the host allocator would stay free to hand the address out until the guest commits, and the
            // commit's MAP_FIXED would then clobber whatever landed there.
            if (reserve_only)
            {
                if (kind == memory_region_kind::placeholder)
                {
                    this->memory_->reserve_guest_placeholder(address, size);
                }
                else
                {
                    this->memory_->reserve_guest_address_range(address, size);
                }
            }
        }
        catch (const host_memory_collision&)
        {
            this->release_memory(address, 0);
            return false;
        }

        return true;
    }

    bool memory_manager::allocate_memory_raw(const uint64_t address, const size_t size, const nt_memory_permission permissions,
                                             const bool reserve_only, const memory_region_kind kind)
    {
        const auto maximum_address = this->get_maximum_allocation_address();
        if (size > maximum_address || address > maximum_address - size + 1 || this->overlaps_reserved_region(address, size))
        {
            return false;
        }

        const auto entry = this->reserved_regions_
                               .try_emplace(address,
                                            reserved_region{
                                                .length = size,
                                                .initial_permission = permissions.flattened(),
                                                .kind = kind,
                                            })
                               .first;

        if (!reserve_only)
        {
            this->map_memory(address, size, this->get_effective_permissions(permissions));
            entry->second.committed_regions[address] = committed_region{
                .length = size,
                .permissions = permissions,
            };
        }

        this->update_layout_version();

        return true;
    }

    bool memory_manager::commit_memory(const uint64_t address, const size_t size, const nt_memory_permission permissions)
    {
        return this->commit_memory(address, size, permissions, false);
    }

    bool memory_manager::commit_image_memory(const uint64_t address, const size_t size, const nt_memory_permission permissions)
    {
        const auto entry = this->find_reserved_region(address);
        if (entry == this->reserved_regions_.end() || entry->second.kind != memory_region_kind::section_image)
        {
            return false;
        }

        return this->commit_memory(address, size, permissions, true);
    }

    bool memory_manager::commit_memory(const uint64_t address, const size_t size, const nt_memory_permission permissions,
                                       const bool allow_image_section)
    {
        const auto entry = this->find_reserved_region(address);
        if (entry == this->reserved_regions_.end())
        {
            return false;
        }

        if (entry->second.kind == memory_region_kind::host_reserved || entry->second.kind == memory_region_kind::placeholder)
        {
            return false;
        }

        const auto can_commit_section = entry->second.kind == memory_region_kind::pagefile_section_view ||
                                        (allow_image_section && entry->second.kind == memory_region_kind::section_image);
        if (memory_region_policy::is_section_kind(entry->second.kind) && !can_commit_section)
        {
            return false;
        }

        const auto end = address + size;
        const auto region_end = entry->first + entry->second.length;

        if (region_end < end)
        {
            return false;
        }

        auto& committed_regions = entry->second.committed_regions;
        split_regions(committed_regions, {address, end});

        uint64_t last_region_start{};
        const committed_region* last_region{nullptr};

        const auto effective_permission = this->get_effective_permissions(permissions);

        for (auto& sub_region : committed_regions)
        {
            if (sub_region.first >= end)
            {
                break;
            }

            const auto sub_region_end = sub_region.first + sub_region.second.length;
            if (sub_region.first >= address && sub_region_end <= end)
            {
                const auto map_start = last_region ? (last_region_start + last_region->length) : address;
                const auto map_length = sub_region.first - map_start;

                if (map_length > 0)
                {
                    this->map_memory(map_start, static_cast<size_t>(map_length), effective_permission);
                    committed_regions[map_start] = committed_region{
                        .length = static_cast<size_t>(map_length),
                        .permissions = permissions,
                    };
                }

                // Update protection for existing committed region when re-committing
                this->apply_memory_protection(sub_region.first, sub_region.second.length, effective_permission);
                sub_region.second.permissions = permissions;

                last_region_start = sub_region.first;
                last_region = &sub_region.second;
            }
        }

        if (!last_region || (last_region_start + last_region->length) < end)
        {
            const auto map_start = last_region ? (last_region_start + last_region->length) : address;
            const auto map_length = end - map_start;

            this->map_memory(map_start, static_cast<size_t>(map_length), effective_permission);
            committed_regions[map_start] = committed_region{
                .length = static_cast<size_t>(map_length),
                .permissions = permissions,
            };
        }

        merge_regions(committed_regions);

        this->update_layout_version();

        return true;
    }

    bool memory_manager::decommit_memory(const uint64_t address, const size_t size)
    {
        const auto entry = this->find_reserved_region(address);
        if (entry == this->reserved_regions_.end())
        {
            return false;
        }

        if (entry->second.kind == memory_region_kind::mmio)
        {
            throw std::runtime_error("Not allowed to decommit MMIO!");
        }

        const auto end = address + size;
        const auto region_end = entry->first + entry->second.length;

        if (region_end < end)
        {
            throw std::runtime_error("Cross region decommit not supported yet!");
        }

        auto& committed_regions = entry->second.committed_regions;

        split_regions(committed_regions, {address, end});

        for (auto i = committed_regions.begin(); i != committed_regions.end();)
        {
            if (i->first >= end)
            {
                break;
            }

            const auto sub_region_end = i->first + i->second.length;
            if (i->first >= address && sub_region_end <= end)
            {
                this->unmap_memory(i->first, i->second.length);
                i = committed_regions.erase(i);
                continue;
            }

            ++i;
        }

        this->update_layout_version();

        return true;
    }

    void memory_manager::release_host_claims(const uint64_t released_end)
    {
        // Since reserved_regions_ entries are pairwise non-overlapping, the space between the last
        // region starting below released_end and the first starting at or above it holds no
        // reservations. That whole gap is handed back rather than just the released range, so the
        // backend can also drop claim pages straddling the released range's unaligned edges.
        uint64_t gap_start = 0;
        uint64_t gap_end = MAX_ALLOCATION_END_EXCL;

        const auto next = this->reserved_regions_.lower_bound(released_end);
        if (next != this->reserved_regions_.end())
        {
            gap_end = next->first;
        }

        if (next != this->reserved_regions_.begin())
        {
            const auto& prev = *std::prev(next);
            gap_start = prev.first + prev.second.length;
        }

        if (gap_start >= gap_end)
        {
            return;
        }

        this->memory_->release_guest_address_range(gap_start, gap_end - gap_start);
    }

    bool memory_manager::split_placeholder(const uint64_t address, const size_t size)
    {
        const auto entry = this->reserved_regions_.find(address);
        if (entry == this->reserved_regions_.end() || entry->second.kind != memory_region_kind::placeholder || !size ||
            size >= entry->second.length || address != page_align_down(address) || size != page_align_up(size))
        {
            return false;
        }
        reserved_region remaining{.length = entry->second.length - size, .kind = memory_region_kind::placeholder};
        this->reserved_regions_.emplace(address + size, std::move(remaining));
        entry->second.length = size;
        this->update_layout_version();
        return true;
    }

    bool memory_manager::coalesce_placeholders(const uint64_t address, const size_t size)
    {
        if (!size || address > MAX_ALLOCATION_END_EXCL || size > MAX_ALLOCATION_END_EXCL - address)
        {
            return false;
        }
        const auto first = this->reserved_regions_.find(address);
        auto end = first;
        auto next_address = address;
        while (end != this->reserved_regions_.end() && next_address < address + size)
        {
            if (end->first != next_address || end->second.kind != memory_region_kind::placeholder ||
                end->second.length > address + size - next_address)
            {
                return false;
            }
            next_address += end->second.length;
            ++end;
        }
        if (next_address != address + size || first == end || std::next(first) == end)
        {
            return false;
        }
        first->second.length = size;
        this->reserved_regions_.erase(std::next(first), end);
        this->update_layout_version();
        return true;
    }

    bool memory_manager::replace_placeholder(const uint64_t address, const size_t size, const nt_memory_permission permissions,
                                             const bool commit)
    {
        const auto entry = this->reserved_regions_.find(address);
        if (entry == this->reserved_regions_.end() || entry->second.kind != memory_region_kind::placeholder || entry->second.length != size)
        {
            return false;
        }
        entry->second.kind = memory_region_kind::placeholder_backed_allocation;
        if (commit)
        {
            bool committed = false;
            try
            {
                committed = this->commit_memory(address, size, permissions);
            }
            catch (const host_memory_collision&)
            {
                // The backend no longer holds this range - a host allocation reclaimed it after a shared-view
                // alias failed to reserve it back - so the commit collides. Report it as a clean conflict.
                committed = false;
            }

            if (!committed)
            {
                entry->second.kind = memory_region_kind::placeholder;
                return false;
            }
        }
        entry->second.initial_permission = permissions.flattened();
        this->update_layout_version();
        return true;
    }

    bool memory_manager::preserve_placeholder(const uint64_t address, const size_t size)
    {
        const auto entry = this->reserved_regions_.find(address);
        if (entry == this->reserved_regions_.end())
        {
            return false;
        }
        if (entry->second.kind == memory_region_kind::placeholder)
        {
            return this->split_placeholder(address, size);
        }
        if (entry->second.kind != memory_region_kind::placeholder_backed_allocation || (size && size != entry->second.length))
        {
            return false;
        }
        if (!this->decommit_memory(address, entry->second.length))
        {
            return false;
        }
        entry->second.kind = memory_region_kind::placeholder;
        entry->second.initial_permission = memory_permission::none;
        this->update_layout_version();
        return true;
    }

    bool memory_manager::release_memory(const uint64_t address, size_t size)
    {
        if (!size)
        {
            const auto entry = this->reserved_regions_.find(address);
            if (entry == this->reserved_regions_.end())
            {
                return false;
            }

            const auto entry_length = entry->second.length;

            auto& committed_regions = entry->second.committed_regions;
            for (auto i = committed_regions.begin(); i != committed_regions.end();)
            {
                this->unmap_memory(i->first, i->second.length);
                i = committed_regions.erase(i);
            }

            this->reserved_regions_.erase(entry);
            this->release_host_claims(address + entry_length);
            this->update_layout_version();
            return true;
        }

        const auto aligned_start = page_align_down(address);
        const auto aligned_end = page_align_up(address + size);
        size = static_cast<size_t>(aligned_end - aligned_start);

        const auto entry = this->find_reserved_region(aligned_start);
        if (entry == this->reserved_regions_.end())
        {
            return false;
        }

        const auto reserved_start = entry->first;
        const auto reserved_end = entry->first + entry->second.length;

        if (reserved_end < aligned_end)
        {
            throw std::runtime_error("Cross region release not supported yet!");
        }

        reserved_region region = std::move(entry->second);
        this->reserved_regions_.erase(entry);

        auto& committed_regions = region.committed_regions;
        split_regions(committed_regions, {aligned_start, aligned_end});

        for (auto i = committed_regions.begin(); i != committed_regions.end();)
        {
            if (i->first >= aligned_end)
            {
                break;
            }

            const auto sub_region_end = i->first + i->second.length;
            if (i->first >= aligned_start && sub_region_end <= aligned_end)
            {
                this->unmap_memory(i->first, i->second.length);
                i = committed_regions.erase(i);
            }
            else
            {
                ++i;
            }
        }

        committed_region_map left_committed{};
        committed_region_map right_committed{};

        for (const auto& sub_region : committed_regions)
        {
            if (sub_region.first < aligned_start)
            {
                left_committed.emplace(sub_region.first, sub_region.second);
            }
            else if (sub_region.first >= aligned_end)
            {
                right_committed.emplace(sub_region.first, sub_region.second);
            }
        }

        if (reserved_start < aligned_start)
        {
            reserved_region left_region{};
            left_region.length = static_cast<size_t>(aligned_start - reserved_start);
            left_region.initial_permission = region.initial_permission;
            left_region.kind = region.kind;
            left_region.mapped_filename = region.mapped_filename;
            left_region.committed_regions = std::move(left_committed);
            this->reserved_regions_.try_emplace(reserved_start, std::move(left_region));
        }

        if (aligned_end < reserved_end)
        {
            reserved_region right_region{};
            right_region.length = static_cast<size_t>(reserved_end - aligned_end);
            right_region.initial_permission = region.initial_permission;
            right_region.kind = region.kind;
            right_region.mapped_filename = region.mapped_filename;
            right_region.committed_regions = std::move(right_committed);
            this->reserved_regions_.try_emplace(aligned_end, std::move(right_region));
        }

        this->release_host_claims(aligned_end);
        this->update_layout_version();
        return true;
    }

    void memory_manager::unmap_all_memory()
    {
        for (const auto& reserved_region : this->reserved_regions_)
        {
            for (const auto& region : reserved_region.second.committed_regions)
            {
                this->unmap_memory(region.first, region.second.length);
            }
        }

        this->reserved_regions_.clear();
        this->memory_->release_guest_address_range(0, MAX_ALLOCATION_END_EXCL);
    }

    namespace
    {
        // Backstop only: every non-settling iteration of the pick/confirm loop below records at least
        // one more foreign range, so find_free_allocation_base is guaranteed to make progress.
        constexpr size_t max_host_reserved_retries = 8;
    }

    uint64_t memory_manager::allocate_memory(const size_t size, const nt_memory_permission permissions, const bool reserve_only,
                                             const uint64_t start, const memory_region_kind kind)
    {
        return this->allocate_memory(size, permissions, reserve_only, start, kind, MAX_ALLOCATION_END_EXCL - 1);
    }

    uint64_t memory_manager::allocate_memory(const size_t size, const nt_memory_permission permissions, const bool reserve_only,
                                             const uint64_t start, const memory_region_kind kind, const uint64_t highest_address)
    {
        // Backends sharing the address space with the guest (e.g. FEX) allocate their own host memory
        // (JIT code buffers, thread and GCD worker stacks, a framework's lazy vm_allocate) at any point
        // during execution, so a base picked purely from sogen's bookkeeping may already be claimed and
        // the reserve_guest_address_range below would mmap(MAP_FIXED) over it. find_free_host_allocation_base
        // confirms the pick against the host instead of paying for an unconditional full rescan, which
        // costs O(host VM regions) Mach IPC syscalls and grows without bound over a session.
        for (size_t attempt = 0;; ++attempt)
        {
            const uint64_t allocation_base = this->find_free_host_allocation_base(size, start, highest_address);
            if (!allocation_base)
            {
                return 0;
            }

            // Claimed at the host level immediately, even when the guest range is only reserved and not yet
            // backed by map_memory - see reserve_guest_address_range's doc comment. A host mapping can still
            // land between the confirm and this claim; the next pick's confirm then sees it and moves on.
            try
            {
                if (kind == memory_region_kind::placeholder)
                {
                    this->memory_->reserve_guest_placeholder(allocation_base, size);
                }
                else
                {
                    this->memory_->reserve_guest_address_range(allocation_base, size);
                }
            }
            catch (const host_memory_collision&)
            {
                this->release_host_claims(allocation_base + size);
                if (attempt >= max_host_reserved_retries)
                {
                    return 0;
                }
                continue;
            }

            // Not the public allocate_memory(address, ...): its rescan would re-discover the
            // reserve_guest_address_range mmap just made as a foreign host allocation - reserved_regions_
            // does not know about it yet - and mark allocation_base host_reserved, making the call below
            // self-conflict. The confirm inside find_free_host_allocation_base already covers this window.
            if (!this->allocate_memory_raw(allocation_base, size, permissions, reserve_only, kind))
            {
                this->release_host_claims(allocation_base + size);
                return 0;
            }

            return allocation_base;
        }
    }

    uint64_t memory_manager::find_free_host_allocation_base(const size_t size, const uint64_t start)
    {
        return this->find_free_host_allocation_base(size, start, MAX_ALLOCATION_END_EXCL - 1);
    }

    uint64_t memory_manager::find_free_host_allocation_base(const size_t size, const uint64_t start, const uint64_t highest_address)
    {
        // The confirm uses the pure host_window_is_free probe rather than reserve_host_memory_ranges_in,
        // which would record a clamped window slice and stop the rescan below from recording an
        // intruder's full extent.
        //
        // Both rescan forms are needed on collision: the full scan records every visible foreign range
        // at once, so a pick at the low edge of a large occupied region skips the whole region in one
        // step; the windowed record retires exactly the flagged window, covering backends whose full
        // reserved_host_ranges() omits ranges their windowed query still reports occupied - otherwise
        // the same pick would be rejected every iteration while the full rescan recorded nothing new.
        for (size_t attempt = 0;; ++attempt)
        {
            const uint64_t allocation_base =
                this->find_free_allocation_base(size, start, ALLOCATION_GRANULARITY, MIN_ALLOCATION_ADDRESS, highest_address);
            if (!allocation_base)
            {
                return 0;
            }

            if (this->host_window_is_free(allocation_base, size))
            {
                return allocation_base;
            }

            if (attempt >= max_host_reserved_retries)
            {
                return 0;
            }

            this->reserve_host_memory_ranges();
            this->reserve_host_memory_ranges_in(allocation_base, size);
        }
    }

    void memory_manager::register_fixed_guest_range(const uint64_t address, const size_t size)
    {
        this->memory_->register_fixed_guest_range(address, size);
    }

    uint64_t memory_manager::find_free_allocation_base(const size_t size, const uint64_t start) const
    {
        return this->find_free_allocation_base(size, start, ALLOCATION_GRANULARITY, MIN_ALLOCATION_ADDRESS, MAX_ALLOCATION_END_EXCL - 1);
    }

    namespace
    {
        bool is_power_of_two(const uint64_t value)
        {
            return value != 0 && (value & (value - 1)) == 0;
        }

        std::optional<uint64_t> checked_align_up(const uint64_t value, const uint64_t alignment)
        {
            if (!is_power_of_two(alignment) || value > UINT64_MAX - (alignment - 1))
            {
                return std::nullopt;
            }

            return align_up(value, alignment);
        }
    }

    uint64_t memory_manager::find_free_allocation_base(const size_t size, const uint64_t start, uint64_t alignment, uint64_t lowest_address,
                                                       uint64_t highest_address) const
    {
        if (!is_power_of_two(alignment) || alignment < ALLOCATION_GRANULARITY || size == 0)
        {
            return 0;
        }

        lowest_address = std::max<uint64_t>(lowest_address, MIN_ALLOCATION_ADDRESS);
        const auto maximum_address = this->get_maximum_allocation_address();
        highest_address = std::min<uint64_t>(highest_address ? highest_address : maximum_address, maximum_address);
        if (lowest_address > highest_address)
        {
            return 0;
        }

        auto candidate = start ? start : this->default_allocation_address_;
        if (candidate < lowest_address || candidate > highest_address)
        {
            candidate = lowest_address;
        }

        auto aligned_start = checked_align_up(candidate, alignment);
        if (!aligned_start.has_value())
        {
            return 0;
        }

        uint64_t start_address = *aligned_start;

        // Since reserved_regions_ is a sorted map, start at the region immediately
        // before or containing start_address and advance through it only once.
        auto region = this->reserved_regions_.upper_bound(start_address);
        if (region != this->reserved_regions_.begin())
        {
            --region;
        }

        while (start_address <= highest_address)
        {
            const auto end_address = start_address + size;
            if (end_address < start_address || end_address > MAX_ALLOCATION_END_EXCL || end_address - 1 > highest_address)
            {
                return 0;
            }

            while (region != this->reserved_regions_.end())
            {
                const auto region_end = region->first + region->second.length;
                if (region_end < region->first)
                {
                    return 0;
                }

                // This region ends before our candidate, so it can never conflict
                // with this or any later candidate.
                if (region_end <= start_address)
                {
                    ++region;
                    continue;
                }

                // The next reserved region starts after our candidate range, so
                // the entire range [start_address, end_address) is free.
                if (region->first >= end_address)
                {
                    return start_address;
                }

                // Otherwise the candidate overlaps this region. Move the candidate
                // past it and continue scanning from the following region.
                aligned_start = checked_align_up(region_end, alignment);
                if (!aligned_start.has_value())
                {
                    return 0;
                }

                start_address = *aligned_start;
                ++region;
                break;
            }

            // No reserved regions remain, so only the address-range bounds need
            // to be checked for the candidate we may have just advanced to.
            if (region == this->reserved_regions_.end())
            {
                const auto final_end_address = start_address + size;
                if (final_end_address < start_address || final_end_address > MAX_ALLOCATION_END_EXCL ||
                    final_end_address - 1 > highest_address)
                {
                    return 0;
                }

                return start_address;
            }
        }

        return 0;
    }

    uint64_t memory_manager::get_maximum_allocation_address() const
    {
        // Like Windows, keep the last 64 KB below the end of the user address space unallocated.
        const auto backend_end = this->memory_->guest_address_end();
        return std::min(MAX_ALLOCATION_ADDRESS, backend_end - ALLOCATION_GRANULARITY - 1);
    }

    region_info memory_manager::get_region_info(const uint64_t address)
    {
        region_info result{};
        result.start = page_align_down(address);
        result.length = static_cast<size_t>(MAX_ALLOCATION_END_EXCL - result.start);
        result.permissions = nt_memory_permission();
        result.initial_permissions = nt_memory_permission();
        result.allocation_base = {};
        result.allocation_length = result.length;
        result.is_committed = false;
        result.is_reserved = false;

        if (this->reserved_regions_.empty())
        {
            return result;
        }

        auto upper_bound = this->reserved_regions_.upper_bound(address);
        if (upper_bound == this->reserved_regions_.begin())
        {
            result.length = static_cast<size_t>(upper_bound->first - result.start);
            return result;
        }

        const auto entry = --upper_bound;
        const auto reserved_end = entry->first + entry->second.length;

        if (reserved_end <= address)
        {
            auto next = std::next(entry);

            result.start = page_align_down(address);
            result.length = next == this->reserved_regions_.end() ? static_cast<size_t>(MAX_ALLOCATION_END_EXCL - result.start)
                                                                  : static_cast<size_t>(next->first - result.start);

            return result;
        }

        const auto& reserved_region = entry->second;
        const auto& committed_regions = reserved_region.committed_regions;

        result.is_reserved = true;
        result.allocation_base = entry->first;
        result.allocation_length = reserved_region.length;
        result.initial_permissions = reserved_region.initial_permission;
        result.kind = reserved_region.kind;
        result.start = page_align_down(address);
        result.length = static_cast<size_t>(reserved_end - result.start);

        if (committed_regions.empty())
        {
            return result;
        }

        auto committed_bound = committed_regions.upper_bound(address);
        if (committed_bound == committed_regions.begin())
        {
            result.length = static_cast<size_t>(committed_bound->first - result.start);
            return result;
        }

        const auto committed_entry = --committed_bound;
        const auto committed_end = committed_entry->first + committed_entry->second.length;

        if (committed_end <= address)
        {
            auto next_committed = std::next(committed_entry);

            result.length = next_committed == committed_regions.end() ? static_cast<size_t>(reserved_end - result.start)
                                                                      : static_cast<size_t>(next_committed->first - result.start);

            return result;
        }

        result.is_committed = true;
        result.permissions = committed_entry->second.permissions;
        result.length = static_cast<size_t>(committed_end - result.start);

        return result;
    }

    std::optional<std::u16string> memory_manager::get_region_mapped_filename(const uint64_t address) const
    {
        if (this->reserved_regions_.empty())
        {
            return std::nullopt;
        }

        auto upper_bound = this->reserved_regions_.upper_bound(address);
        if (upper_bound == this->reserved_regions_.begin())
        {
            return std::nullopt;
        }

        const auto entry = --upper_bound;
        if (entry->first + entry->second.length <= address || entry->second.mapped_filename.empty())
        {
            return std::nullopt;
        }

        return entry->second.mapped_filename;
    }

    void memory_manager::set_region_mapped_filename(const uint64_t address, std::u16string filename)
    {
        const auto entry = this->find_reserved_region(address);
        if (entry == this->reserved_regions_.end())
        {
            return;
        }

        entry->second.mapped_filename = std::move(filename);
    }

    memory_manager::reserved_region_map::iterator memory_manager::find_reserved_region(const uint64_t address)
    {
        if (this->reserved_regions_.empty())
        {
            return this->reserved_regions_.end();
        }

        auto upper_bound = this->reserved_regions_.upper_bound(address);
        if (upper_bound == this->reserved_regions_.begin())
        {
            return this->reserved_regions_.end();
        }

        const auto entry = --upper_bound;
        if (entry->first + entry->second.length <= address)
        {
            return this->reserved_regions_.end();
        }

        return entry;
    }

    bool memory_manager::overlaps_reserved_region(const uint64_t address, const size_t size, const bool ignore_host_reserved) const
    {
        // reserved_regions_ entries are pairwise non-overlapping - every insertion path checks this
        // function first, and allocate_mmio splits host_reserved coverage around its claim (see
        // carve_host_reserved_hole) - so only the region starting immediately before `address` and
        // those starting within [address, address + size) can intersect. The full scan this replaces
        // mattered: reserve_host_memory_ranges calls this once per host-reported range on every
        // fixed-address module map, so module remap churn cost O(n) per remap as reserved_regions_ grew.
        auto it = this->reserved_regions_.upper_bound(address);

        if (it != this->reserved_regions_.begin())
        {
            const auto& prev = *std::prev(it);
            if (!(ignore_host_reserved && prev.second.kind == memory_region_kind::host_reserved) &&
                regions_with_length_intersect(address, size, prev.first, prev.second.length))
            {
                return true;
            }
        }

        for (; it != this->reserved_regions_.end() && it->first < address + size; ++it)
        {
            if (ignore_host_reserved && it->second.kind == memory_region_kind::host_reserved)
            {
                continue;
            }

            if (regions_with_length_intersect(address, size, it->first, it->second.length))
            {
                return true;
            }
        }

        return false;
    }

    memory_region_kind memory_manager::get_region_kind(const uint64_t address) const
    {
        if (this->reserved_regions_.empty())
        {
            return memory_region_kind::free;
        }

        auto upper_bound = this->reserved_regions_.upper_bound(address);
        if (upper_bound == this->reserved_regions_.begin())
        {
            return memory_region_kind::free;
        }

        const auto entry = --upper_bound;
        if (entry->first + entry->second.length <= address)
        {
            return memory_region_kind::free;
        }

        return entry->second.kind;
    }

    void memory_manager::read_memory(const uint64_t address, void* data, const size_t size) const
    {
        this->memory_->read_memory(address, data, size);
    }

    bool memory_manager::try_read_memory(const uint64_t address, void* data, const size_t size) const
    {
        try
        {
            return this->memory_->try_read_memory(address, data, size);
        }
        catch (...)
        {
            return false;
        }
    }

    void memory_manager::write_memory(const uint64_t address, const void* data, const size_t size)
    {
        this->memory_->write_memory(address, data, size);
    }

    bool memory_manager::try_write_memory(const uint64_t address, const void* data, const size_t size)
    {
        try
        {
            return this->memory_->try_write_memory(address, data, size);
        }
        catch (...)
        {
            return false;
        }
    }

    void memory_manager::map_mmio(const uint64_t address, const size_t size, mmio_read_callback read_cb, mmio_write_callback write_cb)
    {
        this->memory_->map_mmio(address, size, std::move(read_cb), std::move(write_cb));
    }

    void memory_manager::map_memory(const uint64_t address, const size_t size, const memory_permission permissions)
    {
        this->memory_->map_memory(address, size, permissions);
    }

    bool memory_manager::map_host_memory(const uint64_t address, const size_t size, void* host_pointer, const memory_permission permissions)
    {
        return this->memory_->map_host_memory(address, size, host_pointer, permissions);
    }

    bool memory_manager::host_memory_aliasing_is_coherent() const
    {
        return this->memory_->host_memory_aliasing_is_coherent();
    }

    void memory_manager::flush_host_memory_cache(const void* host_pointer, const size_t size)
    {
        this->memory_->flush_host_memory_cache(host_pointer, size);
    }

    bool memory_manager::track_access(const uint64_t address, const size_t size)
    {
        return this->memory_->track_access(address, size);
    }

    void memory_manager::take_written_ranges(const uint64_t address, const size_t size,
                                             const std::function<void(uint64_t written_address, size_t written_size)>& f)
    {
        this->memory_->take_written_ranges(address, size, f);
    }

    void memory_manager::invalidate_cache_on_access(const uint64_t address, const size_t size)
    {
        this->memory_->invalidate_cache_on_access(address, size);
    }

    void memory_manager::unmap_memory(const uint64_t address, const size_t size)
    {
        this->memory_->unmap_memory(address, size);
    }

    void memory_manager::apply_memory_protection(const uint64_t address, const size_t size, const memory_permission permissions)
    {
        this->memory_->apply_memory_protection(address, size, permissions);
    }

} // namespace sogen
