#include "../std_include.hpp"
#include "gpu_bridge.hpp"
#include "vulkan_host.hpp"
#include "../windows_emulator.hpp"

#include <gpu_bridge_protocol.hpp>

namespace sogen
{
    namespace
    {
        constexpr int32_t vk_success = 0;
        constexpr int32_t vk_error_initialization_failed = -3;
        constexpr int32_t vk_error_memory_map_failed = -5;
        constexpr int32_t vk_error_feature_not_present = -8;

        // The command ring's record area (gpu_bridge::command_ring_header): large enough that a frame's records never wait
        // for the host to catch up.
        constexpr uint32_t command_ring_data_size = 4 * 1024 * 1024;
        // The header page and the records, as the guest maps them.
        constexpr size_t command_ring_size = gpu_bridge::command_ring_data_offset + command_ring_data_size;

        // A word of the command ring's header, which the shim reads and writes from the guest's threads. Some C++20 standard
        // libraries, the Android NDK's among them, do not ship std::atomic_ref yet. Where it is missing the compiler builtins
        // give the same guarantees on the word; they take std::memory_order's values, as the standard libraries' own
        // std::atomic does.
#ifdef __cpp_lib_atomic_ref
        template <typename T>
        std::atomic_ref<T> ring_word(T& word)
        {
            return std::atomic_ref<T>{word};
        }
#else
        template <typename T>
        class builtin_atomic_ref
        {
          public:
            explicit builtin_atomic_ref(T& word)
                : word_(&word)
            {
            }

            T load(const std::memory_order order) const
            {
                return __atomic_load_n(this->word_, static_cast<int>(order));
            }

            void store(const T value, const std::memory_order order) const
            {
                __atomic_store_n(this->word_, value, static_cast<int>(order));
            }

            T fetch_add(const T value, const std::memory_order order) const
            {
                return __atomic_fetch_add(this->word_, value, static_cast<int>(order));
            }

            // The ring compares and exchanges its words only relaxed, so a failed exchange is relaxed too; a stronger order
            // would need the failure order std::atomic_ref derives from it.
            bool compare_exchange_strong(T& expected, const T desired, const std::memory_order order) const
            {
                return __atomic_compare_exchange_n(this->word_, &expected, desired, false, static_cast<int>(order), __ATOMIC_RELAXED);
            }

          private:
            T* word_;
        };

        template <typename T>
        builtin_atomic_ref<T> ring_word(T& word)
        {
            return builtin_atomic_ref<T>{word};
        }
#endif

        bool is_gpu_bridge_disabled()
        {
            const char* env = std::getenv("SOGEN_DISABLE_GPU");
            if (env == nullptr || env[0] == '\0')
            {
                return false;
            }
            const std::string_view value{env};
            return value == "1" || value == "true" || value == "TRUE" || value == "yes" || value == "YES";
        }

        // Host endpoint of the GPU paravirtualization bridge. The guest reaches it by opening
        // \\.\SogenGpu and issuing IOCTLs; each control code maps to one bridge command, with the
        // payload carried in the input/output buffers. Real Vulkan objects live on the host (behind
        // vulkan_host) and the guest only ever sees opaque object ids.
        struct gpu_bridge_device : io_device
        {
            gpu_bridge_device() = default;
            gpu_bridge_device(const gpu_bridge_device&) = delete;
            gpu_bridge_device& operator=(const gpu_bridge_device&) = delete;
            gpu_bridge_device(gpu_bridge_device&&) = delete;
            gpu_bridge_device& operator=(gpu_bridge_device&&) = delete;

            ~gpu_bridge_device() override
            {
                this->release_command_ring();
                if (this->emulator_)
                {
                    this->release_guest_mappings(*this->emulator_);
                }
            }

            void create(windows_emulator& win_emu, const io_device_creation_data&) override
            {
                this->emulator_ = &win_emu;
            }

