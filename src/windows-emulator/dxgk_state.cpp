#include "std_include.hpp"
#include "dxgk_state.hpp"
#include "windows_emulator.hpp"

#include <limits>
#include <utils/finally.hpp>

namespace sogen
{
    namespace
    {
        constexpr uint32_t default_command_size = 0x1000;
        constexpr uint32_t default_list_count = 512;

        constexpr uint32_t max_command_size_bytes = 64 * 1024 * 1024;
        constexpr uint32_t max_list_entry_count = 64 * 1024;
        constexpr uint64_t default_allocation_size = 0x1000;

        NTSTATUS validate_dxgk_present(const process_context& proc, const dxgk_state::present_request& present,
                                       const dxgk_state::dxgk_allocation* allocation, std::optional<RECT>& source_rect)
        {
            constexpr uint32_t blt = 0x1;
            constexpr uint32_t src_rect_valid = 0x80;
            constexpr uint32_t present_count_valid = 0x1000;
            constexpr uint32_t redirected_blt = 0x10000;

            if (present.source_handle != 0 && !allocation)
            {
                return STATUS_INVALID_HANDLE;
            }

            const auto* win = proc.windows.get(present.window_handle);

            const bool redirected_present =
                (present.flags & d3dkmt_present_redirected_flip) != 0 || (present.flags & (blt | redirected_blt)) == (blt | redirected_blt);
            constexpr uint32_t supported_flags =
                blt | src_rect_valid | present_count_valid | d3dkmt_present_redirected_flip | redirected_blt;
            if (!allocation || allocation->surface.pitch == 0 || !win || !win->host_surface_window || !proc.is_surface_root(*win) ||
                present.destination_handle != 0 || !redirected_present || (present.flags & ~supported_flags) != 0)
            {
                return STATUS_SUCCESS;
            }

            const auto& layout = allocation->surface;

            RECT source{};
            if ((present.flags & src_rect_valid) != 0)
            {
                source = {
                    .left = present.source_left, .top = present.source_top, .right = present.source_right, .bottom = present.source_bottom};
            }
            else
            {
                source = {.left = 0, .top = 0, .right = static_cast<LONG>(layout.width), .bottom = static_cast<LONG>(layout.height)};
            }

            if (source.left < 0 || source.top < 0 || source.right <= source.left || source.bottom <= source.top ||
                static_cast<uint32_t>(source.right) > layout.width || static_cast<uint32_t>(source.bottom) > layout.height)
            {
                return STATUS_INVALID_PARAMETER;
            }

            source_rect = source;
            return STATUS_SUCCESS;
        }

        void release_present_semaphore(process_context& proc, object_reference& reference)
        {
            if (auto* entry = proc.get_object_as<semaphore>(reference))
            {
                const auto [previous_count, released] = entry->release(1);
                if (released)
                {
                    release_semaphore_units(*entry, previous_count);
                }
            }
            proc.release_object(reference);
        }
    }

    uint32_t dxgk_state::create_device()
    {
        const auto handle = this->next_device_handle;
        this->devices.try_emplace(handle);
        this->next_device_handle += 0x40;
        return handle;
    }

    bool dxgk_state::has_device(const uint32_t handle) const
    {
        return this->devices.contains(handle);
    }

    bool dxgk_state::destroy_device(windows_emulator& win_emu, const uint32_t handle)
    {
        const auto device = this->devices.extract(handle);
        if (device.empty())
        {
            return false;
        }

        for (auto it = this->contexts.begin(); it != this->contexts.end();)
        {
            const auto current = it++;
            if (current->second.device == handle)
            {
                auto closing = this->contexts.extract(current);
                this->discard_context(win_emu, closing.mapped());
            }
        }

        for (auto& context : this->contexts | std::views::values)
        {
            context.queue.remove_if([&](const auto& operation) {
                const auto* signal = std::get_if<uint64_t>(&operation.value);
                return signal && !this->gpu_signals.contains(*signal);
            });
        }

        std::erase_if(this->fence_waits, [&](auto& wait) {
            if (wait.device != handle)
            {
                return false;
            }

            this->complete_fence_wait(win_emu, wait);
            return true;
        });

        std::erase_if(this->paging_queues,
                      [&](const auto& queue) { //
                          return this->monitored_fences.find_queued(queue.second)->device == handle;
                      });

        for (const auto fence : device.mapped().paging_fences)
        {
            this->monitored_fences.release(win_emu.memory, fence);
        }

        std::vector<uint32_t> closed_fences;
        this->monitored_fences.close_if(win_emu.memory, [&](const uint32_t fence_handle, const monitored_fence& fence) {
            if (fence.device != handle)
            {
                return false;
            }

            closed_fences.push_back(fence_handle);
            return true;
        });
        for (const auto fence : closed_fences)
        {
            this->complete_fence_waits(win_emu, fence);
        }

        this->allocations.close_if(win_emu.memory, [handle](const uint32_t, const dxgk_allocation& allocation) { //
            return allocation.device == handle;
        });

        return true;
    }

