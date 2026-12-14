#include "shared_commands.hpp"

namespace sogen::gdb_stub
{
    std::tm to_local_tm(std::time_t time)
    {
        std::tm tm_snapshot{};
#if defined(_WIN32)
        localtime_s(&tm_snapshot, &time);
#else
        localtime_r(&time, &tm_snapshot);
#endif
        return tm_snapshot;
    }

    std::string format_local_time(std::chrono::system_clock::time_point timestamp, const char* format)
    {
        const auto tt = std::chrono::system_clock::to_time_t(timestamp);
        const auto local_tm = to_local_tm(tt);

        std::ostringstream oss;
        oss << std::put_time(&local_tm, format);
        return oss.str();
    }

    class snapshot_stack
    {
      public:
        explicit snapshot_stack(debugging_handler& handler)
            : handler_(handler)
        {
        }

        snapshot_stack(snapshot_stack&&) = delete;
        snapshot_stack(const snapshot_stack&) = delete;
        snapshot_stack& operator=(snapshot_stack&&) = delete;
        snapshot_stack& operator=(const snapshot_stack&) = delete;

        bool push(const std::string& comment)
        {
            try
            {
                if (entries_.size() >= static_cast<decltype(entries_)::size_type>(std::numeric_limits<int>::max()))
                {
                    return failure("Maximum number of snapshots reached");
                }

                entries_.emplace_back(handler_.create_snapshot(), comment, now());
                last_snapshot_ = static_cast<int>(entries_.size() - 1);
                return success();
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }
            catch (...)
            {
                return failure("Unknown error while creating snapshot");
            }
        }

        bool pop(int index)
        {
            try
            {
                auto pos = resolve_index(index);
                auto data = std::move(entries_[pos].data);

                entries_.erase(entries_.begin() + pos);
                if (!restore_snapshot(data))
                {
                    return failure("Unable to restore snapshot");
                }

                return success();
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }
            catch (...)
            {
                return failure("Unknown error while restoring snapshot");
            }
        }

        bool restore(int index)
        {
            try
            {
                auto pos = resolve_index(index);
                if (!restore_snapshot(entries_[pos].data, pos))
                {
                    return failure("Unable to restore snapshot");
                }
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }

            return success();
        }

        bool remove(int index)
        {
            try
            {
                auto pos = resolve_index(index);
                if (last_snapshot_.has_value())
                {
                    if (last_snapshot_ == pos)
                    {
                        last_snapshot_ = std::nullopt;
                    }
                    else if (last_snapshot_ > pos)
                    {
                        last_snapshot_ = last_snapshot_.value() - 1;
                    }
                }

                entries_.erase(entries_.begin() + pos);

                return success();
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }
            catch (...)
            {
                return failure("Unknown error while removing snapshot");
            }
        }

        bool save(int index, const std::filesystem::path& filename, std::filesystem::path* saved_filename = nullptr)
        {
            try
            {
                auto pos = resolve_index(index);
                auto path = filename.empty() ? generate_filename(entries_[pos].timestamp) : filename;
                std::ofstream file(path, std::ios::binary | std::ios::trunc);

                if (!file)
                {
                    return failure("Cannot open file: " + path.string());
                }

                const auto& data = entries_[pos].data;
                if (!data.empty())
                {
                    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
                }

                if (!file)
                {
                    return failure("Failed to write file: " + path.string());
                }

                file.close();

                if (!file)
                {
                    return failure("Failed to close file: " + path.string());
                }

                entries_[pos].saved = true;

                if (saved_filename)
                {
                    *saved_filename = std::move(path);
                }

                return success();
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }
            catch (...)
            {
                return failure("Unknown error while saving snapshot");
            }
        }

