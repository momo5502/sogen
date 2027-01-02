#include "std_include.hpp"

#include <sys/stat.h>

namespace sogen
{
    struct file_system_test_access
    {
        static std::filesystem::path translate(const file_system& fs, const windows_path& path)
        {
            if (!path.is_absolute())
            {
                throw std::runtime_error("Only absolute paths can be translated: " + path.string());
            }

            return fs.translate(path).value_or(std::filesystem::path{});
        }
    };
} // namespace sogen

namespace sogen::test
{
    namespace
    {
        void write_host_file(const std::filesystem::path& path, const std::string_view contents)
        {
            std::ofstream stream(path, std::ios::binary);
            stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        }

        std::string read_host_file(const std::filesystem::path& path)
        {
            std::ifstream stream(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
        }

        std::string read_guest_file(const guest_file& file, const size_t size)
        {
            std::string contents(size, '\0');
            contents.resize(file.read(std::as_writable_bytes(std::span(contents))));
            return contents;
        }

        bool host_directory_is_case_sensitive(const std::filesystem::path& directory)
        {
            const auto probe = directory / "SogenCaseProbe";
            std::error_code ec{};

            write_host_file(probe, "probe");
            if (!std::filesystem::exists(probe, ec))
            {
                return false;
            }

            const auto lowercase_resolves = std::filesystem::exists(directory / "sogencaseprobe", ec);
            std::filesystem::remove(probe, ec);

            return !lowercase_resolves;
        }

        class FileSystemTest : public testing::Test
        {
          protected:
            void SetUp() override
            {
                this->root = std::filesystem::temp_directory_path() /
                             ("sogen-file-system-test-" + std::to_string(std::random_device{}()) + std::to_string(std::random_device{}()));
                std::filesystem::create_directories(this->root / "c" / "windows");
                std::filesystem::create_directories(this->root / "a");
                std::filesystem::create_directories(this->root / "mapped" / "deep");
                std::filesystem::create_directories(this->root / "other");
                this->root = std::filesystem::canonical(this->root);

                write_host_file(this->root / "c" / "x.txt", "root");
                write_host_file(this->root / "mapped" / "x.txt", "mapped");
                write_host_file(this->root / "other" / "y.txt", "other");
                write_host_file(this->root / "single.txt", "single");
            }

            void TearDown() override
            {
                std::error_code ec{};
                std::filesystem::remove_all(this->root, ec);
            }

            std::filesystem::path root{};
        };

        class CaseSensitiveFileSystemTest : public FileSystemTest
        {
          protected:
            void SetUp() override
            {
                FileSystemTest::SetUp();

                if (!host_directory_is_case_sensitive(this->root))
                {
                    GTEST_SKIP() << "host filesystem is case insensitive";
                }
            }
        };
    }

    TEST_F(FileSystemTest, ParentComponentsResolveInGuestSpace)
    {
        file_system fs{this->root};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped");

        EXPECT_EQ(this->root / "a" / "a.txt", file_system_test_access::translate(fs, windows_path{'a', {u"..", u"..", u"..", u"a.txt"}}));
        EXPECT_EQ(this->root / "a" / "a.txt",
                  file_system_test_access::translate(fs, windows_path{'a', {u"b", u"..", u"..", u"b", u"..", u"a.txt"}}));
        EXPECT_EQ(this->root / "c" / "x.txt", file_system_test_access::translate(fs, windows_path{'c', {u"mnt", u"..", u"x.txt"}}));
        EXPECT_EQ(this->root / "c" / "x.txt", file_system_test_access::translate(fs, windows_path{'c', {u"mnt", u"..", u"..", u"x.txt"}}));
    }