            NTSTATUS io_control(windows_emulator& win_emu, const io_device_context& context) override
            {
                // The bridge thread runs the command ring without the kernel lock; vulkan_ is shared with it under this. A call
                // that only reads a fence's or a semaphore's state shares nothing with the records, which never touch either
                // nor the tables they are looked up in, so it neither waits for the bridge thread nor runs the queued records:
                // a failed record is reported at the next submission. The call that made the fence or semaphore loaded vulkan_.
                std::unique_lock bridge(this->bridge_mutex_, std::defer_lock);
                if (queued_records_can_change_the_answer(context.io_control_code))
                {
                    bridge.lock();
                    if (!is_gpu_bridge_disabled())
                    {
                        this->vulkan_.load(win_emu.ui().vulkan_get_instance_proc_addr());
                    }
                    this->vulkan_.set_conserve_guest_address_space(win_emu.process.is_wow64_process);

                    // A call answers as of everything the guest did before it, including the records it queued.
                    this->run_command_ring(win_emu);
                }

                switch (context.io_control_code)
                {
                case gpu_bridge::ioctl_get_version:
                    return handle_get_version(win_emu, context);
                case gpu_bridge::ioctl_create_command_ring:
                    return handle_create_command_ring(win_emu, context);
                case gpu_bridge::ioctl_drain_command_ring:
                    return write_output(win_emu, context,
                                        gpu_bridge::result_response{.vk_result = this->ring_first_error(), .reserved = 0});
                case gpu_bridge::ioctl_create_instance:
                    return handle_create_instance(win_emu, context);
                case gpu_bridge::ioctl_destroy_instance:
                    return handle_destroy_instance(win_emu, context);
                case gpu_bridge::ioctl_enumerate_physical_devices:
                    return handle_enumerate_physical_devices(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_cooperative_matrix_properties:
                    return handle_get_physical_device_cooperative_matrix_properties(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_fragment_shading_rates:
                    return handle_get_physical_device_fragment_shading_rates(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_calibrateable_time_domains:
                    return handle_get_physical_device_calibrateable_time_domains(win_emu, context);
                case gpu_bridge::ioctl_get_calibrated_timestamps:
                    return handle_get_calibrated_timestamps(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_properties:
                    return handle_get_physical_device_properties(win_emu, context);
                case gpu_bridge::ioctl_get_queue_family_properties:
                    return handle_get_queue_family_properties(win_emu, context);
                case gpu_bridge::ioctl_enumerate_device_extension_properties:
                    return handle_enumerate_device_extension_properties(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_features2:
                    return handle_get_physical_device_features2(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_properties2:
                    return handle_get_physical_device_properties2(win_emu, context);
                case gpu_bridge::ioctl_create_semaphore:
                    return handle_create_semaphore(win_emu, context);
                case gpu_bridge::ioctl_destroy_semaphore:
                    return handle_destroy_semaphore(win_emu, context);
                case gpu_bridge::ioctl_get_semaphore_counter_value:
                    return handle_get_semaphore_counter_value(win_emu, context);
                case gpu_bridge::ioctl_signal_semaphore:
                    return handle_signal_semaphore(win_emu, context);
                case gpu_bridge::ioctl_wait_semaphores:
                    return handle_wait_semaphores(win_emu, context);
                case gpu_bridge::ioctl_get_buffer_device_address:
                    return handle_get_buffer_device_address(win_emu, context);
                case gpu_bridge::ioctl_queue_submit2:
                    return handle_queue_submit2(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_format_properties:
                    return handle_get_physical_device_format_properties(win_emu, context);
                case gpu_bridge::ioctl_create_compute_pipeline:
                    return handle_create_compute_pipeline(win_emu, context);
                case gpu_bridge::ioctl_create_pipeline_cache:
                    return handle_create_pipeline_cache(win_emu, context);
                case gpu_bridge::ioctl_destroy_pipeline_cache:
                    return handle_destroy_pipeline_cache(win_emu, context);
                case gpu_bridge::ioctl_get_pipeline_cache_data:
                    return handle_get_pipeline_cache_data(win_emu, context);
                case gpu_bridge::ioctl_merge_pipeline_caches:
                    return handle_merge_pipeline_caches(win_emu, context);
                case gpu_bridge::ioctl_create_device:
                    return handle_create_device(win_emu, context);
                case gpu_bridge::ioctl_get_device_queue:
                    return handle_get_device_queue(win_emu, context);
                case gpu_bridge::ioctl_destroy_device:
                    return handle_destroy_device(win_emu, context);
                case gpu_bridge::ioctl_create_command_pool:
                    return handle_create_command_pool(win_emu, context);
                case gpu_bridge::ioctl_destroy_command_pool:
                    return handle_destroy_command_pool(win_emu, context);
                case gpu_bridge::ioctl_allocate_command_buffer:
                    return handle_allocate_command_buffer(win_emu, context);
                case gpu_bridge::ioctl_free_command_buffer:
                    return handle_free_command_buffer(win_emu, context);
                case gpu_bridge::ioctl_create_fence:
                    return handle_create_fence(win_emu, context);
                case gpu_bridge::ioctl_destroy_fence:
                    return handle_destroy_fence(win_emu, context);
                case gpu_bridge::ioctl_reset_fence:
                    return handle_reset_fence(win_emu, context);
                case gpu_bridge::ioctl_get_fence_status:
                    return handle_get_fence_status(win_emu, context);
                case gpu_bridge::ioctl_create_event:
                    return handle_create_event(win_emu, context);
                case gpu_bridge::ioctl_destroy_event:
                    return handle_destroy_event(win_emu, context);
                case gpu_bridge::ioctl_get_event_status:
                    return handle_get_event_status(win_emu, context);
                case gpu_bridge::ioctl_set_event:
                    return handle_set_event(win_emu, context);
                case gpu_bridge::ioctl_reset_event:
                    return handle_reset_event(win_emu, context);
                case gpu_bridge::ioctl_queue_submit:
                    return handle_queue_submit(win_emu, context);
                case gpu_bridge::ioctl_queue_wait_idle:
                    return handle_queue_wait_idle(win_emu, context);
                case gpu_bridge::ioctl_device_wait_idle:
                    return handle_device_wait_idle(win_emu, context);
                case gpu_bridge::ioctl_reset_command_pool:
                    return handle_reset_command_pool(win_emu, context);
                case gpu_bridge::ioctl_reset_command_buffer:
                    return handle_reset_command_buffer(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_memory_properties:
                    return handle_get_physical_device_memory_properties(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_memory_budget:
                    return handle_get_physical_device_memory_budget(win_emu, context);
                case gpu_bridge::ioctl_get_device_memory_commitment:
                    return handle_get_device_memory_commitment(win_emu, context);
                case gpu_bridge::ioctl_allocate_memory:
                    return handle_allocate_memory(win_emu, context);
                case gpu_bridge::ioctl_free_memory:
                    return handle_free_memory(win_emu, context);
                case gpu_bridge::ioctl_create_buffer:
                    return handle_create_buffer(win_emu, context);
                case gpu_bridge::ioctl_destroy_buffer:
                    return handle_destroy_buffer(win_emu, context);
                case gpu_bridge::ioctl_get_buffer_memory_requirements:
                    return handle_get_buffer_memory_requirements(win_emu, context);
                case gpu_bridge::ioctl_bind_buffer_memory:
                    return handle_bind_buffer_memory(win_emu, context);
                case gpu_bridge::ioctl_download_memory:
                    return handle_download_memory(win_emu, context);
                case gpu_bridge::ioctl_upload_memory:
                    return handle_upload_memory(win_emu, context);
                case gpu_bridge::ioctl_map_memory_direct:
                    return handle_map_memory_direct(win_emu, context);
                case gpu_bridge::ioctl_unmap_memory_direct:
                    return handle_unmap_memory_direct(win_emu, context);
                case gpu_bridge::ioctl_flush_mapped_memory_direct:
                    return handle_flush_mapped_memory_direct(win_emu, context);
                case gpu_bridge::ioctl_invalidate_mapped_memory_direct:
                    return handle_invalidate_mapped_memory_direct(win_emu, context);
                case gpu_bridge::ioctl_create_image:
                    return handle_create_image(win_emu, context);
                case gpu_bridge::ioctl_get_physical_device_image_format_properties:
                    return handle_get_physical_device_image_format_properties(win_emu, context);
                case gpu_bridge::ioctl_destroy_image:
                    return handle_destroy_image(win_emu, context);
                case gpu_bridge::ioctl_get_image_memory_requirements:
                    return handle_get_image_memory_requirements(win_emu, context);
                case gpu_bridge::ioctl_get_image_subresource_layout:
                    return handle_get_image_subresource_layout(win_emu, context);
                case gpu_bridge::ioctl_get_render_area_granularity:
                    return handle_get_render_area_granularity(win_emu, context);
                case gpu_bridge::ioctl_bind_image_memory:
                    return handle_bind_image_memory(win_emu, context);
                case gpu_bridge::ioctl_create_surface:
                    return handle_create_surface(win_emu, context);
                case gpu_bridge::ioctl_destroy_surface:
                    return handle_destroy_surface(win_emu, context);
                case gpu_bridge::ioctl_create_swapchain:
                    return handle_create_swapchain(win_emu, context);
                case gpu_bridge::ioctl_destroy_swapchain:
                    return handle_destroy_swapchain(win_emu, context);
                case gpu_bridge::ioctl_get_swapchain_images:
                    return handle_get_swapchain_images(win_emu, context);
                case gpu_bridge::ioctl_acquire_next_image:
                    return handle_acquire_next_image(win_emu, context);
                case gpu_bridge::ioctl_queue_present:
                    return handle_queue_present(win_emu, context);
                case gpu_bridge::ioctl_create_shader_module:
                    return handle_create_shader_module(win_emu, context);
                case gpu_bridge::ioctl_destroy_shader_module:
                    return handle_destroy_shader_module(win_emu, context);
                case gpu_bridge::ioctl_get_shader_module_identifier:
                    return handle_get_shader_module_identifier(win_emu, context);
                case gpu_bridge::ioctl_get_shader_module_create_info_identifier:
                    return handle_get_shader_module_create_info_identifier(win_emu, context);
                case gpu_bridge::ioctl_create_image_view:
                    return handle_create_image_view(win_emu, context);
                case gpu_bridge::ioctl_destroy_image_view:
                    return handle_destroy_image_view(win_emu, context);
                case gpu_bridge::ioctl_create_buffer_view:
                    return handle_create_buffer_view(win_emu, context);
                case gpu_bridge::ioctl_destroy_buffer_view:
                    return handle_destroy_buffer_view(win_emu, context);
                case gpu_bridge::ioctl_create_query_pool:
                    return handle_create_query_pool(win_emu, context);
                case gpu_bridge::ioctl_destroy_query_pool:
                    return handle_destroy_query_pool(win_emu, context);
                case gpu_bridge::ioctl_get_query_pool_results:
                    return handle_get_query_pool_results(win_emu, context);
                case gpu_bridge::ioctl_reset_query_pool:
                    return handle_reset_query_pool(win_emu, context);
                case gpu_bridge::ioctl_create_render_pass:
                    return handle_create_render_pass(win_emu, context);
                case gpu_bridge::ioctl_destroy_render_pass:
                    return handle_destroy_render_pass(win_emu, context);
                case gpu_bridge::ioctl_create_framebuffer:
                    return handle_create_framebuffer(win_emu, context);
                case gpu_bridge::ioctl_destroy_framebuffer:
                    return handle_destroy_framebuffer(win_emu, context);
                case gpu_bridge::ioctl_create_pipeline_layout:
                    return handle_create_pipeline_layout(win_emu, context);
                case gpu_bridge::ioctl_destroy_pipeline_layout:
                    return handle_destroy_pipeline_layout(win_emu, context);
                case gpu_bridge::ioctl_create_graphics_pipeline:
                    return handle_create_graphics_pipeline(win_emu, context);
                case gpu_bridge::ioctl_destroy_pipeline:
                    return handle_destroy_pipeline(win_emu, context);
                case gpu_bridge::ioctl_get_surface_capabilities:
                    return handle_get_surface_capabilities(win_emu, context);
                case gpu_bridge::ioctl_get_surface_support:
                    return handle_get_surface_support(win_emu, context);
                case gpu_bridge::ioctl_get_surface_formats:
                    return handle_get_surface_formats(win_emu, context);
                case gpu_bridge::ioctl_get_surface_present_modes:
                    return handle_get_surface_present_modes(win_emu, context);
                case gpu_bridge::ioctl_record_commands:
                    return handle_record_commands(win_emu, context);
                case gpu_bridge::ioctl_create_descriptor_set_layout:
                    return handle_create_descriptor_set_layout(win_emu, context);
                case gpu_bridge::ioctl_get_descriptor_set_layout_support:
                    return handle_get_descriptor_set_layout_support(win_emu, context);
                case gpu_bridge::ioctl_destroy_descriptor_set_layout:
                    return handle_destroy_descriptor_set_layout(win_emu, context);
                case gpu_bridge::ioctl_create_descriptor_pool:
                    return handle_create_descriptor_pool(win_emu, context);
                case gpu_bridge::ioctl_destroy_descriptor_pool:
                    return handle_destroy_descriptor_pool(win_emu, context);
                case gpu_bridge::ioctl_reset_descriptor_pool:
                    return handle_reset_descriptor_pool(win_emu, context);
                case gpu_bridge::ioctl_allocate_descriptor_sets:
                    return handle_allocate_descriptor_sets(win_emu, context);
                case gpu_bridge::ioctl_free_descriptor_sets:
                    return handle_free_descriptor_sets(win_emu, context);
                case gpu_bridge::ioctl_update_descriptor_sets:
                    return handle_update_descriptor_sets(win_emu, context);
                case gpu_bridge::ioctl_update_descriptor_sets_batch:
                    return handle_update_descriptor_sets_batch(win_emu, context);
                case gpu_bridge::ioctl_allocate_descriptor_sets_with_updates:
                    return handle_allocate_descriptor_sets_with_updates(win_emu, context);
                case gpu_bridge::ioctl_get_device_image_memory_requirements:
                    return handle_get_device_image_memory_requirements(win_emu, context);
                case gpu_bridge::ioctl_create_image_after_destroy:
                    return handle_create_image_after_destroy(win_emu, context);
                case gpu_bridge::ioctl_create_sampler:
                    return handle_create_sampler(win_emu, context);
                case gpu_bridge::ioctl_destroy_sampler:
                    return handle_destroy_sampler(win_emu, context);

                default:
                    win_emu.log.warn("[gpu-bridge] Unsupported IOCTL: 0x%X\n", static_cast<unsigned>(context.io_control_code));
                    return STATUS_NOT_SUPPORTED;
                }
            }

            bool suspends_at_frame_end() const override
            {
                return this->vulkan_.has_swapchains();
            }

            bool does_work() const override
            {
                return true;
            }

            // Every scheduler pass, under the kernel lock: hands the analyzer what the bridge thread ran, and wakes the bridge
            // thread when the guest queued records since it last looked.
            void work(windows_emulator& win_emu) override
            {
                if (!this->ring_)
                {
                    return;
                }

                this->raise_ring_events(win_emu);

                const uint32_t head = ring_word(this->ring_->header().head).load(std::memory_order_acquire);
                if (head != this->ring_notified_head_)
                {
                    this->ring_notified_head_ = head;
                    {
                        const std::scoped_lock wake(this->ring_wake_mutex_);
                        this->ring_wake_pending_ = true;
                    }
                    this->ring_wake_.notify_one();
                }
            }

            // Guest memory is saved as the CPU sees it, so what the GPU wrote into non-coherent imported memory has to reach
            // the CPU first, and what the guest wrote must not be discarded on the way. The queued records run first, as
            // they belong to what the guest has done.
            void prepare_serialization(windows_emulator& win_emu) override
            {
                const std::scoped_lock bridge(this->bridge_mutex_);
                this->run_command_ring(win_emu);
                this->vulkan_.quiesce();
                // Invalidating after a failed flush would discard what the guest wrote, and the process keeps running.
                if (const auto flushed = this->flush_imported_memory(win_emu); flushed != vk_success)
                {
                    throw std::runtime_error("[gpu-bridge] Cannot save imported GPU memory: VkResult " + std::to_string(flushed));
                }

                if (const auto invalidated = this->vulkan_.invalidate_imported_memory(this->imported_ranges()); invalidated != vk_success)
                {
                    throw std::runtime_error("[gpu-bridge] Cannot save imported GPU memory: VkResult " + std::to_string(invalidated));
                }
            }

            std::vector<vulkan_host::memory_range> imported_ranges() const
            {
                std::vector<vulkan_host::memory_range> ranges{};
                ranges.reserve(this->imported_memory_.size());
                for (const auto& [memory, imported] : this->imported_memory_)
                {
                    ranges.push_back({.memory = memory, .offset = 0, .size = imported.size});
                }
                return ranges;
            }

            void serialize_object(utils::buffer_serializer& buffer) const override
            {
                // Written in bounded chunks ending with an empty one, so saving never holds all GPU contents in memory at once.
                constexpr size_t chunk_size = 16 * 1024 * 1024;
                utils::buffer_serializer vulkan{[&](const std::span<const std::byte> data) {
                    for (size_t offset = 0; offset < data.size(); offset += chunk_size)
                    {
                        buffer.write_span(data.subspan(offset, std::min(chunk_size, data.size() - offset)));
                    }
                }};
                this->vulkan_.serialize(vulkan);
                vulkan.flush();
                buffer.write_span(std::span<const std::byte>{});

                buffer.write(static_cast<uint64_t>(this->direct_mappings_.size()));
                for (const auto& [memory, mapping] : this->direct_mappings_)
                {
                    buffer.write(memory);
                    buffer.write(mapping.guest_address);
                    buffer.write(mapping.size);
                    buffer.write(mapping.device);
                    buffer.write(mapping.placed);
                }

                buffer.write(static_cast<uint64_t>(this->imported_memory_.size()));
                for (const auto& [memory, imported] : this->imported_memory_)
                {
                    buffer.write(memory);
                    buffer.write(imported.guest_address);
                    buffer.write(imported.size);
                    buffer.write(imported.device);
                    buffer.write(imported.access_tracked);
                }

                buffer.write(static_cast<uint64_t>(this->surface_windows_.size()));
                for (const auto& [surface, window] : this->surface_windows_)
                {
                    buffer.write(surface);
                    buffer.write(window);
                }

                buffer.write(static_cast<uint64_t>(this->observed_semaphores_.size()));
                for (const auto& [semaphore, observed] : this->observed_semaphores_)
                {
                    buffer.write(semaphore);
                    buffer.write(observed.device);
                    buffer.write(observed.value);
                }

                buffer.write_map(this->pending_semaphore_waits_);

                // prepare_serialization ran the ring, so only where it is and how far it got remain, with the failures the app
                // has not been told of yet: the header page is host memory, which a snapshot leaves out.
                buffer.write(this->ring_ ? this->ring_->guest_address : uint64_t{0});
                buffer.write(this->ring_ ? this->ring_->tail : uint32_t{0});
                buffer.write(this->ring_ ? this->ring_->sequence : uint32_t{0});
                buffer.write(this->ring_ ? ring_word(this->ring_->header().first_error).load(std::memory_order_relaxed) : int32_t{0});
                buffer.write(this->ring_ ? ring_word(this->ring_->header().failed_records).load(std::memory_order_relaxed) : uint32_t{0});
            }

            void deserialize_object(utils::buffer_deserializer& buffer) override
            {
                this->restored_vulkan_state_.clear();
                for (auto chunk = buffer.read_vector<std::byte>(); !chunk.empty(); chunk = buffer.read_vector<std::byte>())
                {
                    this->restored_vulkan_state_.insert(this->restored_vulkan_state_.end(), chunk.begin(), chunk.end());
                }

                this->direct_mappings_.clear();
                for (auto count = buffer.read<uint64_t>(); count > 0; --count)
                {
                    auto& mapping = this->direct_mappings_[buffer.read<uint64_t>()];
                    buffer.read(mapping.guest_address);
                    buffer.read(mapping.size);
                    buffer.read(mapping.device);
                    buffer.read(mapping.placed);
                }

                this->imported_memory_.clear();
                for (auto count = buffer.read<uint64_t>(); count > 0; --count)
                {
                    auto& imported = this->imported_memory_[buffer.read<uint64_t>()];
                    buffer.read(imported.guest_address);
                    buffer.read(imported.size);
                    buffer.read(imported.device);
                    buffer.read(imported.access_tracked);
                }

                this->surface_windows_.clear();
                for (auto count = buffer.read<uint64_t>(); count > 0; --count)
                {
                    const auto surface = buffer.read<uint64_t>();
                    this->surface_windows_[surface] = buffer.read<hwnd>();
                }

                this->observed_semaphores_.clear();
                for (auto count = buffer.read<uint64_t>(); count > 0; --count)
                {
                    auto& observed = this->observed_semaphores_[buffer.read<uint64_t>()];
                    buffer.read(observed.device);
                    buffer.read(observed.value);
                }

                buffer.read_map(this->pending_semaphore_waits_);

                // The guest's memory is the snapshot's by now, so a ring this device still had is not unmapped here
                // (prepare_for_state_restore unmapped it while its range was still the ring's).
                this->stop_bridge_thread();
                this->ring_.reset();
                this->restored_ring_ = {};
                buffer.read(this->restored_ring_.guest_address);
                buffer.read(this->restored_ring_.position);
                buffer.read(this->restored_ring_.sequence);
                buffer.read(this->restored_ring_.first_error);
                buffer.read(this->restored_ring_.failed_records);
            }

            // A restore unmaps the guest's memory and puts the snapshot's back, so the ring and the device memory mapped into
            // the guest are unmapped first, while their ranges are still theirs; the restored device maps its own
            // (restore_after_state_restore).
            void prepare_for_state_restore(windows_emulator& win_emu) override
            {
                this->release_command_ring();
                this->release_guest_mappings(win_emu);
            }

            // The Vulkan objects are re-created only once the guest memory imported memory aliases is back, and the
            // guest's mappings of device memory are put back at the addresses the guest holds. So is the command ring, empty
            // and where it had got to, since the guest keeps its own copy of the head.
            void restore_after_state_restore(windows_emulator& win_emu) override
            {
                this->emulator_ = &win_emu;
                if (const auto ring = std::exchange(this->restored_ring_, {});
                    ring.guest_address != 0 && !this->create_command_ring(win_emu, ring))
                {
                    throw std::runtime_error("[gpu-bridge] Restoring the command ring at its guest address failed");
                }

                if (this->restored_vulkan_state_.empty())
                {
                    return;
                }

                if (!is_gpu_bridge_disabled())
                {
                    this->vulkan_.load(win_emu.ui().vulkan_get_instance_proc_addr());
                }
                this->vulkan_.set_conserve_guest_address_space(win_emu.process.is_wow64_process);

                utils::buffer_deserializer buffer{this->restored_vulkan_state_};
                this->vulkan_.deserialize(
                    buffer,
                    vulkan_host::restore_callbacks{
                        .imported_host_pointer =
                            [&](const uint64_t memory) {
                                return reinterpret_cast<void*>(
                                    win_emu.memory.host_placement_address(this->imported_memory_.at(memory).guest_address));
                            },
                        .create_native_surface =
                            [&](const uint64_t surface, const uint64_t instance) {
                                uint64_t native_instance = 0;
                                if (!this->vulkan_.get_native_instance_handle(instance, native_instance))
                                {
                                    return uint64_t{0};
                                }
                                return win_emu.ui().create_vulkan_surface(this->surface_windows_.at(surface), native_instance);
                            },
                        .replay_commands =
                            [&](const uint64_t command_buffer, const std::span<const std::byte> commands,
                                const std::span<const int32_t> results, const bool invalidated) {
                                // An invalidated command buffer may only be reset or freed, so what it held is lost anyway.
                                if (!this->execute_recorded_commands(win_emu, commands, true, results).matches_expected && !invalidated)
                                {
                                    throw std::runtime_error("Re-recording Vulkan command buffer " + std::to_string(command_buffer) +
                                                             " failed");
                                }
                            },
                    });
                this->restored_vulkan_state_ = {};

                for (auto& imported : this->imported_memory_ | std::views::values)
                {
                    if (imported.access_tracked)
                    {
                        imported.access_tracked = win_emu.memory.track_access(imported.guest_address, static_cast<size_t>(imported.size));
                    }
                }

                // The restored guest memory was written without the guest, so no tracked write flushes it to the GPU.
                if (const auto flushed = this->vulkan_.flush_imported_memory(this->imported_ranges()); flushed != vk_success)
                {
                    throw std::runtime_error("[gpu-bridge] Cannot restore imported GPU memory: VkResult " + std::to_string(flushed));
                }

                for (auto& [memory, mapping] : this->direct_mappings_)
                {
                    void* host_ptr = nullptr;
                    if (mapping.placed)
                    {
                        if (!win_emu.memory.allocate_placed_host_memory_at(mapping.guest_address, static_cast<size_t>(mapping.size),
                                                                           memory_permission::read_write,
                                                                           this->placer(mapping.device, memory, host_ptr)))
                        {
                            throw std::runtime_error("Placing Vulkan memory " + std::to_string(memory) + " (" +
                                                     std::to_string(mapping.size) + " bytes) at its guest address failed");
                        }

                        mapping.host_ptr = host_ptr;
                        continue;
                    }

                    uint64_t host_size = 0;
                    constexpr uint64_t page = 0x1000;
                    if (this->vulkan_.map_memory(mapping.device, memory, host_ptr, host_size) != vk_success ||
                        ((host_size + page - 1) & ~(page - 1)) != mapping.size ||
                        !win_emu.memory.allocate_host_memory_at(mapping.guest_address, static_cast<size_t>(mapping.size), host_ptr,
                                                                memory_permission::read_write))
                    {
                        throw std::runtime_error("Restoring a Vulkan memory mapping at its guest address failed");
                    }

                    mapping.host_ptr = host_ptr;
                }

                std::erase_if(this->pending_semaphore_waits_, [&](const auto& entry) {
                    const auto* thread = win_emu.process.find_thread_by_id(entry.first);
                    return !thread || !thread->awaits_restored_host_condition;
                });
                for (const auto thread_id : this->pending_semaphore_waits_ | std::views::keys)
                {
                    this->start_semaphore_wait(win_emu, *win_emu.process.find_thread_by_id(thread_id));
                }
            }

          private:
            vulkan_host vulkan_{};

            // Shares vulkan_ between the calls, which hold the kernel lock, and the bridge thread, which runs the command
            // ring without it. Taken after the kernel lock.
            std::mutex bridge_mutex_{};

            static constexpr size_t ring_page = 0x1000;

            struct ring_memory_free
            {
                void operator()(std::byte* memory) const
                {
                    ::operator delete(memory, std::align_val_t{ring_page});
                }
            };

            // This handle's command ring (gpu_bridge::command_ring_header), once the shim has asked for it.
            struct command_ring
            {
                std::unique_ptr<std::byte, ring_memory_free> memory{};
                windows_emulator* emulator{}; // whose guest maps it
                uint64_t guest_address{};
                uint32_t tail{};     // what the header's tail says; changed only under bridge_mutex_
                uint32_t sequence{}; // the last record's sequence number
                bool stopped{};      // the guest published a head no writer of records can: no record runs any more

                gpu_bridge::command_ring_header& header() const
                {
                    return *reinterpret_cast<gpu_bridge::command_ring_header*>(this->memory.get());
                }

                std::byte* data() const
                {
                    return this->memory.get() + gpu_bridge::command_ring_data_offset;
                }
            };

            std::optional<command_ring> ring_{};

            struct saved_ring
            {
                uint64_t guest_address{};
                uint32_t position{};
                uint32_t sequence{};
                int32_t first_error{};
                uint32_t failed_records{};
            };

            saved_ring restored_ring_{};
            uint32_t ring_notified_head_{};

            // What the bridge thread ran, as IOCTL codes in ring order, for the analyzer: raised under the kernel lock.
            std::mutex ring_events_mutex_{};
            std::vector<uint32_t> ring_events_{};

            std::thread bridge_thread_{};
            std::mutex ring_wake_mutex_{};
            std::condition_variable ring_wake_{};
            bool ring_wake_pending_{};
            std::atomic_bool ring_stopping_{};

            NTSTATUS handle_create_command_ring(windows_emulator& win_emu, const io_device_context& context)
            {
                if (!this->ring_)
                {
                    this->create_command_ring(win_emu, {});
                }

                gpu_bridge::create_command_ring_response response{
                    .vk_result = vk_error_feature_not_present, .data_size = 0, .guest_address = 0};
                if (this->ring_)
                {
                    response = {.vk_result = vk_success, .data_size = command_ring_data_size, .guest_address = this->ring_->guest_address};
                }
                return write_output(win_emu, context, response);
            }

            // Maps a ring into the guest, anywhere for a new one and at its address when restoring one, empty at its position
            // with the failures not reported yet, and starts the bridge thread. False when the backend cannot map host memory
            // into the guest, the address is taken, or the host cannot start a thread (WebAssembly without threads).
            bool create_command_ring(windows_emulator& win_emu, const saved_ring& state)
            {
                std::unique_ptr<std::byte, ring_memory_free> memory{
                    static_cast<std::byte*>(::operator new(command_ring_size, std::align_val_t{ring_page}))};
                std::memset(memory.get(), 0, command_ring_size);

                uint64_t guest_address = 0;
                if (state.guest_address == 0)
                {
                    guest_address = win_emu.memory.allocate_host_memory(command_ring_size, memory.get(), memory_permission::read_write,
                                                                        win_emu.highest_user_address());
                }
                else if (win_emu.memory.allocate_host_memory_at(state.guest_address, command_ring_size, memory.get(),
                                                                memory_permission::read_write))
                {
                    guest_address = state.guest_address;
                }
                if (guest_address == 0)
                {
                    return false;
                }

                this->ring_.emplace(command_ring{.memory = std::move(memory),
                                                 .emulator = &win_emu,
                                                 .guest_address = guest_address,
                                                 .tail = state.position,
                                                 .sequence = state.sequence});
                auto& header = this->ring_->header();
                header.head = state.position;
                header.tail = state.position;
                header.first_error = state.first_error;
                header.failed_records = state.failed_records;
                this->ring_notified_head_ = state.position;
                try
                {
                    this->bridge_thread_ = std::thread([this, &win_emu] { this->bridge_thread_main(win_emu); });
                }
                catch (const std::system_error&)
                {
                    // Nothing would run the records: no ring, and the shim makes every call as before.
                    this->release_command_ring();
                    return false;
                }

                return true;
            }

            // Stops the bridge thread and unmaps the ring from the guest before its memory goes: the guest keeps the address,
            // and its writes there would reach freed host memory.
            void release_command_ring()
            {
                this->stop_bridge_thread();
                if (this->ring_)
                {
                    this->ring_->emulator->memory.release_memory(this->ring_->guest_address, command_ring_size);
                    this->ring_.reset();
                }
            }

            void stop_bridge_thread()
            {
                if (!this->bridge_thread_.joinable())
                {
                    return;
                }

                {
                    const std::scoped_lock wake(this->ring_wake_mutex_);
                    this->ring_stopping_ = true;
                }
                this->ring_wake_.notify_one();
                this->bridge_thread_.join();
                this->ring_stopping_ = false;
            }

            // Runs the records the guest queues, without the kernel lock and one per hold of bridge_mutex_, so a call waits
            // for one record at most. work() wakes it when the head moves; it also looks every millisecond.
            void bridge_thread_main(windows_emulator& win_emu)
            {
                auto& header = this->ring_->header();
                std::unique_lock wake(this->ring_wake_mutex_);
                while (!this->ring_stopping_)
                {
                    this->ring_wake_.wait_for(wake, std::chrono::milliseconds(1),
                                              [this] { return this->ring_wake_pending_ || this->ring_stopping_.load(); });
                    this->ring_wake_pending_ = false;
                    wake.unlock();

                    while (!this->ring_stopping_ &&
                           ring_word(header.tail).load(std::memory_order_acquire) != ring_word(header.head).load(std::memory_order_acquire))
                    {
                        const std::scoped_lock bridge(this->bridge_mutex_);
                        if (!this->run_ring_record(win_emu, true))
                        {
                            break;
                        }
                    }

                    wake.lock();
                }
            }

            // Runs the ring to its head under the kernel lock, for a call that answers as of every record before it. What the
            // bridge thread ran reaches the analyzer first, to keep ring order. Needs bridge_mutex_.
            void run_command_ring(windows_emulator& win_emu)
            {
                if (!this->ring_)
                {
                    return;
                }

                this->raise_ring_events(win_emu);
                while (this->run_ring_record(win_emu, false))
                {
                }
            }

            static bool queued_records_can_change_the_answer(const uint32_t io_control_code)
            {
                return io_control_code != gpu_bridge::ioctl_get_fence_status &&
                       io_control_code != gpu_bridge::ioctl_get_semaphore_counter_value &&
                       io_control_code != gpu_bridge::ioctl_wait_semaphores;
            }

            void raise_ring_events(windows_emulator& win_emu)
            {
                std::vector<uint32_t> codes{};
                {
                    const std::scoped_lock lock(this->ring_events_mutex_);
                    codes.swap(this->ring_events_);
                }

                for (const auto code : codes)
                {
                    win_emu.callbacks.on_ioctrl(*this, u"SogenGpu", code);
                }
            }

            // A record reaches the analyzer as the IOCTL it replaces: at once under the kernel lock, else through work().
            void ring_event(windows_emulator& win_emu, const bool by_bridge_thread, const uint32_t code)
            {
                if (!by_bridge_thread)
                {
                    win_emu.callbacks.on_ioctrl(*this, u"SogenGpu", code);
                    return;
                }

                const std::scoped_lock lock(this->ring_events_mutex_);
                this->ring_events_.push_back(code);
            }

            int32_t ring_first_error() const
            {
                return this->ring_ ? ring_word(this->ring_->header().first_error).load(std::memory_order_relaxed) : vk_success;
            }

            // The records whose call returns its result to the app, so whose failure the guest is told of at its next
            // submission; the others return nothing, or a result the shim ignored before it queued them.
            static bool ring_command_reports_result(const uint32_t command)
            {
                switch (static_cast<gpu_bridge::command>(command))
                {
                case gpu_bridge::command::record_commands:
                case gpu_bridge::command::reset_command_pool:
                case gpu_bridge::command::reset_descriptor_pool:
                    return true;
                default:
                    return false;
                }
            }

            void ring_failed(const int32_t result, const bool reported)
            {
                auto& header = this->ring_->header();
                if (reported)
                {
                    // The shim sets first_error back to 0 when it reports it (ring_error), so only a 0 is replaced.
                    int32_t none = vk_success;
                    ring_word(header.first_error).compare_exchange_strong(none, result, std::memory_order_relaxed);
                }
                ring_word(header.failed_records).fetch_add(1, std::memory_order_relaxed);
            }

            void advance_ring_tail(const uint32_t tail)
            {
                this->ring_->tail = tail;
                ring_word(this->ring_->header().tail).store(tail, std::memory_order_release);
            }

            // Runs the record at the ring's tail; false once the ring is empty. A record the guest cannot have written that way
            // (it runs past the ring's end or past what the head published) is dropped with everything up to the head, as one
            // failure. A head off the record boundary, which no writer of records publishes, stops the ring for good: the tail
            // never leaves the boundary, where a record header always fits before the end of the data. Needs bridge_mutex_.
            bool run_ring_record(windows_emulator& win_emu, const bool by_bridge_thread)
            {
                auto& ring = *this->ring_;
                if (ring.stopped)
                {
                    return false;
                }

                const uint32_t head = ring_word(ring.header().head).load(std::memory_order_acquire);
                const uint32_t pending = head - ring.tail;
                if (pending == 0)
                {
                    return false;
                }

                if (head % gpu_bridge::command_ring_alignment != 0)
                {
                    win_emu.log.error("[gpu-bridge] Command ring: head %u is off the record boundary (tail %u); no record runs any more\n",
                                      head, ring.tail);
                    this->ring_failed(vk_error_initialization_failed, true);
                    ring.stopped = true;
                    return false;
                }

                const uint32_t position = ring.tail & (command_ring_data_size - 1);
                const uint32_t contiguous = command_ring_data_size - position;
                gpu_bridge::command_ring_record record{};
                const bool header_fits = ring.tail % gpu_bridge::command_ring_alignment == 0 && contiguous >= sizeof(record) &&
                                         pending >= sizeof(record) && pending <= command_ring_data_size;
                if (header_fits)
                {
                    std::memcpy(&record, ring.data() + position, sizeof(record));
                }
                if (!header_fits || record.size > contiguous - sizeof(record) ||
                    gpu_bridge::command_ring_record_bytes(record.size) > pending)
                {
                    win_emu.log.error("[gpu-bridge] Command ring: malformed record at %u (head %u); dropping %u bytes\n", ring.tail, head,
                                      pending);
                    this->ring_failed(vk_error_initialization_failed, true);
                    this->advance_ring_tail(head);
                    return false;
                }

                if (record.command != gpu_bridge::command_ring_wrap)
                {
                    ++ring.sequence;
                    const auto payload = std::span<const std::byte>(ring.data() + position + sizeof(record), record.size);
                    const uint32_t code = gpu_bridge::make_ioctl(record.command);
                    this->ring_event(win_emu, by_bridge_thread, code);

                    const int32_t result = this->run_ring_command(win_emu, by_bridge_thread, record.command, payload);

                    if (result != vk_success)
                    {
                        win_emu.log.error("[gpu-bridge] Command ring: record %u (command 0x%X from thread %u) failed: VkResult %d\n",
                                          record.sequence, record.command, record.thread_id, result);
                        this->ring_failed(result, ring_command_reports_result(record.command));
                    }
                }

                this->advance_ring_tail(ring.tail + gpu_bridge::command_ring_record_bytes(record.size));
                return true;
            }

            template <typename Request, typename F>
            static int32_t run_ring_request(const std::span<const std::byte> payload, F&& run)
            {
                Request request{};
                if (payload.size() < sizeof(request))
                {
                    return vk_error_initialization_failed;
                }
                std::memcpy(&request, payload.data(), sizeof(request));
                return run(request);
            }

            // The calls a ring record replaces, run with the input their IOCTL would take. Needs bridge_mutex_.
            int32_t run_ring_command(windows_emulator& win_emu, const bool by_bridge_thread, const uint32_t command,
                                     const std::span<const std::byte> payload)
            {
                switch (static_cast<gpu_bridge::command>(command))
                {
                case gpu_bridge::command::update_descriptor_sets_batch:
                    if (payload.size() > max_descriptor_update_input_bytes)
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->apply_descriptor_update_batch(
                        win_emu, payload, [&](const uint32_t code) { this->ring_event(win_emu, by_bridge_thread, code); });
                case gpu_bridge::command::record_commands:
                    if (payload.size() > max_recorded_command_bytes)
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->execute_recorded_commands(win_emu, payload, true, std::nullopt).first_failure;
                case gpu_bridge::command::reset_query_pool:
                    return run_ring_request<gpu_bridge::reset_query_pool_request>(payload, [this](const auto& request) {
                        return this->vulkan_.reset_query_pool(request.device, request.query_pool, request.first_query, request.query_count);
                    });
                case gpu_bridge::command::reset_command_pool:
                    return run_ring_request<gpu_bridge::reset_command_pool_request>(payload, [this](const auto& request) {
                        return this->vulkan_.reset_command_pool(request.device, request.command_pool, request.flags);
                    });
                case gpu_bridge::command::reset_descriptor_pool:
                    return run_ring_request<gpu_bridge::reset_descriptor_pool_request>(payload, [this](const auto& request) {
                        return this->vulkan_.reset_descriptor_pool(request.device, request.descriptor_pool, request.flags);
                    });
                case gpu_bridge::command::destroy_image_view:
                    return run_ring_request<gpu_bridge::device_child_request>(payload, [this](const auto& request) {
                        this->vulkan_.destroy_image_view(request.device, request.object);
                        return vk_success;
                    });
                case gpu_bridge::command::destroy_buffer_view:
                    return run_ring_request<gpu_bridge::device_child_request>(payload, [this](const auto& request) {
                        this->vulkan_.destroy_buffer_view(request.device, request.object);
                        return vk_success;
                    });
                default:
                    return vk_error_initialization_failed;
                }
            }

            // Runs f with neither the kernel lock nor bridge_mutex_ held, for host calls that block (presents, waits). Both
            // are held again afterwards, the kernel lock first.
            template <typename F>
            decltype(auto) run_unlocked(windows_emulator& win_emu, F&& f)
            {
                this->bridge_mutex_.unlock();
                const auto relock = utils::finally([this] { this->bridge_mutex_.lock(); });
                return win_emu.run_without_kernel_lock(std::forward<F>(f));
            }

            std::unordered_map<uint64_t, hwnd> surface_windows_{};

            // VkDeviceMemory aliased directly into the guest address space (see handle_map_memory_direct),
            // keyed by memory object id, so unmap can release the guest range and the host mapping.
            struct direct_mapping
            {
                uint64_t guest_address{};
                uint64_t size{};
                uint64_t device{};
                void* host_ptr{};
                bool placed{};
            };

            std::unordered_map<uint64_t, direct_mapping> direct_mappings_{};

            struct imported_memory
            {
                uint64_t guest_address{};
                uint64_t size{};
                uint64_t device{};
                // Whether the backend tracks accesses to it, so that only parts the guest wrote are flushed and only parts it
                // accesses are invalidated.
                bool access_tracked{};
            };

            std::unordered_map<uint64_t, imported_memory> imported_memory_{};

            windows_emulator* emulator_{};

            struct observed_semaphore
            {
                uint64_t device{};
                uint64_t value{};
            };

            // The last counter value the guest read of each timeline semaphore, so that polling one only invalidates
            // imported memory when it shows new work completed.
            std::unordered_map<uint64_t, observed_semaphore> observed_semaphores_{};

            std::vector<std::byte> restored_vulkan_state_{};

            // A guest thread parked in vkWaitSemaphores while a host thread waits in the driver. A snapshot keeps the wait
            // with the time it had left, and restore_after_state_restore starts it again for the same thread.
            struct pending_semaphore_wait
            {
                io_device_context context;
                uint64_t device{};
                uint32_t flags{};
                std::vector<gpu_bridge::wait_semaphore_entry> entries{};
                uint64_t timeout{};
                std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};

                explicit pending_semaphore_wait(const io_device_context& wait_context)
                    : context(wait_context)
                {
                }

                explicit pending_semaphore_wait(utils::buffer_deserializer& buffer)
                    : context(buffer)
                {
                }

                uint64_t remaining_timeout() const
                {
                    if (this->timeout == UINT64_MAX)
                    {
                        return UINT64_MAX;
                    }

                    const auto elapsed =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - this->started);
                    return this->timeout - std::min(this->timeout, static_cast<uint64_t>(std::max<int64_t>(elapsed.count(), 0)));
                }

                void serialize(utils::buffer_serializer& buffer) const
                {
                    buffer.write(this->context);
                    buffer.write(this->device);
                    buffer.write(this->flags);
                    buffer.write_vector(this->entries);
                    buffer.write(this->remaining_timeout());
                }

                void deserialize(utils::buffer_deserializer& buffer)
                {
                    buffer.read(this->context);
                    buffer.read(this->device);
                    buffer.read(this->flags);
                    buffer.read_vector(this->entries);
                    buffer.read(this->timeout);
                }
            };

            // Keyed by the waiting thread's id.
            std::unordered_map<uint32_t, pending_semaphore_wait> pending_semaphore_waits_{};

            void start_semaphore_wait(windows_emulator& win_emu, emulator_thread& thread)
            {
                // The time the wait has left counts from here: the guest does not run while a snapshot is loaded.
                auto& pending = this->pending_semaphore_waits_.at(thread.id);
                pending.started = std::chrono::steady_clock::now();
                const auto wait = this->vulkan_.wait_semaphores_async(pending.device, pending.flags, pending.entries.data(),
                                                                      static_cast<uint32_t>(pending.entries.size()), pending.timeout,
                                                                      [&win_emu] { win_emu.credit_idle_wakeup(); });
                thread.await_host_condition = [this, &win_emu, thread_id = thread.id, wait]() {
                    const int32_t result = wait->load(std::memory_order_acquire);
                    if (result == vulkan_host::semaphore_wait_pending)
                    {
                        return false;
                    }
                    if (result == vk_success)
                    {
                        // This runs from the scheduler, outside io_control, while the bridge thread may run records.
                        const std::scoped_lock bridge(this->bridge_mutex_);
                        this->invalidate_imported_memory(win_emu);
                    }

                    // Propagate the real result so an error (e.g. device loss) reaches the guest instead of hanging.
                    if (const auto finished = this->pending_semaphore_waits_.extract(thread_id); !finished.empty())
                    {
                        write_output(win_emu, finished.mapped().context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
                    }
                    return true;
                };
            }

            int32_t flush_imported_memory(windows_emulator& win_emu)
            {
                std::vector<vulkan_host::memory_range> ranges{};
                for (const auto& [memory, imported] : this->imported_memory_)
                {
                    if (!imported.access_tracked)
                    {
                        ranges.push_back({.memory = memory, .offset = 0, .size = imported.size});
                        continue;
                    }

                    win_emu.memory.take_written_ranges(
                        imported.guest_address, static_cast<size_t>(imported.size), [&](const uint64_t address, const size_t size) {
                            ranges.push_back({.memory = memory, .offset = address - imported.guest_address, .size = size});
                        });
                }

                return ranges.empty() ? vk_success : this->vulkan_.flush_imported_memory(ranges);
            }

            void invalidate_imported_memory(windows_emulator& win_emu)
            {
                std::vector<vulkan_host::memory_range> untracked{};
                for (const auto& [memory, imported] : this->imported_memory_)
                {
                    if (imported.access_tracked)
                    {
                        win_emu.memory.invalidate_cache_on_access(imported.guest_address, static_cast<size_t>(imported.size));
                    }
                    else
                    {
                        untracked.push_back({.memory = memory, .offset = 0, .size = imported.size});
                    }
                }

                if (!untracked.empty())
                {
                    // Invalidating a range the guest wrote without flushing it first leaves its contents undefined.
                    this->vulkan_.flush_imported_memory(untracked);
                    this->vulkan_.invalidate_imported_memory(untracked);
                }
            }

            // A fence or semaphore poll runs without bridge_mutex_ (see io_control), yet the imported memory it invalidates is
            // shared with the bridge thread.
            void invalidate_imported_memory_after_poll(windows_emulator& win_emu)
            {
                const std::scoped_lock bridge(this->bridge_mutex_);
                this->invalidate_imported_memory(win_emu);
            }

            template <typename Predicate>
            void release_imported_memory(windows_emulator& win_emu, const Predicate& released)
            {
                for (auto it = this->imported_memory_.begin(); it != this->imported_memory_.end();)
                {
                    if (!released(it->second))
                    {
                        ++it;
                        continue;
                    }

                    win_emu.memory.release_memory(it->second.guest_address, static_cast<size_t>(it->second.size));
                    it = this->imported_memory_.erase(it);
                }
            }

            // A device may use the guest memory imported into it until it is destroyed, so that memory goes after its device.
            void release_guest_mappings(windows_emulator& win_emu)
            {
                for (const auto& [memory, mapping] : this->direct_mappings_)
                {
                    this->release_direct_mapping(win_emu, memory, mapping);
                }
                this->direct_mappings_.clear();

                for (const auto& imported : this->imported_memory_ | std::views::values)
                {
                    this->vulkan_.destroy_device(imported.device);
                }
                this->release_imported_memory(win_emu, [](const imported_memory&) { return true; });
            }

            // Before the host GPU reads guest-produced data, make the guest's writes to every directly-aliased
            // buffer visible. On backends that alias host memory non-coherently (KVM: guest writes are
            // write-back cached while the GPU may read write-combined memory) this evicts the CPU cache for the
            // aliased ranges; on coherent backends it is a no-op skipped by the capability check.
            void flush_aliased_memory_for_device(windows_emulator& win_emu) const
            {
                if (win_emu.memory.host_memory_aliasing_is_coherent())
                {
                    return;
                }

                for (const auto& [id, mapping] : this->direct_mappings_)
                {
                    if (mapping.host_ptr != nullptr && mapping.size != 0)
                    {
                        win_emu.memory.flush_host_memory_cache(mapping.host_ptr, static_cast<size_t>(mapping.size));
                    }
                }
            }

            static void set_information(const io_device_context& context, const ULONG bytes)
            {
                if (context.io_status_block)
                {
                    context.io_status_block.access([&](IO_STATUS_BLOCK<EmulatorTraits<Emu64>>& block) { block.Information = bytes; });
                }
            }

            // Reads a fixed-size request struct from the guest input buffer.
            template <typename Request>
            static bool read_input(windows_emulator& win_emu, const io_device_context& context, Request& out)
            {
                if (!context.input_buffer || context.input_buffer_length < sizeof(Request))
                {
                    return false;
                }
                out = emulator_object<Request>{win_emu.emu(), context.input_buffer}.read();
                return true;
            }

            // Reads `count` trailing elements of type T from the input buffer starting at `offset` (just
            // past a fixed header), bounded by the buffer length. Returns false on a malformed/too-short
            // buffer.
            template <typename T>
            static bool read_trailing_array(windows_emulator& win_emu, const io_device_context& context, size_t offset, uint32_t count,
                                            std::vector<T>& out)
            {
                out.clear();
                if (count == 0)
                {
                    return true;
                }
                // Validate the buffer holds the bytes before allocating, so a malformed request with a
                // huge count can't force a large allocation. Subtraction avoids offset+bytes overflow.
                const size_t bytes = static_cast<size_t>(count) * sizeof(T);
                if (!context.input_buffer || context.input_buffer_length < offset || context.input_buffer_length - offset < bytes)
                {
                    return false;
                }
                out.assign(count, T{});
                win_emu.emu().read_memory(context.input_buffer + offset, out.data(), bytes);
                return true;
            }

            static bool read_mutable_descriptor_types(windows_emulator& win_emu, const io_device_context& context, const size_t offset,
                                                      const gpu_bridge::mutable_descriptor_type_lists& header,
                                                      std::vector<vulkan_host::mutable_descriptor_type_list>& out)
            {
                std::vector<uint32_t> type_counts;
                std::vector<uint32_t> types;
                if (!read_trailing_array(win_emu, context, offset, header.list_count, type_counts) ||
                    !read_trailing_array(win_emu, context, offset + type_counts.size() * sizeof(uint32_t), header.type_count, types))
                {
                    return false;
                }

                out.clear();
                out.reserve(type_counts.size());
                auto next = types.begin();
                for (const uint32_t count : type_counts)
                {
                    if (count > static_cast<size_t>(types.end() - next))
                    {
                        return false;
                    }
                    out.emplace_back(next, next + count);
                    next += count;
                }
                return next == types.end();
            }

            // Writes a fixed-size response struct to the guest output buffer and records its size.
            template <typename Response>
            static NTSTATUS write_output(windows_emulator& win_emu, const io_device_context& context, const Response& response)
            {
                if (!context.output_buffer || context.output_buffer_length < sizeof(Response))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }
                emulator_object<Response>{win_emu.emu(), context.output_buffer}.write(response);
                set_information(context, static_cast<ULONG>(sizeof(Response)));
                return STATUS_SUCCESS;
            }

            static NTSTATUS handle_get_version(windows_emulator& win_emu, const io_device_context& context)
            {
                constexpr auto response_size = static_cast<ULONG>(sizeof(gpu_bridge::version_response));

                if (!context.output_buffer || context.output_buffer_length < response_size)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                constexpr gpu_bridge::version_response response{
                    .magic = gpu_bridge::protocol_magic,
                    .version = gpu_bridge::protocol_version,
                };

                emulator_object<gpu_bridge::version_response>{win_emu.emu(), context.output_buffer}.write(response);
                set_information(context, response_size);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_instance(windows_emulator& win_emu, const io_device_context& context)
            {
                constexpr auto response_size = static_cast<ULONG>(sizeof(gpu_bridge::create_instance_response));

                if (!context.output_buffer || context.output_buffer_length < response_size)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                uint64_t instance = gpu_bridge::null_object;
                std::vector<std::string> extensions{};
                if (!is_gpu_bridge_disabled())
                {
                    auto& ui = win_emu.ui();
                    extensions = this->run_unlocked(win_emu, [&ui] { return ui.vulkan_instance_extensions(); });
                }
                const int32_t result = this->vulkan_.create_instance(extensions, instance);

                const gpu_bridge::create_instance_response response{
                    .vk_result = result,
                    .reserved = 0,
                    .instance = instance,
                };

                emulator_object<gpu_bridge::create_instance_response>{win_emu.emu(), context.output_buffer}.write(response);
                set_information(context, response_size);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_destroy_instance(windows_emulator& win_emu, const io_device_context& context)
            {
                if (!context.input_buffer || context.input_buffer_length < sizeof(gpu_bridge::destroy_instance_request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto request = emulator_object<gpu_bridge::destroy_instance_request>{win_emu.emu(), context.input_buffer}.read();

                // destroy_instance internally tears down all devices for this instance via erase_device,
                // which frees Vulkan memory without consulting direct_mappings_. Release all guest VA
                // aliases first to prevent stale mappings to freed host pages.
                for (auto it = this->direct_mappings_.begin(); it != this->direct_mappings_.end();)
                {
                    this->release_direct_mapping(win_emu, it->first, it->second);
                    it = this->direct_mappings_.erase(it);
                }

                this->vulkan_.destroy_instance(request.instance);
                this->release_imported_memory(win_emu,
                                              [&](const imported_memory& memory) { return !this->vulkan_.has_device(memory.device); });
                std::erase_if(this->observed_semaphores_,
                              [&](const auto& entry) { return !this->vulkan_.has_device(entry.second.device); });
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_enumerate_physical_devices(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::enumerate_physical_devices_request;
                using response_t = gpu_bridge::enumerate_physical_devices_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();

                const auto array_capacity = static_cast<uint32_t>(
                    std::min<uint64_t>((context.output_buffer_length - sizeof(response_t)) / sizeof(gpu_bridge::object_id),
                                       max_array_readback_bytes / sizeof(gpu_bridge::object_id)));
                const auto max_count = std::min(request.max_count, array_capacity);

                std::vector<uint64_t> ids(max_count);
                uint32_t count = 0;
                const int32_t result = this->vulkan_.enumerate_physical_devices(request.instance, std::span{ids}, count);

                const response_t response{
                    .vk_result = result,
                    .count = count,
                };
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);

                const auto written = std::min(count, max_count);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), ids.data(),
                                               written * sizeof(gpu_bridge::object_id));
                }

                set_information(context, static_cast<ULONG>(sizeof(response_t) + written * sizeof(gpu_bridge::object_id)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_physical_device_properties_request;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length == 0)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();

                std::vector<std::byte> properties(std::min<size_t>(context.output_buffer_length, max_readback_bytes));
                const int32_t result = this->vulkan_.get_physical_device_properties(request.physical_device, properties.data(),
                                                                                    properties.size(), win_emu.process.is_wow64_process);
                if (result != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                win_emu.emu().write_memory(context.output_buffer, properties.data(), properties.size());
                set_information(context, static_cast<ULONG>(properties.size()));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_queue_family_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_queue_family_properties_request;
                using response_t = gpu_bridge::get_queue_family_properties_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const auto array_bytes = std::min<size_t>(context.output_buffer_length - sizeof(response_t), max_array_readback_bytes);

                std::vector<std::byte> properties(array_bytes);
                uint32_t count = 0;
                const int32_t result = this->vulkan_.get_queue_family_properties(
                    request.physical_device, request.query_ownership_transfer != 0, properties.data(), properties.size(), count);
                if (result != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const response_t response{.count = count, .reserved = 0};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);

                if (array_bytes > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), properties.data(), array_bytes);
                }

                set_information(context, static_cast<ULONG>(sizeof(response_t) + array_bytes));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_enumerate_device_extension_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::enumerate_device_extension_properties_request;
                using response_t = gpu_bridge::enumerate_device_extension_properties_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const auto array_bytes = std::min<size_t>(context.output_buffer_length - sizeof(response_t), max_array_readback_bytes);

                std::vector<std::byte> properties(array_bytes);
                uint32_t count = 0;
                const int32_t result = this->vulkan_.enumerate_device_extension_properties(request.physical_device, properties.data(),
                                                                                           properties.size(), count);

                const response_t response{.vk_result = result, .count = count};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);

                if (array_bytes > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), properties.data(), array_bytes);
                }

                set_information(context, static_cast<ULONG>(sizeof(response_t) + array_bytes));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_cooperative_matrix_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::physical_device_enumeration_request;
                using response_t = gpu_bridge::physical_device_enumeration_response;
                using entry_t = gpu_bridge::cooperative_matrix_property;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const uint32_t capacity = static_cast<uint32_t>(std::min<size_t>(
                    (context.output_buffer_length - sizeof(response_t)) / sizeof(entry_t), max_array_readback_bytes / sizeof(entry_t)));
                const uint32_t max_count = std::min(request.max_count, capacity);
                std::vector<entry_t> entries(max_count);

                uint32_t count = 0;
                const int32_t result = this->vulkan_.get_physical_device_cooperative_matrix_properties(
                    request.physical_device, entries.data(), entries.size() * sizeof(entry_t), max_count, request.has_entries != 0, count);

                const response_t response{.vk_result = result, .count = count};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                const uint32_t written = std::min(count, max_count);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), entries.data(),
                                               static_cast<size_t>(written) * sizeof(entry_t));
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + static_cast<size_t>(written) * sizeof(entry_t)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_fragment_shading_rates(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::physical_device_enumeration_request;
                using response_t = gpu_bridge::physical_device_enumeration_response;
                using entry_t = gpu_bridge::fragment_shading_rate;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const uint32_t capacity = static_cast<uint32_t>(std::min<size_t>(
                    (context.output_buffer_length - sizeof(response_t)) / sizeof(entry_t), max_array_readback_bytes / sizeof(entry_t)));
                const uint32_t max_count = std::min(request.max_count, capacity);
                std::vector<entry_t> entries(max_count);

                uint32_t count = 0;
                const int32_t result = this->vulkan_.get_physical_device_fragment_shading_rates(
                    request.physical_device, entries.data(), entries.size() * sizeof(entry_t), max_count, request.has_entries != 0, count);

                const response_t response{.vk_result = result, .count = count};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                const uint32_t written = std::min(count, max_count);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), entries.data(),
                                               static_cast<size_t>(written) * sizeof(entry_t));
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + static_cast<size_t>(written) * sizeof(entry_t)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_calibrateable_time_domains(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::physical_device_enumeration_request;
                using response_t = gpu_bridge::physical_device_enumeration_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const uint32_t capacity = static_cast<uint32_t>(std::min<size_t>(
                    (context.output_buffer_length - sizeof(response_t)) / sizeof(uint32_t), max_array_readback_bytes / sizeof(uint32_t)));
                const uint32_t max_count = std::min(request.max_count, capacity);
                std::vector<uint32_t> domains(max_count);

                uint32_t count = 0;
                const int32_t result = this->vulkan_.get_physical_device_calibrateable_time_domains(
                    request.physical_device, domains, max_count, request.has_entries != 0, count);

                const response_t response{.vk_result = result, .count = count};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                const uint32_t written = std::min(count, max_count);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), domains.data(),
                                               static_cast<size_t>(written) * sizeof(uint32_t));
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + static_cast<size_t>(written) * sizeof(uint32_t)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_calibrated_timestamps(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_calibrated_timestamps_request;
                using response_t = gpu_bridge::get_calibrated_timestamps_response;

                request_t request{};
                if (!read_input(win_emu, context, request) || request.timestamp_count == 0 ||
                    request.timestamp_count > max_array_readback_bytes / sizeof(uint64_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<uint32_t> time_domains;
                if (!read_trailing_array(win_emu, context, sizeof(request), request.timestamp_count, time_domains))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const size_t output_size = sizeof(response_t) + static_cast<size_t>(request.timestamp_count) * sizeof(uint64_t);
                if (!context.output_buffer || context.output_buffer_length < output_size)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                std::vector<uint64_t> timestamps(request.timestamp_count);
                uint64_t max_deviation = 0;
                const int32_t result = this->vulkan_.get_calibrated_timestamps(request.device, time_domains, timestamps, max_deviation);
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(
                    response_t{.vk_result = result, .reserved = 0, .max_deviation = max_deviation});
                if (!timestamps.empty())
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), timestamps.data(),
                                               timestamps.size() * sizeof(uint64_t));
                }
                set_information(context, static_cast<ULONG>(output_size));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_features2(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_physical_device_features2_request;
                using response_t = gpu_bridge::get_physical_device_features2_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();

                const auto records_bytes = context.input_buffer_length - static_cast<uint32_t>(sizeof(request_t));
                std::vector<std::byte> records(records_bytes);
                if (records_bytes > 0)
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), records.data(), records_bytes);
                }

