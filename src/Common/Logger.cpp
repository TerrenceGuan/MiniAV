#include "Common/Logger.h"

#include <iostream>

Logger& Logger::instance() {
    static Logger logger;

    return logger;
}

void Logger::log(LogLevel level, const std::string& message) {
    if (level < level_.load(std::memory_order_relaxed)) {
        return;
    }

    const char* level_text = "";

    switch (level) {
    case LogLevel::DEBUG:
        level_text = "DEBUG";
        break;

    case LogLevel::INFO:
        level_text = "INFO";
        break;

    case LogLevel::WARN:
        level_text = "WARN";
        break;

    case LogLevel::ERROR:
        level_text = "ERROR";
        break;
    }

    // A complete log record is written while holding one lock. Without this
    // boundary, worker threads can interleave the prefix, payload, and newline.
    std::lock_guard<std::mutex> lock(output_mutex_);

    std::cout << '[' << level_text << "] " << message << '\n';
}

void Logger::set_level(LogLevel level) noexcept {
    level_.store(level, std::memory_order_relaxed);
}

LogLevel Logger::level() const noexcept {
    return level_.load(std::memory_order_relaxed);
}
