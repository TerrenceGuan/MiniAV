#include "Media/DataSource/FileDataSource.h"
#include "Tests/Support/TestRunner.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

namespace
{

class TemporaryFile
{
public:
    explicit TemporaryFile(const std::string& contents)
    {
        const auto nonce = std::chrono::steady_clock::now()
                               .time_since_epoch()
                               .count();
        path_ = std::filesystem::temp_directory_path() /
                ("miniav-data-source-" + std::to_string(nonce) + ".bin");

        std::ofstream output(path_, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    }

    ~TemporaryFile()
    {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    std::string locator() const
    {
        return path_.u8string();
    }

    bool remove_now()
    {
        std::error_code error;
        const bool removed = std::filesystem::remove(path_, error);
        return removed && !error;
    }

private:
    std::filesystem::path path_;
};

bool test_open_read_short_read_and_eof()
{
    TemporaryFile file("abcdefgh");
    FileDataSource source;

    const auto opened = source.open(file.locator());
    if(opened.status != DataSourceOperationStatus::Success)
    {
        std::cerr << "open failed: " << opened.error.message() << '\n';
        return false;
    }

    const auto size = source.size();
    if(size.status != DataSourceSizeStatus::Known || size.bytes != 8)
    {
        std::cerr << "size did not report the file's eight bytes\n";
        return false;
    }

    std::vector<std::uint8_t> buffer(16, 0);
    auto read = source.read(buffer.data(), 3);
    if(read.status != DataSourceReadStatus::Data || read.bytes_read != 3 ||
       std::string(buffer.begin(), buffer.begin() + 3) != "abc")
    {
        std::cerr << "first read did not return abc\n";
        return false;
    }

    read = source.read(buffer.data(), buffer.size());
    if(read.status != DataSourceReadStatus::Data || read.bytes_read != 5 ||
       std::string(buffer.begin(), buffer.begin() + 5) != "defgh")
    {
        std::cerr << "short read did not return the remaining five bytes\n";
        return false;
    }

    read = source.read(buffer.data(), buffer.size());
    return read.status == DataSourceReadStatus::Eof && read.bytes_read == 0;
}

bool test_seek_origins_and_failed_seek_preserves_position()
{
    TemporaryFile file("abcdefgh");
    FileDataSource source;
    if(source.open(file.locator()).status != DataSourceOperationStatus::Success)
    {
        return false;
    }

    if(source.seek(4, SeekOrigin::Begin).status !=
       DataSourceOperationStatus::Success)
    {
        std::cerr << "seek from beginning failed\n";
        return false;
    }

    std::uint8_t buffer[4] = {};
    auto read = source.read(buffer, 3);
    if(read.status != DataSourceReadStatus::Data || read.bytes_read != 3 ||
       std::string(buffer, buffer + 3) != "efg")
    {
        std::cerr << "seek from beginning landed at the wrong byte\n";
        return false;
    }

    if(source.seek(-2, SeekOrigin::Current).status !=
       DataSourceOperationStatus::Success)
    {
        std::cerr << "negative offset from current position was rejected\n";
        return false;
    }

    read = source.read(buffer, 1);
    if(read.status != DataSourceReadStatus::Data || read.bytes_read != 1 ||
       buffer[0] != static_cast<std::uint8_t>('f'))
    {
        std::cerr << "seek from current position landed at the wrong byte\n";
        return false;
    }

    if(source.seek(-2, SeekOrigin::End).status !=
       DataSourceOperationStatus::Success)
    {
        std::cerr << "negative offset from end was rejected\n";
        return false;
    }

    const auto failed_seek = source.seek(-1, SeekOrigin::Begin);
    if(failed_seek.status != DataSourceOperationStatus::Error)
    {
        std::cerr << "negative final seek position was accepted\n";
        return false;
    }

    if(source.seek(9, SeekOrigin::Begin).status !=
       DataSourceOperationStatus::Error)
    {
        std::cerr << "positive seek beyond the file was accepted\n";
        return false;
    }

    read = source.read(buffer, sizeof(buffer));
    return read.status == DataSourceReadStatus::Data &&
           read.bytes_read == 2 && std::string(buffer, buffer + 2) == "gh";
}

bool test_empty_file_and_zero_length_read()
{
    TemporaryFile file("");
    FileDataSource source;
    if(source.open(file.locator()).status != DataSourceOperationStatus::Success)
    {
        return false;
    }

    const auto size = source.size();
    if(size.status != DataSourceSizeStatus::Known || size.bytes != 0)
    {
        std::cerr << "empty file size was not Known(0)\n";
        return false;
    }

    auto read = source.read(nullptr, 0);
    if(read.status != DataSourceReadStatus::Data || read.bytes_read != 0)
    {
        std::cerr << "zero-length read was not a no-op\n";
        return false;
    }

    std::uint8_t byte = 0;
    read = source.read(&byte, 1);
    return read.status == DataSourceReadStatus::Eof && read.bytes_read == 0;
}

bool test_open_retry_and_cancel_terminal_state()
{
    TemporaryFile file("x");
    FileDataSource source;

    if(source.open("").status != DataSourceOperationStatus::Error)
    {
        std::cerr << "empty locator was not rejected\n";
        return false;
    }

    if(source.open(file.locator()).status != DataSourceOperationStatus::Success)
    {
        std::cerr << "source could not retry open after an open failure\n";
        return false;
    }

    source.cancel();
    source.cancel();

    std::uint8_t byte = 0;
    const auto read = source.read(&byte, 1);
    const auto seek = source.seek(0, SeekOrigin::Begin);
    const auto size = source.size();
    const auto reopen = source.open(file.locator());

    return read.status == DataSourceReadStatus::Cancelled &&
           seek.status == DataSourceOperationStatus::Cancelled &&
           size.status == DataSourceSizeStatus::Cancelled &&
           reopen.status == DataSourceOperationStatus::Cancelled;
}

bool test_invalid_calls_and_repeated_open()
{
    FileDataSource unopened;
    std::uint8_t byte = 0;

    if(unopened.read(&byte, 1).status != DataSourceReadStatus::Error ||
       unopened.seek(0, SeekOrigin::Begin).status !=
           DataSourceOperationStatus::Error ||
       unopened.size().status != DataSourceSizeStatus::Error)
    {
        std::cerr << "operation before open did not fail\n";
        return false;
    }

    TemporaryFile missing("temporary");
    const std::string missing_locator = missing.locator();
    if(!missing.remove_now())
    {
        std::cerr << "could not prepare a missing-file locator\n";
        return false;
    }

    if(unopened.open(missing_locator).status !=
       DataSourceOperationStatus::Error)
    {
        std::cerr << "missing file was opened\n";
        return false;
    }

    TemporaryFile file("abc");
    if(unopened.open(file.locator()).status !=
       DataSourceOperationStatus::Success)
    {
        return false;
    }

    if(unopened.open(file.locator()).status !=
       DataSourceOperationStatus::Error)
    {
        std::cerr << "repeated open was accepted\n";
        return false;
    }

    const auto null_read = unopened.read(nullptr, 1);
    return null_read.status == DataSourceReadStatus::Error &&
           null_read.error ==
               std::make_error_code(std::errc::invalid_argument);
}

bool test_cancel_can_race_with_read()
{
    TemporaryFile file(std::string(4U * 1024U * 1024U, 'x'));

    for(int iteration = 0; iteration < 20; ++iteration)
    {
        FileDataSource source;
        if(source.open(file.locator()).status !=
           DataSourceOperationStatus::Success)
        {
            return false;
        }

        std::vector<std::uint8_t> buffer(4U * 1024U * 1024U);
        std::promise<void> ready_promise;
        std::future<void> ready = ready_promise.get_future();
        std::promise<void> start_promise;
        std::shared_future<void> start = start_promise.get_future().share();

        auto reader = std::async(
            std::launch::async,
            [&source, &buffer, &ready_promise, start]() mutable
            {
                ready_promise.set_value();
                start.wait();
                return source.read(buffer.data(), buffer.size());
            });

        ready.wait();
        start_promise.set_value();
        source.cancel();

        const DataSourceReadResult result = reader.get();
        if(result.status != DataSourceReadStatus::Data &&
           result.status != DataSourceReadStatus::Cancelled)
        {
            std::cerr << "read/cancel race returned an invalid status\n";
            return false;
        }

        if(result.status == DataSourceReadStatus::Data &&
           result.bytes_read != buffer.size())
        {
            std::cerr << "committed read returned incomplete data\n";
            return false;
        }

        if(source.read(buffer.data(), 1).status !=
           DataSourceReadStatus::Cancelled)
        {
            std::cerr << "source was not terminal after concurrent cancel\n";
            return false;
        }
    }

    return true;
}

bool test_cancel_and_destructor_release_file()
{
    TemporaryFile cancelled_file("cancelled");
    FileDataSource source;
    if(source.open(cancelled_file.locator()).status !=
       DataSourceOperationStatus::Success)
    {
        return false;
    }

    source.cancel();
    if(!cancelled_file.remove_now())
    {
        std::cerr << "cancel did not release the file resource\n";
        return false;
    }

    TemporaryFile destroyed_file("destroyed");
    {
        FileDataSource scoped_source;
        if(scoped_source.open(destroyed_file.locator()).status !=
           DataSourceOperationStatus::Success)
        {
            return false;
        }
    }

    if(!destroyed_file.remove_now())
    {
        std::cerr << "destructor did not release the file resource\n";
        return false;
    }

    FileDataSource cancelled_before_open;
    cancelled_before_open.cancel();
    return cancelled_before_open.open("unused").status ==
           DataSourceOperationStatus::Cancelled;
}

} // namespace

int main()
{
    const miniav::test::TestCase tests[] = {
        {"open, read, short read and EOF", test_open_read_short_read_and_eof},
        {"seek origins and failed seek", test_seek_origins_and_failed_seek_preserves_position},
        {"empty file and zero-length read", test_empty_file_and_zero_length_read},
        {"open retry and terminal cancel", test_open_retry_and_cancel_terminal_state},
        {"invalid calls and repeated open", test_invalid_calls_and_repeated_open},
        {"cancel can race with read", test_cancel_can_race_with_read},
        {"cancel and destructor release file", test_cancel_and_destructor_release_file}
    };

    return miniav::test::run_test_cases("DataSource", tests);
}