    uint32_t dxgk_state::create_context(memory_manager& memory, const uint32_t device, const bool legacy)
    {
        const auto handle = this->next_context_handle;
        const auto [context_it, inserted] = this->contexts.try_emplace(handle, context{.device = device});
        if (!inserted)
        {
            return 0;
        }

        this->next_context_handle += 0x40;

        if (legacy)
        {
            const auto& buffers =
                this->reserve_submission_buffers(memory, handle, default_command_size, default_list_count, default_list_count);
            if (buffers.command_buffer.address == 0 || buffers.allocation_list.address == 0 || buffers.patch_location_list.address == 0)
            {
                for (const auto address :
                     {buffers.command_buffer.address, buffers.allocation_list.address, buffers.patch_location_list.address})
                {
                    if (address != 0)
                    {
                        memory.release_memory(address, 0);
                    }
                }
                this->contexts.erase(context_it);
                return 0;
            }
        }

        return handle;
    }

    bool dxgk_state::has_context(const uint32_t handle) const
    {
        const auto context = this->contexts.find(handle);
        return context != this->contexts.end() && !context->second.close_notification;
    }

    bool dxgk_state::destroy_context(windows_emulator& win_emu, const uint32_t context_handle, handle& completion)
    {
        completion = {};
        const auto context = this->contexts.find(context_handle);
        if (context == this->contexts.end() || context->second.close_notification)
        {
            return false;
        }

        if (context->second.queue.empty())
        {
            finish_context(win_emu, context->second);
            this->contexts.erase(context);
        }
        else
        {
            auto& events = win_emu.process.events;
            completion = events.store(event{});
            context->second.close_notification = *events.retain(completion);
        }
        return true;
    }

    uint32_t dxgk_state::create_resource()
    {
        return ++this->next_resource_handle;
    }

    bool dxgk_state::has_resource(const uint32_t resource, const std::optional<uint32_t> device) const
    {
        return resource != 0 && this->allocations.any_open([device, resource](const auto& allocation) {
            return allocation.resource_handle == resource && (!device || *device == allocation.device);
        });
    }

    const dxgk_state::submission_buffers* dxgk_state::get_submission_buffers(const uint32_t context_handle) const
    {
        const auto context = this->contexts.find(context_handle);
        return context == this->contexts.end() || context->second.close_notification ? nullptr : &context->second.buffers;
    }

    const dxgk_state::submission_buffers& dxgk_state::reserve_submission_buffers(memory_manager& memory, const uint32_t context_handle,
                                                                                 const uint32_t command_size,
                                                                                 const uint32_t allocation_count,
                                                                                 const uint32_t patch_count)
    {
        auto& buffers = this->contexts.at(context_handle).buffers;
        reserve_buffer(memory, buffers.command_buffer, std::clamp(command_size, default_command_size, max_command_size_bytes));
        reserve_buffer(memory, buffers.allocation_list,
                       std::clamp(allocation_count, default_list_count, max_list_entry_count) * allocation_list_entry_size);
        reserve_buffer(memory, buffers.patch_location_list,
                       std::clamp(patch_count, default_list_count, max_list_entry_count) * patch_location_list_entry_size);
        return buffers;
    }

    uint32_t dxgk_state::queued_submission_count(const uint32_t context_handle) const
    {
        return static_cast<uint32_t>(std::ranges::count_if(this->contexts.at(context_handle).queue, [](const auto& operation) {
            return std::holds_alternative<warp_submission>(operation.value);
        }));
    }

    bool dxgk_state::valid_submission_events(process_context& proc, const submission_events& events)
    {
        return (!events.start.bits || proc.events.get(events.start)) && (!events.completion.bits || proc.events.get(events.completion));
    }

