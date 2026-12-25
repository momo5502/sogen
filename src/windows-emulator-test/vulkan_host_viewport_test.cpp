#include "std_include.hpp"

#include <devices/vulkan_host.hpp>
#include <gpu_bridge_protocol.hpp>
#include <vk_feature_chain.hpp>

namespace sogen::test
{
    // VUID-vkCmdSetViewport-firstViewport-01223 and its likes: the first index plus the count is at most maxViewports.
    TEST(VulkanHostTest, ViewportsAndScissorsBeyondTheDevicesLimitAreRefused)
    {
        vulkan_host host{};
        host.load(nullptr);
        uint64_t instance = 0;
        if (!host.available() || host.create_instance({}, instance) != VK_SUCCESS)
        {
            GTEST_SKIP() << "No host Vulkan driver";
        }

        VkPhysicalDeviceFeatures2 core{};
        core.features.multiViewport = VK_TRUE;
        constexpr auto core_type = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        const gpu_bridge::feature_chain_record record{.s_type = core_type,
                                                      .body_size = static_cast<uint32_t>(gpu_bridge::feature_body_size(core_type))};
        std::vector<std::byte> features(sizeof(record) + record.body_size);
        std::memcpy(features.data(), &record, sizeof(record));
        std::memcpy(features.data() + sizeof(record), reinterpret_cast<const std::byte*>(&core) + gpu_bridge::feature_chain_header_size,
                    record.body_size);

        std::array<uint64_t, 1> physical_devices{};
        uint32_t physical_device_count = 0;
        host.enumerate_physical_devices(instance, physical_devices, physical_device_count);
        uint64_t device = 0;
        if (physical_device_count == 0 || host.create_device(physical_devices[0], nullptr, 0, nullptr, 0, 0, features.data(),
                                                             features.size(), 1, false, device) != VK_SUCCESS)
        {
            host.destroy_instance(instance);
            GTEST_SKIP() << "No host Vulkan device with several viewports";
        }

        VkPhysicalDeviceProperties properties{};
        ASSERT_EQ(host.get_physical_device_properties(physical_devices[0], &properties, sizeof(properties), false), VK_SUCCESS);
        const auto limit = properties.limits.maxViewports;

        uint64_t pool = 0;
        uint64_t command_buffer = 0;
        ASSERT_EQ(host.create_command_pool(device, 0, 0, pool), VK_SUCCESS);
        ASSERT_EQ(host.allocate_command_buffer(device, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, command_buffer), VK_SUCCESS);
        ASSERT_EQ(host.begin_command_buffer(command_buffer, 0, false, 0, {}, 0, 0, 0, 0), VK_SUCCESS);

        const std::vector<vulkan_host::viewport_entry> viewports(
            limit + 1, {.x = 0.0F, .y = 0.0F, .width = 1.0F, .height = 1.0F, .min_depth = 0.0F, .max_depth = 1.0F});
        const std::vector<vulkan_host::scissor_entry> scissors(limit + 1, {.offset_x = 0, .offset_y = 0, .width = 1, .height = 1});
        const auto set = [&](const uint32_t first, const uint32_t count, const bool with_count) {
            return std::pair{host.cmd_set_viewport(command_buffer, first, with_count, std::span{viewports}.first(count)) == VK_SUCCESS,
                             host.cmd_set_scissor(command_buffer, first, with_count, std::span{scissors}.first(count)) == VK_SUCCESS};
        };
        constexpr std::pair both_set{true, true};
        constexpr std::pair both_refused{false, false};

        EXPECT_EQ(set(0, limit, false), both_set);
        EXPECT_EQ(set(limit - 1, 1, false), both_set);
        if (properties.apiVersion >= VK_API_VERSION_1_3)
        {
            EXPECT_EQ(set(0, limit, true), both_set);
        }
        EXPECT_EQ(set(0, limit + 1, false), both_refused);
        EXPECT_EQ(set(0, limit + 1, true), both_refused);
        EXPECT_EQ(set(limit, 1, false), both_refused);
        EXPECT_EQ(set(UINT32_MAX, 1, false), both_refused);

        EXPECT_EQ(host.end_command_buffer(command_buffer), VK_SUCCESS);
        host.free_command_buffer(device, pool, command_buffer);
        host.destroy_command_pool(device, pool);
        host.destroy_device(device);
        host.destroy_instance(instance);
    }
}