    TEST_F(FileSystemTest, DeepestMountWins)
    {
        file_system fs{this->root};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped");
        fs.map(windows_path{'c', {u"mnt", u"deep"}}, this->root / "other");
        fs.map(windows_path{'c', {u"mnt", u"exact.txt"}}, this->root / "single.txt");

        EXPECT_EQ(this->root / "mapped" / "sub" / "a.txt",
                  file_system_test_access::translate(fs, windows_path{'c', {u"mnt", u"sub", u"a.txt"}}));
        EXPECT_EQ(this->root / "other" / "y.txt", file_system_test_access::translate(fs, windows_path{'c', {u"mnt", u"deep", u"y.txt"}}));
        EXPECT_EQ(this->root / "single.txt", file_system_test_access::translate(fs, windows_path{'c', {u"mnt", u"exact.txt"}}));

        const auto result = fs.open(windows_path{'c', {u"mnt", u"exact.txt"}}, u"rb");
        ASSERT_TRUE(result.file);
        EXPECT_EQ(6, result.file->size());
    }

    TEST_F(FileSystemTest, UnknownDrivesDoNotResolve)
    {
        file_system fs{this->root};

        EXPECT_TRUE(file_system_test_access::translate(fs, windows_path{'z', {u"x.txt"}}).empty());
        EXPECT_FALSE(fs.stat(windows_path{'z', {}}));

        const auto result = fs.open(windows_path{'z', {u"x.txt"}}, u"wb");
        EXPECT_FALSE(result.file);
        EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, result.status);
        EXPECT_FALSE(std::filesystem::exists(this->root / "z"));
    }

    TEST_F(FileSystemTest, DrivesComeFromMounts)
    {
        file_system fs{this->root};
        EXPECT_EQ((std::set<char>{'a', 'c'}), fs.list_drives());

        fs.map(windows_path{'d', {}}, this->root / "other");
        EXPECT_EQ((std::set<char>{'a', 'c', 'd'}), fs.list_drives());
        EXPECT_EQ(this->root / "other" / "y.txt", file_system_test_access::translate(fs, windows_path{'d', {u"y.txt"}}));
    }

    TEST_F(FileSystemTest, ListingIncludesChildMounts)
    {
        file_system fs{this->root};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped");
        fs.map(windows_path{'c', {u"windows"}}, this->root / "single.txt");
        fs.map(windows_path{'c', {u"missing"}}, this->root / "does-not-exist");

        std::map<std::u16string, bool> entries{};
        for (const auto& entry : fs.list_directory(windows_path{'c', {}}))
        {
            EXPECT_FALSE(entries.contains(entry.name));
            entries[entry.name] = entry.is_directory;
        }

        EXPECT_EQ((std::map<std::u16string, bool>{{u"mnt", true}, {u"windows", false}, {u"x.txt", false}}), entries);
        auto names = fs.list_directory_names(windows_path{'c', {}});
        std::ranges::sort(names);
        EXPECT_EQ((std::vector<std::u16string>{u"mnt", u"windows", u"x.txt"}), names);
    }

    TEST_F(FileSystemTest, FoldersAboveADeeperMountExist)
    {
        file_system fs{this->root};
        fs.map(windows_path{'c', {u"tools", u"deep", u"tool.exe"}}, this->root / "single.txt");
        fs.map(windows_path{'c', {u"absent", u"deep"}}, this->root / "does-not-exist");

        for (const auto& folder : {windows_path{'c', {u"tools"}}, windows_path{'c', {u"tools", u"deep"}}})
        {
            const auto folder_stat = fs.stat(folder);
            ASSERT_TRUE(folder_stat);
            EXPECT_TRUE((folder_stat->st_mode & S_IFMT) == S_IFDIR);
        }

        const auto tools = fs.stat(windows_path{'c', {u"tools"}})->st_ino;
        const auto deep = fs.stat(windows_path{'c', {u"tools", u"deep"}})->st_ino;
        const auto tool = fs.stat(windows_path{'c', {u"tools", u"deep", u"tool.exe"}})->st_ino;
        EXPECT_NE(tools, deep);
        EXPECT_NE(tools, tool);
        EXPECT_NE(deep, tool);
        EXPECT_EQ(tools, fs.stat(windows_path{'c', {u"Tools"}})->st_ino);

        EXPECT_FALSE(fs.stat(windows_path{'c', {u"absent"}}));

        auto names = fs.list_directory_names(windows_path{'c', {}});
        std::ranges::sort(names);
        EXPECT_EQ((std::vector<std::u16string>{u"tools", u"windows", u"x.txt"}), names);

        const auto entries = fs.list_directory(windows_path{'c', {u"tools"}});
        ASSERT_EQ(1u, entries.size());
        EXPECT_EQ(u"deep", entries.front().name);
        EXPECT_TRUE(entries.front().is_directory);
        ASSERT_TRUE(entries.front().stat);
        EXPECT_EQ(deep, entries.front().stat->st_ino);
    }

