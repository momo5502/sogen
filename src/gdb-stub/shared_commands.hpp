#pragma once
#include "gdb_stub.hpp"

namespace sogen::gdb_stub
{
    class snapshot_stack;

    class shared_commands
    {
      public:
        explicit shared_commands(debugging_handler& handler, command_parser& parser);

        shared_commands(shared_commands&&) = delete;
        shared_commands(const shared_commands&) = delete;
        shared_commands& operator=(shared_commands&&) = delete;
        shared_commands& operator=(const shared_commands&) = delete;

        ~shared_commands();

        void add_shared_commands();

      private:
        void reset_to_defaults();

        command_parser& parser_;

        std::unique_ptr<snapshot_stack> stack_;

        std::optional<int> index_;
        bool restore_;
        std::string comment_;
        std::filesystem::path file_name_;
    };
}
