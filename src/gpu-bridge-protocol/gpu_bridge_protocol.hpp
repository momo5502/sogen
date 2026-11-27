#pragma once

// Wire protocol for the Sogen GPU paravirtualization bridge.
//
// The guest talks to the host through a virtual driver device (\\.\SogenGpu, i.e.
// \Device\SogenGpu) using NtDeviceIoControlFile. The IOCTL code selects a command;
// the input/output buffers carry the (de)serialized payload. This header is the single
// source of truth for that boundary and is intentionally lightweight
// so it can be included unchanged by both the emulator and guest-side shims.

#include <array>
#include <cstdint>

namespace sogen::gpu_bridge
{
    // Identifies a valid bridge and lets the guest detect a host that speaks a different
    // protocol revision before issuing any further commands.
    inline constexpr uint32_t protocol_magic = 0x55504753; // 'SGPU'
    inline constexpr uint32_t protocol_version = 52;

    // Windows IOCTL encoding: CTL_CODE(DeviceType, Function, Method, Access).
    //   value = (DeviceType << 16) | (Access << 14) | (Function << 2) | Method
    // We use FILE_DEVICE_UNKNOWN (0x22), METHOD_BUFFERED (0) and FILE_ANY_ACCESS (0), and
    // keep functions in the vendor-defined range (>= 0x800), matching how a real driver
    // would lay out its private control codes.
    inline constexpr uint32_t device_type = 0x22; // FILE_DEVICE_UNKNOWN
    inline constexpr uint32_t method_buffered = 0;
    inline constexpr uint32_t file_any_access = 0;

    constexpr uint32_t make_ioctl(const uint32_t function)
    {
        return (device_type << 16) | (file_any_access << 14) | (function << 2) | method_buffered;
    }

    enum class command : uint32_t
    {
        get_version = 0x800,
        create_instance = 0x801,
        destroy_instance = 0x802,
        enumerate_physical_devices = 0x803,
        get_physical_device_properties = 0x804,
        get_queue_family_properties = 0x805,
        create_device = 0x806,
        get_device_queue = 0x807,
        destroy_device = 0x808,
        create_command_pool = 0x809,
        destroy_command_pool = 0x80A,
        allocate_command_buffer = 0x80B,
        free_command_buffer = 0x80C,
        begin_command_buffer = 0x80D,
        end_command_buffer = 0x80E,
        create_fence = 0x80F,
        destroy_fence = 0x810,
        reset_fence = 0x811,
        get_fence_status = 0x812,
        queue_submit = 0x813,
        get_physical_device_memory_properties = 0x814,
        allocate_memory = 0x815,
        free_memory = 0x816,
        create_buffer = 0x817,
        destroy_buffer = 0x818,
        get_buffer_memory_requirements = 0x819,
        bind_buffer_memory = 0x81A,
        cmd_fill_buffer = 0x81B,
        download_memory = 0x81C,
        upload_memory = 0x81D,
        create_image = 0x81E,
        destroy_image = 0x81F,
        get_image_memory_requirements = 0x820,
        bind_image_memory = 0x821,
        cmd_pipeline_barrier = 0x822,
        cmd_clear_color_image = 0x823,
        cmd_copy_image_to_buffer = 0x824,
        create_surface = 0x825,
        destroy_surface = 0x826,
        create_swapchain = 0x827,
        destroy_swapchain = 0x828,
        get_swapchain_images = 0x829,
        acquire_next_image = 0x82A,
        queue_present = 0x82B,
        create_shader_module = 0x82C,
        destroy_shader_module = 0x82D,
        create_image_view = 0x82E,
        destroy_image_view = 0x82F,
        create_render_pass = 0x830,
        destroy_render_pass = 0x831,
        create_framebuffer = 0x832,
        destroy_framebuffer = 0x833,
        create_pipeline_layout = 0x834,
        destroy_pipeline_layout = 0x835,
        create_graphics_pipeline = 0x836,
        destroy_pipeline = 0x837,
        cmd_begin_render_pass = 0x838,
        cmd_bind_pipeline = 0x839,
        cmd_draw = 0x83A,
        cmd_end_render_pass = 0x83B,
        cmd_push_constants = 0x83C,
        get_surface_capabilities = 0x83D,
        record_commands = 0x83E,
        cmd_bind_vertex_buffers = 0x83F,
        cmd_bind_index_buffer = 0x840,
        cmd_draw_indexed = 0x841,
        create_descriptor_set_layout = 0x842,
        destroy_descriptor_set_layout = 0x843,
        create_descriptor_pool = 0x844,
        destroy_descriptor_pool = 0x845,
        allocate_descriptor_sets = 0x846,
        update_descriptor_sets = 0x847,
        cmd_bind_descriptor_sets = 0x848,
        create_sampler = 0x849,
        destroy_sampler = 0x84A,
        cmd_copy_buffer_to_image = 0x84B,
        enumerate_device_extension_properties = 0x84C,
        get_physical_device_features2 = 0x84D,
        create_semaphore = 0x84E,
        destroy_semaphore = 0x84F,
        create_compute_pipeline = 0x850,
        get_physical_device_properties2 = 0x851,
        get_semaphore_counter_value = 0x852,
        signal_semaphore = 0x853,
        wait_semaphores = 0x854,
        get_buffer_device_address = 0x855,
        queue_submit2 = 0x856,
        get_physical_device_format_properties = 0x857,
        queue_wait_idle = 0x858,
        device_wait_idle = 0x859,
        reset_command_pool = 0x85A,
        reset_command_buffer = 0x85B,
        get_physical_device_image_format_properties = 0x85C,
        cmd_dispatch = 0x85D,
        cmd_dispatch_indirect = 0x85E,
        cmd_clear_depth_stencil_image = 0x85F,
        get_image_subresource_layout = 0x860,
        cmd_copy_buffer = 0x861,
        create_buffer_view = 0x862,
        destroy_buffer_view = 0x863,
        create_query_pool = 0x864,
        destroy_query_pool = 0x865,
        get_query_pool_results = 0x866,
        cmd_reset_query_pool = 0x867,
        cmd_begin_query = 0x868,
        cmd_end_query = 0x869,
        cmd_write_timestamp = 0x86A,
        reset_query_pool = 0x86B,
        cmd_bind_vertex_buffers2 = 0x86C,
        cmd_begin_rendering = 0x86D,
        cmd_end_rendering = 0x86E,
        cmd_execute_commands = 0x86F,
        cmd_set_viewport = 0x870,
        cmd_set_scissor = 0x871,
        cmd_set_depth_bias = 0x872,
        cmd_set_blend_constants = 0x873,
        cmd_set_depth_bounds = 0x874,
        cmd_set_line_width = 0x875,
        cmd_set_stencil = 0x876,
        cmd_set_stencil_op = 0x877,
        cmd_set_dynamic_u32 = 0x878,
        create_event = 0x879,
        destroy_event = 0x87A,
        get_event_status = 0x87B,
        set_event = 0x87C,
        reset_event = 0x87D,
        cmd_resolve_image = 0x87E,
        cmd_update_buffer = 0x87F,
        map_memory_direct = 0x880,
        unmap_memory_direct = 0x881,
        flush_mapped_memory_direct = 0x882,
        invalidate_mapped_memory_direct = 0x883,
        cmd_copy_image = 0x884,
        get_physical_device_memory_budget = 0x885,
        // The shim's coalesced descriptor work: a sequence of descriptor_batch_record-led records (vkUpdateDescriptorSets
        // blobs and the vkAllocateDescriptorSets calls the shim answered itself), applied in issue order.
        update_descriptor_sets_batch = 0x886,
        cmd_blit_image = 0x887,
        reset_descriptor_pool = 0x888,
        cmd_clear_attachments = 0x889,
        cmd_copy_query_pool_results = 0x88A,
        cmd_draw_indexed_indirect = 0x88B,
        cmd_draw_indexed_indirect_count = 0x88C,
        cmd_draw_indirect = 0x88D,
        cmd_draw_indirect_count = 0x88E,
        cmd_next_subpass = 0x88F,
        free_descriptor_sets = 0x890,
        get_shader_module_identifier = 0x891,
        get_shader_module_create_info_identifier = 0x892,
        get_descriptor_set_layout_support = 0x893,
        cmd_bind_transform_feedback_buffers = 0x894,
        cmd_begin_transform_feedback = 0x895,
        cmd_end_transform_feedback = 0x896,
        cmd_begin_query_indexed = 0x897,
        cmd_end_query_indexed = 0x898,
        cmd_draw_indirect_byte_count = 0x899,
        cmd_write_timestamp2 = 0x89A,
        get_physical_device_cooperative_matrix_properties = 0x89B,
        get_physical_device_fragment_shading_rates = 0x89C,
        get_physical_device_calibrateable_time_domains = 0x89D,
        create_pipeline_cache = 0x89E,
        destroy_pipeline_cache = 0x89F,
        get_pipeline_cache_data = 0x8A0,
        merge_pipeline_caches = 0x8A1,
        get_device_memory_commitment = 0x8A2,
        get_calibrated_timestamps = 0x8A3,
        get_surface_support = 0x8A4,
        get_surface_formats = 0x8A5,
        get_surface_present_modes = 0x8A6,
        cmd_set_sample_mask = 0x8A7,
        cmd_push_descriptor_set = 0x8A8,
        get_render_area_granularity = 0x8A9,
        cmd_dispatch_base = 0x8AA,
        // The pending coalesced descriptor records, then a vkAllocateDescriptorSets request, applied in that order in one
        // round trip: descriptor_updates_prefix, updates_bytes of descriptor_batch_record-led records (as in
        // update_descriptor_sets_batch), then the allocate_descriptor_sets_request with its arrays. Answers as
        // allocate_descriptor_sets does.
        allocate_descriptor_sets_with_updates = 0x8AB,
        // vkGetDeviceImageMemoryRequirements: what get_image_memory_requirements would answer for the image a
        // create_image_request makes, without making it. Takes a create_image_request, answers a memory_requirements_response.
        get_device_image_memory_requirements = 0x8AC,
        // destroy_image for an image the guest destroyed earlier, then create_image, in one round trip: a
        // create_image_after_destroy_request. Answers as create_image does.
        create_image_after_destroy = 0x8AD,
        // Maps this handle's command ring (command_ring_header) into the guest, once. No input; answers a
        // create_command_ring_response, with VK_ERROR_FEATURE_NOT_PRESENT where the backend cannot map host memory into the
        // guest, and the shim then keeps making every call.
        create_command_ring = 0x8AE,
        // Runs the command ring to its head, as every other call does before itself; the shim sends it when the ring is
        // full. No input; answers a result_response with the ring's first_error.
        drain_command_ring = 0x8AF,
        // Recorded: vkCmdSetEvent(2), a cmd_set_event_request.
        cmd_set_event = 0x8B0,
        // Recorded: vkCmdResetEvent(2), a cmd_reset_event_request.
        cmd_reset_event = 0x8B1,
        // Recorded: vkCmdWaitEvents(2), a cmd_wait_events_request.
        cmd_wait_events = 0x8B2,
    };

    // Discriminator for cmd_set_dynamic_u32: the family of extended-dynamic-state setters that all take a
    // single uint32 value (VkBool32 / enum). One wire command replaces ~a dozen near-identical vkCmdSet*.
    enum class dynamic_state_u32 : uint32_t
    {
        cull_mode = 0,
        front_face = 1,
        primitive_topology = 2,
        depth_test_enable = 3,
        depth_write_enable = 4,
        depth_compare_op = 5,
        depth_bounds_test_enable = 6,
        stencil_test_enable = 7,
        rasterizer_discard_enable = 8,
        depth_bias_enable = 9,
        primitive_restart_enable = 10,
        depth_clip_enable = 11,
        alpha_to_coverage_enable = 12,
        rasterization_samples = 13,
        line_rasterization_mode = 14,
        attachment_feedback_loop_enable = 15,
        depth_clip_negative_one_to_one = 16,
    };

    // Discriminator for cmd_set_stencil: which of the three single-value stencil dynamic states to set.
    enum class stencil_dynamic_state : uint32_t
    {
        compare_mask = 0,
        write_mask = 1,
        reference = 2,
    };

