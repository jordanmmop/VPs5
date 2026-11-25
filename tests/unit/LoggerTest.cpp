#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>

#include "core/Logger.h"

using namespace ps5v;

TEST(LoggerTest, ParsesLevelsCaseInsensitively) {
    EXPECT_EQ(parseLogLevel("TRACE"), LogLevel::Trace);
    EXPECT_EQ(parseLogLevel("warning"), LogLevel::Warning);
    EXPECT_EQ(parseLogLevel("Warn"), LogLevel::Warning);
    EXPECT_EQ(parseLogLevel("error"), LogLevel::Error);
    EXPECT_FALSE(parseLogLevel("verbose").has_value());
}

TEST(LoggerTest, FiltersByLevelAndCountsProblems) {
    auto sink = std::make_shared<RingBufferSink>(16);
    Logger& log = Logger::instance();
    const LogLevel saved = log.level();
    log.addSink(sink);
    log.setLevel(LogLevel::Warning);
    const uint64_t errorsBefore = log.errorCount();

    logInfo("Test", "ignore {}", 1);
    logWarning("Test", "attention {}", 2);
    logError("Test", "erreur {}", 3);

    const auto entries = sink->entriesAfter(0);
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_EQ(entries[0].level, LogLevel::Warning);
    EXPECT_EQ(entries[0].message, "attention 2");
    EXPECT_EQ(entries[1].category, "Test");
    EXPECT_LT(entries[0].sequence, entries[1].sequence);
    EXPECT_EQ(log.errorCount(), errorsBefore + 1);

    log.removeSink(sink);
    log.setLevel(saved);
}

TEST(LoggerTest, RingBufferKeepsNewestEntriesAndSupportsIncrementalReads) {
    RingBufferSink sink(3);
    for (uint64_t i = 1; i <= 5; ++i) {
        LogEntry e;
        e.sequence = i;
        e.message = std::to_string(i);
        sink.write(e);
    }
    EXPECT_EQ(sink.size(), 3U);
    const auto all = sink.entriesAfter(0);
    ASSERT_EQ(all.size(), 3U);
    EXPECT_EQ(all.front().message, "3");
    const auto newer = sink.entriesAfter(4);
    ASSERT_EQ(newer.size(), 1U);
    EXPECT_EQ(newer.front().message, "5");
    sink.clear();
    EXPECT_EQ(sink.size(), 0U);
}

TEST(LoggerTest, FormatContainsLevelCategoryAndMessage) {
    LogEntry e;
    e.time = std::chrono::system_clock::now();
    e.level = LogLevel::Error;
    e.category = "CPU";
    e.message = "faute";
    const std::string line = formatLogEntry(e);
    EXPECT_NE(line.find("[ERROR]"), std::string::npos);
    EXPECT_NE(line.find("[CPU] faute"), std::string::npos);
}

TEST(LoggerTest, FileSinkWritesLines) {
    const auto path = std::filesystem::temp_directory_path() / "ps5v_logger_test" / "test.log";
    {
        FileSink sink(path);
        ASSERT_TRUE(sink.isOpen());
        LogEntry e;
        e.message = "ligne de test";
        e.category = "Test";
        sink.write(e);
        sink.flush();
    }
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    EXPECT_NE(ss.str().find("ligne de test"), std::string::npos);
    std::filesystem::remove_all(path.parent_path());
}
