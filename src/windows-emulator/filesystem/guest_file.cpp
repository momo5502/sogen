#include "guest_file.hpp"

#include "../emulator_utils.hpp"
#include "../file_system.hpp"

#include <utils/string.hpp>

namespace sogen
{

    namespace
    {
        std::u16string get_reopen_mode(const std::u16string& mode)
        {
            if (mode.starts_with(u'w'))
            {
                return u"r+b";
            }

            return mode;
        }

        void validate_writable_after_restore(const file_system& file_sys, const windows_path& path, const std::string_view saved_state)
        {
            if (!file_sys.is_writable(path))
            {
                throw std::runtime_error(path.string() + " was saved " + std::string(saved_state) + ", but its mount is not writable now");
            }
        }

        void set_file_times(struct compat_stat& destination, const struct compat_stat& source)
        {
            destination.st_atimespec = source.st_atimespec;
            destination.st_mtimespec = source.st_mtimespec;
            destination.st_ctimespec = source.st_ctimespec;
        }
    }

    guest_file::guest_file(file_system& file_sys, const windows_path& path, std::u16string mode, std::unique_ptr<i_file> io)
        : file_sys_(&file_sys),
          path_(path.lexically_normal()),
          mode_(std::move(mode)),
          io_(std::move(io)),
          identity_(this->io_ ? file_sys.get_file_identity(this->path_, *this->io_) : std::nullopt),
          state_(file_sys.open_file_state(path_))
    {
        if (!this->io_)
        {
            this->opened_stat_ = file_sys.stat(this->path_);
        }
    }

    guest_file::~guest_file()
    {
        this->release();
    }

    guest_file::guest_file(guest_file&& obj) noexcept
    {
        this->operator=(std::move(obj));
    }

    guest_file& guest_file::operator=(guest_file&& obj) noexcept
    {
        if (this != &obj)
        {
            this->release();
            this->file_sys_ = std::exchange(obj.file_sys_, nullptr);
            this->path_ = std::move(obj.path_);
            this->mode_ = std::move(obj.mode_);
            this->io_ = std::move(obj.io_);
            this->identity_ = std::exchange(obj.identity_, std::nullopt);
            this->rename_target_ = std::exchange(obj.rename_target_, std::nullopt);
            this->delete_on_close_ = std::exchange(obj.delete_on_close_, false);
            this->state_ = std::move(obj.state_);
            this->opened_stat_ = std::exchange(obj.opened_stat_, std::nullopt);
            this->posix_owner_ = std::exchange(obj.posix_owner_, 0);
        }

        return *this;
    }

    size_t guest_file::read(const std::span<std::byte> buffer) const
    {
        return this->io_->read(buffer);
    }

    size_t guest_file::write(const std::span<const std::byte> buffer) const
    {
        return this->io_->write(buffer);
    }

    bool guest_file::flush() const
    {
        return this->io_->flush();
    }

    bool guest_file::seek_to(const int64_t position, const int origin) const
    {
        return this->io_->seek(position, origin);
    }

    int64_t guest_file::tell() const
    {
        return this->io_->tell();
    }

    int64_t guest_file::size() const
    {
        return this->io_->size();
    }

    bool guest_file::resize(const uint64_t size) const
    {
        return this->io_->resize(size);
    }

    std::optional<struct compat_stat> guest_file::stat() const
    {
        if (!this->io_)
        {
            return this->opened_stat_;
        }

        return this->io_->stat();
    }

    std::optional<file_identity> guest_file::get_identity() const
    {
        return this->identity_;
    }

    void guest_file::defer_rename(const windows_path& new_path)
    {
        this->rename_target_ = new_path.lexically_normal();
    }

    void guest_file::set_delete_on_close(const bool delete_on_close)
    {
        this->delete_on_close_ = delete_on_close;
    }

    void guest_file::mark_delete_pending(const bool posix_semantics)
    {
        if (this->state_)
        {
            this->posix_owner_ = this->state_->mark_delete_pending(posix_semantics);
        }
    }

    void guest_file::cancel_delete()
    {
        if (this->state_)
        {
            this->state_->cancel_delete();
        }
    }

