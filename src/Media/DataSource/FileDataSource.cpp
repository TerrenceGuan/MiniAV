#include "Media/DataSource/FileDataSource.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <system_error>

namespace
{

constexpr std::size_t read_chunk_bytes = 64U * 1024U;

DataSourceOperationResult operation_error(std::errc value)
{
    return {
        DataSourceOperationStatus::Error,
        std::make_error_code(value)};
}

DataSourceOperationResult operation_cancelled()
{
    return {DataSourceOperationStatus::Cancelled, {}};
}

DataSourceReadResult read_cancelled()
{
    return {DataSourceReadStatus::Cancelled, 0, {}};
}

DataSourceReadResult read_error(std::errc value)
{
    return {
        DataSourceReadStatus::Error,
        0,
        std::make_error_code(value)};
}

bool calculate_target(
    std::uint64_t base,
    std::int64_t offset,
    std::uint64_t& target)
{
    if(offset < 0)
    {
        const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1;
        if(magnitude > base)
        {
            return false;
        }
        target = base - magnitude;
        return true;
    }

    const auto positive_offset = static_cast<std::uint64_t>(offset);
    if(positive_offset > std::numeric_limits<std::uint64_t>::max() - base)
    {
        return false;
    }

    target = base + positive_offset;
    return true;
}

} // namespace

FileDataSource::~FileDataSource()
{
    cancel();
}

DataSourceOperationResult FileDataSource::open(const std::string& locator)
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(cancelled_.load(std::memory_order_acquire))
    {
        return operation_cancelled();
    }

    if(opened_)
    {
        return operation_error(std::errc::operation_not_permitted);
    }

    if(locator.empty())
    {
        return operation_error(std::errc::invalid_argument);
    }

    try
    {
        const std::filesystem::path path = std::filesystem::u8path(locator);
        file_.open(path, std::ios::binary | std::ios::in);
        if(!file_.is_open())
        {
            file_.clear();
            return operation_error(std::errc::io_error);
        }

        file_.seekg(0, std::ios::end);
        const std::streampos end_position = file_.tellg();
        if(end_position == std::streampos(-1))
        {
            close_locked();
            return operation_error(std::errc::io_error);
        }

        const std::streamoff end_offset =
            static_cast<std::streamoff>(end_position);
        if(end_offset < 0)
        {
            close_locked();
            return operation_error(std::errc::result_out_of_range);
        }

        file_.seekg(0, std::ios::beg);
        if(!file_)
        {
            close_locked();
            return operation_error(std::errc::io_error);
        }

        if(cancelled_.load(std::memory_order_acquire))
        {
            close_locked();
            return operation_cancelled();
        }

        size_bytes_ = static_cast<std::uint64_t>(end_offset);
        position_bytes_ = 0;
        opened_ = true;
        return {DataSourceOperationStatus::Success, {}};
    }
    catch(const std::filesystem::filesystem_error& exception)
    {
        return {
            DataSourceOperationStatus::Error,
            exception.code()};
    }
    catch(...)
    {
        return operation_error(std::errc::io_error);
    }
}

