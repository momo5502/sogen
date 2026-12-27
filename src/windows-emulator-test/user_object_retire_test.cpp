#include "std_include.hpp"

namespace sogen::test
{
    namespace
    {
        class UserObjectRetireTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->emu.setup_process_if_necessary();
            }

            std::pair<hwnd, uint64_t> create_window()
            {
                auto [handle, win] = this->emu.process.windows.create(this->emu.memory);
                win.handle = handle.bits;
                win.guest.access([&](USER_WINDOW& guest) { guest.hWnd = handle.bits; });
                return {win.handle, win.guest.value()};
            }

            bool destroy_window(const hwnd window)
            {
                return this->emu.process.windows.erase(window);
            }

            windows_emulator emu = create_sample_emulator();
        };
    }

    TEST_F(UserObjectRetireTest, DestroyedWindowMemoryStaysReadableAndZeroed)
    {
        const auto [window, address] = this->create_window();
        ASSERT_TRUE(this->destroy_window(window));

        uint64_t first_field = ~0ULL;
        ASSERT_TRUE(this->emu.memory.try_read_memory(address, &first_field, sizeof(first_field)));
        EXPECT_EQ(0u, first_field);
        EXPECT_EQ(nullptr, this->emu.process.windows.get(window));
    }

    TEST_F(UserObjectRetireTest, OldestRetiredObjectIsReleased)
    {
        const auto [first_window, first_address] = this->create_window();
        ASSERT_TRUE(this->destroy_window(first_window));

        for (size_t i = 0; i < user_handle_table::MAX_RETIRED_OBJECTS; ++i)
        {
            const auto [window, address] = this->create_window();
            ASSERT_NE(first_address, address);
            ASSERT_TRUE(this->destroy_window(window));
        }

        uint64_t first_field{};
        EXPECT_FALSE(this->emu.memory.try_read_memory(first_address, &first_field, sizeof(first_field)));
        EXPECT_EQ(user_handle_table::MAX_RETIRED_OBJECTS, this->emu.process.user_handles.retired_objects().size());
    }

    TEST_F(UserObjectRetireTest, RetiredObjectsSurviveSerialization)
    {
        const auto [window, address] = this->create_window();
        ASSERT_TRUE(this->destroy_window(window));

        utils::buffer_serializer serializer{};
        this->emu.process.user_handles.serialize(serializer);

        user_handle_table restored(this->emu.memory);
        utils::buffer_deserializer deserializer{serializer.get_buffer()};
        restored.deserialize(deserializer);

        ASSERT_EQ(1u, restored.retired_objects().size());
        EXPECT_EQ(address, restored.retired_objects().front());
    }
}
