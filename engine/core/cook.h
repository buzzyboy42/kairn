#pragma once
// Cooked data: files built once from source assets (processed models, compressed textures, compiled shaders) and
// loaded instead of the sources until a source changes (docs/shipping.md). This file has the shared pieces: a
// content hash, file stamps for "has the source changed", a little binary writer and reader, and the cook folder.
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace kairn::cook {

// Where cooked files go: <dir>/models, <dir>/shaders, ... Set once at startup (Engine::init).
void setDir(const std::filesystem::path& dir);
const std::filesystem::path& dir();
// false: never read or write cooked files (--no-cook), everything loads from source.
void setEnabled(bool on);
bool enabled();
// true in a packaged game: cooked files are trusted even when their sources are missing.
void setShipping(bool on);
bool shipping();

uint64_t hash(const void* data, size_t size, uint64_t seed = 0xcbf29ce484222325ull);
inline uint64_t hash(std::string_view s, uint64_t seed = 0xcbf29ce484222325ull) { return hash(s.data(), s.size(), seed); }
std::string hex(uint64_t h);

// A source file as it was when something was cooked from it.
struct Stamp {
    std::string path; // absolute
    uint64_t size = 0;
    int64_t mtime = 0; // nanoseconds
};
Stamp stamp(const std::filesystem::path& file); // size 0 and mtime 0 when missing
bool unchanged(const Stamp& s);                  // the file is still the same (or shipping and it is gone)

bool readFile(const std::filesystem::path& file, std::vector<uint8_t>& out);
// Written to a temporary file and renamed, so a crash never leaves half a file. Creates the folder.
bool writeFile(const std::filesystem::path& file, const void* data, size_t size);

// A file name for a project path: "assets/cars/sedan.glb" -> "assets_cars_sedan.glb"
std::string flatName(const std::string& rel);

struct Writer {
    std::vector<uint8_t> buf;
    void bytes(const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        buf.insert(buf.end(), b, b + n);
    }
    template <class T> void pod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&v, sizeof v);
    }
    template <class T> void vec(const std::vector<T>& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        pod<uint64_t>(v.size());
        bytes(v.data(), v.size() * sizeof(T));
    }
    void str(const std::string& s) {
        pod<uint64_t>(s.size());
        bytes(s.data(), s.size());
    }
};

// Reads what a Writer wrote. Any read past the end sets ok = false and returns zeros, so a truncated or foreign
// file is caught by checking ok once at the end.
struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    explicit Reader(const std::vector<uint8_t>& b) : p(b.data()), end(b.data() + b.size()) {}
    bool bytes(void* out, size_t n) {
        if (!ok || (size_t)(end - p) < n) {
            ok = false;
            std::memset(out, 0, n);
            return false;
        }
        std::memcpy(out, p, n);
        p += n;
        return true;
    }
    template <class T> T pod() {
        T v{};
        bytes(&v, sizeof v);
        return v;
    }
    template <class T> void vec(std::vector<T>& v) {
        uint64_t n = pod<uint64_t>();
        if (!ok || n > (uint64_t)(end - p) / (sizeof(T) ? sizeof(T) : 1)) {
            ok = false;
            v.clear();
            return;
        }
        v.resize(n);
        bytes(v.data(), n * sizeof(T));
    }
    std::string str() {
        uint64_t n = pod<uint64_t>();
        if (!ok || n > (uint64_t)(end - p)) {
            ok = false;
            return {};
        }
        std::string s((const char*)p, n);
        p += n;
        return s;
    }
};

} // namespace kairn::cook