DataSourceReadResult FileDataSource::read(
    std::uint8_t* destination,
    std::size_t capacity)
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(cancelled_.load(std::memory_order_acquire))
    {
        return read_cancelled();
    }

    if(!opened_)
    {
        return read_error(std::errc::bad_file_descriptor);
    }
    //零长度读
    if(capacity == 0)
    {
        return {DataSourceReadStatus::Data, 0, {}};
    }

    if(destination == nullptr)
    {
        return read_error(std::errc::invalid_argument);
    }

    if(file_.bad())
    {
        return read_error(std::errc::io_error);
    }

    if(position_bytes_ >= size_bytes_)
    {
        return {DataSourceReadStatus::Eof, 0, {}};
    }

    const auto max_stream_size = static_cast<std::uint64_t>(
        std::numeric_limits<std::streamsize>::max());
    const std::uint64_t remaining = size_bytes_ - position_bytes_;  //剩余字节量
    const std::uint64_t requested = std::min<std::uint64_t>(        //真正读取的字节两
        std::min<std::uint64_t>(capacity, max_stream_size),
        remaining);

    file_.clear();
    file_.seekg(
        static_cast<std::streamoff>(position_bytes_),
        std::ios::beg);
    if(!file_)
    {
        file_.clear();
        return read_error(std::errc::io_error);
    }

    std::size_t total_read = 0;
    while(total_read < requested)
    {
        if(cancelled_.load(std::memory_order_acquire))
        {
            return read_cancelled();
        }

        const std::size_t chunk = std::min<std::size_t>(
            read_chunk_bytes,
            static_cast<std::size_t>(requested) - total_read);

        file_.read(
            reinterpret_cast<char*>(destination + total_read),
            static_cast<std::streamsize>(chunk));
        const std::streamsize count = file_.gcount();

        if(count > 0)
        {
            const auto bytes_read = static_cast<std::size_t>(count);
            total_read += bytes_read;
            position_bytes_ += static_cast<std::uint64_t>(bytes_read);
        }

        if(cancelled_.load(std::memory_order_acquire))
        {
            return read_cancelled();
        }

        if(count < static_cast<std::streamsize>(chunk) ||
           file_.eof() || file_.bad())
        {
            break;
        }
    }

    if(total_read > 0)
    {
        return {DataSourceReadStatus::Data, total_read, {}};
    }

    if(file_.eof())
    {
        return {DataSourceReadStatus::Eof, 0, {}};
    }

    return read_error(std::errc::io_error);
}

DataSourceOperationResult FileDataSource::seek(
    std::int64_t offset,
    SeekOrigin origin)
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(cancelled_.load(std::memory_order_acquire))
    {
        return operation_cancelled();
    }

    if(!opened_)
    {
        return operation_error(std::errc::bad_file_descriptor);
    }

    std::uint64_t base = 0;
    switch(origin)
    {
        case SeekOrigin::Begin:
            base = 0;
            break;
        case SeekOrigin::Current:
            base = position_bytes_;
            break;
        case SeekOrigin::End:
            base = size_bytes_;
            break;
        default:
            return operation_error(std::errc::invalid_argument);
    }

    std::uint64_t target = 0;
    if(!calculate_target(base, offset, target) || target > size_bytes_)
    {
        return operation_error(std::errc::result_out_of_range);
    }

    if(target > static_cast<std::uint64_t>(
            std::numeric_limits<std::streamoff>::max()))
    {
        return operation_error(std::errc::result_out_of_range);
    }

    file_.clear();
    file_.seekg(static_cast<std::streamoff>(target), std::ios::beg);
    if(!file_)
    {
        file_.clear();
        return operation_error(std::errc::io_error);
    }

    position_bytes_ = target;
    return {DataSourceOperationStatus::Success, {}};
}

DataSourceSizeResult FileDataSource::size()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if(cancelled_.load(std::memory_order_acquire))
    {
        return {DataSourceSizeStatus::Cancelled, 0, {}};
    }

    if(!opened_)
    {
        return {
            DataSourceSizeStatus::Error,
            0,
            std::make_error_code(std::errc::bad_file_descriptor)};
    }

    return {DataSourceSizeStatus::Known, size_bytes_, {}};
}

void FileDataSource::cancel() noexcept
{
    // A standard C++ file stream has no portable hard-cancel operation. The
    // flag interrupts multi-chunk reads at their next 64 KiB boundary; taking
    // the mutex then waits for any single synchronous file operation to end
    // before the stream is closed safely.
    cancelled_.store(true, std::memory_order_release);

    std::lock_guard<std::mutex> lock(mutex_);
    close_locked();
}

void FileDataSource::close_locked() noexcept
{
    if(file_.is_open())
    {
        file_.close();
    }

    file_.clear();
    opened_ = false;
}