        bool load(const std::filesystem::path& filename, bool restore, std::optional<int> index, const std::string& comment)
        {
            try
            {
                int pos{};
                auto data = read_file(filename);

                if (index.has_value())
                {
                    pos = resolve_index(index.value());
                    entries_[pos].data = std::move(data);
                    entries_[pos].comment = comment;
                    entries_[pos].timestamp = now();
                    entries_[pos].saved = true;
                }
                else
                {
                    if (entries_.size() >= static_cast<decltype(entries_)::size_type>(std::numeric_limits<int>::max()))
                    {
                        return failure("Maximum number of snapshots reached");
                    }

                    entries_.emplace_back(std::move(data), comment, now(), true);
                    pos = static_cast<int>(entries_.size() - 1);
                }

                if (restore && !restore_snapshot(entries_[pos].data, pos))
                {
                    return failure("Unable to restore snapshot");
                }

                return success();
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }
            catch (...)
            {
                return failure("Unknown error while loading snapshot");
            }
        }

        bool edit_comment(const std::string& comment, int index)
        {
            try
            {
                auto pos = resolve_index(index);
                entries_[pos].comment = comment;

                return success();
            }
            catch (const std::exception& e)
            {
                return failure(e.what());
            }
            catch (...)
            {
                return failure("Unknown error while changing snapshot comment");
            }
        }

        void list(const std::function<void(std::string_view)>& output)
        {
            success();

            if (entries_.empty())
            {
                output("Snapshot stack is empty\n");
                return;
            }

            output("S  Idx  Date & Time          Comment\n");

            for (auto i = static_cast<int>(entries_.size()) - 1; i >= 0; --i)
            {
                std::ostringstream oss;

                const auto& entry = entries_[i];
                const auto local_time = format_local_time(entry.timestamp, "%Y-%m-%d %H:%M:%S");

                std::string status = entry.saved ? "* " : "  ";
                status.append(i == last_snapshot_ ? ">" : " ");

                oss << status << std::setw(4) << std::left << i << ' ' << local_time << "  " << entry.comment << '\n';
                output(oss.str());
            }
        }

        bool clear()
        {
            entries_.clear();
            return success();
        }

        [[nodiscard]]
        const std::string& get_last_error() const noexcept
        {
            return last_error_;
        }

      private:
        struct snapshot_entry
        {
            std::vector<std::byte> data;
            std::string comment;
            std::chrono::system_clock::time_point timestamp;
            bool saved{false};
        };

        std::vector<snapshot_entry> entries_;
        std::string last_error_{};
        debugging_handler& handler_;
        std::optional<int> last_snapshot_{};

        static std::chrono::system_clock::time_point now()
        {
            return std::chrono::system_clock::now();
        }

        bool restore_snapshot(std::span<const std::byte> snapshot, std::optional<int> pos = std::nullopt) noexcept
        {
            last_snapshot_ = pos;
            return handler_.restore_snapshot(snapshot);
        }

        bool success()
        {
            last_error_.clear();
            return true;
        }

        bool failure(const std::string& message)
        {
            last_error_ = message;
            return false;
        }

        int resolve_index(int index) const
        {
            if (entries_.empty())
            {
                throw std::runtime_error("Snapshot stack is empty");
            }

            const auto pos = index >= 0 ? index : static_cast<int>(entries_.size() + index);

            if (pos < 0 || static_cast<decltype(entries_)::size_type>(pos) >= entries_.size())
            {
                throw std::out_of_range("Snapshot index out of range");
            }

            return pos;
        }

        std::filesystem::path generate_filename(std::chrono::system_clock::time_point timestamp)
        {
            std::ostringstream oss;
            const auto name = std::filesystem::path(handler_.get_executable_path()).stem().string();
            const auto time = format_local_time(timestamp, "%Y%m%dT%H%M%S");

            oss << name << "-" << time << ".snap";

            return oss.str();
        }

        static std::vector<std::byte> read_file(const std::filesystem::path& filename)
        {
            std::ifstream file(filename, std::ios::binary | std::ios::ate);

            if (!file)
            {
                throw std::runtime_error("Cannot open file: " + filename.string());
            }

            const auto file_size = file.tellg();
            if (file_size < 0)
            {
                throw std::runtime_error("Cannot determine file size");
            }

            std::vector<std::byte> data(static_cast<std::size_t>(file_size));

            file.seekg(0);

            if (!data.empty())
            {
                file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
                if (!file)
                {
                    throw std::runtime_error("Failed to read file: " + filename.string());
                }
            }

            return data;
        }
    };

