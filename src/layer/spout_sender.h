// A Spout2 sender: shares one D3D11 texture by name with any Spout receiver (OBS's Spout2 plugin, among others).
// Written from Spout's documented shared-memory layout (the Spout2 SDK, BSD-2-Clause, by Lynn Jarvis); no Spout code
// is copied or linked. Three named file mappings, each with a "<name>_mutex" guarding it:
//   "SpoutSenderNames": the senders' names, 256 bytes each, ended by an empty one (MaxSenders of them, 64 unless
//                       HKCU\Software\Leading Edge\Spout MaxSenders says otherwise);
//   "<sender name>":    its SharedTextureInfo (280 bytes): the texture's legacy share handle (32 bits), size, DXGI
//                       format, usage, the host's path, a partner id;
//   "ActiveSenderName": the name a receiver picks first.
// The texture must be made with D3D11_RESOURCE_MISC_SHARED (a legacy handle: what every Spout receiver opens).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>

#include <windows.h>
#include <dxgiformat.h>

namespace simqvfr::layer {

class SpoutSender {
public:
    ~SpoutSender() { stop(); }

    // Registers `wanted` (or "<wanted>_1", "_2"... when a live sender already has the name) and writes its texture.
    bool start(const char* wanted, uint32_t width, uint32_t height, HANDLE share, DXGI_FORMAT format, std::string& error) {
        stop();
        maxSenders_ = read_max_senders();
        if (!names_.open("SpoutSenderNames", static_cast<size_t>(maxSenders_) * kNameLen)) {
            error = "the sender list (SpoutSenderNames) couldn't be opened";
            return false;
        }
        std::string name = wanted;
        if (!names_.lock()) {
            error = "the sender list stayed locked";
            names_.close();
            return false;
        }
        std::set<std::string> list = read_names();
        for (int i = 1; list.count(name) && live_sender(name); ++i)  // a stale entry (a crashed game) is taken over
            name = std::string(wanted) + "_" + std::to_string(i);
        list.insert(name);
        write_names(list);
        names_.unlock();
        name_ = name;
        if (!info_.open(name_.c_str(), kInfoSize)) {
            error = "the sender's info map couldn't be made";
            unregister();
            return false;
        }
        if (!update(width, height, share, format)) {
            error = "the sender's info map stayed locked";
            stop();
            return false;
        }
        if (active_.open("ActiveSenderName", kNameLen) && active_.lock()) {
            std::memcpy(active_.view, name_.c_str(), name_.size() + 1);
            active_.unlock();
        }
        return true;
    }

    // The texture changed (a new size): receivers reopen it from the info map.
    bool update(uint32_t width, uint32_t height, HANDLE share, DXGI_FORMAT format) {
        if (!info_.view || !info_.lock())
            return false;
        Info info{};
        info.shareHandle = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(share));
        info.width = width;
        info.height = height;
        info.format = static_cast<uint32_t>(format);
        GetModuleFileNameA(nullptr, reinterpret_cast<char*>(info.description), sizeof(info.description) - 1);
        std::memcpy(info_.view, &info, sizeof(info));
        info_.unlock();
        return true;
    }

    void stop() {
        if (name_.empty())
            return;
        unregister();
        info_.close();
        active_.close();
        names_.close();
        name_.clear();
    }

    const std::string& name() const { return name_; }

private:
    static constexpr size_t kNameLen = 256;
    struct Info {  // Spout's SharedTextureInfo, 280 bytes
        uint32_t shareHandle, width, height, format, usage;
        uint8_t description[256];
        uint32_t partnerId;
    };
    static constexpr size_t kInfoSize = sizeof(Info);
    static_assert(sizeof(Info) == 280, "Spout's SharedTextureInfo is 280 bytes");

    struct Map {
        HANDLE map = nullptr, mutex = nullptr;
        char* view = nullptr;
        bool open(const char* name, size_t size) {
            map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(size), name);
            if (!map)
                return false;
            view = static_cast<char*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0));
            mutex = CreateMutexA(nullptr, FALSE, (std::string(name) + "_mutex").c_str());
            if (!view || !mutex) {
                close();
                return false;
            }
            return true;
        }
        bool lock() {
            const DWORD r = WaitForSingleObject(mutex, 67);  // Spout's own wait
            return r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
        }
        void unlock() { ReleaseMutex(mutex); }
        void close() {
            if (view)
                UnmapViewOfFile(view);
            if (map)
                CloseHandle(map);
            if (mutex)
                CloseHandle(mutex);
            view = nullptr;
            map = mutex = nullptr;
        }
    };

    static int read_max_senders() {
        DWORD value = 64, size = sizeof(value), type = 0;
        HKEY key = nullptr;
        if (RegOpenKeyExA(HKEY_CURRENT_USER, "Software\\Leading Edge\\Spout", 0, KEY_READ, &key) == ERROR_SUCCESS) {
            if (RegQueryValueExA(key, "MaxSenders", nullptr, &type, reinterpret_cast<BYTE*>(&value), &size) !=
                    ERROR_SUCCESS ||
                type != REG_DWORD)
                value = 64;
            RegCloseKey(key);
        }
        return value >= 1 && value <= 4096 ? static_cast<int>(value) : 64;
    }

    // A sender of this name whose info map still exists (its process alive).
    static bool live_sender(const std::string& name) {
        HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, name.c_str());
        if (!h)
            return false;
        CloseHandle(h);
        return true;
    }

    std::set<std::string> read_names() const {
        std::set<std::string> list;
        for (int i = 0; i < maxSenders_; ++i) {
            const char* entry = names_.view + static_cast<size_t>(i) * kNameLen;
            if (!entry[0])
                break;
            list.insert(std::string(entry, strnlen(entry, kNameLen - 1)));
        }
        return list;
    }

    void write_names(const std::set<std::string>& list) {
        int i = 0;
        for (const std::string& n : list) {
            if (i >= maxSenders_)
                break;
            char* entry = names_.view + static_cast<size_t>(i) * kNameLen;
            std::memset(entry, 0, kNameLen);
            std::memcpy(entry, n.c_str(), std::min(n.size(), kNameLen - 1));
            ++i;
        }
        if (i < maxSenders_)
            names_.view[static_cast<size_t>(i) * kNameLen] = '\0';
    }

    void unregister() {
        if (!names_.view || name_.empty() || !names_.lock())
            return;
        std::set<std::string> list = read_names();
        list.erase(name_);
        write_names(list);
        names_.unlock();
        if (active_.view && active_.lock()) {
            if (name_ == std::string(active_.view, strnlen(active_.view, kNameLen - 1)))
                active_.view[0] = '\0';
            active_.unlock();
        }
    }

    Map names_, info_, active_;
    std::string name_;
    int maxSenders_ = 64;
};

}  // namespace simqvfr::layer
