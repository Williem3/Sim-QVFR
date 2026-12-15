// [experiment] shader_dump (shader_dump.h).
#include "engine/shader_dump.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>

#include "log.h"

namespace simqvfr {
namespace {

constexpr size_t kMaxShaderBytes = 16u << 20;
constexpr int kMaxFiles = 20000;  // a net: a game that makes pipelines without end stops filling the disk

std::atomic<bool> on{false};
std::atomic<int> saved{0};
SRWLOCK lock = SRWLOCK_INIT;
std::unordered_set<std::string> seen;  // under lock

// Reads the caller's shader bytes; false when they can't be read (a fault in a pointer the game handed over).
bool copy_bytes(const void* from, size_t size, void* to) {
    __try {
        std::memcpy(to, from, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string name_of(const std::string& bytes) {
    char hex[40] = {};
    bool zero = true, bypass = true;
    for (int i = 4; i < 20; ++i) {
        const uint8_t b = static_cast<uint8_t>(bytes[i]);
        zero = zero && b == 0;
        bypass = bypass && b == 1;
        std::snprintf(hex + (i - 4) * 2, 3, "%02x", b);
    }
    if (!zero && !bypass) return hex;
    uint64_t h = 14695981039346656037ull;
    for (const char c : bytes) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
    std::snprintf(hex, sizeof(hex), "fnv%016llx", static_cast<unsigned long long>(h));
    return hex;
}

}  // namespace

void shader_dump_start(const wchar_t* ini) {
    const bool asked = ini && GetPrivateProfileIntW(L"experiment", L"shader_dump", 0, ini) != 0;
    if (!asked) return;
    if (!log_debug()) {
        log_line("shader dump: shader_dump=1 ignored: not a Detailed logs launch");
        return;
    }
    on.store(true);
    log_line(
        "shader dump: on (shader_dump=1, Detailed logs): each pipeline's vertex and pixel shaders saved once to "
        "logs\\shaders");
}

bool shader_dump_on() {
    return on.load(std::memory_order_relaxed);
}

void shader_dump_note(const char* stage, const void* bytecode, size_t size) {
    if (!on.load(std::memory_order_relaxed) || !bytecode || size < 32 || size > kMaxShaderBytes) return;
    std::string bytes(size, '\0');
    if (!copy_bytes(bytecode, size, bytes.data()) || std::memcmp(bytes.data(), "DXBC", 4) != 0) return;
    const std::string name = name_of(bytes);
    AcquireSRWLockExclusive(&lock);
    const bool fresh = seen.insert(name).second;
    ReleaseSRWLockExclusive(&lock);
    if (!fresh) return;
    if (saved.fetch_add(1) >= kMaxFiles) {
        if (saved.load() == kMaxFiles + 1) logf("shader dump: %d files saved: no more this session", kMaxFiles);
        return;
    }
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(log_directory()) / L"shaders";
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path file = dir / (name + ".dxil");
    std::ofstream(file, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    logf("shader dump: %s %s %zu B saved to logs\\shaders\\%s.dxil", stage ? stage : "?", name.c_str(), size,
         name.c_str());
}

}  // namespace simqvfr
