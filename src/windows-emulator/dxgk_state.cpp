#include "std_include.hpp"
#include "dxgk_state.hpp"
#include "gdi_clip.hpp"
#include "windows_emulator.hpp"

#include <algorithm>
#include <cstring>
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
        constexpr uint32_t dst_rect_valid = 0x40;
        constexpr uint32_t src_rect_valid = 0x80;

        NTSTATUS validate_dxgk_present(const process_context& proc, const dxgk_state::present_request& present,
                                       const dxgk_state::dxgk_allocation* allocation, std::optional<RECT>& source_rect)
        {
            constexpr uint32_t blt = 0x1;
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
                blt | dst_rect_valid | src_rect_valid | present_count_valid | d3dkmt_present_redirected_flip | redirected_blt;
            if (!allocation || allocation->surface.pitch == 0 || !win || !win->host_surface_window || present.destination_handle != 0 ||
                !redirected_present || (present.flags & ~supported_flags) != 0)
            {
                return STATUS_SUCCESS;
            }

            const auto& layout = allocation->surface;

            if ((present.flags & dst_rect_valid) != 0 &&
                (present.destination_right <= present.destination_left || present.destination_bottom <= present.destination_top))
            {
                return STATUS_INVALID_PARAMETER;
            }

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

            if (source.right <= source.left || source.bottom <= source.top)
            {
                return STATUS_INVALID_PARAMETER;
            }

            source_rect = source;
            return STATUS_SUCCESS;
        }

        struct present_axis
        {
            static constexpr int64_t unit = 1 << 16;
            int64_t source_start;
            int64_t source_size;
            int64_t destination_start;
            int64_t destination_size;

            static bool clip_interval(int64_t& start, int64_t& size, const int64_t limit, int64_t& other_start, int64_t& other_size)
            {
                const auto before = std::max<int64_t>(0, -start);
                const auto after = std::max<int64_t>(0, start + size - limit);
                if (before + after >= size)
                {
                    return false;
                }

                const auto head = (other_size * before + size - 1) / size;
                const auto tail = other_size * after / size;
                other_start += head;
                other_size -= head + tail;
                if (other_size == 0)
                {
                    other_size = 1;
                    if (before >= after || tail == 0)
                    {
                        --other_start;
                    }
                }

                start += before;
                size -= before + after;
                return true;
            }

            // DXGPRESENT::ClipRects uses 16.16 scale factors when both rectangles are supplied.
            bool clip(const int64_t source_limit, const int64_t destination_limit, const uint32_t flags)
            {
                if (!(flags & dst_rect_valid))
                {
                    return clip_interval(source_start, source_size, source_limit, destination_start, destination_size);
                }

                if (!(flags & src_rect_valid))
                {
                    return clip_interval(destination_start, destination_size, destination_limit, source_start, source_size);
                }

                const auto first = std::max<int64_t>(0, source_start);
                const auto last = std::min(source_limit, source_start + source_size);
                if (first >= last || destination_start >= destination_limit || destination_start + destination_size <= 0)
                {
                    return false;
                }

                const auto scale = destination_size * unit / source_size;
                if (!scale)
                {
                    return false;
                }

                const auto low = destination_start * unit + (first - source_start) * scale;
                const auto high = (destination_start + destination_size) * unit - (source_start + source_size - last) * scale;
                const auto begin = std::max<int64_t>(0, (low + unit - 1) >> 16);
                const auto end = std::min(destination_limit, high >> 16);
                if (begin >= end)
                {
                    return false;
                }

                const auto src_begin = first + (begin * unit - low + scale - 1) / scale;
                const auto src_end = last - (high - end * unit) / scale;
                source_start = src_begin;
                source_size = src_end - src_begin;
                destination_start = begin;
                destination_size = end - begin;
                return source_size > 0;
            }

            std::pair<int64_t, int64_t> map_dirty(const int64_t start, const int64_t end) const
            {
                const auto first = std::max(start, source_start);
                const auto last = std::min(end, source_start + source_size);
                if (first >= last)
                {
                    return {};
                }

                const auto scale = destination_size * unit / source_size;
                auto left = ((first - source_start) * scale + unit / 2) / unit;
                auto right = ((last - source_start) * scale + unit / 2) / unit;
                if (left == right)
                {
                    if (right == destination_size)
                    {
                        --left;
                    }
                    else
                    {
                        ++right;
                    }
                }

                return {destination_start + left, destination_start + right};
            }

            size_t sample(const int64_t position) const
            {
                return static_cast<size_t>((position - destination_start) * source_size / destination_size);
            }
        };

        bool empty_rect(const RECT& rect)
        {
            return rect.left >= rect.right || rect.top >= rect.bottom;
        }

        RECT map_present_rect(const RECT& rect, const present_axis& horizontal, const present_axis& vertical)
        {
            const auto [left, right] = horizontal.map_dirty(rect.left, rect.right);
            const auto [top, bottom] = vertical.map_dirty(rect.top, rect.bottom);
            return {.left = static_cast<LONG>(left),
                    .top = static_cast<LONG>(top),
                    .right = static_cast<LONG>(right),
                    .bottom = static_cast<LONG>(bottom)};
        }

        RECT translate_and_clip_rect(const RECT& rect, const POINT origin, const uint32_t width, const uint32_t height)
        {
            const auto edge = [](const LONG position, const LONG offset, const uint32_t limit) {
                return static_cast<LONG>(std::clamp<int64_t>(static_cast<int64_t>(position) + offset, 0, limit));
            };
            return {.left = edge(rect.left, origin.x, width),
                    .top = edge(rect.top, origin.y, height),
                    .right = edge(rect.right, origin.x, width),
                    .bottom = edge(rect.bottom, origin.y, height)};
        }

        void blit_scaled_surface(gdi_bitmap_surface& surface, const std::span<const uint32_t> pixels, const present_axis& horizontal,
                                 const present_axis& vertical, const RECT& mapped)
        {
            const auto destination = translate_and_clip_rect(mapped, POINT{}, surface.width, surface.height);
            if (empty_rect(destination))
            {
                return;
            }

            for (auto y = destination.top; y < destination.bottom; ++y)
            {
                const auto* src = pixels.data() + vertical.sample(y) * static_cast<size_t>(horizontal.source_size);
                auto* dst = surface.pixels.data() + static_cast<size_t>(y) * surface.width;
                if (horizontal.source_size == horizontal.destination_size)
                {
                    std::copy_n(src + horizontal.sample(destination.left), destination.right - destination.left, dst + destination.left);
                    continue;
                }

                for (auto x = destination.left; x < destination.right; ++x)
                {
                    dst[x] = src[horizontal.sample(x)];
                }
            }
        }

        void release_present_semaphore(windows_emulator& win_emu, object_reference& reference)
        {
            auto& proc = win_emu.process;
            if (auto* entry = proc.get_object_as<semaphore>(reference))
            {
                const auto [previous_count, released] = entry->release(1);
                if (released)
                {
                    win_emu.wake_idle_vcpus(release_semaphore_units(win_emu, *entry, previous_count));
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
            this->release_monitored_fence(win_emu.memory, fence);
        }

        std::vector<uint32_t> closed_fences;
        this->monitored_fences.for_each_open([&](const uint32_t fence_handle, const monitored_fence& fence) {
            if (fence.device == handle)
            {
                closed_fences.push_back(fence_handle);
            }
        });
        for (const auto fence : closed_fences)
        {
            this->destroy_monitored_fence(win_emu, fence);
        }

        std::vector<uint32_t> closed_allocations;
        this->allocations.for_each_open([&](const uint32_t allocation_handle, const dxgk_allocation& allocation) {
            if (allocation.device == handle)
            {
                closed_allocations.push_back(allocation_handle);
            }
        });
        for (const auto allocation : closed_allocations)
        {
            this->destroy_allocation(win_emu.memory, allocation);
        }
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
        const auto handle = ++this->next_resource_handle;
        this->resources_.emplace(handle, dxgk_shared_resource{.handle = handle});
        return handle;
    }

    bool dxgk_state::has_resource(const uint32_t resource, const std::optional<uint32_t> device) const
    {
        return resource != 0 && this->allocations.any_open([device, resource](const auto& allocation) {
            return allocation.resource_handle == resource && (!device || *device == allocation.device);
        });
    }

    void dxgk_state::record_resource_private_data(const uint32_t resource, std::vector<uint8_t> runtime, std::vector<uint8_t> driver,
                                                  const bool nt_security_sharing)
    {
        auto& data = this->resources_.at(resource);
        data.runtime_private_data = std::move(runtime);
        data.resource_private_data = std::move(driver);
        data.nt_security_sharing = nt_security_sharing;
    }

    void dxgk_state::record_allocation_private_data(const uint32_t allocation, std::vector<uint8_t> driver)
    {
        const auto* entry = this->get_allocation(allocation);
        auto& data = this->resources_.at(entry->resource_handle);
        const auto it = std::ranges::find(data.allocations, allocation, &dxgk_shared_resource::allocation_data::handle);
        it->private_data = std::move(driver);
    }

    const dxgk_shared_resource* dxgk_state::get_resource_private_data(const uint32_t resource) const
    {
        const auto it = this->resources_.find(resource);
        return it == this->resources_.end() ? nullptr : &it->second;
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

    NTSTATUS dxgk_state::present(windows_emulator& win_emu, const uint32_t context_handle, present_request request,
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

        const auto* surface = proc.composition_surfaces.get(composition_surface);
        const bool matching_surface = surface && allocation && surface->binding.id == request.composition_binding_id &&
                                      surface->binding.window == request.window_handle;

        const auto source_handle = request.source_handle;
        const auto flip_fence_value = request.flip_fence_value;
        pending_present present{.request = std::move(request)};
        if (matching_surface)
        {
            present.present_limit_semaphore = proc.retain_object(surface->binding.present_limit_semaphore).value_or(object_reference{});
            // CFlipToken::SignalGpuFenceAndPresentLimitSemaphore retires the preceding fence value only above 1.
            if (surface->binding.flip_fence != 0 && flip_fence_value > 1)
            {
                present.flip_fence = {.handle = surface->binding.flip_fence, .value = flip_fence_value - 1};
                this->monitored_fences.retain(present.flip_fence.handle);
            }
        }

        if (!source || context == this->contexts.end() || context->second.queue.empty())
        {
            return execute_present(win_emu, present, allocation, source);
        }

        context->second.queue.push_back({.value = std::move(present)});
        this->allocations.retain(source_handle);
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

    NTSTATUS dxgk_state::wait_from_gpu(const uint32_t context_handle, std::vector<fence_point> points)
    {
        const auto context = this->contexts.find(context_handle);
        if (context == this->contexts.end() || context->second.close_notification)
        {
            return STATUS_INVALID_HANDLE;
        }
        if (!this->valid_fence_points(points))
        {
            return STATUS_INVALID_PARAMETER;
        }

        auto& queue = context->second.queue;
        queue.push_back({.value = fence_wait{.device = context->second.device, .fences = std::move(points)}});
        this->retain_fences(std::get<fence_wait>(queue.back().value).fences);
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
        if (this->has_resource(handle))
        {
            const auto* resource = this->get_resource_private_data(handle);
            return resource && resource->nt_security_sharing;
        }
        const auto* fence = this->monitored_fences.find_open(handle);
        return fence && fence->nt_security_sharing;
    }

    uint32_t dxgk_state::create_monitored_fence(memory_manager& memory, const uint32_t device, const uint64_t initial_value,
                                                uint64_t& cpu_address, uint64_t& gpu_address, const bool nt_security_sharing)
    {
        monitored_fence fence{.device = device, .nt_security_sharing = nt_security_sharing};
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

    bool dxgk_state::is_monitored_fence(const uint32_t handle) const
    {
        return this->monitored_fences.find_open(handle) != nullptr;
    }

    bool dxgk_state::retain_monitored_fence(const uint32_t handle)
    {
        if (!this->monitored_fences.find_open(handle) && !this->monitored_fences.find_queued(handle))
        {
            return false;
        }
        this->monitored_fences.retain(handle);
        return true;
    }

    void dxgk_state::release_monitored_fence(memory_manager& memory, const uint32_t handle)
    {
        const auto* entry = this->monitored_fences.find_queued(handle);
        if (!entry)
        {
            return;
        }
        const auto source = entry->shared_source_handle;
        this->monitored_fences.release(memory, handle);
        if (source != 0 && !this->monitored_fences.find_open(handle) && !this->monitored_fences.find_queued(handle))
        {
            this->release_monitored_fence(memory, source);
        }
    }

    uint32_t dxgk_state::open_shared_monitored_fence(const uint32_t source_handle, const uint32_t device, uint64_t& cpu_address,
                                                     uint64_t& gpu_address)
    {
        const auto* source = this->monitored_fences.find_open(source_handle);
        if (!source)
        {
            source = this->monitored_fences.find_queued(source_handle);
        }
        if (!source)
        {
            return 0;
        }

        const monitored_fence opened{.device = device,
                                     .value = source->value,
                                     .gpu_address = source->gpu_address,
                                     .shared_source_handle = source_handle,
                                     .nt_security_sharing = source->nt_security_sharing};
        this->monitored_fences.retain(source_handle);
        const auto handle = this->next_monitored_fence_handle;
        this->next_monitored_fence_handle += 0x40;
        this->monitored_fences.insert(handle, opened);
        cpu_address = opened.value.address;
        gpu_address = opened.gpu_address;
        return handle;
    }

    bool dxgk_state::destroy_monitored_fence(windows_emulator& win_emu, const uint32_t fence_handle)
    {
        const auto* fence = this->monitored_fences.find_open(fence_handle);
        if (!fence)
        {
            return false;
        }
        const auto source = fence->shared_source_handle;
        const auto retained = this->monitored_fences.find_queued(fence_handle) != nullptr;
        this->monitored_fences.close(win_emu.memory, fence_handle);
        if (source != 0 && !retained)
        {
            this->release_monitored_fence(win_emu.memory, source);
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
        if (resource_handle != 0)
        {
            this->resources_.at(resource_handle).allocations.push_back({.handle = handle});
        }

        cleanup.cancel();
        return handle;
    }

    void dxgk_state::dxgk_allocation::release_backing(memory_manager& memory) const
    {
        if (this->backing_memory != 0 && this->shared_source_handle == 0)
        {
            memory.release_memory(this->backing_memory, 0);
        }
    }

    const dxgk_state::dxgk_allocation* dxgk_state::get_allocation(const uint32_t handle) const
    {
        return this->allocations.find_open(handle);
    }

    bool dxgk_state::retain_allocation(const uint32_t handle)
    {
        if (!this->allocations.find_open(handle))
        {
            return false;
        }
        this->allocations.retain(handle);
        return true;
    }

    void dxgk_state::release_allocation(memory_manager& memory, const uint32_t handle)
    {
        const auto* entry = this->allocations.find_queued(handle);
        if (!entry)
        {
            return;
        }
        const auto source = entry->shared_source_handle;
        this->allocations.release(memory, handle);
        if (source != 0 && !this->allocations.find_open(handle) && !this->allocations.find_queued(handle))
        {
            this->release_allocation(memory, source);
        }
    }

    uint32_t dxgk_state::open_shared_allocation(const uint32_t source_handle, const uint32_t device, const uint32_t resource)
    {
        const auto* source = this->allocations.find_open(source_handle);
        if (!source)
        {
            source = this->allocations.find_queued(source_handle);
        }
        if (!source)
        {
            return 0;
        }
        const auto alias = dxgk_allocation{.device = device,
                                           .resource_handle = resource,
                                           .backing_memory = source->backing_memory,
                                           .backing_size = source->backing_size,
                                           .surface = source->surface,
                                           .shared_source_handle = source_handle};
        this->allocations.retain(source_handle);
        const auto handle = ++this->next_allocation_handle;
        this->allocations.insert(handle, alias);
        this->resources_.at(resource).allocations.push_back({.handle = handle});
        return handle;
    }

    bool dxgk_state::destroy_allocation(memory_manager& memory, const uint32_t handle)
    {
        const auto* entry = this->allocations.find_open(handle);
        if (!entry)
        {
            return false;
        }
        const auto source = entry->shared_source_handle;
        const auto resource = entry->resource_handle;
        this->allocations.close(memory, handle);
        if (source != 0 && !this->allocations.find_queued(handle))
        {
            this->release_allocation(memory, source);
        }
        if (const auto it = this->resources_.find(resource); it != this->resources_.end())
        {
            std::erase_if(it->second.allocations, [handle](const auto& allocation) { return allocation.handle == handle; });
            if (it->second.allocations.empty())
            {
                this->resources_.erase(it);
            }
        }
        return true;
    }

    size_t dxgk_state::destroy_resource_allocations(memory_manager& memory, const uint32_t resource_handle)
    {
        const auto it = this->resources_.find(resource_handle);
        if (it == this->resources_.end())
        {
            return 0;
        }
        if (it->second.allocations.empty())
        {
            this->resources_.erase(it);
            return 0;
        }
        std::vector<uint32_t> handles;
        handles.reserve(it->second.allocations.size());
        for (const auto& allocation : it->second.allocations)
        {
            handles.push_back(allocation.handle);
        }
        return std::ranges::count_if(handles, [&](const uint32_t handle) { return this->destroy_allocation(memory, handle); });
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
        buffer.write_map(this->resources_);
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
        buffer.read_map(this->resources_);
        buffer.read(this->monitored_fences);
        buffer.read_map(this->contexts);
        buffer.read_map(this->gpu_signals);
        buffer.read_vector(this->fence_waits);
        buffer.read_map(this->paging_queues);
    }

    void dxgk_state::monitored_fence::release_backing(memory_manager& memory) const
    {
        if (this->value.address != 0 && this->shared_source_handle == 0)
        {
            memory.release_memory(this->value.address, 0);
        }
    }

    void dxgk_state::pending_present::serialize(utils::buffer_serializer& buffer) const
    {
        buffer.write(this->request);
        buffer.write(this->present_limit_semaphore);
        buffer.write(this->flip_fence);
    }

    void dxgk_state::pending_present::deserialize(utils::buffer_deserializer& buffer)
    {
        buffer.read(this->request);
        buffer.read(this->present_limit_semaphore);
        buffer.read(this->flip_fence);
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
        case 3:
            buffer.read(this->value.emplace<fence_wait>());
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
            this->release_monitored_fence(memory, point.handle);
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
                    this->release_monitored_fence(win_emu.memory, point.handle);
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

    void dxgk_state::signal_fences(windows_emulator& win_emu, const std::span<const fence_point> points, const bool allow_rewind,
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

    void dxgk_state::complete_present(windows_emulator& win_emu, object_reference semaphore, const fence_point fence)
    {
        if (fence.handle != 0)
        {
            auto& dxgk = win_emu.process.dxgk;
            dxgk.signal_fences(win_emu, std::span(&fence, 1), false, true);
            dxgk.release_monitored_fence(win_emu.memory, fence.handle);
        }
        release_present_semaphore(win_emu, semaphore);
    }

    void dxgk_state::retire_present(windows_emulator& win_emu, pending_present& present)
    {
        const auto& request = present.request;
        const auto* allocation = this->allocations.find_queued(request.source_handle);

        std::optional<RECT> source;
        auto status = validate_dxgk_present(win_emu.process, request, allocation, source);
        const auto execution_status = execute_present(win_emu, present, allocation, source);
        this->release_allocation(win_emu.memory, request.source_handle);

        if (status == STATUS_SUCCESS)
        {
            status = execution_status;
        }

        if (status != STATUS_SUCCESS)
        {
            win_emu.log.warn("NtGdiDdDDIPresent: Deferred surface update failed with status 0x%08X", status);
        }
    }

    namespace
    {
        bool covers_surface(const RECT& rect, const uint32_t width, const uint32_t height)
        {
            return rect.left == 0 && rect.top == 0 && rect.right == static_cast<LONG>(width) && rect.bottom == static_cast<LONG>(height);
        }

        void record_presented_rects(gdi_window_surface& surface, const std::span<const RECT> dirty)
        {
            auto& presented = surface.presented_rects;
            if (presented.size() == 1 && covers_surface(presented.front(), surface.width, surface.height))
            {
                return;
            }
            if (dirty.size() == 1 && (presented.empty() || covers_surface(dirty.front(), surface.width, surface.height)))
            {
                presented.assign(1, dirty.front());
                return;
            }
            presented = gdi::union_regions(presented, dirty);
        }

        void composite_frame(gdi_bitmap_surface& target, const gdi_bitmap_surface& frame, const POINT origin, gdi::clip_region visible)
        {
            visible.intersect(
                {.left = origin.x,
                 .top = origin.y,
                 .right = static_cast<LONG>(std::min<int64_t>(target.width, static_cast<int64_t>(origin.x) + frame.width)),
                 .bottom = static_cast<LONG>(std::min<int64_t>(target.height, static_cast<int64_t>(origin.y) + frame.height))});
            for (const auto& rect : visible.rects())
            {
                const auto copy_bytes = static_cast<size_t>(rect.right - rect.left) * sizeof(uint32_t);
                for (auto y = rect.top; y < rect.bottom; ++y)
                {
                    const auto src = static_cast<size_t>(y - origin.y) * frame.width + static_cast<size_t>(rect.left - origin.x);
                    const auto dst = static_cast<size_t>(y) * target.width + static_cast<size_t>(rect.left);
                    std::memcpy(target.pixels.data() + dst, frame.pixels.data() + src, copy_bytes);
                }
            }
        }

        void composite_descendants(windows_emulator& emu, const window& parent, const POINT parent_origin, gdi_bitmap_surface& target)
        {
            struct child_layer
            {
                size_t depth;
                POINT origin;
                const window* child;
                const gdi_window_surface* frame;
            };

            const auto& proc = emu.process;
            std::vector<child_layer> layers;
            for (const auto& [handle, frame] : proc.gdi_window_surfaces)
            {
                const auto* child = proc.windows.get(handle);
                if (!child || child == &parent || &frame == &target || frame.presented_rects.empty())
                {
                    continue;
                }
                auto origin = parent_origin;
                const auto* ancestor = child;
                for (size_t depth = 1; ancestor && depth < proc.windows.size() && !proc.is_surface_root(*ancestor); ++depth)
                {
                    origin.x += ancestor->client_x();
                    origin.y += ancestor->client_y();
                    ancestor = proc.windows.get(ancestor->parent_handle);
                    if (ancestor == &parent)
                    {
                        layers.push_back({.depth = depth, .origin = origin, .child = child, .frame = &frame});
                        break;
                    }
                }
            }

            std::ranges::sort(layers, {}, &child_layer::depth);
            for (const auto& layer : layers)
            {
                const auto visible = gdi::window_clip(emu, *layer.child, layer.origin, gdi::window_clip_mode::child_present);
                for (const auto& rect : layer.frame->presented_rects)
                {
                    auto clip = visible;
                    clip.intersect(translate_and_clip_rect(rect, layer.origin, target.width, target.height));
                    composite_frame(target, *layer.frame, layer.origin, std::move(clip));
                }
            }
        }
    }

    NTSTATUS dxgk_state::execute_present(windows_emulator& win_emu, pending_present& present, const dxgk_allocation* allocation,
                                         const std::optional<RECT>& source)
    {
        const auto cleanup = utils::finally([&] { complete_present(win_emu, present.present_limit_semaphore, present.flip_fence); });
        if (!source)
        {
            return STATUS_SUCCESS;
        }

        auto& proc = win_emu.process;
        const auto* win = proc.windows.get(present.request.window_handle);
        const auto& layout = allocation->surface;

        POINT origin{};
        const auto* root = gdi::resolve_surface_root(proc, *win, origin);
        if (!root)
        {
            return STATUS_INVALID_HANDLE;
        }

        const auto& request = present.request;
        const bool has_destination = (request.flags & dst_rect_valid) != 0;
        const bool has_rect = (request.flags & (src_rect_valid | dst_rect_valid)) != 0;

        const auto source_width = static_cast<int64_t>(source->right) - source->left;
        const auto source_height = static_cast<int64_t>(source->bottom) - source->top;
        const auto client_width = has_rect ? win->client_width() : source_width;
        const auto client_height = has_rect ? win->client_height() : source_height;

        present_axis horizontal{.source_start = source->left,
                                .source_size = source_width,
                                .destination_start = has_destination ? request.destination_left : 0,
                                .destination_size = has_destination
                                                        ? static_cast<int64_t>(request.destination_right) - request.destination_left
                                                        : client_width};

        present_axis vertical{.source_start = source->top,
                              .source_size = source_height,
                              .destination_start = has_destination ? request.destination_top : 0,
                              .destination_size = has_destination
                                                      ? static_cast<int64_t>(request.destination_bottom) - request.destination_top
                                                      : client_height};

        if (client_width <= 0 || client_height <= 0 || !horizontal.clip(layout.width, client_width, request.flags) ||
            !vertical.clip(layout.height, client_height, request.flags))
        {
            return STATUS_SUCCESS;
        }

        const ui_extent frame{.width = static_cast<uint32_t>(horizontal.source_size),
                              .height = static_cast<uint32_t>(vertical.source_size)};
        const auto width = static_cast<uint32_t>(client_width);
        const auto height = static_cast<uint32_t>(client_height);
        const auto root_width = root == win ? width : static_cast<uint32_t>(root->client_width());
        const auto root_height = root == win ? height : static_cast<uint32_t>(root->client_height());
        const RECT destination{.left = static_cast<LONG>(horizontal.destination_start),
                               .top = static_cast<LONG>(vertical.destination_start),
                               .right = static_cast<LONG>(horizontal.destination_start + horizontal.destination_size),
                               .bottom = static_cast<LONG>(vertical.destination_start + vertical.destination_size)};

        gdi::clip_region visible;
        if (root != win)
        {
            visible = gdi::window_clip(win_emu, *win, origin, gdi::window_clip_mode::child_present);
            visible.intersect(translate_and_clip_rect(destination, origin, root_width, root_height));
            if (visible.rects().empty())
            {
                return STATUS_SUCCESS;
            }

            if (request.source_rects.size() > std::numeric_limits<uint32_t>::max() / visible.rects().size())
            {
                return STATUS_INTEGER_OVERFLOW;
            }
        }

        // SURFOBJ stores the bitmap byte count in ULONG cjBits and the signed stride in LONG lDelta.
        constexpr auto max_pixels = std::numeric_limits<uint32_t>::max() / sizeof(uint32_t);
        constexpr auto max_stride_pixels = std::numeric_limits<int32_t>::max() / sizeof(uint32_t);
        const auto surface_pixels = static_cast<uint64_t>(width) * height;
        const auto root_pixels = static_cast<uint64_t>(root_width) * root_height;
        const auto frame_pixels = static_cast<uint64_t>(frame.width) * frame.height;
        const bool invalid_stride = width > max_stride_pixels || root_width > max_stride_pixels;
        if (invalid_stride || surface_pixels > max_pixels || root_pixels > max_pixels || frame_pixels > max_pixels)
        {
            return STATUS_INTEGER_OVERFLOW;
        }

        auto mapped = std::move(present.request.source_rects);
        std::span<const RECT> dirty{&destination, 1};
        if (!mapped.empty())
        {
            for (auto& rect : mapped)
            {
                rect = map_present_rect(rect, horizontal, vertical);
            }
            std::erase_if(mapped, empty_rect);
            if (mapped.empty())
            {
                return STATUS_SUCCESS;
            }
            dirty = mapped;
        }

        // A failed guest read must leave the last complete frame available for repaints.
        auto& pixels = this->present_staging_pixels;
        pixels.resize(static_cast<size_t>(frame_pixels));

        const auto row_bytes = static_cast<size_t>(frame.width) * sizeof(uint32_t);
        for (uint32_t y = 0; y < frame.height; ++y)
        {
            const auto offset = (static_cast<uint64_t>(vertical.source_start) + y) * layout.pitch +
                                static_cast<uint64_t>(horizontal.source_start) * sizeof(uint32_t);
            if (!win_emu.memory.try_read_memory(allocation->backing_memory + offset, pixels.data() + static_cast<size_t>(y) * frame.width,
                                                row_bytes))
            {
                return STATUS_ACCESS_VIOLATION;
            }
        }

        auto& window_surface = proc.gdi_window_surfaces[static_cast<uint32_t>(win->handle)];
        const bool matches_size = frame.width == width && frame.height == height;

        if (matches_size && dirty.size() == 1 && covers_surface(dirty.front(), width, height))
        {
            window_surface.width = width;
            window_surface.height = height;
            window_surface.pixels.swap(pixels);
        }
        else
        {
            if (has_rect)
            {
                const bool resized = window_surface.width != width || window_surface.height != height;
                gdi::resize_window_surface(win_emu, *win, window_surface);
                if (resized)
                {
                    for (auto& rect : window_surface.presented_rects)
                    {
                        rect = translate_and_clip_rect(rect, POINT{}, width, height);
                    }
                    std::erase_if(window_surface.presented_rects, empty_rect);
                }
            }
            else if (window_surface.width != width || window_surface.height != height)
            {
                window_surface.width = width;
                window_surface.height = height;
                window_surface.pixels.assign(static_cast<size_t>(surface_pixels), 0xFF000000);
                window_surface.presented_rects.clear();
            }

            for (const auto& rect : dirty)
            {
                blit_scaled_surface(window_surface, pixels, horizontal, vertical, rect);
            }
        }

        auto& surface = proc.gdi_window_surfaces[static_cast<uint32_t>(root->handle)];
        if (root != win)
        {
            record_presented_rects(window_surface, dirty);
            bool drew_to_root = false;
            for (const auto& rect : dirty)
            {
                auto dirty_clip = visible;
                dirty_clip.intersect(translate_and_clip_rect(rect, origin, root_width, root_height));
                if (dirty_clip.rects().empty())
                {
                    continue;
                }
                if (!drew_to_root)
                {
                    gdi::resize_window_surface(win_emu, *root, surface);
                    drew_to_root = true;
                }
                composite_frame(surface, window_surface, origin, std::move(dirty_clip));
            }
            if (!drew_to_root)
            {
                return STATUS_SUCCESS;
            }
        }
        composite_descendants(win_emu, *win, origin, surface);

        std::function<void()> completion;
        if (present.present_limit_semaphore || present.flip_fence.handle != 0)
        {
            completion = win_emu.defer_guest_completion([&win_emu, semaphore = present.present_limit_semaphore, fence = present.flip_fence](
                                                            process_context&) { complete_present(win_emu, semaphore, fence); });
            present.present_limit_semaphore = {};
            present.flip_fence = {};
        }

        win_emu.ui().present_surface(root->handle, ui_present_request{
                                                       .surface = make_window_surface_desc(surface, root),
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
            else if (const auto* wait = std::get_if<fence_wait>(&operation))
            {
                if (!this->wait_satisfied(win_emu.memory, *wait, true))
                {
                    break;
                }
                this->release_fences(win_emu.memory, wait->fences);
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
                this->release_allocation(win_emu.memory, present->request.source_handle);
                complete_present(win_emu, present->present_limit_semaphore, present->flip_fence);
            }
            else if (const auto* wait = std::get_if<fence_wait>(&operation.value))
            {
                this->release_fences(win_emu.memory, wait->fences);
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
