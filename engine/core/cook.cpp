#include "core/cook.h"
#include "platform/os.h"

#include <cstdio>
#include <fstream>

namespace fs = std::filesystem;

namespace kairn::cook {

namespace {
fs::path g_dir;
bool g_enabled = true, g_shipping = false;
} // namespace

void setDir(const fs::path& d) { g_dir = d; }
const fs::path& dir() { return g_dir; }
void setEnabled(bool on) { g_enabled = on; }
bool enabled() { return g_enabled && !g_dir.empty(); }
void setShipping(bool on) { g_shipping = on; }
bool shipping() { return g_shipping; }

uint64_t hash(const void* data, size_t size, uint64_t h) {
    // FNV-1a over 8-byte words, then a final mix (fast enough for megabytes of source at startup).
    const uint8_t* p = (const uint8_t*)data;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    for (; i < size; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    h ^= size;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

std::string hex(uint64_t h) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", (unsigned long long)h);
    return b;
}

Stamp stamp(const fs::path& file) {
    Stamp s;
    s.path = file.string();
    std::error_code ec;
    auto size = fs::file_size(file, ec);
    if (ec) return s;
    auto t = fs::last_write_time(file, ec);
    if (ec) return s;
    s.size = size;
    s.mtime = (int64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    return s;
}

bool unchanged(const Stamp& s) {
    Stamp now = stamp(s.path);
    if (now.size == 0 && now.mtime == 0) return shipping(); // the source is gone: fine only in a packaged game
    return now.size == s.size && now.mtime == s.mtime;
}

bool readFile(const fs::path& file, std::vector<uint8_t>& out) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return false;
    auto n = in.tellg();
    if (n < 0) return false;
    out.resize((size_t)n);
    in.seekg(0);
    return (bool)in.read((char*)out.data(), n);
}

bool writeFile(const fs::path& file, const void* data, size_t size) {
    if (g_shipping) return false; // a packaged game is signed: nothing may be written inside it
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    fs::path tmp = file;
    tmp += ".tmp" + std::to_string(os::processId()) + "_" + hex(hash(file.string())).substr(0, 6) +
           std::to_string((uintptr_t)data & 0xffff);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out || !out.write((const char*)data, (std::streamsize)size)) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) fs::remove(tmp, ec);
    return !ec;
}

std::string flatName(const std::string& rel) {
    std::string s = rel;
    for (char& c : s)
        if (c == '/' || c == '\\' || c == ':') c = '_';
    return s;
}

} // namespace kairn::cook