    TEST_F(FileSystemTest, RenameAcrossMountsCopiesFile)
    {
        file_system fs{this->root, filesystem_mode::read_write};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped", filesystem_mode::read_write);

        EXPECT_EQ(STATUS_SUCCESS, fs.rename(windows_path{'c', {u"mnt", u"x.txt"}}, windows_path{'c', {u"moved.txt"}}));
        EXPECT_FALSE(std::filesystem::exists(this->root / "mapped" / "x.txt"));
        EXPECT_EQ("mapped", read_host_file(this->root / "c" / "moved.txt"));

        EXPECT_EQ(STATUS_NOT_SAME_DEVICE, fs.rename(windows_path{'c', {u"moved.txt"}}, windows_path{'a', {u"moved.txt"}}));
        EXPECT_EQ(STATUS_NOT_SAME_DEVICE, fs.rename(windows_path{'c', {u"mnt", u"deep"}}, windows_path{'c', {u"deep"}}));
    }

    TEST_F(FileSystemTest, DirectoryMountPointsCannotBeRemovedOrRenamed)
    {
        file_system fs{this->root, filesystem_mode::read_write};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped", filesystem_mode::read_write);

        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.remove(windows_path{'c', {u"mnt"}}));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.remove(windows_path{'c', {}}));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.rename(windows_path{'c', {u"mnt"}}, windows_path{'c', {u"renamed"}}));
        EXPECT_TRUE(std::filesystem::exists(this->root / "mapped" / "x.txt"));
    }

    TEST_F(FileSystemTest, FileMountsCanBeRemovedAndRenamed)
    {
        file_system fs{this->root, filesystem_mode::read_write};
        fs.map(windows_path{'c', {u"single.txt"}}, this->root / "single.txt", filesystem_mode::read_write);
        fs.map(windows_path{'c', {u"other.txt"}}, this->root / "other" / "y.txt", filesystem_mode::read_write);

        EXPECT_EQ(STATUS_SUCCESS, fs.rename(windows_path{'c', {u"x.txt"}}, windows_path{'c', {u"single.txt"}}));
        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "x.txt"));
        EXPECT_EQ("root", read_host_file(this->root / "single.txt"));

        EXPECT_EQ(STATUS_SUCCESS, fs.rename(windows_path{'c', {u"other.txt"}}, windows_path{'c', {u"moved.txt"}}));
        EXPECT_FALSE(std::filesystem::exists(this->root / "other" / "y.txt"));
        EXPECT_EQ("other", read_host_file(this->root / "c" / "moved.txt"));

        EXPECT_EQ(STATUS_SUCCESS, fs.remove(windows_path{'c', {u"single.txt"}}));
        EXPECT_FALSE(std::filesystem::exists(this->root / "single.txt"));
    }

    TEST_F(FileSystemTest, ReadOnlyMountsRejectWrites)
    {
        file_system fs{this->root, filesystem_mode::read_only};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped", filesystem_mode::read_write);

        const windows_path existing{'c', {u"x.txt"}};
        const windows_path missing{'c', {u"new.txt"}};

        EXPECT_FALSE(fs.is_writable(existing));
        EXPECT_TRUE(fs.open(existing, u"rb").file);
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.open(existing, u"r+b").status);
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.open(existing, u"ab").status);
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.open(missing, u"wb").status);
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.create_directory(windows_path{'c', {u"dir"}}));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.remove(existing));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.rename(existing, missing));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.rename(windows_path{'c', {u"mnt", u"x.txt"}}, missing));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.rename(existing, windows_path{'c', {u"mnt", u"moved.txt"}}));

        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "new.txt"));
        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "dir"));
        EXPECT_EQ("root", read_host_file(this->root / "c" / "x.txt"));
        EXPECT_EQ("mapped", read_host_file(this->root / "mapped" / "x.txt"));

        const windows_path writable{'c', {u"mnt", u"new.txt"}};
        EXPECT_TRUE(fs.is_writable(writable));
        EXPECT_TRUE(fs.open(writable, u"wb").file);
        EXPECT_EQ(STATUS_SUCCESS, fs.create_directory(windows_path{'c', {u"mnt", u"dir"}}));
        EXPECT_EQ(STATUS_SUCCESS, fs.remove(writable));
    }

    TEST_F(FileSystemTest, NestedDirectoriesRespectMountsAndRejectFileAncestors)
    {
        file_system fs{this->root, filesystem_mode::read_only};
        fs.map(windows_path{u"C:\\mnt"}, this->root / "mapped", filesystem_mode::read_write);

        const windows_path directory{u"C:\\mnt\\parent\\child"};
        EXPECT_EQ(STATUS_SUCCESS, fs.create_directories(directory));
        EXPECT_EQ(STATUS_SUCCESS, fs.create_directories(directory));
        EXPECT_TRUE(std::filesystem::is_directory(this->root / "mapped" / "parent" / "child"));
        EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, fs.create_directories(windows_path{u"C:\\mnt\\x.txt\\child"}));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.create_directories(windows_path{u"C:\\parent\\child"}));
        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "parent"));
    }

    TEST_F(FileSystemTest, CopyOnWriteRootKeepsChangesInItsLayerAcrossInstances)
    {
        const auto layer = this->root / "layer";
        write_host_file(this->root / "c" / "deleted.txt", "deleted");

        const windows_path modified{'c', {u"x.txt"}};
        const windows_path deleted{'c', {u"deleted.txt"}};
        constexpr std::string_view contents = "changed";

        {
            file_system fs{this->root, filesystem_mode::copy_on_write, layer};
            guest_file file{fs, modified, u"wb", fs.open(modified, u"wb").file};
            ASSERT_TRUE(file);
            ASSERT_EQ(contents.size(), file.write(std::as_bytes(std::span(contents))));
            ASSERT_TRUE(file.flush());
            ASSERT_EQ(STATUS_SUCCESS, fs.remove(deleted));
        }

        file_system fs{this->root, filesystem_mode::copy_on_write, layer};
        EXPECT_EQ(contents, read_guest_file(guest_file{fs, modified, u"rb", fs.open_read(modified).file}, 16));
        EXPECT_FALSE(fs.stat(deleted));

        EXPECT_EQ("root", read_host_file(this->root / "c" / "x.txt"));
        EXPECT_EQ("deleted", read_host_file(this->root / "c" / "deleted.txt"));
        EXPECT_EQ(contents, read_host_file(layer / "c" / "upper" / "x.txt"));
    }

    TEST_F(FileSystemTest, ACopyOnWriteFileKeepsItsNumberUntilItsLastLinkIsGone)
    {
        const windows_path original{'c', {u"x.txt"}};
        const windows_path second{'c', {u"second.txt"}};
        file_system fs{this->root, filesystem_mode::copy_on_write, this->root / "layer"};
        const auto identity = [&](const windows_path& path) {
            const auto opened = fs.open_read(path);
            return opened.file ? fs.get_file_identity(path, *opened.file) : std::nullopt;
        };

        const auto before = identity(original);
        ASSERT_TRUE(before);
        ASSERT_EQ(STATUS_SUCCESS, fs.link(original, second, false));
        EXPECT_EQ(before, identity(second));

        ASSERT_EQ(STATUS_SUCCESS, fs.remove(original));
        EXPECT_EQ(before, identity(second));
    }

    TEST_F(FileSystemTest, AHandleStaysOnItsPathWhenTheFileIsCopiedUp)
    {
        const windows_path original{'c', {u"x.txt"}};
        file_system fs{this->root, filesystem_mode::copy_on_write, this->root / "layer"};
        const guest_file file{fs, original, u"rb", fs.open_read(original).file};

        ASSERT_EQ(STATUS_SUCCESS, fs.link(original, windows_path{'c', {u"second.txt"}}, false));
        EXPECT_TRUE(file.is_path_current());

        ASSERT_EQ(STATUS_SUCCESS, fs.remove(original));
        EXPECT_FALSE(file.is_path_current());
    }

    TEST_F(FileSystemTest, ReadOnlyFileMountOverridesDownloadedAndCopyOnWriteVersions)
    {
        const auto layer = this->root / "layer";
        const windows_path path{'c', {u"x.txt"}};
        {
            file_system fs{this->root, filesystem_mode::copy_on_write, layer};
            guest_file file{fs, path, u"wb", fs.open(path, u"wb").file};
            ASSERT_TRUE(file);
            constexpr std::string_view contents = "game-layer";
            ASSERT_EQ(contents.size(), file.write(std::as_bytes(std::span(contents))));
            ASSERT_TRUE(file.flush());
        }

        const auto bundled = this->root / "bundled.dll";
        write_host_file(bundled, "apk-version");
        file_system fs{this->root, filesystem_mode::copy_on_write, layer};
        fs.map(path, bundled, filesystem_mode::read_only);
        write_host_file(this->root / "c" / "x.txt", "new-download");

        guest_file file{fs, path, u"rb", fs.open_read(path).file};
        ASSERT_TRUE(file);
        EXPECT_EQ("apk-version", read_guest_file(file, 32));
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.open(path, u"wb").status);
        EXPECT_EQ(STATUS_ACCESS_DENIED, fs.remove(path));
        EXPECT_EQ("game-layer", read_host_file(layer / "c" / "upper" / "x.txt"));
        EXPECT_EQ("new-download", read_host_file(this->root / "c" / "x.txt"));
        EXPECT_EQ("apk-version", read_host_file(bundled));
    }

    TEST_F(FileSystemTest, RootLayerRequiresCopyOnWriteRoot)
    {
        EXPECT_THROW(file_system(this->root, filesystem_mode::copy_on_write), std::runtime_error);
        EXPECT_THROW(file_system({}, filesystem_mode::copy_on_write, this->root / "layer"), std::runtime_error);
        EXPECT_THROW(file_system(this->root, filesystem_mode::read_write, this->root / "layer"), std::runtime_error);
    }

    TEST_F(FileSystemTest, CreatedEntriesKeepTheGuestSpelling)
    {
        file_system fs{this->root, filesystem_mode::read_only};
        fs.map(windows_path{'c', {u"mnt"}}, this->root / "mapped", filesystem_mode::read_write);

        ASSERT_EQ(STATUS_SUCCESS, fs.create_directory(windows_path{u"C:\\Mnt\\RiotClientElectron"}));
        ASSERT_TRUE(fs.open(windows_path{u"C:\\MNT\\RiotClientElectron\\Snapshot_Blob.bin"}, u"wb").file);

        std::set<std::string> names{};
        for (const auto& entry : std::filesystem::directory_iterator(this->root / "mapped"))
        {
            names.insert(entry.path().filename().string());
        }
        EXPECT_TRUE(names.contains("RiotClientElectron"));
        EXPECT_EQ("Snapshot_Blob.bin",
                  std::filesystem::directory_iterator(this->root / "mapped" / "RiotClientElectron")->path().filename());

        EXPECT_TRUE(fs.stat(windows_path{u"c:\\mnt\\riotclientelectron\\snapshot_blob.bin"}));
    }

    TEST_F(FileSystemTest, ExplicitMountReplacesRootDrive)
    {
        file_system fs{this->root, filesystem_mode::read_only};
        fs.map(windows_path{'c', {}}, this->root / "mapped", filesystem_mode::read_write);

        EXPECT_EQ(this->root / "mapped" / "x.txt", file_system_test_access::translate(fs, windows_path{'c', {u"x.txt"}}));
        EXPECT_TRUE(fs.is_writable(windows_path{'c', {u"x.txt"}}));
        EXPECT_FALSE(fs.is_writable(windows_path{'a', {u"x.txt"}}));
    }

    TEST_F(FileSystemTest, HandlesReportWriteAccess)
    {
        file_system fs{this->root, filesystem_mode::read_write};
        const windows_path path{'c', {u"x.txt"}};

        const guest_file reader{fs, path, u"rb", fs.open(path, u"rb").file};
        const guest_file writer{fs, path, u"r+b", fs.open(path, u"r+b").file};
        const guest_file directory{fs, windows_path{'c', {}}};

        EXPECT_FALSE(reader.is_writable());
        EXPECT_TRUE(writer.is_writable());
        EXPECT_FALSE(directory.is_writable());
    }

    TEST_F(FileSystemTest, DeferredOperationsRunOnClose)
    {
        file_system fs{this->root, filesystem_mode::read_write};
        const windows_path source{'c', {u"x.txt"}};
        const windows_path target{'c', {u"renamed.txt"}};

        {
            guest_file file{fs, source, u"rb", fs.open(source, u"rb").file};
            file.defer_rename(target);
        }

        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "x.txt"));
        EXPECT_EQ("root", read_host_file(this->root / "c" / "renamed.txt"));

        {
            guest_file file{fs, target, u"rb", fs.open(target, u"rb").file};
            file.set_delete_on_close(true);
        }

        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "renamed.txt"));
    }

    TEST_F(FileSystemTest, SnapshotRestoreKeepsWrittenContents)
    {
        file_system fs{this->root, filesystem_mode::read_write};
        const windows_path path{'c', {u"new.bin"}};
        constexpr std::string_view contents = "snapshot";

        guest_file file{fs, path, u"w+b", fs.open(path, u"w+b").file};
        ASSERT_TRUE(file);
        ASSERT_EQ(contents.size(), file.write(std::as_bytes(std::span(contents))));
        ASSERT_TRUE(file.flush());
        ASSERT_TRUE(file.seek_to(4));

        utils::buffer_serializer serializer{};
        serializer.write(file);

        utils::buffer_deserializer deserializer{serializer};
        deserializer.register_factory<file_system_wrapper>([&] { return file_system_wrapper{fs}; });

        guest_file restored{};
        deserializer.read(restored);

        ASSERT_TRUE(restored);
        EXPECT_EQ(4, restored.tell());
        EXPECT_EQ("shot", read_guest_file(restored, 16));
        EXPECT_EQ(contents, read_host_file(this->root / "c" / "new.bin"));
    }

    TEST_F(FileSystemTest, SnapshotRestoreKeepsDeletePendingAndItsPosixOwner)
    {
        file_system saved_fs{this->root, filesystem_mode::read_write};
        file_system restored_fs{this->root, filesystem_mode::read_write};
        const windows_path path{'c', {u"x.txt"}};

        utils::buffer_serializer serializer{};

        {
            guest_file setter{saved_fs, path, u"rb", saved_fs.open(path, u"rb").file};
            const guest_file other{saved_fs, path, u"rb", saved_fs.open(path, u"rb").file};
            setter.mark_delete_pending(true);

            serializer.write(setter);
            serializer.write(other);
            setter.cancel_delete();
        }

        utils::buffer_deserializer deserializer{serializer};
        deserializer.register_factory<file_system_wrapper>([&] { return file_system_wrapper{restored_fs}; });

        guest_file restored_setter{};
        guest_file restored_other{};
        deserializer.read(restored_setter);
        deserializer.read(restored_other);

        EXPECT_TRUE(restored_other.is_delete_pending());
        EXPECT_TRUE(restored_fs.is_delete_pending(path));

        restored_setter = {};
        EXPECT_FALSE(std::filesystem::exists(this->root / "c" / "x.txt"));
        EXPECT_FALSE(restored_fs.is_delete_pending(path));
    }

    TEST_F(FileSystemTest, SnapshotRestoreRequiresWritableMountForPendingWrites)
    {
        file_system saved_fs{this->root, filesystem_mode::read_write};
        file_system read_only_fs{this->root, filesystem_mode::read_only};
        const windows_path path{'c', {u"x.txt"}};

        const auto get_restore_error = [](const guest_file& file, file_system& fs) -> std::string {
            utils::buffer_serializer serializer{};
            serializer.write(file);

            utils::buffer_deserializer deserializer{serializer};
            deserializer.register_factory<file_system_wrapper>([&] { return file_system_wrapper{fs}; });

            try
            {
                guest_file restored{};
                deserializer.read(restored);
                return {};
            }
            catch (const std::runtime_error& e)
            {
                return e.what();
            }
        };

        const guest_file reader{saved_fs, path, u"rb", saved_fs.open(path, u"rb").file};
        EXPECT_EQ("", get_restore_error(reader, read_only_fs));

        const guest_file writer{saved_fs, path, u"r+b", saved_fs.open(path, u"r+b").file};
        EXPECT_NE(std::string::npos, get_restore_error(writer, read_only_fs).find("with a writable handle"));

        guest_file deleter{saved_fs, path, u"rb", saved_fs.open(path, u"rb").file};
        deleter.set_delete_on_close(true);
        EXPECT_NE(std::string::npos, get_restore_error(deleter, read_only_fs).find("with delete-on-close set"));
        deleter.set_delete_on_close(false);

        guest_file renamer{saved_fs, path, u"rb", saved_fs.open(path, u"rb").file};
        renamer.defer_rename(windows_path{'c', {u"renamed.txt"}});
        EXPECT_NE(std::string::npos, get_restore_error(renamer, read_only_fs).find("with a pending rename"));
    }

    TEST_F(FileSystemTest, MissingPathsKeepTheRequestedSpelling)
    {
        file_system fs{this->root, filesystem_mode::read_write};

        EXPECT_EQ(this->root / "c" / "new.txt", file_system_test_access::translate(fs, windows_path{'c', {u"new.txt"}}));
        EXPECT_EQ(this->root / "c" / "absent" / "deeper" / "new.txt",
                  file_system_test_access::translate(fs, windows_path{'c', {u"absent", u"deeper", u"new.txt"}}));

        ASSERT_TRUE(fs.open(windows_path{'c', {u"new.txt"}}, u"wb").file);
        EXPECT_TRUE(std::filesystem::exists(this->root / "c" / "new.txt"));

        EXPECT_EQ(STATUS_SUCCESS, fs.create_directory(windows_path{'c', {u"made"}}));
        EXPECT_TRUE(std::filesystem::is_directory(this->root / "c" / "made"));
    }

    TEST_F(CaseSensitiveFileSystemTest, HostFilesResolveRegardlessOfCase)
    {
        write_host_file(this->root / "c" / "PROPSYS.dll.mun", "resource");
        file_system fs{this->root};

        EXPECT_EQ(this->root / "c" / "PROPSYS.dll.mun", file_system_test_access::translate(fs, windows_path{'c', {u"propsys.dll.mun"}}));

        const auto result = fs.open(windows_path{'c', {u"propsys.dll.mun"}}, u"rb");
        ASSERT_TRUE(result.file);
        EXPECT_EQ(8, result.file->size());

        EXPECT_TRUE(fs.stat(windows_path{'c', {u"propsys.dll.mun"}}));
    }

    TEST_F(CaseSensitiveFileSystemTest, ADistinctCasedSiblingDoesNotDisableRecovery)
    {
        write_host_file(this->root / "mapped" / "CaseProbe", "upper");
        write_host_file(this->root / "mapped" / "cASEpROBE", "lower");
        write_host_file(this->root / "mapped" / "Mixed.txt", "content");
        file_system fs{this->root};
        fs.map(windows_path{'d', {}}, this->root / "mapped");

        EXPECT_EQ(this->root / "mapped" / "Mixed.txt", file_system_test_access::translate(fs, windows_path{'d', {u"mixed.txt"}}));
    }

    TEST_F(CaseSensitiveFileSystemTest, ADirectoryMountWithATrailingSeparatorRecoversCase)
    {
        write_host_file(this->root / "c" / "Mixed.txt", "content");
        file_system fs{this->root};
        fs.map(windows_path{'d', {}}, this->root / "c" / "");

        EXPECT_EQ(this->root / "c" / "Mixed.txt", file_system_test_access::translate(fs, windows_path{'d', {u"mixed.txt"}}));
    }