    NTSTATUS dxgk_state::submit(process_context& proc, const std::span<const uint32_t> context_handles,
                                const std::optional<submission_events>& events)
    {
        const std::set<uint32_t> unique_contexts(context_handles.begin(), context_handles.end());
        if (unique_contexts.empty())
        {
            return STATUS_INVALID_PARAMETER;
        }

        if (std::ranges::any_of(unique_contexts, [&](const auto handle) {
                const auto context = this->contexts.find(handle);
                return context == this->contexts.end() || context->second.close_notification;
            }))
        {
            return STATUS_INVALID_HANDLE;
        }

        if (!events)
        {
            return STATUS_SUCCESS;
        }

        if (!valid_submission_events(proc, *events))
        {
            return STATUS_INVALID_HANDLE;
        }

        std::list<queued_operation> operations(unique_contexts.size(), queued_operation{.value = warp_submission{}});
        for (const auto handle : unique_contexts)
        {
            auto& submission = std::get<warp_submission>(operations.front().value);
            submission.start = proc.events.retain(events->start).value_or(object_reference{});
            submission.completion = proc.events.retain(events->completion).value_or(object_reference{});

            auto& queue = this->contexts.at(handle).queue;
            queue.splice(queue.end(), operations, operations.begin());
        }

        return STATUS_SUCCESS;
    }

    NTSTATUS dxgk_state::present(windows_emulator& win_emu, const uint32_t context_handle, const present_request& request,
                                 const handle composition_surface)
    {
        auto& proc = win_emu.process;
        const auto context = this->contexts.find(context_handle);
        if (context == this->contexts.end() ? !this->has_device(context_handle) : static_cast<bool>(context->second.close_notification))
        {
            return STATUS_INVALID_HANDLE;
        }

        const auto* allocation = this->allocations.find_open(request.source_handle);

        std::optional<RECT> source;
        const auto status = validate_dxgk_present(proc, request, allocation, source);
        if (status != STATUS_SUCCESS)
        {
            return status;
        }

        pending_present present{.request = request};
        if (const auto* surface = proc.composition_surfaces.get(composition_surface);
            surface && allocation && surface->binding.window == request.window_handle &&
            std::ranges::find(surface->binding.objects, allocation->resource_handle) != surface->binding.objects.end())
        {
            present.present_limit_semaphore = proc.retain_object(surface->binding.present_limit_semaphore).value_or(object_reference{});
        }

        if (!source || context == this->contexts.end() || context->second.queue.empty())
        {
            return execute_present(win_emu, present, allocation, source);
        }

        context->second.queue.push_back({.value = present});
        this->allocations.retain(request.source_handle);
        return STATUS_SUCCESS;
    }

    NTSTATUS dxgk_state::signal_from_gpu(windows_emulator& win_emu, const std::span<const uint32_t> context_handles,
                                         std::vector<fence_point> points, const handle notification, const bool at_submission,
                                         const bool allow_rewind)
    {
        const std::set<uint32_t> unique_contexts(context_handles.begin(), context_handles.end());
        if (unique_contexts.empty())
        {
            return STATUS_INVALID_PARAMETER;
        }

        if (std::ranges::any_of(unique_contexts, [&](const auto handle) {
                const auto context = this->contexts.find(handle);
                return context == this->contexts.end() || context->second.close_notification;
            }))
        {
            return STATUS_INVALID_HANDLE;
        }

        auto& proc = win_emu.process;

        if (notification.bits)
        {
            if (!proc.events.get(notification))
            {
                return STATUS_INVALID_HANDLE;
            }
        }
        else if (!this->valid_fence_points(points))
        {
            return STATUS_INVALID_PARAMETER;
        }

        gpu_signal signal{
            .fences = std::move(points),
            .remaining_contexts = static_cast<uint32_t>(unique_contexts.size()),
            .at_submission = at_submission,
            .allow_rewind = allow_rewind,
        };

        const auto signal_id = this->next_signal_id++;

        auto& pending = this->gpu_signals.emplace(signal_id, std::move(signal)).first->second;
        pending.notification = proc.events.retain(notification).value_or(object_reference{});

        this->retain_fences(pending.fences);

        std::list<queued_operation> operations(unique_contexts.size(), queued_operation{.value = signal_id});
        for (const auto handle : unique_contexts)
        {
            auto& queue = this->contexts.at(handle).queue;
            queue.splice(queue.end(), operations, operations.begin());
        }

        return STATUS_SUCCESS;
    }