    inline constexpr uint32_t ioctl_get_version = make_ioctl(static_cast<uint32_t>(command::get_version));
    inline constexpr uint32_t ioctl_create_instance = make_ioctl(static_cast<uint32_t>(command::create_instance));
    inline constexpr uint32_t ioctl_destroy_instance = make_ioctl(static_cast<uint32_t>(command::destroy_instance));
    inline constexpr uint32_t ioctl_enumerate_physical_devices = make_ioctl(static_cast<uint32_t>(command::enumerate_physical_devices));
    inline constexpr uint32_t ioctl_get_physical_device_properties =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_properties));
    inline constexpr uint32_t ioctl_get_queue_family_properties = make_ioctl(static_cast<uint32_t>(command::get_queue_family_properties));
    inline constexpr uint32_t ioctl_create_device = make_ioctl(static_cast<uint32_t>(command::create_device));
    inline constexpr uint32_t ioctl_get_device_queue = make_ioctl(static_cast<uint32_t>(command::get_device_queue));
    inline constexpr uint32_t ioctl_destroy_device = make_ioctl(static_cast<uint32_t>(command::destroy_device));
    inline constexpr uint32_t ioctl_create_command_pool = make_ioctl(static_cast<uint32_t>(command::create_command_pool));
    inline constexpr uint32_t ioctl_destroy_command_pool = make_ioctl(static_cast<uint32_t>(command::destroy_command_pool));
    inline constexpr uint32_t ioctl_allocate_command_buffer = make_ioctl(static_cast<uint32_t>(command::allocate_command_buffer));
    inline constexpr uint32_t ioctl_free_command_buffer = make_ioctl(static_cast<uint32_t>(command::free_command_buffer));
    inline constexpr uint32_t ioctl_create_fence = make_ioctl(static_cast<uint32_t>(command::create_fence));
    inline constexpr uint32_t ioctl_destroy_fence = make_ioctl(static_cast<uint32_t>(command::destroy_fence));
    inline constexpr uint32_t ioctl_reset_fence = make_ioctl(static_cast<uint32_t>(command::reset_fence));
    inline constexpr uint32_t ioctl_get_fence_status = make_ioctl(static_cast<uint32_t>(command::get_fence_status));
    inline constexpr uint32_t ioctl_queue_submit = make_ioctl(static_cast<uint32_t>(command::queue_submit));
    inline constexpr uint32_t ioctl_get_physical_device_memory_properties =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_memory_properties));
    inline constexpr uint32_t ioctl_allocate_memory = make_ioctl(static_cast<uint32_t>(command::allocate_memory));
    inline constexpr uint32_t ioctl_free_memory = make_ioctl(static_cast<uint32_t>(command::free_memory));
    inline constexpr uint32_t ioctl_create_buffer = make_ioctl(static_cast<uint32_t>(command::create_buffer));
    inline constexpr uint32_t ioctl_destroy_buffer = make_ioctl(static_cast<uint32_t>(command::destroy_buffer));
    inline constexpr uint32_t ioctl_get_buffer_memory_requirements =
        make_ioctl(static_cast<uint32_t>(command::get_buffer_memory_requirements));
    inline constexpr uint32_t ioctl_bind_buffer_memory = make_ioctl(static_cast<uint32_t>(command::bind_buffer_memory));
    inline constexpr uint32_t ioctl_download_memory = make_ioctl(static_cast<uint32_t>(command::download_memory));
    inline constexpr uint32_t ioctl_upload_memory = make_ioctl(static_cast<uint32_t>(command::upload_memory));
    inline constexpr uint32_t ioctl_create_image = make_ioctl(static_cast<uint32_t>(command::create_image));
    inline constexpr uint32_t ioctl_destroy_image = make_ioctl(static_cast<uint32_t>(command::destroy_image));
    inline constexpr uint32_t ioctl_get_image_memory_requirements =
        make_ioctl(static_cast<uint32_t>(command::get_image_memory_requirements));
    inline constexpr uint32_t ioctl_get_image_subresource_layout = make_ioctl(static_cast<uint32_t>(command::get_image_subresource_layout));
    inline constexpr uint32_t ioctl_get_render_area_granularity = make_ioctl(static_cast<uint32_t>(command::get_render_area_granularity));
    inline constexpr uint32_t ioctl_bind_image_memory = make_ioctl(static_cast<uint32_t>(command::bind_image_memory));
    inline constexpr uint32_t ioctl_create_surface = make_ioctl(static_cast<uint32_t>(command::create_surface));
    inline constexpr uint32_t ioctl_destroy_surface = make_ioctl(static_cast<uint32_t>(command::destroy_surface));
    inline constexpr uint32_t ioctl_create_swapchain = make_ioctl(static_cast<uint32_t>(command::create_swapchain));
    inline constexpr uint32_t ioctl_destroy_swapchain = make_ioctl(static_cast<uint32_t>(command::destroy_swapchain));
    inline constexpr uint32_t ioctl_get_swapchain_images = make_ioctl(static_cast<uint32_t>(command::get_swapchain_images));
    inline constexpr uint32_t ioctl_acquire_next_image = make_ioctl(static_cast<uint32_t>(command::acquire_next_image));
    inline constexpr uint32_t ioctl_queue_present = make_ioctl(static_cast<uint32_t>(command::queue_present));
    inline constexpr uint32_t ioctl_create_shader_module = make_ioctl(static_cast<uint32_t>(command::create_shader_module));
    inline constexpr uint32_t ioctl_destroy_shader_module = make_ioctl(static_cast<uint32_t>(command::destroy_shader_module));
    inline constexpr uint32_t ioctl_get_shader_module_identifier = make_ioctl(static_cast<uint32_t>(command::get_shader_module_identifier));
    inline constexpr uint32_t ioctl_get_shader_module_create_info_identifier =
        make_ioctl(static_cast<uint32_t>(command::get_shader_module_create_info_identifier));
    inline constexpr uint32_t ioctl_create_image_view = make_ioctl(static_cast<uint32_t>(command::create_image_view));
    inline constexpr uint32_t ioctl_destroy_image_view = make_ioctl(static_cast<uint32_t>(command::destroy_image_view));
    inline constexpr uint32_t ioctl_create_buffer_view = make_ioctl(static_cast<uint32_t>(command::create_buffer_view));
    inline constexpr uint32_t ioctl_destroy_buffer_view = make_ioctl(static_cast<uint32_t>(command::destroy_buffer_view));
    inline constexpr uint32_t ioctl_create_query_pool = make_ioctl(static_cast<uint32_t>(command::create_query_pool));
    inline constexpr uint32_t ioctl_destroy_query_pool = make_ioctl(static_cast<uint32_t>(command::destroy_query_pool));
    inline constexpr uint32_t ioctl_get_query_pool_results = make_ioctl(static_cast<uint32_t>(command::get_query_pool_results));
    inline constexpr uint32_t ioctl_reset_query_pool = make_ioctl(static_cast<uint32_t>(command::reset_query_pool));
    inline constexpr uint32_t ioctl_create_render_pass = make_ioctl(static_cast<uint32_t>(command::create_render_pass));
    inline constexpr uint32_t ioctl_destroy_render_pass = make_ioctl(static_cast<uint32_t>(command::destroy_render_pass));
    inline constexpr uint32_t ioctl_create_framebuffer = make_ioctl(static_cast<uint32_t>(command::create_framebuffer));
    inline constexpr uint32_t ioctl_destroy_framebuffer = make_ioctl(static_cast<uint32_t>(command::destroy_framebuffer));
    inline constexpr uint32_t ioctl_create_pipeline_layout = make_ioctl(static_cast<uint32_t>(command::create_pipeline_layout));
    inline constexpr uint32_t ioctl_destroy_pipeline_layout = make_ioctl(static_cast<uint32_t>(command::destroy_pipeline_layout));
    inline constexpr uint32_t ioctl_create_graphics_pipeline = make_ioctl(static_cast<uint32_t>(command::create_graphics_pipeline));
    inline constexpr uint32_t ioctl_destroy_pipeline = make_ioctl(static_cast<uint32_t>(command::destroy_pipeline));
    inline constexpr uint32_t ioctl_get_surface_capabilities = make_ioctl(static_cast<uint32_t>(command::get_surface_capabilities));
    inline constexpr uint32_t ioctl_get_surface_support = make_ioctl(static_cast<uint32_t>(command::get_surface_support));
    inline constexpr uint32_t ioctl_get_surface_formats = make_ioctl(static_cast<uint32_t>(command::get_surface_formats));
    inline constexpr uint32_t ioctl_get_surface_present_modes = make_ioctl(static_cast<uint32_t>(command::get_surface_present_modes));
    inline constexpr uint32_t ioctl_record_commands = make_ioctl(static_cast<uint32_t>(command::record_commands));
    inline constexpr uint32_t ioctl_create_descriptor_set_layout = make_ioctl(static_cast<uint32_t>(command::create_descriptor_set_layout));
    inline constexpr uint32_t ioctl_get_descriptor_set_layout_support =
        make_ioctl(static_cast<uint32_t>(command::get_descriptor_set_layout_support));
    inline constexpr uint32_t ioctl_destroy_descriptor_set_layout =
        make_ioctl(static_cast<uint32_t>(command::destroy_descriptor_set_layout));
    inline constexpr uint32_t ioctl_create_descriptor_pool = make_ioctl(static_cast<uint32_t>(command::create_descriptor_pool));
    inline constexpr uint32_t ioctl_destroy_descriptor_pool = make_ioctl(static_cast<uint32_t>(command::destroy_descriptor_pool));
    inline constexpr uint32_t ioctl_reset_descriptor_pool = make_ioctl(static_cast<uint32_t>(command::reset_descriptor_pool));
    inline constexpr uint32_t ioctl_allocate_descriptor_sets = make_ioctl(static_cast<uint32_t>(command::allocate_descriptor_sets));
    inline constexpr uint32_t ioctl_free_descriptor_sets = make_ioctl(static_cast<uint32_t>(command::free_descriptor_sets));
    inline constexpr uint32_t ioctl_update_descriptor_sets = make_ioctl(static_cast<uint32_t>(command::update_descriptor_sets));
    inline constexpr uint32_t ioctl_update_descriptor_sets_batch = make_ioctl(static_cast<uint32_t>(command::update_descriptor_sets_batch));
    inline constexpr uint32_t ioctl_allocate_descriptor_sets_with_updates =
        make_ioctl(static_cast<uint32_t>(command::allocate_descriptor_sets_with_updates));
    inline constexpr uint32_t ioctl_get_device_image_memory_requirements =
        make_ioctl(static_cast<uint32_t>(command::get_device_image_memory_requirements));
    inline constexpr uint32_t ioctl_create_image_after_destroy = make_ioctl(static_cast<uint32_t>(command::create_image_after_destroy));
    inline constexpr uint32_t ioctl_create_command_ring = make_ioctl(static_cast<uint32_t>(command::create_command_ring));
    inline constexpr uint32_t ioctl_drain_command_ring = make_ioctl(static_cast<uint32_t>(command::drain_command_ring));
    inline constexpr uint32_t ioctl_create_sampler = make_ioctl(static_cast<uint32_t>(command::create_sampler));
    inline constexpr uint32_t ioctl_destroy_sampler = make_ioctl(static_cast<uint32_t>(command::destroy_sampler));
    inline constexpr uint32_t ioctl_enumerate_device_extension_properties =
        make_ioctl(static_cast<uint32_t>(command::enumerate_device_extension_properties));
    inline constexpr uint32_t ioctl_get_physical_device_features2 =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_features2));
    inline constexpr uint32_t ioctl_create_semaphore = make_ioctl(static_cast<uint32_t>(command::create_semaphore));
    inline constexpr uint32_t ioctl_destroy_semaphore = make_ioctl(static_cast<uint32_t>(command::destroy_semaphore));
    inline constexpr uint32_t ioctl_create_compute_pipeline = make_ioctl(static_cast<uint32_t>(command::create_compute_pipeline));
    inline constexpr uint32_t ioctl_get_physical_device_properties2 =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_properties2));
    inline constexpr uint32_t ioctl_get_semaphore_counter_value = make_ioctl(static_cast<uint32_t>(command::get_semaphore_counter_value));
    inline constexpr uint32_t ioctl_signal_semaphore = make_ioctl(static_cast<uint32_t>(command::signal_semaphore));
    inline constexpr uint32_t ioctl_wait_semaphores = make_ioctl(static_cast<uint32_t>(command::wait_semaphores));
    inline constexpr uint32_t ioctl_get_buffer_device_address = make_ioctl(static_cast<uint32_t>(command::get_buffer_device_address));
    inline constexpr uint32_t ioctl_queue_submit2 = make_ioctl(static_cast<uint32_t>(command::queue_submit2));
    inline constexpr uint32_t ioctl_get_physical_device_format_properties =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_format_properties));
    inline constexpr uint32_t ioctl_queue_wait_idle = make_ioctl(static_cast<uint32_t>(command::queue_wait_idle));
    inline constexpr uint32_t ioctl_device_wait_idle = make_ioctl(static_cast<uint32_t>(command::device_wait_idle));
    inline constexpr uint32_t ioctl_reset_command_pool = make_ioctl(static_cast<uint32_t>(command::reset_command_pool));
    inline constexpr uint32_t ioctl_reset_command_buffer = make_ioctl(static_cast<uint32_t>(command::reset_command_buffer));
    inline constexpr uint32_t ioctl_get_physical_device_image_format_properties =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_image_format_properties));
    inline constexpr uint32_t ioctl_create_event = make_ioctl(static_cast<uint32_t>(command::create_event));
    inline constexpr uint32_t ioctl_destroy_event = make_ioctl(static_cast<uint32_t>(command::destroy_event));
    inline constexpr uint32_t ioctl_get_event_status = make_ioctl(static_cast<uint32_t>(command::get_event_status));
    inline constexpr uint32_t ioctl_set_event = make_ioctl(static_cast<uint32_t>(command::set_event));
    inline constexpr uint32_t ioctl_reset_event = make_ioctl(static_cast<uint32_t>(command::reset_event));
    inline constexpr uint32_t ioctl_cmd_resolve_image = make_ioctl(static_cast<uint32_t>(command::cmd_resolve_image));
    inline constexpr uint32_t ioctl_cmd_copy_image = make_ioctl(static_cast<uint32_t>(command::cmd_copy_image));
    inline constexpr uint32_t ioctl_cmd_update_buffer = make_ioctl(static_cast<uint32_t>(command::cmd_update_buffer));
    inline constexpr uint32_t ioctl_map_memory_direct = make_ioctl(static_cast<uint32_t>(command::map_memory_direct));
    inline constexpr uint32_t ioctl_unmap_memory_direct = make_ioctl(static_cast<uint32_t>(command::unmap_memory_direct));
    inline constexpr uint32_t ioctl_flush_mapped_memory_direct = make_ioctl(static_cast<uint32_t>(command::flush_mapped_memory_direct));
    inline constexpr uint32_t ioctl_invalidate_mapped_memory_direct =
        make_ioctl(static_cast<uint32_t>(command::invalidate_mapped_memory_direct));
    inline constexpr uint32_t ioctl_get_physical_device_memory_budget =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_memory_budget));
    inline constexpr uint32_t ioctl_get_physical_device_cooperative_matrix_properties =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_cooperative_matrix_properties));
    inline constexpr uint32_t ioctl_get_physical_device_fragment_shading_rates =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_fragment_shading_rates));
    inline constexpr uint32_t ioctl_get_physical_device_calibrateable_time_domains =
        make_ioctl(static_cast<uint32_t>(command::get_physical_device_calibrateable_time_domains));
    inline constexpr uint32_t ioctl_get_device_memory_commitment = make_ioctl(static_cast<uint32_t>(command::get_device_memory_commitment));
    inline constexpr uint32_t ioctl_get_calibrated_timestamps = make_ioctl(static_cast<uint32_t>(command::get_calibrated_timestamps));
    inline constexpr uint32_t ioctl_create_pipeline_cache = make_ioctl(static_cast<uint32_t>(command::create_pipeline_cache));
    inline constexpr uint32_t ioctl_destroy_pipeline_cache = make_ioctl(static_cast<uint32_t>(command::destroy_pipeline_cache));
    inline constexpr uint32_t ioctl_get_pipeline_cache_data = make_ioctl(static_cast<uint32_t>(command::get_pipeline_cache_data));
    inline constexpr uint32_t ioctl_merge_pipeline_caches = make_ioctl(static_cast<uint32_t>(command::merge_pipeline_caches));

    // Opaque identifier handed to the guest in place of a host Vulkan handle. The host keeps the
    // real VkInstance / VkPhysicalDevice / ... in a table and the guest only ever sees this id, so
    // raw host pointers never cross the boundary.
    using object_id = uint64_t;

    inline constexpr object_id null_object = 0;

    // Real Vulkan structs (VkPhysicalDeviceProperties, ...) ride the wire as raw bytes; both sides
    // agree on their layout through their own <vulkan/vulkan_core.h>. This keeps the protocol header
    // dependency-free while still passing native structures unchanged.

    struct version_response
    {
        uint32_t magic;   // protocol_magic
        uint32_t version; // protocol_version
    };

    struct create_instance_response
    {
        int32_t vk_result;  // VkResult from the host
        uint32_t reserved;  // padding / future flags
        object_id instance; // null_object on failure
    };

    struct destroy_instance_request
    {
        object_id instance;
    };

    struct enumerate_physical_devices_request
    {
        object_id instance;
        uint32_t max_count; // capacity of the device-id array in the output buffer (after the header)
        uint32_t reserved;
    };

    // ioctl_enumerate_physical_devices: out header, immediately followed by `count` object_id entries
    struct enumerate_physical_devices_response
    {
        int32_t vk_result;
        uint32_t count; // number of physical devices reported by the host
        // object_id devices[count];
    };

    struct physical_device_enumeration_request
    {
        object_id physical_device;
        uint32_t max_count;
        uint32_t has_entries;
    };

    struct physical_device_enumeration_response
    {
        int32_t vk_result;
        uint32_t count;
    };

    struct cooperative_matrix_property
    {
        uint32_t m_size;
        uint32_t n_size;
        uint32_t k_size;
        uint32_t a_type;
        uint32_t b_type;
        uint32_t c_type;
        uint32_t result_type;
        uint32_t saturating_accumulation;
        uint32_t scope;
    };

    struct fragment_shading_rate
    {
        uint32_t sample_counts;
        uint32_t width;
        uint32_t height;
    };

    // ioctl_get_physical_device_properties: in (out = raw VkPhysicalDeviceProperties bytes)
    struct get_physical_device_properties_request
    {
        object_id physical_device;
    };

    struct get_queue_family_properties_request
    {
        object_id physical_device;
        uint32_t max_count; // capacity (in entries) of the array following the response header
        uint32_t query_ownership_transfer;
    };

    // ioctl_get_queue_family_properties: out header, followed by queue_family_properties entries
    struct get_queue_family_properties_response
    {
        uint32_t count; // true number of queue families on the device
        uint32_t reserved;
    };

    struct queue_family_properties
    {
        uint32_t queue_flags;
        uint32_t queue_count;
        uint32_t timestamp_valid_bits;
        uint32_t min_image_transfer_granularity_width;
        uint32_t min_image_transfer_granularity_height;
        uint32_t min_image_transfer_granularity_depth;
        uint32_t optimal_image_transfer_to_queue_families;
    };

    struct enumerate_device_extension_properties_request
    {
        object_id physical_device;
        uint32_t max_count; // capacity (entries) of the VkExtensionProperties array after the response header
        uint32_t reserved;
    };

    // ioctl_enumerate_device_extension_properties: out header, followed by `count` raw VkExtensionProperties
    struct enumerate_device_extension_properties_response
    {
        int32_t vk_result;
        uint32_t count; // true number of device extensions on the device
    };

    // One serialized pNext feature struct: the {sType, pNext} header is dropped and only the run of
    // VkBool32 toggles after it crosses the wire. Shared by features2 queries and create_device.
    struct feature_chain_record
    {
        uint32_t s_type;    // VkStructureType
        uint32_t body_size; // bytes of feature-bool body following this header (0 if the sType is unknown to the host)
    };

    // ioctl_get_physical_device_features2: in header, followed by `struct_count` uint32 sType values
    // (the sTypes of the pNext structs the caller chained onto VkPhysicalDeviceFeatures2).
    struct get_physical_device_features2_request
    {
        object_id physical_device;
        uint32_t struct_count;
        uint32_t reserved;
    };

    // ioctl_get_physical_device_features2: out header, followed by `struct_count` records, each a
    // feature_chain_record + body_size bytes, in the same order as the requested sTypes.
    struct get_physical_device_features2_response
    {
        int32_t vk_result;
        uint32_t struct_count;
    };

    // ioctl_get_physical_device_properties2: same chain convention as features2, but for the property
    // structs chained onto VkPhysicalDeviceProperties2 (the base VkPhysicalDeviceProperties is fetched
    // separately via ioctl_get_physical_device_properties; only the pNext structs travel here).
    struct get_physical_device_properties2_request
    {
        object_id physical_device;
        uint32_t struct_count;
        uint32_t reserved;
    };

    struct get_physical_device_properties2_response
    {
        int32_t vk_result;
        uint32_t struct_count;
    };

    // ioctl_create_device: in (single queue from one family). The header is followed by:
    //   (a) `extension_count` NUL-terminated extension-name strings (extension_blob_size bytes), then
    //   (b) `feature_struct_count` feature_chain_record + body entries (feature_blob_size bytes) -- the
    //       same chain format as get_physical_device_features2, carrying the features to enable
    //       (a VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 record holds the base VkPhysicalDeviceFeatures).
    // One requested queue family in a vkCreateDevice call. The wire carries `queue_create_count` of these
    // immediately after create_device_request, before the extension and feature blobs.
    struct device_queue_create_entry
    {
        uint32_t queue_family_index;
        uint32_t queue_count;
    };

    struct create_device_request
    {
        object_id physical_device;
        uint32_t queue_create_count;
        uint32_t extension_count;
        uint32_t extension_blob_size;
        uint32_t feature_struct_count;
        uint32_t feature_blob_size;
        uint32_t reserved;
    };

    struct create_device_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id device; // null_object on failure
    };

    struct get_device_queue_request
    {
        object_id device;
        uint32_t queue_family_index;
        uint32_t queue_index;
    };

    struct get_device_queue_response
    {
        object_id queue; // null_object on failure
    };

    struct destroy_device_request
    {
        object_id device;
    };

    // Generic output for commands that only report a VkResult.
    struct result_response
    {
        int32_t vk_result;
        uint32_t reserved;
    };

    struct create_command_pool_request
    {
        object_id device;
        uint32_t queue_family_index;
        uint32_t flags;
    };

    struct create_command_pool_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id command_pool;
    };

    struct destroy_command_pool_request
    {
        object_id device;
        object_id command_pool;
    };

    struct allocate_command_buffer_request
    {
        object_id device;
        object_id command_pool;
        uint32_t level; // VkCommandBufferLevel (0 = primary, 1 = secondary)
        uint32_t reserved;
    };

    struct allocate_command_buffer_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id command_buffer;
    };

    struct free_command_buffer_request
    {
        object_id device;
        object_id command_pool;
        object_id command_buffer;
    };

    // For a secondary command buffer recorded inside dynamic rendering, the begin carries the inheritance
    // rendering info (immediately followed by `inherit_color_count` uint32 VkFormat color formats).
    struct begin_command_buffer_request
    {
        object_id command_buffer;
        uint32_t flags;
        uint32_t is_secondary;
        uint32_t inherit_view_mask;
        uint32_t inherit_color_count;
        uint32_t inherit_depth_format;          // VkFormat
        uint32_t inherit_stencil_format;        // VkFormat
        uint32_t inherit_rasterization_samples; // VkSampleCountFlagBits
        uint32_t inherit_rendering_flags;       // VkRenderingFlags
        // uint32_t inherit_color_formats[inherit_color_count];
    };

    struct end_command_buffer_request
    {
        object_id command_buffer;
    };

    struct create_fence_request
    {
        object_id device;
        uint32_t flags;
        uint32_t reserved;
    };

    struct create_fence_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id fence;
    };

    struct destroy_fence_request
    {
        object_id device;
        object_id fence;
    };

    struct create_semaphore_request
    {
        object_id device;
        uint32_t flags;
        uint32_t semaphore_type; // VkSemaphoreType: 0 = binary, 1 = timeline
        uint64_t initial_value;  // timeline initial value (ignored for binary)
    };

    struct create_semaphore_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id semaphore;
    };

    struct destroy_semaphore_request
    {
        object_id device;
        object_id semaphore;
    };

    struct get_semaphore_counter_value_request
    {
        object_id device;
        object_id semaphore;
    };

    struct get_semaphore_counter_value_response
    {
        int32_t vk_result;
        uint32_t reserved;
        uint64_t value;
    };

    struct signal_semaphore_request
    {
        object_id device;
        object_id semaphore;
        uint64_t value;
    };

    // wait_semaphores: header followed by `semaphore_count` { object_id semaphore; uint64_t value; } pairs.
    struct wait_semaphores_request
    {
        object_id device;
        uint32_t flags; // VkSemaphoreWaitFlags
        uint32_t semaphore_count;
        uint64_t timeout;
    };

    struct wait_semaphore_entry
    {
        object_id semaphore;
        uint64_t value;
    };

    struct get_buffer_device_address_request
    {
        object_id device;
        object_id buffer;
    };

    struct get_buffer_device_address_response
    {
        uint64_t address;
    };

    // queue_submit2: header followed by `wait_count` submit2_semaphore_entry, then `command_buffer_count`
    // object_id command buffers, then `signal_count` submit2_semaphore_entry. Mirrors VkSubmitInfo2.
    struct queue_submit2_request
    {
        object_id queue;
        object_id fence; // 0 = none
        uint32_t wait_count;
        uint32_t command_buffer_count;
        uint32_t signal_count;
        uint32_t reserved;
    };

    struct submit2_semaphore_entry
    {
        object_id semaphore;
        uint64_t value;      // timeline value (ignored for binary semaphores)
        uint64_t stage_mask; // VkPipelineStageFlags2
    };

    struct get_physical_device_format_properties_request
    {
        object_id physical_device;
        uint32_t format; // VkFormat
        uint32_t reserved;
    };

    // Real VkFormatProperties feature flags for the queried format.
    struct get_physical_device_format_properties_response
    {
        uint32_t linear_tiling_features;
        uint32_t optimal_tiling_features;
        uint32_t buffer_features;
        uint32_t reserved;
    };

    struct reset_fence_request
    {
        object_id device;
        object_id fence;
    };

    // VK_NOT_READY (unsignaled). This is the non-blocking poll the guest spins on while yielding, so
    // the host thread is never blocked on the GPU.
    struct get_fence_status_request
    {
        object_id fence;
    };

    // VkEvent (host-set GPU event). create returns a handle; status/set/reset return a plain vk_result
    // (get returns VK_EVENT_SET / VK_EVENT_RESET, the non-blocking poll DXVK spins on).
    struct create_event_request
    {
        object_id device;
        uint32_t flags; // VkEventCreateFlags
        uint32_t reserved;
    };

    struct create_event_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id event;
    };

    struct destroy_event_request
    {
        object_id device;
        object_id event;
    };

    struct event_op_request
    {
        object_id device;
        object_id event;
    };

    struct get_event_status_request
    {
        object_id event;
    };

    struct queue_submit_request
    {
        object_id queue;
        object_id fence; // null_object for no fence
        uint32_t wait_count;
        uint32_t command_buffer_count;
        uint32_t signal_count;
        uint32_t has_timeline_info;
    };

    struct submit_semaphore_entry
    {
        object_id semaphore;
        uint32_t stage_mask; // VkPipelineStageFlags
        uint32_t reserved;
        uint64_t value; // timeline value; zero for binary semaphores
    };

    struct queue_wait_idle_request
    {
        object_id queue;
    };

    struct device_wait_idle_request
    {
        object_id device;
    };

    struct reset_command_pool_request
    {
        object_id device;
        object_id command_pool;
        uint32_t flags; // VkCommandPoolResetFlags
        uint32_t reserved;
    };

    struct reset_command_buffer_request
    {
        object_id command_buffer;
        uint32_t flags; // VkCommandBufferResetFlags
        uint32_t reserved;
    };

    struct get_physical_device_image_format_properties_request
    {
        object_id physical_device;
        uint32_t format; // VkFormat
        uint32_t type;   // VkImageType
        uint32_t tiling; // VkImageTiling
        uint32_t usage;  // VkImageUsageFlags
        uint32_t flags;  // VkImageCreateFlags
        uint32_t reserved;
    };

    // Mirrors VkImageFormatProperties with a fixed cross-bitness layout (maxResourceSize 8-byte aligned).
    struct get_physical_device_image_format_properties_response
    {
        int32_t vk_result;
        uint32_t max_mip_levels;
        uint32_t max_array_layers;
        uint32_t sample_counts; // VkSampleCountFlags
        uint32_t max_extent_width;
        uint32_t max_extent_height;
        uint32_t max_extent_depth;
        uint32_t reserved;
        uint64_t max_resource_size; // VkDeviceSize
    };

    // ioctl_get_physical_device_memory_properties: in (out = raw VkPhysicalDeviceMemoryProperties bytes)
    struct get_physical_device_memory_properties_request
    {
        object_id physical_device;
    };

    // VK_MAX_MEMORY_HEAPS is 16; mirror it here so the response is a fixed, self-describing size.
    inline constexpr uint32_t max_memory_heaps = 16;

    struct get_physical_device_memory_budget_request
    {
        object_id physical_device;
    };

    struct get_physical_device_memory_budget_response
    {
        int32_t vk_result;
        uint32_t heap_count;
        std::array<uint64_t, max_memory_heaps> heap_budget;
        std::array<uint64_t, max_memory_heaps> heap_usage;
    };

    struct allocate_memory_request
    {
        object_id device;
        uint64_t size; // VkDeviceSize allocationSize
        uint32_t memory_type_index;
        uint32_t flags;       // VkMemoryAllocateFlags
        uint32_t device_mask; // VkMemoryAllocateFlagsInfo::deviceMask
        uint32_t reserved;
    };

    struct allocate_memory_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id memory; // null_object on failure
    };

    struct free_memory_request
    {
        object_id device;
        object_id memory;
    };

    struct get_device_memory_commitment_request
    {
        object_id device;
        object_id memory;
    };

    struct get_device_memory_commitment_response
    {
        int32_t vk_result;
        uint32_t reserved;
        uint64_t committed_bytes;
    };

    struct create_buffer_request
    {
        object_id device;
        uint64_t size; // VkDeviceSize
        uint32_t usage;
        uint32_t reserved;
    };

    struct create_buffer_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id buffer; // null_object on failure
    };

    struct destroy_buffer_request
    {
        object_id device;
        object_id buffer;
    };

    struct get_buffer_memory_requirements_request
    {
        object_id device;
        object_id buffer;
    };

    // VkMemoryRequirements carried as explicit fields (shared by buffers and, later, images).
    struct memory_requirements_response
    {
        int32_t vk_result;
        uint32_t memory_type_bits;
        uint64_t size;      // VkDeviceSize
        uint64_t alignment; // VkDeviceSize
    };

    struct bind_buffer_memory_request
    {
        object_id device;
        object_id buffer;
        object_id memory;
        uint64_t offset; // VkDeviceSize
    };

    struct cmd_fill_buffer_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize (VK_WHOLE_SIZE allowed)
        uint32_t data;   // 32-bit value broadcast across the range
        uint32_t reserved;
    };

    // ioctl_download_memory: in (out = `size` raw bytes read from host-mapped memory)
    struct download_memory_request
    {
        object_id device;
        object_id memory;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize
    };

    // ioctl_upload_memory: in header immediately followed by `size` raw bytes;
    struct upload_memory_request
    {
        object_id device;
        object_id memory;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize
        // uint8_t bytes[size];
    };

    // Maps host-visible memory and aliases it directly into the guest address space (no staging copy).
    struct map_memory_direct_request
    {
        object_id device;
        object_id memory;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize
    };

    struct map_memory_direct_response
    {
        int32_t vk_result;
        uint32_t reserved;
        uint64_t guest_address; // 0 => not mappable directly, caller falls back to staging
    };

    inline constexpr uint64_t whole_size = ~0ULL; // VK_WHOLE_SIZE

    constexpr bool is_direct_map_range_valid(const uint64_t mapping_size, const uint64_t offset, const uint64_t size)
    {
        if (offset >= mapping_size)
        {
            return false;
        }

        return size == whole_size || (size != 0 && size <= mapping_size - offset);
    }

    struct unmap_memory_direct_request
    {
        object_id device;
        object_id memory;
    };

    struct mapped_memory_range_request
    {
        object_id device;
        object_id memory;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize
    };

    // A VkImageSubresourceRange flattened to plain integers (aspect/mips/layers).
    struct image_subresource_range
    {
        uint32_t aspect_mask; // VkImageAspectFlags
        uint32_t base_mip_level;
        uint32_t level_count;
        uint32_t base_array_layer;
        uint32_t layer_count;
    };

    struct create_image_request
    {
        object_id device;
        uint32_t format; // VkFormat
        uint32_t width;
        uint32_t height;
        uint32_t usage;        // VkImageUsageFlags
        uint32_t tiling;       // VkImageTiling
        uint32_t samples;      // VkSampleCountFlagBits (1 = no MSAA)
        uint32_t image_type;   // VkImageType (0=1D,1=2D,2=3D)
        uint32_t depth;        // extent.depth (3D textures); 0/1 => 1
        uint32_t mip_levels;   // 0 => 1
        uint32_t array_layers; // 0 => 1 (cubemaps = 6, arrays = N)
        uint32_t flags;        // VkImageCreateFlags (e.g. CUBE_COMPATIBLE)
    };

    // The new image with its VkMemoryRequirements, as get_image_memory_requirements answers for it.
    struct create_image_response
    {
        int32_t vk_result;
        uint32_t memory_type_bits;
        object_id image;    // null_object on failure
        uint64_t size;      // VkDeviceSize
        uint64_t alignment; // VkDeviceSize
    };

    struct destroy_image_request
    {
        object_id device;
        object_id image;
    };

    struct create_image_after_destroy_request
    {
        destroy_image_request destroy;
        create_image_request create;
    };

    struct get_image_memory_requirements_request
    {
        object_id device;
        object_id image;
    };

    struct get_image_subresource_layout_request
    {
        object_id device;
        object_id image;
        uint32_t aspect_mask; // VkImageAspectFlags
        uint32_t mip_level;
        uint32_t array_layer;
        uint32_t reserved;
    };

    struct get_image_subresource_layout_response
    {
        int32_t vk_result;
        uint32_t reserved;
        uint64_t offset;      // VkSubresourceLayout::offset (all VkDeviceSize, ABI-identical)
        uint64_t size;        // VkSubresourceLayout::size
        uint64_t row_pitch;   // VkSubresourceLayout::rowPitch
        uint64_t array_pitch; // VkSubresourceLayout::arrayPitch
        uint64_t depth_pitch; // VkSubresourceLayout::depthPitch
    };

    struct bind_image_memory_request
    {
        object_id device;
        object_id image;
        object_id memory;
        uint64_t offset; // VkDeviceSize
    };

    // VkMemoryBarrier2, and the masks of the buffer and image barriers.
    struct barrier_masks
    {
        uint64_t src_stage_mask;  // VkPipelineStageFlags2
        uint64_t src_access_mask; // VkAccessFlags2
        uint64_t dst_stage_mask;  // VkPipelineStageFlags2
        uint64_t dst_access_mask; // VkAccessFlags2
    };

    struct buffer_memory_barrier
    {
        barrier_masks masks;
        uint32_t src_queue_family_index;
        uint32_t dst_queue_family_index;
        object_id buffer;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize (VK_WHOLE_SIZE allowed)
    };

    struct image_memory_barrier
    {
        barrier_masks masks;
        uint32_t old_layout; // VkImageLayout
        uint32_t new_layout;
        uint32_t src_queue_family_index;
        uint32_t dst_queue_family_index;
        object_id image;
        image_subresource_range subresource;
        uint32_t reserved;
    };

    // A VkDependencyInfo. Its barriers follow it: memory_barrier_count barrier_masks, then buffer_barrier_count
    // buffer_memory_barrier, then image_barrier_count image_memory_barrier.
    struct dependency_info_header
    {
        uint32_t dependency_flags; // VkDependencyFlags
        uint32_t memory_barrier_count;
        uint32_t buffer_barrier_count;
        uint32_t image_barrier_count;
    };

    // Followed by one dependency_info_header with its barriers.
    struct cmd_pipeline_barrier_request
    {
        object_id command_buffer;
        dependency_info_header dependency;
    };

    // vkCmdSetEvent carries legacy_stage_mask; vkCmdSetEvent2 is followed by one dependency_info_header with its barriers.
    struct cmd_set_event_request
    {
        object_id command_buffer;
        object_id event;
        uint32_t legacy;
        uint32_t reserved;
        uint64_t legacy_stage_mask; // VkPipelineStageFlags
    };

    struct cmd_reset_event_request
    {
        object_id command_buffer;
        object_id event;
        uint32_t legacy;
        uint32_t reserved;
        uint64_t stage_mask; // VkPipelineStageFlags, or VkPipelineStageFlags2 unless legacy
    };

    // Followed by event_count object_id events, then a dependency_info_header with its barriers per event for
    // vkCmdWaitEvents2, or one for vkCmdWaitEvents, whose barriers all use the legacy stage masks.
    struct cmd_wait_events_request
    {
        object_id command_buffer;
        uint32_t event_count;
        uint32_t legacy;
        uint64_t legacy_src_stage_mask; // VkPipelineStageFlags
        uint64_t legacy_dst_stage_mask; // VkPipelineStageFlags
    };

    struct cmd_clear_color_image_request
    {
        object_id command_buffer;
        object_id image;
        image_subresource_range subresource;
        uint32_t image_layout; // VkImageLayout (current layout of the image)
        uint32_t reserved;
        float color_r; // RGBA float clear color (kept as named scalars to stay <cstdint>-only)
        float color_g;
        float color_b;
        float color_a;
    };

    struct cmd_clear_depth_stencil_image_request
    {
        object_id command_buffer;
        object_id image;
        image_subresource_range subresource;
        uint32_t image_layout; // VkImageLayout (current layout of the image)
        uint32_t stencil;      // VkClearDepthStencilValue::stencil
        float depth;           // VkClearDepthStencilValue::depth
        uint32_t reserved;
        uint32_t reserved2;
    };

    struct cmd_copy_image_to_buffer_request
    {
        object_id command_buffer;
        object_id image;
        object_id buffer;
        uint64_t buffer_offset;       // byte offset of this region's destination within the (sub-allocated) buffer
        uint32_t image_layout;        // VkImageLayout (current layout of the image)
        uint32_t buffer_row_length;   // 0 = tightly packed
        uint32_t buffer_image_height; // 0 = tightly packed
        int32_t image_offset_x;
        int32_t image_offset_y;
        int32_t image_offset_z;
        uint32_t width;
        uint32_t height;
        uint32_t depth;
        uint32_t mip_level;
        uint32_t base_array_layer;
        uint32_t layer_count;
        uint32_t aspect_mask; // VkImageAspectFlags
    };

    static_assert(sizeof(cmd_copy_image_to_buffer_request) == 88, "wire layout drift");

    struct cmd_copy_buffer_to_image_request
    {
        object_id command_buffer;
        object_id buffer;
        object_id image;
        uint64_t buffer_offset;       // byte offset of this region's source data within the (sub-allocated) buffer
        uint32_t image_layout;        // VkImageLayout (current dst layout, e.g. TRANSFER_DST_OPTIMAL)
        uint32_t buffer_row_length;   // 0 = tightly packed
        uint32_t buffer_image_height; // 0 = tightly packed
        int32_t image_offset_x;
        int32_t image_offset_y;
        int32_t image_offset_z;
        uint32_t width;
        uint32_t height;
        uint32_t depth;
        uint32_t mip_level;
        uint32_t base_array_layer;
        uint32_t layer_count;
        uint32_t aspect_mask; // VkImageAspectFlags
    };

    static_assert(sizeof(cmd_copy_buffer_to_image_request) == 88, "wire layout drift");

    struct cmd_resolve_image_request
    {
        object_id command_buffer;
        object_id src_image;
        object_id dst_image;
        uint32_t src_layout; // VkImageLayout
        uint32_t dst_layout; // VkImageLayout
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

    // Copies one VkImageCopy region from a source image to a destination image (vkCmdCopyImage[2]). DXVK
    // uses this for image-to-image transfers during scene rendering. One region per request (the shim loops).
    struct cmd_copy_image_request
    {
        object_id command_buffer;
        object_id src_image;
        object_id dst_image;
        uint32_t src_layout; // VkImageLayout (current src layout)
        uint32_t dst_layout; // VkImageLayout (current dst layout)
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
        uint32_t reserved;
    };

    static_assert(sizeof(cmd_copy_image_request) == 104, "wire layout drift");

    struct cmd_blit_image_request
    {
        object_id command_buffer;
        object_id src_image;
        object_id dst_image;
        uint32_t src_layout; // VkImageLayout
        uint32_t dst_layout; // VkImageLayout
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
        uint32_t filter; // VkFilter
        uint32_t reserved;
    };

    static_assert(sizeof(cmd_blit_image_request) == 120, "wire layout drift");

    // Updates a buffer region inline from data that trails this header in the wire stream (vkCmdUpdateBuffer).
    struct cmd_update_buffer_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset;
        uint32_t size;
        uint32_t reserved;
    };

    struct create_sampler_request
    {
        object_id device;
        uint32_t mag_filter;     // VkFilter
        uint32_t min_filter;     // VkFilter
        uint32_t address_mode_u; // VkSamplerAddressMode
        uint32_t address_mode_v;
        uint32_t address_mode_w;
        uint32_t mipmap_mode;       // VkSamplerMipmapMode
        uint32_t compare_enable;    // VkBool32 (depth-compare / shadow-map PCF sampler)
        uint32_t compare_op;        // VkCompareOp
        uint32_t anisotropy_enable; // VkBool32
        uint32_t border_color;      // VkBorderColor
        float mip_lod_bias;
        float max_anisotropy;
        float min_lod;
        float max_lod;
        uint32_t flags;                              // VkSamplerCreateFlags
        uint32_t unnormalized_coordinates;           // VkBool32
        uint32_t has_reduction_mode;                 // VkSamplerReductionModeCreateInfo present
        uint32_t reduction_mode;                     // VkSamplerReductionMode
        uint32_t has_custom_border_color;            // VkSamplerCustomBorderColorCreateInfoEXT present
        uint32_t custom_border_format;               // VkFormat
        std::array<uint32_t, 4> custom_border_color; // VkClearColorValue bits
    };

    struct create_surface_request
    {
        object_id instance;
        uint64_t hwnd;
    };

    struct create_surface_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id surface;
    };

    struct destroy_surface_request
    {
        object_id surface;
    };

    struct create_swapchain_request
    {
        object_id device;
        object_id surface;
        object_id old_swapchain;
        uint32_t flags;
        uint32_t format;
        uint32_t color_space;
        uint32_t width;
        uint32_t height;
        uint32_t image_array_layers;
        uint32_t min_image_count;
        uint32_t image_usage;
        uint32_t sharing_mode;
        uint32_t queue_family_index_count;
        uint32_t pre_transform;
        uint32_t composite_alpha;
        uint32_t present_mode;
        uint32_t clipped;
        // uint32_t queue_family_indices[queue_family_index_count];
    };

    struct create_swapchain_response
    {
        int32_t vk_result;
        uint32_t image_count; // number of images actually created
        object_id swapchain;
    };

    struct destroy_swapchain_request
    {
        object_id device;
        object_id swapchain;
    };

    struct get_swapchain_images_request
    {
        object_id swapchain;
        uint32_t max_count; // capacity of the object_id array following the response header
        uint32_t reserved;
    };

    // ioctl_get_swapchain_images: out header, immediately followed by `count` object_id image entries
    struct get_swapchain_images_response
    {
        int32_t vk_result;
        uint32_t count;
        // object_id images[count];
    };

    struct acquire_next_image_request
    {
        object_id swapchain;
        uint64_t timeout;
        object_id semaphore; // null_object if the caller passed VK_NULL_HANDLE
        object_id fence;     // null_object if the caller passed VK_NULL_HANDLE
    };

    struct acquire_next_image_response
    {
        int32_t vk_result;
        uint32_t image_index;
    };

    // bridge hands the pixels to the guest window via the UI backend.
    struct queue_present_request
    {
        object_id queue;
        object_id swapchain;
        uint32_t image_index;
        uint32_t wait_semaphore_count;
    };

    // Shared output for the "create a device child" commands below (one new object id).
    struct object_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id object; // null_object on failure
    };

    // Shared input for the matching "destroy a device child" commands (vkDestroyX(device, child)).
    struct device_child_request
    {
        object_id device;
        object_id object;
    };

    // ioctl_create_shader_module / ioctl_get_shader_module_create_info_identifier: header immediately
    // followed by `code_size` bytes of SPIR-V. The create command returns object_response; the identifier
    // command returns shader_module_identifier_response.
    struct create_shader_module_request
    {
        object_id device;
        uint32_t code_size; // bytes (multiple of 4)
        uint32_t flags;     // VkShaderModuleCreateFlags
        // uint8_t code[code_size];
    };

    inline constexpr uint32_t max_shader_module_identifier_size = 32;

    struct shader_module_identifier_response
    {
        int32_t vk_result;
        uint32_t identifier_size;
        std::array<uint8_t, max_shader_module_identifier_size> identifier;
    };

    struct create_pipeline_cache_request
    {
        object_id device;
        uint32_t flags;             // VkPipelineCacheCreateFlags
        uint32_t initial_data_size; // bytes immediately following this header
        // uint8_t initial_data[initial_data_size];
    };

    struct get_pipeline_cache_data_request
    {
        object_id device;
        object_id pipeline_cache;
        uint64_t max_data_size; // guest-provided capacity
        uint32_t has_data;      // non-zero when pData was supplied, even if max_data_size is zero
        uint32_t reserved;
    };

    struct get_pipeline_cache_data_response
    {
        int32_t vk_result;
        uint32_t reserved;
        uint64_t data_size; // bytes written, or total required for a count-only query
        // uint8_t data[data_size];
    };

    struct merge_pipeline_caches_request
    {
        object_id device;
        object_id destination_cache;
        uint32_t source_count;
        uint32_t reserved;
        // object_id source_caches[source_count];
    };

    struct create_image_view_request
    {
        object_id device;
        object_id image;
        uint32_t format;      // VkFormat
        uint32_t aspect_mask; // VkImageAspectFlags (COLOR for color targets, DEPTH for depth); 0 => COLOR
        uint32_t view_type;   // VkImageViewType (2D, CUBE, 2D_ARRAY, 3D, ...)
        uint32_t base_mip_level;
        uint32_t level_count; // 0 => 1
        uint32_t base_array_layer;
        uint32_t layer_count; // 0 => 1
        uint32_t swizzle_r;   // VkComponentSwizzle (DXVK uses these to emulate D3D9 formats)
        uint32_t swizzle_g;
        uint32_t swizzle_b;
        uint32_t swizzle_a;
    };

    // out = object_response (a VkBufferView)
    struct create_buffer_view_request
    {
        object_id device;
        object_id buffer;
        uint32_t format; // VkFormat
        uint32_t reserved;
        uint64_t offset; // VkDeviceSize
        uint64_t range;  // VkDeviceSize (VK_WHOLE_SIZE allowed)
        uint64_t usage;  // VkBufferUsageFlags2 the view is limited to; 0 = the buffer's usage
    };

    // One source/destination/size triple of a buffer-to-buffer copy (trailing element of cmd_copy_buffer).
    struct buffer_copy_region
    {
        uint64_t src_offset; // VkDeviceSize
        uint64_t dst_offset; // VkDeviceSize
        uint64_t size;       // VkDeviceSize
    };

    // record payload (command::cmd_copy_buffer): header immediately followed by `region_count` buffer_copy_region entries.
    struct cmd_copy_buffer_request
    {
        object_id command_buffer;
        object_id src_buffer;
        object_id dst_buffer;
        uint32_t region_count;
        uint32_t reserved;
    };

    // out = object_response (a VkQueryPool)
    struct create_query_pool_request
    {
        object_id device;
        uint32_t query_type;          // VkQueryType
        uint32_t query_count;         // number of queries in the pool
        uint32_t pipeline_statistics; // VkQueryPipelineStatisticFlags (for PIPELINE_STATISTICS pools)
        uint32_t reserved;
    };

    // ioctl_get_query_pool_results: out = get_query_pool_results_response header followed by `data_size` result bytes.
    struct get_query_pool_results_request
    {
        object_id device;
        object_id query_pool;
        uint32_t first_query;
        uint32_t query_count;
        uint32_t data_size; // bytes of result buffer the caller provided
        uint32_t stride;    // VkDeviceSize stride between results (fits 32-bit for query results)
        uint32_t flags;     // VkQueryResultFlags
        uint32_t reserved;
    };

    struct get_query_pool_results_response
    {
        int32_t vk_result;
        uint32_t data_size; // bytes actually written
        // uint8_t data[data_size];
    };

    struct cmd_reset_query_pool_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t first_query;
        uint32_t query_count;
    };

    // ioctl_reset_query_pool: host-side query reset (no command buffer); out = result_response
    struct reset_query_pool_request
    {
        object_id device;
        object_id query_pool;
        uint32_t first_query;
        uint32_t query_count;
    };

    struct cmd_begin_query_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t query;
        uint32_t flags; // VkQueryControlFlags
    };

    struct cmd_end_query_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t query;
        uint32_t reserved;
    };

    struct cmd_begin_query_indexed_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t query;
        uint32_t flags;
        uint32_t index;
        uint32_t reserved;
    };

    struct cmd_end_query_indexed_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t query;
        uint32_t index;
    };

    struct cmd_write_timestamp_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t query;
        uint32_t pipeline_stage; // VkPipelineStageFlagBits
    };

    struct transform_feedback_buffer_binding
    {
        object_id buffer;
        uint64_t offset;
        uint64_t size;
    };

    struct cmd_bind_transform_feedback_buffers_request
    {
        object_id command_buffer;
        uint32_t first_binding;
        uint32_t binding_count;
    };

    struct transform_feedback_counter_buffer
    {
        object_id buffer;
        uint64_t offset;
    };

    struct cmd_transform_feedback_request
    {
        object_id command_buffer;
        uint32_t first_counter_buffer;
        uint32_t counter_buffer_count;
        uint32_t has_counter_buffers;
        uint32_t has_counter_buffer_offsets;
    };

    struct cmd_draw_indirect_byte_count_request
    {
        object_id command_buffer;
        object_id counter_buffer;
        uint64_t counter_buffer_offset;
        uint32_t counter_offset;
        uint32_t vertex_stride;
        uint32_t instance_count;
        uint32_t first_instance;
    };

    struct cmd_write_timestamp2_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t query;
        uint32_t reserved;
        uint64_t pipeline_stage; // VkPipelineStageFlags2
    };

    struct cmd_copy_query_pool_results_request
    {
        object_id command_buffer;
        object_id query_pool;
        uint32_t first_query;
        uint32_t query_count;
        object_id destination_buffer;
        uint64_t destination_offset;
        uint64_t stride;
        uint32_t flags;
        uint32_t reserved;
    };

    struct cmd_draw_indexed_indirect_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset;
        uint32_t draw_count;
        uint32_t stride;
    };

    struct cmd_draw_indexed_indirect_count_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset;
        object_id count_buffer;
        uint64_t count_buffer_offset;
        uint32_t max_draw_count;
        uint32_t stride;
    };

    struct cmd_draw_indirect_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset;
        uint32_t draw_count;
        uint32_t stride;
    };

    struct cmd_draw_indirect_count_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset;
        object_id count_buffer;
        uint64_t count_buffer_offset;
        uint32_t max_draw_count;
        uint32_t stride;
    };

    struct cmd_next_subpass_request
    {
        object_id command_buffer;
        uint32_t contents;
        uint32_t reserved;
    };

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
        uint32_t stencil_layout; // VK_IMAGE_LAYOUT_UNDEFINED => no separate stencil layout
    };

    // A subpass takes its references from the request's reference array in this order: inputs, colors, color
    // resolves (color_count of them when has_color_resolve), the depth-stencil attachment, its resolve.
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
        uint32_t reserved;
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
        uint32_t has_memory_barrier2; // the dependency chains a VkMemoryBarrier2, whose masks replace the ones above
        uint32_t reserved;
        uint64_t src_stage_mask2;
        uint64_t dst_stage_mask2;
        uint64_t src_access_mask2;
        uint64_t dst_access_mask2;
    };

    // out = object_response
    struct create_render_pass_request
    {
        object_id device;
        uint32_t flags;
        uint32_t attachment_count;
        uint32_t subpass_count;
        uint32_t reference_count;
        uint32_t dependency_count;
        uint32_t preserve_count;
        uint32_t correlated_view_mask_count;
        uint32_t reserved;
        // render_pass_attachment attachments[attachment_count];
        // render_pass_subpass subpasses[subpass_count];
        // render_pass_reference references[reference_count];
        // render_pass_dependency dependencies[dependency_count];
        // uint32_t preserve_attachments[preserve_count]; // consumed by the subpasses in order
        // uint32_t correlated_view_masks[correlated_view_mask_count];
    };

    struct framebuffer_attachment_image
    {
        uint32_t flags;
        uint32_t usage;
        uint32_t width;
        uint32_t height;
        uint32_t layer_count;
        uint32_t view_format_count;
    };

    inline constexpr uint32_t framebuffer_create_imageless_bit = 0x1; // VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT

    // Imageless framebuffers describe their attachments instead of naming views.
    // out = object_response
    struct create_framebuffer_request
    {
        object_id device;
        object_id render_pass;
        uint32_t flags;
        uint32_t attachment_count;
        uint32_t width;
        uint32_t height;
        uint32_t layers;
        uint32_t reserved;
        // object_id views[attachment_count]; or, when imageless:
        // framebuffer_attachment_image images[attachment_count];
        // uint32_t view_formats[]; // each image's view_format_count formats, in image order
    };

    // variable-length list of descriptor-set-layout ids: this header is immediately followed by
    // `set_layout_count` object_id entries). out = object_response
    struct create_pipeline_layout_request
    {
        object_id device;
        uint32_t push_constant_stages; // VkShaderStageFlags (0 = no push constants)
        uint32_t push_constant_size;   // bytes, from offset 0
        uint32_t set_layout_count;     // number of object_id set-layout ids that follow
        uint32_t flags;                // VkPipelineLayoutCreateFlags
        // object_id set_layouts[set_layout_count]; null_object where an independent-sets layout leaves a set out
    };

    // A VkVertexInputBindingDescription flattened to plain integers.
    struct vertex_input_binding
    {
        uint32_t binding;
        uint32_t stride;
        uint32_t input_rate; // VkVertexInputRate
        uint32_t reserved;
    };

    // A VkVertexInputAttributeDescription flattened to plain integers.
    struct vertex_input_attribute
    {
        uint32_t location;
        uint32_t binding;
        uint32_t format; // VkFormat
        uint32_t offset;
    };

    // A VkVertexInputBindingDivisorDescription flattened to plain integers.
    struct vertex_input_divisor
    {
        uint32_t binding;
        uint32_t divisor;
    };

    // A VkSpecializationMapEntry flattened (size is size_t in Vulkan; the wire keeps it 32-bit because the
    // guest is 32-bit and DXVK's spec constants are all 4 bytes). DXVK bakes d3d9 render state -- notably
    // SpecAlphaCompareOp (a VkCompareOp) -- into shaders via specialization constants; dropping them defaults
    // every constant to 0, which makes the alpha-test compare op VK_COMPARE_OP_NEVER and discards every
    // fragment (black output despite correct geometry).
    struct specialization_map_entry
    {
        uint32_t constant_id;
        uint32_t offset;
        uint32_t size;
    };

    // color attachment). The vertex input state is variable-length: the input buffer is this header,
    // followed by binding_count vertex_input_binding entries, attribute_count vertex_input_attribute entries,
    // and divisor_count vertex_input_divisor entries. Zero counts mean the corresponding state is absent.
    // out = object_response
    inline constexpr uint32_t max_color_attachments = 8;

    // Per-color-attachment blend state baked into a graphics pipeline. DXVK supplies this statically for
    // D3D9 alpha blending; without forwarding it the host defaults to blend-disabled and transparent
    // geometry (shadows, decals, particles) renders fully opaque.
    struct pipeline_blend_attachment
    {
        uint32_t blend_enable;           // VkBool32
        uint32_t src_color_blend_factor; // VkBlendFactor
        uint32_t dst_color_blend_factor; // VkBlendFactor
        uint32_t color_blend_op;         // VkBlendOp
        uint32_t src_alpha_blend_factor; // VkBlendFactor
        uint32_t dst_alpha_blend_factor; // VkBlendFactor
        uint32_t alpha_blend_op;         // VkBlendOp
        uint32_t color_write_mask;       // VkColorComponentFlags
    };

    struct get_calibrated_timestamps_request
    {
        object_id device;
        uint32_t timestamp_count;
        uint32_t reserved;
        // uint32_t time_domains[timestamp_count];
    };

    struct get_calibrated_timestamps_response
    {
        int32_t vk_result;
        uint32_t reserved;
        uint64_t max_deviation;
        // uint64_t timestamps[timestamp_count];
    };

    struct shader_stage_source
    {
        object_id module;
        uint32_t identifier_size;
        uint32_t reserved;
        std::array<uint8_t, max_shader_module_identifier_size> identifier{};
    };

    struct pipeline_stencil_op_state
    {
        uint32_t fail_op;       // VkStencilOp
        uint32_t pass_op;       // VkStencilOp
        uint32_t depth_fail_op; // VkStencilOp
        uint32_t compare_op;    // VkCompareOp
        uint32_t compare_mask;
        uint32_t write_mask;
        uint32_t reference;
    };

    // VkPipelineDepthStencilStateCreateInfo; `present` is 0 when the guest passed none.
    struct pipeline_depth_stencil_state
    {
        uint32_t present;
        uint32_t flags; // VkPipelineDepthStencilStateCreateFlags
        uint32_t depth_test_enable;
        uint32_t depth_write_enable;
        uint32_t depth_compare_op; // VkCompareOp
        uint32_t depth_bounds_test_enable;
        uint32_t stencil_test_enable;
        pipeline_stencil_op_state front;
        pipeline_stencil_op_state back;
        float min_depth_bounds;
        float max_depth_bounds;
    };

    // One shader stage of a graphics pipeline (trailing element of create_graphics_pipeline).
    struct pipeline_shader_stage
    {
        uint32_t stage; // VkShaderStageFlagBits
        uint32_t spec_entry_count;
        uint32_t spec_data_size;
        uint32_t reserved;
        shader_stage_source source;
    };

    // VkPipelineTessellationStateCreateInfo with its optional VkPipelineTessellationDomainOriginStateCreateInfo.
    struct pipeline_tessellation_state
    {
        uint32_t present;
        uint32_t flags; // VkPipelineTessellationStateCreateFlags
        uint32_t patch_control_points;
        uint32_t domain_origin_present;
        uint32_t domain_origin; // VkTessellationDomainOrigin
        uint32_t reserved;
    };

    struct create_graphics_pipeline_request
    {
        object_id device;
        object_id pipeline_cache; // null_object => VK_NULL_HANDLE
        object_id render_pass;    // 0 => dynamic rendering: use the attachment formats below, and viewport/scissor are dynamic
        object_id pipeline_layout;
        uint32_t stage_count; // number of pipeline_shader_stage entries that follow the dynamic states
        uint32_t depth_clip_negative_one_to_one;
        pipeline_tessellation_state tessellation;
        uint32_t library_parts; // VkGraphicsPipelineLibraryFlagsEXT this call defines; all of them for a complete pipeline
        uint32_t width;
        uint32_t height;
        pipeline_depth_stencil_state depth_stencil;
        // Dynamic-rendering attachment formats (used when render_pass == 0). DXVK 2.x builds pipelines with
        // VK_KHR_dynamic_rendering (renderPass = VK_NULL_HANDLE + VkPipelineRenderingCreateInfo) instead of a
        // render-pass object, so the host rebuilds that info from these formats.
        uint32_t color_attachment_count;                             // number of valid entries in color_formats
        uint32_t depth_format;                                       // VkFormat for depth (VK_FORMAT_UNDEFINED => none)
        uint32_t stencil_format;                                     // VkFormat for stencil (VK_FORMAT_UNDEFINED => none)
        std::array<uint32_t, max_color_attachments> color_formats{}; // VkFormat per color attachment
        uint32_t binding_count;                                      // number of vertex_input_binding entries that follow
        uint32_t attribute_count;                                    // number of vertex_input_attribute entries that follow the bindings
        uint32_t rasterization_samples;                              // VkSampleCountFlagBits the pipeline rasterizes at (1 = no MSAA)
        uint32_t dynamic_state_count;                                // number of uint32 VkDynamicState values that follow the attributes
        uint32_t primitive_topology;
        uint32_t primitive_restart_enable;
        uint32_t rasterization_stream;
        uint32_t rasterization_stream_flags;
        // Per-color-attachment blend state (DXVK bakes D3D9 alpha blending statically). blend_attachment_count
        // entries are valid; the rest are zero. When blend_attachment_count == 0 the host disables blending.
        uint32_t blend_attachment_count;
        uint32_t divisor_count; // number of vertex_input_divisor entries trailing the attributes
        uint32_t subpass;
        uint32_t reserved_subpass;
        std::array<pipeline_blend_attachment, max_color_attachments> blend_attachments{};
        uint64_t flags;         // VkPipelineCreateFlags2
        uint32_t library_count; // number of object_id pipeline libraries that trail the specialization data
        uint32_t reserved_library_count;
        // vertex_input_binding bindings[binding_count];
        // vertex_input_attribute attributes[attribute_count];
        // vertex_input_divisor divisors[divisor_count];
        // uint32_t dynamic_states[dynamic_state_count]; // VkDynamicState values DXVK declared on the pipeline
        // pipeline_shader_stage stages[stage_count];
        // per stage, in order: specialization_map_entry spec_entries[spec_entry_count]; uint8_t spec_data[spec_data_size];
        // object_id libraries[library_count];
    };

    struct create_compute_pipeline_request
    {
        object_id device;
        object_id pipeline_cache; // null_object => VK_NULL_HANDLE
        object_id pipeline_layout;
        shader_stage_source shader;
        uint64_t flags; // VkPipelineCreateFlags2
    };

    struct create_compute_pipeline_response
    {
        int32_t vk_result;
        uint32_t reserved;
        object_id pipeline;
    };

    // plus a depth clear used only when the render pass has a depth attachment).
    struct cmd_begin_render_pass_request
    {
        object_id command_buffer;
        object_id render_pass;
        object_id framebuffer;
        int32_t x;
        int32_t y;
        uint32_t width;
        uint32_t height;
        uint32_t contents;
        uint32_t clear_value_count;
        uint32_t attachment_count; // views of an imageless framebuffer
        uint32_t reserved;
        // VkClearValue clear_values[clear_value_count]; (16 bytes each)
        // object_id attachments[attachment_count];
    };

    struct cmd_bind_pipeline_request
    {
        object_id command_buffer;
        object_id pipeline;
        uint32_t bind_point; // VkPipelineBindPoint (0 = graphics, 1 = compute)
        uint32_t reserved;
    };

    struct get_render_area_granularity_request
    {
        object_id device;
        object_id render_pass;
    };

    struct get_render_area_granularity_response
    {
        int32_t vk_result;
        uint32_t width;
        uint32_t height;
        uint32_t reserved;
    };

    struct cmd_dispatch_base_request
    {
        object_id command_buffer;
        uint32_t base_group_x;
        uint32_t base_group_y;
        uint32_t base_group_z;
        uint32_t group_count_x;
        uint32_t group_count_y;
        uint32_t group_count_z;
    };

    struct cmd_dispatch_request
    {
        object_id command_buffer;
        uint32_t group_count_x;
        uint32_t group_count_y;
        uint32_t group_count_z;
        uint32_t reserved;
    };

    struct cmd_dispatch_indirect_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset; // VkDeviceSize
    };

    struct cmd_draw_request
    {
        object_id command_buffer;
        uint32_t vertex_count;
        uint32_t instance_count;
        uint32_t first_vertex;
        uint32_t first_instance;
    };

    // One bound vertex buffer (trailing-array element of cmd_bind_vertex_buffers_request).
    struct vertex_buffer_binding
    {
        object_id buffer;
        uint64_t offset; // VkDeviceSize
    };

    // immediately followed by `binding_count` vertex_buffer_binding entries.
    struct cmd_bind_vertex_buffers_request
    {
        object_id command_buffer;
        uint32_t first_binding;
        uint32_t binding_count;
        // vertex_buffer_binding bindings[binding_count];
    };

    // One bound vertex buffer for vkCmdBindVertexBuffers2 (carries the dynamic size + stride DXVK sets via
    // extendedDynamicState). size/stride VK_WHOLE_SIZE/0 mean "use the whole buffer / pipeline stride".
    struct vertex_buffer_binding2
    {
        object_id buffer;
        uint64_t offset; // VkDeviceSize
        uint64_t size;   // VkDeviceSize (VK_WHOLE_SIZE if not provided)
        uint64_t stride; // VkDeviceSize
    };

    // immediately followed by `binding_count` vertex_buffer_binding2 entries.
    struct cmd_bind_vertex_buffers2_request
    {
        object_id command_buffer;
        uint32_t first_binding;
        uint32_t binding_count;
        uint32_t has_sizes;   // 1 if the size field is meaningful
        uint32_t has_strides; // 1 if the stride field is meaningful
    };

    // One VkRenderingAttachmentInfo (dynamic rendering). image_view 0 = unused (e.g. absent depth/stencil).
    struct rendering_attachment
    {
        object_id image_view;         // VkImageView
        object_id resolve_image_view; // 0 = no resolve
        uint32_t image_layout;        // VkImageLayout
        uint32_t resolve_image_layout;
        uint32_t resolve_mode; // VkResolveModeFlagBits
        uint32_t load_op;      // VkAttachmentLoadOp
        uint32_t store_op;     // VkAttachmentStoreOp
        uint32_t reserved;
        std::array<uint32_t, 4> clear_value{}; // VkClearValue (16 bytes; color float/int/uint, or {depth(float bits), stencil})
    };

    // record payload (command::cmd_begin_rendering): header followed by `color_attachment_count` color
    // rendering_attachment entries, then (if has_depth) one depth entry, then (if has_stencil) one stencil entry.
    struct cmd_begin_rendering_request
    {
        object_id command_buffer;
        int32_t render_area_x;
        int32_t render_area_y;
        uint32_t render_area_width;
        uint32_t render_area_height;
        uint32_t layer_count;
        uint32_t view_mask;
        uint32_t color_attachment_count;
        uint32_t has_depth;
        uint32_t has_stencil;
        uint32_t flags; // VkRenderingFlags
        // rendering_attachment color[color_attachment_count]; [depth]; [stencil];
    };

    struct cmd_end_rendering_request
    {
        object_id command_buffer;
    };

    // record payload (command::cmd_execute_commands): header followed by `count` object_id secondary
    // command-buffer ids to execute from this (primary) command buffer.
    struct cmd_execute_commands_request
    {
        object_id command_buffer;
        uint32_t count;
        uint32_t reserved;
    };

    // record payload (command::cmd_clear_attachments): header followed by `attachment_count` raw
    // VkClearAttachment structs, then `rect_count` raw VkClearRect structs (both forwarded verbatim;
    // no object ids are involved, so the host reinterprets the trailing bytes directly).
    struct cmd_clear_attachments_request
    {
        object_id command_buffer;
        uint32_t attachment_count;
        uint32_t rect_count;
    };

    // One VkViewport. Trails cmd_set_viewport_request `count` times.
    struct viewport_entry
    {
        float x;
        float y;
        float width;
        float height;
        float min_depth;
        float max_depth;
    };

    // cmd_set_viewport: with_count!=0 selects vkCmdSetViewportWithCount (first ignored), else vkCmdSetViewport.
    struct cmd_set_viewport_request
    {
        object_id command_buffer;
        uint32_t first;
        uint32_t count;
        uint32_t with_count;
        uint32_t reserved;
    };

    // One VkRect2D. Trails cmd_set_scissor_request `count` times.
    struct scissor_entry
    {
        int32_t offset_x;
        int32_t offset_y;
        uint32_t width;
        uint32_t height;
    };

    // cmd_set_scissor: with_count!=0 selects vkCmdSetScissorWithCount (first ignored), else vkCmdSetScissor.
    struct cmd_set_scissor_request
    {
        object_id command_buffer;
        uint32_t first;
        uint32_t count;
        uint32_t with_count;
        uint32_t reserved;
    };

    struct cmd_set_depth_bias_request
    {
        object_id command_buffer;
        float constant_factor;
        float clamp;
        float slope_factor;
        uint32_t reserved;
    };

    struct cmd_set_blend_constants_request
    {
        object_id command_buffer;
        std::array<float, 4> constants{};
    };

    struct cmd_set_depth_bounds_request
    {
        object_id command_buffer;
        float min_depth_bounds;
        float max_depth_bounds;
    };

    struct cmd_set_line_width_request
    {
        object_id command_buffer;
        float line_width;
        uint32_t reserved;
    };

    // cmd_set_stencil: `which` is a stencil_dynamic_state value (compare mask / write mask / reference).
    struct cmd_set_stencil_request
    {
        object_id command_buffer;
        uint32_t which;
        uint32_t face_mask;
        uint32_t value;
        uint32_t reserved;
    };

    struct cmd_set_stencil_op_request
    {
        object_id command_buffer;
        uint32_t face_mask;
        uint32_t fail_op;
        uint32_t pass_op;
        uint32_t depth_fail_op;
        uint32_t compare_op;
        uint32_t reserved;
    };

    // cmd_set_dynamic_u32: `state` is a dynamic_state_u32 value; `value` is the VkBool32/enum to set.
    struct cmd_set_dynamic_u32_request
    {
        object_id command_buffer;
        uint32_t state;
        uint32_t value;
    };

    // cmd_set_sample_mask: `mask` holds ceil(samples / 32) words, which is at most two for 64 samples.
    struct cmd_set_sample_mask_request
    {
        object_id command_buffer;
        uint32_t samples;
        std::array<uint32_t, 2> mask{};
        uint32_t reserved;
    };

    struct cmd_bind_index_buffer_request
    {
        object_id command_buffer;
        object_id buffer;
        uint64_t offset;     // VkDeviceSize
        uint64_t size;       // VkDeviceSize
        uint32_t index_type; // VkIndexType
    };

    struct cmd_draw_indexed_request
    {
        object_id command_buffer;
        uint32_t index_count;
        uint32_t instance_count;
        uint32_t first_index;
        int32_t vertex_offset; // signed, per vkCmdDrawIndexed
        uint32_t first_instance;
        uint32_t reserved;
    };

    struct cmd_end_render_pass_request
    {
        object_id command_buffer;
    };

    // record payload (command::cmd_push_constants) for ioctl_record_commands: in header immediately followed by `size` bytes of data;
    struct cmd_push_constants_request
    {
        object_id command_buffer;
        object_id pipeline_layout;
        uint32_t stage_flags; // VkShaderStageFlags
        uint32_t offset;
        uint32_t size;
        uint32_t reserved;
        // uint8_t values[size];
    };

    // One binding of a descriptor set layout (trailing-array element of create_descriptor_set_layout).
    struct descriptor_set_layout_binding
    {
        uint32_t binding;
        uint32_t descriptor_type;  // VkDescriptorType
        uint32_t descriptor_count; // array size (1 for a scalar binding)
        uint32_t stage_flags;      // VkShaderStageFlags
        uint32_t binding_flags;    // VkDescriptorBindingFlags
    };

    // VkMutableDescriptorTypeCreateInfoEXT trails the request's own array: one type count per list, then all lists'
    // VkDescriptorTypes back to back.
    struct mutable_descriptor_type_lists
    {
        uint32_t list_count;
        uint32_t type_count;
        // uint32_t type_counts[list_count];
        // uint32_t types[type_count];
    };

    // ioctl_create_descriptor_set_layout: in header immediately followed by `binding_count`
    // descriptor_set_layout_binding entries and the mutable type lists; out = object_response
    struct create_descriptor_set_layout_request
    {
        object_id device;
        uint32_t binding_count;
        uint32_t flags; // VkDescriptorSetLayoutCreateFlags
        mutable_descriptor_type_lists mutable_types;
        // descriptor_set_layout_binding bindings[binding_count];
    };

    struct get_descriptor_set_layout_support_request
    {
        object_id device;
        uint32_t binding_count;
        uint32_t flags; // VkDescriptorSetLayoutCreateFlags
        mutable_descriptor_type_lists mutable_types;
        // descriptor_set_layout_binding bindings[binding_count];
    };

    struct descriptor_set_layout_support_response
    {
        int32_t vk_result;
        uint32_t supported; // VkBool32
        uint32_t max_variable_descriptor_count;
    };

    // One pool size (trailing-array element of create_descriptor_pool).
    struct descriptor_pool_size
    {
        uint32_t descriptor_type; // VkDescriptorType
        uint32_t descriptor_count;
    };

    // ioctl_create_descriptor_pool: in header immediately followed by `pool_size_count`
    // descriptor_pool_size entries and the mutable type lists; out = object_response
    struct create_descriptor_pool_request
    {
        object_id device;
        uint32_t max_sets;
        uint32_t pool_size_count;
        uint32_t flags; // VkDescriptorPoolCreateFlags
        uint32_t max_inline_uniform_block_bindings;
        mutable_descriptor_type_lists mutable_types;
        // descriptor_pool_size pool_sizes[pool_size_count];
    };

    // ioctl_reset_descriptor_pool: out = result_response
    struct reset_descriptor_pool_request
    {
        object_id device;
        object_id descriptor_pool;
        uint32_t flags; // VkDescriptorPoolResetFlags (reserved, must be 0)
        uint32_t reserved;
    };

    // ioctl_allocate_descriptor_sets: in header immediately followed by `set_count` object_id set-layout
    // ids and `variable_descriptor_count_count` uint32_t descriptor counts; out =
    // allocate_descriptor_sets_response header followed by `count` object_id set ids
    struct allocate_descriptor_sets_request
    {
        object_id device;
        object_id descriptor_pool;
        uint32_t set_count;
        uint32_t variable_descriptor_count_count;
        // object_id set_layouts[set_count];
        // uint32_t variable_descriptor_counts[variable_descriptor_count_count];
    };

    struct allocate_descriptor_sets_response
    {
        int32_t vk_result;
        uint32_t count;
        // object_id sets[count];
    };

    struct free_descriptor_sets_request
    {
        object_id device;
        object_id descriptor_pool;
        uint32_t set_count;
        uint32_t reserved;
    };

    // One descriptor write (trailing-array element of update_descriptor_sets). Models a single buffer or
    // image descriptor per write. Inline-uniform-block writes instead reference bytes trailing the write array.
    struct descriptor_write
    {
        object_id dst_set;
        uint32_t dst_binding;
        uint32_t dst_array_element;
        uint32_t descriptor_type; // VkDescriptorType
        uint32_t inline_uniform_data_offset;
        object_id buffer_or_view;
        uint64_t offset;       // buffer offset
        uint64_t range;        // buffer range (VK_WHOLE_SIZE allowed)
        object_id sampler;     // image types: the sampler (else null_object)
        object_id image_view;  // image types: the sampled image view (else null_object)
        uint32_t image_layout; // image types: VkImageLayout
        uint32_t inline_uniform_data_size;
    };

    // What follows a descriptor_batch_record in a coalesced descriptor batch.
    enum class descriptor_batch_record_kind : uint32_t
    {
        update = 1,   // an update_descriptor_sets_request blob (header, writes, copies, inline-uniform data)
        allocate = 2, // an allocate_descriptor_sets_deferred record with its set layouts and set ids
    };

    // Leads every record of a coalesced descriptor batch.
    struct descriptor_batch_record
    {
        uint32_t kind; // descriptor_batch_record_kind
        uint32_t reserved;
    };

    static_assert(sizeof(descriptor_batch_record) == 8);

    // Ids a guest picks itself for objects the host creates later. The host's own ids count up from 1 and never reach
    // this bit.
    inline constexpr object_id guest_chosen_object_id = object_id{1} << 63;

    // A vkAllocateDescriptorSets the shim answered itself: the pool cannot free single sets and had room by its maxSets,
    // so the call succeeded with ids the shim chose (guest_chosen_object_id set). The host allocates the sets when it
    // applies the batch, before any later command can use them, and keeps them under those ids. Followed by
    // `set_count` object_id set layouts, then `set_count` object_id set ids.
    struct allocate_descriptor_sets_deferred
    {
        object_id device;
        object_id descriptor_pool;
        uint32_t set_count;
        uint32_t thread_id; // the guest thread that allocated
        // object_id set_layouts[set_count];
        // object_id sets[set_count];
    };

    // Leads an allocate_descriptor_sets_with_updates request: the size of the update records that follow it.
    struct descriptor_updates_prefix
    {
        uint32_t updates_bytes;
        uint32_t reserved;
    };

    static_assert(sizeof(descriptor_updates_prefix) == 8);

    // The command ring (create_command_ring): host memory the bridge maps into the guest, a header page and then data_size
    // bytes of records. It carries the calls whose answer nobody waits for (update_descriptor_sets_batch, record_commands,
    // reset_query_pool, reset_command_pool, reset_descriptor_pool, destroy_image_view, destroy_buffer_view), each with the
    // input its IOCTL would take. The guest writes records and moves head; the host runs them in order without the kernel
    // lock and moves tail, and every other call on the handle runs the ring to head before itself. head and tail are byte
    // counters that wrap at 2^32; data_size is a power of two.
    struct command_ring_header
    {
        uint32_t head; // written by the guest (release) once the records before it are complete
        std::array<uint32_t, 15> reserved0;
        uint32_t tail; // written by the host (release) once the records before it have run
        std::array<uint32_t, 15> reserved1;
        // The first failure the app is told of at its next vkQueueSubmit/vkQueueSubmit2: of a record whose call returns a
        // result (record_commands, reset_command_pool, reset_descriptor_pool), or of the ring itself; 0 until then. The
        // shim sets it back to 0 when it reports it, and the host sets it only while it is 0.
        int32_t first_error;
        uint32_t failed_records; // how many records failed, of any kind
        std::array<uint32_t, 14> reserved2;
    };

    static_assert(sizeof(command_ring_header) == 192);

    inline constexpr uint32_t command_ring_data_offset = 0x1000; // records start one page after the header
    inline constexpr uint32_t command_ring_alignment = 16;       // every record starts on this boundary
    inline constexpr uint32_t command_ring_wrap = 0;             // a record with this command fills the end of the data

    // Leads every record; `size` payload bytes follow, and the record takes command_ring_record_bytes(size).
    struct command_ring_record
    {
        uint32_t size;
        uint32_t command;   // the command its IOCTL would carry, or command_ring_wrap
        uint32_t thread_id; // the guest thread that wrote it
        uint32_t sequence;  // the ring's records counted from 1
    };

    static_assert(sizeof(command_ring_record) == command_ring_alignment);

    constexpr uint32_t command_ring_record_bytes(const uint32_t payload_size)
    {
        return (static_cast<uint32_t>(sizeof(command_ring_record)) + payload_size + command_ring_alignment - 1) &
               ~(command_ring_alignment - 1);
    }

    struct create_command_ring_response
    {
        int32_t vk_result;
        uint32_t data_size;     // record bytes after the header page
        uint64_t guest_address; // the header page
    };

    // ioctl_update_descriptor_sets: header, descriptor_write[write_count], descriptor_copy[copy_count], then inline data.
    struct update_descriptor_sets_request
    {
        object_id device;
        uint32_t write_count;
        uint32_t copy_count;
        uint32_t inline_uniform_data_size;
    };

    struct descriptor_copy
    {
        object_id src_set;
        uint32_t src_binding;
        uint32_t src_array_element;
        object_id dst_set;
        uint32_t dst_binding;
        uint32_t dst_array_element;
        uint32_t descriptor_count;
        uint32_t reserved;
    };

    // vkCmdPushDescriptorSetKHR, recorded into the command buffer: followed by descriptor_write[write_count] (their dst_set
    // is ignored) and then inline_uniform_data_size bytes of inline-uniform data.
    struct cmd_push_descriptor_set_request
    {
        object_id command_buffer;
        object_id pipeline_layout;
        uint32_t bind_point;
        uint32_t set;
        uint32_t write_count;
        uint32_t inline_uniform_data_size;
    };

    // immediately followed by `set_count` object_id descriptor-set ids. Bind point is graphics.
    struct cmd_bind_descriptor_sets_request
    {
        object_id command_buffer;
        object_id pipeline_layout;
        uint32_t first_set;
        uint32_t set_count;
        uint32_t bind_point;           // VkPipelineBindPoint (0 = graphics, 1 = compute)
        uint32_t dynamic_offset_count; // dynamic offsets for UNIFORM/STORAGE_BUFFER_DYNAMIC descriptors
        // object_id sets[set_count];
        // uint32_t dynamic_offsets[dynamic_offset_count];
    };

    // ioctl_get_surface_capabilities: in; out = raw VkSurfaceCapabilitiesKHR bytes from the host WSI.
    struct get_surface_capabilities_request
    {
        object_id physical_device;
        object_id surface;
    };

    struct get_surface_capabilities_response
    {
        int32_t vk_result;
        uint32_t reserved;
        // raw VkSurfaceCapabilitiesKHR bytes follow
    };

    struct get_surface_support_request
    {
        object_id physical_device;
        object_id surface;
        uint32_t queue_family_index;
        uint32_t reserved;
    };

    struct get_surface_support_response
    {
        int32_t vk_result;
        uint32_t supported;
    };

    struct surface_format
    {
        uint32_t format;
        uint32_t color_space;
    };

    struct get_surface_formats_request
    {
        object_id physical_device;
        object_id surface;
        uint32_t max_count;
        uint32_t reserved;
    };

    struct get_surface_formats_response
    {
        int32_t vk_result;
        uint32_t count;
        // surface_format formats[count];
    };

    struct get_surface_present_modes_request
    {
        object_id physical_device;
        object_id surface;
        uint32_t max_count;
        uint32_t reserved;
    };

    struct get_surface_present_modes_response
    {
        int32_t vk_result;
        uint32_t count;
        // uint32_t modes[count];
    };

    // whole command buffer's recording (begin -> cmds -> end) crosses the bridge in a single IOCTL
    // instead of one per command. The buffer is a sequence of records, each a `command_record_header`
    // immediately followed by `size` payload bytes, where the payload is exactly that command's normal
    // request struct (e.g. cmd_draw_request); cmd_push_constants additionally trails its value bytes.
    // `command` is the `command` enum value being recorded. (first non-success
    // VkResult encountered while replaying, or VK_SUCCESS).
    struct command_record_header
    {
        uint32_t command;
        uint32_t size; // payload bytes following this header
    };

    // Portability guard: the guest shim and the emulator host may be built for different bitness (a
    // 32-bit/WOW64 guest talking to a 64-bit host, or vice versa), so every wire struct must have the
    // same layout regardless of pointer size. These structs use only fixed-width integers/floats and
    // `object_id` (a uint64), never `size_t`/pointers, so MSVC lays them out identically on x86 and x64
    // (8-byte types stay 8-aligned on both). The asserts below pin a representative spread of sizes; if
    // anyone introduces a pointer-sized member, the struct's size would differ between architectures and
    // at least one of these would fail to compile.
    static_assert(sizeof(object_id) == 8 && alignof(object_id) == 8, "object_id must be a portable 64-bit value");
    static_assert(sizeof(command_record_header) == 8, "wire layout drift");
    static_assert(sizeof(version_response) == 8, "wire layout drift");
    static_assert(sizeof(allocate_memory_request) == 32, "wire layout drift");
    static_assert(sizeof(bind_buffer_memory_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_draw_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_bind_pipeline_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_dispatch_request) == 24, "wire layout drift");
    static_assert(sizeof(get_render_area_granularity_request) == 16, "wire layout drift");
    static_assert(sizeof(get_render_area_granularity_response) == 16, "wire layout drift");
    static_assert(sizeof(cmd_dispatch_base_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_dispatch_indirect_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_clear_depth_stencil_image_request) == 56, "wire layout drift");
    static_assert(sizeof(get_image_subresource_layout_request) == 32, "wire layout drift");
    static_assert(sizeof(get_image_subresource_layout_response) == 48, "wire layout drift");
    static_assert(sizeof(queue_present_request) == 24, "wire layout drift");
    static_assert(sizeof(create_surface_request) == 16, "wire layout drift");
    static_assert(sizeof(create_swapchain_request) == 80, "wire layout drift");
    static_assert(sizeof(barrier_masks) == 32, "wire layout drift");
    static_assert(sizeof(buffer_memory_barrier) == 64, "wire layout drift");
    static_assert(sizeof(image_memory_barrier) == 80, "wire layout drift");
    static_assert(sizeof(dependency_info_header) == 16, "wire layout drift");
    static_assert(sizeof(cmd_pipeline_barrier_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_set_event_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_reset_event_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_wait_events_request) == 32, "wire layout drift");
    static_assert(sizeof(acquire_next_image_request) == 32, "wire layout drift");
    static_assert(sizeof(get_surface_support_request) == 24, "wire layout drift");
    static_assert(sizeof(surface_format) == 8, "wire layout drift");
    static_assert(sizeof(create_buffer_view_request) == 48, "wire layout drift");
    static_assert(sizeof(create_shader_module_request) == 16, "wire layout drift");
    static_assert(sizeof(vertex_input_divisor) == 8, "wire layout drift");
    static_assert(sizeof(shader_module_identifier_response) == 40, "wire layout drift");
    static_assert(sizeof(shader_stage_source) == 48, "wire layout drift");
    static_assert(sizeof(create_pipeline_cache_request) == 16, "wire layout drift");
    static_assert(sizeof(get_pipeline_cache_data_request) == 32, "wire layout drift");
    static_assert(sizeof(get_pipeline_cache_data_response) == 16, "wire layout drift");
    static_assert(sizeof(merge_pipeline_caches_request) == 24, "wire layout drift");
    static_assert(sizeof(create_compute_pipeline_request) == 80, "wire layout drift");
    static_assert(sizeof(pipeline_shader_stage) == 64, "wire layout drift");
    static_assert(sizeof(pipeline_tessellation_state) == 24, "wire layout drift");
    static_assert(sizeof(create_graphics_pipeline_request) == 536, "wire layout drift");
    static_assert(sizeof(buffer_copy_region) == 24, "wire layout drift");
    static_assert(sizeof(cmd_copy_buffer_request) == 32, "wire layout drift");
    static_assert(sizeof(create_query_pool_request) == 24, "wire layout drift");
    static_assert(sizeof(get_query_pool_results_request) == 40, "wire layout drift");
    static_assert(sizeof(get_query_pool_results_response) == 8, "wire layout drift");
    static_assert(sizeof(cmd_reset_query_pool_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_begin_query_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_end_query_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_begin_query_indexed_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_end_query_indexed_request) == 24, "wire layout drift");
    static_assert(sizeof(transform_feedback_buffer_binding) == 24, "wire layout drift");
    static_assert(sizeof(cmd_bind_transform_feedback_buffers_request) == 16, "wire layout drift");
    static_assert(sizeof(transform_feedback_counter_buffer) == 16, "wire layout drift");
    static_assert(sizeof(cmd_transform_feedback_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_draw_indirect_byte_count_request) == 40, "wire layout drift");
    static_assert(sizeof(cmd_write_timestamp2_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_write_timestamp_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_copy_query_pool_results_request) == 56, "wire layout drift");
    static_assert(sizeof(create_descriptor_pool_request) == 32, "wire layout drift");
    static_assert(sizeof(allocate_descriptor_sets_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_draw_indexed_indirect_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_draw_indexed_indirect_count_request) == 48, "wire layout drift");
    static_assert(sizeof(cmd_draw_indirect_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_draw_indirect_count_request) == 48, "wire layout drift");
    static_assert(sizeof(cmd_next_subpass_request) == 16, "wire layout drift");
    static_assert(sizeof(render_pass_attachment) == 48, "wire layout drift");
    static_assert(sizeof(render_pass_reference) == 16, "wire layout drift");
    static_assert(sizeof(render_pass_subpass) == 48, "wire layout drift");
    static_assert(sizeof(render_pass_dependency) == 72, "wire layout drift");
    static_assert(sizeof(create_render_pass_request) == 40, "wire layout drift");
    static_assert(sizeof(framebuffer_attachment_image) == 24, "wire layout drift");
    static_assert(sizeof(create_framebuffer_request) == 40, "wire layout drift");
    static_assert(sizeof(cmd_begin_render_pass_request) == 56, "wire layout drift");
    static_assert(sizeof(free_descriptor_sets_request) == 24, "wire layout drift");
    static_assert(sizeof(reset_query_pool_request) == 24, "wire layout drift");
    static_assert(sizeof(vertex_buffer_binding) == 16, "wire layout drift");
    static_assert(sizeof(vertex_buffer_binding2) == 32, "wire layout drift");
    static_assert(sizeof(cmd_bind_vertex_buffers2_request) == 24, "wire layout drift");
    static_assert(sizeof(rendering_attachment) == 56, "wire layout drift");
    static_assert(sizeof(cmd_begin_rendering_request) == 48, "wire layout drift");
    static_assert(sizeof(cmd_end_rendering_request) == 8, "wire layout drift");
    static_assert(sizeof(allocate_command_buffer_request) == 24, "wire layout drift");
    static_assert(sizeof(begin_command_buffer_request) == 40, "wire layout drift");
    static_assert(sizeof(cmd_execute_commands_request) == 16, "wire layout drift");
    static_assert(sizeof(cmd_clear_attachments_request) == 16, "wire layout drift");
    static_assert(sizeof(viewport_entry) == 24, "wire layout drift");
    static_assert(sizeof(cmd_set_viewport_request) == 24, "wire layout drift");
    static_assert(sizeof(scissor_entry) == 16, "wire layout drift");
    static_assert(sizeof(cmd_set_scissor_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_set_depth_bias_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_set_blend_constants_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_set_depth_bounds_request) == 16, "wire layout drift");
    static_assert(sizeof(cmd_set_line_width_request) == 16, "wire layout drift");
    static_assert(sizeof(cmd_set_stencil_request) == 24, "wire layout drift");
    static_assert(sizeof(cmd_set_stencil_op_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_set_dynamic_u32_request) == 16, "wire layout drift");
    static_assert(sizeof(cmd_set_sample_mask_request) == 24, "wire layout drift");
    static_assert(sizeof(descriptor_set_layout_binding) == 20, "wire layout drift");
    static_assert(sizeof(create_descriptor_set_layout_request) == 24, "wire layout drift");
    static_assert(sizeof(get_descriptor_set_layout_support_request) == 24, "wire layout drift");
    static_assert(sizeof(descriptor_set_layout_support_response) == 12, "wire layout drift");
    static_assert(sizeof(cmd_bind_descriptor_sets_request) == 32, "wire layout drift");
    static_assert(sizeof(cmd_push_descriptor_set_request) == 32, "wire layout drift");
    static_assert(sizeof(create_sampler_request) == 104, "wire layout drift");
    static_assert(sizeof(enumerate_device_extension_properties_request) == 16, "wire layout drift");
    static_assert(sizeof(queue_family_properties) == 28, "wire layout drift");
    static_assert(sizeof(enumerate_device_extension_properties_response) == 8, "wire layout drift");
    static_assert(sizeof(feature_chain_record) == 8, "wire layout drift");
    static_assert(sizeof(get_physical_device_features2_request) == 16, "wire layout drift");
    static_assert(sizeof(get_physical_device_features2_response) == 8, "wire layout drift");
    static_assert(sizeof(get_physical_device_properties2_request) == 16, "wire layout drift");
    static_assert(sizeof(get_physical_device_properties2_response) == 8, "wire layout drift");
    static_assert(sizeof(create_device_request) == 32, "wire layout drift");
    static_assert(sizeof(device_queue_create_entry) == 8, "wire layout drift");
    static_assert(sizeof(queue_wait_idle_request) == 8, "wire layout drift");
    static_assert(sizeof(device_wait_idle_request) == 8, "wire layout drift");
    static_assert(sizeof(reset_command_pool_request) == 24, "wire layout drift");
    static_assert(sizeof(reset_command_buffer_request) == 16, "wire layout drift");
    static_assert(sizeof(get_physical_device_image_format_properties_request) == 32, "wire layout drift");
    static_assert(sizeof(get_physical_device_image_format_properties_response) == 40, "wire layout drift");
    static_assert(sizeof(reset_descriptor_pool_request) == 24, "wire layout drift");
    static_assert(sizeof(physical_device_enumeration_request) == 16, "wire layout drift");
    static_assert(sizeof(physical_device_enumeration_response) == 8, "wire layout drift");
    static_assert(sizeof(cooperative_matrix_property) == 36, "wire layout drift");
    static_assert(sizeof(fragment_shading_rate) == 12, "wire layout drift");
    static_assert(sizeof(get_device_memory_commitment_request) == 16, "wire layout drift");
    static_assert(sizeof(get_device_memory_commitment_response) == 16, "wire layout drift");
    static_assert(sizeof(get_calibrated_timestamps_request) == 16, "wire layout drift");
    static_assert(sizeof(get_calibrated_timestamps_response) == 16, "wire layout drift");
}
