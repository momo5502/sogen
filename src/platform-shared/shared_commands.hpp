#pragma once
#include <gdb_stub.hpp>
#include <span>

namespace sogen
{
    class snapshot_stack;

    struct command_interface
    {
        virtual std::vector<std::byte> create_snapshot() const = 0;
        virtual void restore_snapshot(std::span<const std::byte> snapshot) = 0;
    };

    class shared_commands
    {
      public:
        explicit shared_commands(gdb_stub::debugging_handler& handler, command_interface& commands, gdb_stub::command_parser& parser);

        shared_commands(shared_commands&&) = delete;
        shared_commands(const shared_commands&) = delete;
        shared_commands& operator=(shared_commands&&) = delete;
        shared_commands& operator=(const shared_commands&) = delete;

        ~shared_commands();

      private:
        void add_shared_commands();
        void reset_to_defaults();

        gdb_stub::command_parser& parser_;
        utils::callback_id_type on_state_cleanup_key_{};

        std::unique_ptr<snapshot_stack> stack_;

        std::optional<int> index_;
        bool restore_;
        std::string comment_;
        std::filesystem::path file_name_;
    };
}
