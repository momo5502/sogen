#include "std_include.hpp"

namespace sogen::syscalls
{
    NTSTATUS handle_NtSetInformationFile(const syscall_context& c, handle file_handle,
                                         emulator_object<IO_STATUS_BLOCK<EmulatorTraits<Emu64>>> io_status_block, uint64_t file_information,
                                         ULONG length, FILE_INFORMATION_CLASS info_class);
    NTSTATUS handle_NtClose(const syscall_context& c, handle h);
}

namespace sogen::test
{
    namespace
    {
        class FileRenameTest : public testing::Test
        {
          protected:
            std::filesystem::path directory =
                std::filesystem::temp_directory_path() /
                ("sogen-file-rename-test-" + std::to_string(getpid()) + "-" + std::to_string(std::random_device{}()));
            windows_emulator emu = create_empty_emulator();
            uint64_t storage{};
            handle source_handle{};

            void SetUp() override
            {
                ASSERT_TRUE(std::filesystem::create_directory(this->directory));
                std::ofstream(this->directory / "source.txt") << "source";
                std::ofstream(this->directory / "existing.txt") << "existing";

                this->emu.file_sys.map(windows_path{'x', {}}, this->directory, filesystem_mode::read_write);
                this->storage = this->emu.memory.allocate_memory(0x1000, memory_permission::read_write);

                const windows_path source{'x', {u"source.txt"}};
                file f{};
                f.name = source.u16string();
                f.access_mask = DELETE;
                f.handle = guest_file{this->emu.file_sys, source, u"rb", this->emu.file_sys.open(source, u"rb").file};
                ASSERT_TRUE(f.handle);
                this->source_handle = this->emu.process.files.store(std::move(f));
            }

            void TearDown() override
            {
                std::error_code error{};
                std::filesystem::remove_all(this->directory, error);
            }

            syscall_context context()
            {
                return {.win_emu = this->emu, .emu = this->emu.vcpu(0).cpu, .vcpu = this->emu.vcpu(0), .proc = this->emu.process};
            }

            NTSTATUS rename(const std::u16string_view target, const bool replace_if_exists)
            {
                return this->set_name(target, replace_if_exists, FileRenameInformation);
            }

            NTSTATUS link(const std::u16string_view target, const bool replace_if_exists)
            {
                return this->set_name(target, replace_if_exists, FileLinkInformation);
            }

            NTSTATUS set_name(const std::u16string_view target, const bool replace_if_exists, const FILE_INFORMATION_CLASS info_class)
            {
                const auto info_address = this->storage + 0x100;
                const auto name_length = static_cast<ULONG>(target.size() * sizeof(char16_t));

                FILE_RENAME_INFORMATION info{};
                info.ReplaceIfExists = static_cast<BOOLEAN>(replace_if_exists);
                info.FileNameLength = name_length;
                this->emu.memory.write_memory(info_address, &info, sizeof(info));
                this->emu.memory.write_memory(info_address + offsetof(FILE_RENAME_INFORMATION, FileName), target.data(), name_length);

                return syscalls::handle_NtSetInformationFile(this->context(), this->source_handle, {this->emu.memory, this->storage},
                                                             info_address, sizeof(info) + name_length, info_class);
            }

            std::string read_host_file(const std::string_view name) const
            {
                std::ifstream stream(this->directory / name);
                return {std::istreambuf_iterator<char>(stream), {}};
            }

            void close_source()
            {
                ASSERT_EQ(STATUS_SUCCESS, syscalls::handle_NtClose(this->context(), this->source_handle));
            }
        };
    }

    TEST_F(FileRenameTest, RenameOntoItselfSucceeds)
    {
        EXPECT_EQ(STATUS_SUCCESS, this->rename(u"x:\\source.txt", false));
        EXPECT_EQ(STATUS_SUCCESS, this->rename(u"source.txt", false));
        EXPECT_EQ(STATUS_SUCCESS, this->rename(u"x:\\SOURCE.TXT", false));
        this->close_source();

        EXPECT_EQ("source", this->read_host_file("source.txt"));
    }

    TEST_F(FileRenameTest, NoReplaceOntoExistingFileIsRefused)
    {
        EXPECT_EQ(STATUS_OBJECT_NAME_COLLISION, this->rename(u"x:\\existing.txt", false));
        EXPECT_EQ(STATUS_OBJECT_NAME_COLLISION, this->rename(u"existing.txt", false));
        this->close_source();

        EXPECT_EQ("source", this->read_host_file("source.txt"));
        EXPECT_EQ("existing", this->read_host_file("existing.txt"));
    }

