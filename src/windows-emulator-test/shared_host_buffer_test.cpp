#include "std_include.hpp"

#ifdef _WIN32
#include <memory>
#include <utils/win.hpp>
#endif
#if !defined(_WIN32) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sogen::test
{
    namespace
    {
#ifdef _WIN32
        struct alias_unmapper
        {
            void operator()(uint8_t* target) const
            {
                utils::shared_host_buffer::unmap_alias(target);
            }
        };

        auto free_alias_target(const size_t size)
        {
            auto* target = static_cast<uint8_t*>(::VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
            if (target)
            {
                ::VirtualFree(target, 0, MEM_RELEASE);
            }
            return std::unique_ptr<uint8_t, alias_unmapper>{target};
        }

        TEST(SharedHostBufferTest, PageOffsetAliasesShareWrites)
        {
            utils::shared_host_buffer source{0x5000};
            auto alias = free_alias_target(0x2000);
            ASSERT_NE(nullptr, alias.get());
            source.data()[0x1000] = 0x12;
            source.data()[0x2FFF] = 0x34;

            ASSERT_TRUE(source.map_alias(alias.get(), 0x1000, 0x2000));
            EXPECT_EQ(0x12, alias.get()[0]);
            EXPECT_EQ(0x34, alias.get()[0x1FFF]);
            alias.get()[0x1000] = 0x56;
            EXPECT_EQ(0x56, source.data()[0x2000]);
            EXPECT_EQ(0, source.data()[0]);
            EXPECT_EQ(0, source.data()[0x3000]);

            EXPECT_FALSE(source.map_alias(alias.get(), 0, 0x2000));
            EXPECT_EQ(0x12, alias.get()[0]);
            auto* target = alias.get();
            alias.reset();
            MEMORY_BASIC_INFORMATION information{};
            ASSERT_NE(0u, ::VirtualQuery(target, &information, sizeof(information)));
            EXPECT_EQ(MEM_FREE, information.State);
            EXPECT_EQ(0x12, source.data()[0x1000]);
        }

        TEST(SharedHostBufferTest, AliasRetainsBackingAfterSourceRelease)
        {
            std::optional<utils::shared_host_buffer> source{std::in_place, 0x3000};
            const auto alias = free_alias_target(0x1000);
            ASSERT_NE(nullptr, alias.get());
            source->data()[0x1000] = 0xAB;
            ASSERT_TRUE(source->map_alias(alias.get(), 0x1000, 0x1000));

            source.reset();

            EXPECT_EQ(0xAB, alias.get()[0]);
            alias.get()[0xFFF] = 0xCD;
            EXPECT_EQ(0xCD, alias.get()[0xFFF]);
        }

        TEST(SharedHostBufferTest, NamedAndOpenedSourcesSupportIndependentAliases)
        {
            std::optional<utils::shared_host_buffer> source = utils::shared_host_buffer::create_named(0x5000);
            auto opened = utils::shared_host_buffer::open_named(source->name(), source->size());
            ASSERT_TRUE(opened.has_value());
            auto first = free_alias_target(0x2000);
            ASSERT_NE(nullptr, first.get());
            ASSERT_TRUE(source->map_alias(first.get(), 0x1000, 0x2000));
            const auto second = free_alias_target(0x2000);
            ASSERT_NE(nullptr, second.get());
            ASSERT_TRUE(opened->map_alias(second.get(), 0x1000, 0x2000));

            first.get()[0x1FFF] = 0x78;
            EXPECT_EQ(0x78, second.get()[0x1FFF]);
            source.reset();
            opened.reset();
            second.get()[0] = 0x9A;
            EXPECT_EQ(0x9A, first.get()[0]);
            first.reset();
            EXPECT_EQ(0x78, second.get()[0x1FFF]);
        }

        TEST(SharedHostBufferTest, MovesTransferAliasableBacking)
        {
            std::optional<utils::shared_host_buffer> original{std::in_place, 0x3000};
            utils::shared_host_buffer moved{std::move(*original)};
            original.reset();
            utils::shared_host_buffer replacement{0x1000};
            replacement = std::move(moved);
            const auto alias = free_alias_target(0x1000);
            ASSERT_NE(nullptr, alias.get());

            EXPECT_FALSE(moved.map_alias(alias.get(), 0, 0x1000));
            EXPECT_FALSE(utils::shared_host_buffer{}.map_alias(alias.get(), 0, 0x1000));
            ASSERT_TRUE(replacement.map_alias(alias.get(), 0x1000, 0x1000));
            alias.get()[0] = 0xEF;
            EXPECT_EQ(0xEF, replacement.data()[0x1000]);
        }

        TEST(SharedHostBufferTest, InvalidAliasRangesLeaveTheDestinationFree)
        {
            utils::shared_host_buffer source{0x3000};
            const auto alias = free_alias_target(0x2000);
            ASSERT_NE(nullptr, alias.get());
            const auto rejects = [&](void* target, const size_t offset, const size_t size) {
                EXPECT_FALSE(source.map_alias(target, offset, size));
                MEMORY_BASIC_INFORMATION information{};
                ASSERT_NE(0u, ::VirtualQuery(alias.get(), &information, sizeof(information)));
                EXPECT_EQ(MEM_FREE, information.State);
            };

            rejects(alias.get(), 0x2000, 0x2000);
            rejects(alias.get(), source.size(), 0x1000);
            rejects(nullptr, 0, 0x1000);
            rejects(alias.get(), 0, 0);
            rejects(alias.get(), 1, 0x1000);
            rejects(alias.get() + 1, 0, 0x1000);
            rejects(alias.get(), 0, 0x1001);
            rejects(alias.get(), std::numeric_limits<size_t>::max() & ~size_t{0xFFF}, 0x1000);
            rejects(alias.get(), 0x1000, std::numeric_limits<size_t>::max() & ~size_t{0xFFF});
            const auto last_page = std::numeric_limits<uintptr_t>::max() & ~uintptr_t{0xFFF};
            rejects(reinterpret_cast<void*>(last_page), 0, 0x1000);

            ASSERT_TRUE(source.map_alias(alias.get(), 0x1000, 0x2000));
            alias.get()[0x1FFF] = 0x42;
            EXPECT_EQ(0x42, source.data()[0x2FFF]);
        }

        TEST(SharedHostBufferTest, OccupiedDestinationsAreNeverReplaced)
        {
            utils::shared_host_buffer source{0x2000};
            const auto release = [](uint8_t* target) { ::VirtualFree(target, 0, MEM_RELEASE); };
            const std::unique_ptr<uint8_t, decltype(release)> occupied{
                static_cast<uint8_t*>(::VirtualAlloc(nullptr, 0x2000, MEM_RESERVE, PAGE_NOACCESS)), release};
            ASSERT_NE(nullptr, occupied.get());

            EXPECT_FALSE(source.map_alias(occupied.get(), 0, 0x2000));
            MEMORY_BASIC_INFORMATION information{};
            ASSERT_NE(0u, ::VirtualQuery(occupied.get(), &information, sizeof(information)));
            ASSERT_EQ(MEM_RESERVE, information.State);
            EXPECT_EQ(occupied.get(), information.AllocationBase);

            ASSERT_EQ(occupied.get(), ::VirtualAlloc(occupied.get(), 0x2000, MEM_COMMIT, PAGE_READWRITE));
            occupied.get()[0] = 0x67;
            EXPECT_FALSE(source.map_alias(occupied.get(), 0, 0x2000));
            ASSERT_NE(0u, ::VirtualQuery(occupied.get(), &information, sizeof(information)));
            ASSERT_EQ(MEM_COMMIT, information.State);
            ASSERT_EQ(MEM_PRIVATE, information.Type);
            EXPECT_EQ(0x67, occupied.get()[0]);
            EXPECT_EQ(0, source.data()[0]);

            EXPECT_FALSE(source.map_alias(source.data(), 0x1000, 0x1000));
            EXPECT_EQ(0, source.data()[0]);
        }
#endif

        TEST(SharedHostBufferTest, NameStaysOpenableWhileAnyHolderRemains)
        {
            std::optional<utils::shared_host_buffer> creator = utils::shared_host_buffer::create_named(0x1000);
            const auto name = creator->name();
            if (name.empty())
            {
                GTEST_SKIP() << "This host has no named shared memory";
            }
            std::memcpy(creator->data(), "shared", 7);

            auto holder = utils::shared_host_buffer::open_named(name, 0x1000);
            ASSERT_TRUE(holder.has_value());

            creator.reset();

            const auto reopened = utils::shared_host_buffer::open_named(name, 0x1000);
            ASSERT_TRUE(reopened.has_value());
            EXPECT_STREQ("shared", reinterpret_cast<const char*>(reopened->data()));
        }

        TEST(SharedHostBufferTest, NameIsGoneOnceTheLastHolderReleases)
        {
            std::string name{};
            {
                const auto creator = utils::shared_host_buffer::create_named(0x1000);
                name = creator.name();
                if (name.empty())
                {
                    GTEST_SKIP() << "This host has no named shared memory";
                }
                const auto holder = utils::shared_host_buffer::open_named(name, 0x1000);
                ASSERT_TRUE(holder.has_value());
            }

            EXPECT_FALSE(utils::shared_host_buffer::open_named(name, 0x1000).has_value());
        }

        TEST(SharedHostBufferTest, OneProcessCanHoldManyMappingsOfAName)
        {
            const auto creator = utils::shared_host_buffer::create_named(0x1000);
            if (creator.name().empty())
            {
                GTEST_SKIP() << "This host has no named shared memory";
            }

            std::vector<utils::shared_host_buffer> holders{};
            for (size_t i = 0; i < 100; ++i)
            {
                auto holder = utils::shared_host_buffer::open_named(creator.name(), 0x1000);
                ASSERT_TRUE(holder.has_value()) << i;
                holders.push_back(std::move(*holder));
            }
        }

#if !defined(_WIN32) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
        TEST(SharedHostBufferTest, TheNameOfABufferWhoseHoldersAllDiedIsRemoved)
        {
            int name_pipe[2]{};
            ASSERT_EQ(0, ::pipe(name_pipe));

            const auto child = ::fork();
            ASSERT_GE(child, 0);
            if (child == 0)
            {
                // Dies holding the buffer, without the release that would unlink its name.
                static std::optional<utils::shared_host_buffer> buffer{};
                buffer = utils::shared_host_buffer::create_named(0x1000);
                const auto& name = buffer->name();
                (void)!::write(name_pipe[1], name.c_str(), name.size() + 1);
                ::_exit(0);
            }

            char name[256]{};
            const auto name_length = ::read(name_pipe[0], name, sizeof(name) - 1);
            ::close(name_pipe[0]);
            ::close(name_pipe[1]);
            ASSERT_EQ(child, ::waitpid(child, nullptr, 0));
            if (name_length <= 1)
            {
                GTEST_SKIP() << "This host has no named shared memory";
            }

            EXPECT_FALSE(utils::shared_host_buffer::open_named(name, 0x1000).has_value());

            const auto descriptor = ::shm_open(name, O_RDWR, 0600);
            EXPECT_LT(descriptor, 0);
            if (descriptor >= 0)
            {
                ::close(descriptor);
                ::shm_unlink(name);
            }
        }
#endif
    }
}
