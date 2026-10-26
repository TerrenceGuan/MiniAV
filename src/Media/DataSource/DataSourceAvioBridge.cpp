#include "Media/DataSource/DataSourceAvioBridge.h"
#include "Media/DataSource/HttpDataSource.h"

#include <libavutil/error.h>
#include <libavutil/mem.h>

#include <cerrno>
#include <cstdio>
#include <limits>
#include <utility>

namespace {
bool target_from(std::uint64_t base, std::int64_t delta, std::uint64_t& result) {
    if (delta < 0) {
        const auto magnitude = static_cast<std::uint64_t>(-(delta + 1)) + 1;
        if (magnitude > base)
            return false;
        result = base - magnitude;
        return true;
    }
    const auto positive = static_cast<std::uint64_t>(delta);
    if (positive > std::numeric_limits<std::uint64_t>::max() - base)
        return false;
    result = base + positive;
    return true;
}

int av_error(const std::error_code& error) {
    if (error == std::errc::timed_out)
        return AVERROR(ETIMEDOUT);
    if (error == std::errc::no_such_file_or_directory)
        return AVERROR(ENOENT);
    if (error == std::errc::result_out_of_range)
        return AVERROR(ERANGE);
    if (error == std::errc::invalid_argument)
        return AVERROR(EINVAL);
    return AVERROR(EIO);
}
} // namespace

DataSourceAvioBridge::DataSourceAvioBridge(
    std::shared_ptr<IDataSource> source,
    std::shared_ptr<PlaybackIoInterrupt> interrupt)
    : source_(std::move(source)), interrupt_(std::move(interrupt)) {
    if (interrupt_)
        interrupt_->bind_source(source_);
}

DataSourceAvioBridge::~DataSourceAvioBridge() {
    if (context_) {
        av_freep(&context_->buffer);
        avio_context_free(&context_);
    }
    if (source_)
        source_->cancel();
    if (interrupt_)
        interrupt_->unbind_source(source_);
}

bool DataSourceAvioBridge::open(const std::string& locator) {
    if (!source_ || !interrupt_ || interrupt_->interrupted())
        return false;
    const auto opened = source_->open(locator);
    if (opened.status != DataSourceOperationStatus::Success ||
        interrupt_->interrupted()) {
        last_source_error_ = opened.error;
        return false;
    }
    const auto total = source_->size();
    if (total.status == DataSourceSizeStatus::Cancelled || interrupt_->interrupted())
        return false;
    if (total.status == DataSourceSizeStatus::Error) {
        last_source_error_ = total.error;
        return false;
    }
    if (total.status == DataSourceSizeStatus::Known) {
        if (total.bytes > static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())) {
            last_source_error_ = std::make_error_code(std::errc::result_out_of_range);
            return false;
        }
        size_ = total.bytes;
        size_known_ = true;
    }
    auto* buffer = static_cast<unsigned char*>(av_malloc(kBufferBytes));
    if (!buffer) {
        last_source_error_ = std::make_error_code(std::errc::not_enough_memory);
        return false;
    }
    context_ = avio_alloc_context(buffer, kBufferBytes, 0, this,
                                  &DataSourceAvioBridge::read_callback, nullptr,
                                  &DataSourceAvioBridge::seek_callback);
    if (!context_) {
        av_free(buffer);
        last_source_error_ = std::make_error_code(std::errc::not_enough_memory);
        return false;
    }
    context_->seekable = size_known_ ? AVIO_SEEKABLE_NORMAL : 0;
    return true;
}

AVIOContext* DataSourceAvioBridge::context() const noexcept { return context_; }
std::error_code DataSourceAvioBridge::last_source_error() const noexcept {
    return last_source_error_;
}

std::string DataSourceAvioBridge::diagnostic() const {
    std::string result = last_source_error_ ? last_source_error_.message() : "I/O error";
    const auto http = std::dynamic_pointer_cast<HttpDataSource>(source_);
    if (http) {
        const auto failure = http->last_failure();
        if (failure.terminal_reason != HttpTerminalReason::None) {
            result += "; HTTP " + std::to_string(failure.http_status) +
                      ", " + http_range_error_name(failure.error) +
                      ", range=" + std::to_string(failure.first) + "-" +
                      std::to_string(failure.last) +
                      ", attempts=" + std::to_string(failure.attempts);
        }
    }
    return result;
}

int DataSourceAvioBridge::interrupt_callback(void* opaque) noexcept {
    const auto* interrupt = static_cast<const PlaybackIoInterrupt*>(opaque);
    return interrupt && interrupt->interrupted() ? 1 : 0;
}

int DataSourceAvioBridge::read_callback(void* opaque, std::uint8_t* buffer,
                                        int size) noexcept {
    try {
        return static_cast<DataSourceAvioBridge*>(opaque)->read(buffer, size);
    } catch (...) {
        return AVERROR(EIO);
    }
}

std::int64_t DataSourceAvioBridge::seek_callback(void* opaque,
                                                 std::int64_t offset,
                                                 int whence) noexcept {
    try {
        return static_cast<DataSourceAvioBridge*>(opaque)->seek(offset, whence);
    } catch (...) {
        return AVERROR(EIO);
    }
}

int DataSourceAvioBridge::read(std::uint8_t* buffer, int size) {
    if (interrupt_->interrupted())
        return AVERROR_EXIT;
    if (!buffer || size <= 0)
        return AVERROR(EINVAL);
    const auto result = source_->read(buffer, static_cast<std::size_t>(size));
    if (interrupt_->interrupted() || result.status == DataSourceReadStatus::Cancelled)
        return AVERROR_EXIT;
    if (result.status == DataSourceReadStatus::Eof)
        return AVERROR_EOF;
    if (result.status == DataSourceReadStatus::Error) {
        last_source_error_ = result.error;
        return av_error(result.error);
    }
    if (result.status != DataSourceReadStatus::Data || result.bytes_read == 0 ||
        result.bytes_read > static_cast<std::size_t>(size))
        return AVERROR(EIO);
    position_ += result.bytes_read;
    return static_cast<int>(result.bytes_read);
}

std::int64_t DataSourceAvioBridge::seek(std::int64_t offset, int whence) {
    if (interrupt_->interrupted())
        return AVERROR_EXIT;
    const int mode = whence & ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE)
        return size_known_ ? static_cast<std::int64_t>(size_) : AVERROR(ENOSYS);
    SeekOrigin origin;
    std::uint64_t base = 0;
    switch (mode) {
    case SEEK_SET:
        origin = SeekOrigin::Begin;
        break;
    case SEEK_CUR:
        origin = SeekOrigin::Current;
        base = position_;
        break;
    case SEEK_END:
        if (!size_known_)
            return AVERROR(ENOSYS);
        origin = SeekOrigin::End;
        base = size_;
        break;
    default:
        return AVERROR(EINVAL);
    }
    std::uint64_t target = 0;
    if (!target_from(base, offset, target) ||
        target > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) ||
        (size_known_ && target > size_))
        return AVERROR(ERANGE);
    const auto result = source_->seek(offset, origin);
    if (interrupt_->interrupted() || result.status == DataSourceOperationStatus::Cancelled)
        return AVERROR_EXIT;
    if (result.status == DataSourceOperationStatus::Error) {
        last_source_error_ = result.error;
        return av_error(result.error);
    }
    position_ = target;
    return static_cast<std::int64_t>(target);
}
