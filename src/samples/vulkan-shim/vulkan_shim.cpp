// Guest-side Vulkan shim: a drop-in vulkan-1.dll that implements the Vulkan entry points by
// forwarding them across the Sogen GPU bridge (\\.\SogenGpu) to the host's real driver. An app
// loads it exactly like a normal ICD/loader -- LoadLibrary + vkGetInstanceProcAddr -- and never
// sees the bridge. This is the guest counterpart to the host gpu_bridge io_device.
//
// Opaque Vulkan handles (VkInstance, VkPhysicalDevice, ...) are pointer-sized, so the bridge's
// object_id is stored directly in the handle value; no guest-side handle table is required.

#ifndef NOMINMAX
#define NOMINMAX // keep the Windows min/max macros from clobbering std::min/std::max
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan_win32.h>

#include <gpu_bridge_protocol.hpp>
#include <vk_feature_chain.hpp>

namespace gb = sogen::gpu_bridge;

namespace
{
    HANDLE g_bridge = INVALID_HANDLE_VALUE;

    HANDLE bridge()
    {
        if (g_bridge == INVALID_HANDLE_VALUE)
        {
            g_bridge = CreateFileA(R"(\\.\SogenGpu)", GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        return g_bridge;
    }

    // When the Sogen GPU bridge device (\\.\SogenGpu) is unavailable -- e.g. the same game binary is run
    // on real Windows, outside the emulator -- transparently forward to the host's real vulkan-1.dll
    // instead of failing every call, so the shim can stay in place as the game's vulkan-1.dll either way.
    // Forwarding happens at the vkGetInstanceProcAddr / vkGetDeviceProcAddr level: the real loader's
    // function pointers are handed straight to the app, so every resolved call (vkCreateInstance,
    // vkCmdDraw, ...) lands in the real driver directly. The few global commands an app may call through
    // our exports before it has those pointers (vkCreateInstance, vkEnumerateInstance*) forward explicitly.
    PFN_vkGetInstanceProcAddr g_real_get_instance_proc_addr = nullptr;
    PFN_vkGetDeviceProcAddr g_real_get_device_proc_addr = nullptr;

    void shim_log(const char* message); // defined below

    HMODULE self_module()
    {
        HMODULE module = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&self_module), &module);
        return module;
    }