    NTSTATUS dxgk_state::signal_from_cpu(windows_emulator& win_emu, const std::vector<fence_point>& points, const bool allow_rewind)
    {
        if (!this->valid_fence_points(points))
        {
            return STATUS_INVALID_PARAMETER;
        }

        if (!allow_rewind && std::ranges::any_of(points, [&](const auto& point) {
                const auto address = this->fence_address(point.handle, false);
                return point.value < win_emu.memory.read_memory<uint64_t>(address);
            }))
        {
            return STATUS_INVALID_PARAMETER;
        }

        this->signal_fences(win_emu, points, true, false);
        return STATUS_SUCCESS;
    }

    NTSTATUS dxgk_state::wait_from_cpu(windows_emulator& win_emu, const uint32_t device, std::vector<fence_point> points,
                                       const bool wait_any, handle notification, handle& internal_event)
    {
        internal_event = {};
        if (!this->valid_fence_points(points))
        {
            return STATUS_INVALID_PARAMETER;
        }

        auto& proc = win_emu.process;
        auto* entry = proc.events.get(notification);
        if (notification.bits && !entry)
        {
            return STATUS_INVALID_HANDLE;
        }

        fence_wait wait{.device = device, .fences = std::move(points), .wait_any = wait_any};
        if (this->wait_satisfied(win_emu.memory, wait, false))
        {
            if (entry)
            {
                win_emu.signal_event(*entry);
            }
            return STATUS_SUCCESS;
        }

        if (!entry)
        {
            internal_event = proc.events.store(event{});
            notification = internal_event;
        }

        this->fence_waits.push_back(std::move(wait));

        auto& pending = this->fence_waits.back();
        pending.notification = *proc.events.retain(notification);

        this->retain_fences(pending.fences);

        return STATUS_SUCCESS;
    }

