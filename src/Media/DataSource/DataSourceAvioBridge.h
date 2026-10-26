#pragma once

#include "Ffmpeg/FfmpegWrapper.h"
#include "Media/DataSource/IDataSource.h"
#include "Media/DataSource/PlaybackIoInterrupt.h"

#include <cstdint>
#include <memory>
#include <string>
#include <system_error>

// Owns one custom AVIOContext and the source behind its C callbacks.
class DataSourceAvioBridge final {
public:
    static constexpr int kBufferBytes = 32 * 1024;

    DataSourceAvioBridge(std::shared_ptr<IDataSource> source,
                         std::shared_ptr<PlaybackIoInterrupt> interrupt);
    ~DataSourceAvioBridge();

    DataSourceAvioBridge(const DataSourceAvioBridge&) = delete;
    DataSourceAvioBridge& operator=(const DataSourceAvioBridge&) = delete;

    bool open(const std::string& locator);
    AVIOContext* context() const noexcept;
    std::error_code last_source_error() const noexcept;
    std::string diagnostic() const;
    static int interrupt_callback(void* opaque) noexcept;

private:
    static int read_callback(void* opaque, std::uint8_t* buffer, int size) noexcept;
    static std::int64_t seek_callback(void* opaque, std::int64_t offset,
                                      int whence) noexcept;
    int read(std::uint8_t* buffer, int size);
    std::int64_t seek(std::int64_t offset, int whence);

    std::shared_ptr<IDataSource> source_;
    std::shared_ptr<PlaybackIoInterrupt> interrupt_;
    AVIOContext* context_ = nullptr;
    std::uint64_t position_ = 0;
    std::uint64_t size_ = 0;
    bool size_known_ = false;
    std::error_code last_source_error_;
};
