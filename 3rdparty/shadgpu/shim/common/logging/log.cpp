// SPDX-License-Identifier: GPL-2.0-or-later
// Log back end of the GPU library: shadPS4's spdlog sinks are replaced by one line on stderr per
// message, which the runtime's asynchronous log (ps4_log.c) carries to ps4recomp.log.
// The level of every class comes from PS4_GPU_LOG (trace, debug, info, warning, error; default warning).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <fmt/format.h>

#include "common/logging/classes.h"
#include "common/logging/log.h"

namespace Common::Log {

namespace {
Level LevelFromEnvironment() {
    const char* v = std::getenv("PS4_GPU_LOG");
    if (v == nullptr) {
        return Level::Warning;
    }
    if (!std::strcmp(v, "trace")) return Level::Trace;
    if (!std::strcmp(v, "debug")) return Level::Debug;
    if (!std::strcmp(v, "info")) return Level::Info;
    if (!std::strcmp(v, "error")) return Level::Error;
    return Level::Warning;
}

std::array<Level, NUM_LOG_CLASSES> InitialLevels() {
    std::array<Level, NUM_LOG_CLASSES> levels;
    levels.fill(LevelFromEnvironment());
    return levels;
}

const char* LevelName(Level level) {
    switch (level) {
    case Level::Trace: return "T";
    case Level::Debug: return "D";
    case Level::Info: return "I";
    case Level::Warning: return "W";
    case Level::Error: return "E";
    case Level::Critical: return "C";
    default: return "?";
    }
}
} // namespace

std::array<Level, NUM_LOG_CLASSES> g_class_levels = InitialLevels();

void Setup(std::string_view) {}
void Switch(std::string_view, bool) {}
void Shutdown() {}
void Flush() { std::fflush(stderr); }
void Terminate() {}
void UpdateSinks() {}
void UpdateLogLevels(std::string_view) {}
void UpdateLogFlushLevel(std::string_view) {}

void VLog(Class log_class, Level level, const char* file, int line, const char* func,
          fmt::string_view format, fmt::format_args args) {
    static std::mutex mutex;
    const std::string message = fmt::vformat(format, args);
    const char* base = std::strrchr(file, '/');
    std::lock_guard lock(mutex);
    std::fprintf(stderr, "[gpu %s class %zu] %s:%d %s: %s\n", LevelName(level),
                 static_cast<std::size_t>(log_class), base ? base + 1 : file, line, func,
                 message.c_str());
}

} // namespace Common::Log
