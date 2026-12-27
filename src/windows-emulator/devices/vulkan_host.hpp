#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace sogen
{
    namespace utils
    {
        class buffer_serializer;
        class buffer_deserializer;
    }

    // Thin host-side wrapper around the real Vulkan driver. Owns the dynamically loaded loader and
    // the mapping from opaque object ids (handed to the guest) to live Vulkan handles, so raw host
    // pointers never cross the bridge.
    //
    // This interface is deliberately free of emulator/guest-Windows types: its implementation
    // includes the host <vulkan/vulkan_core.h> and the platform dynamic loader, which must not be
    // mixed with the emulated Windows definitions used elsewhere in windows-emulator. VkResult is
    // surfaced as int32_t for the same reason.
    class vulkan_host
    {
      public:
        struct memory_range
        {
            uint64_t memory{};
            uint64_t offset{};
            uint64_t size{};
        };

        vulkan_host();
        ~vulkan_host();

        vulkan_host(const vulkan_host&) = delete;
        vulkan_host& operator=(const vulkan_host&) = delete;
        vulkan_host(vulkan_host&&) = delete;
        vulkan_host& operator=(vulkan_host&&) = delete;

        // Binds the host Vulkan loader on first use. A null get_instance_proc_addr loads the platform's
        // default loader; otherwise the given vkGetInstanceProcAddr is used, e.g. for a custom driver the
        // embedder loaded. Later calls have no effect.
        void load(void* get_instance_proc_addr);

        void set_conserve_guest_address_space(bool conserve);

        // False if no Vulkan driver could be loaded on the host.
        bool available() const;

        // Saves the live objects so that deserialize can re-create them under the same ids. Waits for every device to go
        // idle first. Throws for object types snapshots do not support yet. Imported memory aliases guest memory, which
        // the snapshot does not contain: imported_host_pointer hands out where that memory lives after the restore.
        struct restore_callbacks
        {
            std::function<void*(uint64_t memory)> imported_host_pointer{};
            // A native surface for the window the surface was created for.
            std::function<uint64_t(uint64_t surface, uint64_t instance)> create_native_surface{};
            // Re-records what was recorded into a command buffer since it was last begun or reset, with what each command
            // returned then. A command buffer invalidated by a destroyed object may fail where it did not before.
            std::function<void(uint64_t command_buffer, std::span<const std::byte> commands, std::span<const int32_t> results,
                               bool invalidated)>
                replay_commands{};
        };

        // Waits for all submitted GPU work, which serialize requires. It throws if that work waits for later guest work.
        void quiesce();
        void serialize(utils::buffer_serializer& buffer) const;
        void deserialize(utils::buffer_deserializer& buffer, const restore_callbacks& callbacks);

        // Keeps a recorded command, in the bridge's record format, so that snapshots can re-record the command buffer.
        // While a command recorded into command_buffer runs, the objects it looks up are noted. 0 stops noting them.
        void capture_references(uint64_t command_buffer);
        std::vector<std::byte> recorded_commands(uint64_t command_buffer) const;
        std::vector<int32_t> recorded_results(uint64_t command_buffer) const;
        bool can_reset_command_buffer(uint64_t command_buffer) const;
        void append_recorded_command(uint64_t command_buffer, std::span<const std::byte> command, int32_t result);

        int32_t create_instance(std::span<const std::string> extensions, uint64_t& out_instance);
        bool get_native_instance_handle(uint64_t instance, uint64_t& out_handle) const;
        void destroy_instance(uint64_t instance);

        // Reports the host physical devices for the instance. out_count always receives the true
        // device count; up to out_devices.size() ids are written. Ids are stable across calls.
        int32_t enumerate_physical_devices(uint64_t instance, std::span<uint64_t> out_devices, uint32_t& out_count);

        // Writes up to out_size bytes of the device's VkPhysicalDeviceProperties into out. When
        // guest_is_32bit is set, the struct is repacked into the guest's 32-bit (WoW64) ABI layout.
        int32_t get_physical_device_properties(uint64_t physical_device, void* out, size_t out_size, bool guest_is_32bit);

        // Real VkFormatProperties feature flags for the given VkFormat.
        int32_t get_physical_device_format_properties(uint64_t physical_device, uint32_t format, uint32_t& out_linear,
                                                      uint32_t& out_optimal, uint32_t& out_buffer);

        // Real VkImageFormatProperties (incl. supported sampleCounts) for the image config.
        struct image_format_properties
        {
            uint32_t max_mip_levels;
            uint32_t max_array_layers;
            uint32_t sample_counts;
            uint32_t max_extent_width;
            uint32_t max_extent_height;
            uint32_t max_extent_depth;
            uint64_t max_resource_size;
        };

        int32_t get_physical_device_image_format_properties(uint64_t physical_device, uint32_t format, uint32_t type, uint32_t tiling,
                                                            uint32_t usage, uint32_t flags, image_format_properties& out);

        // Writes the device's queue families in the bridge wire format into out (sized in bytes).
        // out_count always receives the true family count.
        int32_t get_queue_family_properties(uint64_t physical_device, bool query_ownership_transfer, void* out, size_t out_size,
                                            uint32_t& out_count);

        // Writes the device's real VkExtensionProperties array into out (sized in bytes); out_count
        // always receives the true device-extension count.
        int32_t enumerate_device_extension_properties(uint64_t physical_device, void* out, size_t out_size, uint32_t& out_count);

        int32_t get_physical_device_cooperative_matrix_properties(uint64_t physical_device, void* out, size_t out_size, uint32_t max_count,
                                                                  bool has_entries, uint32_t& out_count);
        int32_t get_physical_device_fragment_shading_rates(uint64_t physical_device, void* out, size_t out_size, uint32_t max_count,
                                                           bool has_entries, uint32_t& out_count);
        int32_t get_physical_device_calibrateable_time_domains(uint64_t physical_device, std::span<uint32_t> out_domains,
                                                               uint32_t max_count, bool has_entries, uint32_t& out_count);
        int32_t get_calibrated_timestamps(uint64_t device, std::span<const uint32_t> time_domains, std::span<uint64_t> timestamps,
                                          uint64_t& max_deviation);

        // Queries vkGetPhysicalDeviceFeatures2 for the pNext chain the guest described. in_records is a
        // packed array of `struct_count` feature_chain_record {sType, body_size} (guest-supplied,
        // pad-free body sizes). out_blob receives, in the same order, one record + body bytes per entry
        // with the device's real feature values (body_size 0 for structs the host does not know).
        // spoof_missing_features additionally reports the features DXVK requires as supported.
        int32_t get_physical_device_features2(uint64_t physical_device, const void* in_records, size_t in_records_size,
                                              uint32_t struct_count, bool spoof_missing_features, std::vector<std::byte>& out_blob);

        // Same chain convention as get_physical_device_features2, but for the property structs chained on
        // VkPhysicalDeviceProperties2 (e.g. VkPhysicalDeviceRobustness2PropertiesEXT). The base
        // VkPhysicalDeviceProperties is not included here (fetched via get_physical_device_properties).
        int32_t get_physical_device_properties2(uint64_t physical_device, const void* in_records, size_t in_records_size,
                                                uint32_t struct_count, std::vector<std::byte>& out_blob);

        // Creates a logical device with a single queue family (queue_count queues, default priority),
        // enabling the given device extensions (extension_blob = `extension_count` NUL-terminated names)
        // and features (feature_blob = `feature_struct_count` feature_chain_record + body entries, same
        // format as get_physical_device_features2). out_device receives a fresh object id, or 0 on failure.
        // spoof_missing_features must match the feature query the guest's request is based on.
        int32_t create_device(uint64_t physical_device, const void* queue_entries, size_t queue_entry_count, const void* extension_blob,
                              size_t extension_blob_size, uint32_t extension_count, const void* feature_blob, size_t feature_blob_size,
                              uint32_t feature_struct_count, bool spoof_missing_features, uint64_t& out_device);
        void destroy_device(uint64_t device);

        // Resolves a queue created with the device; out_queue receives a stable object id.
        int32_t get_device_queue(uint64_t device, uint32_t queue_family_index, uint32_t queue_index, uint64_t& out_queue);

        int32_t create_command_pool(uint64_t device, uint32_t queue_family_index, uint32_t flags, uint64_t& out_pool);
        void destroy_command_pool(uint64_t device, uint64_t pool);

        // Allocates a single command buffer from the pool (level 0 = primary, 1 = secondary).
        int32_t allocate_command_buffer(uint64_t device, uint64_t pool, uint32_t level, uint64_t& out_command_buffer);
        void free_command_buffer(uint64_t device, uint64_t pool, uint64_t command_buffer);

        // is_secondary supplies the dynamic-rendering inheritance (attachment formats) the secondary renders to.
        int32_t begin_command_buffer(uint64_t command_buffer, uint32_t flags, bool is_secondary, uint32_t view_mask,
                                     std::span<const uint32_t> color_formats, uint32_t depth_format, uint32_t stencil_format,
                                     uint32_t rasterization_samples, uint32_t rendering_flags);
        int32_t cmd_execute_commands(uint64_t command_buffer, std::span<const uint64_t> secondaries);
        int32_t end_command_buffer(uint64_t command_buffer);
        int32_t reset_command_pool(uint64_t device, uint64_t pool, uint32_t flags);
        int32_t reset_command_buffer(uint64_t command_buffer, uint32_t flags);

        int32_t create_fence(uint64_t device, uint32_t flags, uint64_t& out_fence);
        void destroy_fence(uint64_t device, uint64_t fence);
        int32_t reset_fence(uint64_t device, uint64_t fence);
        int32_t create_event(uint64_t device, uint32_t flags, uint64_t& out_event);
        void destroy_event(uint64_t device, uint64_t event);
        int32_t get_event_status(uint64_t event);
        int32_t set_event(uint64_t device, uint64_t event);
        int32_t reset_event(uint64_t device, uint64_t event);

        int32_t create_semaphore(uint64_t device, uint32_t flags, uint32_t semaphore_type, uint64_t initial_value, uint64_t& out_semaphore);
        void destroy_semaphore(uint64_t device, uint64_t semaphore);
        int32_t get_semaphore_counter_value(uint64_t device, uint64_t semaphore, uint64_t& out_value);
        int32_t signal_semaphore(uint64_t device, uint64_t semaphore, uint64_t value);
        int32_t wait_semaphores(uint64_t device, uint32_t flags, const void* entries, uint32_t count, uint64_t timeout);
        // Waits as wait_semaphores does, but on a host thread, so the caller's locks stay free while the GPU works. The
        // result reads semaphore_wait_pending until the wait ends; on_done runs on that thread once it is in.
        // Destroying the device or a waited semaphore ends the wait first, with VK_ERROR_INITIALIZATION_FAILED, as
        // wait_semaphores reports objects that are gone.
        static constexpr int32_t semaphore_wait_pending = INT32_MIN;
        std::shared_ptr<const std::atomic<int32_t>> wait_semaphores_async(uint64_t device, uint32_t flags, const void* entries,
                                                                          uint32_t count, uint64_t timeout, std::function<void()> on_done);
        uint64_t get_buffer_device_address(uint64_t device, uint64_t buffer);

        // Non-blocking: returns VK_SUCCESS if signaled, VK_NOT_READY otherwise. Never waits.
        int32_t get_fence_status(uint64_t fence);

        int32_t queue_wait_idle(uint64_t queue);
        int32_t device_wait_idle(uint64_t device);

        // Submits one VkSubmitInfo. wait_entries/signal_entries are submit_semaphore_entry arrays;
        // command_buffer_ids is an object_id array. fence 0 = none.
        // rerecord records a command buffer again whose recording depended on state a snapshot restored that changed since.
        int32_t queue_submit(uint64_t queue, uint64_t fence, const void* wait_entries, uint32_t wait_count, const void* command_buffer_ids,
                             uint32_t command_buffer_count, const void* signal_entries, uint32_t signal_count, bool has_timeline_info,
                             const std::function<bool(uint64_t command_buffer)>& rerecord = {});

        // synchronization2 submit. wait_entries/signal_entries are submit2_semaphore_entry arrays;
        // command_buffer_ids is an object_id array. fence 0 = none.
        int32_t queue_submit2(uint64_t queue, uint64_t fence, const void* wait_entries, uint32_t wait_count, const void* command_buffer_ids,
                              uint32_t command_buffer_count, const void* signal_entries, uint32_t signal_count,
                              const std::function<bool(uint64_t command_buffer)>& rerecord = {});

        // Writes up to out_size bytes of the device's VkPhysicalDeviceMemoryProperties into out.
        int32_t get_physical_device_memory_properties(uint64_t physical_device, void* out, size_t out_size);

        // Queries VK_EXT_memory_budget for per-heap budget/usage. heap_budget/heap_usage point to arrays of
        // at least heap_capacity entries; out_heap_count receives the number filled.
        int32_t get_physical_device_memory_budget(uint64_t physical_device, uint64_t* heap_budget, uint64_t* heap_usage,
                                                  uint32_t heap_capacity, uint32_t& out_heap_count);

        // Allocates a single VkDeviceMemory of `size` from `memory_type_index`. out_memory receives a
        // fresh object id, or 0 on failure.
        int32_t allocate_memory(uint64_t device, uint64_t size, uint32_t memory_type_index, uint32_t flags, uint32_t device_mask,
                                uint64_t& out_memory);
        void free_memory(uint64_t device, uint64_t memory);
        int32_t get_device_memory_commitment(uint64_t device, uint64_t memory, uint64_t& out_committed_bytes);

        int32_t create_buffer(uint64_t device, uint64_t size, uint32_t usage, uint64_t& out_buffer);
        void destroy_buffer(uint64_t device, uint64_t buffer);

        int32_t get_buffer_memory_requirements(uint64_t device, uint64_t buffer, uint64_t& out_size, uint64_t& out_alignment,
                                               uint32_t& out_memory_type_bits);
        int32_t bind_buffer_memory(uint64_t device, uint64_t buffer, uint64_t memory, uint64_t offset);

        // Records vkCmdFillBuffer into the (recording) command buffer.
        int32_t cmd_fill_buffer(uint64_t command_buffer, uint64_t buffer, uint64_t offset, uint64_t size, uint32_t data);

        // Maps host-visible memory, copies [offset, offset+size) into out, and unmaps. Used to read
        // GPU results back to the guest (the guest never sees a host pointer).
        int32_t download_memory(uint64_t device, uint64_t memory, uint64_t offset, uint64_t size, void* out, size_t out_size);
        // Maps host-visible memory and copies `data` into [offset, offset+size). Persists guest writes.
        int32_t upload_memory(uint64_t device, uint64_t memory, uint64_t offset, uint64_t size, const void* data, size_t data_size);
        int32_t flush_mapped_memory_range(uint64_t device, uint64_t memory, uint64_t offset, uint64_t size);
        int32_t invalidate_mapped_memory_range(uint64_t device, uint64_t memory, uint64_t offset, uint64_t size);
        // Maps the entire VkDeviceMemory object (offset 0) and returns its persistent host pointer plus
        // allocation size. Mapping the whole object lets a single coherent alias back every guest sub-range
        // mapping of it. Reuses the existing mapping if already mapped (a memory object must not map twice).
        int32_t map_memory(uint64_t device, uint64_t memory, void*& out_host_pointer, uint64_t& out_size);
        // The alignment map_memory_placed needs for its address, or 0 if the device cannot place mappings.
        uint64_t placed_map_alignment(uint64_t device) const;
        bool has_device(uint64_t device) const;
        bool has_swapchains() const;
        uint64_t host_import_alignment(uint64_t device) const;
        // Whether imported host memory can back this image or buffer: the device imports host allocations for its
        // parameters, so binding imported memory re-creates it for that.
        bool image_takes_host_import(uint64_t device, uint64_t image) const;
        bool buffer_takes_host_import(uint64_t device, uint64_t buffer) const;
        bool is_host_visible_memory_type(uint64_t device, uint32_t memory_type_index) const;
        int32_t import_host_memory(uint64_t device, uint64_t size, uint32_t memory_type_index, uint32_t flags, uint32_t device_mask,
                                   void* host_pointer, uint64_t& out_memory);
        // Imported memory may only be importable as a non-coherent type, while the guest asked for coherent memory and never
        // flushes. These make guest writes visible to the device and device writes visible to the guest. Ranges of coherent
        // memory are skipped, and ranges the host wrote must be flushed before invalidating.
        bool is_non_coherent_import(uint64_t memory) const;
        int32_t flush_imported_memory(std::span<const memory_range> ranges);
        int32_t invalidate_imported_memory(std::span<const memory_range> ranges);
        uint64_t allocation_size(uint64_t memory) const;
        // Maps the whole memory object at address, a range the caller has reserved. Unmapping leaves the range reserved
        // unless the driver fails to, in which case it is unmapped.
        int32_t map_memory_placed(uint64_t device, uint64_t memory, void* address);
        // Unmaps a mapping previously returned by map_memory.
        void unmap_memory(uint64_t device, uint64_t memory);

        // A VkImageSubresourceRange as plain integers (this header stays free of Vulkan types).
        struct subresource_range
        {
            uint32_t aspect_mask;
            uint32_t base_mip_level;
            uint32_t level_count;
            uint32_t base_array_layer;
            uint32_t layer_count;
        };

        // One region of a buffer-to-buffer copy (a VkBufferCopy as plain integers).
        struct buffer_copy
        {
            uint64_t src_offset;
            uint64_t dst_offset;
            uint64_t size;
        };

        // One VkRenderingAttachmentInfo (dynamic rendering) as plain integers. image_view is an object id
        // (0 = unused). clear_value holds the 16-byte VkClearValue union.
        struct rendering_attachment
        {
            uint64_t image_view;
            uint64_t resolve_image_view;
            uint32_t image_layout;
            uint32_t resolve_image_layout;
            uint32_t resolve_mode;
            uint32_t load_op;
            uint32_t store_op;
            std::array<uint32_t, 4> clear_value{};
        };

        // One VkViewport as plain floats (dynamic viewport state).
        struct viewport_entry
        {
            float x;
            float y;
            float width;
            float height;
            float min_depth;
            float max_depth;
        };

        // One VkRect2D as plain integers (dynamic scissor state).
        struct scissor_entry
        {
            int32_t offset_x;
            int32_t offset_y;
            uint32_t width;
            uint32_t height;
        };

        // Creates a 2D, single-mip, single-layer image (initial layout UNDEFINED). samples selects the
        // multisample count (1 = no MSAA).
        int32_t create_image(uint64_t device, uint32_t format, uint32_t width, uint32_t height, uint32_t usage, uint32_t tiling,
                             uint32_t samples, uint32_t image_type, uint32_t depth, uint32_t mip_levels, uint32_t array_layers,
                             uint32_t flags, uint64_t& out_image);
        void destroy_image(uint64_t device, uint64_t image);
        int32_t get_image_subresource_layout(uint64_t device, uint64_t image, uint32_t aspect_mask, uint32_t mip_level,
                                             uint32_t array_layer, uint64_t& out_offset, uint64_t& out_size, uint64_t& out_row_pitch,
                                             uint64_t& out_array_pitch, uint64_t& out_depth_pitch);
        int32_t get_image_memory_requirements(uint64_t device, uint64_t image, uint64_t& out_size, uint64_t& out_alignment,
                                              uint32_t& out_memory_type_bits);
        // The memory requirements of the image create_image would make from the same parameters, without making it.
        int32_t get_device_image_memory_requirements(uint64_t device, uint32_t format, uint32_t width, uint32_t height, uint32_t usage,
                                                     uint32_t tiling, uint32_t samples, uint32_t image_type, uint32_t depth,
                                                     uint32_t mip_levels, uint32_t array_layers, uint32_t flags, uint64_t& out_size,
                                                     uint64_t& out_alignment, uint32_t& out_memory_type_bits);
        int32_t bind_image_memory(uint64_t device, uint64_t image, uint64_t memory, uint64_t offset);

        struct barrier_masks
        {
            uint64_t src_stage_mask;
            uint64_t src_access_mask;
            uint64_t dst_stage_mask;
            uint64_t dst_access_mask;
        };

        struct buffer_barrier
        {
            barrier_masks masks;
            uint32_t src_queue_family_index;
            uint32_t dst_queue_family_index;
            uint64_t buffer;
            uint64_t offset;
            uint64_t size;
        };

        struct image_barrier
        {
            barrier_masks masks;
            uint32_t old_layout;
            uint32_t new_layout;
            uint32_t src_queue_family_index;
            uint32_t dst_queue_family_index;
            uint64_t image;
            subresource_range range;
        };

        struct dependency_info
        {
            uint32_t flags;
            std::span<const barrier_masks> memory_barriers;
            std::span<const buffer_barrier> buffer_barriers;
            std::span<const image_barrier> image_barriers;
        };

        int32_t cmd_pipeline_barrier(uint64_t command_buffer, const dependency_info& dependency);
        // A legacy vkCmdSetEvent has only a stage mask and no dependency.
        int32_t cmd_set_event(uint64_t command_buffer, uint64_t event, const dependency_info* dependency, uint64_t legacy_stage_mask);
        int32_t cmd_reset_event(uint64_t command_buffer, uint64_t event, uint64_t stage_mask, bool legacy);
        // A legacy vkCmdWaitEvents has one dependency for all events, whose barriers use the given stage masks.
        int32_t cmd_wait_events(uint64_t command_buffer, std::span<const uint64_t> events, std::span<const dependency_info> dependencies,
                                bool legacy, uint64_t legacy_src_stage_mask, uint64_t legacy_dst_stage_mask);
        // Records vkCmdClearColorImage with an RGBA float clear color.
        int32_t cmd_clear_color_image(uint64_t command_buffer, uint64_t image, uint32_t image_layout, float r, float g, float b, float a,
                                      const subresource_range& range);
        int32_t cmd_clear_attachments(uint64_t command_buffer, uint32_t attachment_count, uint32_t rect_count, const void* data,
                                      size_t data_size);
        int32_t cmd_clear_depth_stencil_image(uint64_t command_buffer, uint64_t image, uint32_t image_layout, float depth, uint32_t stencil,
                                              const subresource_range& range);

        // One VkBufferImageCopy region. DXVK sub-allocates uploads and readbacks from shared buffers, so
        // buffer_offset (and mip/layer/image_offset) are routinely non-zero and must be honoured.
        struct buffer_image_copy_region
        {
            uint64_t buffer_offset;
            uint32_t buffer_row_length;
            uint32_t buffer_image_height;
            int32_t image_offset_x;
            int32_t image_offset_y;
            int32_t image_offset_z;
            uint32_t width;
            uint32_t height;
            uint32_t depth;
            uint32_t mip_level;
            uint32_t base_array_layer;
            uint32_t layer_count;
            uint32_t aspect_mask;
        };

        int32_t cmd_copy_image_to_buffer(uint64_t command_buffer, uint64_t image, uint32_t image_layout, uint64_t buffer,
                                         const buffer_image_copy_region& region);
        int32_t cmd_copy_buffer_to_image(uint64_t command_buffer, uint64_t buffer, uint64_t image, uint32_t image_layout,
                                         const buffer_image_copy_region& region);

        // One VkImageCopy region of an image-to-image copy (vkCmdCopyImage[2]).
        struct image_copy_region
        {
            uint32_t src_aspect_mask;
            uint32_t src_mip_level;
            uint32_t src_base_array_layer;
            uint32_t src_layer_count;
            int32_t src_offset_x;
            int32_t src_offset_y;
            int32_t src_offset_z;
            uint32_t dst_aspect_mask;
            uint32_t dst_mip_level;
            uint32_t dst_base_array_layer;
            uint32_t dst_layer_count;
            int32_t dst_offset_x;
            int32_t dst_offset_y;
            int32_t dst_offset_z;
            uint32_t width;
            uint32_t height;
            uint32_t depth;
        };

        struct image_blit_region
        {
            uint32_t src_aspect_mask;
            uint32_t src_mip_level;
            uint32_t src_base_array_layer;
            uint32_t src_layer_count;
            int32_t src_offset_x0;
            int32_t src_offset_y0;
            int32_t src_offset_z0;
            int32_t src_offset_x1;
            int32_t src_offset_y1;
            int32_t src_offset_z1;
            uint32_t dst_aspect_mask;
            uint32_t dst_mip_level;
            uint32_t dst_base_array_layer;
            uint32_t dst_layer_count;
            int32_t dst_offset_x0;
            int32_t dst_offset_y0;
            int32_t dst_offset_z0;
            int32_t dst_offset_x1;
            int32_t dst_offset_y1;
            int32_t dst_offset_z1;
            uint32_t filter;
        };

        int32_t cmd_copy_image(uint64_t command_buffer, uint64_t src_image, uint32_t src_layout, uint64_t dst_image, uint32_t dst_layout,
                               const image_copy_region& region);
        int32_t cmd_blit_image(uint64_t command_buffer, uint64_t src_image, uint32_t src_layout, uint64_t dst_image, uint32_t dst_layout,
                               const image_blit_region& region);
        int32_t cmd_resolve_image(uint64_t command_buffer, uint64_t src_image, uint32_t src_layout, uint64_t dst_image, uint32_t dst_layout,
                                  const image_copy_region& region);
        // Updates a buffer region inline from caller-provided data (vkCmdUpdateBuffer).
        int32_t cmd_update_buffer(uint64_t command_buffer, uint64_t buffer, uint64_t offset, const void* data, uint32_t size);

        struct sampler_desc
        {
            uint32_t flags;
            uint32_t mag_filter;
            uint32_t min_filter;
            uint32_t address_mode_u;
            uint32_t address_mode_v;
            uint32_t address_mode_w;
            uint32_t mipmap_mode;
            uint32_t compare_enable;
            uint32_t compare_op;
            uint32_t anisotropy_enable;
            uint32_t border_color;
            float mip_lod_bias;
            float max_anisotropy;
            float min_lod;
            float max_lod;
            uint32_t unnormalized_coordinates;
            std::optional<uint32_t> reduction_mode;
            std::optional<std::pair<uint32_t, std::array<uint32_t, 4>>> custom_border_color; // format, color bits
        };

        int32_t create_sampler(uint64_t device, const sampler_desc& desc, uint64_t& out_sampler);
        void destroy_sampler(uint64_t device, uint64_t sampler);

        struct surface_format
        {
            uint32_t format{};
            uint32_t color_space{};
        };

        int32_t create_surface(uint64_t instance, uint64_t native_surface, uint64_t& out_surface);
        void destroy_surface(uint64_t surface);
        int32_t get_surface_support(uint64_t physical_device, uint64_t surface, uint32_t queue_family_index, uint32_t& out_supported);
        // current_extent replaces the extent the driver reports, clamped to the supported range.
        int32_t get_surface_capabilities(uint64_t physical_device, uint64_t surface, void* out, size_t out_size,
                                         std::optional<std::pair<uint32_t, uint32_t>> current_extent = std::nullopt);
        int32_t get_surface_formats(uint64_t physical_device, uint64_t surface, std::span<surface_format> out_formats, uint32_t& out_count);
        int32_t get_surface_present_modes(uint64_t physical_device, uint64_t surface, std::span<uint32_t> out_modes, uint32_t& out_count);

        int32_t create_swapchain(uint64_t device, uint64_t surface, uint64_t old_swapchain, uint32_t flags, uint32_t format,
                                 uint32_t color_space, uint32_t width, uint32_t height, uint32_t image_array_layers,
                                 uint32_t min_image_count, uint32_t image_usage, uint32_t sharing_mode,
                                 std::span<const uint32_t> queue_family_indices, uint32_t pre_transform, uint32_t composite_alpha,
                                 uint32_t present_mode, uint32_t clipped, uint64_t& out_swapchain, uint32_t& out_image_count);
        void destroy_swapchain(uint64_t device, uint64_t swapchain);
        int32_t get_swapchain_images(uint64_t swapchain, std::span<uint64_t> out_images, uint32_t& out_count);
        int32_t acquire_next_image(uint64_t swapchain, uint64_t timeout, uint64_t semaphore, uint64_t fence, uint32_t& out_index,
                                   const std::function<void(const std::function<void()>&)>& run_unlocked);
        // The native present goes through run_unlocked, which may run it without the caller's locks: it touches no
        // other vulkan_host state, and the device is kept alive until it returns.
        int32_t queue_present(uint64_t queue, uint64_t swapchain, uint32_t image_index, const std::vector<uint64_t>& wait_semaphores,
                              const std::function<int32_t(const std::function<int32_t()>&)>& run_unlocked);

        // --- graphics pipeline (enough for a render-pass triangle) ---

        int32_t create_shader_module(uint64_t device, uint32_t flags, const void* code, size_t code_size, uint64_t& out_module);
        void destroy_shader_module(uint64_t device, uint64_t shader_module);
        int32_t get_shader_module_identifier(uint64_t device, uint64_t shader_module, std::span<uint8_t> identifier,
                                             uint32_t& identifier_size);
        int32_t get_shader_module_create_info_identifier(uint64_t device, uint32_t flags, const void* code, size_t code_size,
                                                         std::span<uint8_t> identifier, uint32_t& identifier_size);

        // aspect_mask selects COLOR vs DEPTH (0 defaults to COLOR).
        int32_t create_image_view(uint64_t device, uint64_t image, uint32_t format, uint32_t aspect_mask, uint32_t view_type,
                                  uint32_t base_mip_level, uint32_t level_count, uint32_t base_array_layer, uint32_t layer_count,
                                  uint32_t swizzle_r, uint32_t swizzle_g, uint32_t swizzle_b, uint32_t swizzle_a, uint64_t& out_view);
        void destroy_image_view(uint64_t device, uint64_t image_view);
        int32_t create_buffer_view(uint64_t device, uint64_t buffer, uint32_t format, uint64_t offset, uint64_t range, uint64_t usage,
                                   uint64_t& out_view);
        void destroy_buffer_view(uint64_t device, uint64_t buffer_view);
        int32_t cmd_copy_buffer(uint64_t command_buffer, uint64_t src_buffer, uint64_t dst_buffer, std::span<const buffer_copy> regions);
        int32_t create_query_pool(uint64_t device, uint32_t query_type, uint32_t query_count, uint32_t pipeline_statistics,
                                  uint64_t& out_pool);
        void destroy_query_pool(uint64_t device, uint64_t query_pool);
        int32_t reset_query_pool(uint64_t device, uint64_t query_pool, uint32_t first_query, uint32_t query_count);
        int32_t get_query_pool_results(uint64_t device, uint64_t query_pool, uint32_t first_query, uint32_t query_count, uint32_t flags,
                                       void* out, size_t out_size, size_t stride, size_t& out_written);
        int32_t cmd_reset_query_pool(uint64_t command_buffer, uint64_t query_pool, uint32_t first_query, uint32_t query_count);
        int32_t cmd_begin_query(uint64_t command_buffer, uint64_t query_pool, uint32_t query, uint32_t flags);
        int32_t cmd_end_query(uint64_t command_buffer, uint64_t query_pool, uint32_t query);
        int32_t cmd_begin_query_indexed(uint64_t command_buffer, uint64_t query_pool, uint32_t query, uint32_t flags, uint32_t index);
        int32_t cmd_end_query_indexed(uint64_t command_buffer, uint64_t query_pool, uint32_t query, uint32_t index);
        int32_t cmd_bind_transform_feedback_buffers(uint64_t command_buffer, uint32_t first_binding, std::span<const uint64_t> buffer_ids,
                                                    std::span<const uint64_t> offsets, std::span<const uint64_t> sizes);
        int32_t cmd_begin_transform_feedback(uint64_t command_buffer, uint32_t first_counter_buffer,
                                             std::span<const uint64_t> counter_buffers, std::span<const uint64_t> counter_buffer_offsets,
                                             bool has_counter_buffers, bool has_counter_buffer_offsets);
        int32_t cmd_end_transform_feedback(uint64_t command_buffer, uint32_t first_counter_buffer,
                                           std::span<const uint64_t> counter_buffers, std::span<const uint64_t> counter_buffer_offsets,
                                           bool has_counter_buffers, bool has_counter_buffer_offsets);
        int32_t cmd_draw_indirect_byte_count(uint64_t command_buffer, uint32_t instance_count, uint32_t first_instance,
                                             uint64_t counter_buffer, uint64_t counter_buffer_offset, uint32_t counter_offset,
                                             uint32_t vertex_stride);
        int32_t cmd_write_timestamp(uint64_t command_buffer, uint64_t query_pool, uint32_t query, uint32_t pipeline_stage);
        int32_t cmd_write_timestamp2(uint64_t command_buffer, uint64_t query_pool, uint32_t query, uint64_t pipeline_stage);
        int32_t cmd_copy_query_pool_results(uint64_t command_buffer, uint64_t query_pool, uint32_t first_query, uint32_t query_count,
                                            uint64_t destination_buffer, uint64_t destination_offset, uint64_t stride, uint32_t flags);

        struct render_pass_attachment
        {
            uint32_t flags;
            uint32_t format;
            uint32_t samples;
            uint32_t load_op;
            uint32_t store_op;
            uint32_t stencil_load_op;
            uint32_t stencil_store_op;
            uint32_t initial_layout;
            uint32_t final_layout;
            uint32_t has_stencil_layouts;
            uint32_t stencil_initial_layout;
            uint32_t stencil_final_layout;
        };

        struct render_pass_reference
        {
            uint32_t attachment;
            uint32_t layout;
            uint32_t aspect_mask;
            uint32_t stencil_layout;
        };

        // References are consumed in order per subpass: inputs, colors, color resolves, depth-stencil, its resolve.
        struct render_pass_subpass
        {
            uint32_t flags;
            uint32_t bind_point;
            uint32_t view_mask;
            uint32_t input_count;
            uint32_t color_count;
            uint32_t has_color_resolve;
            uint32_t has_depth_stencil;
            uint32_t has_depth_stencil_resolve;
            uint32_t depth_resolve_mode;
            uint32_t stencil_resolve_mode;
            uint32_t preserve_count;
        };

        struct render_pass_dependency
        {
            uint32_t src_subpass;
            uint32_t dst_subpass;
            uint32_t src_stage_mask;
            uint32_t dst_stage_mask;
            uint32_t src_access_mask;
            uint32_t dst_access_mask;
            uint32_t flags;
            int32_t view_offset;
            uint32_t has_memory_barrier2;
            uint64_t src_stage_mask2;
            uint64_t dst_stage_mask2;
            uint64_t src_access_mask2;
            uint64_t dst_access_mask2;
        };

        struct render_pass_description
        {
            uint32_t flags{};
            std::vector<render_pass_attachment> attachments{};
            std::vector<render_pass_subpass> subpasses{};
            std::vector<render_pass_reference> references{};
            std::vector<render_pass_dependency> dependencies{};
            std::vector<uint32_t> preserves{};
            std::vector<uint32_t> correlated_view_masks{};
        };

        struct framebuffer_attachment_image
        {
            uint32_t flags{};
            uint32_t usage{};
            uint32_t width{};
            uint32_t height{};
            uint32_t layer_count{};
            std::vector<uint32_t> view_formats{};
        };

        int32_t create_render_pass(uint64_t device, const render_pass_description& description, uint64_t& out_render_pass);
        void destroy_render_pass(uint64_t device, uint64_t render_pass);

        // Imageless framebuffers pass attachment images instead of views.
        int32_t create_framebuffer(uint64_t device, uint64_t render_pass, uint32_t flags, uint32_t width, uint32_t height, uint32_t layers,
                                   std::span<const uint64_t> views, std::span<const framebuffer_attachment_image> images,
                                   uint64_t& out_framebuffer);
        void destroy_framebuffer(uint64_t device, uint64_t framebuffer);

        // --- descriptor sets (uniform buffers now; combined image samplers added with textures) ---

        // VkDescriptorSetLayoutBinding as plain integers.
        struct descriptor_binding
        {
            uint32_t binding;
            uint32_t descriptor_type;
            uint32_t descriptor_count;
            uint32_t stage_flags;
            uint32_t binding_flags;
        };

        // The VkDescriptorTypes of one VkMutableDescriptorTypeListEXT.
        using mutable_descriptor_type_list = std::vector<uint32_t>;

        // VkDescriptorPoolSize as plain integers.
        struct descriptor_pool_size
        {
            uint32_t descriptor_type;
            uint32_t descriptor_count;
        };

        // A single descriptor write. For buffer types buffer/offset/range apply; for image types
        // sampler/image_view/image_layout apply; inline-uniform-block writes carry their raw bytes.
        struct descriptor_write
        {
            uint64_t dst_set;
            uint32_t dst_binding;
            uint32_t dst_array_element;
            uint32_t descriptor_type;
            uint64_t buffer_or_view;
            uint64_t offset;
            uint64_t range;
            uint64_t sampler;
            uint64_t image_view;
            uint32_t image_layout;
            std::span<const std::byte> inline_uniform_data;
        };

        struct descriptor_copy
        {
            uint64_t src_set;
            uint32_t src_binding;
            uint32_t src_array_element;
            uint64_t dst_set;
            uint32_t dst_binding;
            uint32_t dst_array_element;
            uint32_t descriptor_count;
        };

        int32_t create_descriptor_set_layout(uint64_t device, uint32_t flags, std::span<const descriptor_binding> bindings,
                                             std::span<const mutable_descriptor_type_list> mutable_types, uint64_t& out_layout);
        int32_t get_descriptor_set_layout_support(uint64_t device, uint32_t flags, std::span<const descriptor_binding> bindings,
                                                  std::span<const mutable_descriptor_type_list> mutable_types, uint32_t& supported,
                                                  uint32_t& max_variable_descriptor_count);
        void destroy_descriptor_set_layout(uint64_t device, uint64_t layout);
        int32_t create_descriptor_pool(uint64_t device, uint32_t max_sets, uint32_t flags, uint32_t max_inline_uniform_block_bindings,
                                       std::span<const descriptor_pool_size> sizes,
                                       std::span<const mutable_descriptor_type_list> mutable_types, uint64_t& out_pool);
        int32_t reset_descriptor_pool(uint64_t device, uint64_t pool, uint32_t flags);
        void destroy_descriptor_pool(uint64_t device, uint64_t pool);
        // Allocates one set per layout id; writes the allocated set ids into out_sets, out_count gets the
        // true count.
        int32_t allocate_descriptor_sets(uint64_t device, uint64_t pool, std::span<const uint64_t> set_layouts,
                                         std::span<const uint32_t> variable_descriptor_counts, std::span<uint64_t> out_sets,
                                         uint32_t& out_count);
        // Allocates one set per layout id and keeps them under `ids`, which the guest already handed out: if the host
        // pool refuses although the guest's own count allowed the sets, they come from extra host pools made like it,
        // which are reset and destroyed with it.
        int32_t allocate_descriptor_sets_as(uint64_t device, uint64_t pool, std::span<const uint64_t> set_layouts,
                                            std::span<const uint32_t> variable_descriptor_counts, std::span<const uint64_t> ids);
        int32_t free_descriptor_sets(uint64_t device, uint64_t pool, std::span<const uint64_t> sets);
        int32_t update_descriptor_sets(uint64_t device, std::span<const descriptor_write> writes, std::span<const descriptor_copy> copies);

        // Optionally one push-constant range from offset 0 (push_constant_size == 0 means none), plus a
        // list of descriptor-set layouts (empty for none).
        int32_t create_pipeline_layout(uint64_t device, uint32_t flags, uint32_t push_constant_stages, uint32_t push_constant_size,
                                       std::span<const uint64_t> set_layouts, uint64_t& out_layout);
        void destroy_pipeline_layout(uint64_t device, uint64_t pipeline_layout);

        // VkVertexInputBindingDescription / VkVertexInputAttributeDescription as plain integers (this
        // header stays free of Vulkan types).
        struct vertex_binding
        {
            uint32_t binding;
            uint32_t stride;
            uint32_t input_rate;
        };

        struct vertex_attribute
        {
            uint32_t location;
            uint32_t binding;
            uint32_t format;
            uint32_t offset;
        };

        struct vertex_divisor
        {
            uint32_t binding;
            uint32_t divisor;
        };

        // Optional depth-stencil state for a pipeline (test_enable == 0 => none, as before).
        struct stencil_op_state
        {
            uint32_t fail_op;
            uint32_t pass_op;
            uint32_t depth_fail_op;
            uint32_t compare_op;
            uint32_t compare_mask;
            uint32_t write_mask;
            uint32_t reference;
        };

        struct depth_stencil_state
        {
            bool present;
            uint32_t flags;
            uint32_t depth_test_enable;
            uint32_t depth_write_enable;
            uint32_t depth_compare_op;
            uint32_t depth_bounds_test_enable;
            uint32_t stencil_test_enable;
            stencil_op_state front;
            stencil_op_state back;
            float min_depth_bounds;
            float max_depth_bounds;
        };

        struct spec_entry
        {
            uint32_t constant_id;
            uint32_t offset;
            uint32_t size;
        };

        // Per-color-attachment blend state. DXVK bakes D3D9 alpha blending statically; without honoring it
        // transparent geometry renders fully opaque.
        struct color_blend_attachment
        {
            uint32_t blend_enable;
            uint32_t src_color_blend_factor;
            uint32_t dst_color_blend_factor;
            uint32_t color_blend_op;
            uint32_t src_alpha_blend_factor;
            uint32_t dst_alpha_blend_factor;
            uint32_t alpha_blend_op;
            uint32_t color_write_mask;
        };

        // A shader stage's specialization constants. DXVK bakes d3d9 render state (alpha-test compare op, fog,
        // sampler types, ...) into shaders this way; without it every constant defaults to 0, turning the
        // alpha-test op into VK_COMPARE_OP_NEVER and discarding every fragment.
        struct specialization
        {
            std::span<const spec_entry> entries;
            std::span<const uint8_t> data;
        };

        struct shader_stage_source
        {
            uint64_t module;
            std::span<const uint8_t> identifier;
        };

        struct pipeline_stage
        {
            uint32_t stage; // VkShaderStageFlagBits
            shader_stage_source source;
            specialization spec;
        };

        struct tessellation_state
        {
            bool present;
            uint32_t flags;
            uint32_t patch_control_points;
            bool domain_origin_present;
            uint32_t domain_origin;
        };

        int32_t create_pipeline_cache(uint64_t device, uint32_t flags, std::span<const uint8_t> initial_data, uint64_t& out_pipeline_cache);
        void destroy_pipeline_cache(uint64_t device, uint64_t pipeline_cache);
        int32_t get_pipeline_cache_data(uint64_t device, uint64_t pipeline_cache, void* out, size_t out_size, bool has_data,
                                        size_t& data_size);
        int32_t merge_pipeline_caches(uint64_t device, uint64_t destination_cache, std::span<const uint64_t> source_caches);

        // Triangle list, static full-extent viewport/scissor, one non-blended color attachment, optional
        // depth test. Empty vertex input (no bindings/attributes) leaves vertices to be baked into the shader.
        // When render_pass == 0 the pipeline is built for dynamic rendering (VK_KHR_dynamic_rendering) using
        // color_formats/depth_format/stencil_format, with viewport and scissor as dynamic state.
        struct graphics_pipeline_desc
        {
            uint64_t device{};
            uint64_t pipeline_cache{};
            uint64_t render_pass{};
            uint32_t subpass{};
            uint64_t pipeline_layout{};
            std::span<const pipeline_stage> stages{};
            bool depth_clip_negative_one_to_one{};
            tessellation_state tessellation{};
            uint64_t flags{};         // VkPipelineCreateFlags2
            uint32_t library_parts{}; // VkGraphicsPipelineLibraryFlagsEXT this pipeline defines
            std::span<const uint64_t> libraries{};
            uint32_t width{};
            uint32_t height{};
            std::span<const vertex_binding> bindings{};
            std::span<const vertex_attribute> attributes{};
            std::span<const vertex_divisor> divisors{};
            depth_stencil_state depth_stencil{};
            std::span<const uint32_t> color_formats{};
            uint32_t depth_format{};
            uint32_t stencil_format{};
            uint32_t rasterization_samples{};
            uint32_t primitive_topology{};
            uint32_t primitive_restart_enable{};
            uint32_t rasterization_stream{};
            uint32_t rasterization_stream_flags{};
            std::span<const uint32_t> dynamic_states{};
            std::span<const color_blend_attachment> blend_attachments{};
        };

        // The driver compiles the pipeline through run_unlocked, which may run it without the caller's locks: it touches no
        // other vulkan_host state, and the device is kept alive until it returns.
        int32_t create_graphics_pipeline(const graphics_pipeline_desc& desc,
                                         const std::function<int32_t(const std::function<int32_t()>&)>& run_unlocked,
                                         uint64_t& out_pipeline);
        int32_t create_compute_pipeline(uint64_t device, uint64_t pipeline_cache, uint64_t pipeline_layout,
                                        const shader_stage_source& shader, uint64_t flags, uint64_t& out_pipeline);
        void destroy_pipeline(uint64_t device, uint64_t pipeline);

        struct render_area
        {
            int32_t x;
            int32_t y;
            uint32_t width;
            uint32_t height;
        };

        // Each clear value is a raw VkClearValue. attachments name the views of an imageless framebuffer.
        int32_t cmd_begin_render_pass(uint64_t command_buffer, uint64_t render_pass, uint64_t framebuffer, const render_area& area,
                                      uint32_t contents, std::span<const std::array<uint32_t, 4>> clear_values,
                                      std::span<const uint64_t> attachments);
        int32_t cmd_bind_pipeline(uint64_t command_buffer, uint64_t pipeline, uint32_t bind_point);
        int32_t cmd_dispatch(uint64_t command_buffer, uint32_t group_count_x, uint32_t group_count_y, uint32_t group_count_z);
        int32_t cmd_dispatch_base(uint64_t command_buffer, const std::array<uint32_t, 3>& base_group,
                                  const std::array<uint32_t, 3>& group_count);
        int32_t get_render_area_granularity(uint64_t device, uint64_t render_pass, uint32_t& out_width, uint32_t& out_height);
        int32_t cmd_dispatch_indirect(uint64_t command_buffer, uint64_t buffer, uint64_t offset);
        int32_t cmd_draw(uint64_t command_buffer, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                         uint32_t first_instance);
        // Binds `count` vertex buffers (parallel buffer-id / offset arrays) starting at first_binding.
        int32_t cmd_bind_vertex_buffers(uint64_t command_buffer, uint32_t first_binding, uint32_t count, const uint64_t* buffer_ids,
                                        const uint64_t* offsets);
        int32_t cmd_bind_vertex_buffers2(uint64_t command_buffer, uint32_t first_binding, uint32_t count, const uint64_t* buffer_ids,
                                         const uint64_t* offsets, const uint64_t* sizes, const uint64_t* strides);
        int32_t cmd_bind_index_buffer(uint64_t command_buffer, uint64_t buffer, uint64_t offset, uint64_t size, uint32_t index_type);
        int32_t cmd_draw_indexed(uint64_t command_buffer, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                                 int32_t vertex_offset, uint32_t first_instance);
        int32_t cmd_draw_indexed_indirect(uint64_t command_buffer, uint64_t buffer, uint64_t offset, uint32_t draw_count, uint32_t stride);
        int32_t cmd_draw_indexed_indirect_count(uint64_t command_buffer, uint64_t buffer, uint64_t offset, uint64_t count_buffer,
                                                uint64_t count_buffer_offset, uint32_t max_draw_count, uint32_t stride);
        int32_t cmd_draw_indirect(uint64_t command_buffer, uint64_t buffer, uint64_t offset, uint32_t draw_count, uint32_t stride);
        int32_t cmd_draw_indirect_count(uint64_t command_buffer, uint64_t buffer, uint64_t offset, uint64_t count_buffer,
                                        uint64_t count_buffer_offset, uint32_t max_draw_count, uint32_t stride);
        int32_t cmd_bind_descriptor_sets(uint64_t command_buffer, uint64_t pipeline_layout, uint32_t first_set,
                                         std::span<const uint64_t> sets, uint32_t bind_point, std::span<const uint32_t> dynamic_offsets);
        int32_t cmd_push_descriptor_set(uint64_t command_buffer, uint64_t pipeline_layout, uint32_t bind_point, uint32_t set,
                                        std::span<const descriptor_write> writes);
        int32_t cmd_end_render_pass(uint64_t command_buffer);
        int32_t cmd_next_subpass(uint64_t command_buffer, uint32_t contents);
        // Dynamic rendering (VK_KHR_dynamic_rendering / core 1.3). depth/stencil are null when absent.
        int32_t cmd_begin_rendering(uint64_t command_buffer, int32_t area_x, int32_t area_y, uint32_t area_w, uint32_t area_h,
                                    uint32_t layer_count, uint32_t view_mask, uint32_t flags, std::span<const rendering_attachment> color,
                                    const rendering_attachment* depth, const rendering_attachment* stencil);
        int32_t cmd_end_rendering(uint64_t command_buffer);
        int32_t cmd_push_constants(uint64_t command_buffer, uint64_t pipeline_layout, uint32_t stage_flags, uint32_t offset, uint32_t size,
                                   const void* data);
        // Extended-dynamic-state setters. with_count selects the *WithCount variant (dynamic count state).
        int32_t cmd_set_viewport(uint64_t command_buffer, uint32_t first, bool with_count, std::span<const viewport_entry> viewports);
        int32_t cmd_set_scissor(uint64_t command_buffer, uint32_t first, bool with_count, std::span<const scissor_entry> scissors);
        int32_t cmd_set_depth_bias(uint64_t command_buffer, float constant_factor, float clamp, float slope_factor);
        int32_t cmd_set_blend_constants(uint64_t command_buffer, const std::array<float, 4>& constants);
        int32_t cmd_set_sample_mask(uint64_t command_buffer, uint32_t samples, const std::array<uint32_t, 2>& mask);
        int32_t cmd_set_depth_bounds(uint64_t command_buffer, float min_depth_bounds, float max_depth_bounds);
        int32_t cmd_set_line_width(uint64_t command_buffer, float line_width);
        int32_t cmd_set_stencil(uint64_t command_buffer, uint32_t which, uint32_t face_mask, uint32_t value);
        int32_t cmd_set_stencil_op(uint64_t command_buffer, uint32_t face_mask, uint32_t fail_op, uint32_t pass_op, uint32_t depth_fail_op,
                                   uint32_t compare_op);
        int32_t cmd_set_dynamic_u32(uint64_t command_buffer, uint32_t state, uint32_t value);

      private:
        int32_t cmd_transform_feedback(uint64_t command_buffer, uint32_t first_counter_buffer, std::span<const uint64_t> counter_buffer_ids,
                                       std::span<const uint64_t> counter_buffer_offsets, bool has_counter_buffers,
                                       bool has_counter_buffer_offsets, bool begin);

        struct impl;
        std::unique_ptr<impl> impl_;
    };
}