#ifdef OS_WINDOWS
    TEST_F(FileSystemTest, DriveRootCanBeMounted)
    {
        const auto* windows_directory_name = std::getenv("WINDIR");
        ASSERT_NE(nullptr, windows_directory_name);
        const std::filesystem::path windows_directory{windows_directory_name};
        const auto drive_root = windows_directory.root_path();
        std::error_code ec{};
        file_system fs{this->root};
        fs.map(windows_path{'d', {}}, drive_root);
        const auto host_path = file_system_test_access::translate(fs, windows_path{'d', {windows_directory.filename().u16string()}});

        EXPECT_TRUE(std::filesystem::equivalent(host_path, windows_directory, ec));
    }
#endif

    TEST_F(CaseSensitiveFileSystemTest, IntermediateDirectoriesResolveRegardlessOfCase)
    {
        std::filesystem::create_directories(this->root / "c" / "WinSxS" / "Manifests");
        write_host_file(this->root / "c" / "WinSxS" / "Manifests" / "Common-Controls.manifest", "manifest");
        file_system fs{this->root, filesystem_mode::read_write};

        EXPECT_EQ(this->root / "c" / "WinSxS" / "Manifests" / "Common-Controls.manifest",
                  file_system_test_access::translate(fs, windows_path{'c', {u"winsxs", u"manifests", u"common-controls.manifest"}}));
        EXPECT_TRUE(fs.open(windows_path{'c', {u"winsxs", u"manifests", u"common-controls.manifest"}}, u"rb").file);

        EXPECT_EQ(this->root / "c" / "WinSxS" / "Manifests" / "new.manifest",
                  file_system_test_access::translate(fs, windows_path{'c', {u"winsxs", u"manifests", u"new.manifest"}}));
        EXPECT_EQ(STATUS_SUCCESS, fs.create_directory(windows_path{'c', {u"winsxs", u"policies"}}));
        EXPECT_TRUE(std::filesystem::is_directory(this->root / "c" / "WinSxS" / "policies"));
    }

    TEST_F(CaseSensitiveFileSystemTest, AmbiguousMatchesResolveDeterministically)
    {
        write_host_file(this->root / "c" / "Ambiguous.txt", "upper");
        write_host_file(this->root / "c" / "aMBIGUOUS.txt", "lower");
        file_system fs{this->root};

        EXPECT_EQ(this->root / "c" / "Ambiguous.txt", file_system_test_access::translate(fs, windows_path{'c', {u"ambiguous.txt"}}));

        write_host_file(this->root / "c" / "ambiguous.txt", "exact");
        EXPECT_EQ(this->root / "c" / "ambiguous.txt", file_system_test_access::translate(fs, windows_path{'c', {u"ambiguous.txt"}}));
        EXPECT_EQ("exact", read_host_file(file_system_test_access::translate(fs, windows_path{'c', {u"ambiguous.txt"}})));
    }

    TEST_F(CaseSensitiveFileSystemTest, CaseRecoveryStaysInsideTheMount)
    {
        std::filesystem::create_directories(this->root / "Escape");
        write_host_file(this->root / "Escape" / "secret.txt", "secret");
        file_system fs{this->root};

        const windows_path escaping{'c', {u"..", u"escape", u"secret.txt"}};
        EXPECT_EQ(this->root / "c" / "escape" / "secret.txt", file_system_test_access::translate(fs, escaping));
        EXPECT_FALSE(fs.open(escaping, u"rb").file);
    }
} // namespace sogen::test
