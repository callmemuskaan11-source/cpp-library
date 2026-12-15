#pragma once

#include <lowlat/async_logger.hpp>

#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace lowlat::bench {

// Benchmark reference for this fixed integer format. FILE uses its default
// full buffering for a regular file, with a flush at the requested boundary.
class SyncLogger {
public:
    explicit SyncLogger(const std::filesystem::path& path)
        : file_(std::fopen(path.string().c_str(), "wb")) {
        if (!file_) {
            throw std::runtime_error("Cannot open synchronous logger output");
        }
    }

    void submit(LogLevel level, unsigned producer, unsigned sequence, unsigned payload) {
        const auto timestamp = Timer::now_ns();
        const auto name = to_string(level);
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!file_ || std::fprintf(file_.get(), "[%" PRIu64 "] [%.*s] %u %u %u\n",
                                   timestamp, static_cast<int>(name.size()), name.data(),
                                   producer, sequence, payload) < 0) {
            throw std::runtime_error("Synchronous logger write failed");
        }
    }

    void flush() {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!file_ || std::fflush(file_.get()) != 0) {
            throw std::runtime_error("Synchronous logger flush failed");
        }
    }

    void stop() {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (file_ && std::fclose(file_.release()) != 0) {
            throw std::runtime_error("Synchronous logger close failed");
        }
    }

private:
    struct FileCloser {
        void operator()(std::FILE* file) const noexcept { std::fclose(file); }
    };

    std::unique_ptr<std::FILE, FileCloser> file_;
    std::mutex mutex_;
};

}  // namespace lowlat::bench