    bool guest_file::is_delete_pending() const
    {
        return this->state_ && this->state_->delete_pending;
    }

    bool guest_file::owns_posix_unlink() const
    {
        return this->state_ && this->posix_owner_ != 0 && this->state_->posix_owner == this->posix_owner_;
    }

    void guest_file::serialize(utils::buffer_serializer& buffer) const
    {
        buffer.write(this->path_);
        buffer.write(this->mode_);
        buffer.write_optional(this->rename_target_);
        buffer.write(this->delete_on_close_);
        buffer.write(this->is_delete_pending());
        buffer.write(this->owns_posix_unlink());

        const auto has_io = this->io_ != nullptr;
        buffer.write(has_io);

        if (has_io)
        {
            buffer.write(this->io_->tell());
        }
        else
        {
            // The host changes a directory's times on its own, also when something only reads it.
            auto saved_stat = this->opened_stat_;
            if (saved_stat)
            {
                set_file_times(*saved_stat, {});
            }

            buffer.write_optional(saved_stat);
        }
    }

    void guest_file::deserialize(utils::buffer_deserializer& buffer)
    {
        this->io_.reset();
        this->identity_.reset();
        this->rename_target_.reset();
        this->delete_on_close_ = false;
        this->state_.reset();
        this->opened_stat_.reset();
        this->posix_owner_ = 0;

        this->file_sys_ = &buffer.read<file_system_wrapper>().get();

        buffer.read(this->path_);
        buffer.read(this->mode_);
        buffer.read_optional(this->rename_target_);
        buffer.read(this->delete_on_close_);

        if (this->delete_on_close_)
        {
            validate_writable_after_restore(*this->file_sys_, this->path_, "with delete-on-close set");
        }

        const auto delete_pending = buffer.read<bool>();
        const auto owns_posix_unlink = buffer.read<bool>();

        this->state_ = this->file_sys_->open_file_state(this->path_);

        if (delete_pending)
        {
            validate_writable_after_restore(*this->file_sys_, this->path_, "with a pending delete");

            if (owns_posix_unlink || !this->state_->delete_pending)
            {
                this->mark_delete_pending(owns_posix_unlink);
            }
        }

        if (this->rename_target_)
        {
            validate_writable_after_restore(*this->file_sys_, this->path_, "with a pending rename");
            validate_writable_after_restore(*this->file_sys_, *this->rename_target_, "as a pending rename target");
        }

        if (!buffer.read<bool>())
        {
            buffer.read_optional(this->opened_stat_);

            const auto current_stat = this->file_sys_->stat(this->path_);
            if (this->opened_stat_ && current_stat)
            {
                set_file_times(*this->opened_stat_, *current_stat);
            }

            return;
        }

        const auto position = buffer.read<int64_t>();

        if (is_write_open_mode(this->mode_))
        {
            validate_writable_after_restore(*this->file_sys_, this->path_, "with a writable handle");
        }

        auto result = this->file_sys_->open(this->path_, get_reopen_mode(this->mode_));
        if (!result.file)
        {
            throw std::runtime_error("Failed to reopen file " + this->path_.string() + ": status 0x" +
                                     utils::string::to_hex_number(static_cast<uint32_t>(result.status)));
        }

        if (!result.file->seek(position, SEEK_SET))
        {
            throw std::runtime_error("Failed to seek to serialized file position");
        }

        this->io_ = std::move(result.file);
        this->identity_ = this->file_sys_->get_file_identity(this->path_, *this->io_);
    }

    void guest_file::release()
    {
        this->io_.reset();

        if (this->file_sys_)
        {
            const auto unlink = this->file_sys_->close_file_state(this->path_, this->state_, this->posix_owner_);
            this->state_.reset();

            if (this->delete_on_close_ || unlink)
            {
                (void)this->file_sys_->remove(this->path_);
            }
            else if (this->rename_target_)
            {
                (void)this->file_sys_->rename(this->path_, *this->rename_target_);
            }
        }

        this->rename_target_.reset();
        this->delete_on_close_ = false;
        this->posix_owner_ = 0;
    }

} // namespace sogen
