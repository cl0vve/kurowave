#include "fh6/log.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace fh6::log {

namespace {
constexpr std::size_t kRingCap = 200;
std::FILE* g_file = nullptr;
std::deque<std::string> g_ring;
std::mutex g_mu;

constexpr std::string_view level_name(Level l) noexcept {
    switch (l) {
        case Level::trace: return "TRACE";
        case Level::info: return "INFO";
        case Level::warn: return "WARN";
        case Level::error: return "ERROR";
    }
    return "?";
}
} // namespace

void init(const std::filesystem::path& log_file) noexcept {
    std::scoped_lock lk{g_mu};
    if (g_file) std::fclose(g_file);
    g_file = _wfopen(log_file.c_str(), L"a");
}

void shutdown() noexcept {
    std::scoped_lock lk{g_mu};
    if (g_file) {
        std::fflush(g_file);
        std::fclose(g_file);
        g_file = nullptr;
    }
}

void emit(Level level, std::string_view message) noexcept {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto t   = system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    char ts[32];
    std::snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d.%03lld", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (long long)ms);

    try {
        std::string line;
        const auto ln = level_name(level);
        line.reserve(32 + message.size());
        line.append(ts);
        line.push_back(' ');
        line.append(ln);
        for (std::size_t k = ln.size(); k < 5; ++k) line.push_back(' ');
        line.push_back(' ');
        line.append(message);

        std::scoped_lock lk{g_mu};
        if (g_file) {
            std::fwrite(line.data(), 1, line.size(), g_file);
            std::fputc('\n', g_file);
            std::fflush(g_file);
        }
        g_ring.push_back(std::move(line));
        while (g_ring.size() > kRingCap) g_ring.pop_front();
    } catch (...) {}
}

std::vector<std::string> recent_lines(std::size_t max_lines) {
    std::scoped_lock lk{g_mu};
    if (max_lines == 0 || g_ring.empty()) return {};
    const std::size_t n = std::min(max_lines, g_ring.size());
    return {g_ring.end() - static_cast<std::ptrdiff_t>(n), g_ring.end()};
}

} // namespace fh6::log
