// The queue probe's log: every line goes to the console and to probe.log in the run's folder, with the time since
// the start; per-frame tables go to CSV files beside it. Also the CPU clock every other file times by.
#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

namespace simqvfr::queue_probe {

// Milliseconds on QueryPerformanceCounter's clock since the probe started.
double now_ms();
// A QueryPerformanceCounter value in now_ms()'s milliseconds.
double qpc_to_ms(int64_t qpc);
int64_t qpc_frequency();
// The QueryPerformanceCounter value now_ms() counts from, so the CSVs' times can be put on the PC's own clock.
int64_t clock_origin_qpc();

// Opens <folder>\probe.log; false (and a console line) where it can't.
bool log_open(const std::wstring& folder);
void log_close();
// One line: "[  12.345] text".
void logf(const char* format, ...);
const std::wstring& log_folder();

// A CSV file in the log's folder, written line by line.
class Csv {
  public:
    Csv() = default;
    Csv(const Csv&) = delete;
    Csv& operator=(const Csv&) = delete;
    ~Csv();
    bool open(const char* name, const char* header);
    void row(const char* format, ...);
    void line(const std::string& text);
    void close();

  private:
    FILE* file_ = nullptr;
};

}  // namespace simqvfr::queue_probe