    void init_passthrough()
    {
        // Bridge is reachable: act as the real shim, no forwarding.
        if (bridge() != INVALID_HANDLE_VALUE)
        {
            return;
        }

        // Resolve <system>\vulkan-1.dll. In a 32-bit (WOW64) process the file-system redirector maps
        // System32 to SysWOW64, so this picks up the matching-bitness loader automatically.
        std::array<wchar_t, MAX_PATH> path{};
        const auto length = GetSystemDirectoryW(path.data(), static_cast<UINT>(path.size()));
        constexpr std::wstring_view suffix = L"\\vulkan-1.dll";
        if (length == 0 || length + suffix.size() + 1 > path.size())
        {
            return;
        }
        // Copy the suffix plus its null terminator (data() points at a null-terminated literal).
        std::memcpy(path.data() + length, suffix.data(), (suffix.size() + 1) * sizeof(wchar_t));

        HMODULE real = LoadLibraryW(path.data());
        if (!real)
        {
            return;
        }

        // If the system vulkan-1.dll resolves back to this very shim (it was installed as the system
        // loader), forwarding would recurse into ourselves -- leave it disabled and behave as before.
        if (real == self_module())
        {
            FreeLibrary(real);
            return;
        }

        // Cast through void* (GetProcAddress returns FARPROC): a direct function-pointer cast trips
        // GCC/MinGW's -Wcast-function-type.
        auto* const gipa =
            reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(real, "vkGetInstanceProcAddr")));
        if (!gipa)
        {
            FreeLibrary(real);
            return;
        }

        g_real_get_device_proc_addr =
            reinterpret_cast<PFN_vkGetDeviceProcAddr>(reinterpret_cast<void*>(GetProcAddress(real, "vkGetDeviceProcAddr")));
        g_real_get_instance_proc_addr = gipa; // published last: this is what passthrough_active() tests

        shim_log("vulkan-shim: \\\\.\\SogenGpu unavailable; forwarding to the system vulkan-1.dll\n");
    }

    // True once we've decided to forward to the real loader. Decided once, on first use.
    bool passthrough_active()
    {
        static std::once_flag once;
        std::call_once(once, init_passthrough);
        return g_real_get_instance_proc_addr != nullptr;
    }

    // Resolves a global (no-instance) command from the real loader, or null if it doesn't expose it.
    template <typename Fn>
    Fn real_global_command(const char* name)
    {
        return reinterpret_cast<Fn>(g_real_get_instance_proc_addr(VK_NULL_HANDLE, name));
    }

    // Flushes the coalesced descriptor-set updates (see vkUpdateDescriptorSets); defined below.
    void flush_descriptor_updates();

    bool bridge_call(uint32_t code, const void* in, DWORD in_len, void* out, DWORD out_len)
    {
        // Every other bridge call may make the host observe descriptor state (record, submit, ...), so drain
        // pending updates first to keep host state identical to the un-batched path.
        if (code != gb::ioctl_update_descriptor_sets_batch)
        {
            flush_descriptor_updates();
        }

        const HANDLE handle = bridge();
        if (handle == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        DWORD returned = 0;
        return DeviceIoControl(handle, code, const_cast<void*>(in), in_len, out, out_len, &returned, nullptr) != FALSE;
    }

    VkResult check_bridge_protocol()
    {
        gb::version_response response{};
        if (!bridge_call(gb::ioctl_get_version, nullptr, 0, &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        if (response.magic == gb::protocol_magic && response.version == gb::protocol_version)
        {
            return VK_SUCCESS;
        }

        std::array<char, 160> message{};
        std::snprintf(message.data(), message.size(),
                      "vulkan-shim: GPU bridge speaks protocol %08X version %u, this shim was built for %08X version %u\n", response.magic,
                      response.version, gb::protocol_magic, gb::protocol_version);
        shim_log(message.data());
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }

    // Vulkan handles come in two shapes: dispatchable handles (VkInstance, VkDevice, VkQueue,
    // VkCommandBuffer, VkPhysicalDevice) are pointers -- pointer-sized, so 64-bit on x64 and 32-bit on
    // x86/WOW64 -- while non-dispatchable handles (VkBuffer, VkImage, VkDeviceMemory, ...) are uint64_t on
    // every platform. The bridge's object_id is a uint64 that always crosses the wire in full; store it
    // directly in uint64 handles, and in the pointer value for dispatchable handles. Object ids are small
    // monotonic counters, so they fit a 32-bit pointer without loss -- and a non-dispatchable handle keeps
    // the full 64 bits regardless of guest bitness. This makes a 32-bit (WOW64) shim and a 64-bit host
    // agree on the protocol, and vice versa.
    template <typename Handle>
    gb::object_id to_object_id(Handle handle)
    {
        if constexpr (std::is_pointer_v<Handle>)
        {
            return static_cast<gb::object_id>(reinterpret_cast<uintptr_t>(handle));
        }
        else
        {
            return static_cast<gb::object_id>(handle);
        }
    }

    template <typename Handle>
    Handle to_handle(gb::object_id id)
    {
        if constexpr (std::is_pointer_v<Handle>)
        {
            return reinterpret_cast<Handle>(static_cast<uintptr_t>(id));
        }
        else
        {
            return static_cast<Handle>(id);
        }
    }

    // Sparse operations are intentionally stubbed below, so none of the related capabilities may be
    // advertised. Keep the masking in one place so the legacy and Features2/Properties2 query paths
    // cannot drift apart.
    void mask_unsupported_sparse_features(VkPhysicalDeviceFeatures& features)
    {
        features.shaderResourceResidency = VK_FALSE;
        features.shaderResourceMinLod = VK_FALSE;
        features.sparseBinding = VK_FALSE;
        features.sparseResidencyBuffer = VK_FALSE;
        features.sparseResidencyImage2D = VK_FALSE;
        features.sparseResidencyImage3D = VK_FALSE;
        features.sparseResidency2Samples = VK_FALSE;
        features.sparseResidency4Samples = VK_FALSE;
        features.sparseResidency8Samples = VK_FALSE;
        features.sparseResidency16Samples = VK_FALSE;
        features.sparseResidencyAliased = VK_FALSE;
    }

    void mask_unsupported_sparse_properties(VkPhysicalDeviceProperties& properties)
    {
        properties.limits.sparseAddressSpaceSize = 0;
        properties.sparseProperties = {};
    }

    VkQueueFlags mask_unsupported_queue_flags(VkQueueFlags flags)
    {
        return flags & ~static_cast<VkQueueFlags>(VK_QUEUE_SPARSE_BINDING_BIT);
    }

    // VkDeviceMemory is host-side; the guest can't see a host pointer. We emulate vkMapMemory by
    // staging a guest-side copy: download the host range on map, hand the app that buffer, and upload
    // it back on unmap so writes persist. allocationSize is tracked here to resolve VK_WHOLE_SIZE.
    // Guards memory_sizes(), mapped_ranges() and direct_mapped(): guest threads map, flush and free different memory
    // objects in parallel. The containers are only touched under it; a mapping's staging copy is only accessed by the
    // threads using that mapping.
    std::mutex g_memory_state_mutex;

    std::unordered_map<gb::object_id, uint64_t>& memory_sizes()
    {
        static std::unordered_map<gb::object_id, uint64_t> sizes;
        return sizes;
    }

    struct mapped_range
    {
        std::vector<uint8_t> staging;
        uint64_t offset{};
        uint64_t size{};
    };

    std::unordered_map<gb::object_id, mapped_range>& mapped_ranges()
    {
        static std::unordered_map<gb::object_id, mapped_range> ranges;
        return ranges;
    }

    // Memory objects the bridge aliased straight into the guest address space (no staging copy). These are
    // not in mapped_ranges(); vkUnmapMemory tears them down via the bridge instead of uploading.
    std::unordered_set<gb::object_id>& direct_mapped()
    {
        static std::unordered_set<gb::object_id> memory;
        return memory;
    }

    bool is_direct_mapped(const gb::object_id memory)
    {
        const std::lock_guard lock(g_memory_state_mutex);
        return direct_mapped().contains(memory);
    }

    mapped_range* find_mapped_range(const gb::object_id memory)
    {
        const std::lock_guard lock(g_memory_state_mutex);
        const auto it = mapped_ranges().find(memory);
        return it != mapped_ranges().end() ? &it->second : nullptr;
    }

    // The part of a staged mapping a VkMappedMemoryRange covers. Flushes and invalidations need no external
    // synchronization on the memory object, so threads may sync disjoint ranges of one mapping at the same time:
    // each must copy only its own range.
    struct staged_span
    {
        uint64_t memory_offset{};
        size_t staging_offset{};
        size_t size{};
    };

    std::optional<staged_span> find_staged_span(const mapped_range& mapping, const VkMappedMemoryRange& range)
    {
        const auto mapping_end = mapping.offset + mapping.staging.size();
        const auto begin = (std::max)(range.offset, mapping.offset);
        const auto end = range.size == VK_WHOLE_SIZE ? mapping_end : (std::min)(mapping_end, range.offset + range.size);
        if (begin >= end)
        {
            return std::nullopt;
        }

        return staged_span{
            .memory_offset = begin,
            .staging_offset = static_cast<size_t>(begin - mapping.offset),
            .size = static_cast<size_t>(end - begin),
        };
    }

    // vkDestroyX(device, child) for the non-dispatchable device children that share device_child_request.
    template <typename Handle>
    void destroy_device_child(uint32_t code, VkDevice device, Handle child)
    {
        if (!child)
        {
            return;
        }
        gb::device_child_request request{};
        request.device = to_object_id(device);
        request.object = to_object_id(child);
        bridge_call(code, &request, sizeof(request), nullptr, 0);
    }

    // Command-buffer recording is batched: instead of one IOCTL per vkCmd*, each command is appended to a
    // per-command-buffer byte stream and the whole stream (begin -> cmds -> end) is flushed to the bridge
    // in a single IOCTL at vkEndCommandBuffer. This amortises the boundary crossing, which dominates
    // emulated frame time. Each record is a gb::command_record_header followed by that command's request payload.
    // Guest threads record different command buffers in parallel, so the map itself is shared; one stream is only
    // ever touched by the thread recording that command buffer.
    std::mutex g_command_streams_mutex;

    std::unordered_map<gb::object_id, std::vector<uint8_t>>& command_streams()
    {
        static std::unordered_map<gb::object_id, std::vector<uint8_t>> streams;
        return streams;
    }

    struct private_data_store
    {
        std::mutex mutex;
        uint64_t next_slot = 1;
        std::map<std::tuple<VkObjectType, uint64_t, uint64_t>, uint64_t> values;
    };

    private_data_store& private_data()
    {
        static private_data_store store;
        return store;
    }

    // Objects the shim allocates itself are identified by their address, which a later object may reuse.
    void forget_private_data(const VkObjectType type, const uint64_t handle)
    {
        auto& store = private_data();
        const std::lock_guard lock(store.mutex);
        std::erase_if(store.values,
                      [&](const auto& entry) { return std::get<0>(entry.first) == type && std::get<1>(entry.first) == handle; });
    }

    // Pending coalesced vkUpdateDescriptorSets blobs (the hottest bridge call - DXVK updates per draw).
    // Unlike the per-command-buffer streams (each synchronised to one thread by Vulkan), this global is
    // touched by every DXVK thread, and the preemptive time-slice can interrupt a thread mid-append, so the
    // mutex makes append and flush-swap atomic.
    std::vector<uint8_t> g_pending_descriptor_updates;
    std::mutex g_pending_descriptor_updates_mutex;

    // What vkAllocateDescriptorSets needs to answer a pool by itself (see there), kept under g_pending_descriptor_updates_mutex
    // because the allocations it answers join the pending batch.
    struct descriptor_pool_state
    {
        uint32_t max_sets{};
        uint32_t allocated{};
        bool frees_sets{}; // VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT
    };

    std::unordered_map<gb::object_id, descriptor_pool_state>& descriptor_pools()
    {
        static std::unordered_map<gb::object_id, descriptor_pool_state> pools;
        return pools;
    }

    // Set layouts whose sets are allocated by the host's answer: those with a variable-count or an inline uniform block binding.
    std::unordered_set<gb::object_id>& host_allocated_layouts()
    {
        static std::unordered_set<gb::object_id> layouts;
        return layouts;
    }

    gb::object_id g_last_guest_descriptor_set = gb::guest_chosen_object_id;

    void append_pending(const void* data, const size_t size)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        g_pending_descriptor_updates.insert(g_pending_descriptor_updates.end(), bytes, bytes + size);
    }

    void append_pending_record(const gb::descriptor_batch_record_kind kind)
    {
        const gb::descriptor_batch_record record{.kind = static_cast<uint32_t>(kind), .reserved = 0};
        append_pending(&record, sizeof(record));
    }

    // The command ring the bridge maps for this handle (gb::command_ring_header): a call whose answer nobody waits for
    // becomes a record there, which the host runs without a round trip, and every other call makes the host run the
    // ring first. Set up at the first record and kept under g_pending_descriptor_updates_mutex, so the pending descriptor
    // updates always go in ahead of a record. Where the host cannot map one, the calls are made as before.
    gb::command_ring_header* g_ring = nullptr;
    uint8_t* g_ring_data = nullptr;
    uint32_t g_ring_size = 0;
    uint32_t g_ring_head = 0; // what the header's head says; only this side writes it
    uint32_t g_ring_sequence = 0;
    bool g_ring_tried = false;

    // A call made while holding g_pending_descriptor_updates_mutex, which bridge_call's flush would take again.
    bool raw_bridge_call(uint32_t code, const void* in, DWORD in_len, void* out, DWORD out_len)
    {
        const HANDLE handle = bridge();
        if (handle == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        DWORD returned = 0;
        return DeviceIoControl(handle, code, const_cast<void*>(in), in_len, out, out_len, &returned, nullptr) != FALSE;
    }

    bool ring_mapped()
    {
        if (!g_ring_tried)
        {
            g_ring_tried = true;
            gb::create_command_ring_response response{};
            if (raw_bridge_call(gb::ioctl_create_command_ring, nullptr, 0, &response, sizeof(response)) &&
                response.vk_result == VK_SUCCESS && response.guest_address != 0 && response.data_size != 0 &&
                (response.data_size & (response.data_size - 1)) == 0)
            {
                g_ring = reinterpret_cast<gb::command_ring_header*>(static_cast<uintptr_t>(response.guest_address));
                g_ring_data = reinterpret_cast<uint8_t*>(g_ring) + gb::command_ring_data_offset;
                g_ring_size = response.data_size;
                g_ring_head = std::atomic_ref(g_ring->head).load(std::memory_order_relaxed);
            }
        }
        return g_ring != nullptr;
    }

    // Writes one record, the input `command`'s IOCTL would take, and publishes it. False without a ring or for a record
    // too large to queue, and the caller makes the call. A full ring is run by the host first.
    bool ring_append(const gb::command command, const void* payload, const size_t size)
    {
        if (!ring_mapped() || size > g_ring_size / 4)
        {
            return false;
        }

        // Records start on a 16-byte boundary, so the space left before the end always holds a wrap record.
        const uint32_t bytes = gb::command_ring_record_bytes(static_cast<uint32_t>(size));
        uint32_t position = g_ring_head & (g_ring_size - 1);
        const uint32_t contiguous = g_ring_size - position;
        const uint32_t needed = bytes <= contiguous ? bytes : contiguous + bytes;
        while (g_ring_size - (g_ring_head - std::atomic_ref(g_ring->tail).load(std::memory_order_acquire)) < needed)
        {
            gb::result_response response{};
            if (!raw_bridge_call(gb::ioctl_drain_command_ring, nullptr, 0, &response, sizeof(response)))
            {
                return false;
            }
        }

        if (bytes > contiguous)
        {
            const gb::command_ring_record wrap{.size = contiguous - static_cast<uint32_t>(sizeof(gb::command_ring_record)),
                                               .command = gb::command_ring_wrap,
                                               .thread_id = GetCurrentThreadId(),
                                               .sequence = 0};
            std::memcpy(g_ring_data + position, &wrap, sizeof(wrap));
            g_ring_head += contiguous;
            position = 0;
        }

        const gb::command_ring_record record{.size = static_cast<uint32_t>(size),
                                             .command = static_cast<uint32_t>(command),
                                             .thread_id = GetCurrentThreadId(),
                                             .sequence = ++g_ring_sequence};
        std::memcpy(g_ring_data + position, &record, sizeof(record));
        if (size != 0)
        {
            std::memcpy(g_ring_data + position + sizeof(record), payload, size);
        }
        g_ring_head += bytes;
        std::atomic_ref(g_ring->head).store(g_ring_head, std::memory_order_release);
        return true;
    }

    // Moves the pending descriptor updates into the ring; false (keeping them) when they cannot go there.
    bool ring_take_pending_descriptor_updates()
    {
        if (g_pending_descriptor_updates.empty())
        {
            return true;
        }
        if (!ring_append(gb::command::update_descriptor_sets_batch, g_pending_descriptor_updates.data(),
                         g_pending_descriptor_updates.size()))
        {
            return false;
        }
        g_pending_descriptor_updates.clear();
        return true;
    }

    // Queues a call whose answer nobody waits for, behind the pending descriptor updates. False when it cannot be queued,
    // and the caller makes the call, which runs whatever was queued first.
    bool queue_in_ring(const gb::command command, const void* payload, const size_t size)
    {
        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        return ring_take_pending_descriptor_updates() && ring_append(command, payload, size);
    }

    // A record the host could not run makes the next submission fail with its result, the point where a driver reports
    // failures of work it accepted earlier. Reported, the failure is cleared: the submissions after it ran.
    VkResult ring_error()
    {
        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        return g_ring ? static_cast<VkResult>(
                            std::atomic_ref(g_ring->first_error).exchange(static_cast<int32_t>(VK_SUCCESS), std::memory_order_relaxed))
                      : VK_SUCCESS;
    }

    void flush_descriptor_updates()
    {
        // Hold the lock across the IOCTL so concurrent flushes stay ordered: releasing it after the swap lets a
        // preempting thread append + flush and get its batch applied on the host before this (earlier) one. The
        // batch IOCTL never re-enters flush_descriptor_updates (bridge_call skips the flush for it) and runs
        // synchronously, so the lock cannot self-deadlock; a preempted appender just waits for this flush.
        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        if (g_pending_descriptor_updates.empty())
        {
            return;
        }

        // In the ring, they reach the host ahead of the call that comes next, which runs the ring first.
        if (ring_take_pending_descriptor_updates())
        {
            return;
        }

        std::vector<uint8_t> batch;
        batch.swap(g_pending_descriptor_updates);

        gb::result_response response{};
        bridge_call(gb::ioctl_update_descriptor_sets_batch, batch.data(), static_cast<DWORD>(batch.size()), &response, sizeof(response));
    }

    // Sends a call that never blocks with the pending descriptor updates in front of it (`with_updates`), so the host
    // applies them and runs the call in one round trip instead of two. The lock is held across the IOCTL for the same
    // ordering reason as in flush_descriptor_updates, which is why a call that can wait must not use this.
    bool bridge_call_after_descriptor_updates(uint32_t with_updates, uint32_t code, const void* in, DWORD in_len, void* out, DWORD out_len)
    {
        std::unique_lock<std::mutex> lock(g_pending_descriptor_updates_mutex);
        if (g_pending_descriptor_updates.empty() || ring_take_pending_descriptor_updates())
        {
            lock.unlock();
            return bridge_call(code, in, in_len, out, out_len);
        }

        const HANDLE handle = bridge();
        if (handle == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        const gb::descriptor_updates_prefix prefix{.updates_bytes = static_cast<uint32_t>(g_pending_descriptor_updates.size()),
                                                   .reserved = 0};
        std::vector<uint8_t> message(sizeof(prefix) + g_pending_descriptor_updates.size() + in_len);
        std::memcpy(message.data(), &prefix, sizeof(prefix));
        std::memcpy(message.data() + sizeof(prefix), g_pending_descriptor_updates.data(), g_pending_descriptor_updates.size());
        if (in_len != 0)
        {
            std::memcpy(message.data() + sizeof(prefix) + g_pending_descriptor_updates.size(), in, in_len);
        }
        g_pending_descriptor_updates.clear();

        DWORD returned = 0;
        return DeviceIoControl(handle, with_updates, message.data(), static_cast<DWORD>(message.size()), out, out_len, &returned,
                               nullptr) != FALSE;
    }

    // The requirements the host reported with each image vkCreateImage made, which vkGetImageMemoryRequirements answers with.
    std::unordered_map<gb::object_id, VkMemoryRequirements>& image_memory_requirements()
    {
        static std::unordered_map<gb::object_id, VkMemoryRequirements> requirements;
        return requirements;
    }

    // Images vkBindImageMemory bound. They are destroyed on the host at once: the guest may free their memory right after,
    // and the host must not keep an image on freed memory (a snapshot taken then could not be loaded).
    std::unordered_set<gb::object_id>& bound_images()
    {
        static std::unordered_set<gb::object_id> images;
        return images;
    }

    // The never-bound image the guest destroyed last, destroyed on the host by the next vkCreateImage in the same round
    // trip. DXVK's allocator creates an image, queries it and destroys it again whenever it cannot place the image's memory.
    std::optional<gb::destroy_image_request> g_pending_image_destroy;
    std::mutex g_image_mutex;

    std::optional<gb::destroy_image_request> take_pending_image_destroy()
    {
        std::lock_guard<std::mutex> lock(g_image_mutex);
        return std::exchange(g_pending_image_destroy, std::nullopt);
    }

    std::vector<uint8_t>& command_stream(const gb::object_id command_buffer)
    {
        const std::lock_guard lock(g_command_streams_mutex);
        return command_streams()[command_buffer];
    }

    std::optional<std::vector<uint8_t>> take_command_stream(const gb::object_id command_buffer)
    {
        const std::lock_guard lock(g_command_streams_mutex);
        auto node = command_streams().extract(command_buffer);
        if (node.empty())
        {
            return std::nullopt;
        }
        return std::move(node.mapped());
    }

    void record_command(gb::object_id command_buffer, gb::command command, const void* payload, size_t size)
    {
        auto& stream = command_stream(command_buffer);
        gb::command_record_header header{.command = static_cast<uint32_t>(command), .size = static_cast<uint32_t>(size)};
        const auto* header_bytes = reinterpret_cast<const uint8_t*>(&header);
        stream.insert(stream.end(), header_bytes, header_bytes + sizeof(header));
        const auto* payload_bytes = reinterpret_cast<const uint8_t*>(payload);
        stream.insert(stream.end(), payload_bytes, payload_bytes + size);
    }

    // OutputDebugStringA is unbuffered; printf mirrors it to stdout, which the emulator captures.
    void shim_log(const char* message)
    {
        OutputDebugStringA(message);
        std::fputs(message, stdout);
        std::fflush(stdout);
    }

    template <typename T>
    const T* find_in_chain(const void* chain, const VkStructureType type)
    {
        for (const auto* next = static_cast<const VkBaseInStructure*>(chain); next; next = next->pNext)
        {
            if (next->sType == type)
            {
                return reinterpret_cast<const T*>(next);
            }
        }
        return nullptr;
    }

    void append_bytes(std::vector<uint8_t>& message, const void* data, const size_t size)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        message.insert(message.end(), bytes, bytes + size);
    }

    gb::mutable_descriptor_type_lists append_mutable_descriptor_types(std::vector<uint8_t>& message, const void* chain)
    {
        const auto* info =
            find_in_chain<VkMutableDescriptorTypeCreateInfoEXT>(chain, VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
        if (!info || !info->pMutableDescriptorTypeLists)
        {
            return {};
        }

        const std::span lists(info->pMutableDescriptorTypeLists, info->mutableDescriptorTypeListCount);
        gb::mutable_descriptor_type_lists header{.list_count = static_cast<uint32_t>(lists.size()), .type_count = 0};
        for (const VkMutableDescriptorTypeListEXT& list : lists)
        {
            append_bytes(message, &list.descriptorTypeCount, sizeof(list.descriptorTypeCount));
            header.type_count += list.descriptorTypeCount;
        }
        for (const VkMutableDescriptorTypeListEXT& list : lists)
        {
            static_assert(sizeof(VkDescriptorType) == sizeof(uint32_t));
            append_bytes(message, list.pDescriptorTypes, list.descriptorTypeCount * sizeof(VkDescriptorType));
        }
        return header;
    }

    struct render_pass_description
    {
        uint32_t flags{};
        std::vector<gb::render_pass_attachment> attachments{};
        std::vector<gb::render_pass_subpass> subpasses{};
        std::vector<gb::render_pass_reference> references{};
        std::vector<gb::render_pass_dependency> dependencies{};
        std::vector<uint32_t> preserves{};
        std::vector<uint32_t> correlated_view_masks{};

        void add_reference(const uint32_t attachment, const VkImageLayout layout, const VkImageAspectFlags aspect_mask,
                           const VkImageLayout stencil_layout)
        {
            this->references.push_back(gb::render_pass_reference{
                .attachment = attachment,
                .layout = static_cast<uint32_t>(layout),
                .aspect_mask = aspect_mask,
                .stencil_layout = static_cast<uint32_t>(stencil_layout),
            });
        }

        void add_reference(const VkAttachmentReference2& reference)
        {
            const auto* stencil =
                find_in_chain<VkAttachmentReferenceStencilLayout>(reference.pNext, VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT);
            this->add_reference(reference.attachment, reference.layout, reference.aspectMask,
                                stencil ? stencil->stencilLayout : VK_IMAGE_LAYOUT_UNDEFINED);
        }

        std::vector<uint8_t> serialize(const VkDevice device) const
        {
            gb::create_render_pass_request request{};
            request.device = to_object_id(device);
            request.flags = this->flags;
            request.attachment_count = static_cast<uint32_t>(this->attachments.size());
            request.subpass_count = static_cast<uint32_t>(this->subpasses.size());
            request.reference_count = static_cast<uint32_t>(this->references.size());
            request.dependency_count = static_cast<uint32_t>(this->dependencies.size());
            request.preserve_count = static_cast<uint32_t>(this->preserves.size());
            request.correlated_view_mask_count = static_cast<uint32_t>(this->correlated_view_masks.size());

            std::vector<uint8_t> message{};
            append_bytes(message, &request, sizeof(request));
            append_bytes(message, this->attachments.data(), this->attachments.size() * sizeof(gb::render_pass_attachment));
            append_bytes(message, this->subpasses.data(), this->subpasses.size() * sizeof(gb::render_pass_subpass));
            append_bytes(message, this->references.data(), this->references.size() * sizeof(gb::render_pass_reference));
            append_bytes(message, this->dependencies.data(), this->dependencies.size() * sizeof(gb::render_pass_dependency));
            append_bytes(message, this->preserves.data(), this->preserves.size() * sizeof(uint32_t));
            append_bytes(message, this->correlated_view_masks.data(), this->correlated_view_masks.size() * sizeof(uint32_t));
            return message;
        }
    };

    VkResult create_render_pass(const VkDevice device, const render_pass_description& description, VkRenderPass* pRenderPass)
    {
        const auto message = description.serialize(device);

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_render_pass, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pRenderPass = to_handle<VkRenderPass>(response.object);
        return VK_SUCCESS;
    }

    VkImageAspectFlags format_aspects(const VkFormat format)
    {
        switch (format)
        {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_S8_UINT:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
        }
    }

    // The bridge's form of an image create-info, shared by vkCreateImage and vkGetDeviceImageMemoryRequirements so the
    // host measures exactly the image vkCreateImage would make.
    gb::create_image_request image_create_request(const VkDevice device, const VkImageCreateInfo& info)
    {
        gb::create_image_request request{};
        request.device = to_object_id(device);
        request.format = static_cast<uint32_t>(info.format);
        request.width = info.extent.width;
        request.height = info.extent.height;
        request.usage = info.usage;
        request.tiling = static_cast<uint32_t>(info.tiling);
        request.samples = static_cast<uint32_t>(info.samples);
        request.image_type = static_cast<uint32_t>(info.imageType);
        request.depth = info.extent.depth;
        request.mip_levels = info.mipLevels;
        request.array_layers = info.arrayLayers;
        request.flags = info.flags;
        return request;
    }
}

namespace
{
    gb::image_subresource_range to_wire_range(const VkImageSubresourceRange& range)
    {
        gb::image_subresource_range out{};
        out.aspect_mask = range.aspectMask;
        out.base_mip_level = range.baseMipLevel;
        out.level_count = range.levelCount;
        out.base_array_layer = range.baseArrayLayer;
        out.layer_count = range.layerCount;
        return out;
    }
}

namespace
{
    size_t dependency_size(const size_t memory_barriers, const size_t buffer_barriers, const size_t image_barriers)
    {
        return sizeof(gb::dependency_info_header) + (memory_barriers * sizeof(gb::barrier_masks)) +
               (buffer_barriers * sizeof(gb::buffer_memory_barrier)) + (image_barriers * sizeof(gb::image_memory_barrier));
    }

    template <typename T>
    void append_value(std::vector<uint8_t>& message, const T& value)
    {
        append_bytes(message, &value, sizeof(value));
    }

    gb::buffer_memory_barrier to_wire_buffer_barrier(const gb::barrier_masks& masks, const uint32_t src_queue_family_index,
                                                     const uint32_t dst_queue_family_index, const VkBuffer buffer,
                                                     const VkDeviceSize offset, const VkDeviceSize size)
    {
        return {.masks = masks,
                .src_queue_family_index = src_queue_family_index,
                .dst_queue_family_index = dst_queue_family_index,
                .buffer = to_object_id(buffer),
                .offset = offset,
                .size = size};
    }

    gb::image_memory_barrier to_wire_image_barrier(const gb::barrier_masks& masks, const VkImageLayout old_layout,
                                                   const VkImageLayout new_layout, const uint32_t src_queue_family_index,
                                                   const uint32_t dst_queue_family_index, const VkImage image,
                                                   const VkImageSubresourceRange& range)
    {
        return {.masks = masks,
                .old_layout = static_cast<uint32_t>(old_layout),
                .new_layout = static_cast<uint32_t>(new_layout),
                .src_queue_family_index = src_queue_family_index,
                .dst_queue_family_index = dst_queue_family_index,
                .image = to_object_id(image),
                .subresource = to_wire_range(range),
                .reserved = 0};
    }
}

namespace
{
    struct legacy_barriers
    {
        VkPipelineStageFlags src_stage_mask{};
        VkPipelineStageFlags dst_stage_mask{};
        VkDependencyFlags flags{};
        std::span<const VkMemoryBarrier> memory_barriers{};
        std::span<const VkBufferMemoryBarrier> buffer_barriers{};
        std::span<const VkImageMemoryBarrier> image_barriers{};
        // vkCmdPipelineBarrier still orders the source stages before the destination stages without any barrier.
        bool orders_stages_alone{};

        bool adds_stage_barrier() const
        {
            return this->orders_stages_alone && this->memory_barriers.empty() && this->buffer_barriers.empty() &&
                   this->image_barriers.empty();
        }

        size_t size() const
        {
            return dependency_size(this->memory_barriers.size() + (this->adds_stage_barrier() ? 1 : 0), this->buffer_barriers.size(),
                                   this->image_barriers.size());
        }
    };

    // vkCmdPipelineBarrier and vkCmdWaitEvents apply one pair of stage masks to all their barriers.
    void append_dependency(std::vector<uint8_t>& message, const legacy_barriers& barriers)
    {
        const auto masks = [&](const VkAccessFlags src_access, const VkAccessFlags dst_access) {
            return gb::barrier_masks{.src_stage_mask = barriers.src_stage_mask,
                                     .src_access_mask = src_access,
                                     .dst_stage_mask = barriers.dst_stage_mask,
                                     .dst_access_mask = dst_access};
        };

        append_value(message, gb::dependency_info_header{.dependency_flags = barriers.flags,
                                                         .memory_barrier_count = static_cast<uint32_t>(
                                                             barriers.memory_barriers.size() + (barriers.adds_stage_barrier() ? 1 : 0)),
                                                         .buffer_barrier_count = static_cast<uint32_t>(barriers.buffer_barriers.size()),
                                                         .image_barrier_count = static_cast<uint32_t>(barriers.image_barriers.size())});
        if (barriers.adds_stage_barrier())
        {
            append_value(message, masks(0, 0));
        }
        for (const VkMemoryBarrier& b : barriers.memory_barriers)
        {
            append_value(message, masks(b.srcAccessMask, b.dstAccessMask));
        }
        for (const VkBufferMemoryBarrier& b : barriers.buffer_barriers)
        {
            append_value(message, to_wire_buffer_barrier(masks(b.srcAccessMask, b.dstAccessMask), b.srcQueueFamilyIndex,
                                                         b.dstQueueFamilyIndex, b.buffer, b.offset, b.size));
        }
        for (const VkImageMemoryBarrier& b : barriers.image_barriers)
        {
            append_value(message, to_wire_image_barrier(masks(b.srcAccessMask, b.dstAccessMask), b.oldLayout, b.newLayout,
                                                        b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, b.image, b.subresourceRange));
        }
    }

    size_t dependency_size(const VkDependencyInfo& info)
    {
        return dependency_size(info.memoryBarrierCount, info.bufferMemoryBarrierCount, info.imageMemoryBarrierCount);
    }

    void append_dependency(std::vector<uint8_t>& message, const VkDependencyInfo& info)
    {
        const auto masks = [](const auto& b) {
            return gb::barrier_masks{.src_stage_mask = b.srcStageMask,
                                     .src_access_mask = b.srcAccessMask,
                                     .dst_stage_mask = b.dstStageMask,
                                     .dst_access_mask = b.dstAccessMask};
        };

        append_value(message, gb::dependency_info_header{.dependency_flags = info.dependencyFlags,
                                                         .memory_barrier_count = info.memoryBarrierCount,
                                                         .buffer_barrier_count = info.bufferMemoryBarrierCount,
                                                         .image_barrier_count = info.imageMemoryBarrierCount});
        for (const VkMemoryBarrier2& b : std::span(info.pMemoryBarriers, info.memoryBarrierCount))
        {
            append_value(message, masks(b));
        }
        for (const VkBufferMemoryBarrier2& b : std::span(info.pBufferMemoryBarriers, info.bufferMemoryBarrierCount))
        {
            append_value(message,
                         to_wire_buffer_barrier(masks(b), b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, b.buffer, b.offset, b.size));
        }
        for (const VkImageMemoryBarrier2& b : std::span(info.pImageMemoryBarriers, info.imageMemoryBarrierCount))
        {
            append_value(message, to_wire_image_barrier(masks(b), b.oldLayout, b.newLayout, b.srcQueueFamilyIndex, b.dstQueueFamilyIndex,
                                                        b.image, b.subresourceRange));
        }
    }

    // The request, with room reserved for the payload_size bytes that follow it.
    template <typename Request>
    std::vector<uint8_t> start_message(const Request& request, const size_t payload_size)
    {
        std::vector<uint8_t> message{};
        message.reserve(sizeof(request) + payload_size);
        append_value(message, request);
        return message;
    }
}

extern "C"
{
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                                          const VkAllocationCallbacks* pAllocator, VkInstance* pInstance)
    {
        if (passthrough_active())
        {
            if (auto* const fn = real_global_command<PFN_vkCreateInstance>("vkCreateInstance"))
            {
                return fn(pCreateInfo, pAllocator, pInstance);
            }
        }

        if (const auto result = check_bridge_protocol(); result != VK_SUCCESS)
        {
            return result;
        }

        gb::create_instance_response response{};
        if (!bridge_call(gb::ioctl_create_instance, nullptr, 0, &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pInstance = to_handle<VkInstance>(response.instance);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks*)
    {
        gb::destroy_instance_request request{};
        request.instance = to_object_id(instance);
        bridge_call(gb::ioctl_destroy_instance, &request, sizeof(request), nullptr, 0);
    }

    // The instance-level enumeration commands are resolved (and required) by loaders such as DXVK
    // before vkCreateInstance. The bridge's vkCreateInstance ignores the requested layers/extensions,
    // so these only need to advertise enough for callers to proceed: no layers, the Win32 WSI
    // instance extensions the bridge supports, and a modern API version.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t* pApiVersion)
    {
        if (passthrough_active())
        {
            if (auto* const fn = real_global_command<PFN_vkEnumerateInstanceVersion>("vkEnumerateInstanceVersion"))
            {
                return fn(pApiVersion);
            }
        }

        if (pApiVersion)
        {
            *pApiVersion = VK_API_VERSION_1_3;
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount,
                                                                                            VkLayerProperties* pProperties)
    {
        if (passthrough_active())
        {
            if (auto* const fn = real_global_command<PFN_vkEnumerateInstanceLayerProperties>("vkEnumerateInstanceLayerProperties"))
            {
                return fn(pPropertyCount, pProperties);
            }
        }

        if (!pPropertyCount)
        {
            return VK_INCOMPLETE;
        }

        *pPropertyCount = 0;
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice,
                                                                                          uint32_t* pPropertyCount,
                                                                                          VkLayerProperties* pProperties)
    {
        if (passthrough_active())
        {
            if (auto* const fn = real_global_command<PFN_vkEnumerateDeviceLayerProperties>("vkEnumerateDeviceLayerProperties"))
            {
                return fn(physicalDevice, pPropertyCount, pProperties);
            }
        }

        if (!pPropertyCount)
        {
            return VK_INCOMPLETE;
        }

        *pPropertyCount = 0;
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char* pLayerName,
                                                                                                uint32_t* pPropertyCount,
                                                                                                VkExtensionProperties* pProperties)
    {
        if (passthrough_active())
        {
            if (auto* const fn = real_global_command<PFN_vkEnumerateInstanceExtensionProperties>("vkEnumerateInstanceExtensionProperties"))
            {
                return fn(pLayerName, pPropertyCount, pProperties);
            }
        }

        static const VkExtensionProperties extensions[] = {
            {.extensionName = VK_KHR_SURFACE_EXTENSION_NAME, .specVersion = VK_KHR_SURFACE_SPEC_VERSION},
            {.extensionName = VK_KHR_WIN32_SURFACE_EXTENSION_NAME, .specVersion = VK_KHR_WIN32_SURFACE_SPEC_VERSION},
        };
        constexpr auto available = static_cast<uint32_t>(sizeof(extensions) / sizeof(extensions[0]));

        if (!pPropertyCount)
        {
            return VK_INCOMPLETE;
        }

        if (!pProperties)
        {
            *pPropertyCount = available;
            return VK_SUCCESS;
        }

        const uint32_t to_copy = std::min(*pPropertyCount, available);
        for (uint32_t i = 0; i < to_copy; ++i)
        {
            pProperties[i] = extensions[i];
        }
        *pPropertyCount = to_copy;
        return to_copy < available ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pCount,
                                                                                    VkPhysicalDevice* pDevices)
    {
        gb::enumerate_physical_devices_request request{};
        request.instance = to_object_id(instance);

        if (!pDevices)
        {
            request.max_count = 0;
            gb::enumerate_physical_devices_response response{};
            if (!bridge_call(gb::ioctl_enumerate_physical_devices, &request, sizeof(request), &response, sizeof(response)))
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }

            *pCount = response.count;
            return static_cast<VkResult>(response.vk_result);
        }

        request.max_count = *pCount;

        std::vector<std::byte> buffer(sizeof(gb::enumerate_physical_devices_response) +
                                      static_cast<size_t>(*pCount) * sizeof(gb::object_id));
        if (!bridge_call(gb::ioctl_enumerate_physical_devices, &request, sizeof(request), buffer.data(), static_cast<DWORD>(buffer.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::enumerate_physical_devices_response*>(buffer.data());
        const auto* ids = reinterpret_cast<const gb::object_id*>(buffer.data() + sizeof(*response));

        const uint32_t written = (response->count < *pCount) ? response->count : *pCount;
        for (uint32_t i = 0; i < written; ++i)
        {
            pDevices[i] = to_handle<VkPhysicalDevice>(ids[i]);
        }

        *pCount = written;
        return (written < response->count) ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice,
                                                                                   VkPhysicalDeviceProperties* pProperties)
    {
        if (!pProperties)
        {
            return;
        }

        gb::get_physical_device_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        bridge_call(gb::ioctl_get_physical_device_properties, &request, sizeof(request), pProperties, sizeof(*pProperties));
        mask_unsupported_sparse_properties(*pProperties);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties(VkPhysicalDevice physicalDevice,
                                                                                              uint32_t* pCount,
                                                                                              VkQueueFamilyProperties* pProperties)
    {
        gb::get_queue_family_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.max_count = pProperties ? *pCount : 0;

        std::vector<std::byte> buffer(sizeof(gb::get_queue_family_properties_response) +
                                      static_cast<size_t>(request.max_count) * sizeof(gb::queue_family_properties));
        if (!bridge_call(gb::ioctl_get_queue_family_properties, &request, sizeof(request), buffer.data(),
                         static_cast<DWORD>(buffer.size())))
        {
            *pCount = 0;
            return;
        }

        const auto* response = reinterpret_cast<const gb::get_queue_family_properties_response*>(buffer.data());

        if (!pProperties)
        {
            *pCount = response->count;
            return;
        }

        const uint32_t written = (response->count < *pCount) ? response->count : *pCount;
        const auto* families =
            reinterpret_cast<const gb::queue_family_properties*>(buffer.data() + sizeof(gb::get_queue_family_properties_response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pProperties[i] = {.queueFlags = mask_unsupported_queue_flags(families[i].queue_flags),
                              .queueCount = families[i].queue_count,
                              .timestampValidBits = families[i].timestamp_valid_bits,
                              .minImageTransferGranularity = {.width = families[i].min_image_transfer_granularity_width,
                                                              .height = families[i].min_image_transfer_granularity_height,
                                                              .depth = families[i].min_image_transfer_granularity_depth}};
        }
        *pCount = written;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physicalDevice,
                                                                        const VkDeviceCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
                                                                        VkDevice* pDevice)
    {
        gb::create_device_request request{};
        request.physical_device = to_object_id(physicalDevice);

        // Marshal every requested queue family (DXVK asks for a graphics queue plus a separate
        // transfer/compute family); the host must create a queue for each so later vkGetDeviceQueue
        // calls for those families succeed.
        std::vector<gb::device_queue_create_entry> queue_entries;
        if (pCreateInfo && pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos)
        {
            queue_entries.reserve(pCreateInfo->queueCreateInfoCount);
            for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; ++i)
            {
                queue_entries.push_back({.queue_family_index = pCreateInfo->pQueueCreateInfos[i].queueFamilyIndex,
                                         .queue_count = pCreateInfo->pQueueCreateInfos[i].queueCount});
            }
        }
        else
        {
            queue_entries.push_back({.queue_family_index = 0, .queue_count = 1});
        }
        request.queue_create_count = static_cast<uint32_t>(queue_entries.size());

        // Marshal the enabled device-extension names (NUL-terminated, concatenated).
        std::vector<std::byte> extension_blob;
        uint32_t extension_count = 0;
        if (pCreateInfo && pCreateInfo->ppEnabledExtensionNames)
        {
            for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i)
            {
                const char* name = pCreateInfo->ppEnabledExtensionNames[i];
                if (!name)
                {
                    continue;
                }
                const auto* bytes = reinterpret_cast<const std::byte*>(name);
                extension_blob.insert(extension_blob.end(), bytes, bytes + std::strlen(name) + 1);
                ++extension_count;
            }
        }

        // Marshal the features to enable as a feature_chain_record stream: the base VkPhysicalDeviceFeatures
        // (as a FEATURES_2 record) plus each known chained feature struct. Features arrive either through a
        // VkPhysicalDeviceFeatures2 in pNext (DXVK) or via pEnabledFeatures.
        std::vector<std::byte> feature_blob;
        uint32_t feature_struct_count = 0;
        const auto append_record = [&](VkStructureType type, const void* body_src) {
            const auto body_size = static_cast<uint32_t>(gb::feature_body_size(type));
            const gb::feature_chain_record record{.s_type = static_cast<uint32_t>(type), .body_size = body_size};
            const auto* record_bytes = reinterpret_cast<const std::byte*>(&record);
            feature_blob.insert(feature_blob.end(), record_bytes, record_bytes + sizeof(record));
            if (body_size > 0 && body_src)
            {
                const auto* body_bytes = static_cast<const std::byte*>(body_src);
                feature_blob.insert(feature_blob.end(), body_bytes, body_bytes + body_size);
            }
            ++feature_struct_count;
        };

        bool have_features2 = false;
        if (pCreateInfo)
        {
            for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
            {
                if (gb::feature_struct_size(next->sType) == 0)
                {
                    continue;
                }
                append_record(next->sType, reinterpret_cast<const uint8_t*>(next) + gb::feature_chain_header_size);
                have_features2 = have_features2 || next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            }
            if (!have_features2 && pCreateInfo->pEnabledFeatures)
            {
                append_record(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, pCreateInfo->pEnabledFeatures);
            }
        }

        request.extension_count = extension_count;
        request.extension_blob_size = static_cast<uint32_t>(extension_blob.size());
        request.feature_struct_count = feature_struct_count;
        request.feature_blob_size = static_cast<uint32_t>(feature_blob.size());

        const size_t queue_bytes = queue_entries.size() * sizeof(gb::device_queue_create_entry);
        std::vector<std::byte> in(sizeof(request) + queue_bytes + extension_blob.size() + feature_blob.size());
        size_t offset = 0;
        std::memcpy(in.data() + offset, &request, sizeof(request));
        offset += sizeof(request);
        std::memcpy(in.data() + offset, queue_entries.data(), queue_bytes);
        offset += queue_bytes;
        if (!extension_blob.empty())
        {
            std::memcpy(in.data() + offset, extension_blob.data(), extension_blob.size());
            offset += extension_blob.size();
        }
        if (!feature_blob.empty())
        {
            std::memcpy(in.data() + offset, feature_blob.data(), feature_blob.size());
        }

        gb::create_device_response response{};
        if (!bridge_call(gb::ioctl_create_device, in.data(), static_cast<DWORD>(in.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pDevice = to_handle<VkDevice>(response.device);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyDevice(VkDevice device, const VkAllocationCallbacks*)
    {
        if (const auto pending = take_pending_image_destroy())
        {
            bridge_call(gb::ioctl_destroy_image, &*pending, sizeof(*pending), nullptr, 0);
        }

        gb::destroy_device_request request{};
        request.device = to_object_id(device);
        bridge_call(gb::ioctl_destroy_device, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex,
                                                                      VkQueue* pQueue)
    {
        gb::get_device_queue_request request{};
        request.device = to_object_id(device);
        request.queue_family_index = queueFamilyIndex;
        request.queue_index = queueIndex;

        gb::get_device_queue_response response{};
        if (!bridge_call(gb::ioctl_get_device_queue, &request, sizeof(request), &response, sizeof(response)))
        {
            *pQueue = VK_NULL_HANDLE;
            return;
        }

        *pQueue = to_handle<VkQueue>(response.queue);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo,
                                                                             const VkAllocationCallbacks*, VkCommandPool* pCommandPool)
    {
        gb::create_command_pool_request request{};
        request.device = to_object_id(device);
        request.queue_family_index = pCreateInfo ? pCreateInfo->queueFamilyIndex : 0;
        request.flags = pCreateInfo ? pCreateInfo->flags : 0;

        gb::create_command_pool_response response{};
        if (!bridge_call(gb::ioctl_create_command_pool, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pCommandPool = to_handle<VkCommandPool>(response.command_pool);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool,
                                                                          const VkAllocationCallbacks*)
    {
        gb::destroy_command_pool_request request{};
        request.device = to_object_id(device);
        request.command_pool = to_object_id(commandPool);
        bridge_call(gb::ioctl_destroy_command_pool, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkAllocateCommandBuffers(VkDevice device,
                                                                                  const VkCommandBufferAllocateInfo* pAllocateInfo,
                                                                                  VkCommandBuffer* pCommandBuffers)
    {
        for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i)
        {
            gb::allocate_command_buffer_request request{};
            request.device = to_object_id(device);
            request.command_pool = to_object_id(pAllocateInfo->commandPool);
            request.level = static_cast<uint32_t>(pAllocateInfo->level);

            gb::allocate_command_buffer_response response{};
            if (!bridge_call(gb::ioctl_allocate_command_buffer, &request, sizeof(request), &response, sizeof(response)) ||
                response.vk_result != VK_SUCCESS)
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }

            pCommandBuffers[i] = to_handle<VkCommandBuffer>(response.command_buffer);
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool,
                                                                          uint32_t commandBufferCount,
                                                                          const VkCommandBuffer* pCommandBuffers)
    {
        for (uint32_t i = 0; i < commandBufferCount; ++i)
        {
            gb::free_command_buffer_request request{};
            request.device = to_object_id(device);
            request.command_pool = to_object_id(commandPool);
            request.command_buffer = to_object_id(pCommandBuffers[i]);
            bridge_call(gb::ioctl_free_command_buffer, &request, sizeof(request), nullptr, 0);
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkBeginCommandBuffer(VkCommandBuffer commandBuffer,
                                                                              const VkCommandBufferBeginInfo* pBeginInfo)
    {
        // Start a fresh recording stream; the begin is its first record. Flushed at vkEndCommandBuffer.
        gb::begin_command_buffer_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.flags = pBeginInfo ? pBeginInfo->flags : 0;

        // A secondary command buffer carries inheritance; for dynamic rendering it has a chained
        // VkCommandBufferInheritanceRenderingInfo describing the attachment formats it renders to.
        const VkCommandBufferInheritanceRenderingInfo* rendering = nullptr;
        if (pBeginInfo && pBeginInfo->pInheritanceInfo)
        {
            request.is_secondary = 1;
            for (const auto* next = static_cast<const VkBaseInStructure*>(pBeginInfo->pInheritanceInfo->pNext); next; next = next->pNext)
            {
                if (next->sType == VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO)
                {
                    rendering = reinterpret_cast<const VkCommandBufferInheritanceRenderingInfo*>(next);
                    break;
                }
            }
        }

        std::vector<uint8_t> message(sizeof(request));
        if (rendering)
        {
            request.inherit_view_mask = rendering->viewMask;
            request.inherit_color_count = rendering->colorAttachmentCount;
            request.inherit_depth_format = static_cast<uint32_t>(rendering->depthAttachmentFormat);
            request.inherit_stencil_format = static_cast<uint32_t>(rendering->stencilAttachmentFormat);
            request.inherit_rasterization_samples = static_cast<uint32_t>(rendering->rasterizationSamples);
            request.inherit_rendering_flags = static_cast<uint32_t>(rendering->flags);
            message.resize(sizeof(request) + static_cast<size_t>(rendering->colorAttachmentCount) * sizeof(uint32_t));
            std::memcpy(message.data(), &request, sizeof(request));
            for (uint32_t i = 0; i < rendering->colorAttachmentCount; ++i)
            {
                const auto format = static_cast<uint32_t>(rendering->pColorAttachmentFormats[i]);
                std::memcpy(message.data() + sizeof(request) + i * sizeof(uint32_t), &format, sizeof(format));
            }
        }
        else
        {
            std::memcpy(message.data(), &request, sizeof(request));
        }

        command_stream(request.command_buffer).clear();
        record_command(request.command_buffer, gb::command::begin_command_buffer, message.data(), message.size());
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t commandBufferCount,
                                                                          const VkCommandBuffer* pCommandBuffers)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_execute_commands_request) +
                                     static_cast<size_t>(commandBufferCount) * sizeof(gb::object_id));
        gb::cmd_execute_commands_request header{};
        header.command_buffer = command_buffer;
        header.count = commandBufferCount;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < commandBufferCount; ++i)
        {
            const gb::object_id id = to_object_id(pCommandBuffers[i]);
            std::memcpy(message.data() + sizeof(header) + i * sizeof(id), &id, sizeof(id));
        }
        record_command(command_buffer, gb::command::cmd_execute_commands, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer commandBuffer)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        gb::end_command_buffer_request request{};
        request.command_buffer = command_buffer;
        record_command(command_buffer, gb::command::end_command_buffer, &request, sizeof(request));

        const auto taken = take_command_stream(command_buffer);
        if (!taken)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto& stream = *taken;

        // Recorded commands only matter once the buffer is submitted, which runs the ring first; a failure to record
        // them fails that submission (ring_error).
        if (queue_in_ring(gb::command::record_commands, stream.data(), stream.size()))
        {
            return VK_SUCCESS;
        }

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_record_commands, stream.data(), static_cast<DWORD>(stream.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandPool(VkDevice device, VkCommandPool commandPool,
                                                                            VkCommandPoolResetFlags flags)
    {
        gb::reset_command_pool_request request{};
        request.device = to_object_id(device);
        request.command_pool = to_object_id(commandPool);
        request.flags = flags;

        if (queue_in_ring(gb::command::reset_command_pool, &request, sizeof(request)))
        {
            return VK_SUCCESS;
        }

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_reset_command_pool, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkResetCommandBuffer(VkCommandBuffer commandBuffer,
                                                                              VkCommandBufferResetFlags flags)
    {
        // Drop any half-recorded local stream; recording only reaches the bridge at vkEndCommandBuffer.
        (void)take_command_stream(to_object_id(commandBuffer));

        gb::reset_command_buffer_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.flags = flags;

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_reset_command_buffer, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue)
    {
        gb::queue_wait_idle_request request{};
        request.queue = to_object_id(queue);

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_queue_wait_idle, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice device)
    {
        gb::device_wait_idle_request request{};
        request.device = to_object_id(device);

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_device_wait_idle, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateFence(VkDevice device, const VkFenceCreateInfo* pCreateInfo,
                                                                       const VkAllocationCallbacks*, VkFence* pFence)
    {
        gb::create_fence_request request{};
        request.device = to_object_id(device);
        request.flags = pCreateInfo ? pCreateInfo->flags : 0;

        gb::create_fence_response response{};
        if (!bridge_call(gb::ioctl_create_fence, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pFence = to_handle<VkFence>(response.fence);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks*)
    {
        gb::destroy_fence_request request{};
        request.device = to_object_id(device);
        request.fence = to_object_id(fence);
        bridge_call(gb::ioctl_destroy_fence, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateEvent(VkDevice device, const VkEventCreateInfo* pCreateInfo,
                                                                       const VkAllocationCallbacks*, VkEvent* pEvent)
    {
        gb::create_event_request request{};
        request.device = to_object_id(device);
        request.flags = pCreateInfo ? pCreateInfo->flags : 0;

        gb::create_event_response response{};
        if (!bridge_call(gb::ioctl_create_event, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pEvent = to_handle<VkEvent>(response.event);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyEvent(VkDevice device, VkEvent event, const VkAllocationCallbacks*)
    {
        gb::destroy_event_request request{};
        request.device = to_object_id(device);
        request.event = to_object_id(event);
        bridge_call(gb::ioctl_destroy_event, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetEventStatus(VkDevice, VkEvent event)
    {
        gb::get_event_status_request request{};
        request.event = to_object_id(event);

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_get_event_status, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkSetEvent(VkDevice device, VkEvent event)
    {
        gb::event_op_request request{};
        request.device = to_object_id(device);
        request.event = to_object_id(event);

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_set_event, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkResetEvent(VkDevice device, VkEvent event)
    {
        gb::event_op_request request{};
        request.device = to_object_id(device);
        request.event = to_object_id(event);

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_reset_event, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* pCreateInfo,
                                                                           const VkAllocationCallbacks*, VkSemaphore* pSemaphore)
    {
        gb::create_semaphore_request request{};
        request.device = to_object_id(device);
        request.flags = pCreateInfo ? pCreateInfo->flags : 0;
        request.semaphore_type = VK_SEMAPHORE_TYPE_BINARY;
        request.initial_value = 0;

        // DXVK creates timeline semaphores via a VkSemaphoreTypeCreateInfo on pNext; forward the type and
        // initial value so the host creates a real timeline semaphore (otherwise counter/signal/wait fail).
        if (pCreateInfo)
        {
            for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
            {
                if (next->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
                {
                    const auto* type_info = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(next);
                    request.semaphore_type = static_cast<uint32_t>(type_info->semaphoreType);
                    request.initial_value = type_info->initialValue;
                    break;
                }
            }
        }

        gb::create_semaphore_response response{};
        if (!bridge_call(gb::ioctl_create_semaphore, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pSemaphore = to_handle<VkSemaphore>(response.semaphore);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetSemaphoreCounterValue(VkDevice device, VkSemaphore semaphore,
                                                                                    uint64_t* pValue)
    {
        gb::get_semaphore_counter_value_request request{};
        request.device = to_object_id(device);
        request.semaphore = to_object_id(semaphore);

        gb::get_semaphore_counter_value_response response{};
        if (!bridge_call(gb::ioctl_get_semaphore_counter_value, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (pValue)
        {
            *pValue = response.value;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkSignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* pSignalInfo)
    {
        if (!pSignalInfo)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        gb::signal_semaphore_request request{};
        request.device = to_object_id(device);
        request.semaphore = to_object_id(pSignalInfo->semaphore);
        request.value = pSignalInfo->value;

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_signal_semaphore, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* pWaitInfo,
                                                                          uint64_t timeout)
    {
        if (!pWaitInfo)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const uint32_t count = pWaitInfo->semaphoreCount;
        std::vector<uint8_t> message(sizeof(gb::wait_semaphores_request) + static_cast<size_t>(count) * sizeof(gb::wait_semaphore_entry));
        auto* header = reinterpret_cast<gb::wait_semaphores_request*>(message.data());
        header->device = to_object_id(device);
        header->flags = pWaitInfo->flags;
        header->semaphore_count = count;
        header->timeout = timeout;
        auto* entries = reinterpret_cast<gb::wait_semaphore_entry*>(message.data() + sizeof(gb::wait_semaphores_request));
        for (uint32_t i = 0; i < count; ++i)
        {
            entries[i].semaphore = to_object_id(pWaitInfo->pSemaphores[i]);
            entries[i].value = pWaitInfo->pValues[i];
        }

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_wait_semaphores, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkDeviceAddress VKAPI_CALL vkGetBufferDeviceAddress(VkDevice device,
                                                                                         const VkBufferDeviceAddressInfo* pInfo)
    {
        if (!pInfo)
        {
            return 0;
        }
        gb::get_buffer_device_address_request request{};
        request.device = to_object_id(device);
        request.buffer = to_object_id(pInfo->buffer);

        gb::get_buffer_device_address_response response{};
        if (!bridge_call(gb::ioctl_get_buffer_device_address, &request, sizeof(request), &response, sizeof(response)))
        {
            return 0;
        }
        return response.address;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroySemaphore(VkDevice device, VkSemaphore semaphore,
                                                                        const VkAllocationCallbacks*)
    {
        if (!semaphore)
        {
            return;
        }
        gb::destroy_semaphore_request request{};
        request.device = to_object_id(device);
        request.semaphore = to_object_id(semaphore);
        bridge_call(gb::ioctl_destroy_semaphore, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkResetFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences)
    {
        for (uint32_t i = 0; i < fenceCount; ++i)
        {
            gb::reset_fence_request request{};
            request.device = to_object_id(device);
            request.fence = to_object_id(pFences[i]);

            gb::result_response response{};
            if (!bridge_call(gb::ioctl_reset_fence, &request, sizeof(request), &response, sizeof(response)) ||
                response.vk_result != VK_SUCCESS)
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetFenceStatus(VkDevice, VkFence fence)
    {
        gb::get_fence_status_request request{};
        request.fence = to_object_id(fence);

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_get_fence_status, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits,
                                                                       VkFence fence)
    {
        VkSubmitInfo empty_submit{};
        if (submitCount == 0)
        {
            if (!fence)
            {
                return VK_SUCCESS;
            }
            empty_submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            pSubmits = &empty_submit;
            submitCount = 1;
        }

        for (uint32_t s = 0; s < submitCount; ++s)
        {
            const VkSubmitInfo& si = pSubmits[s];
            const VkTimelineSemaphoreSubmitInfo* timeline_info = nullptr;
            for (const auto* pnext = static_cast<const VkBaseInStructure*>(si.pNext); pnext; pnext = pnext->pNext)
            {
                if (pnext->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)
                {
                    timeline_info = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(pnext);
                    break;
                }
            }

            const uint32_t wait_count = si.waitSemaphoreCount;
            const uint32_t command_buffer_count = si.commandBufferCount;
            const uint32_t signal_count = si.signalSemaphoreCount;
            size_t message_size = sizeof(gb::queue_submit_request);
            const auto add_array_size = [&](size_t count, size_t item_size) {
                if (count > (MAXDWORD - message_size) / item_size)
                {
                    return false;
                }
                message_size += count * item_size;
                return true;
            };
            if (!add_array_size(wait_count, sizeof(gb::submit_semaphore_entry)) ||
                !add_array_size(command_buffer_count, sizeof(uint64_t)) ||
                !add_array_size(signal_count, sizeof(gb::submit_semaphore_entry)))
            {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            std::vector<uint8_t> message(message_size);
            auto* header = reinterpret_cast<gb::queue_submit_request*>(message.data());
            header->queue = to_object_id(queue);
            header->fence = (s + 1 == submitCount) ? to_object_id(fence) : gb::null_object;
            header->wait_count = wait_count;
            header->command_buffer_count = command_buffer_count;
            header->signal_count = signal_count;
            header->has_timeline_info = timeline_info != nullptr;

            size_t offset = sizeof(*header);
            auto* waits = reinterpret_cast<gb::submit_semaphore_entry*>(message.data() + offset);
            for (uint32_t i = 0; i < wait_count; ++i)
            {
                waits[i] = {.semaphore = to_object_id(si.pWaitSemaphores[i]),
                            .stage_mask = si.pWaitDstStageMask[i],
                            .reserved = 0,
                            .value = timeline_info && timeline_info->pWaitSemaphoreValues && i < timeline_info->waitSemaphoreValueCount
                                         ? timeline_info->pWaitSemaphoreValues[i]
                                         : 0};
            }
            offset += static_cast<size_t>(wait_count) * sizeof(gb::submit_semaphore_entry);

            auto* command_buffers = reinterpret_cast<uint64_t*>(message.data() + offset);
            for (uint32_t i = 0; i < command_buffer_count; ++i)
            {
                command_buffers[i] = to_object_id(si.pCommandBuffers[i]);
            }
            offset += static_cast<size_t>(command_buffer_count) * sizeof(uint64_t);

            auto* signals = reinterpret_cast<gb::submit_semaphore_entry*>(message.data() + offset);
            for (uint32_t i = 0; i < signal_count; ++i)
            {
                signals[i] = {.semaphore = to_object_id(si.pSignalSemaphores[i]),
                              .stage_mask = 0,
                              .reserved = 0,
                              .value =
                                  timeline_info && timeline_info->pSignalSemaphoreValues && i < timeline_info->signalSemaphoreValueCount
                                      ? timeline_info->pSignalSemaphoreValues[i]
                                      : 0};
            }

            gb::result_response response{};
            if (!bridge_call(gb::ioctl_queue_submit, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)) ||
                response.vk_result != VK_SUCCESS)
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        return ring_error();
    }

    // synchronization2 submit: DXVK uses this for queue submission. Marshal each VkSubmitInfo2 (wait
    // semaphores, command buffers, signal semaphores) and forward to the host's real vkQueueSubmit2,
    // which has the real timeline semaphores. The fence is attached to the final submission.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit2(VkQueue queue, uint32_t submitCount, const VkSubmitInfo2* pSubmits,
                                                                        VkFence fence)
    {
        if (submitCount == 0)
        {
            VkSubmitInfo2 empty{};
            empty.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            pSubmits = &empty;
            submitCount = fence ? 1 : 0;
        }

        for (uint32_t s = 0; s < submitCount; ++s)
        {
            const VkSubmitInfo2& si = pSubmits[s];
            const uint32_t wait_count = si.waitSemaphoreInfoCount;
            const uint32_t cmd_count = si.commandBufferInfoCount;
            const uint32_t signal_count = si.signalSemaphoreInfoCount;

            std::vector<uint8_t> message(sizeof(gb::queue_submit2_request) +
                                         static_cast<size_t>(wait_count + signal_count) * sizeof(gb::submit2_semaphore_entry) +
                                         static_cast<size_t>(cmd_count) * sizeof(uint64_t));
            auto* header = reinterpret_cast<gb::queue_submit2_request*>(message.data());
            header->queue = to_object_id(queue);
            header->fence = (s + 1 == submitCount) ? to_object_id(fence) : gb::null_object;
            header->wait_count = wait_count;
            header->command_buffer_count = cmd_count;
            header->signal_count = signal_count;
            header->reserved = 0;

            size_t offset = sizeof(*header);
            auto* waits = reinterpret_cast<gb::submit2_semaphore_entry*>(message.data() + offset);
            for (uint32_t i = 0; i < wait_count; ++i)
            {
                waits[i] = {.semaphore = to_object_id(si.pWaitSemaphoreInfos[i].semaphore),
                            .value = si.pWaitSemaphoreInfos[i].value,
                            .stage_mask = si.pWaitSemaphoreInfos[i].stageMask};
            }
            offset += static_cast<size_t>(wait_count) * sizeof(gb::submit2_semaphore_entry);

            auto* cmds = reinterpret_cast<uint64_t*>(message.data() + offset);
            for (uint32_t i = 0; i < cmd_count; ++i)
            {
                cmds[i] = to_object_id(si.pCommandBufferInfos[i].commandBuffer);
            }
            offset += static_cast<size_t>(cmd_count) * sizeof(uint64_t);

            auto* signals = reinterpret_cast<gb::submit2_semaphore_entry*>(message.data() + offset);
            for (uint32_t i = 0; i < signal_count; ++i)
            {
                signals[i] = {.semaphore = to_object_id(si.pSignalSemaphoreInfos[i].semaphore),
                              .value = si.pSignalSemaphoreInfos[i].value,
                              .stage_mask = si.pSignalSemaphoreInfos[i].stageMask};
            }

            gb::result_response response{};
            if (!bridge_call(gb::ioctl_queue_submit2, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)) ||
                response.vk_result != VK_SUCCESS)
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        return ring_error();
    }

    // Poll-and-yield: the host endpoint only ever does a non-blocking vkGetFenceStatus, so the host
    // thread is never blocked on the GPU. We spin here, yielding to the emulator between polls, until
    // the fence(s) signal or the timeout elapses. The real GPU makes progress independently of the
    // emulator thread, so the fence eventually signals.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences,
                                                                         VkBool32 waitAll, uint64_t timeout)
    {
        const ULONGLONG start = GetTickCount64();
        const ULONGLONG timeout_ms = (timeout == UINT64_MAX) ? UINT64_MAX : (timeout / 1000000ULL);

        for (;;)
        {
            uint32_t signaled = 0;
            for (uint32_t i = 0; i < fenceCount; ++i)
            {
                if (vkGetFenceStatus(device, pFences[i]) == VK_SUCCESS)
                {
                    ++signaled;
                }
            }

            if (waitAll ? (signaled == fenceCount) : (signaled > 0))
            {
                return VK_SUCCESS;
            }

            if (timeout_ms != UINT64_MAX && (GetTickCount64() - start) >= timeout_ms)
            {
                return VK_TIMEOUT;
            }

            SwitchToThread();
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL
    vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties* pMemoryProperties)
    {
        if (!pMemoryProperties)
        {
            return;
        }
        *pMemoryProperties = {};

        gb::get_physical_device_memory_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        bridge_call(gb::ioctl_get_physical_device_memory_properties, &request, sizeof(request), pMemoryProperties,
                    sizeof(*pMemoryProperties));
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo,
                                                                          const VkAllocationCallbacks*, VkDeviceMemory* pMemory)
    {
        gb::allocate_memory_request request{};
        request.device = to_object_id(device);
        request.size = pAllocateInfo->allocationSize;
        request.memory_type_index = pAllocateInfo->memoryTypeIndex;
        for (const auto* next = static_cast<const VkBaseInStructure*>(pAllocateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO)
            {
                const auto* flags = reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(next);
                request.flags = flags->flags;
                request.device_mask = flags->deviceMask;
                break;
            }
        }

        gb::allocate_memory_response response{};
        if (!bridge_call(gb::ioctl_allocate_memory, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        {
            const std::lock_guard lock(g_memory_state_mutex);
            memory_sizes()[response.memory] = pAllocateInfo->allocationSize;
        }
        *pMemory = to_handle<VkDeviceMemory>(response.memory);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks*)
    {
        if (!memory)
        {
            return;
        }
        const gb::object_id mem_id = to_object_id(memory);

        gb::free_memory_request request{};
        request.device = to_object_id(device);
        request.memory = mem_id;
        bridge_call(gb::ioctl_free_memory, &request, sizeof(request), nullptr, 0);

        const std::lock_guard lock(g_memory_state_mutex);
        memory_sizes().erase(mem_id);
        mapped_ranges().erase(mem_id);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
                                                                     VkDeviceSize size, VkMemoryMapFlags, void** ppData)
    {
        const gb::object_id mem_id = to_object_id(memory);

        uint64_t actual = size;
        if (size == VK_WHOLE_SIZE)
        {
            const std::lock_guard lock(g_memory_state_mutex);
            const auto it = memory_sizes().find(mem_id);
            const uint64_t total = (it != memory_sizes().end()) ? it->second : 0;
            actual = (total > offset) ? (total - offset) : 0;
        }

        // Prefer aliasing the host mapping straight into the guest address space (coherent, no copy). The
        // bridge returns guest_address = 0 when that is not possible, in which case we fall back to staging.
        if (actual > 0)
        {
            gb::map_memory_direct_request request{};
            request.device = to_object_id(device);
            request.memory = mem_id;
            request.offset = offset;
            request.size = actual;

            gb::map_memory_direct_response response{};
            if (bridge_call(gb::ioctl_map_memory_direct, &request, sizeof(request), &response, sizeof(response)) &&
                response.vk_result == VK_SUCCESS && response.guest_address != 0)
            {
                const std::lock_guard lock(g_memory_state_mutex);
                direct_mapped().insert(mem_id);
                *ppData = reinterpret_cast<void*>(static_cast<uintptr_t>(response.guest_address));
                return VK_SUCCESS;
            }
        }

        mapped_range range{};
        range.offset = offset;
        range.size = actual;
        range.staging.resize(static_cast<size_t>(actual));

        if (actual > 0)
        {
            gb::download_memory_request request{};
            request.device = to_object_id(device);
            request.memory = mem_id;
            request.offset = offset;
            request.size = actual;
            if (!bridge_call(gb::ioctl_download_memory, &request, sizeof(request), range.staging.data(),
                             static_cast<DWORD>(range.staging.size())))
            {
                return VK_ERROR_MEMORY_MAP_FAILED;
            }
        }

        const std::lock_guard lock(g_memory_state_mutex);
        auto& stored = (mapped_ranges()[mem_id] = std::move(range));
        *ppData = stored.staging.data();
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
    {
        const gb::object_id mem_id = to_object_id(memory);

        const auto was_direct = [&] {
            const std::lock_guard lock(g_memory_state_mutex);
            return direct_mapped().erase(mem_id) != 0;
        }();
        if (was_direct)
        {
            gb::unmap_memory_direct_request request{};
            request.device = to_object_id(device);
            request.memory = mem_id;
            bridge_call(gb::ioctl_unmap_memory_direct, &request, sizeof(request), nullptr, 0);
            return;
        }

        auto node = [&] {
            const std::lock_guard lock(g_memory_state_mutex);
            return mapped_ranges().extract(mem_id);
        }();
        if (node.empty())
        {
            return;
        }

        const auto& range = node.mapped();
        if (range.size > 0)
        {
            std::vector<uint8_t> message(sizeof(gb::upload_memory_request) + range.staging.size());
            gb::upload_memory_request header{};
            header.device = to_object_id(device);
            header.memory = mem_id;
            header.offset = range.offset;
            header.size = range.size;
            std::memcpy(message.data(), &header, sizeof(header));
            std::memcpy(message.data() + sizeof(header), range.staging.data(), range.staging.size());

            gb::result_response response{};
            bridge_call(gb::ioctl_upload_memory, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response));
        }
    }

    // The bridge models a map as a private staging copy synced by download (map) / upload (unmap). DXVK may
    // instead keep a persistent mapping and explicitly flush, so honor flush by re-uploading the flushed part of
    // the staging copy and invalidate by re-downloading it. (Host-coherent memory makes these no-ops on a real driver.)
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkFlushMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
                                                                                   const VkMappedMemoryRange* pMemoryRanges)
    {
        for (uint32_t i = 0; i < memoryRangeCount; ++i)
        {
            const gb::object_id mem_id = to_object_id(pMemoryRanges[i].memory);
            if (is_direct_mapped(mem_id))
            {
                gb::mapped_memory_range_request request{};
                request.device = to_object_id(device);
                request.memory = mem_id;
                request.offset = pMemoryRanges[i].offset;
                request.size = pMemoryRanges[i].size;

                gb::result_response response{};
                if (!bridge_call(gb::ioctl_flush_mapped_memory_direct, &request, sizeof(request), &response, sizeof(response)))
                {
                    return VK_ERROR_DEVICE_LOST;
                }
                if (response.vk_result != VK_SUCCESS)
                {
                    return static_cast<VkResult>(response.vk_result);
                }
                continue;
            }

            const auto* const staged = find_mapped_range(mem_id);
            const auto span = staged ? find_staged_span(*staged, pMemoryRanges[i]) : std::nullopt;
            if (!span)
            {
                continue;
            }

            std::vector<uint8_t> message(sizeof(gb::upload_memory_request) + span->size);
            gb::upload_memory_request header{};
            header.device = to_object_id(device);
            header.memory = mem_id;
            header.offset = span->memory_offset;
            header.size = span->size;
            std::memcpy(message.data(), &header, sizeof(header));
            std::memcpy(message.data() + sizeof(header), staged->staging.data() + span->staging_offset, span->size);

            gb::result_response response{};
            bridge_call(gb::ioctl_upload_memory, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response));
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkInvalidateMappedMemoryRanges(VkDevice device, uint32_t memoryRangeCount,
                                                                                        const VkMappedMemoryRange* pMemoryRanges)
    {
        for (uint32_t i = 0; i < memoryRangeCount; ++i)
        {
            const gb::object_id mem_id = to_object_id(pMemoryRanges[i].memory);
            if (is_direct_mapped(mem_id))
            {
                gb::mapped_memory_range_request request{};
                request.device = to_object_id(device);
                request.memory = mem_id;
                request.offset = pMemoryRanges[i].offset;
                request.size = pMemoryRanges[i].size;

                gb::result_response response{};
                if (!bridge_call(gb::ioctl_invalidate_mapped_memory_direct, &request, sizeof(request), &response, sizeof(response)))
                {
                    return VK_ERROR_DEVICE_LOST;
                }
                if (response.vk_result != VK_SUCCESS)
                {
                    return static_cast<VkResult>(response.vk_result);
                }
                continue;
            }

            auto* const staged = find_mapped_range(mem_id);
            const auto span = staged ? find_staged_span(*staged, pMemoryRanges[i]) : std::nullopt;
            if (!span)
            {
                continue;
            }

            gb::download_memory_request request{};
            request.device = to_object_id(device);
            request.memory = mem_id;
            request.offset = span->memory_offset;
            request.size = span->size;
            bridge_call(gb::ioctl_download_memory, &request, sizeof(request), staged->staging.data() + span->staging_offset,
                        static_cast<DWORD>(span->size));
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* pCreateInfo,
                                                                        const VkAllocationCallbacks*, VkBuffer* pBuffer)
    {
        gb::create_buffer_request request{};
        request.device = to_object_id(device);
        request.size = pCreateInfo->size;
        request.usage = pCreateInfo->usage;

        gb::create_buffer_response response{};
        if (!bridge_call(gb::ioctl_create_buffer, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pBuffer = to_handle<VkBuffer>(response.buffer);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks*)
    {
        if (!buffer)
        {
            return;
        }
        gb::destroy_buffer_request request{};
        request.device = to_object_id(device);
        request.buffer = to_object_id(buffer);
        bridge_call(gb::ioctl_destroy_buffer, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateBufferView(VkDevice device, const VkBufferViewCreateInfo* pCreateInfo,
                                                                            const VkAllocationCallbacks*, VkBufferView* pView)
    {
        gb::create_buffer_view_request request{};
        request.device = to_object_id(device);
        request.buffer = to_object_id(pCreateInfo->buffer);
        request.format = static_cast<uint32_t>(pCreateInfo->format);
        request.offset = pCreateInfo->offset;
        request.range = pCreateInfo->range;
        if (const auto* usage =
                find_in_chain<VkBufferUsageFlags2CreateInfoKHR>(pCreateInfo->pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR))
        {
            request.usage = usage->usage;
        }

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_buffer_view, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pView = to_handle<VkBufferView>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyBufferView(VkDevice device, VkBufferView bufferView,
                                                                         const VkAllocationCallbacks*)
    {
        if (!bufferView)
        {
            return;
        }
        gb::device_child_request request{};
        request.device = to_object_id(device);
        request.object = to_object_id(bufferView);
        if (!queue_in_ring(gb::command::destroy_buffer_view, &request, sizeof(request)))
        {
            bridge_call(gb::ioctl_destroy_buffer_view, &request, sizeof(request), nullptr, 0);
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo* pCreateInfo,
                                                                           const VkAllocationCallbacks*, VkQueryPool* pQueryPool)
    {
        gb::create_query_pool_request request{};
        request.device = to_object_id(device);
        request.query_type = static_cast<uint32_t>(pCreateInfo->queryType);
        request.query_count = pCreateInfo->queryCount;
        request.pipeline_statistics = static_cast<uint32_t>(pCreateInfo->pipelineStatistics);

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_query_pool, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pQueryPool = to_handle<VkQueryPool>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyQueryPool(VkDevice device, VkQueryPool queryPool,
                                                                        const VkAllocationCallbacks*)
    {
        if (!queryPool)
        {
            return;
        }
        gb::device_child_request request{};
        request.device = to_object_id(device);
        request.object = to_object_id(queryPool);
        bridge_call(gb::ioctl_destroy_query_pool, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                                                                      uint32_t queryCount)
    {
        gb::reset_query_pool_request request{};
        request.device = to_object_id(device);
        request.query_pool = to_object_id(queryPool);
        request.first_query = firstQuery;
        request.query_count = queryCount;

        if (queue_in_ring(gb::command::reset_query_pool, &request, sizeof(request)))
        {
            return;
        }

        gb::result_response response{};
        bridge_call(gb::ioctl_reset_query_pool, &request, sizeof(request), &response, sizeof(response));
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetQueryPoolResults(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery,
                                                                               uint32_t queryCount, size_t dataSize, void* pData,
                                                                               VkDeviceSize stride, VkQueryResultFlags flags)
    {
        gb::get_query_pool_results_request request{};
        request.device = to_object_id(device);
        request.query_pool = to_object_id(queryPool);
        request.first_query = firstQuery;
        request.query_count = queryCount;
        request.data_size = static_cast<uint32_t>(dataSize);
        request.stride = static_cast<uint32_t>(stride);
        request.flags = static_cast<uint32_t>(flags);

        std::vector<uint8_t> out(sizeof(gb::get_query_pool_results_response) + dataSize);
        if (!bridge_call(gb::ioctl_get_query_pool_results, &request, sizeof(request), out.data(), static_cast<DWORD>(out.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::get_query_pool_results_response response{};
        std::memcpy(&response, out.data(), sizeof(response));
        if (pData && dataSize > 0 && response.data_size > 0)
        {
            std::memcpy(pData, out.data() + sizeof(response), std::min<size_t>(dataSize, response.data_size));
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                                                                         uint32_t firstQuery, uint32_t queryCount)
    {
        gb::cmd_reset_query_pool_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.first_query = firstQuery;
        request.query_count = queryCount;
        record_command(request.command_buffer, gb::command::cmd_reset_query_pool, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query,
                                                                     VkQueryControlFlags flags)
    {
        gb::cmd_begin_query_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.query = query;
        request.flags = static_cast<uint32_t>(flags);
        record_command(request.command_buffer, gb::command::cmd_begin_query, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query)
    {
        gb::cmd_end_query_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.query = query;
        record_command(request.command_buffer, gb::command::cmd_end_query, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                                                                               uint32_t query, VkQueryControlFlags flags, uint32_t index)
    {
        gb::cmd_begin_query_indexed_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.query = query;
        request.flags = static_cast<uint32_t>(flags);
        request.index = index;
        record_command(request.command_buffer, gb::command::cmd_begin_query_indexed, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndQueryIndexedEXT(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                                                                             uint32_t query, uint32_t index)
    {
        gb::cmd_end_query_indexed_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.query = query;
        request.index = index;
        record_command(request.command_buffer, gb::command::cmd_end_query_indexed, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindTransformFeedbackBuffersEXT(VkCommandBuffer commandBuffer,
                                                                                          uint32_t firstBinding, uint32_t bindingCount,
                                                                                          const VkBuffer* pBuffers,
                                                                                          const VkDeviceSize* pOffsets,
                                                                                          const VkDeviceSize* pSizes)
    {
        gb::cmd_bind_transform_feedback_buffers_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.first_binding = firstBinding;
        request.binding_count = bindingCount;

        std::vector<uint8_t> message(sizeof(request) + static_cast<size_t>(bindingCount) * sizeof(gb::transform_feedback_buffer_binding));
        std::memcpy(message.data(), &request, sizeof(request));
        size_t cursor = sizeof(request);
        for (uint32_t i = 0; i < bindingCount; ++i)
        {
            const gb::transform_feedback_buffer_binding binding{
                .buffer = to_object_id(pBuffers[i]), .offset = pOffsets[i], .size = pSizes ? pSizes[i] : VK_WHOLE_SIZE};
            std::memcpy(message.data() + cursor, &binding, sizeof(binding));
            cursor += sizeof(binding);
        }
        record_command(request.command_buffer, gb::command::cmd_bind_transform_feedback_buffers, message.data(), message.size());
    }

    static void record_transform_feedback_command(gb::command command, VkCommandBuffer commandBuffer, uint32_t firstCounterBuffer,
                                                  uint32_t counterBufferCount, const VkBuffer* pCounterBuffers,
                                                  const VkDeviceSize* pCounterBufferOffsets)
    {
        gb::cmd_transform_feedback_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.first_counter_buffer = firstCounterBuffer;
        request.counter_buffer_count = counterBufferCount;
        request.has_counter_buffers = pCounterBuffers ? 1u : 0u;
        request.has_counter_buffer_offsets = pCounterBufferOffsets ? 1u : 0u;

        std::vector<uint8_t> message(sizeof(request) +
                                     static_cast<size_t>(counterBufferCount) * sizeof(gb::transform_feedback_counter_buffer));
        std::memcpy(message.data(), &request, sizeof(request));
        size_t cursor = sizeof(request);
        for (uint32_t i = 0; i < counterBufferCount; ++i)
        {
            const gb::transform_feedback_counter_buffer counter{.buffer =
                                                                    pCounterBuffers ? to_object_id(pCounterBuffers[i]) : gb::null_object,
                                                                .offset = pCounterBufferOffsets ? pCounterBufferOffsets[i] : 0};
            std::memcpy(message.data() + cursor, &counter, sizeof(counter));
            cursor += sizeof(counter);
        }
        record_command(request.command_buffer, command, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginTransformFeedbackEXT(VkCommandBuffer commandBuffer,
                                                                                    uint32_t firstCounterBuffer,
                                                                                    uint32_t counterBufferCount,
                                                                                    const VkBuffer* pCounterBuffers,
                                                                                    const VkDeviceSize* pCounterBufferOffsets)
    {
        record_transform_feedback_command(gb::command::cmd_begin_transform_feedback, commandBuffer, firstCounterBuffer, counterBufferCount,
                                          pCounterBuffers, pCounterBufferOffsets);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndTransformFeedbackEXT(VkCommandBuffer commandBuffer,
                                                                                  uint32_t firstCounterBuffer, uint32_t counterBufferCount,
                                                                                  const VkBuffer* pCounterBuffers,
                                                                                  const VkDeviceSize* pCounterBufferOffsets)
    {
        record_transform_feedback_command(gb::command::cmd_end_transform_feedback, commandBuffer, firstCounterBuffer, counterBufferCount,
                                          pCounterBuffers, pCounterBufferOffsets);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirectByteCountEXT(VkCommandBuffer commandBuffer, uint32_t instanceCount,
                                                                                   uint32_t firstInstance, VkBuffer counterBuffer,
                                                                                   VkDeviceSize counterBufferOffset, uint32_t counterOffset,
                                                                                   uint32_t vertexStride)
    {
        gb::cmd_draw_indirect_byte_count_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.counter_buffer = to_object_id(counterBuffer);
        request.counter_buffer_offset = counterBufferOffset;
        request.counter_offset = counterOffset;
        request.vertex_stride = vertexStride;
        request.instance_count = instanceCount;
        request.first_instance = firstInstance;
        record_command(request.command_buffer, gb::command::cmd_draw_indirect_byte_count, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp(VkCommandBuffer commandBuffer,
                                                                         VkPipelineStageFlagBits pipelineStage, VkQueryPool queryPool,
                                                                         uint32_t query)
    {
        gb::cmd_write_timestamp_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.query = query;
        request.pipeline_stage = static_cast<uint32_t>(pipelineStage);
        record_command(request.command_buffer, gb::command::cmd_write_timestamp, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyQueryPoolResults(VkCommandBuffer commandBuffer, VkQueryPool queryPool,
                                                                               uint32_t firstQuery, uint32_t queryCount, VkBuffer dstBuffer,
                                                                               VkDeviceSize dstOffset, VkDeviceSize stride,
                                                                               VkQueryResultFlags flags)
    {
        gb::cmd_copy_query_pool_results_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.first_query = firstQuery;
        request.query_count = queryCount;
        request.destination_buffer = to_object_id(dstBuffer);
        request.destination_offset = dstOffset;
        request.stride = stride;
        request.flags = static_cast<uint32_t>(flags);
        record_command(request.command_buffer, gb::command::cmd_copy_query_pool_results, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp2(VkCommandBuffer commandBuffer,
                                                                          VkPipelineStageFlags2 pipelineStage, VkQueryPool queryPool,
                                                                          uint32_t query)
    {
        gb::cmd_write_timestamp2_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.query_pool = to_object_id(queryPool);
        request.query = query;
        request.pipeline_stage = static_cast<uint64_t>(pipelineStage);
        record_command(request.command_buffer, gb::command::cmd_write_timestamp2, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdWriteTimestamp2KHR(VkCommandBuffer commandBuffer,
                                                                             VkPipelineStageFlags2 pipelineStage, VkQueryPool queryPool,
                                                                             uint32_t query)
    {
        vkCmdWriteTimestamp2(commandBuffer, pipelineStage, queryPool, query);
    }

    // --- Extended-dynamic-state setters: record into the command stream, replayed on the host. ---

    static void record_set_dynamic_u32(VkCommandBuffer commandBuffer, gb::dynamic_state_u32 state, uint32_t value)
    {
        gb::cmd_set_dynamic_u32_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.state = static_cast<uint32_t>(state);
        request.value = value;
        record_command(request.command_buffer, gb::command::cmd_set_dynamic_u32, &request, sizeof(request));
    }

    static void record_set_stencil(VkCommandBuffer commandBuffer, gb::stencil_dynamic_state which, VkStencilFaceFlags faceMask,
                                   uint32_t value)
    {
        gb::cmd_set_stencil_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.which = static_cast<uint32_t>(which);
        request.face_mask = static_cast<uint32_t>(faceMask);
        request.value = value;
        record_command(request.command_buffer, gb::command::cmd_set_stencil, &request, sizeof(request));
    }

    static void record_set_viewport(VkCommandBuffer commandBuffer, uint32_t first, uint32_t count, const VkViewport* pViewports,
                                    bool with_count)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_set_viewport_request) + static_cast<size_t>(count) * sizeof(gb::viewport_entry));
        gb::cmd_set_viewport_request header{};
        header.command_buffer = command_buffer;
        header.first = first;
        header.count = count;
        header.with_count = with_count ? 1u : 0u;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < count; ++i)
        {
            const gb::viewport_entry entry{
                .x = pViewports[i].x,
                .y = pViewports[i].y,
                .width = pViewports[i].width,
                .height = pViewports[i].height,
                .min_depth = pViewports[i].minDepth,
                .max_depth = pViewports[i].maxDepth,
            };
            std::memcpy(message.data() + sizeof(header) + static_cast<size_t>(i) * sizeof(entry), &entry, sizeof(entry));
        }
        record_command(command_buffer, gb::command::cmd_set_viewport, message.data(), message.size());
    }

    static void record_set_scissor(VkCommandBuffer commandBuffer, uint32_t first, uint32_t count, const VkRect2D* pScissors,
                                   bool with_count)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_set_scissor_request) + static_cast<size_t>(count) * sizeof(gb::scissor_entry));
        gb::cmd_set_scissor_request header{};
        header.command_buffer = command_buffer;
        header.first = first;
        header.count = count;
        header.with_count = with_count ? 1u : 0u;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < count; ++i)
        {
            const gb::scissor_entry entry{
                .offset_x = pScissors[i].offset.x,
                .offset_y = pScissors[i].offset.y,
                .width = pScissors[i].extent.width,
                .height = pScissors[i].extent.height,
            };
            std::memcpy(message.data() + sizeof(header) + static_cast<size_t>(i) * sizeof(entry), &entry, sizeof(entry));
        }
        record_command(command_buffer, gb::command::cmd_set_scissor, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetViewport(VkCommandBuffer commandBuffer, uint32_t firstViewport,
                                                                      uint32_t viewportCount, const VkViewport* pViewports)
    {
        record_set_viewport(commandBuffer, firstViewport, viewportCount, pViewports, false);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetViewportWithCount(VkCommandBuffer commandBuffer, uint32_t viewportCount,
                                                                               const VkViewport* pViewports)
    {
        record_set_viewport(commandBuffer, 0, viewportCount, pViewports, true);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetScissor(VkCommandBuffer commandBuffer, uint32_t firstScissor,
                                                                     uint32_t scissorCount, const VkRect2D* pScissors)
    {
        record_set_scissor(commandBuffer, firstScissor, scissorCount, pScissors, false);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetScissorWithCount(VkCommandBuffer commandBuffer, uint32_t scissorCount,
                                                                              const VkRect2D* pScissors)
    {
        record_set_scissor(commandBuffer, 0, scissorCount, pScissors, true);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBias(VkCommandBuffer commandBuffer, float depthBiasConstantFactor,
                                                                       float depthBiasClamp, float depthBiasSlopeFactor)
    {
        gb::cmd_set_depth_bias_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.constant_factor = depthBiasConstantFactor;
        request.clamp = depthBiasClamp;
        request.slope_factor = depthBiasSlopeFactor;
        record_command(request.command_buffer, gb::command::cmd_set_depth_bias, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4])
    {
        gb::cmd_set_blend_constants_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.constants[0] = blendConstants[0];
        request.constants[1] = blendConstants[1];
        request.constants[2] = blendConstants[2];
        request.constants[3] = blendConstants[3];
        record_command(request.command_buffer, gb::command::cmd_set_blend_constants, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBounds(VkCommandBuffer commandBuffer, float minDepthBounds,
                                                                         float maxDepthBounds)
    {
        gb::cmd_set_depth_bounds_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.min_depth_bounds = minDepthBounds;
        request.max_depth_bounds = maxDepthBounds;
        record_command(request.command_buffer, gb::command::cmd_set_depth_bounds, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth)
    {
        gb::cmd_set_line_width_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.line_width = lineWidth;
        record_command(request.command_buffer, gb::command::cmd_set_line_width, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilCompareMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask,
                                                                                uint32_t compareMask)
    {
        record_set_stencil(commandBuffer, gb::stencil_dynamic_state::compare_mask, faceMask, compareMask);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilWriteMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask,
                                                                              uint32_t writeMask)
    {
        record_set_stencil(commandBuffer, gb::stencil_dynamic_state::write_mask, faceMask, writeMask);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilReference(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask,
                                                                              uint32_t reference)
    {
        record_set_stencil(commandBuffer, gb::stencil_dynamic_state::reference, faceMask, reference);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilOp(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask,
                                                                       VkStencilOp failOp, VkStencilOp passOp, VkStencilOp depthFailOp,
                                                                       VkCompareOp compareOp)
    {
        gb::cmd_set_stencil_op_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.face_mask = static_cast<uint32_t>(faceMask);
        request.fail_op = static_cast<uint32_t>(failOp);
        request.pass_op = static_cast<uint32_t>(passOp);
        request.depth_fail_op = static_cast<uint32_t>(depthFailOp);
        request.compare_op = static_cast<uint32_t>(compareOp);
        record_command(request.command_buffer, gb::command::cmd_set_stencil_op, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetCullMode(VkCommandBuffer commandBuffer, VkCullModeFlags cullMode)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::cull_mode, static_cast<uint32_t>(cullMode));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetFrontFace(VkCommandBuffer commandBuffer, VkFrontFace frontFace)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::front_face, static_cast<uint32_t>(frontFace));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetPrimitiveTopology(VkCommandBuffer commandBuffer,
                                                                               VkPrimitiveTopology primitiveTopology)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::primitive_topology, static_cast<uint32_t>(primitiveTopology));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthTestEnable(VkCommandBuffer commandBuffer, VkBool32 depthTestEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_test_enable, depthTestEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthWriteEnable(VkCommandBuffer commandBuffer, VkBool32 depthWriteEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_write_enable, depthWriteEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthCompareOp(VkCommandBuffer commandBuffer, VkCompareOp depthCompareOp)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_compare_op, static_cast<uint32_t>(depthCompareOp));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBoundsTestEnable(VkCommandBuffer commandBuffer,
                                                                                   VkBool32 depthBoundsTestEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_bounds_test_enable, depthBoundsTestEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthClipEnableEXT(VkCommandBuffer commandBuffer, VkBool32 depthClipEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_clip_enable, depthClipEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthClipNegativeOneToOneEXT(VkCommandBuffer commandBuffer,
                                                                                          VkBool32 negativeOneToOne)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_clip_negative_one_to_one, negativeOneToOne);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetAlphaToCoverageEnableEXT(VkCommandBuffer commandBuffer,
                                                                                      VkBool32 alphaToCoverageEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::alpha_to_coverage_enable, alphaToCoverageEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetRasterizationSamplesEXT(VkCommandBuffer commandBuffer,
                                                                                     VkSampleCountFlagBits rasterizationSamples)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::rasterization_samples, static_cast<uint32_t>(rasterizationSamples));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetLineRasterizationModeEXT(VkCommandBuffer commandBuffer,
                                                                                      VkLineRasterizationModeEXT lineRasterizationMode)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::line_rasterization_mode, static_cast<uint32_t>(lineRasterizationMode));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetSampleMaskEXT(VkCommandBuffer commandBuffer, VkSampleCountFlagBits samples,
                                                                           const VkSampleMask* pSampleMask)
    {
        gb::cmd_set_sample_mask_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.samples = static_cast<uint32_t>(samples);
        const size_t words = std::min<size_t>((request.samples + 31u) / 32u, request.mask.size());
        std::copy_n(pSampleMask, words, request.mask.begin());
        record_command(request.command_buffer, gb::command::cmd_set_sample_mask, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetStencilTestEnable(VkCommandBuffer commandBuffer, VkBool32 stencilTestEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::stencil_test_enable, stencilTestEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetRasterizerDiscardEnable(VkCommandBuffer commandBuffer,
                                                                                     VkBool32 rasterizerDiscardEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::rasterizer_discard_enable, rasterizerDiscardEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDepthBiasEnable(VkCommandBuffer commandBuffer, VkBool32 depthBiasEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::depth_bias_enable, depthBiasEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetPrimitiveRestartEnable(VkCommandBuffer commandBuffer,
                                                                                    VkBool32 primitiveRestartEnable)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::primitive_restart_enable, primitiveRestartEnable);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetAttachmentFeedbackLoopEnableEXT(VkCommandBuffer commandBuffer,
                                                                                             VkImageAspectFlags aspectMask)
    {
        record_set_dynamic_u32(commandBuffer, gb::dynamic_state_u32::attachment_feedback_loop_enable, aspectMask);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer(VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer,
                                                                     uint32_t regionCount, const VkBufferCopy* pRegions)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_copy_buffer_request) +
                                     static_cast<size_t>(regionCount) * sizeof(gb::buffer_copy_region));
        gb::cmd_copy_buffer_request header{};
        header.command_buffer = command_buffer;
        header.src_buffer = to_object_id(srcBuffer);
        header.dst_buffer = to_object_id(dstBuffer);
        header.region_count = regionCount;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            gb::buffer_copy_region region{};
            region.src_offset = pRegions[i].srcOffset;
            region.dst_offset = pRegions[i].dstOffset;
            region.size = pRegions[i].size;
            std::memcpy(message.data() + sizeof(header) + i * sizeof(region), &region, sizeof(region));
        }
        record_command(command_buffer, gb::command::cmd_copy_buffer, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyBuffer2(VkCommandBuffer commandBuffer,
                                                                      const VkCopyBufferInfo2* pCopyBufferInfo)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        const uint32_t regionCount = pCopyBufferInfo->regionCount;
        std::vector<uint8_t> message(sizeof(gb::cmd_copy_buffer_request) +
                                     static_cast<size_t>(regionCount) * sizeof(gb::buffer_copy_region));
        gb::cmd_copy_buffer_request header{};
        header.command_buffer = command_buffer;
        header.src_buffer = to_object_id(pCopyBufferInfo->srcBuffer);
        header.dst_buffer = to_object_id(pCopyBufferInfo->dstBuffer);
        header.region_count = regionCount;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            gb::buffer_copy_region region{};
            region.src_offset = pCopyBufferInfo->pRegions[i].srcOffset;
            region.dst_offset = pCopyBufferInfo->pRegions[i].dstOffset;
            region.size = pCopyBufferInfo->pRegions[i].size;
            std::memcpy(message.data() + sizeof(header) + i * sizeof(region), &region, sizeof(region));
        }
        record_command(command_buffer, gb::command::cmd_copy_buffer, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer,
                                                                                   VkMemoryRequirements* pMemoryRequirements)
    {
        if (!pMemoryRequirements)
        {
            return;
        }
        *pMemoryRequirements = {};

        gb::get_buffer_memory_requirements_request request{};
        request.device = to_object_id(device);
        request.buffer = to_object_id(buffer);

        gb::memory_requirements_response response{};
        if (!bridge_call(gb::ioctl_get_buffer_memory_requirements, &request, sizeof(request), &response, sizeof(response)))
        {
            return;
        }

        pMemoryRequirements->size = response.size;
        pMemoryRequirements->alignment = response.alignment;
        pMemoryRequirements->memoryTypeBits = response.memory_type_bits;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetBufferMemoryRequirements2(VkDevice device,
                                                                                    const VkBufferMemoryRequirementsInfo2* pInfo,
                                                                                    VkMemoryRequirements2* pMemoryRequirements)
    {
        if (!pInfo || !pMemoryRequirements)
        {
            return;
        }
        vkGetBufferMemoryRequirements(device, pInfo->buffer, &pMemoryRequirements->memoryRequirements);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory,
                                                                            VkDeviceSize memoryOffset)
    {
        gb::bind_buffer_memory_request request{};
        request.device = to_object_id(device);
        request.buffer = to_object_id(buffer);
        request.memory = to_object_id(memory);
        request.offset = memoryOffset;

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_bind_buffer_memory, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                                                                     VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data)
    {
        gb::cmd_fill_buffer_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(dstBuffer);
        request.offset = dstOffset;
        request.size = size;
        request.data = data;
        record_command(request.command_buffer, gb::command::cmd_fill_buffer, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo,
                                                                       const VkAllocationCallbacks*, VkImage* pImage)
    {
        const auto request = image_create_request(device, *pCreateInfo);

        gb::create_image_response response{};
        bool sent = false;
        if (const auto pending = take_pending_image_destroy())
        {
            const gb::create_image_after_destroy_request combined{.destroy = *pending, .create = request};
            sent = bridge_call(gb::ioctl_create_image_after_destroy, &combined, sizeof(combined), &response, sizeof(response));
        }
        else
        {
            sent = bridge_call(gb::ioctl_create_image, &request, sizeof(request), &response, sizeof(response));
        }

        if (!sent)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        if (response.memory_type_bits != 0)
        {
            std::lock_guard<std::mutex> lock(g_image_mutex);
            image_memory_requirements()[response.image] = {
                .size = response.size, .alignment = response.alignment, .memoryTypeBits = response.memory_type_bits};
        }

        *pImage = to_handle<VkImage>(response.image);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks*)
    {
        if (!image)
        {
            return;
        }

        const gb::destroy_image_request request{.device = to_object_id(device), .image = to_object_id(image)};
        std::optional<gb::destroy_image_request> destroy_now{};
        {
            std::lock_guard<std::mutex> lock(g_image_mutex);
            image_memory_requirements().erase(request.image);
            if (bound_images().erase(request.image) != 0)
            {
                destroy_now = request;
            }
            else
            {
                destroy_now = std::exchange(g_pending_image_destroy, request);
            }
        }

        if (destroy_now)
        {
            bridge_call(gb::ioctl_destroy_image, &*destroy_now, sizeof(*destroy_now), nullptr, 0);
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageMemoryRequirements(VkDevice device, VkImage image,
                                                                                  VkMemoryRequirements* pMemoryRequirements)
    {
        if (!pMemoryRequirements)
        {
            return;
        }
        *pMemoryRequirements = {};

        {
            std::lock_guard<std::mutex> lock(g_image_mutex);
            if (const auto known = image_memory_requirements().find(to_object_id(image)); known != image_memory_requirements().end())
            {
                *pMemoryRequirements = known->second;
                return;
            }
        }

        gb::get_image_memory_requirements_request request{};
        request.device = to_object_id(device);
        request.image = to_object_id(image);

        gb::memory_requirements_response response{};
        if (!bridge_call(gb::ioctl_get_image_memory_requirements, &request, sizeof(request), &response, sizeof(response)))
        {
            return;
        }

        pMemoryRequirements->size = response.size;
        pMemoryRequirements->alignment = response.alignment;
        pMemoryRequirements->memoryTypeBits = response.memory_type_bits;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageSubresourceLayout(VkDevice device, VkImage image,
                                                                                 const VkImageSubresource* pSubresource,
                                                                                 VkSubresourceLayout* pLayout)
    {
        if (!pLayout)
        {
            return;
        }
        *pLayout = {};

        gb::get_image_subresource_layout_request request{};
        request.device = to_object_id(device);
        request.image = to_object_id(image);
        if (pSubresource)
        {
            request.aspect_mask = pSubresource->aspectMask;
            request.mip_level = pSubresource->mipLevel;
            request.array_layer = pSubresource->arrayLayer;
        }

        gb::get_image_subresource_layout_response response{};
        if (!bridge_call(gb::ioctl_get_image_subresource_layout, &request, sizeof(request), &response, sizeof(response)))
        {
            return;
        }

        pLayout->offset = response.offset;
        pLayout->size = response.size;
        pLayout->rowPitch = response.row_pitch;
        pLayout->arrayPitch = response.array_pitch;
        pLayout->depthPitch = response.depth_pitch;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageSubresourceLayout2KHR(VkDevice device, VkImage image,
                                                                                     const VkImageSubresource2KHR* pSubresource,
                                                                                     VkSubresourceLayout2KHR* pLayout)
    {
        if (!pSubresource || !pLayout)
        {
            return;
        }
        vkGetImageSubresourceLayout(device, image, &pSubresource->imageSubresource, &pLayout->subresourceLayout);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageMemoryRequirements2(VkDevice device,
                                                                                   const VkImageMemoryRequirementsInfo2* pInfo,
                                                                                   VkMemoryRequirements2* pMemoryRequirements)
    {
        if (!pInfo || !pMemoryRequirements)
        {
            return;
        }
        vkGetImageMemoryRequirements(device, pInfo->image, &pMemoryRequirements->memoryRequirements);
    }

    // Vulkan 1.3 (maintenance4) lets callers query memory requirements without a live object. The bridge has no buffer
    // equivalent, so probe a throwaway buffer created from the supplied create-info. DXVK's memory allocator relies on
    // these during device construction.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceBufferMemoryRequirements(VkDevice device,
                                                                                         const VkDeviceBufferMemoryRequirements* pInfo,
                                                                                         VkMemoryRequirements2* pMemoryRequirements)
    {
        if (!pInfo || !pInfo->pCreateInfo || !pMemoryRequirements)
        {
            return;
        }
        VkBuffer buffer = VK_NULL_HANDLE;
        if (vkCreateBuffer(device, pInfo->pCreateInfo, nullptr, &buffer) != VK_SUCCESS)
        {
            return;
        }
        vkGetBufferMemoryRequirements(device, buffer, &pMemoryRequirements->memoryRequirements);
        vkDestroyBuffer(device, buffer, nullptr);
    }

    // Answered by the host driver's vkGetDeviceImageMemoryRequirements for the image vkCreateImage would make.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceImageMemoryRequirements(VkDevice device,
                                                                                        const VkDeviceImageMemoryRequirements* pInfo,
                                                                                        VkMemoryRequirements2* pMemoryRequirements)
    {
        if (!pInfo || !pInfo->pCreateInfo || !pMemoryRequirements)
        {
            return;
        }
        auto& requirements = pMemoryRequirements->memoryRequirements;
        requirements = {};

        const auto request = image_create_request(device, *pInfo->pCreateInfo);
        gb::memory_requirements_response response{};
        if (!bridge_call(gb::ioctl_get_device_image_memory_requirements, &request, sizeof(request), &response, sizeof(response)))
        {
            return;
        }

        requirements.size = response.size;
        requirements.alignment = response.alignment;
        requirements.memoryTypeBits = response.memory_type_bits;
    }

    // VK_KHR_maintenance5 / core 1.4: query an image's subresource layout straight from its create-info,
    // with no live VkImage. The bridge has no such query, so probe a throwaway image (as
    // vkGetDeviceBufferMemoryRequirements does with a buffer). DXVK calls this during resource setup.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceImageSubresourceLayoutKHR(VkDevice device,
                                                                                          const VkDeviceImageSubresourceInfo* pInfo,
                                                                                          VkSubresourceLayout2* pLayout)
    {
        if (!pInfo || !pInfo->pCreateInfo || !pInfo->pSubresource || !pLayout)
        {
            return;
        }
        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(device, pInfo->pCreateInfo, nullptr, &image) != VK_SUCCESS)
        {
            return;
        }
        vkGetImageSubresourceLayout(device, image, &pInfo->pSubresource->imageSubresource, &pLayout->subresourceLayout);
        vkDestroyImage(device, image, nullptr);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory,
                                                                           VkDeviceSize memoryOffset)
    {
        gb::bind_image_memory_request request{};
        request.device = to_object_id(device);
        request.image = to_object_id(image);
        request.memory = to_object_id(memory);
        request.offset = memoryOffset;

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_bind_image_memory, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        if (response.vk_result == VK_SUCCESS)
        {
            std::lock_guard<std::mutex> lock(g_image_mutex);
            bound_images().insert(request.image);
        }
        return static_cast<VkResult>(response.vk_result);
    }

    // DXVK binds memory through the *2 entry points on Vulkan 1.1+ devices; forward each bind info to the
    // existing single-bind bridge command.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkBindBufferMemory2(VkDevice device, uint32_t bindInfoCount,
                                                                             const VkBindBufferMemoryInfo* pBindInfos)
    {
        for (uint32_t i = 0; i < bindInfoCount; ++i)
        {
            const VkResult r = vkBindBufferMemory(device, pBindInfos[i].buffer, pBindInfos[i].memory, pBindInfos[i].memoryOffset);
            if (r != VK_SUCCESS)
            {
                return r;
            }
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkBindImageMemory2(VkDevice device, uint32_t bindInfoCount,
                                                                            const VkBindImageMemoryInfo* pBindInfos)
    {
        for (uint32_t i = 0; i < bindInfoCount; ++i)
        {
            const VkResult r = vkBindImageMemory(device, pBindInfos[i].image, pBindInfos[i].memory, pBindInfos[i].memoryOffset);
            if (r != VK_SUCCESS)
            {
                return r;
            }
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL
    vkCmdPipelineBarrier(VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
                         VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
                         uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers,
                         uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers)
    {
        const legacy_barriers barriers{.src_stage_mask = srcStageMask,
                                       .dst_stage_mask = dstStageMask,
                                       .flags = dependencyFlags,
                                       .memory_barriers = std::span(pMemoryBarriers, memoryBarrierCount),
                                       .buffer_barriers = std::span(pBufferMemoryBarriers, bufferMemoryBarrierCount),
                                       .image_barriers = std::span(pImageMemoryBarriers, imageMemoryBarrierCount),
                                       .orders_stages_alone = true};
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        auto message = start_message(command_buffer, barriers.size());
        append_dependency(message, barriers);
        record_command(command_buffer, gb::command::cmd_pipeline_barrier, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdPipelineBarrier2(VkCommandBuffer commandBuffer,
                                                                           const VkDependencyInfo* pDependencyInfo)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        auto message = start_message(command_buffer, dependency_size(*pDependencyInfo));
        append_dependency(message, *pDependencyInfo);
        record_command(command_buffer, gb::command::cmd_pipeline_barrier, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetEvent(VkCommandBuffer commandBuffer, VkEvent event,
                                                                   VkPipelineStageFlags stageMask)
    {
        const gb::cmd_set_event_request request{.command_buffer = to_object_id(commandBuffer),
                                                .event = to_object_id(event),
                                                .legacy = 1,
                                                .reserved = 0,
                                                .legacy_stage_mask = stageMask};
        record_command(request.command_buffer, gb::command::cmd_set_event, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent event,
                                                                    const VkDependencyInfo* pDependencyInfo)
    {
        const gb::cmd_set_event_request request{.command_buffer = to_object_id(commandBuffer),
                                                .event = to_object_id(event),
                                                .legacy = 0,
                                                .reserved = 0,
                                                .legacy_stage_mask = 0};
        auto message = start_message(request, dependency_size(*pDependencyInfo));
        append_dependency(message, *pDependencyInfo);
        record_command(request.command_buffer, gb::command::cmd_set_event, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdResetEvent(VkCommandBuffer commandBuffer, VkEvent event,
                                                                     VkPipelineStageFlags stageMask)
    {
        const gb::cmd_reset_event_request request{.command_buffer = to_object_id(commandBuffer),
                                                  .event = to_object_id(event),
                                                  .legacy = 1,
                                                  .reserved = 0,
                                                  .stage_mask = stageMask};
        record_command(request.command_buffer, gb::command::cmd_reset_event, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent event,
                                                                      VkPipelineStageFlags2 stageMask)
    {
        const gb::cmd_reset_event_request request{.command_buffer = to_object_id(commandBuffer),
                                                  .event = to_object_id(event),
                                                  .legacy = 0,
                                                  .reserved = 0,
                                                  .stage_mask = stageMask};
        record_command(request.command_buffer, gb::command::cmd_reset_event, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL
    vkCmdWaitEvents(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent* pEvents, VkPipelineStageFlags srcStageMask,
                    VkPipelineStageFlags dstStageMask, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
                    uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
                    const VkImageMemoryBarrier* pImageMemoryBarriers)
    {
        const gb::cmd_wait_events_request request{.command_buffer = to_object_id(commandBuffer),
                                                  .event_count = eventCount,
                                                  .legacy = 1,
                                                  .legacy_src_stage_mask = srcStageMask,
                                                  .legacy_dst_stage_mask = dstStageMask};
        const legacy_barriers barriers{.src_stage_mask = srcStageMask,
                                       .dst_stage_mask = dstStageMask,
                                       .memory_barriers = std::span(pMemoryBarriers, memoryBarrierCount),
                                       .buffer_barriers = std::span(pBufferMemoryBarriers, bufferMemoryBarrierCount),
                                       .image_barriers = std::span(pImageMemoryBarriers, imageMemoryBarrierCount)};
        auto message = start_message(request, (eventCount * sizeof(gb::object_id)) + barriers.size());
        for (const VkEvent event : std::span(pEvents, eventCount))
        {
            append_value(message, to_object_id(event));
        }
        append_dependency(message, barriers);
        record_command(request.command_buffer, gb::command::cmd_wait_events, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t eventCount,
                                                                      const VkEvent* pEvents, const VkDependencyInfo* pDependencyInfos)
    {
        const gb::cmd_wait_events_request request{.command_buffer = to_object_id(commandBuffer),
                                                  .event_count = eventCount,
                                                  .legacy = 0,
                                                  .legacy_src_stage_mask = 0,
                                                  .legacy_dst_stage_mask = 0};
        size_t payload_size = eventCount * sizeof(gb::object_id);
        for (const VkDependencyInfo& dependency : std::span(pDependencyInfos, eventCount))
        {
            payload_size += dependency_size(dependency);
        }
        auto message = start_message(request, payload_size);
        for (const VkEvent event : std::span(pEvents, eventCount))
        {
            append_value(message, to_object_id(event));
        }
        for (const VkDependencyInfo& dependency : std::span(pDependencyInfos, eventCount))
        {
            append_dependency(message, dependency);
        }
        record_command(request.command_buffer, gb::command::cmd_wait_events, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image,
                                                                          VkImageLayout imageLayout, const VkClearColorValue* pColor,
                                                                          uint32_t rangeCount, const VkImageSubresourceRange* pRanges)
    {
        for (uint32_t i = 0; i < rangeCount; ++i)
        {
            gb::cmd_clear_color_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.image = to_object_id(image);
            request.subresource = to_wire_range(pRanges[i]);
            request.image_layout = static_cast<uint32_t>(imageLayout);
            request.color_r = pColor->float32[0];
            request.color_g = pColor->float32[1];
            request.color_b = pColor->float32[2];
            request.color_a = pColor->float32[3];
            record_command(request.command_buffer, gb::command::cmd_clear_color_image, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                                                                           const VkClearAttachment* pAttachments, uint32_t rectCount,
                                                                           const VkClearRect* pRects)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        const size_t attach_bytes = static_cast<size_t>(attachmentCount) * sizeof(VkClearAttachment);
        const size_t rect_bytes = static_cast<size_t>(rectCount) * sizeof(VkClearRect);

        std::vector<uint8_t> message(sizeof(gb::cmd_clear_attachments_request) + attach_bytes + rect_bytes);
        gb::cmd_clear_attachments_request header{};
        header.command_buffer = command_buffer;
        header.attachment_count = attachmentCount;
        header.rect_count = rectCount;
        std::memcpy(message.data(), &header, sizeof(header));
        if (attach_bytes)
        {
            std::memcpy(message.data() + sizeof(header), pAttachments, attach_bytes);
        }
        if (rect_bytes)
        {
            std::memcpy(message.data() + sizeof(header) + attach_bytes, pRects, rect_bytes);
        }
        record_command(command_buffer, gb::command::cmd_clear_attachments, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image,
                                                                                 VkImageLayout imageLayout,
                                                                                 const VkClearDepthStencilValue* pDepthStencil,
                                                                                 uint32_t rangeCount,
                                                                                 const VkImageSubresourceRange* pRanges)
    {
        for (uint32_t i = 0; i < rangeCount; ++i)
        {
            gb::cmd_clear_depth_stencil_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.image = to_object_id(image);
            request.subresource = to_wire_range(pRanges[i]);
            request.image_layout = static_cast<uint32_t>(imageLayout);
            request.depth = pDepthStencil->depth;
            request.stencil = pDepthStencil->stencil;
            record_command(request.command_buffer, gb::command::cmd_clear_depth_stencil_image, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyImageToBuffer(VkCommandBuffer commandBuffer, VkImage srcImage,
                                                                            VkImageLayout srcImageLayout, VkBuffer dstBuffer,
                                                                            uint32_t regionCount, const VkBufferImageCopy* pRegions)
    {
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            const VkBufferImageCopy& r = pRegions[i];
            gb::cmd_copy_image_to_buffer_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.image = to_object_id(srcImage);
            request.buffer = to_object_id(dstBuffer);
            request.buffer_offset = r.bufferOffset;
            request.image_layout = static_cast<uint32_t>(srcImageLayout);
            request.buffer_row_length = r.bufferRowLength;
            request.buffer_image_height = r.bufferImageHeight;
            request.image_offset_x = r.imageOffset.x;
            request.image_offset_y = r.imageOffset.y;
            request.image_offset_z = r.imageOffset.z;
            request.width = r.imageExtent.width;
            request.height = r.imageExtent.height;
            request.depth = r.imageExtent.depth;
            request.mip_level = r.imageSubresource.mipLevel;
            request.base_array_layer = r.imageSubresource.baseArrayLayer;
            request.layer_count = r.imageSubresource.layerCount;
            request.aspect_mask = r.imageSubresource.aspectMask;
            record_command(request.command_buffer, gb::command::cmd_copy_image_to_buffer, &request, sizeof(request));
        }
    }

    // Copies are remoted assuming tight packing into mip 0 / layer 0 at image offset 0 from buffer
    // offset 0 (bufferRowLength/bufferImageHeight/imageOffset are not yet honored).
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyBufferToImage(VkCommandBuffer commandBuffer, VkBuffer srcBuffer,
                                                                            VkImage dstImage, VkImageLayout dstImageLayout,
                                                                            uint32_t regionCount, const VkBufferImageCopy* pRegions)
    {
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            const VkBufferImageCopy& r = pRegions[i];
            gb::cmd_copy_buffer_to_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.buffer = to_object_id(srcBuffer);
            request.image = to_object_id(dstImage);
            request.buffer_offset = r.bufferOffset;
            request.image_layout = static_cast<uint32_t>(dstImageLayout);
            request.buffer_row_length = r.bufferRowLength;
            request.buffer_image_height = r.bufferImageHeight;
            request.image_offset_x = r.imageOffset.x;
            request.image_offset_y = r.imageOffset.y;
            request.image_offset_z = r.imageOffset.z;
            request.width = r.imageExtent.width;
            request.height = r.imageExtent.height;
            request.depth = r.imageExtent.depth;
            request.mip_level = r.imageSubresource.mipLevel;
            request.base_array_layer = r.imageSubresource.baseArrayLayer;
            request.layer_count = r.imageSubresource.layerCount;
            request.aspect_mask = r.imageSubresource.aspectMask;
            record_command(request.command_buffer, gb::command::cmd_copy_buffer_to_image, &request, sizeof(request));
        }
    }

    // DXVK on a Vulkan 1.3 device issues the KHR_copy_commands2 / core-1.3 variants. They carry the
    // same per-region data as the legacy entry points, so they reuse the existing copy commands.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyBufferToImage2(VkCommandBuffer commandBuffer,
                                                                             const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo)
    {
        for (uint32_t i = 0; i < pCopyBufferToImageInfo->regionCount; ++i)
        {
            const VkBufferImageCopy2& r = pCopyBufferToImageInfo->pRegions[i];
            gb::cmd_copy_buffer_to_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.buffer = to_object_id(pCopyBufferToImageInfo->srcBuffer);
            request.image = to_object_id(pCopyBufferToImageInfo->dstImage);
            request.buffer_offset = r.bufferOffset;
            request.image_layout = static_cast<uint32_t>(pCopyBufferToImageInfo->dstImageLayout);
            request.buffer_row_length = r.bufferRowLength;
            request.buffer_image_height = r.bufferImageHeight;
            request.image_offset_x = r.imageOffset.x;
            request.image_offset_y = r.imageOffset.y;
            request.image_offset_z = r.imageOffset.z;
            request.width = r.imageExtent.width;
            request.height = r.imageExtent.height;
            request.depth = r.imageExtent.depth;
            request.mip_level = r.imageSubresource.mipLevel;
            request.base_array_layer = r.imageSubresource.baseArrayLayer;
            request.layer_count = r.imageSubresource.layerCount;
            request.aspect_mask = r.imageSubresource.aspectMask;
            record_command(request.command_buffer, gb::command::cmd_copy_buffer_to_image, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage,
                                                                       VkImageLayout srcImageLayout, VkImage dstImage,
                                                                       VkImageLayout dstImageLayout, uint32_t regionCount,
                                                                       const VkImageResolve* pRegions)
    {
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            const VkImageResolve& r = pRegions[i];
            gb::cmd_resolve_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.src_image = to_object_id(srcImage);
            request.dst_image = to_object_id(dstImage);
            request.src_layout = static_cast<uint32_t>(srcImageLayout);
            request.dst_layout = static_cast<uint32_t>(dstImageLayout);
            request.src_aspect_mask = r.srcSubresource.aspectMask;
            request.src_mip_level = r.srcSubresource.mipLevel;
            request.src_base_array_layer = r.srcSubresource.baseArrayLayer;
            request.src_layer_count = r.srcSubresource.layerCount;
            request.src_offset_x = r.srcOffset.x;
            request.src_offset_y = r.srcOffset.y;
            request.src_offset_z = r.srcOffset.z;
            request.dst_aspect_mask = r.dstSubresource.aspectMask;
            request.dst_mip_level = r.dstSubresource.mipLevel;
            request.dst_base_array_layer = r.dstSubresource.baseArrayLayer;
            request.dst_layer_count = r.dstSubresource.layerCount;
            request.dst_offset_x = r.dstOffset.x;
            request.dst_offset_y = r.dstOffset.y;
            request.dst_offset_z = r.dstOffset.z;
            request.width = r.extent.width;
            request.height = r.extent.height;
            request.depth = r.extent.depth;
            record_command(request.command_buffer, gb::command::cmd_resolve_image, &request, sizeof(request));
        }
    }

    // Updates a buffer region inline. DXVK uses this for small dynamic uploads (constant/uniform data); the
    // bytes trail the request header in the recorded stream.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                                                                       VkDeviceSize dstOffset, VkDeviceSize dataSize, const void* pData)
    {
        const auto size = static_cast<uint32_t>(dataSize);
        std::vector<uint8_t> message(sizeof(gb::cmd_update_buffer_request) + size);
        gb::cmd_update_buffer_request header{};
        header.command_buffer = to_object_id(commandBuffer);
        header.buffer = to_object_id(dstBuffer);
        header.offset = dstOffset;
        header.size = size;
        std::memcpy(message.data(), &header, sizeof(header));
        if (size > 0 && pData)
        {
            std::memcpy(message.data() + sizeof(header), pData, size);
        }
        record_command(header.command_buffer, gb::command::cmd_update_buffer, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdResolveImage2(VkCommandBuffer commandBuffer,
                                                                        const VkResolveImageInfo2* pResolveImageInfo)
    {
        for (uint32_t i = 0; i < pResolveImageInfo->regionCount; ++i)
        {
            const VkImageResolve2& r = pResolveImageInfo->pRegions[i];
            gb::cmd_resolve_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.src_image = to_object_id(pResolveImageInfo->srcImage);
            request.dst_image = to_object_id(pResolveImageInfo->dstImage);
            request.src_layout = static_cast<uint32_t>(pResolveImageInfo->srcImageLayout);
            request.dst_layout = static_cast<uint32_t>(pResolveImageInfo->dstImageLayout);
            request.src_aspect_mask = r.srcSubresource.aspectMask;
            request.src_mip_level = r.srcSubresource.mipLevel;
            request.src_base_array_layer = r.srcSubresource.baseArrayLayer;
            request.src_layer_count = r.srcSubresource.layerCount;
            request.src_offset_x = r.srcOffset.x;
            request.src_offset_y = r.srcOffset.y;
            request.src_offset_z = r.srcOffset.z;
            request.dst_aspect_mask = r.dstSubresource.aspectMask;
            request.dst_mip_level = r.dstSubresource.mipLevel;
            request.dst_base_array_layer = r.dstSubresource.baseArrayLayer;
            request.dst_layer_count = r.dstSubresource.layerCount;
            request.dst_offset_x = r.dstOffset.x;
            request.dst_offset_y = r.dstOffset.y;
            request.dst_offset_z = r.dstOffset.z;
            request.width = r.extent.width;
            request.height = r.extent.height;
            request.depth = r.extent.depth;
            record_command(request.command_buffer, gb::command::cmd_resolve_image, &request, sizeof(request));
        }
    }

    // Image-to-image copy. DXVK issues this for texture-to-texture transfers during scene rendering. One
    // VkImageCopy region per recorded command (the shim loops over regions).
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage(VkCommandBuffer commandBuffer, VkImage srcImage,
                                                                    VkImageLayout srcImageLayout, VkImage dstImage,
                                                                    VkImageLayout dstImageLayout, uint32_t regionCount,
                                                                    const VkImageCopy* pRegions)
    {
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            const VkImageCopy& r = pRegions[i];
            gb::cmd_copy_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.src_image = to_object_id(srcImage);
            request.dst_image = to_object_id(dstImage);
            request.src_layout = static_cast<uint32_t>(srcImageLayout);
            request.dst_layout = static_cast<uint32_t>(dstImageLayout);
            request.src_aspect_mask = r.srcSubresource.aspectMask;
            request.src_mip_level = r.srcSubresource.mipLevel;
            request.src_base_array_layer = r.srcSubresource.baseArrayLayer;
            request.src_layer_count = r.srcSubresource.layerCount;
            request.src_offset_x = r.srcOffset.x;
            request.src_offset_y = r.srcOffset.y;
            request.src_offset_z = r.srcOffset.z;
            request.dst_aspect_mask = r.dstSubresource.aspectMask;
            request.dst_mip_level = r.dstSubresource.mipLevel;
            request.dst_base_array_layer = r.dstSubresource.baseArrayLayer;
            request.dst_layer_count = r.dstSubresource.layerCount;
            request.dst_offset_x = r.dstOffset.x;
            request.dst_offset_y = r.dstOffset.y;
            request.dst_offset_z = r.dstOffset.z;
            request.width = r.extent.width;
            request.height = r.extent.height;
            request.depth = r.extent.depth;
            record_command(request.command_buffer, gb::command::cmd_copy_image, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyImage2(VkCommandBuffer commandBuffer, const VkCopyImageInfo2* pCopyImageInfo)
    {
        for (uint32_t i = 0; i < pCopyImageInfo->regionCount; ++i)
        {
            const VkImageCopy2& r = pCopyImageInfo->pRegions[i];
            gb::cmd_copy_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.src_image = to_object_id(pCopyImageInfo->srcImage);
            request.dst_image = to_object_id(pCopyImageInfo->dstImage);
            request.src_layout = static_cast<uint32_t>(pCopyImageInfo->srcImageLayout);
            request.dst_layout = static_cast<uint32_t>(pCopyImageInfo->dstImageLayout);
            request.src_aspect_mask = r.srcSubresource.aspectMask;
            request.src_mip_level = r.srcSubresource.mipLevel;
            request.src_base_array_layer = r.srcSubresource.baseArrayLayer;
            request.src_layer_count = r.srcSubresource.layerCount;
            request.src_offset_x = r.srcOffset.x;
            request.src_offset_y = r.srcOffset.y;
            request.src_offset_z = r.srcOffset.z;
            request.dst_aspect_mask = r.dstSubresource.aspectMask;
            request.dst_mip_level = r.dstSubresource.mipLevel;
            request.dst_base_array_layer = r.dstSubresource.baseArrayLayer;
            request.dst_layer_count = r.dstSubresource.layerCount;
            request.dst_offset_x = r.dstOffset.x;
            request.dst_offset_y = r.dstOffset.y;
            request.dst_offset_z = r.dstOffset.z;
            request.width = r.extent.width;
            request.height = r.extent.height;
            request.depth = r.extent.depth;
            record_command(request.command_buffer, gb::command::cmd_copy_image, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo);

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage,
                                                                    VkImageLayout srcImageLayout, VkImage dstImage,
                                                                    VkImageLayout dstImageLayout, uint32_t regionCount,
                                                                    const VkImageBlit* pRegions, VkFilter filter)
    {
        std::vector<VkImageBlit2> regions(regionCount);
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            regions[i].sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2;
            regions[i].srcSubresource = pRegions[i].srcSubresource;
            regions[i].srcOffsets[0] = pRegions[i].srcOffsets[0];
            regions[i].srcOffsets[1] = pRegions[i].srcOffsets[1];
            regions[i].dstSubresource = pRegions[i].dstSubresource;
            regions[i].dstOffsets[0] = pRegions[i].dstOffsets[0];
            regions[i].dstOffsets[1] = pRegions[i].dstOffsets[1];
        }
        VkBlitImageInfo2 info{};
        info.sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2;
        info.srcImage = srcImage;
        info.srcImageLayout = srcImageLayout;
        info.dstImage = dstImage;
        info.dstImageLayout = dstImageLayout;
        info.regionCount = regionCount;
        info.pRegions = regions.data();
        info.filter = filter;
        vkCmdBlitImage2(commandBuffer, &info);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo)
    {
        if (!pBlitImageInfo)
        {
            return;
        }

        for (uint32_t i = 0; i < pBlitImageInfo->regionCount; ++i)
        {
            const VkImageBlit2& r = pBlitImageInfo->pRegions[i];
            gb::cmd_blit_image_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.src_image = to_object_id(pBlitImageInfo->srcImage);
            request.dst_image = to_object_id(pBlitImageInfo->dstImage);
            request.src_layout = static_cast<uint32_t>(pBlitImageInfo->srcImageLayout);
            request.dst_layout = static_cast<uint32_t>(pBlitImageInfo->dstImageLayout);
            request.src_aspect_mask = r.srcSubresource.aspectMask;
            request.src_mip_level = r.srcSubresource.mipLevel;
            request.src_base_array_layer = r.srcSubresource.baseArrayLayer;
            request.src_layer_count = r.srcSubresource.layerCount;
            request.src_offset_x0 = r.srcOffsets[0].x;
            request.src_offset_y0 = r.srcOffsets[0].y;
            request.src_offset_z0 = r.srcOffsets[0].z;
            request.src_offset_x1 = r.srcOffsets[1].x;
            request.src_offset_y1 = r.srcOffsets[1].y;
            request.src_offset_z1 = r.srcOffsets[1].z;
            request.dst_aspect_mask = r.dstSubresource.aspectMask;
            request.dst_mip_level = r.dstSubresource.mipLevel;
            request.dst_base_array_layer = r.dstSubresource.baseArrayLayer;
            request.dst_layer_count = r.dstSubresource.layerCount;
            request.dst_offset_x0 = r.dstOffsets[0].x;
            request.dst_offset_y0 = r.dstOffsets[0].y;
            request.dst_offset_z0 = r.dstOffsets[0].z;
            request.dst_offset_x1 = r.dstOffsets[1].x;
            request.dst_offset_y1 = r.dstOffsets[1].y;
            request.dst_offset_z1 = r.dstOffsets[1].z;
            request.filter = static_cast<uint32_t>(pBlitImageInfo->filter);
            record_command(request.command_buffer, gb::command::cmd_blit_image, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBlitImage2KHR(VkCommandBuffer commandBuffer,
                                                                        const VkBlitImageInfo2* pBlitImageInfo)
    {
        vkCmdBlitImage2(commandBuffer, pBlitImageInfo);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdCopyImageToBuffer2(VkCommandBuffer commandBuffer,
                                                                             const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo)
    {
        for (uint32_t i = 0; i < pCopyImageToBufferInfo->regionCount; ++i)
        {
            const VkBufferImageCopy2& r = pCopyImageToBufferInfo->pRegions[i];
            gb::cmd_copy_image_to_buffer_request request{};
            request.command_buffer = to_object_id(commandBuffer);
            request.image = to_object_id(pCopyImageToBufferInfo->srcImage);
            request.buffer = to_object_id(pCopyImageToBufferInfo->dstBuffer);
            request.buffer_offset = r.bufferOffset;
            request.image_layout = static_cast<uint32_t>(pCopyImageToBufferInfo->srcImageLayout);
            request.buffer_row_length = r.bufferRowLength;
            request.buffer_image_height = r.bufferImageHeight;
            request.image_offset_x = r.imageOffset.x;
            request.image_offset_y = r.imageOffset.y;
            request.image_offset_z = r.imageOffset.z;
            request.width = r.imageExtent.width;
            request.height = r.imageExtent.height;
            request.depth = r.imageExtent.depth;
            request.mip_level = r.imageSubresource.mipLevel;
            request.base_array_layer = r.imageSubresource.baseArrayLayer;
            request.layer_count = r.imageSubresource.layerCount;
            request.aspect_mask = r.imageSubresource.aspectMask;
            record_command(request.command_buffer, gb::command::cmd_copy_image_to_buffer, &request, sizeof(request));
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateWin32SurfaceKHR(VkInstance instance,
                                                                                 const VkWin32SurfaceCreateInfoKHR* pCreateInfo,
                                                                                 const VkAllocationCallbacks*, VkSurfaceKHR* pSurface)
    {
        gb::create_surface_request request{};
        request.instance = to_object_id(instance);
        request.hwnd = reinterpret_cast<uint64_t>(pCreateInfo->hwnd);

        gb::create_surface_response response{};
        if (!bridge_call(gb::ioctl_create_surface, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pSurface = to_handle<VkSurfaceKHR>(response.surface);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroySurfaceKHR(VkInstance, VkSurfaceKHR surface, const VkAllocationCallbacks*)
    {
        if (!surface)
        {
            return;
        }
        gb::destroy_surface_request request{};
        request.surface = to_object_id(surface);
        bridge_call(gb::ioctl_destroy_surface, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* pSurfaceCapabilities)
    {
        if (!pSurfaceCapabilities)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        *pSurfaceCapabilities = {};

        gb::get_surface_capabilities_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.surface = to_object_id(surface);

        std::array<std::byte, sizeof(gb::get_surface_capabilities_response) + sizeof(VkSurfaceCapabilitiesKHR)> output{};
        if (!bridge_call(gb::ioctl_get_surface_capabilities, &request, sizeof(request), output.data(), static_cast<DWORD>(output.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::get_surface_capabilities_response*>(output.data());
        if (response->vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response->vk_result);
        }
        std::memcpy(pSurfaceCapabilities, output.data() + sizeof(*response), sizeof(*pSurfaceCapabilities));
        return VK_SUCCESS;
    }

    // --- Core physical-device + surface queries (minimal stubs for D3D->Vulkan layers like DXVK) ---
    // The `2` variants delegate to the already-remoted base queries and drop the pNext chain. Features
    // and format support are reported permissively (everything available) so the layer proceeds; this
    // is optimistic — the bridge may not actually support every capability — but it advances bring-up.
    // Surface queries are forwarded to the host WSI.

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures* pFeatures)
    {
        if (!pFeatures)
        {
            return;
        }
        // VkPhysicalDeviceFeatures is a block of VkBool32 toggles; advertise them all as available.
        auto* flags = reinterpret_cast<VkBool32*>(pFeatures);
        for (size_t i = 0; i < sizeof(*pFeatures) / sizeof(VkBool32); ++i)
        {
            flags[i] = VK_TRUE;
        }
        mask_unsupported_sparse_features(*pFeatures);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physicalDevice,
                                                                                  VkPhysicalDeviceFeatures2* pFeatures)
    {
        if (!pFeatures)
        {
            return;
        }

        // Keep unsupported fields deterministic even if the bridge query fails before filling the root.
        mask_unsupported_sparse_features(pFeatures->features);

        // Collect the caller's chain: the root VkPhysicalDeviceFeatures2 (carrying the base
        // VkPhysicalDeviceFeatures), then each pNext struct. For each we record its sType + pad-free
        // body size and where to write the real values back. Bodies start after the {sType,pNext}
        // header, which is feature_chain_header_size bytes on this ABI.
        struct dest
        {
            uint8_t* body;
            uint32_t body_size;
        };

        std::vector<dest> dests;
        std::vector<gb::feature_chain_record> records;

        const auto add = [&](VkStructureType type, void* base) {
            const auto body_size = static_cast<uint32_t>(gb::feature_body_size(type));
            dests.push_back({.body = reinterpret_cast<uint8_t*>(base) + gb::feature_chain_header_size, .body_size = body_size});
            records.push_back({.s_type = static_cast<uint32_t>(type), .body_size = body_size});
        };

        add(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, pFeatures);
        for (auto* next = static_cast<VkBaseOutStructure*>(pFeatures->pNext); next; next = next->pNext)
        {
            add(next->sType, next);
        }

        std::vector<std::byte> in(sizeof(gb::get_physical_device_features2_request) + records.size() * sizeof(gb::feature_chain_record));
        auto* request = reinterpret_cast<gb::get_physical_device_features2_request*>(in.data());
        request->physical_device = to_object_id(physicalDevice);
        request->struct_count = static_cast<uint32_t>(records.size());
        request->reserved = 0;
        std::memcpy(in.data() + sizeof(*request), records.data(), records.size() * sizeof(gb::feature_chain_record));

        size_t out_capacity = sizeof(gb::get_physical_device_features2_response);
        for (const auto& d : dests)
        {
            out_capacity += sizeof(gb::feature_chain_record) + d.body_size;
        }
        std::vector<std::byte> out(out_capacity);

        if (!bridge_call(gb::ioctl_get_physical_device_features2, in.data(), static_cast<DWORD>(in.size()), out.data(),
                         static_cast<DWORD>(out.size())))
        {
            return;
        }

        const auto* response = reinterpret_cast<const gb::get_physical_device_features2_response*>(out.data());
        if (response->vk_result != VK_SUCCESS)
        {
            return;
        }

        // Records come back in request order, so record i fills dests[i]. Copy the real bool run in.
        size_t offset = sizeof(gb::get_physical_device_features2_response);
        for (uint32_t i = 0; i < response->struct_count && i < dests.size(); ++i)
        {
            if (offset + sizeof(gb::feature_chain_record) > out.size())
            {
                break;
            }
            const auto* record = reinterpret_cast<const gb::feature_chain_record*>(out.data() + offset);
            offset += sizeof(gb::feature_chain_record);
            if (offset + record->body_size > out.size())
            {
                break;
            }

            const uint32_t copy = record->body_size < dests[i].body_size ? record->body_size : dests[i].body_size;
            if (copy > 0)
            {
                std::memcpy(dests[i].body, out.data() + offset, copy);
            }
            offset += record->body_size;
        }

        mask_unsupported_sparse_features(pFeatures->features);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice,
                                                                                    VkPhysicalDeviceProperties2* pProperties)
    {
        if (!pProperties)
        {
            return;
        }

        // Base VkPhysicalDeviceProperties goes through the already-remoted base query.
        vkGetPhysicalDeviceProperties(physicalDevice, &pProperties->properties);

        // Remote the chained property structs (e.g. VkPhysicalDeviceRobustness2PropertiesEXT, whose
        // alignment fields DXVK divides by). Same chain convention as vkGetPhysicalDeviceFeatures2.
        struct dest
        {
            uint8_t* body;
            uint32_t body_size;
        };

        std::vector<dest> dests;
        std::vector<gb::feature_chain_record> records;
        for (auto* next = static_cast<VkBaseOutStructure*>(pProperties->pNext); next; next = next->pNext)
        {
            const auto body_size = static_cast<uint32_t>(gb::property_body_size(next->sType));
            if (body_size == 0)
            {
                continue; // struct the host does not know; left as the caller initialized it
            }
            dests.push_back({.body = reinterpret_cast<uint8_t*>(next) + gb::feature_chain_header_size, .body_size = body_size});
            records.push_back({.s_type = static_cast<uint32_t>(next->sType), .body_size = body_size});
        }

        if (records.empty())
        {
            return;
        }

        std::vector<std::byte> in(sizeof(gb::get_physical_device_properties2_request) + records.size() * sizeof(gb::feature_chain_record));
        auto* request = reinterpret_cast<gb::get_physical_device_properties2_request*>(in.data());
        request->physical_device = to_object_id(physicalDevice);
        request->struct_count = static_cast<uint32_t>(records.size());
        request->reserved = 0;
        std::memcpy(in.data() + sizeof(*request), records.data(), records.size() * sizeof(gb::feature_chain_record));

        size_t out_capacity = sizeof(gb::get_physical_device_properties2_response);
        for (const auto& d : dests)
        {
            out_capacity += sizeof(gb::feature_chain_record) + d.body_size;
        }
        std::vector<std::byte> out(out_capacity);

        if (!bridge_call(gb::ioctl_get_physical_device_properties2, in.data(), static_cast<DWORD>(in.size()), out.data(),
                         static_cast<DWORD>(out.size())))
        {
            return;
        }

        const auto* response = reinterpret_cast<const gb::get_physical_device_properties2_response*>(out.data());
        if (response->vk_result != VK_SUCCESS)
        {
            return;
        }

        size_t offset = sizeof(gb::get_physical_device_properties2_response);
        for (uint32_t i = 0; i < response->struct_count && i < dests.size(); ++i)
        {
            if (offset + sizeof(gb::feature_chain_record) > out.size())
            {
                break;
            }
            const auto* record = reinterpret_cast<const gb::feature_chain_record*>(out.data() + offset);
            offset += sizeof(gb::feature_chain_record);
            if (offset + record->body_size > out.size())
            {
                break;
            }

            const uint32_t copy = record->body_size < dests[i].body_size ? record->body_size : dests[i].body_size;
            if (copy > 0)
            {
                std::memcpy(dests[i].body, out.data() + offset, copy);
            }
            offset += record->body_size;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL
    vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2* pMemoryProperties)
    {
        if (!pMemoryProperties)
        {
            return;
        }

        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &pMemoryProperties->memoryProperties);

        // Fill any chained VK_EXT_memory_budget request: DXGI's QueryVideoMemoryInfo reports 0 available
        // VRAM (and apps may abort) unless the host's real per-heap budget/usage is forwarded.
        for (auto* next = static_cast<VkBaseOutStructure*>(pMemoryProperties->pNext); next != nullptr; next = next->pNext)
        {
            if (next->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT)
            {
                continue;
            }

            auto* budget = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(next);

            gb::get_physical_device_memory_budget_request request{};
            request.physical_device = to_object_id(physicalDevice);

            gb::get_physical_device_memory_budget_response response{};
            if (bridge_call(gb::ioctl_get_physical_device_memory_budget, &request, sizeof(request), &response, sizeof(response)) &&
                response.vk_result == VK_SUCCESS)
            {
                const uint32_t count = std::min<uint32_t>(response.heap_count, VK_MAX_MEMORY_HEAPS);
                for (uint32_t i = 0; i < count; ++i)
                {
                    budget->heapBudget[i] = response.heap_budget[i];
                    budget->heapUsage[i] = response.heap_usage[i];
                }
            }
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice physicalDevice,
                                                                                               uint32_t* pCount,
                                                                                               VkQueueFamilyProperties2* pProperties)
    {
        if (!pCount)
        {
            return;
        }

        if (!pProperties)
        {
            vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice, pCount, nullptr);
            return;
        }

        gb::get_queue_family_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.max_count = *pCount;
        for (uint32_t i = 0; i < *pCount && request.query_ownership_transfer == 0; ++i)
        {
            for (const auto* next = reinterpret_cast<const VkBaseOutStructure*>(pProperties[i].pNext); next; next = next->pNext)
            {
                if (next->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_OWNERSHIP_TRANSFER_PROPERTIES_KHR)
                {
                    request.query_ownership_transfer = 1;
                    break;
                }
            }
        }
        std::vector<std::byte> buffer(sizeof(gb::get_queue_family_properties_response) +
                                      static_cast<size_t>(request.max_count) * sizeof(gb::queue_family_properties));
        if (!bridge_call(gb::ioctl_get_queue_family_properties, &request, sizeof(request), buffer.data(),
                         static_cast<DWORD>(buffer.size())))
        {
            *pCount = 0;
            return;
        }

        const auto* response = reinterpret_cast<const gb::get_queue_family_properties_response*>(buffer.data());
        const uint32_t count = std::min(response->count, *pCount);
        const auto* families =
            reinterpret_cast<const gb::queue_family_properties*>(buffer.data() + sizeof(gb::get_queue_family_properties_response));
        for (uint32_t i = 0; i < count; ++i)
        {
            pProperties[i].queueFamilyProperties = {
                .queueFlags = mask_unsupported_queue_flags(families[i].queue_flags),
                .queueCount = families[i].queue_count,
                .timestampValidBits = families[i].timestamp_valid_bits,
                .minImageTransferGranularity = {.width = families[i].min_image_transfer_granularity_width,
                                                .height = families[i].min_image_transfer_granularity_height,
                                                .depth = families[i].min_image_transfer_granularity_depth}};
            for (auto* next = reinterpret_cast<VkBaseOutStructure*>(pProperties[i].pNext); next; next = next->pNext)
            {
                if (next->sType == VK_STRUCTURE_TYPE_QUEUE_FAMILY_OWNERSHIP_TRANSFER_PROPERTIES_KHR)
                {
                    reinterpret_cast<VkQueueFamilyOwnershipTransferPropertiesKHR*>(next)->optimalImageTransferToQueueFamilies =
                        families[i].optimal_image_transfer_to_queue_families;
                }
            }
        }
        *pCount = count;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice physicalDevice, VkFormat format,
                                                                                         VkFormatProperties* pFormatProperties)
    {
        if (!pFormatProperties)
        {
            return;
        }
        *pFormatProperties = {};

        // Remote the device's real per-format support. The previous format-agnostic stub reported every
        // format as supporting everything, which made DXVK's format table accept invalid mappings (e.g. a
        // compressed format as a render target) and then reject resources that should succeed.
        gb::get_physical_device_format_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.format = static_cast<uint32_t>(format);

        gb::get_physical_device_format_properties_response response{};
        if (!bridge_call(gb::ioctl_get_physical_device_format_properties, &request, sizeof(request), &response, sizeof(response)))
        {
            return;
        }
        pFormatProperties->linearTilingFeatures = response.linear_tiling_features;
        pFormatProperties->optimalTilingFeatures = response.optimal_tiling_features;
        pFormatProperties->bufferFeatures = response.buffer_features;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice, VkFormat format,
                                                                                          VkFormatProperties2* pFormatProperties)
    {
        if (!pFormatProperties)
        {
            return;
        }

        vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &pFormatProperties->formatProperties);

        // DXVK reads format features through VkFormatProperties3 (VkFormatFeatureFlags2) chained on
        // pNext, not the legacy VkFormatProperties. Mirror the feature bits there as well; the flag bit
        // values are identical between the legacy and the 64-bit flags. Without this DXVK observes no
        // format support and rejects every render-target format.
        for (auto* next = static_cast<VkBaseOutStructure*>(pFormatProperties->pNext); next != nullptr; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3)
            {
                auto* properties3 = reinterpret_cast<VkFormatProperties3*>(next);
                properties3->linearTilingFeatures = pFormatProperties->formatProperties.linearTilingFeatures;
                properties3->optimalTilingFeatures = pFormatProperties->formatProperties.optimalTilingFeatures;
                properties3->bufferFeatures = pFormatProperties->formatProperties.bufferFeatures;
            }
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceImageFormatProperties(
        VkPhysicalDevice physicalDevice, VkFormat format, VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage,
        VkImageCreateFlags flags, VkImageFormatProperties* pImageFormatProperties)
    {
        if (!pImageFormatProperties)
        {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }

        gb::get_physical_device_image_format_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.format = static_cast<uint32_t>(format);
        request.type = static_cast<uint32_t>(type);
        request.tiling = static_cast<uint32_t>(tiling);
        request.usage = usage;
        request.flags = flags;

        gb::get_physical_device_image_format_properties_response response{};
        if (!bridge_call(gb::ioctl_get_physical_device_image_format_properties, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pImageFormatProperties = {};
        pImageFormatProperties->maxExtent = {
            .width = response.max_extent_width, .height = response.max_extent_height, .depth = response.max_extent_depth};
        pImageFormatProperties->maxMipLevels = response.max_mip_levels;
        pImageFormatProperties->maxArrayLayers = response.max_array_layers;
        pImageFormatProperties->sampleCounts = response.sample_counts;
        pImageFormatProperties->maxResourceSize = response.max_resource_size;
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
    vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2* pImageFormatInfo,
                                              VkImageFormatProperties2* pImageFormatProperties)
    {
        if (!pImageFormatInfo || !pImageFormatProperties)
        {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        return vkGetPhysicalDeviceImageFormatProperties(physicalDevice, pImageFormatInfo->format, pImageFormatInfo->type,
                                                        pImageFormatInfo->tiling, pImageFormatInfo->usage, pImageFormatInfo->flags,
                                                        &pImageFormatProperties->imageFormatProperties);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                              uint32_t queueFamilyIndex,
                                                                                              VkSurfaceKHR surface, VkBool32* pSupported)
    {
        if (!pSupported)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::get_surface_support_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.surface = to_object_id(surface);
        request.queue_family_index = queueFamilyIndex;

        gb::get_surface_support_response response{};
        if (!bridge_call(gb::ioctl_get_surface_support, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        *pSupported = response.supported ? VK_TRUE : VK_FALSE;
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
                                                                                              VkSurfaceKHR surface, uint32_t* pCount,
                                                                                              VkSurfaceFormatKHR* pSurfaceFormats)
    {
        if (!pCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const uint32_t capacity = pSurfaceFormats ? *pCount : 0;
        gb::get_surface_formats_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.surface = to_object_id(surface);
        request.max_count = capacity;

        std::vector<uint8_t> out(sizeof(gb::get_surface_formats_response) + static_cast<size_t>(capacity) * sizeof(gb::surface_format));
        if (!bridge_call(gb::ioctl_get_surface_formats, &request, sizeof(request), out.data(), static_cast<DWORD>(out.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::get_surface_formats_response*>(out.data());
        if (response->vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response->vk_result);
        }
        if (!pSurfaceFormats)
        {
            *pCount = response->count;
            return VK_SUCCESS;
        }

        const uint32_t written = std::min(capacity, response->count);
        const auto* formats = reinterpret_cast<const gb::surface_format*>(out.data() + sizeof(*response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pSurfaceFormats[i] = {.format = static_cast<VkFormat>(formats[i].format),
                                  .colorSpace = static_cast<VkColorSpaceKHR>(formats[i].color_space)};
        }
        *pCount = written;
        return written < response->count ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice,
                                                                                                   VkSurfaceKHR surface, uint32_t* pCount,
                                                                                                   VkPresentModeKHR* pPresentModes)
    {
        if (!pCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const uint32_t capacity = pPresentModes ? *pCount : 0;
        gb::get_surface_present_modes_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.surface = to_object_id(surface);
        request.max_count = capacity;

        std::vector<uint8_t> out(sizeof(gb::get_surface_present_modes_response) + static_cast<size_t>(capacity) * sizeof(uint32_t));
        if (!bridge_call(gb::ioctl_get_surface_present_modes, &request, sizeof(request), out.data(), static_cast<DWORD>(out.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::get_surface_present_modes_response*>(out.data());
        if (response->vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response->vk_result);
        }
        if (!pPresentModes)
        {
            *pCount = response->count;
            return VK_SUCCESS;
        }

        const uint32_t written = std::min(capacity, response->count);
        const auto* modes = reinterpret_cast<const uint32_t*>(out.data() + sizeof(*response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pPresentModes[i] = static_cast<VkPresentModeKHR>(modes[i]);
        }
        *pCount = written;
        return written < response->count ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkBool32 VKAPI_CALL vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice, uint32_t)
    {
        return VK_TRUE;
    }

    // Core 1.1: the bridge does not model external semaphores, so report none supported (callers fall
    // back to internal synchronization). Core, so a layer can call it without enabling an extension --
    // returning null from vkGetInstanceProcAddr for it would crash such a caller.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceExternalSemaphoreProperties(
        VkPhysicalDevice, const VkPhysicalDeviceExternalSemaphoreInfo*, VkExternalSemaphoreProperties* pProperties)
    {
        if (pProperties)
        {
            pProperties->exportFromImportedHandleTypes = 0;
            pProperties->compatibleHandleTypes = 0;
            pProperties->externalSemaphoreFeatures = 0;
        }
    }

    // Each physical device forms its own group; the bridge has no device groups spanning several GPUs.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumeratePhysicalDeviceGroups(
        VkInstance instance, uint32_t* pPhysicalDeviceGroupCount, VkPhysicalDeviceGroupProperties* pPhysicalDeviceGroupProperties)
    {
        uint32_t count = 0;
        if (const VkResult result = vkEnumeratePhysicalDevices(instance, &count, nullptr); result != VK_SUCCESS)
        {
            return result;
        }
        if (!pPhysicalDeviceGroupProperties)
        {
            *pPhysicalDeviceGroupCount = count;
            return VK_SUCCESS;
        }

        std::vector<VkPhysicalDevice> devices(count);
        if (const VkResult result = vkEnumeratePhysicalDevices(instance, &count, devices.data()); result != VK_SUCCESS)
        {
            return result;
        }

        const uint32_t written = std::min(count, *pPhysicalDeviceGroupCount);
        for (uint32_t i = 0; i < written; ++i)
        {
            auto& group = pPhysicalDeviceGroupProperties[i];
            group.physicalDeviceCount = 1;
            group.physicalDevices[0] = devices[i];
            group.subsetAllocation = VK_FALSE;
        }
        *pPhysicalDeviceGroupCount = written;
        return written < count ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceGroupPeerMemoryFeatures(VkDevice, uint32_t, uint32_t, uint32_t,
                                                                                        VkPeerMemoryFeatureFlags* pPeerMemoryFeatures)
    {
        *pPeerMemoryFeatures = 0;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdSetDeviceMask(VkCommandBuffer, uint32_t)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDispatchBase(VkCommandBuffer commandBuffer, uint32_t baseGroupX,
                                                                       uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX,
                                                                       uint32_t groupCountY, uint32_t groupCountZ)
    {
        gb::cmd_dispatch_base_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.base_group_x = baseGroupX;
        request.base_group_y = baseGroupY;
        request.base_group_z = baseGroupZ;
        request.group_count_x = groupCountX;
        request.group_count_y = groupCountY;
        request.group_count_z = groupCountZ;
        record_command(request.command_buffer, gb::command::cmd_dispatch_base, &request, sizeof(request));
    }

    // Trimming only returns unused pool memory, which an implementation may skip.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkTrimCommandPool(VkDevice, VkCommandPool, VkCommandPoolTrimFlags)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pQueueInfo,
                                                                       VkQueue* pQueue)
    {
        // The only queue creation flag asks for a protected queue, and protectedMemory is reported as unsupported.
        if (pQueueInfo->flags != 0)
        {
            *pQueue = VK_NULL_HANDLE;
            return;
        }
        vkGetDeviceQueue(device, pQueueInfo->queueFamilyIndex, pQueueInfo->queueIndex, pQueue);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceExternalBufferProperties(
        VkPhysicalDevice, const VkPhysicalDeviceExternalBufferInfo*, VkExternalBufferProperties* pExternalBufferProperties)
    {
        pExternalBufferProperties->externalMemoryProperties = {};
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceExternalFenceProperties(
        VkPhysicalDevice, const VkPhysicalDeviceExternalFenceInfo*, VkExternalFenceProperties* pExternalFenceProperties)
    {
        pExternalFenceProperties->exportFromImportedHandleTypes = 0;
        pExternalFenceProperties->compatibleHandleTypes = 0;
        pExternalFenceProperties->externalFenceFeatures = 0;
    }

    // The host reports samplerYcbcrConversion as unsupported, so no valid caller reaches these.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateSamplerYcbcrConversion(VkDevice, const VkSamplerYcbcrConversionCreateInfo*,
                                                                                        const VkAllocationCallbacks*,
                                                                                        VkSamplerYcbcrConversion* pYcbcrConversion)
    {
        *pYcbcrConversion = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroySamplerYcbcrConversion(VkDevice, VkSamplerYcbcrConversion,
                                                                                     const VkAllocationCallbacks*)
    {
    }

    // The host reports bufferDeviceAddressCaptureReplay as unsupported, and without it the opaque address may be zero.
    __declspec(dllexport) VKAPI_ATTR uint64_t VKAPI_CALL vkGetBufferOpaqueCaptureAddress(VkDevice, const VkBufferDeviceAddressInfo*)
    {
        return 0;
    }

    __declspec(dllexport) VKAPI_ATTR uint64_t VKAPI_CALL
    vkGetDeviceMemoryOpaqueCaptureAddress(VkDevice, const VkDeviceMemoryOpaqueCaptureAddressInfo*)
    {
        return 0;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceToolProperties(VkPhysicalDevice, uint32_t* pToolCount,
                                                                                           VkPhysicalDeviceToolProperties*)
    {
        *pToolCount = 0;
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetRenderAreaGranularity(VkDevice device, VkRenderPass renderPass,
                                                                                VkExtent2D* pGranularity)
    {
        gb::get_render_area_granularity_request request{};
        request.device = to_object_id(device);
        request.render_pass = to_object_id(renderPass);

        gb::get_render_area_granularity_response response{};
        if (!bridge_call(gb::ioctl_get_render_area_granularity, &request, sizeof(request), &response, sizeof(response)) ||
            response.vk_result != VK_SUCCESS)
        {
            *pGranularity = {.width = 1, .height = 1};
            return;
        }
        *pGranularity = {.width = response.width, .height = response.height};
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreatePrivateDataSlot(VkDevice, const VkPrivateDataSlotCreateInfo*,
                                                                                 const VkAllocationCallbacks*,
                                                                                 VkPrivateDataSlot* pPrivateDataSlot)
    {
        auto& store = private_data();
        const std::lock_guard lock(store.mutex);
        *pPrivateDataSlot = to_handle<VkPrivateDataSlot>(store.next_slot++);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyPrivateDataSlot(VkDevice, VkPrivateDataSlot privateDataSlot,
                                                                              const VkAllocationCallbacks*)
    {
        auto& store = private_data();
        const std::lock_guard lock(store.mutex);
        const auto slot = to_object_id(privateDataSlot);
        std::erase_if(store.values, [slot](const auto& entry) { return std::get<2>(entry.first) == slot; });
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkSetPrivateData(VkDevice, VkObjectType objectType, uint64_t objectHandle,
                                                                          VkPrivateDataSlot privateDataSlot, uint64_t data)
    {
        auto& store = private_data();
        const std::lock_guard lock(store.mutex);
        store.values[{objectType, objectHandle, to_object_id(privateDataSlot)}] = data;
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPrivateData(VkDevice, VkObjectType objectType, uint64_t objectHandle,
                                                                      VkPrivateDataSlot privateDataSlot, uint64_t* pData)
    {
        auto& store = private_data();
        const std::lock_guard lock(store.mutex);
        const auto it = store.values.find({objectType, objectHandle, to_object_id(privateDataSlot)});
        *pData = it != store.values.end() ? it->second : 0;
    }

    // Core: no sparse residency support.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice, VkFormat, VkImageType,
                                                                                                    VkSampleCountFlagBits,
                                                                                                    VkImageUsageFlags, VkImageTiling,
                                                                                                    uint32_t* pPropertyCount,
                                                                                                    VkSparseImageFormatProperties*)
    {
        if (pPropertyCount)
        {
            *pPropertyCount = 0;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceSparseImageFormatProperties2(
        VkPhysicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2*, uint32_t* pPropertyCount, VkSparseImageFormatProperties2*)
    {
        if (pPropertyCount)
        {
            *pPropertyCount = 0;
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(
        VkPhysicalDevice physicalDevice, uint32_t* pPropertyCount, VkCooperativeMatrixPropertiesKHR* pProperties)
    {
        if (!pPropertyCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::physical_device_enumeration_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.max_count = pProperties ? *pPropertyCount : 0;
        request.has_entries = pProperties != nullptr;

        const size_t capacity = request.max_count;
        if (capacity > (SIZE_MAX - sizeof(gb::physical_device_enumeration_response)) / sizeof(gb::cooperative_matrix_property))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const size_t buffer_size = sizeof(gb::physical_device_enumeration_response) + capacity * sizeof(gb::cooperative_matrix_property);
        if (buffer_size > MAXDWORD)
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        std::vector<std::byte> buffer(buffer_size);
        if (!bridge_call(gb::ioctl_get_physical_device_cooperative_matrix_properties, &request, sizeof(request), buffer.data(),
                         static_cast<DWORD>(buffer.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::physical_device_enumeration_response*>(buffer.data());
        const uint32_t written = std::min<uint32_t>(response->count, request.max_count);
        const auto* entries =
            reinterpret_cast<const gb::cooperative_matrix_property*>(buffer.data() + sizeof(gb::physical_device_enumeration_response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pProperties[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
            pProperties[i].MSize = entries[i].m_size;
            pProperties[i].NSize = entries[i].n_size;
            pProperties[i].KSize = entries[i].k_size;
            pProperties[i].AType = static_cast<VkComponentTypeKHR>(entries[i].a_type);
            pProperties[i].BType = static_cast<VkComponentTypeKHR>(entries[i].b_type);
            pProperties[i].CType = static_cast<VkComponentTypeKHR>(entries[i].c_type);
            pProperties[i].ResultType = static_cast<VkComponentTypeKHR>(entries[i].result_type);
            pProperties[i].saturatingAccumulation = entries[i].saturating_accumulation;
            pProperties[i].scope = static_cast<VkScopeKHR>(entries[i].scope);
        }
        *pPropertyCount = response->count;
        return static_cast<VkResult>(response->vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceFragmentShadingRatesKHR(
        VkPhysicalDevice physicalDevice, uint32_t* pFragmentShadingRateCount, VkPhysicalDeviceFragmentShadingRateKHR* pFragmentShadingRates)
    {
        if (!pFragmentShadingRateCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::physical_device_enumeration_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.max_count = pFragmentShadingRates ? *pFragmentShadingRateCount : 0;
        request.has_entries = pFragmentShadingRates != nullptr;

        const size_t capacity = request.max_count;
        if (capacity > (SIZE_MAX - sizeof(gb::physical_device_enumeration_response)) / sizeof(gb::fragment_shading_rate))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const size_t buffer_size = sizeof(gb::physical_device_enumeration_response) + capacity * sizeof(gb::fragment_shading_rate);
        if (buffer_size > MAXDWORD)
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        std::vector<std::byte> buffer(buffer_size);
        if (!bridge_call(gb::ioctl_get_physical_device_fragment_shading_rates, &request, sizeof(request), buffer.data(),
                         static_cast<DWORD>(buffer.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::physical_device_enumeration_response*>(buffer.data());
        const uint32_t written = std::min<uint32_t>(response->count, request.max_count);
        const auto* entries =
            reinterpret_cast<const gb::fragment_shading_rate*>(buffer.data() + sizeof(gb::physical_device_enumeration_response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pFragmentShadingRates[i].sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_KHR;
            pFragmentShadingRates[i].sampleCounts = entries[i].sample_counts;
            pFragmentShadingRates[i].fragmentSize = {.width = entries[i].width, .height = entries[i].height};
        }
        *pFragmentShadingRateCount = response->count;
        return static_cast<VkResult>(response->vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(VkPhysicalDevice physicalDevice,
                                                                                                        uint32_t* pTimeDomainCount,
                                                                                                        VkTimeDomainKHR* pTimeDomains)
    {
        if (!pTimeDomainCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::physical_device_enumeration_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.max_count = pTimeDomains ? *pTimeDomainCount : 0;
        request.has_entries = pTimeDomains != nullptr;

        const size_t capacity = request.max_count;
        if (capacity > (SIZE_MAX - sizeof(gb::physical_device_enumeration_response)) / sizeof(uint32_t))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const size_t buffer_size = sizeof(gb::physical_device_enumeration_response) + capacity * sizeof(uint32_t);
        if (buffer_size > MAXDWORD)
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        std::vector<std::byte> buffer(buffer_size);
        if (!bridge_call(gb::ioctl_get_physical_device_calibrateable_time_domains, &request, sizeof(request), buffer.data(),
                         static_cast<DWORD>(buffer.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::physical_device_enumeration_response*>(buffer.data());
        const uint32_t written = std::min<uint32_t>(response->count, request.max_count);
        const auto* entries = reinterpret_cast<const uint32_t*>(buffer.data() + sizeof(gb::physical_device_enumeration_response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pTimeDomains[i] = static_cast<VkTimeDomainKHR>(entries[i]);
        }
        *pTimeDomainCount = response->count;
        return static_cast<VkResult>(response->vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPhysicalDeviceCalibrateableTimeDomainsEXT(VkPhysicalDevice physicalDevice,
                                                                                                        uint32_t* pTimeDomainCount,
                                                                                                        VkTimeDomainKHR* pTimeDomains)
    {
        return vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(physicalDevice, pTimeDomainCount, pTimeDomains);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetCalibratedTimestampsKHR(VkDevice device, uint32_t timestampCount,
                                                                                      const VkCalibratedTimestampInfoKHR* pTimestampInfos,
                                                                                      uint64_t* pTimestamps, uint64_t* pMaxDeviation)
    {
        if (timestampCount == 0 || !pTimestampInfos || !pTimestamps || !pMaxDeviation)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (timestampCount > (MAXDWORD - sizeof(gb::get_calibrated_timestamps_response)) / sizeof(uint64_t))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        gb::get_calibrated_timestamps_request request{};
        request.device = to_object_id(device);
        request.timestamp_count = timestampCount;

        const size_t input_size = sizeof(request) + static_cast<size_t>(timestampCount) * sizeof(uint32_t);
        std::vector<std::byte> input(input_size);
        std::memcpy(input.data(), &request, sizeof(request));
        for (uint32_t i = 0; i < timestampCount; ++i)
        {
            const auto time_domain = static_cast<uint32_t>(pTimestampInfos[i].timeDomain);
            std::memcpy(input.data() + sizeof(request) + static_cast<size_t>(i) * sizeof(time_domain), &time_domain, sizeof(time_domain));
        }

        const size_t output_size = sizeof(gb::get_calibrated_timestamps_response) + static_cast<size_t>(timestampCount) * sizeof(uint64_t);
        std::vector<std::byte> output(output_size);
        if (!bridge_call(gb::ioctl_get_calibrated_timestamps, input.data(), static_cast<DWORD>(input.size()), output.data(),
                         static_cast<DWORD>(output.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::get_calibrated_timestamps_response*>(output.data());
        *pMaxDeviation = response->max_deviation;
        std::memcpy(pTimestamps, output.data() + sizeof(*response), static_cast<size_t>(timestampCount) * sizeof(uint64_t));
        return static_cast<VkResult>(response->vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetCalibratedTimestampsEXT(VkDevice device, uint32_t timestampCount,
                                                                                      const VkCalibratedTimestampInfoKHR* pTimestampInfos,
                                                                                      uint64_t* pTimestamps, uint64_t* pMaxDeviation)
    {
        return vkGetCalibratedTimestampsKHR(device, timestampCount, pTimestampInfos, pTimestamps, pMaxDeviation);
    }

    // VK_KHR_get_surface_capabilities2 / VK_EXT_surface_maintenance1: delegate to the KHR queries.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
    vkGetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo,
                                               VkSurfaceCapabilities2KHR* pSurfaceCapabilities)
    {
        if (!pSurfaceInfo || !pSurfaceCapabilities)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice, pSurfaceInfo->surface, &pSurfaceCapabilities->surfaceCapabilities);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
    vkGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo,
                                          uint32_t* pSurfaceFormatCount, VkSurfaceFormat2KHR* pSurfaceFormats)
    {
        if (!pSurfaceInfo || !pSurfaceFormatCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (!pSurfaceFormats)
        {
            return vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, pSurfaceInfo->surface, pSurfaceFormatCount, nullptr);
        }

        std::vector<VkSurfaceFormatKHR> formats(*pSurfaceFormatCount);
        uint32_t count = *pSurfaceFormatCount;
        const VkResult result = vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, pSurfaceInfo->surface, &count, formats.data());
        for (uint32_t i = 0; i < count; ++i)
        {
            pSurfaceFormats[i].surfaceFormat = formats[i];
        }
        *pSurfaceFormatCount = count;
        return result;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
    vkGetPhysicalDeviceSurfacePresentModes2EXT(VkPhysicalDevice physicalDevice, const VkPhysicalDeviceSurfaceInfo2KHR* pSurfaceInfo,
                                               uint32_t* pPresentModeCount, VkPresentModeKHR* pPresentModes)
    {
        if (!pSurfaceInfo || !pPresentModeCount)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, pSurfaceInfo->surface, pPresentModeCount, pPresentModes);
    }

    // VK_EXT_debug_utils: accepted but not modeled (labels/messengers are no-ops).
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginDebugUtilsLabelEXT(VkCommandBuffer, const VkDebugUtilsLabelEXT*)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndDebugUtilsLabelEXT(VkCommandBuffer)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer, const VkDebugUtilsLabelEXT*)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkQueueBeginDebugUtilsLabelEXT(VkQueue, const VkDebugUtilsLabelEXT*)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkQueueEndDebugUtilsLabelEXT(VkQueue)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkQueueInsertDebugUtilsLabelEXT(VkQueue, const VkDebugUtilsLabelEXT*)
    {
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkSetDebugUtilsObjectNameEXT(VkDevice, const VkDebugUtilsObjectNameInfoEXT*)
    {
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkSetDebugUtilsObjectTagEXT(VkDevice, const VkDebugUtilsObjectTagInfoEXT*)
    {
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateDebugUtilsMessengerEXT(VkInstance,
                                                                                        const VkDebugUtilsMessengerCreateInfoEXT*,
                                                                                        const VkAllocationCallbacks*,
                                                                                        VkDebugUtilsMessengerEXT* pMessenger)
    {
        if (pMessenger)
        {
            *pMessenger = to_handle<VkDebugUtilsMessengerEXT>(1);
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyDebugUtilsMessengerEXT(VkInstance, VkDebugUtilsMessengerEXT,
                                                                                     const VkAllocationCallbacks*)
    {
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkSubmitDebugUtilsMessageEXT(VkInstance, VkDebugUtilsMessageSeverityFlagBitsEXT,
                                                                                  VkDebugUtilsMessageTypeFlagsEXT,
                                                                                  const VkDebugUtilsMessengerCallbackDataEXT*)
    {
    }

    // Kept for loader compatibility; the extension is hidden from bridge-backed devices.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkReleaseSwapchainImagesEXT(VkDevice, const VkReleaseSwapchainImagesInfoEXT*)
    {
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
                                                                                              const char* /*pLayerName*/,
                                                                                              uint32_t* pPropertyCount,
                                                                                              VkExtensionProperties* pProperties)
    {
        if (!pPropertyCount)
        {
            return VK_INCOMPLETE;
        }

        gb::enumerate_device_extension_properties_request request{};
        request.physical_device = to_object_id(physicalDevice);
        request.max_count = pProperties ? *pPropertyCount : 0;

        std::vector<std::byte> buffer(sizeof(gb::enumerate_device_extension_properties_response) +
                                      static_cast<size_t>(request.max_count) * sizeof(VkExtensionProperties));
        if (!bridge_call(gb::ioctl_enumerate_device_extension_properties, &request, sizeof(request), buffer.data(),
                         static_cast<DWORD>(buffer.size())))
        {
            *pPropertyCount = 0;
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::enumerate_device_extension_properties_response*>(buffer.data());
        if (response->vk_result != VK_SUCCESS)
        {
            *pPropertyCount = 0;
            return static_cast<VkResult>(response->vk_result);
        }

        if (!pProperties)
        {
            *pPropertyCount = response->count;
            return VK_SUCCESS;
        }

        const uint32_t written = (response->count < *pPropertyCount) ? response->count : *pPropertyCount;
        const auto* extensions =
            reinterpret_cast<const VkExtensionProperties*>(buffer.data() + sizeof(gb::enumerate_device_extension_properties_response));
        for (uint32_t i = 0; i < written; ++i)
        {
            pProperties[i] = extensions[i];
        }
        *pPropertyCount = written;
        return written < response->count ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                                                              const VkAllocationCallbacks*, VkSwapchainKHR* pSwapchain)
    {
        gb::create_swapchain_request request{};
        request.device = to_object_id(device);
        request.surface = to_object_id(pCreateInfo->surface);
        request.old_swapchain = to_object_id(pCreateInfo->oldSwapchain);
        request.flags = pCreateInfo->flags;
        request.format = static_cast<uint32_t>(pCreateInfo->imageFormat);
        request.color_space = static_cast<uint32_t>(pCreateInfo->imageColorSpace);
        request.width = pCreateInfo->imageExtent.width;
        request.height = pCreateInfo->imageExtent.height;
        request.image_array_layers = pCreateInfo->imageArrayLayers;
        request.min_image_count = pCreateInfo->minImageCount;
        request.image_usage = pCreateInfo->imageUsage;
        request.sharing_mode = static_cast<uint32_t>(pCreateInfo->imageSharingMode);
        request.queue_family_index_count = pCreateInfo->queueFamilyIndexCount;
        request.pre_transform = pCreateInfo->preTransform;
        request.composite_alpha = pCreateInfo->compositeAlpha;
        request.present_mode = static_cast<uint32_t>(pCreateInfo->presentMode);
        request.clipped = pCreateInfo->clipped;

        std::vector<uint8_t> message(sizeof(request) + static_cast<size_t>(request.queue_family_index_count) * sizeof(uint32_t));
        std::memcpy(message.data(), &request, sizeof(request));
        if (request.queue_family_index_count > 0 && pCreateInfo->pQueueFamilyIndices)
        {
            std::memcpy(message.data() + sizeof(request), pCreateInfo->pQueueFamilyIndices,
                        static_cast<size_t>(request.queue_family_index_count) * sizeof(uint32_t));
        }

        gb::create_swapchain_response response{};
        if (!bridge_call(gb::ioctl_create_swapchain, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pSwapchain = to_handle<VkSwapchainKHR>(response.swapchain);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                                           const VkAllocationCallbacks*)
    {
        if (!swapchain)
        {
            return;
        }
        gb::destroy_swapchain_request request{};
        request.device = to_object_id(device);
        request.swapchain = to_object_id(swapchain);
        bridge_call(gb::ioctl_destroy_swapchain, &request, sizeof(request), nullptr, 0);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetSwapchainImagesKHR(VkDevice, VkSwapchainKHR swapchain,
                                                                                 uint32_t* pSwapchainImageCount, VkImage* pSwapchainImages)
    {
        const uint32_t capacity = pSwapchainImages ? *pSwapchainImageCount : 0;

        gb::get_swapchain_images_request request{};
        request.swapchain = to_object_id(swapchain);
        request.max_count = capacity;

        std::vector<uint8_t> out(sizeof(gb::get_swapchain_images_response) + capacity * sizeof(gb::object_id));
        if (!bridge_call(gb::ioctl_get_swapchain_images, &request, sizeof(request), out.data(), static_cast<DWORD>(out.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::get_swapchain_images_response header{};
        std::memcpy(&header, out.data(), sizeof(header));
        if (header.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(header.vk_result);
        }

        if (!pSwapchainImages)
        {
            *pSwapchainImageCount = header.count;
            return VK_SUCCESS;
        }

        const uint32_t to_write = (header.count < capacity) ? header.count : capacity;
        const auto* ids = reinterpret_cast<const gb::object_id*>(out.data() + sizeof(header));
        for (uint32_t i = 0; i < to_write; ++i)
        {
            pSwapchainImages[i] = to_handle<VkImage>(ids[i]);
        }
        *pSwapchainImageCount = to_write;
        return (to_write < header.count) ? VK_INCOMPLETE : VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkAcquireNextImageKHR(VkDevice, VkSwapchainKHR swapchain, uint64_t timeout,
                                                                               VkSemaphore semaphore, VkFence fence, uint32_t* pImageIndex)
    {
        gb::acquire_next_image_request request{};
        request.swapchain = to_object_id(swapchain);
        request.timeout = timeout;
        request.semaphore = to_object_id(semaphore);
        request.fence = to_object_id(fence);

        gb::acquire_next_image_response response{};
        if (!bridge_call(gb::ioctl_acquire_next_image, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_OUT_OF_DATE_KHR;
        }
        const auto result = static_cast<VkResult>(response.vk_result);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
        {
            *pImageIndex = response.image_index;
        }
        return result;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo)
    {
        VkResult overall = VK_SUCCESS;
        for (uint32_t i = 0; i < pPresentInfo->swapchainCount; ++i)
        {
            const uint32_t wait_count = i == 0 ? pPresentInfo->waitSemaphoreCount : 0;
            std::vector<uint8_t> message(sizeof(gb::queue_present_request) + static_cast<size_t>(wait_count) * sizeof(gb::object_id));
            auto* request = reinterpret_cast<gb::queue_present_request*>(message.data());
            request->queue = to_object_id(queue);
            request->swapchain = to_object_id(pPresentInfo->pSwapchains[i]);
            request->image_index = pPresentInfo->pImageIndices[i];
            request->wait_semaphore_count = wait_count;

            auto* waits = reinterpret_cast<gb::object_id*>(message.data() + sizeof(*request));
            for (uint32_t wait_index = 0; wait_index < wait_count; ++wait_index)
            {
                waits[wait_index] = to_object_id(pPresentInfo->pWaitSemaphores[wait_index]);
            }

            gb::result_response response{};
            const bool ok =
                bridge_call(gb::ioctl_queue_present, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response));
            const VkResult result = ok ? static_cast<VkResult>(response.vk_result) : VK_ERROR_INITIALIZATION_FAILED;
            if (pPresentInfo->pResults)
            {
                pPresentInfo->pResults[i] = result;
            }
            if (result != VK_SUCCESS)
            {
                overall = result;
            }
        }
        return overall;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo,
                                                                              const VkAllocationCallbacks*, VkShaderModule* pShaderModule)
    {
        if (pCreateInfo->codeSize > UINT32_MAX - sizeof(gb::create_shader_module_request))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        const auto code_size = static_cast<uint32_t>(pCreateInfo->codeSize);
        std::vector<uint8_t> message(sizeof(gb::create_shader_module_request) + code_size);
        gb::create_shader_module_request header{};
        header.device = to_object_id(device);
        header.code_size = code_size;
        header.flags = static_cast<uint32_t>(pCreateInfo->flags);
        std::memcpy(message.data(), &header, sizeof(header));
        std::memcpy(message.data() + sizeof(header), pCreateInfo->pCode, code_size);

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_shader_module, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pShaderModule = to_handle<VkShaderModule>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule,
                                                                           const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_shader_module, device, shaderModule);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetShaderModuleIdentifierEXT(VkDevice device, VkShaderModule shaderModule,
                                                                                    VkShaderModuleIdentifierEXT* pIdentifier)
    {
        gb::device_child_request request{};
        request.device = to_object_id(device);
        request.object = to_object_id(shaderModule);

        gb::shader_module_identifier_response response{};
        if (!bridge_call(gb::ioctl_get_shader_module_identifier, &request, sizeof(request), &response, sizeof(response)) ||
            response.vk_result != VK_SUCCESS)
        {
            pIdentifier->identifierSize = 0;
            return;
        }

        pIdentifier->identifierSize = std::min<uint32_t>(response.identifier_size, VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT);
        std::memcpy(pIdentifier->identifier, response.identifier.data(), pIdentifier->identifierSize);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetShaderModuleCreateInfoIdentifierEXT(VkDevice device,
                                                                                              const VkShaderModuleCreateInfo* pCreateInfo,
                                                                                              VkShaderModuleIdentifierEXT* pIdentifier)
    {
        pIdentifier->identifierSize = 0;
        if (pCreateInfo->codeSize > UINT32_MAX - sizeof(gb::create_shader_module_request))
        {
            return;
        }

        const auto code_size = static_cast<uint32_t>(pCreateInfo->codeSize);
        std::vector<uint8_t> message(sizeof(gb::create_shader_module_request) + code_size);
        gb::create_shader_module_request header{};
        header.device = to_object_id(device);
        header.code_size = code_size;
        header.flags = static_cast<uint32_t>(pCreateInfo->flags);
        std::memcpy(message.data(), &header, sizeof(header));
        std::memcpy(message.data() + sizeof(header), pCreateInfo->pCode, code_size);

        gb::shader_module_identifier_response response{};
        if (!bridge_call(gb::ioctl_get_shader_module_create_info_identifier, message.data(), static_cast<DWORD>(message.size()), &response,
                         sizeof(response)) ||
            response.vk_result != VK_SUCCESS)
        {
            return;
        }

        pIdentifier->identifierSize = std::min<uint32_t>(response.identifier_size, VK_MAX_SHADER_MODULE_IDENTIFIER_SIZE_EXT);
        std::memcpy(pIdentifier->identifier, response.identifier.data(), pIdentifier->identifierSize);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo,
                                                                           const VkAllocationCallbacks*, VkImageView* pView)
    {
        gb::create_image_view_request request{};
        request.device = to_object_id(device);
        request.image = to_object_id(pCreateInfo->image);
        request.format = static_cast<uint32_t>(pCreateInfo->format);
        request.aspect_mask = pCreateInfo->subresourceRange.aspectMask;
        request.view_type = static_cast<uint32_t>(pCreateInfo->viewType);
        request.base_mip_level = pCreateInfo->subresourceRange.baseMipLevel;
        request.level_count = pCreateInfo->subresourceRange.levelCount;
        request.base_array_layer = pCreateInfo->subresourceRange.baseArrayLayer;
        request.layer_count = pCreateInfo->subresourceRange.layerCount;
        request.swizzle_r = static_cast<uint32_t>(pCreateInfo->components.r);
        request.swizzle_g = static_cast<uint32_t>(pCreateInfo->components.g);
        request.swizzle_b = static_cast<uint32_t>(pCreateInfo->components.b);
        request.swizzle_a = static_cast<uint32_t>(pCreateInfo->components.a);

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_image_view, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pView = to_handle<VkImageView>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyImageView(VkDevice device, VkImageView imageView,
                                                                        const VkAllocationCallbacks*)
    {
        if (!imageView)
        {
            return;
        }
        const gb::device_child_request request{.device = to_object_id(device), .object = to_object_id(imageView)};
        if (!queue_in_ring(gb::command::destroy_image_view, &request, sizeof(request)))
        {
            destroy_device_child(gb::ioctl_destroy_image_view, device, imageView);
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* pCreateInfo,
                                                                            const VkAllocationCallbacks*, VkRenderPass* pRenderPass)
    {
        const auto* multiview =
            find_in_chain<VkRenderPassMultiviewCreateInfo>(pCreateInfo->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO);
        const auto* input_aspects = find_in_chain<VkRenderPassInputAttachmentAspectCreateInfo>(
            pCreateInfo->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO);

        render_pass_description description{};
        description.flags = pCreateInfo->flags;

        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i)
        {
            const auto& a = pCreateInfo->pAttachments[i];
            description.attachments.push_back(gb::render_pass_attachment{
                .flags = a.flags,
                .format = static_cast<uint32_t>(a.format),
                .samples = static_cast<uint32_t>(a.samples),
                .load_op = static_cast<uint32_t>(a.loadOp),
                .store_op = static_cast<uint32_t>(a.storeOp),
                .stencil_load_op = static_cast<uint32_t>(a.stencilLoadOp),
                .stencil_store_op = static_cast<uint32_t>(a.stencilStoreOp),
                .initial_layout = static_cast<uint32_t>(a.initialLayout),
                .final_layout = static_cast<uint32_t>(a.finalLayout),
                .has_stencil_layouts = 0,
                .stencil_initial_layout = 0,
                .stencil_final_layout = 0,
            });
        }

        // vkCreateRenderPass2 requires an aspect mask on every input attachment, which version 1 render passes only
        // name through VkRenderPassInputAttachmentAspectCreateInfo; otherwise all aspects of the format are implied.
        const auto input_aspect = [&](const uint32_t subpass, const uint32_t index, const uint32_t attachment) -> VkImageAspectFlags {
            if (input_aspects)
            {
                for (uint32_t i = 0; i < input_aspects->aspectReferenceCount; ++i)
                {
                    const auto& r = input_aspects->pAspectReferences[i];
                    if (r.subpass == subpass && r.inputAttachmentIndex == index)
                    {
                        return r.aspectMask;
                    }
                }
            }
            return attachment == VK_ATTACHMENT_UNUSED ? 0 : format_aspects(pCreateInfo->pAttachments[attachment].format);
        };

        for (uint32_t i = 0; i < pCreateInfo->subpassCount; ++i)
        {
            const auto& sp = pCreateInfo->pSubpasses[i];
            description.subpasses.push_back(gb::render_pass_subpass{
                .flags = sp.flags,
                .bind_point = static_cast<uint32_t>(sp.pipelineBindPoint),
                .view_mask = (multiview && i < multiview->subpassCount) ? multiview->pViewMasks[i] : 0,
                .input_count = sp.inputAttachmentCount,
                .color_count = sp.colorAttachmentCount,
                .has_color_resolve = sp.pResolveAttachments ? 1u : 0u,
                .has_depth_stencil = sp.pDepthStencilAttachment ? 1u : 0u,
                .has_depth_stencil_resolve = 0,
                .depth_resolve_mode = 0,
                .stencil_resolve_mode = 0,
                .preserve_count = sp.preserveAttachmentCount,
                .reserved = 0,
            });

            for (uint32_t j = 0; j < sp.inputAttachmentCount; ++j)
            {
                const auto& r = sp.pInputAttachments[j];
                description.add_reference(r.attachment, r.layout, input_aspect(i, j, r.attachment), VK_IMAGE_LAYOUT_UNDEFINED);
            }
            for (uint32_t j = 0; j < sp.colorAttachmentCount; ++j)
            {
                description.add_reference(sp.pColorAttachments[j].attachment, sp.pColorAttachments[j].layout, 0, VK_IMAGE_LAYOUT_UNDEFINED);
            }
            for (uint32_t j = 0; sp.pResolveAttachments && j < sp.colorAttachmentCount; ++j)
            {
                description.add_reference(sp.pResolveAttachments[j].attachment, sp.pResolveAttachments[j].layout, 0,
                                          VK_IMAGE_LAYOUT_UNDEFINED);
            }
            if (sp.pDepthStencilAttachment)
            {
                description.add_reference(sp.pDepthStencilAttachment->attachment, sp.pDepthStencilAttachment->layout, 0,
                                          VK_IMAGE_LAYOUT_UNDEFINED);
            }
            description.preserves.insert(description.preserves.end(), sp.pPreserveAttachments,
                                         sp.pPreserveAttachments + sp.preserveAttachmentCount);
        }

        for (uint32_t i = 0; i < pCreateInfo->dependencyCount; ++i)
        {
            const auto& d = pCreateInfo->pDependencies[i];
            description.dependencies.push_back(gb::render_pass_dependency{
                .src_subpass = d.srcSubpass,
                .dst_subpass = d.dstSubpass,
                .src_stage_mask = d.srcStageMask,
                .dst_stage_mask = d.dstStageMask,
                .src_access_mask = d.srcAccessMask,
                .dst_access_mask = d.dstAccessMask,
                .flags = d.dependencyFlags,
                .view_offset = (multiview && i < multiview->dependencyCount) ? multiview->pViewOffsets[i] : 0,
                .has_memory_barrier2 = 0,
                .reserved = 0,
                .src_stage_mask2 = 0,
                .dst_stage_mask2 = 0,
                .src_access_mask2 = 0,
                .dst_access_mask2 = 0,
            });
        }

        if (multiview)
        {
            description.correlated_view_masks.assign(multiview->pCorrelationMasks,
                                                     multiview->pCorrelationMasks + multiview->correlationMaskCount);
        }

        return create_render_pass(device, description, pRenderPass);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* pCreateInfo,
                                                                             const VkAllocationCallbacks*, VkRenderPass* pRenderPass)
    {
        render_pass_description description{};
        description.flags = pCreateInfo->flags;

        for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i)
        {
            const auto& a = pCreateInfo->pAttachments[i];
            const auto* stencil =
                find_in_chain<VkAttachmentDescriptionStencilLayout>(a.pNext, VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT);
            description.attachments.push_back(gb::render_pass_attachment{
                .flags = a.flags,
                .format = static_cast<uint32_t>(a.format),
                .samples = static_cast<uint32_t>(a.samples),
                .load_op = static_cast<uint32_t>(a.loadOp),
                .store_op = static_cast<uint32_t>(a.storeOp),
                .stencil_load_op = static_cast<uint32_t>(a.stencilLoadOp),
                .stencil_store_op = static_cast<uint32_t>(a.stencilStoreOp),
                .initial_layout = static_cast<uint32_t>(a.initialLayout),
                .final_layout = static_cast<uint32_t>(a.finalLayout),
                .has_stencil_layouts = stencil ? 1u : 0u,
                .stencil_initial_layout = stencil ? static_cast<uint32_t>(stencil->stencilInitialLayout) : 0,
                .stencil_final_layout = stencil ? static_cast<uint32_t>(stencil->stencilFinalLayout) : 0,
            });
        }

        for (uint32_t i = 0; i < pCreateInfo->subpassCount; ++i)
        {
            const auto& sp = pCreateInfo->pSubpasses[i];
            const auto* resolve = find_in_chain<VkSubpassDescriptionDepthStencilResolve>(
                sp.pNext, VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE);
            const bool has_depth_stencil_resolve = resolve && resolve->pDepthStencilResolveAttachment;
            description.subpasses.push_back(gb::render_pass_subpass{
                .flags = sp.flags,
                .bind_point = static_cast<uint32_t>(sp.pipelineBindPoint),
                .view_mask = sp.viewMask,
                .input_count = sp.inputAttachmentCount,
                .color_count = sp.colorAttachmentCount,
                .has_color_resolve = sp.pResolveAttachments ? 1u : 0u,
                .has_depth_stencil = sp.pDepthStencilAttachment ? 1u : 0u,
                .has_depth_stencil_resolve = has_depth_stencil_resolve ? 1u : 0u,
                .depth_resolve_mode = resolve ? static_cast<uint32_t>(resolve->depthResolveMode) : 0,
                .stencil_resolve_mode = resolve ? static_cast<uint32_t>(resolve->stencilResolveMode) : 0,
                .preserve_count = sp.preserveAttachmentCount,
                .reserved = 0,
            });

            for (uint32_t j = 0; j < sp.inputAttachmentCount; ++j)
            {
                description.add_reference(sp.pInputAttachments[j]);
            }
            for (uint32_t j = 0; j < sp.colorAttachmentCount; ++j)
            {
                description.add_reference(sp.pColorAttachments[j]);
            }
            for (uint32_t j = 0; sp.pResolveAttachments && j < sp.colorAttachmentCount; ++j)
            {
                description.add_reference(sp.pResolveAttachments[j]);
            }
            if (sp.pDepthStencilAttachment)
            {
                description.add_reference(*sp.pDepthStencilAttachment);
            }
            if (has_depth_stencil_resolve)
            {
                description.add_reference(*resolve->pDepthStencilResolveAttachment);
            }
            description.preserves.insert(description.preserves.end(), sp.pPreserveAttachments,
                                         sp.pPreserveAttachments + sp.preserveAttachmentCount);
        }

        for (uint32_t i = 0; i < pCreateInfo->dependencyCount; ++i)
        {
            const auto& d = pCreateInfo->pDependencies[i];
            const auto* barrier = find_in_chain<VkMemoryBarrier2>(d.pNext, VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
            description.dependencies.push_back(gb::render_pass_dependency{
                .src_subpass = d.srcSubpass,
                .dst_subpass = d.dstSubpass,
                .src_stage_mask = d.srcStageMask,
                .dst_stage_mask = d.dstStageMask,
                .src_access_mask = d.srcAccessMask,
                .dst_access_mask = d.dstAccessMask,
                .flags = d.dependencyFlags,
                .view_offset = d.viewOffset,
                .has_memory_barrier2 = barrier ? 1u : 0u,
                .reserved = 0,
                .src_stage_mask2 = barrier ? barrier->srcStageMask : 0,
                .dst_stage_mask2 = barrier ? barrier->dstStageMask : 0,
                .src_access_mask2 = barrier ? barrier->srcAccessMask : 0,
                .dst_access_mask2 = barrier ? barrier->dstAccessMask : 0,
            });
        }

        description.correlated_view_masks.assign(pCreateInfo->pCorrelatedViewMasks,
                                                 pCreateInfo->pCorrelatedViewMasks + pCreateInfo->correlatedViewMaskCount);

        return create_render_pass(device, description, pRenderPass);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyRenderPass(VkDevice device, VkRenderPass renderPass,
                                                                         const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_render_pass, device, renderPass);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* pCreateInfo,
                                                                             const VkAllocationCallbacks*, VkFramebuffer* pFramebuffer)
    {
        gb::create_framebuffer_request request{};
        request.device = to_object_id(device);
        request.render_pass = to_object_id(pCreateInfo->renderPass);
        request.flags = pCreateInfo->flags;
        request.attachment_count = pCreateInfo->attachmentCount;
        request.width = pCreateInfo->width;
        request.height = pCreateInfo->height;
        request.layers = pCreateInfo->layers;

        std::vector<uint8_t> message{};
        append_bytes(message, &request, sizeof(request));

        if (pCreateInfo->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)
        {
            const auto* images = find_in_chain<VkFramebufferAttachmentsCreateInfo>(pCreateInfo->pNext,
                                                                                   VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO);
            if (!images || images->attachmentImageInfoCount != pCreateInfo->attachmentCount)
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            for (uint32_t i = 0; i < images->attachmentImageInfoCount; ++i)
            {
                const auto& info = images->pAttachmentImageInfos[i];
                const gb::framebuffer_attachment_image image{
                    .flags = info.flags,
                    .usage = info.usage,
                    .width = info.width,
                    .height = info.height,
                    .layer_count = info.layerCount,
                    .view_format_count = info.viewFormatCount,
                };
                append_bytes(message, &image, sizeof(image));
            }
            for (uint32_t i = 0; i < images->attachmentImageInfoCount; ++i)
            {
                const auto& info = images->pAttachmentImageInfos[i];
                append_bytes(message, info.pViewFormats, static_cast<size_t>(info.viewFormatCount) * sizeof(VkFormat));
            }
        }
        else
        {
            for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i)
            {
                const gb::object_id view = to_object_id(pCreateInfo->pAttachments[i]);
                append_bytes(message, &view, sizeof(view));
            }
        }

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_framebuffer, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pFramebuffer = to_handle<VkFramebuffer>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
                                                                          const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_framebuffer, device, framebuffer);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreatePipelineLayout(VkDevice device,
                                                                                const VkPipelineLayoutCreateInfo* pCreateInfo,
                                                                                const VkAllocationCallbacks*,
                                                                                VkPipelineLayout* pPipelineLayout)
    {
        gb::create_pipeline_layout_request request{};
        request.device = to_object_id(device);
        // One push-constant block from offset 0 is modeled: OR the stages, take the widest extent.
        for (uint32_t i = 0; i < pCreateInfo->pushConstantRangeCount; ++i)
        {
            const VkPushConstantRange& r = pCreateInfo->pPushConstantRanges[i];
            request.push_constant_stages |= r.stageFlags;
            request.push_constant_size = std::max(request.push_constant_size, r.offset + r.size);
        }
        request.set_layout_count = pCreateInfo->setLayoutCount;
        request.flags = static_cast<uint32_t>(pCreateInfo->flags);

        // The descriptor-set-layout ids trail the header.
        std::vector<uint8_t> message(sizeof(request) + static_cast<size_t>(request.set_layout_count) * sizeof(gb::object_id));
        std::memcpy(message.data(), &request, sizeof(request));
        for (uint32_t i = 0; i < request.set_layout_count; ++i)
        {
            const gb::object_id id = to_object_id(pCreateInfo->pSetLayouts[i]);
            std::memcpy(message.data() + sizeof(request) + i * sizeof(id), &id, sizeof(id));
        }

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_pipeline_layout, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pPipelineLayout = to_handle<VkPipelineLayout>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout pipelineLayout,
                                                                             const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_pipeline_layout, device, pipelineLayout);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateDescriptorSetLayout(VkDevice device,
                                                                                     const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                                                                     const VkAllocationCallbacks*,
                                                                                     VkDescriptorSetLayout* pSetLayout)
    {
        gb::create_descriptor_set_layout_request header{};
        header.device = to_object_id(device);
        header.binding_count = pCreateInfo->bindingCount;
        header.flags = pCreateInfo->flags;

        const VkDescriptorSetLayoutBindingFlagsCreateInfo* binding_flags = nullptr;
        for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO)
            {
                binding_flags = reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo*>(next);
                break;
            }
        }

        std::vector<uint8_t> message(sizeof(header) +
                                     static_cast<size_t>(header.binding_count) * sizeof(gb::descriptor_set_layout_binding));
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < header.binding_count; ++i)
        {
            const VkDescriptorSetLayoutBinding& b = pCreateInfo->pBindings[i];
            gb::descriptor_set_layout_binding wire{};
            wire.binding = b.binding;
            wire.descriptor_type = static_cast<uint32_t>(b.descriptorType);
            wire.descriptor_count = b.descriptorCount;
            wire.stage_flags = b.stageFlags;
            if (binding_flags && i < binding_flags->bindingCount)
            {
                wire.binding_flags = binding_flags->pBindingFlags[i];
            }
            std::memcpy(message.data() + sizeof(header) + i * sizeof(wire), &wire, sizeof(wire));
        }
        header.mutable_types = append_mutable_descriptor_types(message, pCreateInfo->pNext);
        std::memcpy(message.data(), &header, sizeof(header));

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_descriptor_set_layout, message.data(), static_cast<DWORD>(message.size()), &response,
                         sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pSetLayout = to_handle<VkDescriptorSetLayout>(response.object);

        const bool host_allocated =
            std::any_of(
                pCreateInfo->pBindings, pCreateInfo->pBindings + pCreateInfo->bindingCount,
                [](const VkDescriptorSetLayoutBinding& b) { return b.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK; }) ||
            (binding_flags &&
             std::any_of(binding_flags->pBindingFlags, binding_flags->pBindingFlags + binding_flags->bindingCount,
                         [](const VkDescriptorBindingFlags f) { return (f & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT) != 0; }));
        if (host_allocated)
        {
            std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
            host_allocated_layouts().insert(response.object);
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyDescriptorSetLayout(VkDevice device,
                                                                                  VkDescriptorSetLayout descriptorSetLayout,
                                                                                  const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_descriptor_set_layout, device, descriptorSetLayout);
        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        host_allocated_layouts().erase(to_object_id(descriptorSetLayout));
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateDescriptorPool(VkDevice device,
                                                                                const VkDescriptorPoolCreateInfo* pCreateInfo,
                                                                                const VkAllocationCallbacks*,
                                                                                VkDescriptorPool* pDescriptorPool)
    {
        gb::create_descriptor_pool_request header{};
        header.device = to_object_id(device);
        header.max_sets = pCreateInfo->maxSets;
        header.pool_size_count = pCreateInfo->poolSizeCount;
        header.flags = pCreateInfo->flags;
        for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO)
            {
                const auto* inline_uniform_blocks = reinterpret_cast<const VkDescriptorPoolInlineUniformBlockCreateInfo*>(next);
                header.max_inline_uniform_block_bindings = inline_uniform_blocks->maxInlineUniformBlockBindings;
                break;
            }
        }

        std::vector<uint8_t> message(sizeof(header) + static_cast<size_t>(header.pool_size_count) * sizeof(gb::descriptor_pool_size));
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < header.pool_size_count; ++i)
        {
            gb::descriptor_pool_size wire{};
            wire.descriptor_type = static_cast<uint32_t>(pCreateInfo->pPoolSizes[i].type);
            wire.descriptor_count = pCreateInfo->pPoolSizes[i].descriptorCount;
            std::memcpy(message.data() + sizeof(header) + i * sizeof(wire), &wire, sizeof(wire));
        }
        header.mutable_types = append_mutable_descriptor_types(message, pCreateInfo->pNext);
        std::memcpy(message.data(), &header, sizeof(header));

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_descriptor_pool, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }
        *pDescriptorPool = to_handle<VkDescriptorPool>(response.object);

        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        descriptor_pools()[response.object] = {
            .max_sets = pCreateInfo->maxSets,
            .allocated = 0,
            .frees_sets = (pCreateInfo->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT) != 0,
        };
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
                                                                             const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_descriptor_pool, device, descriptorPool);
        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        descriptor_pools().erase(to_object_id(descriptorPool));
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkResetDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool,
                                                                               VkDescriptorPoolResetFlags flags)
    {
        gb::reset_descriptor_pool_request request{};
        request.device = to_object_id(device);
        request.descriptor_pool = to_object_id(descriptorPool);
        request.flags = flags;

        // Queued behind the allocations from the pool that are still pending, which the host makes first.
        {
            std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
            if (ring_take_pending_descriptor_updates() && ring_append(gb::command::reset_descriptor_pool, &request, sizeof(request)))
            {
                if (const auto pool = descriptor_pools().find(request.descriptor_pool); pool != descriptor_pools().end())
                {
                    pool->second.allocated = 0;
                }
                return VK_SUCCESS;
            }
        }

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_reset_descriptor_pool, &request, sizeof(request), &response, sizeof(response)) ||
            response.vk_result != VK_SUCCESS)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        if (const auto pool = descriptor_pools().find(request.descriptor_pool); pool != descriptor_pools().end())
        {
            pool->second.allocated = 0;
        }
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkAllocateDescriptorSets(VkDevice device,
                                                                                  const VkDescriptorSetAllocateInfo* pAllocateInfo,
                                                                                  VkDescriptorSet* pDescriptorSets)
    {
        const uint32_t count = pAllocateInfo->descriptorSetCount;
        const VkDescriptorSetVariableDescriptorCountAllocateInfo* variable_descriptor_counts = nullptr;
        for (const auto* next = static_cast<const VkBaseInStructure*>(pAllocateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO)
            {
                variable_descriptor_counts = reinterpret_cast<const VkDescriptorSetVariableDescriptorCountAllocateInfo*>(next);
                break;
            }
        }
        const uint32_t variable_descriptor_count_count = variable_descriptor_counts ? variable_descriptor_counts->descriptorSetCount : 0;
        if (variable_descriptor_count_count != 0 &&
            (variable_descriptor_count_count != count || !variable_descriptor_counts->pDescriptorCounts))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        // A pool that cannot free single sets (DXVK's) is answered here, without a round trip: the call fails when the pool's
        // maxSets would be exceeded, which Vulkan allows a pool to do, and otherwise succeeds with ids the shim picks. The
        // host allocates the sets when it applies the pending batch, which every later bridge call sends first, so a set
        // exists on the host before any command can use it. Only maxSets is counted: DXVK relies on drivers accepting
        // descriptor types its pools did not list, and the host makes extra pools for sets its own pool refuses.
        if (variable_descriptor_count_count == 0 && count != 0)
        {
            std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
            const auto pool = descriptor_pools().find(to_object_id(pAllocateInfo->descriptorPool));
            const bool answered_here =
                pool != descriptor_pools().end() && !pool->second.frees_sets &&
                std::none_of(pAllocateInfo->pSetLayouts, pAllocateInfo->pSetLayouts + count,
                             [](const VkDescriptorSetLayout layout) { return host_allocated_layouts().contains(to_object_id(layout)); });
            if (answered_here)
            {
                if (count > pool->second.max_sets - pool->second.allocated)
                {
                    return VK_ERROR_OUT_OF_POOL_MEMORY;
                }
                pool->second.allocated += count;

                const gb::allocate_descriptor_sets_deferred record{
                    .device = to_object_id(device), .descriptor_pool = pool->first, .set_count = count, .thread_id = GetCurrentThreadId()};
                append_pending_record(gb::descriptor_batch_record_kind::allocate);
                append_pending(&record, sizeof(record));
                for (uint32_t i = 0; i < count; ++i)
                {
                    const gb::object_id layout = to_object_id(pAllocateInfo->pSetLayouts[i]);
                    append_pending(&layout, sizeof(layout));
                }
                for (uint32_t i = 0; i < count; ++i)
                {
                    const gb::object_id set = ++g_last_guest_descriptor_set;
                    append_pending(&set, sizeof(set));
                    pDescriptorSets[i] = to_handle<VkDescriptorSet>(set);
                }
                return VK_SUCCESS;
            }
        }

        gb::allocate_descriptor_sets_request header{};
        header.device = to_object_id(device);
        header.descriptor_pool = to_object_id(pAllocateInfo->descriptorPool);
        header.set_count = count;
        header.variable_descriptor_count_count = variable_descriptor_count_count;

        const size_t layouts_size = static_cast<size_t>(count) * sizeof(gb::object_id);
        const size_t variable_counts_size = static_cast<size_t>(header.variable_descriptor_count_count) * sizeof(uint32_t);
        std::vector<uint8_t> message(sizeof(header) + layouts_size + variable_counts_size);
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < count; ++i)
        {
            const gb::object_id id = to_object_id(pAllocateInfo->pSetLayouts[i]);
            std::memcpy(message.data() + sizeof(header) + i * sizeof(id), &id, sizeof(id));
        }
        if (variable_counts_size != 0)
        {
            std::memcpy(message.data() + sizeof(header) + layouts_size, variable_descriptor_counts->pDescriptorCounts,
                        variable_counts_size);
        }

        std::vector<uint8_t> out(sizeof(gb::allocate_descriptor_sets_response) + static_cast<size_t>(count) * sizeof(gb::object_id));
        if (!bridge_call_after_descriptor_updates(gb::ioctl_allocate_descriptor_sets_with_updates, gb::ioctl_allocate_descriptor_sets,
                                                  message.data(), static_cast<DWORD>(message.size()), out.data(),
                                                  static_cast<DWORD>(out.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::allocate_descriptor_sets_response resp_header{};
        std::memcpy(&resp_header, out.data(), sizeof(resp_header));
        if (resp_header.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(resp_header.vk_result);
        }

        const auto* ids = reinterpret_cast<const gb::object_id*>(out.data() + sizeof(resp_header));
        const uint32_t written = (resp_header.count < count) ? resp_header.count : count;
        for (uint32_t i = 0; i < written; ++i)
        {
            pDescriptorSets[i] = to_handle<VkDescriptorSet>(ids[i]);
        }
        return VK_SUCCESS;
    }

    namespace
    {
        bool is_image_descriptor(VkDescriptorType type)
        {
            return type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                   type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                   type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        }

        bool is_texel_buffer_descriptor(VkDescriptorType type)
        {
            return type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        }
    }

    namespace
    {
        void serialize_descriptor_write(const VkWriteDescriptorSet& src, std::vector<gb::descriptor_write>& writes,
                                        std::vector<uint8_t>& inline_uniform_data)
        {
            if (src.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
            {
                const VkWriteDescriptorSetInlineUniformBlock* inline_uniform_block = nullptr;
                for (const auto* next = static_cast<const VkBaseInStructure*>(src.pNext); next; next = next->pNext)
                {
                    if (next->sType == VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK)
                    {
                        inline_uniform_block = reinterpret_cast<const VkWriteDescriptorSetInlineUniformBlock*>(next);
                        break;
                    }
                }
                if (!inline_uniform_block || inline_uniform_block->dataSize != src.descriptorCount ||
                    (inline_uniform_block->dataSize != 0 && !inline_uniform_block->pData) ||
                    inline_uniform_data.size() > UINT32_MAX - inline_uniform_block->dataSize)
                {
                    return;
                }

                gb::descriptor_write wire{};
                wire.dst_set = to_object_id(src.dstSet);
                wire.dst_binding = src.dstBinding;
                wire.dst_array_element = src.dstArrayElement;
                wire.descriptor_type = static_cast<uint32_t>(src.descriptorType);
                wire.inline_uniform_data_offset = static_cast<uint32_t>(inline_uniform_data.size());
                wire.inline_uniform_data_size = inline_uniform_block->dataSize;
                if (inline_uniform_block->dataSize != 0)
                {
                    const auto* data = static_cast<const uint8_t*>(inline_uniform_block->pData);
                    inline_uniform_data.insert(inline_uniform_data.end(), data, data + inline_uniform_block->dataSize);
                }
                writes.push_back(wire);
                return;
            }

            for (uint32_t e = 0; e < src.descriptorCount; ++e)
            {
                gb::descriptor_write wire{};
                wire.dst_set = to_object_id(src.dstSet);
                wire.dst_binding = src.dstBinding;
                wire.dst_array_element = src.dstArrayElement + e;
                wire.descriptor_type = static_cast<uint32_t>(src.descriptorType);
                if (is_image_descriptor(src.descriptorType))
                {
                    wire.sampler = to_object_id(src.pImageInfo[e].sampler);
                    wire.image_view = to_object_id(src.pImageInfo[e].imageView);
                    wire.image_layout = static_cast<uint32_t>(src.pImageInfo[e].imageLayout);
                }
                else if (is_texel_buffer_descriptor(src.descriptorType))
                {
                    wire.buffer_or_view = to_object_id(src.pTexelBufferView[e]);
                }
                else
                {
                    wire.buffer_or_view = to_object_id(src.pBufferInfo[e].buffer);
                    wire.offset = src.pBufferInfo[e].offset;
                    wire.range = src.pBufferInfo[e].range;
                }
                writes.push_back(wire);
            }
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkUpdateDescriptorSets(VkDevice device, uint32_t descriptorWriteCount,
                                                                            const VkWriteDescriptorSet* pDescriptorWrites,
                                                                            uint32_t descriptorCopyCount,
                                                                            const VkCopyDescriptorSet* pDescriptorCopies)
    {
        std::vector<gb::descriptor_write> writes;
        std::vector<gb::descriptor_copy> copies;
        std::vector<uint8_t> inline_uniform_data;
        for (uint32_t w = 0; w < descriptorWriteCount; ++w)
        {
            serialize_descriptor_write(pDescriptorWrites[w], writes, inline_uniform_data);
        }

        copies.reserve(descriptorCopyCount);
        for (uint32_t i = 0; i < descriptorCopyCount; ++i)
        {
            const VkCopyDescriptorSet& src = pDescriptorCopies[i];
            copies.push_back({.src_set = to_object_id(src.srcSet),
                              .src_binding = src.srcBinding,
                              .src_array_element = src.srcArrayElement,
                              .dst_set = to_object_id(src.dstSet),
                              .dst_binding = src.dstBinding,
                              .dst_array_element = src.dstArrayElement,
                              .descriptor_count = src.descriptorCount,
                              .reserved = 0});
        }

        gb::update_descriptor_sets_request header{};
        header.device = to_object_id(device);
        header.write_count = static_cast<uint32_t>(writes.size());
        header.copy_count = static_cast<uint32_t>(copies.size());
        header.inline_uniform_data_size = static_cast<uint32_t>(inline_uniform_data.size());

        // Append to the pending batch instead of issuing an IOCTL now (drained before the next bridge call).
        std::lock_guard<std::mutex> lock(g_pending_descriptor_updates_mutex);
        append_pending_record(gb::descriptor_batch_record_kind::update);
        append_pending(&header, sizeof(header));
        append_pending(writes.data(), writes.size() * sizeof(gb::descriptor_write));
        append_pending(copies.data(), copies.size() * sizeof(gb::descriptor_copy));
        append_pending(inline_uniform_data.data(), inline_uniform_data.size());
    }

    // Descriptor update templates are lowered entirely inside the shim: the template definition is kept
    // host-side (guest-side, in the shim) and vkUpdateDescriptorSetWithTemplate gathers the strided
    // caller data into ordinary VkWriteDescriptorSet records, reusing vkUpdateDescriptorSets. This avoids
    // a dedicated bridge command for an otherwise pure convenience API.
    namespace
    {
        struct shim_descriptor_update_template
        {
            std::vector<VkDescriptorUpdateTemplateEntry> entries;
            // Only meaningful for push-descriptor templates.
            VkPipelineBindPoint bind_point{};
        };

        struct template_writes
        {
            std::vector<VkWriteDescriptorSet> writes;
            std::vector<std::vector<VkDescriptorImageInfo>> image_infos;
            std::vector<std::vector<VkDescriptorBufferInfo>> buffer_infos;
            std::vector<std::vector<VkBufferView>> texel_views;
            std::vector<VkWriteDescriptorSetInlineUniformBlock> inline_uniform_blocks;
        };

        void expand_template(const shim_descriptor_update_template& tmpl, const VkDescriptorSet descriptor_set, const void* pData,
                             template_writes& out)
        {
            out.writes.reserve(tmpl.entries.size());
            out.image_infos.reserve(tmpl.entries.size());
            out.buffer_infos.reserve(tmpl.entries.size());
            out.texel_views.reserve(tmpl.entries.size());
            out.inline_uniform_blocks.reserve(tmpl.entries.size());

            const auto* base = static_cast<const uint8_t*>(pData);
            for (const auto& entry : tmpl.entries)
            {
                VkWriteDescriptorSet write{};
                write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                write.dstSet = descriptor_set;
                write.dstBinding = entry.dstBinding;
                write.dstArrayElement = entry.dstArrayElement;
                write.descriptorCount = entry.descriptorCount;
                write.descriptorType = entry.descriptorType;

                if (entry.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
                {
                    auto& inline_uniform_block = out.inline_uniform_blocks.emplace_back();
                    inline_uniform_block.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
                    inline_uniform_block.dataSize = entry.descriptorCount;
                    inline_uniform_block.pData = base + entry.offset;
                    write.pNext = &inline_uniform_block;
                }
                else if (is_image_descriptor(entry.descriptorType))
                {
                    auto& arr = out.image_infos.emplace_back();
                    arr.reserve(entry.descriptorCount);
                    for (uint32_t e = 0; e < entry.descriptorCount; ++e)
                    {
                        arr.push_back(*reinterpret_cast<const VkDescriptorImageInfo*>(base + entry.offset + e * entry.stride));
                    }
                    write.pImageInfo = arr.data();
                }
                else if (is_texel_buffer_descriptor(entry.descriptorType))
                {
                    auto& arr = out.texel_views.emplace_back();
                    arr.reserve(entry.descriptorCount);
                    for (uint32_t e = 0; e < entry.descriptorCount; ++e)
                    {
                        arr.push_back(*reinterpret_cast<const VkBufferView*>(base + entry.offset + e * entry.stride));
                    }
                    write.pTexelBufferView = arr.data();
                }
                else
                {
                    auto& arr = out.buffer_infos.emplace_back();
                    arr.reserve(entry.descriptorCount);
                    for (uint32_t e = 0; e < entry.descriptorCount; ++e)
                    {
                        arr.push_back(*reinterpret_cast<const VkDescriptorBufferInfo*>(base + entry.offset + e * entry.stride));
                    }
                    write.pBufferInfo = arr.data();
                }

                out.writes.push_back(write);
            }
        }
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
    vkCreateDescriptorUpdateTemplate(VkDevice, const VkDescriptorUpdateTemplateCreateInfo* pCreateInfo, const VkAllocationCallbacks*,
                                     VkDescriptorUpdateTemplate* pDescriptorUpdateTemplate)
    {
        if (!pCreateInfo || !pDescriptorUpdateTemplate)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        auto* tmpl = new (std::nothrow) shim_descriptor_update_template{};
        if (!tmpl)
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        tmpl->entries.assign(pCreateInfo->pDescriptorUpdateEntries,
                             pCreateInfo->pDescriptorUpdateEntries + pCreateInfo->descriptorUpdateEntryCount);
        tmpl->bind_point = pCreateInfo->pipelineBindPoint;
        *pDescriptorUpdateTemplate = reinterpret_cast<VkDescriptorUpdateTemplate>(tmpl);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyDescriptorUpdateTemplate(VkDevice,
                                                                                       VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                                                                       const VkAllocationCallbacks*)
    {
        forget_private_data(VK_OBJECT_TYPE_DESCRIPTOR_UPDATE_TEMPLATE, to_object_id(descriptorUpdateTemplate));
        delete reinterpret_cast<shim_descriptor_update_template*>(descriptorUpdateTemplate);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet descriptorSet,
                                                                                       VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                                                                       const void* pData)
    {
        const auto* tmpl = reinterpret_cast<const shim_descriptor_update_template*>(descriptorUpdateTemplate);
        if (!tmpl || !pData)
        {
            return;
        }

        template_writes expanded{};
        expand_template(*tmpl, descriptorSet, pData, expanded);
        vkUpdateDescriptorSets(device, static_cast<uint32_t>(expanded.writes.size()), expanded.writes.data(), 0, nullptr);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSetKHR(VkCommandBuffer commandBuffer,
                                                                               VkPipelineBindPoint pipelineBindPoint,
                                                                               VkPipelineLayout layout, uint32_t set,
                                                                               uint32_t descriptorWriteCount,
                                                                               const VkWriteDescriptorSet* pDescriptorWrites)
    {
        std::vector<gb::descriptor_write> writes;
        std::vector<uint8_t> inline_uniform_data;
        for (uint32_t w = 0; w < descriptorWriteCount; ++w)
        {
            serialize_descriptor_write(pDescriptorWrites[w], writes, inline_uniform_data);
        }

        const gb::object_id command_buffer = to_object_id(commandBuffer);
        gb::cmd_push_descriptor_set_request header{};
        header.command_buffer = command_buffer;
        header.pipeline_layout = to_object_id(layout);
        header.bind_point = static_cast<uint32_t>(pipelineBindPoint);
        header.set = set;
        header.write_count = static_cast<uint32_t>(writes.size());
        header.inline_uniform_data_size = static_cast<uint32_t>(inline_uniform_data.size());

        const size_t writes_bytes = writes.size() * sizeof(gb::descriptor_write);
        std::vector<uint8_t> message(sizeof(header) + writes_bytes + inline_uniform_data.size());
        std::memcpy(message.data(), &header, sizeof(header));
        if (!writes.empty())
        {
            std::memcpy(message.data() + sizeof(header), writes.data(), writes_bytes);
        }
        if (!inline_uniform_data.empty())
        {
            std::memcpy(message.data() + sizeof(header) + writes_bytes, inline_uniform_data.data(), inline_uniform_data.size());
        }
        record_command(command_buffer, gb::command::cmd_push_descriptor_set, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL
    vkCmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer commandBuffer, VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                          VkPipelineLayout layout, uint32_t set, const void* pData)
    {
        const auto* tmpl = reinterpret_cast<const shim_descriptor_update_template*>(descriptorUpdateTemplate);
        if (!tmpl || !pData)
        {
            return;
        }

        template_writes expanded{};
        expand_template(*tmpl, VK_NULL_HANDLE, pData, expanded);
        vkCmdPushDescriptorSetKHR(commandBuffer, tmpl->bind_point, layout, set, static_cast<uint32_t>(expanded.writes.size()),
                                  expanded.writes.data());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSet2KHR(VkCommandBuffer commandBuffer,
                                                                                const VkPushDescriptorSetInfo* pPushDescriptorSetInfo)
    {
        if (!pPushDescriptorSetInfo)
        {
            return;
        }

        const auto push = [&](const VkPipelineBindPoint bind_point) {
            vkCmdPushDescriptorSetKHR(commandBuffer, bind_point, pPushDescriptorSetInfo->layout, pPushDescriptorSetInfo->set,
                                      pPushDescriptorSetInfo->descriptorWriteCount, pPushDescriptorSetInfo->pDescriptorWrites);
        };
        if (pPushDescriptorSetInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)
        {
            push(VK_PIPELINE_BIND_POINT_GRAPHICS);
        }
        if (pPushDescriptorSetInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
        {
            push(VK_PIPELINE_BIND_POINT_COMPUTE);
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdPushDescriptorSetWithTemplate2KHR(
        VkCommandBuffer commandBuffer, const VkPushDescriptorSetWithTemplateInfo* pPushDescriptorSetWithTemplateInfo)
    {
        if (!pPushDescriptorSetWithTemplateInfo)
        {
            return;
        }

        vkCmdPushDescriptorSetWithTemplateKHR(commandBuffer, pPushDescriptorSetWithTemplateInfo->descriptorUpdateTemplate,
                                              pPushDescriptorSetWithTemplateInfo->layout, pPushDescriptorSetWithTemplateInfo->set,
                                              pPushDescriptorSetWithTemplateInfo->pData);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo,
                                                                         const VkAllocationCallbacks*, VkSampler* pSampler)
    {
        gb::create_sampler_request request{};
        request.device = to_object_id(device);
        request.mag_filter = static_cast<uint32_t>(pCreateInfo->magFilter);
        request.min_filter = static_cast<uint32_t>(pCreateInfo->minFilter);
        request.address_mode_u = static_cast<uint32_t>(pCreateInfo->addressModeU);
        request.address_mode_v = static_cast<uint32_t>(pCreateInfo->addressModeV);
        request.address_mode_w = static_cast<uint32_t>(pCreateInfo->addressModeW);
        request.mipmap_mode = static_cast<uint32_t>(pCreateInfo->mipmapMode);
        request.compare_enable = pCreateInfo->compareEnable;
        request.compare_op = static_cast<uint32_t>(pCreateInfo->compareOp);
        request.anisotropy_enable = pCreateInfo->anisotropyEnable;
        request.border_color = static_cast<uint32_t>(pCreateInfo->borderColor);
        request.mip_lod_bias = pCreateInfo->mipLodBias;
        request.max_anisotropy = pCreateInfo->maxAnisotropy;
        request.min_lod = pCreateInfo->minLod;
        request.max_lod = pCreateInfo->maxLod;
        request.flags = pCreateInfo->flags;
        request.unnormalized_coordinates = pCreateInfo->unnormalizedCoordinates;

        for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO)
            {
                request.has_reduction_mode = VK_TRUE;
                request.reduction_mode = reinterpret_cast<const VkSamplerReductionModeCreateInfo*>(next)->reductionMode;
            }
            else if (next->sType == VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT)
            {
                const auto* custom = reinterpret_cast<const VkSamplerCustomBorderColorCreateInfoEXT*>(next);
                request.has_custom_border_color = VK_TRUE;
                request.custom_border_format = static_cast<uint32_t>(custom->format);
                std::memcpy(request.custom_border_color.data(), &custom->customBorderColor, sizeof(request.custom_border_color));
            }
        }

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_sampler, &request, sizeof(request), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (response.vk_result != VK_SUCCESS)
        {
            return static_cast<VkResult>(response.vk_result);
        }

        *pSampler = to_handle<VkSampler>(response.object);
        return VK_SUCCESS;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkFreeDescriptorSets(VkDevice device, VkDescriptorPool descriptorPool,
                                                                              uint32_t descriptorSetCount,
                                                                              const VkDescriptorSet* pDescriptorSets)
    {
        std::vector<uint8_t> message(sizeof(gb::free_descriptor_sets_request) +
                                     static_cast<size_t>(descriptorSetCount) * sizeof(gb::object_id));
        auto* request = reinterpret_cast<gb::free_descriptor_sets_request*>(message.data());
        request->device = to_object_id(device);
        request->descriptor_pool = to_object_id(descriptorPool);
        request->set_count = descriptorSetCount;

        auto* sets = reinterpret_cast<gb::object_id*>(message.data() + sizeof(*request));
        for (uint32_t i = 0; i < descriptorSetCount; ++i)
        {
            sets[i] = to_object_id(pDescriptorSets[i]);
        }

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_free_descriptor_sets, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDescriptorSetLayoutSupport(VkDevice device,
                                                                                     const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                                                                     VkDescriptorSetLayoutSupport* pSupport)
    {
        if (!pSupport)
        {
            return;
        }

        pSupport->supported = VK_FALSE;

        // Initialize the one output-chain structure relevant to descriptor-layout support. Unknown output
        // structures make the query unsupported rather than leaving partially initialized data behind.
        bool unsupported_output_chain = false;
        VkDescriptorSetVariableDescriptorCountLayoutSupport* variable_support = nullptr;
        for (auto* base = static_cast<VkBaseOutStructure*>(pSupport->pNext); base != nullptr; base = base->pNext)
        {
            if (base->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT)
            {
                variable_support = reinterpret_cast<VkDescriptorSetVariableDescriptorCountLayoutSupport*>(base);
                variable_support->maxVariableDescriptorCount = 0;
            }
            else
            {
                unsupported_output_chain = true;
            }
        }

        if (unsupported_output_chain || !pCreateInfo || (pCreateInfo->bindingCount != 0 && !pCreateInfo->pBindings))
        {
            return;
        }

        const VkDescriptorSetLayoutBindingFlagsCreateInfo* binding_flags = nullptr;
        for (const auto* next = static_cast<const VkBaseInStructure*>(pCreateInfo->pNext); next; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO)
            {
                binding_flags = reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo*>(next);
            }
            else if (next->sType != VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT)
            {
                return;
            }
        }
        if (binding_flags && binding_flags->bindingCount != 0 &&
            (binding_flags->bindingCount != pCreateInfo->bindingCount || !binding_flags->pBindingFlags))
        {
            return;
        }
        for (uint32_t i = 0; i < pCreateInfo->bindingCount; ++i)
        {
            if (pCreateInfo->pBindings[i].pImmutableSamplers != nullptr)
            {
                return;
            }
        }

        gb::get_descriptor_set_layout_support_request header{};
        header.device = to_object_id(device);
        header.binding_count = pCreateInfo->bindingCount;
        header.flags = pCreateInfo->flags;
        if (header.binding_count > (static_cast<size_t>(UINT32_MAX) - sizeof(header)) / sizeof(gb::descriptor_set_layout_binding))
        {
            return;
        }

        std::vector<uint8_t> message(sizeof(header) +
                                     static_cast<size_t>(header.binding_count) * sizeof(gb::descriptor_set_layout_binding));
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < header.binding_count; ++i)
        {
            const VkDescriptorSetLayoutBinding& b = pCreateInfo->pBindings[i];
            gb::descriptor_set_layout_binding wire{
                .binding = b.binding,
                .descriptor_type = static_cast<uint32_t>(b.descriptorType),
                .descriptor_count = b.descriptorCount,
                .stage_flags = b.stageFlags,
                .binding_flags = 0,
            };
            if (binding_flags && binding_flags->bindingCount != 0)
            {
                wire.binding_flags = binding_flags->pBindingFlags[i];
            }
            std::memcpy(message.data() + sizeof(header) + static_cast<size_t>(i) * sizeof(wire), &wire, sizeof(wire));
        }
        header.mutable_types = append_mutable_descriptor_types(message, pCreateInfo->pNext);
        std::memcpy(message.data(), &header, sizeof(header));

        gb::descriptor_set_layout_support_response response{};
        if (!bridge_call(gb::ioctl_get_descriptor_set_layout_support, message.data(), static_cast<DWORD>(message.size()), &response,
                         sizeof(response)) ||
            response.vk_result != VK_SUCCESS)
        {
            return;
        }

        pSupport->supported = response.supported ? VK_TRUE : VK_FALSE;
        if (variable_support)
        {
            variable_support->maxVariableDescriptorCount = response.max_variable_descriptor_count;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDescriptorSetLayoutSupportKHR(VkDevice device,
                                                                                        const VkDescriptorSetLayoutCreateInfo* pCreateInfo,
                                                                                        VkDescriptorSetLayoutSupport* pSupport)
    {
        vkGetDescriptorSetLayoutSupport(device, pCreateInfo, pSupport);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceImageSparseMemoryRequirements(VkDevice,
                                                                                              const VkDeviceImageMemoryRequirements*,
                                                                                              uint32_t* pSparseMemoryRequirementCount,
                                                                                              VkSparseImageMemoryRequirements2*)
    {
        if (pSparseMemoryRequirementCount)
        {
            *pSparseMemoryRequirementCount = 0;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory memory,
                                                                                 VkDeviceSize* pCommittedMemoryInBytes)
    {
        if (!pCommittedMemoryInBytes)
        {
            return;
        }

        *pCommittedMemoryInBytes = 0;
        gb::get_device_memory_commitment_request request{};
        request.device = to_object_id(device);
        request.memory = to_object_id(memory);

        gb::get_device_memory_commitment_response response{};
        if (bridge_call(gb::ioctl_get_device_memory_commitment, &request, sizeof(request), &response, sizeof(response)) &&
            response.vk_result == VK_SUCCESS)
        {
            *pCommittedMemoryInBytes = response.committed_bytes;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageSparseMemoryRequirements(VkDevice, VkImage,
                                                                                        uint32_t* pSparseMemoryRequirementCount,
                                                                                        VkSparseImageMemoryRequirements*)
    {
        if (pSparseMemoryRequirementCount)
        {
            *pSparseMemoryRequirementCount = 0;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageSparseMemoryRequirements2(VkDevice,
                                                                                         const VkImageSparseMemoryRequirementsInfo2*,
                                                                                         uint32_t* pSparseMemoryRequirementCount,
                                                                                         VkSparseImageMemoryRequirements2*)
    {
        if (pSparseMemoryRequirementCount)
        {
            *pSparseMemoryRequirementCount = 0;
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkGetImageSparseMemoryRequirements2KHR(
        VkDevice device, const VkImageSparseMemoryRequirementsInfo2* pInfo, uint32_t* pSparseMemoryRequirementCount,
        VkSparseImageMemoryRequirements2* pSparseMemoryRequirements)
    {
        vkGetImageSparseMemoryRequirements2(device, pInfo, pSparseMemoryRequirementCount, pSparseMemoryRequirements);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkQueueBindSparse(VkQueue, uint32_t, const VkBindSparseInfo*, VkFence)
    {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroySampler(VkDevice device, VkSampler sampler, const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_sampler, device, sampler);
    }
}

extern "C"
{
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreatePipelineCache(VkDevice device,
                                                                               const VkPipelineCacheCreateInfo* pCreateInfo,
                                                                               const VkAllocationCallbacks*,
                                                                               VkPipelineCache* pPipelineCache)
    {
        if (!pCreateInfo || !pPipelineCache || (pCreateInfo->initialDataSize > 0 && !pCreateInfo->pInitialData) ||
            pCreateInfo->initialDataSize > UINT32_MAX)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        gb::create_pipeline_cache_request request{};
        request.device = to_object_id(device);
        request.flags = static_cast<uint32_t>(pCreateInfo->flags);
        request.initial_data_size = static_cast<uint32_t>(pCreateInfo->initialDataSize);
        if (request.initial_data_size > MAXDWORD - sizeof(request))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        std::vector<uint8_t> message(sizeof(request) + request.initial_data_size);
        std::memcpy(message.data(), &request, sizeof(request));
        if (request.initial_data_size > 0)
        {
            std::memcpy(message.data() + sizeof(request), pCreateInfo->pInitialData, request.initial_data_size);
        }

        gb::object_response response{};
        if (!bridge_call(gb::ioctl_create_pipeline_cache, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            *pPipelineCache = VK_NULL_HANDLE;
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        *pPipelineCache = response.vk_result == VK_SUCCESS ? to_handle<VkPipelineCache>(response.object) : VK_NULL_HANDLE;
        return static_cast<VkResult>(response.vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyPipelineCache(VkDevice device, VkPipelineCache pipelineCache,
                                                                            const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_pipeline_cache, device, pipelineCache);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkGetPipelineCacheData(VkDevice device, VkPipelineCache pipelineCache,
                                                                                size_t* pDataSize, void* pData)
    {
        if (!pDataSize)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const size_t capacity = pData ? *pDataSize : 0;
        if (capacity > MAXDWORD - sizeof(gb::get_pipeline_cache_data_response))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        gb::get_pipeline_cache_data_request request{};
        request.device = to_object_id(device);
        request.pipeline_cache = to_object_id(pipelineCache);
        request.max_data_size = capacity;
        request.has_data = pData != nullptr;

        std::vector<std::byte> buffer(sizeof(gb::get_pipeline_cache_data_response) + capacity);
        if (!bridge_call(gb::ioctl_get_pipeline_cache_data, &request, sizeof(request), buffer.data(), static_cast<DWORD>(buffer.size())))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        const auto* response = reinterpret_cast<const gb::get_pipeline_cache_data_response*>(buffer.data());
        const size_t written = std::min<size_t>(static_cast<size_t>(response->data_size), capacity);
        if (pData && written > 0)
        {
            std::memcpy(pData, buffer.data() + sizeof(gb::get_pipeline_cache_data_response), written);
        }
        *pDataSize = static_cast<size_t>(response->data_size);
        return static_cast<VkResult>(response->vk_result);
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkMergePipelineCaches(VkDevice device, VkPipelineCache dstCache,
                                                                               uint32_t srcCacheCount, const VkPipelineCache* pSrcCaches)
    {
        if (srcCacheCount > 0 && !pSrcCaches)
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (srcCacheCount > (MAXDWORD - sizeof(gb::merge_pipeline_caches_request)) / sizeof(gb::object_id))
        {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }

        gb::merge_pipeline_caches_request request{};
        request.device = to_object_id(device);
        request.destination_cache = to_object_id(dstCache);
        request.source_count = srcCacheCount;

        const size_t message_size = sizeof(request) + static_cast<size_t>(srcCacheCount) * sizeof(gb::object_id);
        std::vector<uint8_t> message(message_size);
        std::memcpy(message.data(), &request, sizeof(request));
        for (uint32_t i = 0; i < srcCacheCount; ++i)
        {
            const gb::object_id source = to_object_id(pSrcCaches[i]);
            std::memcpy(message.data() + sizeof(request) + static_cast<size_t>(i) * sizeof(source), &source, sizeof(source));
        }

        gb::result_response response{};
        if (!bridge_call(gb::ioctl_merge_pipeline_caches, message.data(), static_cast<DWORD>(message.size()), &response, sizeof(response)))
        {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return static_cast<VkResult>(response.vk_result);
    }
}

namespace
{
    struct resolved_stage_source
    {
        gb::shader_stage_source wire{};
        VkShaderModule owned_module{VK_NULL_HANDLE};
        bool valid{};
    };

    resolved_stage_source resolve_stage_source(VkDevice device, const VkPipelineShaderStageCreateInfo& stage)
    {
        resolved_stage_source result{};
        if (stage.module != VK_NULL_HANDLE)
        {
            result.wire.module = to_object_id(stage.module);
            result.valid = true;
            return result;
        }

        const VkShaderModuleCreateInfo* inline_info = nullptr;
        const VkPipelineShaderStageModuleIdentifierCreateInfoEXT* identifier_info = nullptr;
        for (const auto* next = static_cast<const VkBaseInStructure*>(stage.pNext); next != nullptr; next = next->pNext)
        {
            if (next->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
            {
                inline_info = reinterpret_cast<const VkShaderModuleCreateInfo*>(next);
            }
            else if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT)
            {
                identifier_info = reinterpret_cast<const VkPipelineShaderStageModuleIdentifierCreateInfoEXT*>(next);
            }
        }

        if (inline_info && identifier_info)
        {
            return result;
        }

        if (identifier_info)
        {
            if (identifier_info->identifierSize == 0 || identifier_info->identifierSize > gb::max_shader_module_identifier_size ||
                !identifier_info->pIdentifier)
            {
                return result;
            }
            result.wire.identifier_size = identifier_info->identifierSize;
            std::memcpy(result.wire.identifier.data(), identifier_info->pIdentifier, identifier_info->identifierSize);
            result.valid = true;
            return result;
        }

        if (inline_info && vkCreateShaderModule(device, inline_info, nullptr, &result.owned_module) == VK_SUCCESS)
        {
            result.wire.module = to_object_id(result.owned_module);
            result.valid = true;
        }
        return result;
    }

}

namespace
{
    gb::pipeline_stencil_op_state to_wire(const VkStencilOpState& state)
    {
        return {.fail_op = static_cast<uint32_t>(state.failOp),
                .pass_op = static_cast<uint32_t>(state.passOp),
                .depth_fail_op = static_cast<uint32_t>(state.depthFailOp),
                .compare_op = static_cast<uint32_t>(state.compareOp),
                .compare_mask = state.compareMask,
                .write_mask = state.writeMask,
                .reference = state.reference};
    }

    gb::pipeline_depth_stencil_state to_wire(const VkPipelineDepthStencilStateCreateInfo& state)
    {
        return {.present = 1,
                .flags = state.flags,
                .depth_test_enable = state.depthTestEnable,
                .depth_write_enable = state.depthWriteEnable,
                .depth_compare_op = static_cast<uint32_t>(state.depthCompareOp),
                .depth_bounds_test_enable = state.depthBoundsTestEnable,
                .stencil_test_enable = state.stencilTestEnable,
                .front = to_wire(state.front),
                .back = to_wire(state.back),
                .min_depth_bounds = state.minDepthBounds,
                .max_depth_bounds = state.maxDepthBounds};
    }

    gb::pipeline_tessellation_state to_wire(const VkPipelineTessellationStateCreateInfo& state)
    {
        gb::pipeline_tessellation_state wire{.present = 1,
                                             .flags = state.flags,
                                             .patch_control_points = state.patchControlPoints,
                                             .domain_origin_present = 0,
                                             .domain_origin = 0,
                                             .reserved = 0};
        if (const auto* origin = find_in_chain<VkPipelineTessellationDomainOriginStateCreateInfo>(
                state.pNext, VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO))
        {
            wire.domain_origin_present = 1;
            wire.domain_origin = static_cast<uint32_t>(origin->domainOrigin);
        }
        return wire;
    }

    struct graphics_pipeline_stage
    {
        uint32_t stage{}; // VkShaderStageFlagBits
        resolved_stage_source source{};
        const VkSpecializationInfo* spec{};
        uint32_t spec_entries{};
        uint32_t spec_bytes{};
    };

    struct graphics_pipeline_chain
    {
        VkPipelineCreateFlags2KHR flags{};
        VkGraphicsPipelineLibraryFlagsEXT library_parts{};
        std::span<const VkPipeline> libraries{};
    };

    // VkPipelineCreateFlags2CreateInfoKHR replaces the legacy flags. Without a VkGraphicsPipelineLibraryCreateInfoEXT, a
    // library or a pipeline linking libraries defines no part itself, and any other pipeline is complete.
    graphics_pipeline_chain read_graphics_pipeline_chain(const VkGraphicsPipelineCreateInfo& ci)
    {
        graphics_pipeline_chain chain{.flags = ci.flags};
        std::optional<VkGraphicsPipelineLibraryFlagsEXT> parts{};
        for (const auto* base = static_cast<const VkBaseInStructure*>(ci.pNext); base != nullptr; base = base->pNext)
        {
            switch (base->sType)
            {
            case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR:
                chain.flags = reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(base)->flags;
                break;
            case VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT:
                parts = reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(base)->flags;
                break;
            case VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR: {
                const auto* library_info = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(base);
                chain.libraries = {library_info->pLibraries, library_info->libraryCount};
                break;
            }
            default:
                break;
            }
        }

        constexpr VkGraphicsPipelineLibraryFlagsEXT all_parts =
            VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        const bool library_related = (chain.flags & VK_PIPELINE_CREATE_2_LIBRARY_BIT_KHR) != 0 || !chain.libraries.empty();
        chain.library_parts = parts.value_or(library_related ? 0 : all_parts);
        return chain;
    }
}

extern "C"
{
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache pipelineCache,
                                                                                   uint32_t createInfoCount,
                                                                                   const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                                                                   const VkAllocationCallbacks*, VkPipeline* pPipelines)
    {
        VkResult overall = VK_SUCCESS;
        for (uint32_t i = 0; i < createInfoCount; ++i)
        {
            const VkGraphicsPipelineCreateInfo& ci = pCreateInfos[i];
            const graphics_pipeline_chain chain = read_graphics_pipeline_chain(ci);
            const bool vertex_input_part = (chain.library_parts & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) != 0;
            const bool pre_rasterization_part = (chain.library_parts & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) != 0;
            const bool fragment_shader_part = (chain.library_parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) != 0;
            const bool fragment_output_part = (chain.library_parts & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) != 0;
            const auto* vertex_input_state = vertex_input_part ? ci.pVertexInputState : nullptr;
            const auto* input_assembly_state = vertex_input_part ? ci.pInputAssemblyState : nullptr;
            const auto* viewport_state = pre_rasterization_part ? ci.pViewportState : nullptr;
            const auto* rasterization_state = pre_rasterization_part ? ci.pRasterizationState : nullptr;
            const auto* tessellation_state = pre_rasterization_part ? ci.pTessellationState : nullptr;
            const auto* depth_stencil_state = fragment_shader_part ? ci.pDepthStencilState : nullptr;
            const auto* multisample_state = fragment_shader_part || fragment_output_part ? ci.pMultisampleState : nullptr;
            const auto* color_blend_state = fragment_output_part ? ci.pColorBlendState : nullptr;

            std::vector<graphics_pipeline_stage> stages;
            stages.reserve(ci.stageCount);
            bool stages_valid = true;
            for (uint32_t s = 0; s < ci.stageCount; ++s)
            {
                const VkPipelineShaderStageCreateInfo& stage_info = ci.pStages[s];
                const resolved_stage_source source = resolve_stage_source(device, stage_info);
                if (!source.valid)
                {
                    stages_valid = false;
                    break;
                }
                const VkSpecializationInfo* spec = stage_info.pSpecializationInfo;
                stages.push_back({.stage = static_cast<uint32_t>(stage_info.stage),
                                  .source = source,
                                  .spec = spec,
                                  .spec_entries = (spec && spec->pMapEntries) ? spec->mapEntryCount : 0u,
                                  .spec_bytes = (spec && spec->pData) ? static_cast<uint32_t>(spec->dataSize) : 0u});
            }
            const auto destroy_owned_modules = [&] {
                for (const graphics_pipeline_stage& stage : stages)
                {
                    if (stage.source.owned_module != VK_NULL_HANDLE)
                    {
                        vkDestroyShaderModule(device, stage.source.owned_module, nullptr);
                    }
                }
            };
            if (!stages_valid)
            {
                destroy_owned_modules();
                pPipelines[i] = VK_NULL_HANDLE;
                overall = VK_ERROR_INITIALIZATION_FAILED;
                continue;
            }

            uint32_t width = 0;
            uint32_t height = 0;
            if (viewport_state && viewport_state->pViewports && viewport_state->viewportCount > 0)
            {
                width = static_cast<uint32_t>(viewport_state->pViewports[0].width);
                height = static_cast<uint32_t>(viewport_state->pViewports[0].height);
            }

            // Vertex input state (variable-length): flatten bindings, attributes, and the optional
            // VkPipelineVertexInputDivisorStateCreateInfo pNext payload after the request header.
            uint32_t binding_count = 0;
            uint32_t attribute_count = 0;
            uint32_t divisor_count = 0;
            const VkVertexInputBindingDescription* vk_bindings = nullptr;
            const VkVertexInputAttributeDescription* vk_attributes = nullptr;
            const VkVertexInputBindingDivisorDescription* vk_divisors = nullptr;
            if (vertex_input_state)
            {
                binding_count = vertex_input_state->vertexBindingDescriptionCount;
                attribute_count = vertex_input_state->vertexAttributeDescriptionCount;
                vk_bindings = vertex_input_state->pVertexBindingDescriptions;
                vk_attributes = vertex_input_state->pVertexAttributeDescriptions;

                for (const auto* base = static_cast<const VkBaseInStructure*>(vertex_input_state->pNext); base != nullptr;
                     base = base->pNext)
                {
                    if (base->sType != VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO)
                    {
                        continue;
                    }
                    const auto* divisor_state = reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfo*>(base);
                    divisor_count = divisor_state->vertexBindingDivisorCount;
                    vk_divisors = divisor_state->pVertexBindingDivisors;
                    break;
                }
            }

            gb::create_graphics_pipeline_request request{};
            request.device = to_object_id(device);
            request.pipeline_cache = to_object_id(pipelineCache);
            request.render_pass = to_object_id(ci.renderPass);
            request.subpass = ci.subpass;
            request.pipeline_layout = to_object_id(ci.layout);
            request.stage_count = static_cast<uint32_t>(stages.size());
            if (viewport_state)
            {
                if (const auto* depth_clip = find_in_chain<VkPipelineViewportDepthClipControlCreateInfoEXT>(
                        viewport_state->pNext, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT))
                {
                    request.depth_clip_negative_one_to_one = depth_clip->negativeOneToOne;
                }
            }
            if (tessellation_state)
            {
                request.tessellation = to_wire(*tessellation_state);
            }
            request.flags = chain.flags & ~static_cast<VkPipelineCreateFlags2KHR>(VK_PIPELINE_CREATE_2_DERIVATIVE_BIT_KHR);
            request.library_parts = chain.library_parts;
            request.library_count = static_cast<uint32_t>(chain.libraries.size());
            request.width = width;
            request.height = height;
            if (depth_stencil_state)
            {
                request.depth_stencil = to_wire(*depth_stencil_state);
            }
            request.binding_count = binding_count;
            request.attribute_count = attribute_count;
            request.divisor_count = divisor_count;
            request.rasterization_samples = multisample_state ? static_cast<uint32_t>(multisample_state->rasterizationSamples) : 1u;

            request.primitive_topology = static_cast<uint32_t>(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

            request.primitive_restart_enable = 0;
            request.rasterization_stream = UINT32_MAX;

            if (rasterization_state)
            {
                for (const auto* base = static_cast<const VkBaseInStructure*>(rasterization_state->pNext); base != nullptr;
                     base = base->pNext)
                {
                    if (base->sType != VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT)
                    {
                        continue;
                    }
                    const auto* stream = reinterpret_cast<const VkPipelineRasterizationStateStreamCreateInfoEXT*>(base);
                    request.rasterization_stream = stream->rasterizationStream;
                    request.rasterization_stream_flags = static_cast<uint32_t>(stream->flags);
                    break;
                }
            }

            if (input_assembly_state)
            {
                request.primitive_topology = static_cast<uint32_t>(input_assembly_state->topology);

                request.primitive_restart_enable = input_assembly_state->primitiveRestartEnable ? 1u : 0u;
            }

            // Forward the dynamic-state list verbatim. DXVK marks vertex-binding stride, cull, topology,
            // depth/stencil etc. dynamic and sets them via vkCmdSet*/vkCmdBindVertexBuffers2; if the host
            // pipeline does not also declare them dynamic it bakes (often wrong) defaults instead.
            const uint32_t dynamic_state_count = ci.pDynamicState ? ci.pDynamicState->dynamicStateCount : 0;
            request.dynamic_state_count = dynamic_state_count;

            // Per-attachment blend state. DXVK bakes D3D9 alpha blending statically into pColorBlendState; without
            // forwarding it the host defaults to blend-disabled and transparent geometry renders fully opaque.
            if (color_blend_state && color_blend_state->pAttachments)
            {
                request.blend_attachment_count = color_blend_state->attachmentCount < gb::max_color_attachments
                                                     ? color_blend_state->attachmentCount
                                                     : gb::max_color_attachments;
                for (uint32_t a = 0; a < request.blend_attachment_count; ++a)
                {
                    const VkPipelineColorBlendAttachmentState& src = color_blend_state->pAttachments[a];
                    gb::pipeline_blend_attachment& dst = request.blend_attachments[a];
                    dst.blend_enable = src.blendEnable ? 1u : 0u;
                    dst.src_color_blend_factor = static_cast<uint32_t>(src.srcColorBlendFactor);
                    dst.dst_color_blend_factor = static_cast<uint32_t>(src.dstColorBlendFactor);
                    dst.color_blend_op = static_cast<uint32_t>(src.colorBlendOp);
                    dst.src_alpha_blend_factor = static_cast<uint32_t>(src.srcAlphaBlendFactor);
                    dst.dst_alpha_blend_factor = static_cast<uint32_t>(src.dstAlphaBlendFactor);
                    dst.alpha_blend_op = static_cast<uint32_t>(src.alphaBlendOp);
                    dst.color_write_mask = static_cast<uint32_t>(src.colorWriteMask);
                }
            }

            // DXVK 2.x builds pipelines with VK_KHR_dynamic_rendering: renderPass is VK_NULL_HANDLE and the
            // attachment formats live in a VkPipelineRenderingCreateInfo on the pNext chain. Forward those so
            // the host can rebuild that info instead of failing for the missing render pass.
            for (const auto* base = static_cast<const VkBaseInStructure*>(ci.pNext); base != nullptr; base = base->pNext)
            {
                if (base->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
                {
                    continue;
                }

                const auto* rendering = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(base);
                // Only the fragment output part uses the color formats; the other parts may leave the pointer invalid.
                const uint32_t color_count = fragment_output_part ? rendering->colorAttachmentCount : 0;
                request.color_attachment_count = std::min<uint32_t>(color_count, gb::max_color_attachments);
                for (uint32_t c = 0; c < request.color_attachment_count; ++c)
                {
                    request.color_formats[c] = static_cast<uint32_t>(rendering->pColorAttachmentFormats[c]);
                }
                request.depth_format = static_cast<uint32_t>(rendering->depthAttachmentFormat);
                request.stencil_format = static_cast<uint32_t>(rendering->stencilAttachmentFormat);
                break;
            }

            const auto spec_block_bytes = [](uint32_t entries, uint32_t bytes) {
                return static_cast<size_t>(entries) * sizeof(gb::specialization_map_entry) + bytes;
            };
            size_t stage_bytes = stages.size() * sizeof(gb::pipeline_shader_stage);
            for (const graphics_pipeline_stage& stage : stages)
            {
                stage_bytes += spec_block_bytes(stage.spec_entries, stage.spec_bytes);
            }
            std::vector<uint8_t> message(sizeof(request) + static_cast<size_t>(binding_count) * sizeof(gb::vertex_input_binding) +
                                         static_cast<size_t>(attribute_count) * sizeof(gb::vertex_input_attribute) +
                                         static_cast<size_t>(divisor_count) * sizeof(gb::vertex_input_divisor) +
                                         static_cast<size_t>(dynamic_state_count) * sizeof(uint32_t) + stage_bytes +
                                         chain.libraries.size() * sizeof(gb::object_id));
            std::memcpy(message.data(), &request, sizeof(request));
            size_t cursor = sizeof(request);
            for (uint32_t b = 0; b < binding_count; ++b)
            {
                gb::vertex_input_binding wire{};
                wire.binding = vk_bindings[b].binding;
                wire.stride = vk_bindings[b].stride;
                wire.input_rate = static_cast<uint32_t>(vk_bindings[b].inputRate);
                std::memcpy(message.data() + cursor, &wire, sizeof(wire));
                cursor += sizeof(wire);
            }
            for (uint32_t a = 0; a < attribute_count; ++a)
            {
                gb::vertex_input_attribute wire{};
                wire.location = vk_attributes[a].location;
                wire.binding = vk_attributes[a].binding;
                wire.format = static_cast<uint32_t>(vk_attributes[a].format);
                wire.offset = vk_attributes[a].offset;
                std::memcpy(message.data() + cursor, &wire, sizeof(wire));
                cursor += sizeof(wire);
            }
            for (uint32_t d = 0; d < divisor_count; ++d)
            {
                gb::vertex_input_divisor wire{};
                wire.binding = vk_divisors[d].binding;
                wire.divisor = vk_divisors[d].divisor;
                std::memcpy(message.data() + cursor, &wire, sizeof(wire));
                cursor += sizeof(wire);
            }
            for (uint32_t d = 0; d < dynamic_state_count; ++d)
            {
                const auto value = static_cast<uint32_t>(ci.pDynamicState->pDynamicStates[d]);
                std::memcpy(message.data() + cursor, &value, sizeof(value));
                cursor += sizeof(value);
            }
            const auto append_spec = [&](const VkSpecializationInfo* spec, uint32_t entries, uint32_t bytes) {
                for (uint32_t e = 0; e < entries; ++e)
                {
                    gb::specialization_map_entry wire{};
                    wire.constant_id = spec->pMapEntries[e].constantID;
                    wire.offset = spec->pMapEntries[e].offset;
                    wire.size = static_cast<uint32_t>(spec->pMapEntries[e].size);
                    std::memcpy(message.data() + cursor, &wire, sizeof(wire));
                    cursor += sizeof(wire);
                }
                if (bytes > 0)
                {
                    std::memcpy(message.data() + cursor, spec->pData, bytes);
                    cursor += bytes;
                }
            };
            for (const graphics_pipeline_stage& stage : stages)
            {
                const gb::pipeline_shader_stage wire{.stage = stage.stage,
                                                     .spec_entry_count = stage.spec_entries,
                                                     .spec_data_size = stage.spec_bytes,
                                                     .reserved = 0,
                                                     .source = stage.source.wire};
                std::memcpy(message.data() + cursor, &wire, sizeof(wire));
                cursor += sizeof(wire);
            }
            for (const graphics_pipeline_stage& stage : stages)
            {
                append_spec(stage.spec, stage.spec_entries, stage.spec_bytes);
            }
            for (const VkPipeline library : chain.libraries)
            {
                const gb::object_id id = to_object_id(library);
                std::memcpy(message.data() + cursor, &id, sizeof(id));
                cursor += sizeof(id);
            }

            gb::object_response response{};
            const bool ok = bridge_call(gb::ioctl_create_graphics_pipeline, message.data(), static_cast<DWORD>(message.size()), &response,
                                        sizeof(response));
            if (!ok || response.vk_result != VK_SUCCESS)
            {
                pPipelines[i] = VK_NULL_HANDLE;
                overall = ok ? static_cast<VkResult>(response.vk_result) : VK_ERROR_INITIALIZATION_FAILED;
            }
            else
            {
                pPipelines[i] = to_handle<VkPipeline>(response.object);
            }

            destroy_owned_modules();
        }
        return overall;
    }

    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL vkCreateComputePipelines(VkDevice device, VkPipelineCache pipelineCache,
                                                                                  uint32_t createInfoCount,
                                                                                  const VkComputePipelineCreateInfo* pCreateInfos,
                                                                                  const VkAllocationCallbacks*, VkPipeline* pPipelines)
    {
        VkResult overall = VK_SUCCESS;
        for (uint32_t i = 0; i < createInfoCount; ++i)
        {
            const VkComputePipelineCreateInfo& ci = pCreateInfos[i];

            const resolved_stage_source shader = resolve_stage_source(device, ci.stage);
            if (!shader.valid)
            {
                pPipelines[i] = VK_NULL_HANDLE;
                overall = VK_ERROR_INITIALIZATION_FAILED;
                continue;
            }

            gb::create_compute_pipeline_request request{};
            request.device = to_object_id(device);
            request.pipeline_cache = to_object_id(pipelineCache);
            request.pipeline_layout = to_object_id(ci.layout);
            request.shader = shader.wire;
            const auto* flags2 =
                find_in_chain<VkPipelineCreateFlags2CreateInfoKHR>(ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR);
            const VkPipelineCreateFlags2KHR flags = flags2 ? flags2->flags : ci.flags;
            request.flags = flags & ~static_cast<VkPipelineCreateFlags2KHR>(VK_PIPELINE_CREATE_2_DERIVATIVE_BIT_KHR);

            gb::create_compute_pipeline_response response{};
            const bool ok = bridge_call(gb::ioctl_create_compute_pipeline, &request, sizeof(request), &response, sizeof(response));
            if (!ok || response.vk_result != VK_SUCCESS)
            {
                pPipelines[i] = VK_NULL_HANDLE;
                overall = ok ? static_cast<VkResult>(response.vk_result) : VK_ERROR_INITIALIZATION_FAILED;
            }
            else
            {
                pPipelines[i] = to_handle<VkPipeline>(response.pipeline);
            }

            if (shader.owned_module != VK_NULL_HANDLE)
            {
                vkDestroyShaderModule(device, shader.owned_module, nullptr);
            }
        }
        return overall;
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks*)
    {
        destroy_device_child(gb::ioctl_destroy_pipeline, device, pipeline);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginRenderPass(VkCommandBuffer commandBuffer,
                                                                          const VkRenderPassBeginInfo* pRenderPassBegin,
                                                                          VkSubpassContents contents)
    {
        const auto* attachments =
            find_in_chain<VkRenderPassAttachmentBeginInfo>(pRenderPassBegin->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO);

        gb::cmd_begin_render_pass_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.render_pass = to_object_id(pRenderPassBegin->renderPass);
        request.framebuffer = to_object_id(pRenderPassBegin->framebuffer);
        request.x = pRenderPassBegin->renderArea.offset.x;
        request.y = pRenderPassBegin->renderArea.offset.y;
        request.width = pRenderPassBegin->renderArea.extent.width;
        request.height = pRenderPassBegin->renderArea.extent.height;
        request.contents = static_cast<uint32_t>(contents);
        request.clear_value_count = pRenderPassBegin->pClearValues ? pRenderPassBegin->clearValueCount : 0;
        request.attachment_count = attachments ? attachments->attachmentCount : 0;

        std::vector<uint8_t> message{};
        append_bytes(message, &request, sizeof(request));
        append_bytes(message, pRenderPassBegin->pClearValues, static_cast<size_t>(request.clear_value_count) * sizeof(VkClearValue));
        for (uint32_t i = 0; i < request.attachment_count; ++i)
        {
            const gb::object_id view = to_object_id(attachments->pAttachments[i]);
            append_bytes(message, &view, sizeof(view));
        }

        record_command(request.command_buffer, gb::command::cmd_begin_render_pass, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginRenderPass2(VkCommandBuffer commandBuffer,
                                                                           const VkRenderPassBeginInfo* pRenderPassBegin,
                                                                           const VkSubpassBeginInfo* pSubpassBeginInfo)
    {
        vkCmdBeginRenderPass(commandBuffer, pRenderPassBegin, pSubpassBeginInfo->contents);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindPipeline(VkCommandBuffer commandBuffer, VkPipelineBindPoint pipelineBindPoint,
                                                                       VkPipeline pipeline)
    {
        gb::cmd_bind_pipeline_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.pipeline = to_object_id(pipeline);
        request.bind_point = static_cast<uint32_t>(pipelineBindPoint);
        record_command(request.command_buffer, gb::command::cmd_bind_pipeline, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDispatch(VkCommandBuffer commandBuffer, uint32_t groupCountX,
                                                                   uint32_t groupCountY, uint32_t groupCountZ)
    {
        gb::cmd_dispatch_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.group_count_x = groupCountX;
        request.group_count_y = groupCountY;
        request.group_count_z = groupCountZ;
        record_command(request.command_buffer, gb::command::cmd_dispatch, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                           VkDeviceSize offset)
    {
        gb::cmd_dispatch_indirect_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        record_command(request.command_buffer, gb::command::cmd_dispatch_indirect, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount,
                                                               uint32_t firstVertex, uint32_t firstInstance)
    {
        gb::cmd_draw_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.vertex_count = vertexCount;
        request.instance_count = instanceCount;
        request.first_vertex = firstVertex;
        request.first_instance = firstInstance;
        record_command(request.command_buffer, gb::command::cmd_draw, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                                                                            uint32_t bindingCount, const VkBuffer* pBuffers,
                                                                            const VkDeviceSize* pOffsets)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_bind_vertex_buffers_request) +
                                     static_cast<size_t>(bindingCount) * sizeof(gb::vertex_buffer_binding));
        gb::cmd_bind_vertex_buffers_request header{};
        header.command_buffer = command_buffer;
        header.first_binding = firstBinding;
        header.binding_count = bindingCount;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < bindingCount; ++i)
        {
            gb::vertex_buffer_binding vb{};
            vb.buffer = to_object_id(pBuffers[i]);
            vb.offset = pOffsets ? pOffsets[i] : 0;
            std::memcpy(message.data() + sizeof(header) + i * sizeof(vb), &vb, sizeof(vb));
        }
        record_command(command_buffer, gb::command::cmd_bind_vertex_buffers, message.data(), message.size());
    }

    // Core 1.3 / VK_EXT_extended_dynamic_state: vertex binding with dynamic per-binding size and stride.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                                                                             uint32_t bindingCount, const VkBuffer* pBuffers,
                                                                             const VkDeviceSize* pOffsets, const VkDeviceSize* pSizes,
                                                                             const VkDeviceSize* pStrides)
    {
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_bind_vertex_buffers2_request) +
                                     static_cast<size_t>(bindingCount) * sizeof(gb::vertex_buffer_binding2));
        gb::cmd_bind_vertex_buffers2_request header{};
        header.command_buffer = command_buffer;
        header.first_binding = firstBinding;
        header.binding_count = bindingCount;
        header.has_sizes = pSizes ? 1u : 0u;
        header.has_strides = pStrides ? 1u : 0u;
        std::memcpy(message.data(), &header, sizeof(header));
        for (uint32_t i = 0; i < bindingCount; ++i)
        {
            gb::vertex_buffer_binding2 vb{};
            vb.buffer = to_object_id(pBuffers[i]);
            vb.offset = pOffsets ? pOffsets[i] : 0;
            vb.size = pSizes ? pSizes[i] : 0;
            vb.stride = pStrides ? pStrides[i] : 0;
            std::memcpy(message.data() + sizeof(header) + i * sizeof(vb), &vb, sizeof(vb));
        }
        record_command(command_buffer, gb::command::cmd_bind_vertex_buffers2, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                          VkDeviceSize offset, VkIndexType indexType)
    {
        gb::cmd_bind_index_buffer_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        request.size = VK_WHOLE_SIZE;
        request.index_type = static_cast<uint32_t>(indexType);
        record_command(request.command_buffer, gb::command::cmd_bind_index_buffer, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindIndexBuffer2KHR(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                              VkDeviceSize offset, VkDeviceSize size, VkIndexType indexType)
    {
        gb::cmd_bind_index_buffer_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        request.size = size;
        request.index_type = static_cast<uint32_t>(indexType);
        record_command(request.command_buffer, gb::command::cmd_bind_index_buffer, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                                                                      uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                                                                      uint32_t firstInstance)
    {
        gb::cmd_draw_indexed_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.index_count = indexCount;
        request.instance_count = instanceCount;
        request.first_index = firstIndex;
        request.vertex_offset = vertexOffset;
        request.first_instance = firstInstance;
        record_command(request.command_buffer, gb::command::cmd_draw_indexed, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                              VkDeviceSize offset, uint32_t drawCount, uint32_t stride)
    {
        gb::cmd_draw_indexed_indirect_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        request.draw_count = drawCount;
        request.stride = stride;
        record_command(request.command_buffer, gb::command::cmd_draw_indexed_indirect, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexedIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                                   VkDeviceSize offset, VkBuffer countBuffer,
                                                                                   VkDeviceSize countBufferOffset, uint32_t maxDrawCount,
                                                                                   uint32_t stride)
    {
        gb::cmd_draw_indexed_indirect_count_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        request.count_buffer = to_object_id(countBuffer);
        request.count_buffer_offset = countBufferOffset;
        request.max_draw_count = maxDrawCount;
        request.stride = stride;
        record_command(request.command_buffer, gb::command::cmd_draw_indexed_indirect_count, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndexedIndirectCountKHR(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                                      VkDeviceSize offset, VkBuffer countBuffer,
                                                                                      VkDeviceSize countBufferOffset, uint32_t maxDrawCount,
                                                                                      uint32_t stride)
    {
        vkCmdDrawIndexedIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                                                                       uint32_t drawCount, uint32_t stride)
    {
        gb::cmd_draw_indirect_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        request.draw_count = drawCount;
        request.stride = stride;
        record_command(request.command_buffer, gb::command::cmd_draw_indirect, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirectCount(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                            VkDeviceSize offset, VkBuffer countBuffer,
                                                                            VkDeviceSize countBufferOffset, uint32_t maxDrawCount,
                                                                            uint32_t stride)
    {
        gb::cmd_draw_indirect_count_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.buffer = to_object_id(buffer);
        request.offset = offset;
        request.count_buffer = to_object_id(countBuffer);
        request.count_buffer_offset = countBufferOffset;
        request.max_draw_count = maxDrawCount;
        request.stride = stride;
        record_command(request.command_buffer, gb::command::cmd_draw_indirect_count, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdDrawIndirectCountKHR(VkCommandBuffer commandBuffer, VkBuffer buffer,
                                                                               VkDeviceSize offset, VkBuffer countBuffer,
                                                                               VkDeviceSize countBufferOffset, uint32_t maxDrawCount,
                                                                               uint32_t stride)
    {
        vkCmdDrawIndirectCount(commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindDescriptorSets(VkCommandBuffer commandBuffer,
                                                                             VkPipelineBindPoint pipelineBindPoint, VkPipelineLayout layout,
                                                                             uint32_t firstSet, uint32_t descriptorSetCount,
                                                                             const VkDescriptorSet* pDescriptorSets,
                                                                             uint32_t dynamicOffsetCount, const uint32_t* pDynamicOffsets)
    {
        // Forward the dynamic offsets: DXVK binds UNIFORM_BUFFER_DYNAMIC descriptors and indexes the current
        // frame's shader constants in a ring buffer through them. Dropping them reads stale constants.
        const gb::object_id command_buffer = to_object_id(commandBuffer);
        std::vector<uint8_t> message(sizeof(gb::cmd_bind_descriptor_sets_request) +
                                     static_cast<size_t>(descriptorSetCount) * sizeof(gb::object_id) +
                                     static_cast<size_t>(dynamicOffsetCount) * sizeof(uint32_t));
        gb::cmd_bind_descriptor_sets_request header{};
        header.command_buffer = command_buffer;
        header.pipeline_layout = to_object_id(layout);
        header.first_set = firstSet;
        header.set_count = descriptorSetCount;
        header.bind_point = static_cast<uint32_t>(pipelineBindPoint);
        header.dynamic_offset_count = dynamicOffsetCount;
        std::memcpy(message.data(), &header, sizeof(header));
        size_t cursor = sizeof(header);
        for (uint32_t i = 0; i < descriptorSetCount; ++i)
        {
            const gb::object_id id = to_object_id(pDescriptorSets[i]);
            std::memcpy(message.data() + cursor, &id, sizeof(id));
            cursor += sizeof(id);
        }
        for (uint32_t i = 0; i < dynamicOffsetCount; ++i)
        {
            std::memcpy(message.data() + cursor, &pDynamicOffsets[i], sizeof(uint32_t));
            cursor += sizeof(uint32_t);
        }
        record_command(command_buffer, gb::command::cmd_bind_descriptor_sets, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBindDescriptorSets2KHR(VkCommandBuffer commandBuffer,
                                                                                 const VkBindDescriptorSetsInfo* pBindDescriptorSetsInfo)
    {
        if (!pBindDescriptorSetsInfo)
        {
            return;
        }

        const auto bind = [&](const VkPipelineBindPoint bind_point) {
            vkCmdBindDescriptorSets(commandBuffer, bind_point, pBindDescriptorSetsInfo->layout, pBindDescriptorSetsInfo->firstSet,
                                    pBindDescriptorSetsInfo->descriptorSetCount, pBindDescriptorSetsInfo->pDescriptorSets,
                                    pBindDescriptorSetsInfo->dynamicOffsetCount, pBindDescriptorSetsInfo->pDynamicOffsets);
        };
        if (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)
        {
            bind(VK_PIPELINE_BIND_POINT_GRAPHICS);
        }
        if (pBindDescriptorSetsInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
        {
            bind(VK_PIPELINE_BIND_POINT_COMPUTE);
        }
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndRenderPass(VkCommandBuffer commandBuffer)
    {
        gb::cmd_end_render_pass_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        record_command(request.command_buffer, gb::command::cmd_end_render_pass, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdNextSubpass(VkCommandBuffer commandBuffer, VkSubpassContents contents)
    {
        gb::cmd_next_subpass_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        request.contents = static_cast<uint32_t>(contents);
        record_command(request.command_buffer, gb::command::cmd_next_subpass, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdNextSubpass2(VkCommandBuffer commandBuffer,
                                                                       const VkSubpassBeginInfo* pSubpassBeginInfo, const VkSubpassEndInfo*)
    {
        vkCmdNextSubpass(commandBuffer, pSubpassBeginInfo->contents);
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndRenderPass2(VkCommandBuffer commandBuffer, const VkSubpassEndInfo*)
    {
        vkCmdEndRenderPass(commandBuffer);
    }

    // Dynamic rendering (VK_KHR_dynamic_rendering / core 1.3): DXVK 2.x records draws inside this instead of
    // a render pass + framebuffer. Marshal the VkRenderingInfo and its attachment arrays across the bridge.
    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdBeginRendering(VkCommandBuffer commandBuffer,
                                                                         const VkRenderingInfo* pRenderingInfo)
    {
        const auto to_wire = [](const VkRenderingAttachmentInfo& a) {
            gb::rendering_attachment w{};
            w.image_view = to_object_id(a.imageView);
            w.resolve_image_view = to_object_id(a.resolveImageView);
            w.image_layout = static_cast<uint32_t>(a.imageLayout);
            w.resolve_image_layout = static_cast<uint32_t>(a.resolveImageLayout);
            w.resolve_mode = static_cast<uint32_t>(a.resolveMode);
            w.load_op = static_cast<uint32_t>(a.loadOp);
            w.store_op = static_cast<uint32_t>(a.storeOp);
            std::memcpy(w.clear_value.data(), &a.clearValue, sizeof(w.clear_value));
            return w;
        };

        const gb::object_id command_buffer = to_object_id(commandBuffer);
        const uint32_t color_count = pRenderingInfo->colorAttachmentCount;
        const bool has_depth = pRenderingInfo->pDepthAttachment != nullptr && pRenderingInfo->pDepthAttachment->imageView != VK_NULL_HANDLE;
        const bool has_stencil =
            pRenderingInfo->pStencilAttachment != nullptr && pRenderingInfo->pStencilAttachment->imageView != VK_NULL_HANDLE;
        const uint32_t total = color_count + (has_depth ? 1u : 0u) + (has_stencil ? 1u : 0u);

        std::vector<uint8_t> message(sizeof(gb::cmd_begin_rendering_request) +
                                     static_cast<size_t>(total) * sizeof(gb::rendering_attachment));
        gb::cmd_begin_rendering_request header{};
        header.command_buffer = command_buffer;
        header.render_area_x = pRenderingInfo->renderArea.offset.x;
        header.render_area_y = pRenderingInfo->renderArea.offset.y;
        header.render_area_width = pRenderingInfo->renderArea.extent.width;
        header.render_area_height = pRenderingInfo->renderArea.extent.height;
        header.layer_count = pRenderingInfo->layerCount;
        header.view_mask = pRenderingInfo->viewMask;
        header.color_attachment_count = color_count;
        header.has_depth = has_depth ? 1u : 0u;
        header.has_stencil = has_stencil ? 1u : 0u;
        header.flags = static_cast<uint32_t>(pRenderingInfo->flags);
        std::memcpy(message.data(), &header, sizeof(header));

        size_t offset = sizeof(header);
        for (uint32_t i = 0; i < color_count; ++i)
        {
            const auto w = to_wire(pRenderingInfo->pColorAttachments[i]);
            std::memcpy(message.data() + offset, &w, sizeof(w));
            offset += sizeof(w);
        }
        if (has_depth)
        {
            const auto w = to_wire(*pRenderingInfo->pDepthAttachment);
            std::memcpy(message.data() + offset, &w, sizeof(w));
            offset += sizeof(w);
        }
        if (has_stencil)
        {
            const auto w = to_wire(*pRenderingInfo->pStencilAttachment);
            std::memcpy(message.data() + offset, &w, sizeof(w));
            offset += sizeof(w);
        }

        record_command(command_buffer, gb::command::cmd_begin_rendering, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdEndRendering(VkCommandBuffer commandBuffer)
    {
        gb::cmd_end_rendering_request request{};
        request.command_buffer = to_object_id(commandBuffer);
        record_command(request.command_buffer, gb::command::cmd_end_rendering, &request, sizeof(request));
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout,
                                                                        VkShaderStageFlags stageFlags, uint32_t offset, uint32_t size,
                                                                        const void* pValues)
    {
        std::vector<uint8_t> message(sizeof(gb::cmd_push_constants_request) + size);
        gb::cmd_push_constants_request header{};
        header.command_buffer = to_object_id(commandBuffer);
        header.pipeline_layout = to_object_id(layout);
        header.stage_flags = stageFlags;
        header.offset = offset;
        header.size = size;
        std::memcpy(message.data(), &header, sizeof(header));
        if (size > 0 && pValues)
        {
            std::memcpy(message.data() + sizeof(header), pValues, size);
        }
        record_command(header.command_buffer, gb::command::cmd_push_constants, message.data(), message.size());
    }

    __declspec(dllexport) VKAPI_ATTR void VKAPI_CALL vkCmdPushConstants2KHR(VkCommandBuffer commandBuffer,
                                                                            const VkPushConstantsInfo* pPushConstantsInfo)
    {
        if (!pPushConstantsInfo)
        {
            return;
        }

        vkCmdPushConstants(commandBuffer, pPushConstantsInfo->layout, pPushConstantsInfo->stageFlags, pPushConstantsInfo->offset,
                           pPushConstantsInfo->size, pPushConstantsInfo->pValues);
    }

    __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice, const char* pName);

    // The bridge cannot hand a host memory export to the guest: a guest HANDLE is an emulator object with no
    // meaning to the host driver. DXVK asks for the export unconditionally once a resource requests sharing,
    // even after its own capability check failed, so answer with a clean failure instead of a null jump.
    __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
    vkGetMemoryWin32HandleKHR(VkDevice /*device*/, const VkMemoryGetWin32HandleInfoKHR* /*pGetWin32HandleInfo*/, HANDLE* pHandle)
    {
        if (pHandle)
        {
            *pHandle = nullptr;
        }

        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName)
    {
        if (!pName)
        {
            return nullptr;
        }

        // Outside the emulator: hand back the real loader's pointers so the app talks to the real driver.
        if (passthrough_active())
        {
            return g_real_get_instance_proc_addr(instance, pName);
        }

        struct entry
        {
            const char* name;
            PFN_vkVoidFunction func;
        };

        static const entry table[] = {
            {.name = "vkGetInstanceProcAddr", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetInstanceProcAddr)},
            {.name = "vkGetDeviceProcAddr", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceProcAddr)},
            {.name = "vkCreateInstance", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateInstance)},
            {.name = "vkDestroyInstance", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyInstance)},
            {.name = "vkEnumerateInstanceVersion", .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumerateInstanceVersion)},
            {.name = "vkEnumerateInstanceLayerProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumerateInstanceLayerProperties)},
            {.name = "vkEnumerateDeviceLayerProperties", .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumerateDeviceLayerProperties)},
            {.name = "vkEnumerateInstanceExtensionProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumerateInstanceExtensionProperties)},
            {.name = "vkEnumeratePhysicalDevices", .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumeratePhysicalDevices)},
            {.name = "vkEnumerateDeviceExtensionProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumerateDeviceExtensionProperties)},
            {.name = "vkGetPhysicalDeviceProperties", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceProperties)},
            {.name = "vkGetPhysicalDeviceProperties2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceProperties2)},
            {.name = "vkGetPhysicalDeviceFeatures", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFeatures)},
            {.name = "vkGetPhysicalDeviceFeatures2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFeatures2)},
            {.name = "vkGetPhysicalDeviceFormatProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFormatProperties)},
            {.name = "vkGetPhysicalDeviceFormatProperties2",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFormatProperties2)},
            {.name = "vkGetPhysicalDeviceImageFormatProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceImageFormatProperties)},
            {.name = "vkGetPhysicalDeviceImageFormatProperties2",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceImageFormatProperties2)},
            {.name = "vkGetPhysicalDeviceQueueFamilyProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceQueueFamilyProperties)},
            {.name = "vkGetPhysicalDeviceQueueFamilyProperties2",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceQueueFamilyProperties2)},
            {.name = "vkGetPhysicalDeviceMemoryProperties2",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceMemoryProperties2)},
            {.name = "vkGetPhysicalDeviceSurfaceSupportKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfaceSupportKHR)},
            {.name = "vkGetPhysicalDeviceSurfaceFormatsKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfaceFormatsKHR)},
            {.name = "vkGetPhysicalDeviceSurfacePresentModesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfacePresentModesKHR)},
            {.name = "vkGetPhysicalDeviceWin32PresentationSupportKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceWin32PresentationSupportKHR)},
            {.name = "vkGetPhysicalDeviceExternalSemaphoreProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceExternalSemaphoreProperties)},
            {.name = "vkGetPhysicalDeviceSparseImageFormatProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSparseImageFormatProperties)},
            {.name = "vkGetPhysicalDeviceSparseImageFormatProperties2",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSparseImageFormatProperties2)},
            {.name = "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)},
            {.name = "vkGetPhysicalDeviceFragmentShadingRatesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFragmentShadingRatesKHR)},
            {.name = "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceCalibrateableTimeDomainsKHR)},
            {.name = "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)},
            {.name = "vkGetCalibratedTimestampsKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetCalibratedTimestampsKHR)},
            {.name = "vkGetCalibratedTimestampsEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetCalibratedTimestampsEXT)},
            {.name = "vkGetPhysicalDeviceSurfaceCapabilities2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfaceCapabilities2KHR)},
            {.name = "vkGetPhysicalDeviceSurfaceFormats2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfaceFormats2KHR)},
            {.name = "vkGetPhysicalDeviceSurfacePresentModes2EXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfacePresentModes2EXT)},
            {.name = "vkCmdBeginDebugUtilsLabelEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginDebugUtilsLabelEXT)},
            {.name = "vkCmdEndDebugUtilsLabelEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndDebugUtilsLabelEXT)},
            {.name = "vkCmdInsertDebugUtilsLabelEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdInsertDebugUtilsLabelEXT)},
            {.name = "vkQueueBeginDebugUtilsLabelEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueBeginDebugUtilsLabelEXT)},
            {.name = "vkQueueEndDebugUtilsLabelEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueEndDebugUtilsLabelEXT)},
            {.name = "vkQueueInsertDebugUtilsLabelEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueInsertDebugUtilsLabelEXT)},
            {.name = "vkSetDebugUtilsObjectNameEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSetDebugUtilsObjectNameEXT)},
            {.name = "vkSetDebugUtilsObjectTagEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSetDebugUtilsObjectTagEXT)},
            {.name = "vkCreateDebugUtilsMessengerEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateDebugUtilsMessengerEXT)},
            {.name = "vkDestroyDebugUtilsMessengerEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyDebugUtilsMessengerEXT)},
            {.name = "vkSubmitDebugUtilsMessageEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSubmitDebugUtilsMessageEXT)},
            {.name = "vkReleaseSwapchainImagesEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkReleaseSwapchainImagesEXT)},
            {.name = "vkCreateDevice", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateDevice)},
            {.name = "vkDestroyDevice", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyDevice)},
            {.name = "vkGetDeviceQueue", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceQueue)},
            {.name = "vkCreateCommandPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateCommandPool)},
            {.name = "vkDestroyCommandPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyCommandPool)},
            {.name = "vkAllocateCommandBuffers", .func = reinterpret_cast<PFN_vkVoidFunction>(vkAllocateCommandBuffers)},
            {.name = "vkFreeCommandBuffers", .func = reinterpret_cast<PFN_vkVoidFunction>(vkFreeCommandBuffers)},
            {.name = "vkBeginCommandBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBeginCommandBuffer)},
            {.name = "vkEndCommandBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkEndCommandBuffer)},
            {.name = "vkResetCommandPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetCommandPool)},
            {.name = "vkResetCommandBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetCommandBuffer)},
            {.name = "vkQueueWaitIdle", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueWaitIdle)},
            {.name = "vkDeviceWaitIdle", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDeviceWaitIdle)},
            {.name = "vkCreateEvent", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateEvent)},
            {.name = "vkDestroyEvent", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyEvent)},
            {.name = "vkGetEventStatus", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetEventStatus)},
            {.name = "vkSetEvent", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSetEvent)},
            {.name = "vkResetEvent", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetEvent)},
            {.name = "vkCmdSetEvent", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetEvent)},
            {.name = "vkCmdResetEvent", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResetEvent)},
            {.name = "vkCmdWaitEvents", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdWaitEvents)},
            {.name = "vkCmdSetEvent2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetEvent2)},
            {.name = "vkCmdSetEvent2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetEvent2)},
            {.name = "vkCmdResetEvent2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResetEvent2)},
            {.name = "vkCmdResetEvent2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResetEvent2)},
            {.name = "vkCmdWaitEvents2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdWaitEvents2)},
            {.name = "vkCmdWaitEvents2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdWaitEvents2)},
            {.name = "vkCreateFence", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateFence)},
            {.name = "vkCreateSemaphore", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateSemaphore)},
            {.name = "vkDestroySemaphore", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroySemaphore)},
            {.name = "vkGetSemaphoreCounterValue", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetSemaphoreCounterValue)},
            {.name = "vkGetSemaphoreCounterValueKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetSemaphoreCounterValue)},
            {.name = "vkSignalSemaphore", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSignalSemaphore)},
            {.name = "vkSignalSemaphoreKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSignalSemaphore)},
            {.name = "vkWaitSemaphores", .func = reinterpret_cast<PFN_vkVoidFunction>(vkWaitSemaphores)},
            {.name = "vkWaitSemaphoresKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkWaitSemaphores)},
            {.name = "vkGetBufferDeviceAddress", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferDeviceAddress)},
            {.name = "vkGetBufferDeviceAddressKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferDeviceAddress)},
            {.name = "vkGetBufferDeviceAddressEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferDeviceAddress)},
            {.name = "vkDestroyFence", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyFence)},
            {.name = "vkResetFences", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetFences)},
            {.name = "vkGetFenceStatus", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetFenceStatus)},
            {.name = "vkQueueSubmit", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueSubmit)},
            {.name = "vkQueueSubmit2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueSubmit2)},
            {.name = "vkQueueSubmit2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueSubmit2)},
            {.name = "vkWaitForFences", .func = reinterpret_cast<PFN_vkVoidFunction>(vkWaitForFences)},
            {.name = "vkGetPhysicalDeviceMemoryProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceMemoryProperties)},
            {.name = "vkAllocateMemory", .func = reinterpret_cast<PFN_vkVoidFunction>(vkAllocateMemory)},
            {.name = "vkFreeMemory", .func = reinterpret_cast<PFN_vkVoidFunction>(vkFreeMemory)},
            {.name = "vkMapMemory", .func = reinterpret_cast<PFN_vkVoidFunction>(vkMapMemory)},
            {.name = "vkUnmapMemory", .func = reinterpret_cast<PFN_vkVoidFunction>(vkUnmapMemory)},
            {.name = "vkCreateBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateBuffer)},
            {.name = "vkDestroyBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyBuffer)},
            {.name = "vkCreateBufferView", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateBufferView)},
            {.name = "vkDestroyBufferView", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyBufferView)},
            {.name = "vkCmdCopyBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyBuffer)},
            {.name = "vkCmdCopyBuffer2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyBuffer2)},
            {.name = "vkCmdCopyBuffer2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyBuffer2)},
            {.name = "vkCreateQueryPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateQueryPool)},
            {.name = "vkDestroyQueryPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyQueryPool)},
            {.name = "vkResetQueryPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetQueryPool)},
            {.name = "vkResetQueryPoolEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetQueryPool)},
            {.name = "vkGetQueryPoolResults", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetQueryPoolResults)},
            {.name = "vkCmdResetQueryPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResetQueryPool)},
            {.name = "vkCmdBeginQuery", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginQuery)},
            {.name = "vkCmdBeginQueryIndexedEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginQueryIndexedEXT)},
            {.name = "vkCmdEndQuery", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndQuery)},
            {.name = "vkCmdCopyQueryPoolResults", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyQueryPoolResults)},
            {.name = "vkCmdEndQueryIndexedEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndQueryIndexedEXT)},
            {.name = "vkCmdBindTransformFeedbackBuffersEXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindTransformFeedbackBuffersEXT)},
            {.name = "vkCmdBeginTransformFeedbackEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginTransformFeedbackEXT)},
            {.name = "vkCmdEndTransformFeedbackEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndTransformFeedbackEXT)},
            {.name = "vkCmdDrawIndirectByteCountEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndirectByteCountEXT)},
            {.name = "vkCmdWriteTimestamp", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdWriteTimestamp)},
            {.name = "vkCmdWriteTimestamp2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdWriteTimestamp2)},
            {.name = "vkCmdWriteTimestamp2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdWriteTimestamp2KHR)},
            {.name = "vkFlushMappedMemoryRanges", .func = reinterpret_cast<PFN_vkVoidFunction>(vkFlushMappedMemoryRanges)},
            {.name = "vkInvalidateMappedMemoryRanges", .func = reinterpret_cast<PFN_vkVoidFunction>(vkInvalidateMappedMemoryRanges)},
            {.name = "vkGetBufferMemoryRequirements", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferMemoryRequirements)},
            {.name = "vkGetBufferMemoryRequirements2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferMemoryRequirements2)},
            {.name = "vkGetBufferMemoryRequirements2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferMemoryRequirements2)},
            {.name = "vkBindBufferMemory", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBindBufferMemory)},
            {.name = "vkBindBufferMemory2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBindBufferMemory2)},
            {.name = "vkBindBufferMemory2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBindBufferMemory2)},
            {.name = "vkBindImageMemory2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBindImageMemory2)},
            {.name = "vkBindImageMemory2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBindImageMemory2)},
            {.name = "vkCmdFillBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdFillBuffer)},
            {.name = "vkCreateImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateImage)},
            {.name = "vkDestroyImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyImage)},
            {.name = "vkGetImageMemoryRequirements", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageMemoryRequirements)},
            {.name = "vkGetImageSubresourceLayout", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageSubresourceLayout)},
            {.name = "vkGetImageSubresourceLayout2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageSubresourceLayout2KHR)},
            {.name = "vkGetImageSubresourceLayout2EXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageSubresourceLayout2KHR)},
            {.name = "vkGetDeviceImageSubresourceLayout",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceImageSubresourceLayoutKHR)},
            {.name = "vkGetDeviceImageSubresourceLayoutKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceImageSubresourceLayoutKHR)},
            {.name = "vkGetImageMemoryRequirements2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageMemoryRequirements2)},
            {.name = "vkGetImageMemoryRequirements2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageMemoryRequirements2)},
            {.name = "vkGetDeviceBufferMemoryRequirements",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceBufferMemoryRequirements)},
            {.name = "vkGetDeviceBufferMemoryRequirementsKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceBufferMemoryRequirements)},
            {.name = "vkGetDeviceImageMemoryRequirements",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceImageMemoryRequirements)},
            {.name = "vkGetDeviceImageMemoryRequirementsKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceImageMemoryRequirements)},
            {.name = "vkBindImageMemory", .func = reinterpret_cast<PFN_vkVoidFunction>(vkBindImageMemory)},
            {.name = "vkCmdPipelineBarrier", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPipelineBarrier)},
            {.name = "vkCmdPipelineBarrier2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPipelineBarrier2)},
            {.name = "vkCmdPipelineBarrier2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPipelineBarrier2)},
            {.name = "vkCmdClearColorImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdClearColorImage)},
            {.name = "vkCmdClearAttachments", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdClearAttachments)},
            {.name = "vkCmdClearDepthStencilImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdClearDepthStencilImage)},
            {.name = "vkCmdCopyImageToBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyImageToBuffer)},
            {.name = "vkCmdCopyImageToBuffer2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyImageToBuffer2)},
            {.name = "vkCmdCopyImageToBuffer2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyImageToBuffer2)},
            {.name = "vkCmdCopyBufferToImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyBufferToImage)},
            {.name = "vkCmdCopyBufferToImage2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyBufferToImage2)},
            {.name = "vkCmdCopyBufferToImage2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyBufferToImage2)},
            {.name = "vkCmdCopyImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyImage)},
            {.name = "vkCmdCopyImage2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyImage2)},
            {.name = "vkCmdCopyImage2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdCopyImage2)},
            {.name = "vkCmdUpdateBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdUpdateBuffer)},
            {.name = "vkCmdResolveImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResolveImage)},
            {.name = "vkCmdResolveImage2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResolveImage2)},
            {.name = "vkCmdResolveImage2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdResolveImage2)},
            {.name = "vkCreateSampler", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateSampler)},
            {.name = "vkDestroySampler", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroySampler)},
            {.name = "vkCreateWin32SurfaceKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateWin32SurfaceKHR)},
            {.name = "vkDestroySurfaceKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroySurfaceKHR)},
            {.name = "vkGetPhysicalDeviceSurfaceCapabilitiesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)},
            {.name = "vkCreateSwapchainKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateSwapchainKHR)},
            {.name = "vkDestroySwapchainKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroySwapchainKHR)},
            {.name = "vkGetSwapchainImagesKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetSwapchainImagesKHR)},
            {.name = "vkAcquireNextImageKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkAcquireNextImageKHR)},
            {.name = "vkQueuePresentKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueuePresentKHR)},
            {.name = "vkCreateShaderModule", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateShaderModule)},
            {.name = "vkDestroyShaderModule", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyShaderModule)},
            {.name = "vkGetShaderModuleCreateInfoIdentifierEXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetShaderModuleCreateInfoIdentifierEXT)},
            {.name = "vkGetShaderModuleIdentifierEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetShaderModuleIdentifierEXT)},
            {.name = "vkCreateImageView", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateImageView)},
            {.name = "vkDestroyImageView", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyImageView)},
            {.name = "vkCreateRenderPass", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateRenderPass)},
            {.name = "vkEnumeratePhysicalDeviceGroups", .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumeratePhysicalDeviceGroups)},
            {.name = "vkEnumeratePhysicalDeviceGroupsKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkEnumeratePhysicalDeviceGroups)},
            {.name = "vkGetDeviceGroupPeerMemoryFeatures",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceGroupPeerMemoryFeatures)},
            {.name = "vkGetDeviceGroupPeerMemoryFeaturesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceGroupPeerMemoryFeatures)},
            {.name = "vkCmdSetDeviceMask", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDeviceMask)},
            {.name = "vkCmdSetDeviceMaskKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDeviceMask)},
            {.name = "vkCmdDispatchBase", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDispatchBase)},
            {.name = "vkCmdDispatchBaseKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDispatchBase)},
            {.name = "vkTrimCommandPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkTrimCommandPool)},
            {.name = "vkTrimCommandPoolKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkTrimCommandPool)},
            {.name = "vkGetDeviceQueue2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceQueue2)},
            {.name = "vkGetPhysicalDeviceExternalBufferProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceExternalBufferProperties)},
            {.name = "vkGetPhysicalDeviceExternalBufferPropertiesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceExternalBufferProperties)},
            {.name = "vkGetPhysicalDeviceExternalFenceProperties",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceExternalFenceProperties)},
            {.name = "vkGetPhysicalDeviceExternalFencePropertiesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceExternalFenceProperties)},
            {.name = "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceExternalSemaphoreProperties)},
            {.name = "vkCreateSamplerYcbcrConversion", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateSamplerYcbcrConversion)},
            {.name = "vkCreateSamplerYcbcrConversionKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateSamplerYcbcrConversion)},
            {.name = "vkDestroySamplerYcbcrConversion", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroySamplerYcbcrConversion)},
            {.name = "vkDestroySamplerYcbcrConversionKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroySamplerYcbcrConversion)},
            {.name = "vkGetBufferOpaqueCaptureAddress", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferOpaqueCaptureAddress)},
            {.name = "vkGetBufferOpaqueCaptureAddressKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetBufferOpaqueCaptureAddress)},
            {.name = "vkGetDeviceMemoryOpaqueCaptureAddress",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceMemoryOpaqueCaptureAddress)},
            {.name = "vkGetDeviceMemoryOpaqueCaptureAddressKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceMemoryOpaqueCaptureAddress)},
            {.name = "vkGetPhysicalDeviceToolProperties", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceToolProperties)},
            {.name = "vkGetPhysicalDeviceToolPropertiesEXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceToolProperties)},
            {.name = "vkGetRenderAreaGranularity", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetRenderAreaGranularity)},
            {.name = "vkCreatePrivateDataSlot", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreatePrivateDataSlot)},
            {.name = "vkCreatePrivateDataSlotEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreatePrivateDataSlot)},
            {.name = "vkDestroyPrivateDataSlot", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyPrivateDataSlot)},
            {.name = "vkDestroyPrivateDataSlotEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyPrivateDataSlot)},
            {.name = "vkSetPrivateData", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSetPrivateData)},
            {.name = "vkSetPrivateDataEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkSetPrivateData)},
            {.name = "vkGetPrivateData", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPrivateData)},
            {.name = "vkGetPrivateDataEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPrivateData)},
            {.name = "vkCmdDrawIndexedIndirectCountAMD", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndexedIndirectCount)},
            {.name = "vkCmdDrawIndirectCountAMD", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndirectCount)},
            {.name = "vkGetDeviceImageSparseMemoryRequirementsKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceImageSparseMemoryRequirements)},
            {.name = "vkGetPhysicalDeviceFeatures2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFeatures2)},
            {.name = "vkGetPhysicalDeviceFormatProperties2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceFormatProperties2)},
            {.name = "vkGetPhysicalDeviceImageFormatProperties2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceImageFormatProperties2)},
            {.name = "vkGetPhysicalDeviceMemoryProperties2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceMemoryProperties2)},
            {.name = "vkGetPhysicalDeviceProperties2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceProperties2)},
            {.name = "vkGetPhysicalDeviceQueueFamilyProperties2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceQueueFamilyProperties2)},
            {.name = "vkGetPhysicalDeviceSparseImageFormatProperties2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPhysicalDeviceSparseImageFormatProperties2)},
            {.name = "vkCreateRenderPass2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateRenderPass2)},
            {.name = "vkCreateRenderPass2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateRenderPass2)},
            {.name = "vkCmdBeginRenderPass2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginRenderPass2)},
            {.name = "vkCmdBeginRenderPass2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginRenderPass2)},
            {.name = "vkCmdNextSubpass2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdNextSubpass2)},
            {.name = "vkCmdNextSubpass2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdNextSubpass2)},
            {.name = "vkCmdEndRenderPass2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndRenderPass2)},
            {.name = "vkCmdEndRenderPass2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndRenderPass2)},
            {.name = "vkDestroyRenderPass", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyRenderPass)},
            {.name = "vkCreateFramebuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateFramebuffer)},
            {.name = "vkDestroyFramebuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyFramebuffer)},
            {.name = "vkCreatePipelineLayout", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreatePipelineLayout)},
            {.name = "vkDestroyPipelineLayout", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyPipelineLayout)},
            {.name = "vkCreateDescriptorSetLayout", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateDescriptorSetLayout)},
            {.name = "vkDestroyDescriptorSetLayout", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyDescriptorSetLayout)},
            {.name = "vkCreateDescriptorPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateDescriptorPool)},
            {.name = "vkDestroyDescriptorPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyDescriptorPool)},
            {.name = "vkResetDescriptorPool", .func = reinterpret_cast<PFN_vkVoidFunction>(vkResetDescriptorPool)},
            {.name = "vkAllocateDescriptorSets", .func = reinterpret_cast<PFN_vkVoidFunction>(vkAllocateDescriptorSets)},
            {.name = "vkFreeDescriptorSets", .func = reinterpret_cast<PFN_vkVoidFunction>(vkFreeDescriptorSets)},
            {.name = "vkGetDescriptorSetLayoutSupport", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDescriptorSetLayoutSupport)},
            {.name = "vkGetDescriptorSetLayoutSupportKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDescriptorSetLayoutSupportKHR)},
            {.name = "vkGetDeviceImageSparseMemoryRequirements",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceImageSparseMemoryRequirements)},
            {.name = "vkGetDeviceMemoryCommitment", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetDeviceMemoryCommitment)},
            {.name = "vkGetImageSparseMemoryRequirements",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageSparseMemoryRequirements)},
            {.name = "vkGetImageSparseMemoryRequirements2",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageSparseMemoryRequirements2)},
            {.name = "vkGetImageSparseMemoryRequirements2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetImageSparseMemoryRequirements2KHR)},
            {.name = "vkQueueBindSparse", .func = reinterpret_cast<PFN_vkVoidFunction>(vkQueueBindSparse)},
            {.name = "vkUpdateDescriptorSets", .func = reinterpret_cast<PFN_vkVoidFunction>(vkUpdateDescriptorSets)},
            {.name = "vkCreateDescriptorUpdateTemplate", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateDescriptorUpdateTemplate)},
            {.name = "vkCreateDescriptorUpdateTemplateKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateDescriptorUpdateTemplate)},
            {.name = "vkDestroyDescriptorUpdateTemplate", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyDescriptorUpdateTemplate)},
            {.name = "vkDestroyDescriptorUpdateTemplateKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyDescriptorUpdateTemplate)},
            {.name = "vkUpdateDescriptorSetWithTemplate", .func = reinterpret_cast<PFN_vkVoidFunction>(vkUpdateDescriptorSetWithTemplate)},
            {.name = "vkUpdateDescriptorSetWithTemplateKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkUpdateDescriptorSetWithTemplate)},
            {.name = "vkCmdBindDescriptorSets", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindDescriptorSets)},
            {.name = "vkCmdPushDescriptorSetKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushDescriptorSetKHR)},
            {.name = "vkCmdPushDescriptorSetWithTemplateKHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushDescriptorSetWithTemplateKHR)},
            {.name = "vkCmdPushDescriptorSet2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushDescriptorSet2KHR)},
            {.name = "vkCmdPushDescriptorSetWithTemplate2KHR",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushDescriptorSetWithTemplate2KHR)},
            {.name = "vkCreatePipelineCache", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreatePipelineCache)},
            {.name = "vkDestroyPipelineCache", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyPipelineCache)},
            {.name = "vkGetPipelineCacheData", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetPipelineCacheData)},
            {.name = "vkMergePipelineCaches", .func = reinterpret_cast<PFN_vkVoidFunction>(vkMergePipelineCaches)},
            {.name = "vkCreateGraphicsPipelines", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateGraphicsPipelines)},
            {.name = "vkCreateComputePipelines", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCreateComputePipelines)},
            {.name = "vkDestroyPipeline", .func = reinterpret_cast<PFN_vkVoidFunction>(vkDestroyPipeline)},
            {.name = "vkCmdBeginRenderPass", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginRenderPass)},
            {.name = "vkCmdBeginRendering", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginRendering)},
            {.name = "vkCmdBeginRenderingKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBeginRendering)},
            {.name = "vkCmdEndRendering", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndRendering)},
            {.name = "vkCmdEndRenderingKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndRendering)},
            {.name = "vkCmdExecuteCommands", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdExecuteCommands)},
            {.name = "vkCmdBindPipeline", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindPipeline)},
            {.name = "vkCmdDraw", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDraw)},
            {.name = "vkCmdDispatch", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDispatch)},
            {.name = "vkCmdDispatchIndirect", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDispatchIndirect)},
            {.name = "vkCmdBlitImage2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBlitImage2)},
            {.name = "vkCmdBlitImage", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBlitImage)},
            {.name = "vkCmdBlitImage2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBlitImage2KHR)},
            {.name = "vkCmdBindVertexBuffers", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindVertexBuffers)},
            {.name = "vkCmdBindVertexBuffers2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindVertexBuffers2)},
            {.name = "vkCmdBindVertexBuffers2EXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindVertexBuffers2)},
            {.name = "vkCmdBindDescriptorSets2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindDescriptorSets2KHR)},
            {.name = "vkCmdBindDescriptorSets2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindDescriptorSets2KHR)},
            {.name = "vkCmdBindIndexBuffer", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindIndexBuffer)},
            {.name = "vkCmdBindIndexBuffer2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindIndexBuffer2KHR)},
            {.name = "vkCmdBindIndexBuffer2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdBindIndexBuffer2KHR)},
            {.name = "vkCmdDrawIndexed", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndexed)},
            {.name = "vkCmdDrawIndexedIndirect", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndexedIndirect)},
            {.name = "vkCmdDrawIndexedIndirectCount", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndexedIndirectCount)},
            {.name = "vkCmdDrawIndexedIndirectCountKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndexedIndirectCountKHR)},
            {.name = "vkCmdDrawIndirect", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndirect)},
            {.name = "vkCmdDrawIndirectCount", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndirectCount)},
            {.name = "vkCmdDrawIndirectCountKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdDrawIndirectCountKHR)},
            {.name = "vkCmdEndRenderPass", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdEndRenderPass)},
            {.name = "vkCmdNextSubpass", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdNextSubpass)},
            {.name = "vkCmdPushConstants", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushConstants)},
            {.name = "vkCmdPushConstants2KHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushConstants2KHR)},
            {.name = "vkCmdPushConstants2", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdPushConstants2KHR)},
            {.name = "vkCmdSetViewport", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetViewport)},
            {.name = "vkCmdSetViewportWithCount", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetViewportWithCount)},
            {.name = "vkCmdSetViewportWithCountEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetViewportWithCount)},
            {.name = "vkCmdSetScissor", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetScissor)},
            {.name = "vkCmdSetScissorWithCount", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetScissorWithCount)},
            {.name = "vkCmdSetScissorWithCountEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetScissorWithCount)},
            {.name = "vkCmdSetDepthBias", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthBias)},
            {.name = "vkCmdSetBlendConstants", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetBlendConstants)},
            {.name = "vkCmdSetDepthBounds", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthBounds)},
            {.name = "vkCmdSetLineWidth", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetLineWidth)},
            {.name = "vkCmdSetStencilCompareMask", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilCompareMask)},
            {.name = "vkCmdSetStencilWriteMask", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilWriteMask)},
            {.name = "vkCmdSetStencilReference", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilReference)},
            {.name = "vkCmdSetStencilOp", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilOp)},
            {.name = "vkCmdSetStencilOpEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilOp)},
            {.name = "vkCmdSetCullMode", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetCullMode)},
            {.name = "vkCmdSetCullModeEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetCullMode)},
            {.name = "vkCmdSetFrontFace", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetFrontFace)},
            {.name = "vkCmdSetFrontFaceEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetFrontFace)},
            {.name = "vkCmdSetPrimitiveTopology", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetPrimitiveTopology)},
            {.name = "vkCmdSetPrimitiveTopologyEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetPrimitiveTopology)},
            {.name = "vkCmdSetDepthTestEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthTestEnable)},
            {.name = "vkCmdSetDepthTestEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthTestEnable)},
            {.name = "vkCmdSetDepthWriteEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthWriteEnable)},
            {.name = "vkCmdSetDepthWriteEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthWriteEnable)},
            {.name = "vkCmdSetDepthCompareOp", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthCompareOp)},
            {.name = "vkCmdSetDepthCompareOpEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthCompareOp)},
            {.name = "vkCmdSetDepthBoundsTestEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthBoundsTestEnable)},
            {.name = "vkCmdSetDepthBoundsTestEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthBoundsTestEnable)},
            {.name = "vkCmdSetDepthClipEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthClipEnableEXT)},
            {.name = "vkCmdSetDepthClipNegativeOneToOneEXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthClipNegativeOneToOneEXT)},
            {.name = "vkCmdSetAlphaToCoverageEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetAlphaToCoverageEnableEXT)},
            {.name = "vkCmdSetRasterizationSamplesEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetRasterizationSamplesEXT)},
            {.name = "vkCmdSetLineRasterizationModeEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetLineRasterizationModeEXT)},
            {.name = "vkCmdSetSampleMaskEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetSampleMaskEXT)},
            {.name = "vkCmdSetStencilTestEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilTestEnable)},
            {.name = "vkCmdSetStencilTestEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetStencilTestEnable)},
            {.name = "vkCmdSetRasterizerDiscardEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetRasterizerDiscardEnable)},
            {.name = "vkCmdSetRasterizerDiscardEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetRasterizerDiscardEnable)},
            {.name = "vkCmdSetDepthBiasEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthBiasEnable)},
            {.name = "vkCmdSetDepthBiasEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetDepthBiasEnable)},
            {.name = "vkCmdSetPrimitiveRestartEnable", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetPrimitiveRestartEnable)},
            {.name = "vkCmdSetPrimitiveRestartEnableEXT", .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetPrimitiveRestartEnable)},
            {.name = "vkCmdSetAttachmentFeedbackLoopEnableEXT",
             .func = reinterpret_cast<PFN_vkVoidFunction>(vkCmdSetAttachmentFeedbackLoopEnableEXT)},
            {.name = "vkGetMemoryWin32HandleKHR", .func = reinterpret_cast<PFN_vkVoidFunction>(vkGetMemoryWin32HandleKHR)},
        };

        for (const auto& e : table)
        {
            if (std::strcmp(e.name, pName) == 0)
            {
                return e.func;
            }
        }

        // Not implemented: return null per the Vulkan contract (callers use null to detect absent
        // optional functions/extensions) but log the name so missing entry points stay visible.
        std::array<char, 256> message{};
        std::snprintf(message.data(), message.size(), "vulkan-shim: no implementation for Vulkan function: %s (returning null)\n", pName);
        shim_log(message.data());
        return nullptr;
    }

    // Device-level entry points resolve through the same table for this minimal shim.
    __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName)
    {
        if (passthrough_active())
        {
            return g_real_get_device_proc_addr ? g_real_get_device_proc_addr(device, pName)
                                               : g_real_get_instance_proc_addr(VK_NULL_HANDLE, pName);
        }

        return vkGetInstanceProcAddr(VK_NULL_HANDLE, pName);
    }

    // Some loaders / probes bootstrap through the ICD-style export instead.
    __declspec(dllexport) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* pName)
    {
        return vkGetInstanceProcAddr(instance, pName);
    }
}
