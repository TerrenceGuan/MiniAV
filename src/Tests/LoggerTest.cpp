#include "Common/Logger.h"

#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

bool test_level_filter() {
    Logger& logger = Logger::instance();
    const LogLevel original_level = logger.level();

    std::ostringstream captured;
    std::streambuf* const original_buffer = std::cout.rdbuf(captured.rdbuf());

    logger.set_level(LogLevel::WARN);
    logger.log(LogLevel::INFO, "filtered-info");
    logger.log(LogLevel::ERROR, "visible-error");

    std::cout.rdbuf(original_buffer);
    logger.set_level(original_level);

    const std::string output = captured.str();

    return output.find("filtered-info") == std::string::npos && output == "[ERROR] visible-error\n";
}

bool test_concurrent_records_are_not_interleaved() {
    constexpr int kThreadCount = 8;
    constexpr int kRecordsPerThread = 100;

    Logger& logger = Logger::instance();
    const LogLevel original_level = logger.level();

    std::ostringstream captured;
    std::streambuf* const original_buffer = std::cout.rdbuf(captured.rdbuf());

    logger.set_level(LogLevel::INFO);

    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);

    for (int thread_index = 0; thread_index < kThreadCount; ++thread_index) {
        workers.emplace_back([thread_index, &logger]() {
            for (int record_index = 0; record_index < kRecordsPerThread; ++record_index) {
                logger.log(LogLevel::INFO, "thread=" + std::to_string(thread_index) +
                                               ",record=" + std::to_string(record_index));
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }

    std::cout.rdbuf(original_buffer);
    logger.set_level(original_level);

    std::istringstream lines(captured.str());
    std::string line;
    int line_count = 0;

    while (std::getline(lines, line)) {
        if (line.rfind("[INFO] thread=", 0) != 0 || line.find(",record=") == std::string::npos) {
            return false;
        }

        ++line_count;
    }

    return line_count == kThreadCount * kRecordsPerThread;
}

} // namespace

int main() {
    if (!test_level_filter()) {
        std::cerr << "logger level filter failed\n";
        return 1;
    }

    if (!test_concurrent_records_are_not_interleaved()) {
        std::cerr << "logger concurrent record test failed\n";
        return 1;
    }

    std::cout << "logger checks passed\n";
    return 0;
}