    TEST_F(FileRenameTest, MissingParentIsRefused)
    {
        EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, this->rename(u"x:\\missing\\target.txt", false));
        EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, this->rename(u"x:\\existing.txt\\target.txt", true));
        this->close_source();

        EXPECT_EQ("source", this->read_host_file("source.txt"));
    }

    TEST_F(FileRenameTest, ReplaceOntoExistingFileRenamesAtClose)
    {
        EXPECT_EQ(STATUS_SUCCESS, this->rename(u"x:\\existing.txt", true));
        this->close_source();

        EXPECT_FALSE(std::filesystem::exists(this->directory / "source.txt"));
        EXPECT_EQ("source", this->read_host_file("existing.txt"));
    }

    TEST_F(FileRenameTest, RenameToFreshNameRenamesAtClose)
    {
        EXPECT_EQ(STATUS_SUCCESS, this->rename(u"fresh.txt", false));
        this->close_source();

        EXPECT_FALSE(std::filesystem::exists(this->directory / "source.txt"));
        EXPECT_EQ("source", this->read_host_file("fresh.txt"));
    }

    TEST_F(FileRenameTest, ClearingShortNameRequiresDeleteAccessAndValidInput)
    {
        const auto info_address = this->storage + 0x100;
        FILE_NAME_INFORMATION info{};
        this->emu.memory.write_memory(info_address, &info, sizeof(info));

        const auto set_short_name = [&](const ULONG length, const uint64_t address = 0) {
            return syscalls::handle_NtSetInformationFile(this->context(), this->source_handle, {this->emu.memory, this->storage},
                                                         address == 0 ? info_address : address, length, FileShortNameInformation);
        };

        EXPECT_EQ(STATUS_INFO_LENGTH_MISMATCH, set_short_name(sizeof(ULONG)));
        EXPECT_EQ(STATUS_ACCESS_VIOLATION, set_short_name(sizeof(info), 0xDEADBEEF));
        EXPECT_EQ(STATUS_SUCCESS, set_short_name(sizeof(info)));
        this->emu.process.files.get(this->source_handle)->access_mask = GENERIC_ALL;
        EXPECT_EQ(STATUS_SUCCESS, set_short_name(sizeof(info)));

        this->emu.process.files.get(this->source_handle)->access_mask = 0;
        EXPECT_EQ(STATUS_ACCESS_DENIED, set_short_name(sizeof(info)));
        this->close_source();
    }

    TEST_F(FileRenameTest, SettingShortNameDoesNotClaimUnsupportedAlias)
    {
        FILE_NAME_INFORMATION info{};
        info.FileNameLength = sizeof(char16_t);
        info.FileName[0] = L'X';
        const auto info_address = this->storage + 0x100;
        this->emu.memory.write_memory(info_address, &info, sizeof(info));

        EXPECT_EQ(STATUS_NOT_SUPPORTED,
                  syscalls::handle_NtSetInformationFile(this->context(), this->source_handle, {this->emu.memory, this->storage},
                                                        info_address, sizeof(info), FileShortNameInformation));
        this->close_source();
    }

    TEST_F(FileRenameTest, LinkedNamesShareTheFile)
    {
        ASSERT_EQ(STATUS_SUCCESS, this->link(u"\\??\\x:\\second.txt", false));
        this->close_source();

        std::ofstream(this->directory / "second.txt") << "changed";
        EXPECT_EQ("changed", this->read_host_file("source.txt"));
    }

    TEST_F(FileRenameTest, LinkReplacesAnExistingFileOnlyWhenAsked)
    {
        EXPECT_EQ(STATUS_OBJECT_NAME_COLLISION, this->link(u"existing.txt", false));
        EXPECT_EQ("existing", this->read_host_file("existing.txt"));

        EXPECT_EQ(STATUS_SUCCESS, this->link(u"existing.txt", true));
        EXPECT_EQ(STATUS_SUCCESS, this->link(u"source.txt", true));
        EXPECT_EQ("source", this->read_host_file("existing.txt"));
        EXPECT_EQ("source", this->read_host_file("source.txt"));

        const std::filesystem::directory_iterator files{this->directory};
        EXPECT_EQ(2, std::distance(begin(files), end(files)));
    }

    TEST_F(FileRenameTest, LinkIntoAMissingFolderOrOntoAFolderIsRefused)
    {
        ASSERT_TRUE(std::filesystem::create_directory(this->directory / "folder"));
        EXPECT_EQ(STATUS_OBJECT_PATH_NOT_FOUND, this->link(u"x:\\missing\\target.txt", false));
        EXPECT_EQ(STATUS_ACCESS_DENIED, this->link(u"folder", true));
        EXPECT_EQ(STATUS_INVALID_PARAMETER, this->link(u"", false));
    }
}
