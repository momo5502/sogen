#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>

#include <utils/serialization.hpp>

namespace sogen
{

    class memory_manager;

    template <typename T>
    class resource_table
    {
        struct entry
        {
            T resource{};
            bool open{true};
            std::uint64_t queued_references{};

            void serialize(utils::buffer_serializer& buffer) const
            {
                buffer.write(this->resource);
                buffer.write(this->open);
                buffer.write(this->queued_references);
            }

            void deserialize(utils::buffer_deserializer& buffer)
            {
                buffer.read(this->resource);
                buffer.read(this->open);
                buffer.read(this->queued_references);
            }
        };

        std::map<std::uint32_t, entry> entries_{};

        void remove_if_unused(memory_manager& memory, const std::map<std::uint32_t, entry>::iterator it)
        {
            if (!it->second.open && it->second.queued_references == 0)
            {
                it->second.resource.release_backing(memory);
                this->entries_.erase(it);
            }
        }

      public:
        void insert(const std::uint32_t handle, const T& resource)
        {
            this->entries_.emplace(handle, entry{.resource = resource});
        }

        const T* find_open(const std::uint32_t handle) const
        {
            const auto it = this->entries_.find(handle);
            return it != this->entries_.end() && it->second.open ? &it->second.resource : nullptr;
        }

        template <typename Predicate>
        bool any_open(Predicate predicate) const
        {
            return std::ranges::any_of(this->entries_,
                                       [&](const auto& entry) { return entry.second.open && predicate(entry.second.resource); });
        }

        template <typename Visitor>
        void for_each_open(Visitor&& visit) const
        {
            for (const auto& [handle, entry] : this->entries_)
            {
                if (entry.open)
                {
                    visit(handle, entry.resource);
                }
            }
        }

        const T* find_queued(const std::uint32_t handle) const
        {
            const auto it = this->entries_.find(handle);
            return it != this->entries_.end() && it->second.queued_references != 0 ? &it->second.resource : nullptr;
        }

        void retain(const std::uint32_t handle)
        {
            ++this->entries_.at(handle).queued_references;
        }

        void release(memory_manager& memory, const std::uint32_t handle)
        {
            const auto it = this->entries_.find(handle);
            --it->second.queued_references;
            this->remove_if_unused(memory, it);
        }

        template <typename Predicate>
        std::size_t close_if(memory_manager& memory, Predicate predicate)
        {
            std::size_t count = 0;
            for (auto it = this->entries_.begin(); it != this->entries_.end();)
            {
                const auto current = it++;
                if (current->second.open && predicate(current->first, current->second.resource))
                {
                    current->second.open = false;
                    this->remove_if_unused(memory, current);
                    ++count;
                }
            }
            return count;
        }

        bool close(memory_manager& memory, const std::uint32_t handle)
        {
            const auto it = this->entries_.find(handle);
            if (it == this->entries_.end() || !it->second.open)
            {
                return false;
            }

            it->second.open = false;
            this->remove_if_unused(memory, it);
            return true;
        }

        void serialize(utils::buffer_serializer& buffer) const
        {
            buffer.write_map(this->entries_);
        }

        void deserialize(utils::buffer_deserializer& buffer)
        {
            buffer.read_map(this->entries_);
        }
    };

}
