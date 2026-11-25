#pragma once

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>

#include "core/Logger.h"
#include "emulator/cpu/Assembler.h"
#include "emulator/system/Machine.h"

namespace ps5v::test {

// Assembles `source`, failing the current test with the assembler report on error.
inline emu::ProgramImage assembleOrFail(std::string_view source) {
    auto result = emu::pvx::assemble(source);
    EXPECT_TRUE(result.ok()) << result.errorReport("test");
    return result.image;
}

// Machine with a small RAM, program loaded and ready to run.
inline std::unique_ptr<emu::Machine> machineWith(std::string_view source, emu::MachineConfig config = {}) {
    config.ramSize = 1024 * 1024;
    auto m = std::make_unique<emu::Machine>(config);
    const std::string err = m->load(assembleOrFail(source));
    EXPECT_TRUE(err.empty()) << err;
    return m;
}

// Captures log entries for the duration of a test.
class LogCapture {
public:
    LogCapture() : sink_(std::make_shared<RingBufferSink>(1024)) { Logger::instance().addSink(sink_); }
    ~LogCapture() { Logger::instance().removeSink(sink_); }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
    [[nodiscard]] bool contains(std::string_view text) const {
        for (const auto& e : sink_->entriesAfter(0)) {
            if (e.message.find(text) != std::string::npos) return true;
        }
        return false;
    }

private:
    std::shared_ptr<RingBufferSink> sink_;
};

}  // namespace ps5v::test