                std::vector<std::byte> blob;
                const int32_t result = this->vulkan_.get_physical_device_features2(
                    request.physical_device, records.data(), records.size(), request.struct_count, win_emu.spoofs_gpu_features(), blob);

                const response_t response{.vk_result = result, .struct_count = request.struct_count};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);

                const auto avail = context.output_buffer_length - static_cast<uint32_t>(sizeof(response_t));
                const auto to_write = static_cast<uint32_t>(blob.size() < avail ? blob.size() : avail);
                if (to_write > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), blob.data(), to_write);
                }

                set_information(context, static_cast<ULONG>(sizeof(response_t) + to_write));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_properties2(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_physical_device_properties2_request;
                using response_t = gpu_bridge::get_physical_device_properties2_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();

                const auto records_bytes = context.input_buffer_length - static_cast<uint32_t>(sizeof(request_t));
                std::vector<std::byte> records(records_bytes);
                if (records_bytes > 0)
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), records.data(), records_bytes);
                }

                std::vector<std::byte> blob;
                const int32_t result = this->vulkan_.get_physical_device_properties2(request.physical_device, records.data(),
                                                                                     records.size(), request.struct_count, blob);

                const response_t response{.vk_result = result, .struct_count = request.struct_count};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);

                const auto avail = context.output_buffer_length - static_cast<uint32_t>(sizeof(response_t));
                const auto to_write = static_cast<uint32_t>(blob.size() < avail ? blob.size() : avail);
                if (to_write > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), blob.data(), to_write);
                }

                set_information(context, static_cast<ULONG>(sizeof(response_t) + to_write));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_device(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_device_request;
                using response_t = gpu_bridge::create_device_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();

                // Read the trailing [queue entries][extension names][feature records] blobs.
                const auto trailing = context.input_buffer_length - static_cast<uint32_t>(sizeof(request_t));
                std::vector<std::byte> blob(trailing);
                if (trailing > 0)
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), blob.data(), trailing);
                }

                const size_t queue_bytes = static_cast<size_t>(request.queue_create_count) * sizeof(gpu_bridge::device_queue_create_entry);

                std::vector<gpu_bridge::device_queue_create_entry> queue_entries;
                const std::byte* extension_blob = nullptr;
                const std::byte* feature_blob = nullptr;
                uint32_t extension_count = 0;
                uint32_t feature_struct_count = 0;
                size_t extension_blob_size = 0;
                size_t feature_blob_size = 0;
                if (queue_bytes + static_cast<size_t>(request.extension_blob_size) + request.feature_blob_size <= blob.size())
                {
                    queue_entries.resize(request.queue_create_count);
                    if (queue_bytes > 0)
                    {
                        std::memcpy(queue_entries.data(), blob.data(), queue_bytes);
                    }
                    extension_blob = blob.data() + queue_bytes;
                    extension_blob_size = request.extension_blob_size;
                    extension_count = request.extension_count;
                    feature_blob = blob.data() + queue_bytes + request.extension_blob_size;
                    feature_blob_size = request.feature_blob_size;
                    feature_struct_count = request.feature_struct_count;
                }

                uint64_t device = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_device(
                    request.physical_device, queue_entries.data(), queue_entries.size(), extension_blob, extension_blob_size,
                    extension_count, feature_blob, feature_blob_size, feature_struct_count, win_emu.spoofs_gpu_features(), device);

                const response_t response{
                    .vk_result = result,
                    .reserved = 0,
                    .device = device,
                };
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                set_information(context, static_cast<ULONG>(sizeof(response_t)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_device_queue(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_device_queue_request;
                using response_t = gpu_bridge::get_device_queue_response;

                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();

                uint64_t queue = gpu_bridge::null_object;
                this->vulkan_.get_device_queue(request.device, request.queue_family_index, request.queue_index, queue);

                const response_t response{.queue = queue};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                set_information(context, static_cast<ULONG>(sizeof(response_t)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_destroy_device(windows_emulator& win_emu, const io_device_context& context)
            {
                if (!context.input_buffer || context.input_buffer_length < sizeof(gpu_bridge::destroy_device_request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto request = emulator_object<gpu_bridge::destroy_device_request>{win_emu.emu(), context.input_buffer}.read();

                for (auto it = this->direct_mappings_.begin(); it != this->direct_mappings_.end();)
                {
                    if (it->second.device != request.device)
                    {
                        ++it;
                        continue;
                    }

                    this->release_direct_mapping(win_emu, it->first, it->second);
                    it = this->direct_mappings_.erase(it);
                }

                this->vulkan_.destroy_device(request.device);
                this->release_imported_memory(win_emu, [&](const imported_memory& memory) { return memory.device == request.device; });
                std::erase_if(this->observed_semaphores_, [&](const auto& entry) { return entry.second.device == request.device; });
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_command_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_command_pool_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t pool = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_command_pool(request.device, request.queue_family_index, request.flags, pool);
                return write_output(win_emu, context,
                                    gpu_bridge::create_command_pool_response{.vk_result = result, .reserved = 0, .command_pool = pool});
            }

            NTSTATUS handle_destroy_command_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_command_pool_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_command_pool(request.device, request.command_pool);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_allocate_command_buffer(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::allocate_command_buffer_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t command_buffer = gpu_bridge::null_object;
                const int32_t result =
                    this->vulkan_.allocate_command_buffer(request.device, request.command_pool, request.level, command_buffer);
                return write_output(
                    win_emu, context,
                    gpu_bridge::allocate_command_buffer_response{.vk_result = result, .reserved = 0, .command_buffer = command_buffer});
            }

            NTSTATUS handle_free_command_buffer(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::free_command_buffer_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.free_command_buffer(request.device, request.command_pool, request.command_buffer);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_fence(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_fence_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t fence = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_fence(request.device, request.flags, fence);
                return write_output(win_emu, context,
                                    gpu_bridge::create_fence_response{.vk_result = result, .reserved = 0, .fence = fence});
            }

            NTSTATUS handle_destroy_fence(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_fence_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_fence(request.device, request.fence);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_event(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_event_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t event = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_event(request.device, request.flags, event);
                return write_output(win_emu, context,
                                    gpu_bridge::create_event_response{.vk_result = result, .reserved = 0, .event = event});
            }

            NTSTATUS handle_destroy_event(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_event_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_event(request.device, request.event);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_event_status(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_event_status_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.get_event_status(request.event);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_set_event(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::event_op_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.set_event(request.device, request.event);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_reset_event(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::event_op_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.reset_event(request.device, request.event);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_create_semaphore(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_semaphore_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t semaphore = gpu_bridge::null_object;
                const int32_t result =
                    this->vulkan_.create_semaphore(request.device, request.flags, request.semaphore_type, request.initial_value, semaphore);
                return write_output(win_emu, context,
                                    gpu_bridge::create_semaphore_response{.vk_result = result, .reserved = 0, .semaphore = semaphore});
            }

            NTSTATUS handle_destroy_semaphore(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_semaphore_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_semaphore(request.device, request.semaphore);
                this->observed_semaphores_.erase(request.semaphore);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_semaphore_counter_value(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_semaphore_counter_value_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t value = 0;
                const int32_t result = this->vulkan_.get_semaphore_counter_value(request.device, request.semaphore, value);
                if (result == vk_success)
                {
                    auto& observed = this->observed_semaphores_[request.semaphore];
                    if (value > observed.value)
                    {
                        observed = {.device = request.device, .value = value};
                        this->invalidate_imported_memory_after_poll(win_emu);
                    }
                }
                return write_output(win_emu, context,
                                    gpu_bridge::get_semaphore_counter_value_response{.vk_result = result, .reserved = 0, .value = value});
            }

            NTSTATUS handle_signal_semaphore(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::signal_semaphore_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.signal_semaphore(request.device, request.semaphore, request.value);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_wait_semaphores(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::wait_semaphores_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<gpu_bridge::wait_semaphore_entry> entries;
                if (!read_trailing_array(win_emu, context, sizeof(request), request.semaphore_count, entries))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                constexpr int32_t vk_timeout = 2;

                const auto device = request.device;
                const auto flags = request.flags;
                const auto count = request.semaphore_count;

                const int32_t poll = this->vulkan_.wait_semaphores(device, flags, entries.data(), count, 0);

                // Signaled, errored, or a poll with no time to wait: answer now.
                if (poll != vk_timeout || request.timeout == 0)
                {
                    if (poll == vk_success)
                    {
                        this->invalidate_imported_memory_after_poll(win_emu);
                    }
                    return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = poll, .reserved = 0});
                }

                // Not signaled yet: waiting here would hold the kernel lock and freeze every vCPU until the GPU is done.
                // A host thread waits in the driver instead, up to the timeout, and wakes an idle vCPU to run this one
                // again once the wait ends.
                const auto out_status = write_output(win_emu, context, gpu_bridge::result_response{.vk_result = vk_success, .reserved = 0});
                if (out_status != STATUS_SUCCESS)
                {
                    return out_status;
                }

                pending_semaphore_wait pending{context};
                pending.device = device;
                pending.flags = flags;
                pending.entries = std::move(entries);
                pending.timeout = request.timeout;

                auto& thread = context.thread();
                this->pending_semaphore_waits_.insert_or_assign(thread.id, std::move(pending));
                this->start_semaphore_wait(win_emu, thread);
                win_emu.yield_thread(*context.vcpu, false);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_buffer_device_address(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_buffer_device_address_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const uint64_t address = this->vulkan_.get_buffer_device_address(request.device, request.buffer);
                return write_output(win_emu, context, gpu_bridge::get_buffer_device_address_response{.address = address});
            }

            NTSTATUS handle_get_physical_device_format_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_physical_device_format_properties_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint32_t linear = 0;
                uint32_t optimal = 0;
                uint32_t buffer = 0;
                this->vulkan_.get_physical_device_format_properties(request.physical_device, request.format, linear, optimal, buffer);
                return write_output(
                    win_emu, context,
                    gpu_bridge::get_physical_device_format_properties_response{
                        .linear_tiling_features = linear, .optimal_tiling_features = optimal, .buffer_features = buffer, .reserved = 0});
            }

            NTSTATUS handle_queue_submit2(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::queue_submit2_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const size_t wait_offset = sizeof(request);
                const size_t cmd_offset =
                    wait_offset + static_cast<size_t>(request.wait_count) * sizeof(gpu_bridge::submit2_semaphore_entry);
                const size_t signal_offset = cmd_offset + static_cast<size_t>(request.command_buffer_count) * sizeof(uint64_t);

                std::vector<gpu_bridge::submit2_semaphore_entry> waits;
                std::vector<uint64_t> command_buffers;
                std::vector<gpu_bridge::submit2_semaphore_entry> signals;
                if (!read_trailing_array(win_emu, context, wait_offset, request.wait_count, waits) ||
                    !read_trailing_array(win_emu, context, cmd_offset, request.command_buffer_count, command_buffers) ||
                    !read_trailing_array(win_emu, context, signal_offset, request.signal_count, signals))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->flush_aliased_memory_for_device(win_emu);
                this->flush_imported_memory(win_emu);

                const int32_t result = this->vulkan_.queue_submit2(request.queue, request.fence, waits.data(), request.wait_count,
                                                                   command_buffers.data(), request.command_buffer_count, signals.data(),
                                                                   request.signal_count, this->rerecorder(win_emu));
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_create_pipeline_cache(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_pipeline_cache_request;
                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const size_t available = context.input_buffer_length - sizeof(request_t);
                if (request.initial_data_size > available || request.initial_data_size > max_array_readback_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<uint8_t> initial_data(request.initial_data_size);
                if (!initial_data.empty())
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), initial_data.data(), initial_data.size());
                }

                uint64_t cache = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_pipeline_cache(request.device, request.flags, initial_data, cache);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = cache});
            }

            NTSTATUS handle_destroy_pipeline_cache(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_pipeline_cache(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_pipeline_cache_data(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_pipeline_cache_data_request;
                using response_t = gpu_bridge::get_pipeline_cache_data_response;
                if (!context.input_buffer || context.input_buffer_length < sizeof(request_t))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto request = emulator_object<request_t>{win_emu.emu(), context.input_buffer}.read();
                const size_t capacity = std::min<size_t>(context.output_buffer_length - sizeof(response_t), max_array_readback_bytes);
                const auto requested = static_cast<size_t>(std::min<uint64_t>(request.max_data_size, capacity));
                std::vector<std::byte> data(requested);

                size_t data_size = 0;
                const int32_t result =
                    this->vulkan_.get_pipeline_cache_data(request.device, request.pipeline_cache, data.empty() ? nullptr : data.data(),
                                                          data.size(), request.has_data != 0, data_size);

                const response_t response{.vk_result = result, .reserved = 0, .data_size = data_size};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                const size_t written = std::min(data_size, data.size());
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), data.data(), written);
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + written));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_merge_pipeline_caches(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::merge_pipeline_caches_request;
                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<uint64_t> sources;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.source_count, sources))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const int32_t result = this->vulkan_.merge_pipeline_caches(request.device, request.destination_cache, sources);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_create_compute_pipeline(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_compute_pipeline_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (request.shader.identifier_size > gpu_bridge::max_shader_module_identifier_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const uint32_t identifier_size = request.shader.identifier_size;
                const vulkan_host::shader_stage_source shader{
                    .module = request.shader.module,
                    .identifier = std::span<const uint8_t>{request.shader.identifier.data(), identifier_size},
                };

                uint64_t pipeline = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_compute_pipeline(request.device, request.pipeline_cache,
                                                                             request.pipeline_layout, shader, request.flags, pipeline);
                return write_output(win_emu, context,
                                    gpu_bridge::create_compute_pipeline_response{.vk_result = result, .reserved = 0, .pipeline = pipeline});
            }

            NTSTATUS handle_reset_fence(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::reset_fence_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.reset_fence(request.device, request.fence);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_get_fence_status(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_fence_status_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.get_fence_status(request.fence);
                if (result == vk_success)
                {
                    this->invalidate_imported_memory_after_poll(win_emu);
                }
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_queue_submit(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::queue_submit_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const size_t wait_offset = sizeof(request);
                const size_t cmd_offset =
                    wait_offset + static_cast<size_t>(request.wait_count) * sizeof(gpu_bridge::submit_semaphore_entry);
                const size_t signal_offset = cmd_offset + static_cast<size_t>(request.command_buffer_count) * sizeof(uint64_t);
                std::vector<gpu_bridge::submit_semaphore_entry> waits;
                std::vector<uint64_t> command_buffers;
                std::vector<gpu_bridge::submit_semaphore_entry> signals;
                if (!read_trailing_array(win_emu, context, wait_offset, request.wait_count, waits) ||
                    !read_trailing_array(win_emu, context, cmd_offset, request.command_buffer_count, command_buffers) ||
                    !read_trailing_array(win_emu, context, signal_offset, request.signal_count, signals))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->flush_aliased_memory_for_device(win_emu);
                this->flush_imported_memory(win_emu);

                const int32_t result = this->vulkan_.queue_submit(
                    request.queue, request.fence, waits.data(), request.wait_count, command_buffers.data(), request.command_buffer_count,
                    signals.data(), request.signal_count, request.has_timeline_info != 0, this->rerecorder(win_emu));
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_queue_wait_idle(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::queue_wait_idle_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.queue_wait_idle(request.queue);
                this->invalidate_imported_memory(win_emu);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_device_wait_idle(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_wait_idle_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.device_wait_idle(request.device);
                this->invalidate_imported_memory(win_emu);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_reset_command_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::reset_command_pool_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.reset_command_pool(request.device, request.command_pool, request.flags);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_reset_command_buffer(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::reset_command_buffer_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.reset_command_buffer(request.command_buffer, request.flags);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_get_physical_device_memory_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_physical_device_memory_properties_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length == 0)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                std::vector<std::byte> properties(std::min<size_t>(context.output_buffer_length, max_readback_bytes));
                const int32_t result =
                    this->vulkan_.get_physical_device_memory_properties(request.physical_device, properties.data(), properties.size());
                if (result != 0)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                win_emu.emu().write_memory(context.output_buffer, properties.data(), properties.size());
                set_information(context, static_cast<ULONG>(properties.size()));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_physical_device_memory_budget(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_physical_device_memory_budget_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                gpu_bridge::get_physical_device_memory_budget_response response{};
                uint32_t heap_count = 0;
                response.vk_result =
                    this->vulkan_.get_physical_device_memory_budget(request.physical_device, response.heap_budget.data(),
                                                                    response.heap_usage.data(), gpu_bridge::max_memory_heaps, heap_count);
                response.heap_count = heap_count;
                return write_output(win_emu, context, response);
            }

            NTSTATUS handle_get_device_memory_commitment(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_device_memory_commitment_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t committed = 0;
                const int32_t result = this->vulkan_.get_device_memory_commitment(request.device, request.memory, committed);
                return write_output(
                    win_emu, context,
                    gpu_bridge::get_device_memory_commitment_response{.vk_result = result, .reserved = 0, .committed_bytes = committed});
            }

            NTSTATUS handle_allocate_memory(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::allocate_memory_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t memory = gpu_bridge::null_object;
                int32_t result = vk_success;
                if (!this->allocate_imported_memory(win_emu, request, memory))
                {
                    result = this->vulkan_.allocate_memory(request.device, request.size, request.memory_type_index, request.flags,
                                                           request.device_mask, memory);
                }

                return write_output(win_emu, context,
                                    gpu_bridge::allocate_memory_response{.vk_result = result, .reserved = 0, .memory = memory});
            }

            // On backends whose guest memory lives at fixed host addresses, drivers without placed mappings map device
            // memory wherever they like: below a WoW64 guest's address limit only by chance, and outside the memory a
            // new process gets back for a snapshot. Host-visible memory is therefore allocated as guest memory and
            // imported into the device, so it is already mapped where the guest needs it.
            bool allocate_imported_memory(windows_emulator& win_emu, const gpu_bridge::allocate_memory_request& request, uint64_t& memory)
            {
                constexpr uint64_t page = 0x1000;
                const uint64_t highest_address = win_emu.highest_user_address();

                const uint64_t import_alignment = this->vulkan_.host_import_alignment(request.device);
                const uint64_t alignment = std::max(page, import_alignment);
                if (win_emu.memory.host_placement_address(MIN_ALLOCATION_ADDRESS) == 0 || import_alignment == 0 || request.size == 0 ||
                    request.size > UINT64_MAX - alignment ||
                    !this->vulkan_.is_host_visible_memory_type(request.device, request.memory_type_index))
                {
                    return false;
                }

                const uint64_t size = (request.size + alignment - 1) / alignment * alignment;
                const uint64_t guest_address = win_emu.memory.find_free_host_allocation_base(
                    static_cast<size_t>(size), win_emu.process.is_wow64_process ? 0 : DEFAULT_ALLOCATION_ADDRESS_64BIT, highest_address);
                if (guest_address == 0 || guest_address % alignment != 0 ||
                    !win_emu.memory.allocate_memory(guest_address, static_cast<size_t>(size), memory_permission::read_write))
                {
                    return false;
                }

                auto* host_pointer = reinterpret_cast<void*>(win_emu.memory.host_placement_address(guest_address));
                if (host_pointer == nullptr ||
                    this->vulkan_.import_host_memory(request.device, size, request.memory_type_index, request.flags, request.device_mask,
                                                     host_pointer, memory) != vk_success)
                {
                    win_emu.memory.release_memory(guest_address, static_cast<size_t>(size));
                    return false;
                }

                const bool access_tracked =
                    this->vulkan_.is_non_coherent_import(memory) && win_emu.memory.track_access(guest_address, static_cast<size_t>(size));
                this->imported_memory_[memory] = imported_memory{
                    .guest_address = guest_address, .size = size, .device = request.device, .access_tracked = access_tracked};
                return true;
            }

            NTSTATUS handle_free_memory(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::free_memory_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                // If this allocation was aliased into the guest, tear the alias down and forget the host
                // pointer before vkFreeMemory invalidates it. Otherwise the guest keeps a stale alias of freed
                // memory and direct_mappings_ retains a dangling pointer that the pre-submit cache flush would
                // dereference (e.g. while DXVK frees buffers during shutdown).
                if (const auto it = this->direct_mappings_.find(request.memory); it != this->direct_mappings_.end())
                {
                    this->release_direct_mapping(win_emu, request.memory, it->second);
                    this->direct_mappings_.erase(it);
                }

                this->vulkan_.free_memory(request.device, request.memory);
                if (const auto imported = this->imported_memory_.find(request.memory);
                    imported != this->imported_memory_.end() && imported->second.device == request.device)
                {
                    win_emu.memory.release_memory(imported->second.guest_address, static_cast<size_t>(imported->second.size));
                    this->imported_memory_.erase(imported);
                }
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_buffer(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_buffer_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t buffer = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_buffer(request.device, request.size, request.usage, buffer);
                return write_output(win_emu, context,
                                    gpu_bridge::create_buffer_response{.vk_result = result, .reserved = 0, .buffer = buffer});
            }

            NTSTATUS handle_destroy_buffer(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_buffer_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_buffer(request.device, request.buffer);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_buffer_memory_requirements(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_buffer_memory_requirements_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t size = 0;
                uint64_t alignment = 0;
                uint32_t memory_type_bits = 0;
                const int32_t result =
                    this->vulkan_.get_buffer_memory_requirements(request.device, request.buffer, size, alignment, memory_type_bits);
                return write_output(win_emu, context,
                                    gpu_bridge::memory_requirements_response{
                                        .vk_result = result, .memory_type_bits = memory_type_bits, .size = size, .alignment = alignment});
            }

            NTSTATUS handle_bind_buffer_memory(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::bind_buffer_memory_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.bind_buffer_memory(request.device, request.buffer, request.memory, request.offset);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_download_memory(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::download_memory_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length == 0)
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto copy_bytes = std::min<uint64_t>({request.size, context.output_buffer_length, max_memory_transfer_bytes});

                std::vector<std::byte> bytes(static_cast<size_t>(copy_bytes));
                const auto direct = this->direct_mappings_.find(request.memory);
                // The alias only covers whole-page allocations, so direct->second.size is the real allocation
                // size; bound the copy against it without overflowing on a hostile offset.
                if (direct != this->direct_mappings_.end() && direct->second.host_ptr && request.offset <= direct->second.size &&
                    copy_bytes <= direct->second.size - request.offset)
                {
                    std::memcpy(bytes.data(), static_cast<const std::byte*>(direct->second.host_ptr) + request.offset,
                                static_cast<size_t>(copy_bytes));
                }
                else
                {
                    const int32_t result = this->vulkan_.download_memory(request.device, request.memory, request.offset, copy_bytes,
                                                                         bytes.data(), bytes.size());
                    if (result != 0)
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                }

                if (copy_bytes > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer, bytes.data(), bytes.size());
                }
                set_information(context, static_cast<ULONG>(copy_bytes));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_upload_memory(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::upload_memory_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto payload = std::min<uint64_t>(request.size, context.input_buffer_length - sizeof(request_t));

                std::vector<std::byte> bytes(static_cast<size_t>(payload));
                if (payload > 0)
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), bytes.data(), bytes.size());
                }

                const int32_t result =
                    this->vulkan_.upload_memory(request.device, request.memory, request.offset, payload, bytes.data(), bytes.size());
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            // Maps the host VkDeviceMemory and aliases it straight into the guest address space, so the guest
            // accesses it coherently with no staging copy. Allocations are page-rounded at allocation time, so
            // the page-granular alias never covers memory beyond the allocation. Returns guest_address = 0 if it
            // still can't be aliased (e.g. an unaligned host pointer, or -- as a safety net -- a non-page-sized
            // allocation), in which case the shim falls back to the (bounds-checked) staging path.
            NTSTATUS handle_map_memory_direct(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::map_memory_direct_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                // The whole VkDeviceMemory object is aliased once into the guest; any sub-range map is just
                // an offset into that single coherent alias. If it's already aliased, return base + offset.
                if (const auto imported = this->imported_memory_.find(request.memory);
                    imported != this->imported_memory_.end() && imported->second.device == request.device)
                {
                    return write_direct_mapping(win_emu, context, request, imported->second.guest_address, imported->second.size);
                }

                if (const auto existing = this->direct_mappings_.find(request.memory); existing != this->direct_mappings_.end())
                {
                    return write_direct_mapping(win_emu, context, request, existing->second.guest_address, existing->second.size);
                }

                if (const auto placed = this->map_memory_placed(win_emu, request.device, request.memory))
                {
                    this->direct_mappings_[request.memory] = *placed;
                    return write_direct_mapping(win_emu, context, request, placed->guest_address, placed->size);
                }

                gpu_bridge::map_memory_direct_response response{};
                void* host_ptr = nullptr;
                uint64_t host_size = 0;
                response.vk_result = this->vulkan_.map_memory(request.device, request.memory, host_ptr, host_size);

                constexpr uint64_t page = 0x1000;
                if (response.vk_result != 0 || !host_ptr || host_size == 0 || (reinterpret_cast<uintptr_t>(host_ptr) % page) != 0 ||
                    (host_size % page) != 0)
                {
                    if (host_ptr)
                    {
                        this->vulkan_.unmap_memory(request.device, request.memory);
                    }
                    return write_output(win_emu, context, response);
                }

                // Device memory generally cannot be mapped a second time, so it stays where the driver put it if it can.
                const uint64_t mapped_size = (host_size + page - 1) & ~(page - 1);
                const uint64_t in_place = get_untagged_pointer_address(host_ptr);
                uint64_t va = 0;
                if (!win_emu.memory.host_memory_can_stay_in_place())
                {
                    va = win_emu.memory.allocate_host_memory(static_cast<size_t>(mapped_size), host_ptr, memory_permission::read_write,
                                                             win_emu.highest_user_address());
                }
                else if (win_emu.memory.allocate_host_memory_at(in_place, static_cast<size_t>(mapped_size), host_ptr,
                                                                memory_permission::read_write))
                {
                    va = in_place;
                }
                if (va == 0)
                {
                    this->vulkan_.unmap_memory(request.device, request.memory);
                    return write_output(win_emu, context, response);
                }

                this->direct_mappings_[request.memory] =
                    direct_mapping{.guest_address = va, .size = mapped_size, .device = request.device, .host_ptr = host_ptr};
                return write_direct_mapping(win_emu, context, request, va, mapped_size);
            }

            static NTSTATUS write_direct_mapping(windows_emulator& win_emu, const io_device_context& context,
                                                 const gpu_bridge::map_memory_direct_request& request, const uint64_t guest_address,
                                                 const uint64_t mapping_size)
            {
                if (!gpu_bridge::is_direct_map_range_valid(mapping_size, request.offset, request.size))
                {
                    win_emu.log.error("[gpu-bridge] map_memory_direct: range 0x%llx+0x%llx is outside the 0x%llx-byte mapping\n",
                                      static_cast<unsigned long long>(request.offset), static_cast<unsigned long long>(request.size),
                                      static_cast<unsigned long long>(mapping_size));
                    return write_output(
                        win_emu, context,
                        gpu_bridge::map_memory_direct_response{.vk_result = vk_error_memory_map_failed, .reserved = 0, .guest_address = 0});
                }

                return write_output(win_emu, context,
                                    gpu_bridge::map_memory_direct_response{
                                        .vk_result = vk_success, .reserved = 0, .guest_address = guest_address + request.offset});
            }

            std::function<bool(void*)> placer(const uint64_t device, const uint64_t memory, void*& host_ptr)
            {
                return [this, device, memory, &host_ptr](void* host_address) {
                    if (this->vulkan_.map_memory_placed(device, memory, host_address) != 0)
                    {
                        return false;
                    }

                    host_ptr = host_address;
                    return true;
                };
            }

            // On backends whose guest memory lives at fixed host addresses, the driver's own mapping is generally neither
            // below a WoW64 guest's address limit nor in the memory a new process gets back for a snapshot. The driver
            // then maps the memory right where a free guest range is backed, instead of the bridge aliasing a mapping the
            // driver placed elsewhere (which device memory generally does not allow).
            std::optional<direct_mapping> map_memory_placed(windows_emulator& win_emu, const uint64_t device, const uint64_t memory)
            {
                constexpr uint64_t page = 0x1000;
                const uint64_t placed_alignment = this->vulkan_.placed_map_alignment(device);
                const uint64_t allocation_size = this->vulkan_.allocation_size(memory);
                if (placed_alignment == 0 || ALLOCATION_GRANULARITY % placed_alignment != 0 || allocation_size == 0)
                {
                    return std::nullopt;
                }

                // The driver maps whole pages of its alignment, which can be larger than a guest page (16KB on many
                // Android devices), so the guest range covers all of them.
                const uint64_t alignment = std::max(page, placed_alignment);
                const uint64_t size = (allocation_size + alignment - 1) & ~(alignment - 1);

                void* host_ptr = nullptr;
                const uint64_t guest_address =
                    win_emu.memory.allocate_placed_host_memory(static_cast<size_t>(size), memory_permission::read_write,
                                                               win_emu.highest_user_address(), this->placer(device, memory, host_ptr));
                if (guest_address == 0)
                {
                    return std::nullopt;
                }

                return direct_mapping{.guest_address = guest_address, .size = size, .device = device, .host_ptr = host_ptr, .placed = true};
            }

            // A placed mapping is unmapped first, which leaves its range reserved, so the driver never touches the range
            // once it is released and reusable. An aliased mapping is the other way round: its guest view goes first.
            void release_direct_mapping(windows_emulator& win_emu, const uint64_t memory, const direct_mapping& mapping)
            {
                if (mapping.placed)
                {
                    this->vulkan_.unmap_memory(mapping.device, memory);
                    win_emu.memory.release_memory(mapping.guest_address, static_cast<size_t>(mapping.size));
                    win_emu.memory.release_placed_host_range(mapping.guest_address, mapping.size);
                }
                else
                {
                    win_emu.memory.release_memory(mapping.guest_address, static_cast<size_t>(mapping.size));
                    this->vulkan_.unmap_memory(mapping.device, memory);
                }
            }

            NTSTATUS handle_unmap_memory_direct(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::unmap_memory_direct_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto it = this->direct_mappings_.find(request.memory);
                if (it != this->direct_mappings_.end())
                {
                    this->release_direct_mapping(win_emu, request.memory, it->second);
                    this->direct_mappings_.erase(it);
                }
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_flush_mapped_memory_direct(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::mapped_memory_range_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result =
                    this->vulkan_.flush_mapped_memory_range(request.device, request.memory, request.offset, request.size);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_invalidate_mapped_memory_direct(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::mapped_memory_range_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result =
                    this->vulkan_.invalidate_mapped_memory_range(request.device, request.memory, request.offset, request.size);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            struct parsed_dependency
            {
                uint32_t flags{};
                std::vector<vulkan_host::barrier_masks> memory_barriers{};
                std::vector<vulkan_host::buffer_barrier> buffer_barriers{};
                std::vector<vulkan_host::image_barrier> image_barriers{};

                vulkan_host::dependency_info view() const
                {
                    return {.flags = this->flags,
                            .memory_barriers = this->memory_barriers,
                            .buffer_barriers = this->buffer_barriers,
                            .image_barriers = this->image_barriers};
                }
            };

            template <typename T>
            static bool take(std::span<const std::byte>& data, T& value)
            {
                if (data.size() < sizeof(T))
                {
                    return false;
                }
                std::memcpy(&value, data.data(), sizeof(T));
                data = data.subspan(sizeof(T));
                return true;
            }

            static vulkan_host::barrier_masks to_host_masks(const gpu_bridge::barrier_masks& masks)
            {
                return {.src_stage_mask = masks.src_stage_mask,
                        .src_access_mask = masks.src_access_mask,
                        .dst_stage_mask = masks.dst_stage_mask,
                        .dst_access_mask = masks.dst_access_mask};
            }

            // Takes one dependency_info_header with its barriers from the front of data, bounding every count by what is left.
            static bool parse_dependency(std::span<const std::byte>& data, parsed_dependency& out)
            {
                gpu_bridge::dependency_info_header header{};
                if (!take(data, header))
                {
                    return false;
                }
                const size_t needed = static_cast<size_t>(header.memory_barrier_count) * sizeof(gpu_bridge::barrier_masks) +
                                      static_cast<size_t>(header.buffer_barrier_count) * sizeof(gpu_bridge::buffer_memory_barrier) +
                                      static_cast<size_t>(header.image_barrier_count) * sizeof(gpu_bridge::image_memory_barrier);
                if (needed > data.size())
                {
                    return false;
                }

                out.flags = header.dependency_flags;
                out.memory_barriers.resize(header.memory_barrier_count);
                for (auto& barrier : out.memory_barriers)
                {
                    gpu_bridge::barrier_masks wire{};
                    take(data, wire);
                    barrier = to_host_masks(wire);
                }
                out.buffer_barriers.resize(header.buffer_barrier_count);
                for (auto& barrier : out.buffer_barriers)
                {
                    gpu_bridge::buffer_memory_barrier wire{};
                    take(data, wire);
                    barrier = {.masks = to_host_masks(wire.masks),
                               .src_queue_family_index = wire.src_queue_family_index,
                               .dst_queue_family_index = wire.dst_queue_family_index,
                               .buffer = wire.buffer,
                               .offset = wire.offset,
                               .size = wire.size};
                }
                out.image_barriers.resize(header.image_barrier_count);
                for (auto& barrier : out.image_barriers)
                {
                    gpu_bridge::image_memory_barrier wire{};
                    take(data, wire);
                    barrier = {.masks = to_host_masks(wire.masks),
                               .old_layout = wire.old_layout,
                               .new_layout = wire.new_layout,
                               .src_queue_family_index = wire.src_queue_family_index,
                               .dst_queue_family_index = wire.dst_queue_family_index,
                               .image = wire.image,
                               .range = to_host_range(wire.subresource)};
                }
                return true;
            }

            static vulkan_host::subresource_range to_host_range(const gpu_bridge::image_subresource_range& range)
            {
                return vulkan_host::subresource_range{
                    .aspect_mask = range.aspect_mask,
                    .base_mip_level = range.base_mip_level,
                    .level_count = range.level_count,
                    .base_array_layer = range.base_array_layer,
                    .layer_count = range.layer_count,
                };
            }

            gpu_bridge::create_image_response create_image(const gpu_bridge::create_image_request& request)
            {
                gpu_bridge::create_image_response response{};
                response.vk_result = this->vulkan_.create_image(
                    request.device, request.format, request.width, request.height, request.usage, request.tiling, request.samples,
                    request.image_type, request.depth, request.mip_levels, request.array_layers, request.flags, response.image);
                // vkGetImageMemoryRequirements is invalid usage for a disjoint image (VUID-vkGetImageMemoryRequirements-image-01588),
                // so such an image keeps memory_type_bits 0, which makes the shim ask the host when the guest queries it.
                constexpr uint32_t vk_image_create_disjoint_bit = 0x00000200; // VK_IMAGE_CREATE_DISJOINT_BIT (no vulkan.h here)
                if (response.vk_result == vk_success && (request.flags & vk_image_create_disjoint_bit) == 0)
                {
                    this->vulkan_.get_image_memory_requirements(request.device, response.image, response.size, response.alignment,
                                                                response.memory_type_bits);
                }

                return response;
            }

            NTSTATUS handle_create_image(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_image_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                return write_output(win_emu, context, this->create_image(request));
            }

            NTSTATUS handle_create_image_after_destroy(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_image_after_destroy_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_image(request.destroy.device, request.destroy.image);
                return write_output(win_emu, context, this->create_image(request.create));
            }

            NTSTATUS handle_get_physical_device_image_format_properties(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_physical_device_image_format_properties_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                vulkan_host::image_format_properties props{};
                const int32_t result = this->vulkan_.get_physical_device_image_format_properties(
                    request.physical_device, request.format, request.type, request.tiling, request.usage, request.flags, props);
                return write_output(
                    win_emu, context,
                    gpu_bridge::get_physical_device_image_format_properties_response{.vk_result = result,
                                                                                     .max_mip_levels = props.max_mip_levels,
                                                                                     .max_array_layers = props.max_array_layers,
                                                                                     .sample_counts = props.sample_counts,
                                                                                     .max_extent_width = props.max_extent_width,
                                                                                     .max_extent_height = props.max_extent_height,
                                                                                     .max_extent_depth = props.max_extent_depth,
                                                                                     .reserved = 0,
                                                                                     .max_resource_size = props.max_resource_size});
            }

            NTSTATUS handle_destroy_image(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_image_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_image(request.device, request.image);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_image_memory_requirements(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_image_memory_requirements_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t size = 0;
                uint64_t alignment = 0;
                uint32_t memory_type_bits = 0;
                const int32_t result =
                    this->vulkan_.get_image_memory_requirements(request.device, request.image, size, alignment, memory_type_bits);
                return write_output(win_emu, context,
                                    gpu_bridge::memory_requirements_response{
                                        .vk_result = result, .memory_type_bits = memory_type_bits, .size = size, .alignment = alignment});
            }

            // vkGetDeviceImageMemoryRequirements: the requirements of the image handle_create_image would make from the same
            // request.
            NTSTATUS handle_get_device_image_memory_requirements(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_image_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t size = 0;
                uint64_t alignment = 0;
                uint32_t memory_type_bits = 0;
                const int32_t result = this->vulkan_.get_device_image_memory_requirements(
                    request.device, request.format, request.width, request.height, request.usage, request.tiling, request.samples,
                    request.image_type, request.depth, request.mip_levels, request.array_layers, request.flags, size, alignment,
                    memory_type_bits);
                return write_output(win_emu, context,
                                    gpu_bridge::memory_requirements_response{
                                        .vk_result = result, .memory_type_bits = memory_type_bits, .size = size, .alignment = alignment});
            }

            NTSTATUS handle_get_render_area_granularity(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_render_area_granularity_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint32_t width = 0;
                uint32_t height = 0;
                const int32_t result = this->vulkan_.get_render_area_granularity(request.device, request.render_pass, width, height);
                return write_output(
                    win_emu, context,
                    gpu_bridge::get_render_area_granularity_response{.vk_result = result, .width = width, .height = height, .reserved = 0});
            }

            NTSTATUS handle_get_image_subresource_layout(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_image_subresource_layout_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t offset = 0;
                uint64_t size = 0;
                uint64_t row_pitch = 0;
                uint64_t array_pitch = 0;
                uint64_t depth_pitch = 0;
                const int32_t result =
                    this->vulkan_.get_image_subresource_layout(request.device, request.image, request.aspect_mask, request.mip_level,
                                                               request.array_layer, offset, size, row_pitch, array_pitch, depth_pitch);
                return write_output(win_emu, context,
                                    gpu_bridge::get_image_subresource_layout_response{.vk_result = result,
                                                                                      .reserved = 0,
                                                                                      .offset = offset,
                                                                                      .size = size,
                                                                                      .row_pitch = row_pitch,
                                                                                      .array_pitch = array_pitch,
                                                                                      .depth_pitch = depth_pitch});
            }

            NTSTATUS handle_bind_image_memory(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::bind_image_memory_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.bind_image_memory(request.device, request.image, request.memory, request.offset);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_create_surface(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_surface_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t native_instance = 0;
                if (!this->vulkan_.get_native_instance_handle(request.instance, native_instance))
                {
                    return write_output(win_emu, context,
                                        gpu_bridge::create_surface_response{.vk_result = vk_error_initialization_failed,
                                                                            .reserved = 0,
                                                                            .surface = gpu_bridge::null_object});
                }

                auto& ui = win_emu.ui();
                const uint64_t native_surface =
                    this->run_unlocked(win_emu, [&ui, window = static_cast<hwnd>(request.hwnd), native_instance] {
                        return ui.create_vulkan_surface(window, native_instance);
                    });
                uint64_t surface = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_surface(request.instance, native_surface, surface);
                if (result == 0)
                {
                    this->surface_windows_[surface] = static_cast<hwnd>(request.hwnd);
                }
                return write_output(win_emu, context,
                                    gpu_bridge::create_surface_response{.vk_result = result, .reserved = 0, .surface = surface});
            }

            NTSTATUS handle_destroy_surface(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_surface_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_surface(request.surface);
                this->surface_windows_.erase(request.surface);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_swapchain(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_swapchain_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<uint32_t> queue_family_indices;
                if (!read_trailing_array(win_emu, context, sizeof(request), request.queue_family_index_count, queue_family_indices))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t swapchain = gpu_bridge::null_object;
                uint32_t image_count = 0;
                const int32_t result = this->vulkan_.create_swapchain(
                    request.device, request.surface, request.old_swapchain, request.flags, request.format, request.color_space,
                    request.width, request.height, request.image_array_layers, request.min_image_count, request.image_usage,
                    request.sharing_mode, std::span{queue_family_indices}, request.pre_transform, request.composite_alpha,
                    request.present_mode, request.clipped, swapchain, image_count);
                return write_output(
                    win_emu, context,
                    gpu_bridge::create_swapchain_response{.vk_result = result, .image_count = image_count, .swapchain = swapchain});
            }

            NTSTATUS handle_destroy_swapchain(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::destroy_swapchain_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                this->vulkan_.destroy_swapchain(request.device, request.swapchain);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_swapchain_images(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_swapchain_images_request;
                using response_t = gpu_bridge::get_swapchain_images_response;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto array_capacity = static_cast<uint32_t>(
                    std::min<uint64_t>((context.output_buffer_length - sizeof(response_t)) / sizeof(gpu_bridge::object_id),
                                       max_array_readback_bytes / sizeof(gpu_bridge::object_id)));
                const auto max_count = std::min(request.max_count, array_capacity);

                std::vector<uint64_t> ids(max_count);
                uint32_t count = 0;
                const int32_t result = this->vulkan_.get_swapchain_images(request.swapchain, std::span{ids}, count);

                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response_t{.vk_result = result, .count = count});

                const auto written = std::min(count, max_count);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), ids.data(),
                                               written * sizeof(gpu_bridge::object_id));
                }

                set_information(context, static_cast<ULONG>(sizeof(response_t) + written * sizeof(gpu_bridge::object_id)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_acquire_next_image(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::acquire_next_image_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint32_t index = 0;
                const int32_t result =
                    this->vulkan_.acquire_next_image(request.swapchain, request.timeout, request.semaphore, request.fence, index,
                                                     [&](const std::function<void()>& wait) { this->run_unlocked(win_emu, wait); });
                return write_output(win_emu, context, gpu_bridge::acquire_next_image_response{.vk_result = result, .image_index = index});
            }

            NTSTATUS handle_queue_present(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::queue_present_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::vector<gpu_bridge::object_id> wait_semaphores;
                if (!read_trailing_array(win_emu, context, sizeof(request), request.wait_semaphore_count, wait_semaphores))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (win_emu.frames().limited())
                {
                    this->run_unlocked(win_emu, [&win_emu] { win_emu.frames().wait(); });
                }

                // The host driver may block in vkQueuePresentKHR for frame pacing; holding the kernel lock meanwhile
                // would stall every other vCPU.
                const int32_t result = this->vulkan_.queue_present(
                    request.queue, request.swapchain, request.image_index, wait_semaphores,
                    [&](const std::function<int32_t()>& present) { return this->run_unlocked(win_emu, present); });
                constexpr int32_t vk_suboptimal_khr = 1000001003; // VK_SUBOPTIMAL_KHR (no vulkan.h here)
                if (result == vk_success || result == vk_suboptimal_khr)
                {
                    win_emu.frames().presented();
                }

                // The end of a frame is where a requested suspend happens, once this call has returned to the guest.
                if (win_emu.take_suspend_request())
                {
                    win_emu.stop();
                }
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_create_shader_module(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_shader_module_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const uint64_t available = context.input_buffer_length - sizeof(request_t);
                if (request.code_size == 0 || request.code_size % sizeof(uint32_t) != 0 || request.code_size > available)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const auto code_bytes = static_cast<uint64_t>(request.code_size);
                std::vector<std::byte> code(static_cast<size_t>(code_bytes));
                if (code_bytes > 0)
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), code.data(), code.size());
                }

                uint64_t module = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_shader_module(request.device, request.flags, code.data(), code.size(), module);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = module});
            }

            NTSTATUS handle_destroy_shader_module(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_shader_module(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_shader_module_identifier(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                gpu_bridge::shader_module_identifier_response response{};
                response.vk_result = this->vulkan_.get_shader_module_identifier(request.device, request.object, response.identifier,
                                                                                response.identifier_size);
                return write_output(win_emu, context, response);
            }

            NTSTATUS handle_get_shader_module_create_info_identifier(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_shader_module_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const uint64_t available = context.input_buffer_length - sizeof(request_t);
                if (request.code_size == 0 || request.code_size % sizeof(uint32_t) != 0 || request.code_size > available)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<std::byte> code(request.code_size);
                if (!code.empty())
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), code.data(), code.size());
                }

                gpu_bridge::shader_module_identifier_response response{};
                response.vk_result = this->vulkan_.get_shader_module_create_info_identifier(
                    request.device, request.flags, code.data(), code.size(), response.identifier, response.identifier_size);
                return write_output(win_emu, context, response);
            }

            NTSTATUS handle_create_image_view(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_image_view_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                uint64_t view = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_image_view(request.device, request.image, request.format, request.aspect_mask,
                                                                       request.view_type, request.base_mip_level, request.level_count,
                                                                       request.base_array_layer, request.layer_count, request.swizzle_r,
                                                                       request.swizzle_g, request.swizzle_b, request.swizzle_a, view);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = view});
            }

            NTSTATUS handle_destroy_image_view(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_image_view(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_buffer_view(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_buffer_view_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                uint64_t view = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_buffer_view(request.device, request.buffer, request.format, request.offset,
                                                                        request.range, request.usage, view);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = view});
            }

            NTSTATUS handle_destroy_buffer_view(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_buffer_view(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_query_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_query_pool_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                uint64_t pool = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_query_pool(request.device, request.query_type, request.query_count,
                                                                       request.pipeline_statistics, pool);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = pool});
            }

            NTSTATUS handle_destroy_query_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_query_pool(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_reset_query_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::reset_query_pool_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                const int32_t result =
                    this->vulkan_.reset_query_pool(request.device, request.query_pool, request.first_query, request.query_count);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_get_query_pool_results(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_query_pool_results_request;
                using response_t = gpu_bridge::get_query_pool_results_response;
                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto avail = static_cast<uint32_t>(context.output_buffer_length - sizeof(response_t));
                const auto data_size =
                    std::min<uint32_t>(request.data_size, std::min<uint32_t>(avail, static_cast<uint32_t>(max_array_readback_bytes)));

                if (request.query_count > 0 && request.stride > 0 &&
                    static_cast<uint64_t>(request.stride) * request.query_count > data_size)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<std::byte> data(data_size);
                size_t written = 0;
                const int32_t result =
                    this->vulkan_.get_query_pool_results(request.device, request.query_pool, request.first_query, request.query_count,
                                                         request.flags, data.data(), data.size(), request.stride, written);

                written = std::min(written, data.size()); // defensive: never read past the staging buffer if the host over-reports
                const response_t response{.vk_result = result, .data_size = static_cast<uint32_t>(written)};
                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), data.data(), written);
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + written));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_render_pass(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_render_pass_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<gpu_bridge::render_pass_attachment> attachments{};
                std::vector<gpu_bridge::render_pass_subpass> subpasses{};
                std::vector<gpu_bridge::render_pass_reference> references{};
                std::vector<gpu_bridge::render_pass_dependency> dependencies{};
                std::vector<uint32_t> preserves{};
                std::vector<uint32_t> correlated_view_masks{};

                size_t offset = sizeof(request_t);
                const auto read_section = [&]<typename T>(const uint32_t count, std::vector<T>& out) {
                    if (!read_trailing_array(win_emu, context, offset, count, out))
                    {
                        return false;
                    }
                    offset += static_cast<size_t>(count) * sizeof(T);
                    return true;
                };
                if (!read_section(request.attachment_count, attachments) || !read_section(request.subpass_count, subpasses) ||
                    !read_section(request.reference_count, references) || !read_section(request.dependency_count, dependencies) ||
                    !read_section(request.preserve_count, preserves) ||
                    !read_section(request.correlated_view_mask_count, correlated_view_masks))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                vulkan_host::render_pass_description description{};
                description.flags = request.flags;
                for (const auto& a : attachments)
                {
                    description.attachments.push_back(vulkan_host::render_pass_attachment{
                        .flags = a.flags,
                        .format = a.format,
                        .samples = a.samples,
                        .load_op = a.load_op,
                        .store_op = a.store_op,
                        .stencil_load_op = a.stencil_load_op,
                        .stencil_store_op = a.stencil_store_op,
                        .initial_layout = a.initial_layout,
                        .final_layout = a.final_layout,
                        .has_stencil_layouts = a.has_stencil_layouts,
                        .stencil_initial_layout = a.stencil_initial_layout,
                        .stencil_final_layout = a.stencil_final_layout,
                    });
                }
                for (const auto& sp : subpasses)
                {
                    description.subpasses.push_back(vulkan_host::render_pass_subpass{
                        .flags = sp.flags,
                        .bind_point = sp.bind_point,
                        .view_mask = sp.view_mask,
                        .input_count = sp.input_count,
                        .color_count = sp.color_count,
                        .has_color_resolve = sp.has_color_resolve,
                        .has_depth_stencil = sp.has_depth_stencil,
                        .has_depth_stencil_resolve = sp.has_depth_stencil_resolve,
                        .depth_resolve_mode = sp.depth_resolve_mode,
                        .stencil_resolve_mode = sp.stencil_resolve_mode,
                        .preserve_count = sp.preserve_count,
                    });
                }
                for (const auto& r : references)
                {
                    description.references.push_back(vulkan_host::render_pass_reference{
                        .attachment = r.attachment,
                        .layout = r.layout,
                        .aspect_mask = r.aspect_mask,
                        .stencil_layout = r.stencil_layout,
                    });
                }
                for (const auto& d : dependencies)
                {
                    description.dependencies.push_back(vulkan_host::render_pass_dependency{
                        .src_subpass = d.src_subpass,
                        .dst_subpass = d.dst_subpass,
                        .src_stage_mask = d.src_stage_mask,
                        .dst_stage_mask = d.dst_stage_mask,
                        .src_access_mask = d.src_access_mask,
                        .dst_access_mask = d.dst_access_mask,
                        .flags = d.flags,
                        .view_offset = d.view_offset,
                        .has_memory_barrier2 = d.has_memory_barrier2,
                        .src_stage_mask2 = d.src_stage_mask2,
                        .dst_stage_mask2 = d.dst_stage_mask2,
                        .src_access_mask2 = d.src_access_mask2,
                        .dst_access_mask2 = d.dst_access_mask2,
                    });
                }
                description.preserves = std::move(preserves);
                description.correlated_view_masks = std::move(correlated_view_masks);

                uint64_t render_pass = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_render_pass(request.device, description, render_pass);
                return write_output(win_emu, context,
                                    gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = render_pass});
            }

            NTSTATUS handle_destroy_render_pass(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_render_pass(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_framebuffer(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_framebuffer_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<uint64_t> views{};
                std::vector<vulkan_host::framebuffer_attachment_image> images{};
                if (request.flags & gpu_bridge::framebuffer_create_imageless_bit)
                {
                    std::vector<gpu_bridge::framebuffer_attachment_image> wire_images{};
                    if (!read_trailing_array(win_emu, context, sizeof(request_t), request.attachment_count, wire_images))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                    size_t offset = sizeof(request_t) + wire_images.size() * sizeof(gpu_bridge::framebuffer_attachment_image);
                    for (const auto& image : wire_images)
                    {
                        std::vector<uint32_t> view_formats{};
                        if (!read_trailing_array(win_emu, context, offset, image.view_format_count, view_formats))
                        {
                            return STATUS_INVALID_PARAMETER;
                        }
                        offset += view_formats.size() * sizeof(uint32_t);
                        images.push_back(vulkan_host::framebuffer_attachment_image{
                            .flags = image.flags,
                            .usage = image.usage,
                            .width = image.width,
                            .height = image.height,
                            .layer_count = image.layer_count,
                            .view_formats = std::move(view_formats),
                        });
                    }
                }
                else if (!read_trailing_array(win_emu, context, sizeof(request_t), request.attachment_count, views))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t framebuffer = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_framebuffer(request.device, request.render_pass, request.flags, request.width,
                                                                        request.height, request.layers, views, images, framebuffer);
                return write_output(win_emu, context,
                                    gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = framebuffer});
            }

            NTSTATUS handle_destroy_framebuffer(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_framebuffer(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_pipeline_layout(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_pipeline_layout_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                // The descriptor-set-layout ids trail the header.
                std::vector<uint64_t> set_layouts;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.set_layout_count, set_layouts))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint64_t layout = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_pipeline_layout(request.device, request.flags, request.push_constant_stages,
                                                                            request.push_constant_size, set_layouts, layout);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = layout});
            }

            NTSTATUS handle_destroy_pipeline_layout(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_pipeline_layout(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_graphics_pipeline(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_graphics_pipeline_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                // The vertex input state trails the header: bindings, attributes, then per-binding divisors.
                // Bound every section by the supplied IOCTL buffer before parsing it.
                const auto available = context.input_buffer_length - static_cast<uint32_t>(sizeof(request_t));
                std::vector<std::byte> trailer(available);
                if (available > 0)
                {
                    win_emu.emu().read_memory(context.input_buffer + sizeof(request_t), trailer.data(), trailer.size());
                }

                const size_t bindings_bytes = static_cast<size_t>(request.binding_count) * sizeof(gpu_bridge::vertex_input_binding);
                const size_t attributes_bytes = static_cast<size_t>(request.attribute_count) * sizeof(gpu_bridge::vertex_input_attribute);
                const size_t divisors_bytes = static_cast<size_t>(request.divisor_count) * sizeof(gpu_bridge::vertex_input_divisor);
                if (bindings_bytes > trailer.size() || attributes_bytes > trailer.size() - bindings_bytes ||
                    divisors_bytes > trailer.size() - bindings_bytes - attributes_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<vulkan_host::vertex_binding> bindings(request.binding_count);
                size_t binding_offset = 0;
                for (auto& binding : bindings)
                {
                    gpu_bridge::vertex_input_binding b{};
                    std::memcpy(&b, trailer.data() + binding_offset, sizeof(b));
                    binding_offset += sizeof(b);
                    binding = {.binding = b.binding, .stride = b.stride, .input_rate = b.input_rate};
                }

                std::vector<vulkan_host::vertex_attribute> attributes(request.attribute_count);
                size_t attribute_offset = bindings_bytes;
                for (auto& attribute : attributes)
                {
                    gpu_bridge::vertex_input_attribute a{};
                    std::memcpy(&a, trailer.data() + attribute_offset, sizeof(a));
                    attribute_offset += sizeof(a);
                    attribute = {.location = a.location, .binding = a.binding, .format = a.format, .offset = a.offset};
                }

                std::vector<vulkan_host::vertex_divisor> divisors(request.divisor_count);
                size_t divisor_offset = bindings_bytes + attributes_bytes;
                for (auto& divisor : divisors)
                {
                    gpu_bridge::vertex_input_divisor d{};
                    std::memcpy(&d, trailer.data() + divisor_offset, sizeof(d));
                    divisor_offset += sizeof(d);
                    divisor = {.binding = d.binding, .divisor = d.divisor};
                }

                const size_t vertex_input_bytes = bindings_bytes + attributes_bytes + divisors_bytes;
                const size_t dynamic_bytes = static_cast<size_t>(request.dynamic_state_count) * sizeof(uint32_t);
                if (dynamic_bytes > trailer.size() - vertex_input_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::vector<uint32_t> dynamic_states(request.dynamic_state_count);
                if (request.dynamic_state_count > 0)
                {
                    std::memcpy(dynamic_states.data(), trailer.data() + vertex_input_bytes, dynamic_bytes);
                }

                // The stages trail the dynamic states, then each stage's specialization constants: `spec_entry_count`
                // specialization_map_entry records followed by `spec_data_size` bytes.
                constexpr uint32_t max_graphics_stages = 5;
                size_t spec_cursor = vertex_input_bytes + dynamic_bytes;
                const size_t stages_bytes = static_cast<size_t>(request.stage_count) * sizeof(gpu_bridge::pipeline_shader_stage);
                if (request.stage_count > max_graphics_stages || stages_bytes > trailer.size() - spec_cursor)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::vector<gpu_bridge::pipeline_shader_stage> wire_stages(request.stage_count);
                if (request.stage_count > 0)
                {
                    std::memcpy(wire_stages.data(), trailer.data() + spec_cursor, stages_bytes);
                }
                spec_cursor += stages_bytes;

                std::vector<std::vector<vulkan_host::spec_entry>> stage_spec_entries(wire_stages.size());
                std::vector<std::vector<uint8_t>> stage_spec_data(wire_stages.size());
                const auto parse_spec = [&](uint32_t entry_count, uint32_t data_size, std::vector<vulkan_host::spec_entry>& entries,
                                            std::vector<uint8_t>& data) -> bool {
                    const size_t entries_bytes = static_cast<size_t>(entry_count) * sizeof(gpu_bridge::specialization_map_entry);
                    if (entries_bytes > trailer.size() - spec_cursor || data_size > trailer.size() - spec_cursor - entries_bytes)
                    {
                        return false;
                    }
                    entries.resize(entry_count);
                    for (auto& entry : entries)
                    {
                        gpu_bridge::specialization_map_entry e{};
                        std::memcpy(&e, trailer.data() + spec_cursor, sizeof(e));
                        spec_cursor += sizeof(e);

                        if (e.offset > data_size || e.size > data_size - e.offset)
                        {
                            return false;
                        }
                        entry = {.constant_id = e.constant_id, .offset = e.offset, .size = e.size};
                    }
                    data.resize(data_size);
                    if (data_size > 0)
                    {
                        std::memcpy(data.data(), trailer.data() + spec_cursor, data_size);
                        spec_cursor += data_size;
                    }
                    return true;
                };

                std::vector<vulkan_host::pipeline_stage> stages(wire_stages.size());
                for (size_t i = 0; i < wire_stages.size(); ++i)
                {
                    const gpu_bridge::pipeline_shader_stage& wire = wire_stages[i];
                    if (wire.source.identifier_size > gpu_bridge::max_shader_module_identifier_size ||
                        !parse_spec(wire.spec_entry_count, wire.spec_data_size, stage_spec_entries[i], stage_spec_data[i]))
                    {
                        return STATUS_INVALID_PARAMETER;
                    }
                    stages[i] = {
                        .stage = wire.stage,
                        .source = {.module = wire.source.module,
                                   .identifier = std::span<const uint8_t>{wire.source.identifier.data(), wire.source.identifier_size}},
                        .spec = {.entries = stage_spec_entries[i], .data = stage_spec_data[i]}};
                }

                const size_t libraries_bytes = static_cast<size_t>(request.library_count) * sizeof(gpu_bridge::object_id);
                if (libraries_bytes > trailer.size() - spec_cursor)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::vector<uint64_t> libraries(request.library_count);
                if (request.library_count > 0)
                {
                    std::memcpy(libraries.data(), trailer.data() + spec_cursor, libraries_bytes);
                }

                const auto to_stencil_op_state = [](const gpu_bridge::pipeline_stencil_op_state& state) {
                    return vulkan_host::stencil_op_state{.fail_op = state.fail_op,
                                                         .pass_op = state.pass_op,
                                                         .depth_fail_op = state.depth_fail_op,
                                                         .compare_op = state.compare_op,
                                                         .compare_mask = state.compare_mask,
                                                         .write_mask = state.write_mask,
                                                         .reference = state.reference};
                };
                const gpu_bridge::pipeline_depth_stencil_state& ds = request.depth_stencil;
                const vulkan_host::depth_stencil_state depth_stencil{.present = ds.present != 0,
                                                                     .flags = ds.flags,
                                                                     .depth_test_enable = ds.depth_test_enable,
                                                                     .depth_write_enable = ds.depth_write_enable,
                                                                     .depth_compare_op = ds.depth_compare_op,
                                                                     .depth_bounds_test_enable = ds.depth_bounds_test_enable,
                                                                     .stencil_test_enable = ds.stencil_test_enable,
                                                                     .front = to_stencil_op_state(ds.front),
                                                                     .back = to_stencil_op_state(ds.back),
                                                                     .min_depth_bounds = ds.min_depth_bounds,
                                                                     .max_depth_bounds = ds.max_depth_bounds};

                const uint32_t color_count = std::min<uint32_t>(request.color_attachment_count, gpu_bridge::max_color_attachments);
                const std::span<const uint32_t> color_formats{request.color_formats.data(), color_count};

                const uint32_t blend_count = std::min<uint32_t>(request.blend_attachment_count, gpu_bridge::max_color_attachments);
                std::vector<vulkan_host::color_blend_attachment> blend_attachments(blend_count);
                for (uint32_t i = 0; i < blend_count; ++i)
                {
                    const gpu_bridge::pipeline_blend_attachment& b = request.blend_attachments.at(i);
                    blend_attachments.at(i) = {.blend_enable = b.blend_enable,
                                               .src_color_blend_factor = b.src_color_blend_factor,
                                               .dst_color_blend_factor = b.dst_color_blend_factor,
                                               .color_blend_op = b.color_blend_op,
                                               .src_alpha_blend_factor = b.src_alpha_blend_factor,
                                               .dst_alpha_blend_factor = b.dst_alpha_blend_factor,
                                               .alpha_blend_op = b.alpha_blend_op,
                                               .color_write_mask = b.color_write_mask};
                }

                const gpu_bridge::pipeline_tessellation_state& ts = request.tessellation;
                const vulkan_host::tessellation_state tessellation{.present = ts.present != 0,
                                                                   .flags = ts.flags,
                                                                   .patch_control_points = ts.patch_control_points,
                                                                   .domain_origin_present = ts.domain_origin_present != 0,
                                                                   .domain_origin = ts.domain_origin};

                uint64_t pipeline = gpu_bridge::null_object;
                const vulkan_host::graphics_pipeline_desc desc{
                    .device = request.device,
                    .pipeline_cache = request.pipeline_cache,
                    .render_pass = request.render_pass,
                    .subpass = request.subpass,
                    .pipeline_layout = request.pipeline_layout,
                    .stages = stages,
                    .depth_clip_negative_one_to_one = request.depth_clip_negative_one_to_one != 0,
                    .tessellation = tessellation,
                    .flags = request.flags,
                    .library_parts = request.library_parts,
                    .libraries = libraries,
                    .width = request.width,
                    .height = request.height,
                    .bindings = bindings,
                    .attributes = attributes,
                    .divisors = divisors,
                    .depth_stencil = depth_stencil,
                    .color_formats = color_formats,
                    .depth_format = request.depth_format,
                    .stencil_format = request.stencil_format,
                    .rasterization_samples = request.rasterization_samples,
                    .primitive_topology = request.primitive_topology,
                    .primitive_restart_enable = request.primitive_restart_enable,
                    .rasterization_stream = request.rasterization_stream,
                    .rasterization_stream_flags = request.rasterization_stream_flags,
                    .dynamic_states = dynamic_states,
                    .blend_attachments = blend_attachments,
                };
                const int32_t result = this->vulkan_.create_graphics_pipeline(
                    desc, [&](const std::function<int32_t()>& compile) { return this->run_unlocked(win_emu, compile); }, pipeline);
                if (result != 0)
                {
                    win_emu.log.error(
                        "GPU bridge: create_graphics_pipeline FAILED vk=%d (rp=0x%llx layout=0x%llx stages=%u parts=0x%x %ux%u)\n", result,
                        static_cast<unsigned long long>(request.render_pass), static_cast<unsigned long long>(request.pipeline_layout),
                        request.stage_count, request.library_parts, request.width, request.height);
                }
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = pipeline});
            }

            NTSTATUS handle_destroy_pipeline(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_pipeline(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_descriptor_set_layout(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_descriptor_set_layout_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<gpu_bridge::descriptor_set_layout_binding> wire;
                std::vector<vulkan_host::mutable_descriptor_type_list> mutable_types;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.binding_count, wire) ||
                    !read_mutable_descriptor_types(win_emu, context, sizeof(request_t) + wire.size() * sizeof(wire[0]),
                                                   request.mutable_types, mutable_types))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<vulkan_host::descriptor_binding> bindings(wire.size());
                auto binding_out = bindings.begin();
                for (const auto& entry : wire)
                {
                    *binding_out = {.binding = entry.binding,
                                    .descriptor_type = entry.descriptor_type,
                                    .descriptor_count = entry.descriptor_count,
                                    .stage_flags = entry.stage_flags,
                                    .binding_flags = entry.binding_flags};
                    ++binding_out;
                }

                uint64_t layout = gpu_bridge::null_object;
                const int32_t result =
                    this->vulkan_.create_descriptor_set_layout(request.device, request.flags, bindings, mutable_types, layout);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = layout});
            }

            NTSTATUS handle_get_descriptor_set_layout_support(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::get_descriptor_set_layout_support_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<gpu_bridge::descriptor_set_layout_binding> wire;
                std::vector<vulkan_host::mutable_descriptor_type_list> mutable_types;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.binding_count, wire) ||
                    !read_mutable_descriptor_types(win_emu, context, sizeof(request_t) + wire.size() * sizeof(wire[0]),
                                                   request.mutable_types, mutable_types))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<vulkan_host::descriptor_binding> bindings(wire.size());
                auto binding_out = bindings.begin();
                for (const auto& entry : wire)
                {
                    *binding_out = {.binding = entry.binding,
                                    .descriptor_type = entry.descriptor_type,
                                    .descriptor_count = entry.descriptor_count,
                                    .stage_flags = entry.stage_flags,
                                    .binding_flags = entry.binding_flags};
                    ++binding_out;
                }

                gpu_bridge::descriptor_set_layout_support_response response{};
                response.vk_result = this->vulkan_.get_descriptor_set_layout_support(
                    request.device, request.flags, bindings, mutable_types, response.supported, response.max_variable_descriptor_count);
                return write_output(win_emu, context, response);
            }

            NTSTATUS handle_destroy_descriptor_set_layout(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_descriptor_set_layout(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_create_descriptor_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::create_descriptor_pool_request;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<gpu_bridge::descriptor_pool_size> wire;
                std::vector<vulkan_host::mutable_descriptor_type_list> mutable_types;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.pool_size_count, wire) ||
                    !read_mutable_descriptor_types(win_emu, context, sizeof(request_t) + wire.size() * sizeof(wire[0]),
                                                   request.mutable_types, mutable_types))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<vulkan_host::descriptor_pool_size> sizes(wire.size());
                auto size_out = sizes.begin();
                for (const auto& entry : wire)
                {
                    *size_out = {.descriptor_type = entry.descriptor_type, .descriptor_count = entry.descriptor_count};
                    ++size_out;
                }

                uint64_t pool = gpu_bridge::null_object;
                const int32_t result = this->vulkan_.create_descriptor_pool(
                    request.device, request.max_sets, request.flags, request.max_inline_uniform_block_bindings, sizes, mutable_types, pool);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = pool});
            }

            NTSTATUS handle_destroy_descriptor_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_descriptor_pool(request.device, request.object);
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_reset_descriptor_pool(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::reset_descriptor_pool_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.reset_descriptor_pool(request.device, request.descriptor_pool, request.flags);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            NTSTATUS handle_allocate_descriptor_sets(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::allocate_descriptor_sets_request;
                using response_t = gpu_bridge::allocate_descriptor_sets_response;

                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                std::vector<uint64_t> set_layouts;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.set_count, set_layouts))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                if (request.variable_descriptor_count_count != 0 && request.variable_descriptor_count_count != request.set_count)
                {
                    return STATUS_INVALID_PARAMETER;
                }
                std::vector<uint32_t> variable_descriptor_counts;
                const size_t variable_counts_offset = sizeof(request_t) + set_layouts.size() * sizeof(gpu_bridge::object_id);
                if (!read_trailing_array(win_emu, context, variable_counts_offset, request.variable_descriptor_count_count,
                                         variable_descriptor_counts))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const auto array_capacity = static_cast<uint32_t>(
                    std::min<uint64_t>((context.output_buffer_length - sizeof(response_t)) / sizeof(gpu_bridge::object_id),
                                       max_array_readback_bytes / sizeof(gpu_bridge::object_id)));
                std::vector<uint64_t> ids(std::min(request.set_count, array_capacity));
                uint32_t count = 0;
                const int32_t result = this->vulkan_.allocate_descriptor_sets(request.device, request.descriptor_pool, set_layouts,
                                                                              variable_descriptor_counts, std::span{ids}, count);

                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response_t{.vk_result = result, .count = count});

                const auto written = std::min<uint32_t>(count, static_cast<uint32_t>(ids.size()));
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), ids.data(),
                                               written * sizeof(gpu_bridge::object_id));
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + written * sizeof(gpu_bridge::object_id)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_free_descriptor_sets(windows_emulator& win_emu, const io_device_context& context)
            {
                using request_t = gpu_bridge::free_descriptor_sets_request;
                request_t request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<uint64_t> sets;
                if (!read_trailing_array(win_emu, context, sizeof(request_t), request.set_count, sets))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                const int32_t result = this->vulkan_.free_descriptor_sets(request.device, request.descriptor_pool, sets);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            // Cap guest-declared descriptor-update payloads so a bogus IOCTL length can't force a huge allocation.
            static constexpr size_t max_descriptor_update_input_bytes = size_t{256} * 1024 * 1024;

            // A record stream is copied into a host vector before parsing. Keep a forged IOCTL length from
            // forcing a multi-gigabyte allocation in the analyzer process.
            static constexpr size_t max_recorded_command_bytes = size_t{256} * 1024 * 1024;

            // Cap for property/capability readbacks staged from output_buffer_length: these responses are
            // small fixed-size structs, so a bogus output length can't force a huge allocation.
            static constexpr size_t max_readback_bytes = 64 * 1024;

            // Cap for variable-length array readbacks staged from output_buffer_length (object-id lists,
            // queue-family/extension property arrays). Larger than a single struct but still bounded, so a
            // bogus output length can't force a huge allocation while never truncating a realistic result.
            static constexpr size_t max_array_readback_bytes = size_t{16} * 1024 * 1024;

            // Cap for bulk memory transfers (download_memory). A real transfer is bounded by the memory
            // object, but we don't track its size for the general path, so bound the host staging buffer so a
            // bogus request.size/output length can't force a huge allocation. Sized to fit realistic
            // single-resource readbacks (4K/8K textures, large buffers).
#ifdef SOGEN_ENABLE_FUZZING
            // Shrunk for fuzzing: bogus download requests would otherwise zero-fill 256 MiB every execution.
            static constexpr size_t max_memory_transfer_bytes = size_t{1} * 1024 * 1024;
#else
            static constexpr size_t max_memory_transfer_bytes = size_t{256} * 1024 * 1024;
#endif

            // The caller has checked that write_count records and inline_uniform_data_size bytes are readable.
            static bool decode_descriptor_writes(const std::byte* records, const uint32_t write_count, const std::byte* inline_uniform_data,
                                                 const uint32_t inline_uniform_data_size,
                                                 std::vector<vulkan_host::descriptor_write>& writes)
            {
                writes.resize(write_count);
                for (uint32_t i = 0; i < write_count; ++i)
                {
                    gpu_bridge::descriptor_write w{};
                    std::memcpy(&w, records + static_cast<size_t>(i) * sizeof(w), sizeof(w));
                    if (w.inline_uniform_data_offset > inline_uniform_data_size ||
                        w.inline_uniform_data_size > inline_uniform_data_size - w.inline_uniform_data_offset)
                    {
                        return false;
                    }
                    writes[i] = {.dst_set = w.dst_set,
                                 .dst_binding = w.dst_binding,
                                 .dst_array_element = w.dst_array_element,
                                 .descriptor_type = w.descriptor_type,
                                 .buffer_or_view = w.buffer_or_view,
                                 .offset = w.offset,
                                 .range = w.range,
                                 .sampler = w.sampler,
                                 .image_view = w.image_view,
                                 .image_layout = w.image_layout,
                                 .inline_uniform_data = std::span<const std::byte>{inline_uniform_data + w.inline_uniform_data_offset,
                                                                                   w.inline_uniform_data_size}};
                }

                return true;
            }

            // Applies one update_descriptor_sets_request blob and advances `offset` past it. Shared by the
            // single and coalesced-batch IOCTLs.
            int32_t apply_update_descriptor_sets(const std::byte* data, size_t size, size_t& offset)
            {
                using request_t = gpu_bridge::update_descriptor_sets_request;

                if (size - offset < sizeof(request_t))
                {
                    return vk_error_initialization_failed;
                }

                request_t request{};
                std::memcpy(&request, data + offset, sizeof(request));
                offset += sizeof(request);

                if (request.write_count > (size - offset) / sizeof(gpu_bridge::descriptor_write))
                {
                    return vk_error_initialization_failed;
                }
                const size_t writes_bytes = static_cast<size_t>(request.write_count) * sizeof(gpu_bridge::descriptor_write);
                const size_t copies_offset = offset + writes_bytes;
                if (request.copy_count > (size - copies_offset) / sizeof(gpu_bridge::descriptor_copy))
                {
                    return vk_error_initialization_failed;
                }
                const size_t copies_bytes = static_cast<size_t>(request.copy_count) * sizeof(gpu_bridge::descriptor_copy);
                const size_t inline_uniform_data_offset = copies_offset + copies_bytes;
                if (request.inline_uniform_data_size > size - inline_uniform_data_offset)
                {
                    return vk_error_initialization_failed;
                }

                std::vector<vulkan_host::descriptor_write> writes{};
                if (!decode_descriptor_writes(data + offset, request.write_count, data + inline_uniform_data_offset,
                                              request.inline_uniform_data_size, writes))
                {
                    return vk_error_initialization_failed;
                }
                std::vector<vulkan_host::descriptor_copy> copies(request.copy_count);
                size_t copy_offset = copies_offset;
                for (auto& copy : copies)
                {
                    gpu_bridge::descriptor_copy c{};
                    std::memcpy(&c, data + copy_offset, sizeof(c));
                    copy_offset += sizeof(c);
                    copy = {.src_set = c.src_set,
                            .src_binding = c.src_binding,
                            .src_array_element = c.src_array_element,
                            .dst_set = c.dst_set,
                            .dst_binding = c.dst_binding,
                            .dst_array_element = c.dst_array_element,
                            .descriptor_count = c.descriptor_count};
                }
                offset = inline_uniform_data_offset + request.inline_uniform_data_size;
                return this->vulkan_.update_descriptor_sets(request.device, writes, copies);
            }

            NTSTATUS handle_update_descriptor_sets(windows_emulator& win_emu, const io_device_context& context)
            {
                if (!context.input_buffer || context.input_buffer_length < sizeof(gpu_bridge::update_descriptor_sets_request) ||
                    context.input_buffer_length > max_descriptor_update_input_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<std::byte> buffer(context.input_buffer_length);
                win_emu.emu().read_memory(context.input_buffer, buffer.data(), buffer.size());

                size_t offset = 0;
                const int32_t result = this->apply_update_descriptor_sets(buffer.data(), buffer.size(), offset);
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            // Applies a concatenation of update_descriptor_sets blobs in order (see update_descriptor_sets_batch).
            NTSTATUS handle_update_descriptor_sets_batch(windows_emulator& win_emu, const io_device_context& context)
            {
                if (!context.input_buffer || context.input_buffer_length == 0 ||
                    context.input_buffer_length > max_descriptor_update_input_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<std::byte> buffer(context.input_buffer_length);
                win_emu.emu().read_memory(context.input_buffer, buffer.data(), buffer.size());

                const int32_t result = this->apply_descriptor_update_batch(
                    win_emu, buffer, [&](const uint32_t code) { this->ring_event(win_emu, false, code); });
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            // The shim's pending descriptor updates and the allocation that would otherwise have flushed them in a round
            // trip of its own: applies the updates, then allocates from the rest of the input as
            // ioctl_allocate_descriptor_sets does. vkUpdateDescriptorSets reports nothing, so neither does a failed update.
            NTSTATUS handle_allocate_descriptor_sets_with_updates(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::descriptor_updates_prefix prefix{};
                if (!context.input_buffer || context.input_buffer_length < sizeof(prefix))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                win_emu.emu().read_memory(context.input_buffer, &prefix, sizeof(prefix));
                if (prefix.updates_bytes > max_descriptor_update_input_bytes ||
                    context.input_buffer_length - sizeof(prefix) < prefix.updates_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<std::byte> updates(prefix.updates_bytes);
                win_emu.emu().read_memory(context.input_buffer + sizeof(prefix), updates.data(), updates.size());
                this->apply_descriptor_update_batch(win_emu, updates, [&](const uint32_t code) { this->ring_event(win_emu, false, code); });

                auto allocation = context;
                allocation.input_buffer += sizeof(prefix) + prefix.updates_bytes;
                allocation.input_buffer_length -= static_cast<ULONG>(sizeof(prefix) + prefix.updates_bytes);
                return this->handle_allocate_descriptor_sets(win_emu, allocation);
            }

            // Allocates the sets of one allocate_descriptor_sets_deferred record under the guest's ids and advances `offset`
            // past it; false if the record is malformed. The guest has already been told the allocation succeeded, so the
            // analyzer hears of it here (through `raise`), as of the vkAllocateDescriptorSets IOCTL it replaces.
            bool apply_deferred_descriptor_allocation([[maybe_unused]] windows_emulator& win_emu, const std::byte* data, size_t size,
                                                      size_t& offset, int32_t& result, const std::function<void(uint32_t)>& raise)
            {
                gpu_bridge::allocate_descriptor_sets_deferred record{};
                if (size - offset < sizeof(record))
                {
                    return false;
                }
                std::memcpy(&record, data + offset, sizeof(record));
                offset += sizeof(record);

                if (record.set_count == 0 || record.set_count > (size - offset) / (2 * sizeof(gpu_bridge::object_id)))
                {
                    return false;
                }
                std::vector<uint64_t> layouts(record.set_count);
                std::vector<uint64_t> ids(record.set_count);
                const size_t array_bytes = layouts.size() * sizeof(gpu_bridge::object_id);
                std::memcpy(layouts.data(), data + offset, array_bytes);
                std::memcpy(ids.data(), data + offset + array_bytes, array_bytes);
                offset += 2 * array_bytes;

                result = this->vulkan_.allocate_descriptor_sets_as(record.device, record.descriptor_pool, layouts, {}, ids);
                raise(gpu_bridge::ioctl_allocate_descriptor_sets);
                return true;
            }

            // Applies the shim's coalesced descriptor records in issue order and reports the first failure. A malformed record
            // stops the batch, since nothing after it can be found. `raise` tells the analyzer of each deferred allocation.
            int32_t apply_descriptor_update_batch(windows_emulator& win_emu, const std::span<const std::byte> buffer,
                                                  const std::function<void(uint32_t)>& raise)
            {
                int32_t result = 0; // vk_success
                size_t offset = 0;
                while (buffer.size() - offset >= sizeof(gpu_bridge::descriptor_batch_record))
                {
                    gpu_bridge::descriptor_batch_record record{};
                    std::memcpy(&record, buffer.data() + offset, sizeof(record));
                    offset += sizeof(record);

                    int32_t r = 0;
                    bool well_formed = true;
                    switch (static_cast<gpu_bridge::descriptor_batch_record_kind>(record.kind))
                    {
                    case gpu_bridge::descriptor_batch_record_kind::update:
                        r = this->apply_update_descriptor_sets(buffer.data(), buffer.size(), offset);
                        well_formed = r != vk_error_initialization_failed;
                        break;
                    case gpu_bridge::descriptor_batch_record_kind::allocate:
                        well_formed = this->apply_deferred_descriptor_allocation(win_emu, buffer.data(), buffer.size(), offset, r, raise);
                        break;
                    default:
                        well_formed = false;
                        break;
                    }

                    if (!well_formed)
                    {
                        return result != 0 ? result : vk_error_initialization_failed;
                    }
                    if (r != 0 && result == 0)
                    {
                        result = r; // report the first failure
                    }
                }

                return result;
            }

            NTSTATUS handle_create_sampler(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::create_sampler_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                uint64_t sampler = gpu_bridge::null_object;
                vulkan_host::sampler_desc desc{
                    .flags = request.flags,
                    .mag_filter = request.mag_filter,
                    .min_filter = request.min_filter,
                    .address_mode_u = request.address_mode_u,
                    .address_mode_v = request.address_mode_v,
                    .address_mode_w = request.address_mode_w,
                    .mipmap_mode = request.mipmap_mode,
                    .compare_enable = request.compare_enable,
                    .compare_op = request.compare_op,
                    .anisotropy_enable = request.anisotropy_enable,
                    .border_color = request.border_color,
                    .mip_lod_bias = request.mip_lod_bias,
                    .max_anisotropy = request.max_anisotropy,
                    .min_lod = request.min_lod,
                    .max_lod = request.max_lod,
                    .unnormalized_coordinates = request.unnormalized_coordinates,
                    .reduction_mode = request.has_reduction_mode ? std::optional{request.reduction_mode} : std::nullopt,
                    .custom_border_color = request.has_custom_border_color
                                               ? std::optional{std::pair{request.custom_border_format, request.custom_border_color}}
                                               : std::nullopt,
                };
                const int32_t result = this->vulkan_.create_sampler(request.device, desc, sampler);
                return write_output(win_emu, context, gpu_bridge::object_response{.vk_result = result, .reserved = 0, .object = sampler});
            }

            NTSTATUS handle_destroy_sampler(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::device_child_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                this->vulkan_.destroy_sampler(request.device, request.object);
                return STATUS_SUCCESS;
            }

            // Executes one recorded command-buffer command from a batch (see ioctl_record_commands). The
            // payload is the command's normal request struct; this is the per-command core shared with the
            // (legacy) individual command IOCTL handlers. Returns the VkResult.
            // A command buffer that cannot be reset on its own, or records differently than before, makes the submission fail
            // instead of running outdated work.
            std::function<bool(uint64_t command_buffer)> rerecorder(windows_emulator& win_emu)
            {
                return [this, &win_emu](const uint64_t command_buffer) {
                    if (!this->vulkan_.can_reset_command_buffer(command_buffer))
                    {
                        win_emu.log.error("[gpu-bridge] Command buffer %llu depends on restored state that changed, but cannot be reset\n",
                                          static_cast<unsigned long long>(command_buffer));
                        return false;
                    }

                    const auto commands = this->vulkan_.recorded_commands(command_buffer);
                    const auto results = this->vulkan_.recorded_results(command_buffer);
                    return this->vulkan_.reset_command_buffer(command_buffer, 0) == vk_success &&
                           this->execute_recorded_commands(win_emu, commands, true, results).matches_expected;
                };
            }

            int32_t execute_recorded_command(windows_emulator& win_emu, uint32_t command, const std::byte* payload, size_t size)
            {
                const auto read = [&](auto& req) {
                    if (size < sizeof(req))
                    {
                        return false;
                    }
                    std::memcpy(&req, payload, sizeof(req));
                    return true;
                };

                switch (static_cast<gpu_bridge::command>(command))
                {
                case gpu_bridge::command::begin_command_buffer: {
                    gpu_bridge::begin_command_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<uint32_t> color_formats;
                    if (req.is_secondary && req.inherit_color_count > 0)
                    {
                        const size_t formats_bytes = static_cast<size_t>(req.inherit_color_count) * sizeof(uint32_t);
                        if (formats_bytes > size - sizeof(req))
                        {
                            return vk_error_initialization_failed;
                        }
                        color_formats.resize(req.inherit_color_count);
                        std::memcpy(color_formats.data(), payload + sizeof(req), formats_bytes);
                    }
                    return this->vulkan_.begin_command_buffer(req.command_buffer, req.flags, req.is_secondary != 0, req.inherit_view_mask,
                                                              color_formats, req.inherit_depth_format, req.inherit_stencil_format,
                                                              req.inherit_rasterization_samples, req.inherit_rendering_flags);
                }
                case gpu_bridge::command::cmd_execute_commands: {
                    gpu_bridge::cmd_execute_commands_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t ids_bytes = static_cast<size_t>(req.count) * sizeof(gpu_bridge::object_id);
                    if (ids_bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<uint64_t> secondaries(req.count);
                    if (req.count > 0)
                    {
                        std::memcpy(secondaries.data(), payload + sizeof(req), ids_bytes);
                    }
                    return this->vulkan_.cmd_execute_commands(req.command_buffer, secondaries);
                }
                case gpu_bridge::command::cmd_set_viewport: {
                    gpu_bridge::cmd_set_viewport_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    static_assert(sizeof(vulkan_host::viewport_entry) == sizeof(gpu_bridge::viewport_entry));
                    const size_t bytes = static_cast<size_t>(req.count) * sizeof(vulkan_host::viewport_entry);
                    if (bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<vulkan_host::viewport_entry> entries(req.count);
                    if (req.count > 0)
                    {
                        std::memcpy(entries.data(), payload + sizeof(req), bytes);
                    }
                    return this->vulkan_.cmd_set_viewport(req.command_buffer, req.first, req.with_count != 0, entries);
                }
                case gpu_bridge::command::cmd_set_scissor: {
                    gpu_bridge::cmd_set_scissor_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    static_assert(sizeof(vulkan_host::scissor_entry) == sizeof(gpu_bridge::scissor_entry));
                    const size_t bytes = static_cast<size_t>(req.count) * sizeof(vulkan_host::scissor_entry);
                    if (bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<vulkan_host::scissor_entry> entries(req.count);
                    if (req.count > 0)
                    {
                        std::memcpy(entries.data(), payload + sizeof(req), bytes);
                    }
                    return this->vulkan_.cmd_set_scissor(req.command_buffer, req.first, req.with_count != 0, entries);
                }
                case gpu_bridge::command::cmd_set_depth_bias: {
                    gpu_bridge::cmd_set_depth_bias_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_depth_bias(req.command_buffer, req.constant_factor, req.clamp, req.slope_factor);
                }
                case gpu_bridge::command::cmd_set_blend_constants: {
                    gpu_bridge::cmd_set_blend_constants_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_blend_constants(req.command_buffer, req.constants);
                }
                case gpu_bridge::command::cmd_set_depth_bounds: {
                    gpu_bridge::cmd_set_depth_bounds_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_depth_bounds(req.command_buffer, req.min_depth_bounds, req.max_depth_bounds);
                }
                case gpu_bridge::command::cmd_set_line_width: {
                    gpu_bridge::cmd_set_line_width_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_line_width(req.command_buffer, req.line_width);
                }
                case gpu_bridge::command::cmd_set_stencil: {
                    gpu_bridge::cmd_set_stencil_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_stencil(req.command_buffer, req.which, req.face_mask, req.value);
                }
                case gpu_bridge::command::cmd_set_stencil_op: {
                    gpu_bridge::cmd_set_stencil_op_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_stencil_op(req.command_buffer, req.face_mask, req.fail_op, req.pass_op, req.depth_fail_op,
                                                            req.compare_op);
                }
                case gpu_bridge::command::cmd_set_dynamic_u32: {
                    gpu_bridge::cmd_set_dynamic_u32_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_dynamic_u32(req.command_buffer, req.state, req.value);
                }
                case gpu_bridge::command::cmd_set_sample_mask: {
                    gpu_bridge::cmd_set_sample_mask_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_set_sample_mask(req.command_buffer, req.samples, req.mask);
                }
                case gpu_bridge::command::end_command_buffer: {
                    gpu_bridge::end_command_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.end_command_buffer(req.command_buffer);
                }
                case gpu_bridge::command::cmd_begin_render_pass: {
                    gpu_bridge::cmd_begin_render_pass_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t available = size - sizeof(req);
                    const size_t clear_bytes = static_cast<size_t>(req.clear_value_count) * sizeof(std::array<uint32_t, 4>);
                    if (req.clear_value_count > available / sizeof(std::array<uint32_t, 4>) ||
                        req.attachment_count > (available - clear_bytes) / sizeof(gpu_bridge::object_id))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<std::array<uint32_t, 4>> clear_values(req.clear_value_count);
                    std::memcpy(clear_values.data(), payload + sizeof(req), clear_bytes);
                    std::vector<uint64_t> attachments(req.attachment_count);
                    std::memcpy(attachments.data(), payload + sizeof(req) + clear_bytes, attachments.size() * sizeof(uint64_t));
                    return this->vulkan_.cmd_begin_render_pass(
                        req.command_buffer, req.render_pass, req.framebuffer,
                        vulkan_host::render_area{.x = req.x, .y = req.y, .width = req.width, .height = req.height}, req.contents,
                        clear_values, attachments);
                }
                case gpu_bridge::command::cmd_bind_pipeline: {
                    gpu_bridge::cmd_bind_pipeline_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_bind_pipeline(req.command_buffer, req.pipeline, req.bind_point);
                }
                case gpu_bridge::command::cmd_copy_buffer: {
                    gpu_bridge::cmd_copy_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t regions_bytes = static_cast<size_t>(req.region_count) * sizeof(gpu_bridge::buffer_copy_region);
                    if (regions_bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<vulkan_host::buffer_copy> regions(req.region_count);
                    size_t region_offset = sizeof(req);
                    for (auto& region : regions)
                    {
                        gpu_bridge::buffer_copy_region r{};
                        std::memcpy(&r, payload + region_offset, sizeof(r));
                        region_offset += sizeof(r);
                        region = vulkan_host::buffer_copy{.src_offset = r.src_offset, .dst_offset = r.dst_offset, .size = r.size};
                    }
                    return this->vulkan_.cmd_copy_buffer(req.command_buffer, req.src_buffer, req.dst_buffer, regions);
                }
                case gpu_bridge::command::cmd_reset_query_pool: {
                    gpu_bridge::cmd_reset_query_pool_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_reset_query_pool(req.command_buffer, req.query_pool, req.first_query, req.query_count);
                }
                case gpu_bridge::command::cmd_begin_query: {
                    gpu_bridge::cmd_begin_query_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_begin_query(req.command_buffer, req.query_pool, req.query, req.flags);
                }
                case gpu_bridge::command::cmd_end_query: {
                    gpu_bridge::cmd_end_query_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_end_query(req.command_buffer, req.query_pool, req.query);
                }
                case gpu_bridge::command::cmd_begin_query_indexed: {
                    gpu_bridge::cmd_begin_query_indexed_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_begin_query_indexed(req.command_buffer, req.query_pool, req.query, req.flags, req.index);
                }
                case gpu_bridge::command::cmd_end_query_indexed: {
                    gpu_bridge::cmd_end_query_indexed_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_end_query_indexed(req.command_buffer, req.query_pool, req.query, req.index);
                }
                case gpu_bridge::command::cmd_bind_transform_feedback_buffers: {
                    gpu_bridge::cmd_bind_transform_feedback_buffers_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t bindings_bytes = size - sizeof(req);
                    if (bindings_bytes % sizeof(gpu_bridge::transform_feedback_buffer_binding) != 0 ||
                        req.binding_count != bindings_bytes / sizeof(gpu_bridge::transform_feedback_buffer_binding))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<uint64_t> buffers(req.binding_count);
                    std::vector<uint64_t> offsets(req.binding_count);
                    std::vector<uint64_t> sizes(req.binding_count);
                    size_t cursor = sizeof(req);
                    for (uint32_t i = 0; i < req.binding_count; ++i)
                    {
                        gpu_bridge::transform_feedback_buffer_binding binding{};
                        std::memcpy(&binding, payload + cursor, sizeof(binding));
                        cursor += sizeof(binding);
                        buffers[i] = binding.buffer;
                        offsets[i] = binding.offset;
                        sizes[i] = binding.size;
                    }
                    return this->vulkan_.cmd_bind_transform_feedback_buffers(req.command_buffer, req.first_binding, buffers, offsets,
                                                                             sizes);
                }
                case gpu_bridge::command::cmd_begin_transform_feedback:
                case gpu_bridge::command::cmd_end_transform_feedback: {
                    gpu_bridge::cmd_transform_feedback_request req{};
                    if (!read(req) || req.has_counter_buffers > 1 || req.has_counter_buffer_offsets > 1)
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t counters_bytes = size - sizeof(req);
                    if (counters_bytes % sizeof(gpu_bridge::transform_feedback_counter_buffer) != 0 ||
                        req.counter_buffer_count != counters_bytes / sizeof(gpu_bridge::transform_feedback_counter_buffer))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<uint64_t> buffers(req.counter_buffer_count);
                    std::vector<uint64_t> offsets(req.counter_buffer_count);
                    size_t cursor = sizeof(req);
                    for (uint32_t i = 0; i < req.counter_buffer_count; ++i)
                    {
                        gpu_bridge::transform_feedback_counter_buffer counter{};
                        std::memcpy(&counter, payload + cursor, sizeof(counter));
                        cursor += sizeof(counter);
                        buffers[i] = counter.buffer;
                        offsets[i] = counter.offset;
                    }
                    if (static_cast<gpu_bridge::command>(command) == gpu_bridge::command::cmd_begin_transform_feedback)
                    {
                        return this->vulkan_.cmd_begin_transform_feedback(req.command_buffer, req.first_counter_buffer, buffers, offsets,
                                                                          req.has_counter_buffers != 0,
                                                                          req.has_counter_buffer_offsets != 0);
                    }
                    return this->vulkan_.cmd_end_transform_feedback(req.command_buffer, req.first_counter_buffer, buffers, offsets,
                                                                    req.has_counter_buffers != 0, req.has_counter_buffer_offsets != 0);
                }
                case gpu_bridge::command::cmd_draw_indirect_byte_count: {
                    gpu_bridge::cmd_draw_indirect_byte_count_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw_indirect_byte_count(req.command_buffer, req.instance_count, req.first_instance,
                                                                      req.counter_buffer, req.counter_buffer_offset, req.counter_offset,
                                                                      req.vertex_stride);
                }
                case gpu_bridge::command::cmd_write_timestamp: {
                    gpu_bridge::cmd_write_timestamp_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_write_timestamp(req.command_buffer, req.query_pool, req.query, req.pipeline_stage);
                }
                case gpu_bridge::command::cmd_write_timestamp2: {
                    gpu_bridge::cmd_write_timestamp2_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_write_timestamp2(req.command_buffer, req.query_pool, req.query, req.pipeline_stage);
                }
                case gpu_bridge::command::cmd_copy_query_pool_results: {
                    gpu_bridge::cmd_copy_query_pool_results_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_copy_query_pool_results(req.command_buffer, req.query_pool, req.first_query, req.query_count,
                                                                     req.destination_buffer, req.destination_offset, req.stride, req.flags);
                }
                case gpu_bridge::command::cmd_dispatch: {
                    gpu_bridge::cmd_dispatch_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_dispatch(req.command_buffer, req.group_count_x, req.group_count_y, req.group_count_z);
                }
                case gpu_bridge::command::cmd_dispatch_base: {
                    gpu_bridge::cmd_dispatch_base_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_dispatch_base(req.command_buffer, {req.base_group_x, req.base_group_y, req.base_group_z},
                                                           {req.group_count_x, req.group_count_y, req.group_count_z});
                }
                case gpu_bridge::command::cmd_dispatch_indirect: {
                    gpu_bridge::cmd_dispatch_indirect_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_dispatch_indirect(req.command_buffer, req.buffer, req.offset);
                }
                case gpu_bridge::command::cmd_push_constants: {
                    gpu_bridge::cmd_push_constants_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const auto data_bytes = std::min<uint64_t>(req.size, size - sizeof(req));
                    return this->vulkan_.cmd_push_constants(req.command_buffer, req.pipeline_layout, req.stage_flags, req.offset,
                                                            static_cast<uint32_t>(data_bytes), payload + sizeof(req));
                }
                case gpu_bridge::command::cmd_draw: {
                    gpu_bridge::cmd_draw_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw(req.command_buffer, req.vertex_count, req.instance_count, req.first_vertex,
                                                  req.first_instance);
                }
                case gpu_bridge::command::cmd_bind_vertex_buffers: {
                    gpu_bridge::cmd_bind_vertex_buffers_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t bindings_bytes = static_cast<size_t>(req.binding_count) * sizeof(gpu_bridge::vertex_buffer_binding);
                    if (bindings_bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<uint64_t> buffer_ids(req.binding_count);
                    std::vector<uint64_t> offsets(req.binding_count);
                    auto buffer_id_out = buffer_ids.begin();
                    auto offset_out = offsets.begin();
                    size_t binding_offset = sizeof(req);
                    for (uint32_t i = 0; i < req.binding_count; ++i)
                    {
                        gpu_bridge::vertex_buffer_binding vb{};
                        std::memcpy(&vb, payload + binding_offset, sizeof(vb));
                        binding_offset += sizeof(vb);
                        *buffer_id_out = vb.buffer;
                        *offset_out = vb.offset;
                        ++buffer_id_out;
                        ++offset_out;
                    }
                    return this->vulkan_.cmd_bind_vertex_buffers(req.command_buffer, req.first_binding, req.binding_count,
                                                                 buffer_ids.data(), offsets.data());
                }
                case gpu_bridge::command::cmd_bind_vertex_buffers2: {
                    gpu_bridge::cmd_bind_vertex_buffers2_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t bindings_bytes = static_cast<size_t>(req.binding_count) * sizeof(gpu_bridge::vertex_buffer_binding2);
                    if (bindings_bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    // Reused scratch (single emulator thread, no reentrancy) - this path runs ~40k times/s
                    // in heavy scenes, so a per-call heap allocation here is pure overhead.
                    static thread_local std::vector<uint64_t> buffer_ids;
                    static thread_local std::vector<uint64_t> offsets;
                    static thread_local std::vector<uint64_t> sizes;
                    static thread_local std::vector<uint64_t> strides;
                    buffer_ids.resize(req.binding_count);
                    offsets.resize(req.binding_count);
                    sizes.resize(req.binding_count);
                    strides.resize(req.binding_count);
                    auto buffer_id_out = buffer_ids.begin();
                    auto offset_out = offsets.begin();
                    auto size_out = sizes.begin();
                    auto stride_out = strides.begin();
                    size_t binding_offset = sizeof(req);
                    for (uint32_t i = 0; i < req.binding_count; ++i)
                    {
                        gpu_bridge::vertex_buffer_binding2 vb{};
                        std::memcpy(&vb, payload + binding_offset, sizeof(vb));
                        binding_offset += sizeof(vb);
                        *buffer_id_out = vb.buffer;
                        *offset_out = vb.offset;
                        *size_out = vb.size;
                        *stride_out = vb.stride;
                        ++buffer_id_out;
                        ++offset_out;
                        ++size_out;
                        ++stride_out;
                    }
                    return this->vulkan_.cmd_bind_vertex_buffers2(req.command_buffer, req.first_binding, req.binding_count,
                                                                  buffer_ids.data(), offsets.data(), req.has_sizes ? sizes.data() : nullptr,
                                                                  req.has_strides ? strides.data() : nullptr);
                }
                case gpu_bridge::command::cmd_bind_index_buffer: {
                    gpu_bridge::cmd_bind_index_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_bind_index_buffer(req.command_buffer, req.buffer, req.offset, req.size, req.index_type);
                }
                case gpu_bridge::command::cmd_draw_indexed: {
                    gpu_bridge::cmd_draw_indexed_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw_indexed(req.command_buffer, req.index_count, req.instance_count, req.first_index,
                                                          req.vertex_offset, req.first_instance);
                }
                case gpu_bridge::command::cmd_draw_indexed_indirect: {
                    gpu_bridge::cmd_draw_indexed_indirect_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw_indexed_indirect(req.command_buffer, req.buffer, req.offset, req.draw_count, req.stride);
                }
                case gpu_bridge::command::cmd_draw_indexed_indirect_count: {
                    gpu_bridge::cmd_draw_indexed_indirect_count_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw_indexed_indirect_count(req.command_buffer, req.buffer, req.offset, req.count_buffer,
                                                                         req.count_buffer_offset, req.max_draw_count, req.stride);
                }
                case gpu_bridge::command::cmd_draw_indirect: {
                    gpu_bridge::cmd_draw_indirect_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw_indirect(req.command_buffer, req.buffer, req.offset, req.draw_count, req.stride);
                }
                case gpu_bridge::command::cmd_draw_indirect_count: {
                    gpu_bridge::cmd_draw_indirect_count_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_draw_indirect_count(req.command_buffer, req.buffer, req.offset, req.count_buffer,
                                                                 req.count_buffer_offset, req.max_draw_count, req.stride);
                }
                case gpu_bridge::command::cmd_bind_descriptor_sets: {
                    gpu_bridge::cmd_bind_descriptor_sets_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t ids_bytes = static_cast<size_t>(req.set_count) * sizeof(gpu_bridge::object_id);
                    const size_t offsets_bytes = static_cast<size_t>(req.dynamic_offset_count) * sizeof(uint32_t);
                    if (ids_bytes + offsets_bytes > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    // Reused scratch (single emulator thread, no reentrancy) - this path runs ~100k times/s
                    // in heavy scenes, so a per-call heap allocation here is pure overhead.
                    static thread_local std::vector<uint64_t> sets;
                    static thread_local std::vector<uint32_t> dynamic_offsets;
                    sets.resize(req.set_count);
                    if (req.set_count > 0)
                    {
                        std::memcpy(sets.data(), payload + sizeof(req), ids_bytes);
                    }
                    dynamic_offsets.resize(req.dynamic_offset_count);
                    if (req.dynamic_offset_count > 0)
                    {
                        std::memcpy(dynamic_offsets.data(), payload + sizeof(req) + ids_bytes, offsets_bytes);
                    }
                    return this->vulkan_.cmd_bind_descriptor_sets(req.command_buffer, req.pipeline_layout, req.first_set, sets,
                                                                  req.bind_point, dynamic_offsets);
                }
                case gpu_bridge::command::cmd_push_descriptor_set: {
                    gpu_bridge::cmd_push_descriptor_set_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t available = size - sizeof(req);
                    if (req.write_count > available / sizeof(gpu_bridge::descriptor_write))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t writes_bytes = static_cast<size_t>(req.write_count) * sizeof(gpu_bridge::descriptor_write);
                    if (req.inline_uniform_data_size > available - writes_bytes)
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<vulkan_host::descriptor_write> writes{};
                    if (!decode_descriptor_writes(payload + sizeof(req), req.write_count, payload + sizeof(req) + writes_bytes,
                                                  req.inline_uniform_data_size, writes))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_push_descriptor_set(req.command_buffer, req.pipeline_layout, req.bind_point, req.set, writes);
                }
                case gpu_bridge::command::cmd_end_render_pass: {
                    gpu_bridge::cmd_end_render_pass_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_end_render_pass(req.command_buffer);
                }
                case gpu_bridge::command::cmd_next_subpass: {
                    gpu_bridge::cmd_next_subpass_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_next_subpass(req.command_buffer, req.contents);
                }
                case gpu_bridge::command::cmd_begin_rendering: {
                    gpu_bridge::cmd_begin_rendering_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const size_t total =
                        static_cast<size_t>(req.color_attachment_count) + (req.has_depth ? 1u : 0u) + (req.has_stencil ? 1u : 0u);
                    if (total * sizeof(gpu_bridge::rendering_attachment) > size - sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }

                    const auto convert = [&](size_t index) {
                        gpu_bridge::rendering_attachment w{};
                        std::memcpy(&w, payload + sizeof(req) + index * sizeof(w), sizeof(w));
                        vulkan_host::rendering_attachment a{};
                        a.image_view = w.image_view;
                        a.resolve_image_view = w.resolve_image_view;
                        a.image_layout = w.image_layout;
                        a.resolve_image_layout = w.resolve_image_layout;
                        a.resolve_mode = w.resolve_mode;
                        a.load_op = w.load_op;
                        a.store_op = w.store_op;
                        std::memcpy(a.clear_value.data(), w.clear_value.data(), sizeof(a.clear_value));
                        return a;
                    };

                    size_t next = 0;
                    std::vector<vulkan_host::rendering_attachment> color(req.color_attachment_count);
                    for (auto& attachment : color)
                    {
                        attachment = convert(next++);
                    }
                    vulkan_host::rendering_attachment depth{};
                    vulkan_host::rendering_attachment stencil{};
                    if (req.has_depth)
                    {
                        depth = convert(next++);
                    }
                    if (req.has_stencil)
                    {
                        stencil = convert(next++);
                    }

                    return this->vulkan_.cmd_begin_rendering(req.command_buffer, req.render_area_x, req.render_area_y,
                                                             req.render_area_width, req.render_area_height, req.layer_count, req.view_mask,
                                                             req.flags, color, req.has_depth ? &depth : nullptr,
                                                             req.has_stencil ? &stencil : nullptr);
                }
                case gpu_bridge::command::cmd_end_rendering: {
                    gpu_bridge::cmd_end_rendering_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_end_rendering(req.command_buffer);
                }
                case gpu_bridge::command::cmd_fill_buffer: {
                    gpu_bridge::cmd_fill_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_fill_buffer(req.command_buffer, req.buffer, req.offset, req.size, req.data);
                }
                case gpu_bridge::command::cmd_pipeline_barrier: {
                    gpu_bridge::object_id command_buffer{};
                    if (!read(command_buffer))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::span<const std::byte> rest{payload + sizeof(command_buffer), size - sizeof(command_buffer)};
                    parsed_dependency dependency{};
                    if (!parse_dependency(rest, dependency) || !rest.empty())
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_pipeline_barrier(command_buffer, dependency.view());
                }
                case gpu_bridge::command::cmd_set_event: {
                    gpu_bridge::cmd_set_event_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::span<const std::byte> rest{payload + sizeof(req), size - sizeof(req)};
                    if (req.legacy)
                    {
                        return rest.empty() ? this->vulkan_.cmd_set_event(req.command_buffer, req.event, nullptr, req.legacy_stage_mask)
                                            : vk_error_initialization_failed;
                    }
                    parsed_dependency dependency{};
                    if (!parse_dependency(rest, dependency) || !rest.empty())
                    {
                        return vk_error_initialization_failed;
                    }
                    const auto view = dependency.view();
                    return this->vulkan_.cmd_set_event(req.command_buffer, req.event, &view, 0);
                }
                case gpu_bridge::command::cmd_reset_event: {
                    gpu_bridge::cmd_reset_event_request req{};
                    if (!read(req) || size != sizeof(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_reset_event(req.command_buffer, req.event, req.stage_mask, req.legacy != 0);
                }
                case gpu_bridge::command::cmd_wait_events: {
                    gpu_bridge::cmd_wait_events_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    std::span<const std::byte> rest{payload + sizeof(req), size - sizeof(req)};
                    const size_t event_bytes = static_cast<size_t>(req.event_count) * sizeof(gpu_bridge::object_id);
                    if (event_bytes > rest.size())
                    {
                        return vk_error_initialization_failed;
                    }
                    std::vector<uint64_t> events(req.event_count);
                    std::memcpy(events.data(), rest.data(), event_bytes);
                    rest = rest.subspan(event_bytes);

                    const size_t dependency_count = req.legacy ? 1 : req.event_count;
                    std::vector<parsed_dependency> parsed(dependency_count);
                    for (auto& dependency : parsed)
                    {
                        if (!parse_dependency(rest, dependency))
                        {
                            return vk_error_initialization_failed;
                        }
                    }
                    if (!rest.empty())
                    {
                        return vk_error_initialization_failed;
                    }

                    std::vector<vulkan_host::dependency_info> dependencies{};
                    dependencies.reserve(parsed.size());
                    std::ranges::transform(parsed, std::back_inserter(dependencies),
                                           [](const parsed_dependency& dependency) { return dependency.view(); });
                    return this->vulkan_.cmd_wait_events(req.command_buffer, events, dependencies, req.legacy != 0,
                                                         req.legacy_src_stage_mask, req.legacy_dst_stage_mask);
                }
                case gpu_bridge::command::cmd_clear_color_image: {
                    gpu_bridge::cmd_clear_color_image_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_clear_color_image(req.command_buffer, req.image, req.image_layout, req.color_r, req.color_g,
                                                               req.color_b, req.color_a, to_host_range(req.subresource));
                }
                case gpu_bridge::command::cmd_clear_attachments: {
                    gpu_bridge::cmd_clear_attachments_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_clear_attachments(req.command_buffer, req.attachment_count, req.rect_count,
                                                               payload + sizeof(req), size - sizeof(req));
                }
                case gpu_bridge::command::cmd_clear_depth_stencil_image: {
                    gpu_bridge::cmd_clear_depth_stencil_image_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    return this->vulkan_.cmd_clear_depth_stencil_image(req.command_buffer, req.image, req.image_layout, req.depth,
                                                                       req.stencil, to_host_range(req.subresource));
                }
                case gpu_bridge::command::cmd_copy_image_to_buffer: {
                    gpu_bridge::cmd_copy_image_to_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const vulkan_host::buffer_image_copy_region region{
                        .buffer_offset = req.buffer_offset,
                        .buffer_row_length = req.buffer_row_length,
                        .buffer_image_height = req.buffer_image_height,
                        .image_offset_x = req.image_offset_x,
                        .image_offset_y = req.image_offset_y,
                        .image_offset_z = req.image_offset_z,
                        .width = req.width,
                        .height = req.height,
                        .depth = req.depth,
                        .mip_level = req.mip_level,
                        .base_array_layer = req.base_array_layer,
                        .layer_count = req.layer_count,
                        .aspect_mask = req.aspect_mask,
                    };
                    return this->vulkan_.cmd_copy_image_to_buffer(req.command_buffer, req.image, req.image_layout, req.buffer, region);
                }
                case gpu_bridge::command::cmd_copy_buffer_to_image: {
                    gpu_bridge::cmd_copy_buffer_to_image_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const vulkan_host::buffer_image_copy_region region{
                        .buffer_offset = req.buffer_offset,
                        .buffer_row_length = req.buffer_row_length,
                        .buffer_image_height = req.buffer_image_height,
                        .image_offset_x = req.image_offset_x,
                        .image_offset_y = req.image_offset_y,
                        .image_offset_z = req.image_offset_z,
                        .width = req.width,
                        .height = req.height,
                        .depth = req.depth,
                        .mip_level = req.mip_level,
                        .base_array_layer = req.base_array_layer,
                        .layer_count = req.layer_count,
                        .aspect_mask = req.aspect_mask,
                    };
                    return this->vulkan_.cmd_copy_buffer_to_image(req.command_buffer, req.buffer, req.image, req.image_layout, region);
                }
                case gpu_bridge::command::cmd_resolve_image: {
                    gpu_bridge::cmd_resolve_image_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const vulkan_host::image_copy_region region{
                        .src_aspect_mask = req.src_aspect_mask,
                        .src_mip_level = req.src_mip_level,
                        .src_base_array_layer = req.src_base_array_layer,
                        .src_layer_count = req.src_layer_count,
                        .src_offset_x = req.src_offset_x,
                        .src_offset_y = req.src_offset_y,
                        .src_offset_z = req.src_offset_z,
                        .dst_aspect_mask = req.dst_aspect_mask,
                        .dst_mip_level = req.dst_mip_level,
                        .dst_base_array_layer = req.dst_base_array_layer,
                        .dst_layer_count = req.dst_layer_count,
                        .dst_offset_x = req.dst_offset_x,
                        .dst_offset_y = req.dst_offset_y,
                        .dst_offset_z = req.dst_offset_z,
                        .width = req.width,
                        .height = req.height,
                        .depth = req.depth,
                    };
                    return this->vulkan_.cmd_resolve_image(req.command_buffer, req.src_image, req.src_layout, req.dst_image, req.dst_layout,
                                                           region);
                }
                case gpu_bridge::command::cmd_copy_image: {
                    gpu_bridge::cmd_copy_image_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const vulkan_host::image_copy_region region{
                        .src_aspect_mask = req.src_aspect_mask,
                        .src_mip_level = req.src_mip_level,
                        .src_base_array_layer = req.src_base_array_layer,
                        .src_layer_count = req.src_layer_count,
                        .src_offset_x = req.src_offset_x,
                        .src_offset_y = req.src_offset_y,
                        .src_offset_z = req.src_offset_z,
                        .dst_aspect_mask = req.dst_aspect_mask,
                        .dst_mip_level = req.dst_mip_level,
                        .dst_base_array_layer = req.dst_base_array_layer,
                        .dst_layer_count = req.dst_layer_count,
                        .dst_offset_x = req.dst_offset_x,
                        .dst_offset_y = req.dst_offset_y,
                        .dst_offset_z = req.dst_offset_z,
                        .width = req.width,
                        .height = req.height,
                        .depth = req.depth,
                    };
                    return this->vulkan_.cmd_copy_image(req.command_buffer, req.src_image, req.src_layout, req.dst_image, req.dst_layout,
                                                        region);
                }
                case gpu_bridge::command::cmd_blit_image: {
                    gpu_bridge::cmd_blit_image_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const vulkan_host::image_blit_region region{
                        .src_aspect_mask = req.src_aspect_mask,
                        .src_mip_level = req.src_mip_level,
                        .src_base_array_layer = req.src_base_array_layer,
                        .src_layer_count = req.src_layer_count,
                        .src_offset_x0 = req.src_offset_x0,
                        .src_offset_y0 = req.src_offset_y0,
                        .src_offset_z0 = req.src_offset_z0,
                        .src_offset_x1 = req.src_offset_x1,
                        .src_offset_y1 = req.src_offset_y1,
                        .src_offset_z1 = req.src_offset_z1,
                        .dst_aspect_mask = req.dst_aspect_mask,
                        .dst_mip_level = req.dst_mip_level,
                        .dst_base_array_layer = req.dst_base_array_layer,
                        .dst_layer_count = req.dst_layer_count,
                        .dst_offset_x0 = req.dst_offset_x0,
                        .dst_offset_y0 = req.dst_offset_y0,
                        .dst_offset_z0 = req.dst_offset_z0,
                        .dst_offset_x1 = req.dst_offset_x1,
                        .dst_offset_y1 = req.dst_offset_y1,
                        .dst_offset_z1 = req.dst_offset_z1,
                        .filter = req.filter,
                    };
                    return this->vulkan_.cmd_blit_image(req.command_buffer, req.src_image, req.src_layout, req.dst_image, req.dst_layout,
                                                        region);
                }
                case gpu_bridge::command::cmd_update_buffer: {
                    gpu_bridge::cmd_update_buffer_request req{};
                    if (!read(req))
                    {
                        return vk_error_initialization_failed;
                    }
                    const auto data_bytes = std::min<uint64_t>(req.size, size - sizeof(req));
                    return this->vulkan_.cmd_update_buffer(req.command_buffer, req.buffer, req.offset, payload + sizeof(req),
                                                           static_cast<uint32_t>(data_bytes));
                }
                default:
                    win_emu.log.warn("[gpu-bridge] record_commands: unsupported command 0x%X\n", command);
                    return vk_error_initialization_failed;
                }
            }

            // Replays a batched command-buffer recording: one IOCTL carries the whole begin->cmds->end
            // stream, amortising the per-command boundary crossing. See ioctl_record_commands.
            NTSTATUS handle_record_commands(windows_emulator& win_emu, const io_device_context& context)
            {
                if (!context.input_buffer || context.input_buffer_length == 0 || context.input_buffer_length > max_recorded_command_bytes)
                {
                    return STATUS_INVALID_PARAMETER;
                }

                std::vector<std::byte> stream(context.input_buffer_length);
                win_emu.emu().read_memory(context.input_buffer, stream.data(), stream.size());

                const int32_t result = this->execute_recorded_commands(win_emu, stream, true, std::nullopt).first_failure;
                return write_output(win_emu, context, gpu_bridge::result_response{.vk_result = result, .reserved = 0});
            }

            // Every recorded command starts with the command buffer it is recorded into.
            struct recorded_commands_result
            {
                int32_t first_failure{};
                bool matches_expected{true};
            };

            // When replaying, expected_results holds what each command returned when it was first recorded.
            recorded_commands_result execute_recorded_commands(windows_emulator& win_emu, const std::span<const std::byte> stream,
                                                               const bool keep_recorded,
                                                               const std::optional<std::span<const int32_t>> expected_results)
            {
                recorded_commands_result outcome{};
                size_t offset = 0;
                size_t index = 0;
                while (offset + sizeof(gpu_bridge::command_record_header) <= stream.size())
                {
                    const size_t record_offset = offset;
                    gpu_bridge::command_record_header header{};
                    std::memcpy(&header, stream.data() + offset, sizeof(header));
                    offset += sizeof(header);
                    if (header.size > stream.size() - offset)
                    {
                        break; // truncated / malformed record
                    }

                    gpu_bridge::object_id command_buffer{};
                    if (keep_recorded && header.size >= sizeof(command_buffer))
                    {
                        std::memcpy(&command_buffer, stream.data() + offset, sizeof(command_buffer));
                        this->vulkan_.capture_references(command_buffer);
                    }

                    const int32_t r = this->execute_recorded_command(win_emu, header.command, stream.data() + offset, header.size);
                    if (r != 0 && outcome.first_failure == 0)
                    {
                        outcome.first_failure = r;
                    }

                    if (command_buffer != 0)
                    {
                        this->vulkan_.capture_references(0);
                        this->vulkan_.append_recorded_command(command_buffer, stream.subspan(record_offset, sizeof(header) + header.size),
                                                              r);
                    }

                    if (expected_results && (index >= expected_results->size() || (*expected_results)[index] != r))
                    {
                        outcome.matches_expected = false;
                        return outcome;
                    }

                    offset += header.size;
                    ++index;
                }

                outcome.matches_expected = !expected_results || (offset == stream.size() && index == expected_results->size());
                return outcome;
            }

            NTSTATUS handle_get_surface_capabilities(windows_emulator& win_emu, const io_device_context& context)
            {
                using response_t = gpu_bridge::get_surface_capabilities_response;
                gpu_bridge::get_surface_capabilities_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const size_t capacity = std::min<size_t>(context.output_buffer_length - sizeof(response_t), max_readback_bytes);
                std::vector<std::byte> caps(capacity);
                std::optional<std::pair<uint32_t, uint32_t>> current_extent{};
                if (const auto window = this->surface_windows_.find(request.surface); window != this->surface_windows_.end())
                {
                    if (const auto extent = win_emu.ui().vulkan_surface_extent(window->second))
                    {
                        current_extent = std::pair{extent->width, extent->height};
                    }
                }

                const int32_t result = this->vulkan_.get_surface_capabilities(request.physical_device, request.surface, caps.data(),
                                                                              caps.size(), current_extent);

                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response_t{.vk_result = result, .reserved = 0});
                const size_t written = result == 0 ? caps.size() : 0;
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), caps.data(), written);
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + written));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_surface_support(windows_emulator& win_emu, const io_device_context& context)
            {
                gpu_bridge::get_surface_support_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }

                uint32_t supported = 0;
                const int32_t result =
                    this->vulkan_.get_surface_support(request.physical_device, request.surface, request.queue_family_index, supported);
                return write_output(win_emu, context,
                                    gpu_bridge::get_surface_support_response{.vk_result = result, .supported = supported});
            }

            NTSTATUS handle_get_surface_formats(windows_emulator& win_emu, const io_device_context& context)
            {
                using response_t = gpu_bridge::get_surface_formats_response;
                gpu_bridge::get_surface_formats_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto capacity = static_cast<uint32_t>(
                    std::min<uint64_t>((context.output_buffer_length - sizeof(response_t)) / sizeof(gpu_bridge::surface_format),
                                       max_array_readback_bytes / sizeof(gpu_bridge::surface_format)));
                const uint32_t max_count = std::min(request.max_count, capacity);
                std::vector<vulkan_host::surface_format> formats(max_count);
                uint32_t count = 0;
                const int32_t result =
                    this->vulkan_.get_surface_formats(request.physical_device, request.surface, std::span{formats}, count);

                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response_t{.vk_result = result, .count = count});
                const uint32_t written = std::min(count, max_count);
                if (written > 0)
                {
                    std::vector<gpu_bridge::surface_format> wire(written);
                    for (uint32_t i = 0; i < written; ++i)
                    {
                        wire[i] = {.format = formats[i].format, .color_space = formats[i].color_space};
                    }
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), wire.data(), wire.size() * sizeof(wire.front()));
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + written * sizeof(gpu_bridge::surface_format)));
                return STATUS_SUCCESS;
            }

            NTSTATUS handle_get_surface_present_modes(windows_emulator& win_emu, const io_device_context& context)
            {
                using response_t = gpu_bridge::get_surface_present_modes_response;
                gpu_bridge::get_surface_present_modes_request request{};
                if (!read_input(win_emu, context, request))
                {
                    return STATUS_INVALID_PARAMETER;
                }
                if (!context.output_buffer || context.output_buffer_length < sizeof(response_t))
                {
                    return STATUS_BUFFER_TOO_SMALL;
                }

                const auto capacity = static_cast<uint32_t>(std::min<uint64_t>(
                    (context.output_buffer_length - sizeof(response_t)) / sizeof(uint32_t), max_array_readback_bytes / sizeof(uint32_t)));
                const uint32_t max_count = std::min(request.max_count, capacity);
                std::vector<uint32_t> modes(max_count);
                uint32_t count = 0;
                const int32_t result =
                    this->vulkan_.get_surface_present_modes(request.physical_device, request.surface, std::span{modes}, count);

                emulator_object<response_t>{win_emu.emu(), context.output_buffer}.write(response_t{.vk_result = result, .count = count});
                const uint32_t written = std::min(count, max_count);
                if (written > 0)
                {
                    win_emu.emu().write_memory(context.output_buffer + sizeof(response_t), modes.data(), written * sizeof(uint32_t));
                }
                set_information(context, static_cast<ULONG>(sizeof(response_t) + written * sizeof(uint32_t)));
                return STATUS_SUCCESS;
            }
        };
    }

    std::unique_ptr<io_device> create_gpu_bridge(const device_creation_context&)
    {
        return std::make_unique<gpu_bridge_device>();
    }
}
