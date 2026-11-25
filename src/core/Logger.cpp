#include "core/Logger.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>

namespace ps5v {

std::string_view toString(LogLevel level) {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO";
        case LogLevel::Warning: return "WARN";
        case LogLevel::Error: return "ERROR";
        case LogLevel::Fatal: return "FATAL";
    }
    return "?";
}

std::optional<LogLevel> parseLogLevel(std::string_view text) {
    std::string lower;
    lower.reserve(text.size());
    for (char c : text) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lower == "trace") return LogLevel::Trace;
    if (lower == "debug") return LogLevel::Debug;
    if (lower == "info") return LogLevel::Info;
    if (lower == "warn" || lower == "warning") return LogLevel::Warning;
    if (lower == "error") return LogLevel::Error;
    if (lower == "fatal") return LogLevel::Fatal;
    return std::nullopt;
}

std::string formatLogEntry(const LogEntry& entry) {
    using namespace std::chrono;
    const std::time_t t = system_clock::to_time_t(entry.time);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    const auto ms = duration_cast<milliseconds>(entry.time.time_since_epoch()).count() % 1000;
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03} [{:<5}] [{}] {}", tm.tm_year + 1900,
                       tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms,
                       toString(entry.level), entry.category, entry.message);
}

// --- ConsoleSink -----------------------------------------------------------
void ConsoleSink::write(const LogEntry& entry) {
    const std::string line = formatLogEntry(entry);
    std::fprintf(stderr, "%s\n", line.c_str());
}

void ConsoleSink::flush() { std::fflush(stderr); }

// --- FileSink --------------------------------------------------------------
FileSink::FileSink(const std::filesystem::path& path) : path_(path) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    stream_.open(path, std::ios::out | std::ios::trunc);
}

void FileSink::write(const LogEntry& entry) {
    if (!stream_.is_open()) return;
    stream_ << formatLogEntry(entry) << '\n';
    // Errors are flushed immediately so a crash does not lose them.
    if (entry.level >= LogLevel::Error) stream_.flush();
}

void FileSink::flush() {
    if (stream_.is_open()) stream_.flush();
}

// --- RingBufferSink --------------------------------------------------------
RingBufferSink::RingBufferSink(std::size_t capacity) : capacity_(std::max<std::size_t>(1, capacity)) {}

void RingBufferSink::write(const LogEntry& entry) {
    std::lock_guard lock(mutex_);
    entries_.push_back(entry);
    while (entries_.size() > capacity_) entries_.pop_front();
}

std::vector<LogEntry> RingBufferSink::entriesAfter(uint64_t afterSequence) const {
    std::lock_guard lock(mutex_);
    std::vector<LogEntry> out;
    for (const LogEntry& e : entries_) {
        if (e.sequence > afterSequence) out.push_back(e);
    }
    return out;
}

std::size_t RingBufferSink::size() const {
    std::lock_guard lock(mutex_);
    return entries_.size();
}

void RingBufferSink::clear() {
    std::lock_guard lock(mutex_);
    entries_.clear();
}

// --- Logger ----------------------------------------------------------------
Logger& Logger::instance() {
    static Logger logger;
    return logger;
}

void Logger::addSink(std::shared_ptr<LogSink> sink) {
    if (!sink) return;
    std::lock_guard lock(mutex_);
    sinks_.push_back(std::move(sink));
}

void Logger::removeSink(const std::shared_ptr<LogSink>& sink) {
    std::lock_guard lock(mutex_);
    std::erase(sinks_, sink);
}

void Logger::clearSinks() {
    std::lock_guard lock(mutex_);
    sinks_.clear();
}

void Logger::log(LogLevel level, std::string_view category, std::string message) {
    if (!shouldLog(level)) return;
    if (level == LogLevel::Warning) warnings_.fetch_add(1);
    if (level >= LogLevel::Error) errors_.fetch_add(1);

    LogEntry entry;
    entry.time = std::chrono::system_clock::now();
    entry.level = level;
    entry.category = std::string(category);
    entry.message = std::move(message);

    std::lock_guard lock(mutex_);
    entry.sequence = nextSequence_++;
    for (const auto& sink : sinks_) sink->write(entry);
}

void Logger::flush() {
    std::lock_guard lock(mutex_);
    for (const auto& sink : sinks_) sink->flush();
}

}  // namespace ps5v