    shared_commands::shared_commands(debugging_handler& handler, command_parser& parser)
        : parser_(parser),
          stack_(std::make_unique<snapshot_stack>(handler))
    {
        reset_to_defaults();
        parser_.on_state_cleanup.add([this]() { //
            reset_to_defaults();
        });
    }

    shared_commands::~shared_commands() = default;

    void shared_commands::reset_to_defaults()
    {
        index_ = std::nullopt;
        restore_ = false;
        comment_.clear();
        file_name_.clear();
    }

    void shared_commands::add_shared_commands()
    {
        constexpr auto* snapshot_description = "Create and manage snapshots"
                                               "\n"
                                               "Save and restore the program state using a stack of snapshots";
        auto* snapshot = parser_.get_parser().add_subcommand("snapshot", snapshot_description);
        snapshot->alias("snap");
        snapshot->alias("sn");
        snapshot->require_subcommand(1);
        snapshot->allow_extras(false);

        constexpr auto* restore_footer_notice =
            "After restoring a snapshot, execute a single instruction if your debugger does not refresh the state automatically";
        constexpr auto* index_description =
            "Snapshot index: use non-negative numbers to refer to a snapshot, counting from the bottom (starting at 0), or "
            "negative numbers to refer to it from the top (starting at -1)";

        {
            // push [-c comment]
            constexpr auto* description = "Create and push a snapshot"
                                          "\n"
                                          "Create a snapshot of the program state and place it at the top of the snapshot stack";
            auto* cmd = snapshot->add_subcommand("push", description);
            cmd->alias("ps");
            cmd->add_option("-c,--comment", comment_, "Snapshot comment");
            cmd->callback([this]() {
                if (!stack_->push(comment_))
                {
                    parser_.append_output("Failed to push snapshot: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    parser_.append_output("Snapshot created and placed at the top of the stack");
                }
            });
        }

        {
            // pop [-i num]
            constexpr auto* description = "Pop and restore a snapshot"
                                          "\n"
                                          "Restore the program state from the snapshot at the top of the snapshot stack (or "
                                          "from a specified index), and then remove that snapshot";
            auto* cmd = snapshot->add_subcommand("pop", description);
            cmd->footer(restore_footer_notice);
            cmd->alias("pp");
            cmd->add_option("-i,--index", index_, index_description);
            cmd->callback([this]() {
                if (!stack_->pop(index_.value_or(-1)))
                {
                    parser_.append_output("Failed to pop snapshot: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    parser_.append_output("Snapshot restored and deleted from the snapshot stack");
                }
            });
        }

        {
            // restore [-i num]
            constexpr auto* description =
                "Restore a snapshot"
                "\n"
                "Restore the program state from the snapshot at the top of the snapshot stack (or from a specified index)";
            auto* cmd = snapshot->add_subcommand("restore", description);
            cmd->footer(restore_footer_notice);
            cmd->alias("apply");
            cmd->alias("rs");
            cmd->add_option("-i,--index", index_, index_description);
            cmd->callback([this]() {
                if (!stack_->restore(index_.value_or(-1)))
                {
                    parser_.append_output("Failed to restore snapshot: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    parser_.append_output("Snapshot restored");
                }
            });
        }

        {
            // remove [-i num]
            constexpr auto* description = "Remove a snapshot"
                                          "\n"
                                          "Remove the snapshot at the top of the snapshot stack (or from a specified index)";
            auto* cmd = snapshot->add_subcommand("remove", description);
            cmd->add_option("-i,--index", index_, index_description);
            cmd->alias("delete");
            cmd->alias("drop");
            cmd->alias("del");
            cmd->alias("rm");
            cmd->callback([this]() {
                if (!stack_->remove(index_.value_or(-1)))
                {
                    parser_.append_output("Failed to remove snapshot: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    parser_.append_output("Snapshot removed");
                }
            });
        }

        {
            // save [-i num] [file_name]
            constexpr auto* description = "Save a snapshot"
                                          "\n"
                                          "Save the snapshot at the top of the snapshot stack (or from a specified index) to a file";
            auto* cmd = snapshot->add_subcommand("save", description);
            cmd->alias("sv");
            cmd->add_option("-i,--index", index_, index_description);
            cmd->add_option("name", file_name_, "File name (will be created automatically if not specified)");
            cmd->callback([this]() {
                std::filesystem::path out_name{};

                if (!stack_->save(index_.value_or(-1), file_name_, &out_name))
                {
                    parser_.append_output("Failed to save snapshot: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    parser_.append_output("Snapshot saved to file: ");

                    const auto resulting_name = out_name.u8string();
                    parser_.append_output({reinterpret_cast<const char*>(resulting_name.data()), resulting_name.size()});
                }
            });
        }

        {
            // load [-i num] [-r] [-c comment] <file_name>
            constexpr auto* description = "Load a snapshot from a file"
                                          "\n"
                                          "Load the snapshot from a file and push it on the top of the snapshot stack (or substitute at a "
                                          "specified index), optionally restore the snapshot";
            auto* cmd = snapshot->add_subcommand("load", description);
            cmd->alias("ld");
            cmd->footer(restore_footer_notice);
            cmd->add_option("-i,--index", index_, index_description);
            cmd->add_flag("-r,--restore", restore_, "Restore loaded snapshot");
            cmd->add_option("-c,--comment", comment_, "Snapshot comment");
            cmd->add_option("name", file_name_, "File name")->required();
            cmd->callback([this]() {
                if (!stack_->load(file_name_, restore_, index_, comment_))
                {
                    parser_.append_output("Failed to load snapshot: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    if (restore_)
                    {
                        parser_.append_output("Snapshot loaded from file and restored");
                    }
                    else
                    {
                        parser_.append_output("Snapshot loaded from file");
                    }
                }
            });
        }

        {
            // comment [-i num] <new comment>
            constexpr auto* description =
                "Change a snapshot comment"
                "\n"
                "Change the comment for the snapshot located at the top of the snapshot stack (or from a specified index)";
            auto* cmd = snapshot->add_subcommand("comment", description);
            cmd->add_option("-i,--index", index_, index_description);
            cmd->alias("com");
            cmd->alias("cmt");
            cmd->alias("cm");
            cmd->add_option("comment", comment_, "New comment")->required();
            cmd->callback([this]() {
                if (!stack_->edit_comment(comment_, index_.value_or(-1)))
                {
                    parser_.append_output("Failed to change snapshot comment: ");
                    parser_.append_output(stack_->get_last_error());
                }
                else
                {
                    parser_.append_output("Snapshot comment changed");
                }
            });
        }

        {
            // list
            constexpr auto* description = "List snapshots"
                                          "\n"
                                          "Output the contents of the snapshot stack";
            auto* cmd = snapshot->add_subcommand("list", description);
            cmd->alias("ls");
            cmd->footer("The following colums are printed: \"S\", \"Idx\", \"Date & Time\", and \"Comment\"\nThe \"S\" column shows an "
                        "asterisk if the snapshot has been saved to or loaded from a file.\nA \">\" symbol may appear before the index, "
                        "indicating that the corresponding snapshot has just been restored or pushed onto the stack");
            cmd->callback([this]() {
                stack_->list([this](std::string_view text) { //
                    parser_.append_output(text);
                });
            });
        }

        {
            // clear
            constexpr auto* description = "Clear snapshots"
                                          "\n"
                                          "Clear the snapshot stack";
            auto* cmd = snapshot->add_subcommand("clear", description);
            cmd->alias("cl");
            cmd->callback([this]() {
                stack_->clear();
                parser_.append_output("Snapshot stack cleared");
            });
        }
    }
}