    void dxgk_state::advance(windows_emulator& win_emu)
    {
        bool advanced{};

        do
        {
            advanced = false;

            for (auto it = this->contexts.begin(); it != this->contexts.end();)
            {
                auto& context = it->second;
                advanced |= this->advance_context(win_emu, context);

                if (context.close_notification && context.queue.empty())
                {
                    finish_context(win_emu, context);
                    it = this->contexts.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        } while (advanced);
    }

    void dxgk_state::notify_event_signal(process_context& proc, event& entry)
    {
        if (entry.shared)
        {
            return;
        }

        for (auto& context : this->contexts | std::views::values)
        {
            if (context.queue.empty())
            {
                continue;
            }

            auto* submission = std::get_if<warp_submission>(&context.queue.front().value);
            if (submission && submission->state != warp_submission::phase::completed && !submission->start &&
                proc.get_object_as<event>(submission->completion) == &entry && entry.try_acquire())
            {
                submission->state = warp_submission::phase::completed;
            }
        }
    }

    dxgk_state::paging_queue dxgk_state::create_paging_queue(memory_manager& memory, const uint32_t device)
    {
        const auto handle = this->next_paging_queue_handle;
        auto& fence = this->paging_queues.try_emplace(handle).first->second;
        auto& paging_fences = this->devices.at(device).paging_fences;
        auto& backing = paging_fences.emplace_back();

        uint64_t cpu_address{};
        uint64_t gpu_address{};
        fence = this->create_monitored_fence(memory, device, 0, cpu_address, gpu_address);
        if (fence == 0)
        {
            this->paging_queues.erase(handle);
            paging_fences.pop_back();
            return {};
        }

        // The CPU mapping can still be read after the queue and its sync handle have been destroyed.
        this->monitored_fences.retain(fence);

        backing = fence;

        this->next_paging_queue_handle += 0x40;

        return {.handle = handle, .fence = fence, .fence_address = cpu_address};
    }

    bool dxgk_state::destroy_paging_queue(windows_emulator& win_emu, const uint32_t handle)
    {
        const auto queue = this->paging_queues.find(handle);
        if (queue == this->paging_queues.end())
        {
            return false;
        }

        this->destroy_monitored_fence(win_emu, queue->second);
        this->paging_queues.erase(queue);
        return true;
    }

    NTSTATUS dxgk_state::can_make_resident(const uint32_t queue, const std::span<const uint32_t> handles) const
    {
        const auto paging = this->paging_queues.find(queue);
        if (paging == this->paging_queues.end())
        {
            return STATUS_INVALID_HANDLE;
        }

        const auto device = this->monitored_fences.find_queued(paging->second)->device;
        const auto valid = std::ranges::all_of(handles, [&](const uint32_t handle) {
            const auto* allocation = this->allocations.find_open(handle);
            return allocation && allocation->device == device;
        });

        return valid ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
    }

    bool dxgk_state::can_share(const uint32_t handle) const
    {
        return this->monitored_fences.find_open(handle) || this->allocations.find_open(handle) || this->has_resource(handle);
    }

    uint32_t dxgk_state::create_monitored_fence(memory_manager& memory, const uint32_t device, const uint64_t initial_value,
                                                uint64_t& cpu_address, uint64_t& gpu_address)
    {
        monitored_fence fence{.device = device};
        reserve_buffer(memory, fence.value, sizeof(initial_value));
        if (fence.value.address == 0)
        {
            return 0;
        }

        memory.write_memory(fence.value.address, &initial_value, sizeof(initial_value));

        fence.gpu_address = this->next_monitored_fence_gpu_address;
        this->next_monitored_fence_gpu_address += 0x1000;

        const auto handle = this->next_monitored_fence_handle;
        this->next_monitored_fence_handle += 0x40;

        this->monitored_fences.insert(handle, fence);

        cpu_address = fence.value.address;
        gpu_address = fence.gpu_address;

        return handle;
    }

    bool dxgk_state::destroy_monitored_fence(windows_emulator& win_emu, const uint32_t fence_handle)
    {
        if (!this->monitored_fences.close(win_emu.memory, fence_handle))
        {
            return false;
        }

        this->complete_fence_waits(win_emu, fence_handle);
        return true;
    }

    uint32_t dxgk_state::create_allocation(memory_manager& memory, const uint32_t device, const uint32_t resource_handle,
                                           uint64_t backing_size, const surface_layout surface)
    {
        if (backing_size == 0)
        {
            backing_size = default_allocation_size;
        }

        const auto aligned_size = static_cast<uint64_t>(page_align_up(backing_size));
        const auto backing_memory = memory.allocate_memory(static_cast<size_t>(aligned_size), memory_permission::read_write);
        if (backing_memory == 0)
        {
            return 0;
        }

        auto cleanup = utils::finally([&] { memory.release_memory(backing_memory, 0); });
        const std::array<uint8_t, 0x1000> zeros{};
        for (uint64_t offset = 0; offset < aligned_size; offset += zeros.size())
        {
            const auto count = static_cast<size_t>(std::min(aligned_size - offset, static_cast<uint64_t>(zeros.size())));
            memory.write_memory(backing_memory + offset, zeros.data(), count);
        }

        const uint32_t handle = ++this->next_allocation_handle;

        const auto resource = dxgk_allocation{
            .device = device,
            .resource_handle = resource_handle,
            .backing_memory = backing_memory,
            .backing_size = aligned_size,
            .surface = surface,
        };
        this->allocations.insert(handle, resource);

        cleanup.cancel();
        return handle;
    }

    void dxgk_state::dxgk_allocation::release_backing(memory_manager& memory) const
    {
        if (this->backing_memory != 0)
        {
            memory.release_memory(this->backing_memory, 0);
        }
    }

    const dxgk_state::dxgk_allocation* dxgk_state::get_allocation(const uint32_t handle) const
    {
        return this->allocations.find_open(handle);
    }

    bool dxgk_state::destroy_allocation(memory_manager& memory, const uint32_t handle)
    {
        return this->allocations.close(memory, handle);
    }

    size_t dxgk_state::destroy_resource_allocations(memory_manager& memory, const uint32_t resource_handle)
    {
        return this->allocations.close_if(memory, [resource_handle](const uint32_t, const dxgk_allocation& allocation) {
            return allocation.resource_handle == resource_handle;
        });
    }

    void dxgk_state::serialize(utils::buffer_serializer& buffer) const
    {
        buffer.write(this->next_resource_handle);
        buffer.write(this->next_allocation_handle);
        buffer.write(this->next_monitored_fence_handle);
        buffer.write(this->next_monitored_fence_gpu_address);
        buffer.write(this->next_context_handle);
        buffer.write(this->next_device_handle);
        buffer.write(this->next_paging_queue_handle);
        buffer.write_map(this->devices);
        buffer.write(this->next_signal_id);
        buffer.write(this->properties_set);
        buffer.write(this->allocations);
        buffer.write(this->monitored_fences);
        buffer.write_map(this->contexts);
        buffer.write_map(this->gpu_signals);
        buffer.write_vector(this->fence_waits);
        buffer.write_map(this->paging_queues);
    }

    void dxgk_state::deserialize(utils::buffer_deserializer& buffer)
    {
        buffer.read(this->next_resource_handle);
        buffer.read(this->next_allocation_handle);
        buffer.read(this->next_monitored_fence_handle);
        buffer.read(this->next_monitored_fence_gpu_address);
        buffer.read(this->next_context_handle);
        buffer.read(this->next_device_handle);
        buffer.read(this->next_paging_queue_handle);
        buffer.read_map(this->devices);
        buffer.read(this->next_signal_id);
        buffer.read(this->properties_set);
        buffer.read(this->allocations);
        buffer.read(this->monitored_fences);
        buffer.read_map(this->contexts);
        buffer.read_map(this->gpu_signals);
        buffer.read_vector(this->fence_waits);
        buffer.read_map(this->paging_queues);
    }

    void dxgk_state::monitored_fence::release_backing(memory_manager& memory) const
    {
        if (this->value.address != 0)
        {
            memory.release_memory(this->value.address, 0);
        }
    }

    void dxgk_state::pending_present::serialize(utils::buffer_serializer& buffer) const
    {
        buffer.write(this->request);
        buffer.write(this->present_limit_semaphore);
    }

    void dxgk_state::pending_present::deserialize(utils::buffer_deserializer& buffer)
    {
        buffer.read(this->request);
        buffer.read(this->present_limit_semaphore);
    }

    void dxgk_state::queued_operation::serialize(utils::buffer_serializer& buffer) const
    {
        buffer.write(static_cast<uint8_t>(this->value.index()));
        std::visit([&](const auto& operation) { buffer.write(operation); }, this->value);
    }

    void dxgk_state::queued_operation::deserialize(utils::buffer_deserializer& buffer)
    {
        switch (buffer.read<uint8_t>())
        {
        case 0:
            buffer.read(this->value.emplace<warp_submission>());
            break;
        case 1:
            buffer.read(this->value.emplace<pending_present>());
            break;
        case 2:
            buffer.read(this->value.emplace<uint64_t>());
            break;
        default:
            throw std::runtime_error("Invalid queued DXGK operation");
        }
    }

    uint64_t dxgk_state::fence_address(const uint32_t fence_handle, const bool retained) const
    {
        const auto* fence = retained ? this->monitored_fences.find_queued(fence_handle) : this->monitored_fences.find_open(fence_handle);
        return fence ? fence->value.address : 0;
    }

    bool dxgk_state::valid_fence_points(const std::vector<fence_point>& points) const
    {
        return !points.empty() &&
               std::ranges::all_of(points, [&](const auto& point) { return this->fence_address(point.handle, false) != 0; });
    }

    void dxgk_state::retain_fences(const std::vector<fence_point>& points)
    {
        for (const auto& point : points)
        {
            this->monitored_fences.retain(point.handle);
        }
    }

    void dxgk_state::release_fences(memory_manager& memory, const std::vector<fence_point>& points)
    {
        for (const auto& point : points)
        {
            this->monitored_fences.release(memory, point.handle);
        }
    }

    bool dxgk_state::wait_satisfied(const memory_manager& memory, const fence_wait& wait, const bool retained) const
    {
        const auto reached = [&](const fence_point& point) {
            const auto address = this->fence_address(point.handle, retained);
            uint64_t completed{};
            return address != 0 && memory.try_read_memory(address, &completed, sizeof(completed)) && completed >= point.value;
        };
        return wait.wait_any ? std::ranges::any_of(wait.fences, reached) : std::ranges::all_of(wait.fences, reached);
    }

    void dxgk_state::complete_fence_waits(windows_emulator& win_emu, const uint32_t closed_fence)
    {
        std::erase_if(this->fence_waits, [&](auto& wait) {
            size_t removed = 0;

            if (closed_fence != 0)
            {
                removed = std::erase_if(wait.fences, [&](const auto& point) {
                    if (point.handle != closed_fence)
                    {
                        return false;
                    }
                    this->monitored_fences.release(win_emu.memory, point.handle);
                    return true;
                });
            }

            if (!(wait.wait_any && removed != 0) && !this->wait_satisfied(win_emu.memory, wait, true))
            {
                return false;
            }

            this->complete_fence_wait(win_emu, wait);
            return true;
        });
    }

    void dxgk_state::complete_fence_wait(windows_emulator& win_emu, fence_wait& wait)
    {
        auto& proc = win_emu.process;

        if (auto* entry = proc.get_object_as<event>(wait.notification))
        {
            win_emu.signal_event(*entry);
        }

        proc.release_object(wait.notification);
        this->release_fences(win_emu.memory, wait.fences);
    }

    void dxgk_state::signal_fences(windows_emulator& win_emu, const std::vector<fence_point>& points, const bool allow_rewind,
                                   const bool retained)
    {
        for (const auto& point : points)
        {
            const auto address = this->fence_address(point.handle, retained);
            if (address == 0)
            {
                continue;
            }

            uint64_t current{};
            if (allow_rewind || !win_emu.memory.try_read_memory(address, &current, sizeof(current)) || point.value >= current)
            {
                win_emu.memory.write_memory(address, &point.value, sizeof(point.value));
            }
        }

        this->complete_fence_waits(win_emu);
    }

    void dxgk_state::release_signal(windows_emulator& win_emu, gpu_signal& signal)
    {
        win_emu.process.release_object(signal.notification);
        this->release_fences(win_emu.memory, signal.fences);
    }

    void dxgk_state::finish_signal(windows_emulator& win_emu, gpu_signal& signal)
    {
        if (auto* entry = win_emu.process.get_object_as<event>(signal.notification))
        {
            win_emu.signal_event(*entry);
        }

        if (!signal.fences.empty())
        {
            this->signal_fences(win_emu, signal.fences, signal.allow_rewind, true);
        }
    }

    void dxgk_state::reach_signal(windows_emulator& win_emu, const uint64_t signal_id)
    {
        const auto signal = this->gpu_signals.find(signal_id);
        if (signal != this->gpu_signals.end() && --signal->second.remaining_contexts == 0)
        {
            this->finish_signal(win_emu, signal->second);
            this->release_signal(win_emu, signal->second);
            this->gpu_signals.erase(signal);
        }
    }

    void dxgk_state::retire_present(windows_emulator& win_emu, pending_present& present)
    {
        const auto& request = present.request;
        const auto* allocation = this->allocations.find_queued(request.source_handle);

        std::optional<RECT> source;
        auto status = validate_dxgk_present(win_emu.process, request, allocation, source);
        const auto execution_status = execute_present(win_emu, present, allocation, source);
        this->allocations.release(win_emu.memory, request.source_handle);

        if (status == STATUS_SUCCESS)
        {
            status = execution_status;
        }

        if (status != STATUS_SUCCESS)
        {
            win_emu.log.warn("NtGdiDdDDIPresent: Deferred surface update failed with status 0x%08X", status);
        }
    }

    NTSTATUS dxgk_state::execute_present(windows_emulator& win_emu, pending_present& present, const dxgk_allocation* allocation,
                                         const std::optional<RECT>& source)
    {
        const auto cleanup = utils::finally([&] { release_present_semaphore(win_emu.process, present.present_limit_semaphore); });
        if (!source)
        {
            return STATUS_SUCCESS;
        }

        auto& proc = win_emu.process;
        const auto* win = proc.windows.get(present.request.window_handle);
        const auto& layout = allocation->surface;

        gdi_bitmap_surface frame{};
        frame.width = static_cast<uint32_t>(source->right - source->left);
        frame.height = static_cast<uint32_t>(source->bottom - source->top);

        const auto row_bytes = static_cast<size_t>(frame.width) * sizeof(uint32_t);
        if (row_bytes > static_cast<size_t>(std::numeric_limits<int>::max()))
        {
            return STATUS_INVALID_PARAMETER;
        }

        frame.pixels.resize(static_cast<size_t>(frame.width) * frame.height);
        for (uint32_t y = 0; y < frame.height; ++y)
        {
            const auto offset =
                (static_cast<uint64_t>(source->top) + y) * layout.pitch + static_cast<uint64_t>(source->left) * sizeof(uint32_t);
            if (!win_emu.memory.try_read_memory(allocation->backing_memory + offset,
                                                frame.pixels.data() + static_cast<size_t>(y) * frame.width, row_bytes))
            {
                return STATUS_ACCESS_VIOLATION;
            }
        }

        auto& surface = proc.gdi_window_surfaces[static_cast<uint32_t>(win->handle)];
        surface = std::move(frame);

        std::function<void()> completion;
        if (present.present_limit_semaphore)
        {
            completion = win_emu.defer_guest_completion([reference = present.present_limit_semaphore](process_context& process) mutable {
                release_present_semaphore(process, reference);
            });
            present.present_limit_semaphore = {};
        }

        win_emu.ui().present_surface(win->handle, ui_present_request{
                                                      .surface = make_window_surface_desc(surface, win),
                                                      .vsync = present.request.vsync,
                                                      .completion = std::move(completion),
                                                  });

        return STATUS_SUCCESS;
    }

    bool dxgk_state::advance_context(windows_emulator& win_emu, context& context)
    {
        auto& proc = win_emu.process;
        auto& queue = context.queue;

        bool advanced = false;
        while (!queue.empty())
        {
            auto& operation = queue.front().value;
            if (auto* submission = std::get_if<warp_submission>(&operation))
            {
                auto* completion = proc.get_object_as<event>(submission->completion);
                if (submission->state == warp_submission::phase::queued)
                {
                    submission->state = warp_submission::phase::waiting;

                    auto start_reference = std::exchange(submission->start, {});
                    if (auto* start = proc.get_object_as<event>(start_reference))
                    {
                        win_emu.signal_event(*start);
                    }

                    proc.release_object(start_reference);
                    advanced = true;
                }

                if (completion && submission->state != warp_submission::phase::completed && !completion->try_acquire())
                {
                    const auto next = std::next(queue.begin());
                    const auto* signal_id = next == queue.end() ? nullptr : std::get_if<uint64_t>(&next->value);
                    if (!signal_id || !this->gpu_signals.at(*signal_id).at_submission)
                    {
                        break;
                    }

                    this->reach_signal(win_emu, *signal_id);
                    queue.erase(next);
                    advanced = true;
                    continue;
                }
                proc.release_object(submission->completion);
            }
            else if (auto* present = std::get_if<pending_present>(&operation))
            {
                this->retire_present(win_emu, *present);
            }
            else
            {
                this->reach_signal(win_emu, std::get<uint64_t>(operation));
            }

            queue.pop_front();
            advanced = true;
        }

        return advanced;
    }

    void dxgk_state::discard_context(windows_emulator& win_emu, context& context)
    {
        auto& proc = win_emu.process;
        for (auto& operation : context.queue)
        {
            if (auto* submission = std::get_if<warp_submission>(&operation.value))
            {
                if (auto* start = proc.get_object_as<event>(submission->start))
                {
                    win_emu.signal_event(*start);
                }
                proc.release_object(submission->start);
                proc.release_object(submission->completion);
            }
            else if (auto* present = std::get_if<pending_present>(&operation.value))
            {
                this->allocations.release(win_emu.memory, present->request.source_handle);
                release_present_semaphore(proc, present->present_limit_semaphore);
            }
            else if (auto signal = this->gpu_signals.extract(std::get<uint64_t>(operation.value)); !signal.empty())
            {
                this->release_signal(win_emu, signal.mapped());
            }
        }

        finish_context(win_emu, context);
    }

    void dxgk_state::finish_context(windows_emulator& win_emu, context& context)
    {
        auto& proc = win_emu.process;
        const auto& buffers = context.buffers;

        for (const auto address : {buffers.command_buffer.address, buffers.allocation_list.address, buffers.patch_location_list.address})
        {
            if (address != 0)
            {
                win_emu.memory.release_memory(address, 0);
            }
        }

        if (auto* entry = proc.get_object_as<event>(context.close_notification))
        {
            win_emu.signal_event(*entry);
        }
        proc.release_object(context.close_notification);
    }

    void dxgk_state::reserve_buffer(memory_manager& memory, dxgk_buffer& buffer, const uint32_t size)
    {
        if (buffer.address != 0 && buffer.size >= size)
        {
            return;
        }

        const auto aligned_size = static_cast<uint32_t>(page_align_up(size));
        const auto address = memory.allocate_memory(aligned_size, memory_permission::read_write);
        if (address == 0)
        {
            return;
        }

        if (buffer.address != 0)
        {
            memory.release_memory(buffer.address, 0);
        }
        buffer = {.address = address, .size = aligned_size};
    }
}
