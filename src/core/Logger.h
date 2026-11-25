#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5v {

enum class LogLevel : uint8_t { Trace, Debug, Info, Warning, Error, Fatal };

std::string_view toString(LogLevel level);
std::optional<LogLevel> parseLogLevel(std::string_view text);

struct LogEntry {
    uint64_t sequence = 0;
    std::chrono::system_clock::time_point time;
    LogLevel level = LogLevel::Info;
    std::string category;
    std::string message;
};

// "2026-11-25 14:03:07.123 [INFO ] [CPU] message"
std::string formatLogEntry(const LogEntry& entry);

class LogSink {
public:
    virtual ~LogSink() = default;
    virtual void write(const LogEntry& entry) = 0;
    virtual void flush() {}
};

// Writes to stderr.
class ConsoleSink final : public LogSink {
public:
    void write(const LogEntry& entry) override;
    void flush() override;
};

// Appends to a text file (truncated when opened).
class FileSink final : public LogSink {
public:
    explicit FileSink(const std::filesystem::path& path);
    [[nodiscard]] bool isOpen() const { return stream_.is_open(); }
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    void write(const LogEntry& entry) override;
    void flush() override;

private:
    std::filesystem::path path_;
    std::ofstream stream_;
};

// Keeps the last N entries in memory; the GUI log console reads from it.
class RingBufferSink final : public LogSink {
public:
    explicit RingBufferSink(std::size_t capacity);
    void write(const LogEntry& entry) override;
    // Entries with sequence > afterSequence, oldest first.
    [[nodiscard]] std::vector<LogEntry> entriesAfter(uint64_t afterSequence) const;
    [[nodiscard]] std::size_t size() const;
    void clear();

private:
    mutable std::mutex mutex_;
    std::size_t capacity_;
    std::deque<LogEntry> entries_;
};

// Thread-safe logger with pluggable sinks. Sinks are called under the logger
// mutex, so they do not need their own locking for write().
class Logger {
public:
    static Logger& instance();

    void addSink(std::shared_ptr<LogSink> sink);
    void removeSink(const std::shared_ptr<LogSink>& sink);
    void clearSinks();

    void setLevel(LogLevel level) { level_.store(level, std::memory_order_relaxed); }
    [[nodiscard]] LogLevel level() const { return level_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool shouldLog(LogLevel level) const { return level >= this->level(); }

    void log(LogLevel level, std::string_view category, std::string message);
    void flush();

    [[nodiscard]] uint64_t warningCount() const { return warnings_.load(); }
    [[nodiscard]] uint64_t errorCount() const { return errors_.load(); }

private:
    Logger() = default;

    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<LogSink>> sinks_;
    std::atomic<LogLevel> level_{LogLevel::Info};
    uint64_t nextSequence_ = 1;
    std::atomic<uint64_t> warnings_{0};
    std::atomic<uint64_t> errors_{0};
};

template <typename... Args>
void logMessage(LogLevel level, std::string_view category, std::format_string<Args...> fmt,
                Args&&... args) {
    Logger& logger = Logger::instance();
    if (!logger.shouldLog(level)) return;
    logger.log(level, category, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void logTrace(std::string_view c, std::format_string<Args...> f, Args&&... a) {
    logMessage(LogLevel::Trace, c, f, std::forward<Args>(a)...);
}
template <typename... Args>
void logDebug(std::string_view c, std::format_string<Args...> f, Args&&... a) {
    logMessage(LogLevel::Debug, c, f, std::forward<Args>(a)...);
}
template <typename... Args>
void logInfo(std::string_view c, std::format_string<Args...> f, Args&&... a) {
    logMessage(LogLevel::Info, c, f, std::forward<Args>(a)...);
}
template <typename... Args>
void logWarning(std::string_view c, std::format_string<Args...> f, Args&&... a) {
    logMessage(LogLevel::Warning, c, f, std::forward<Args>(a)...);
}
template <typename... Args>
void logError(std::string_view c, std::format_string<Args...> f, Args&&... a) {
    logMessage(LogLevel::Error, c, f, std::forward<Args>(a)...);
}

}  // namespace ps5v
