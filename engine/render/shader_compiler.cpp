#include "render/shader_compiler.h"

#include "core/cook.h"

#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/wait.h>

namespace fs = std::filesystem;

namespace kairn {

namespace {
constexpr const char* kFlags = "-matrix-layout-column-major";

std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The shader and everything it #includes (recursively), hashed in a fixed order.
void hashSources(const fs::path& file, std::set<fs::path>& seen, uint64_t& h) {
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(file, ec);
    if (!seen.insert(canon).second) return;
    std::string text = readText(file);
    h = cook::hash(text, cook::hash(file.filename().string(), h));
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        size_t i = line.find_first_not_of(" \t");
        if (i == std::string::npos || line.compare(i, 8, "#include") != 0) continue;
        size_t a = line.find('"', i), b = a == std::string::npos ? a : line.find('"', a + 1);
        if (b == std::string::npos) continue;
        fs::path inc = file.parent_path() / line.substr(a + 1, b - a - 1);
        if (fs::exists(inc, ec)) hashSources(inc, seen, h);
    }
}
} // namespace

ShaderCompiler::ShaderCompiler(fs::path slangc, fs::path cacheDir)
    : slangc_(std::move(slangc)), cacheDir_(std::move(cacheDir)) {
    std::error_code ec;
    fs::create_directories(cacheDir_, ec);
}

ShaderResult ShaderCompiler::compile(const fs::path& file, const std::string& target) const {
    ShaderResult r;
    std::error_code ec;
    fs::path latest = cacheDir_ / (file.stem().string() + "." + target); // what a packaged game reads
    if (!fs::exists(file, ec)) {
        if (cook::shipping() && fs::exists(latest, ec)) {
            r.source = readText(latest);
            r.ok = r.cached = !r.source.empty();
            if (r.ok) return r;
        }
        r.diagnostics = "shader file not found: " + file.string();
        return r;
    }
    uint64_t key = cook::hash(target + " " + kFlags);
    cook::Stamp sc = cook::stamp(slangc_);
    key = cook::hash(&sc.size, sizeof sc.size, cook::hash(&sc.mtime, sizeof sc.mtime, key));
    std::set<fs::path> seen;
    hashSources(file, seen, key);
    fs::path out = cacheDir_ / (file.stem().string() + "." + cook::hex(key) + "." + target);
    if (cook::enabled() && fs::exists(out, ec)) {
        r.source = readText(out);
        if (!r.source.empty()) {
            r.ok = r.cached = true;
            fs::path diag = out;
            diag += ".log";
            if (fs::exists(diag, ec)) r.diagnostics = readText(diag); // warnings from when it was compiled
            if (!fs::exists(latest, ec)) fs::copy_file(out, latest, fs::copy_options::overwrite_existing, ec);
            return r;
        }
    }
    fs::path tmp = out;
    tmp += ".tmp";
    fs::remove(tmp, ec); // never mistake a stale output for a successful compile
    std::string cmd = "\"" + slangc_.string() + "\" \"" + file.string() + "\" -target " + target + " " + kFlags +
                      " -o \"" + tmp.string() + "\" 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) {
        r.diagnostics = "failed to launch slangc at " + slangc_.string() + " (run tools/bootstrap.sh)";
        return r;
    }
    char buf[512];
    while (fgets(buf, sizeof buf, p)) r.diagnostics += buf;
    int status = pclose(p);
    if (status != 0 || !fs::exists(tmp, ec)) {
        if (r.diagnostics.empty()) r.diagnostics = "slangc exited with status " + std::to_string(status);
        fs::remove(tmp, ec);
        return r;
    }
    r.source = readText(tmp);
    r.ok = true;
    // Keep this one and the latest copy; drop older cooked versions of the same shader.
    for (auto& e : fs::directory_iterator(cacheDir_, ec)) {
        std::string n = e.path().filename().string(), stem = file.stem().string() + ".";
        if (n.rfind(stem, 0) == 0 && n.size() == stem.size() + 17 + target.size() + (n.ends_with(".log") ? 4 : 0) &&
            n.find('.', stem.size()) == stem.size() + 16)
            fs::remove(e.path(), ec);
    }
    fs::rename(tmp, out, ec);
    if (!r.diagnostics.empty()) {
        fs::path diag = out;
        diag += ".log";
        cook::writeFile(diag, r.diagnostics.data(), r.diagnostics.size());
    }
    fs::copy_file(out, latest, fs::copy_options::overwrite_existing, ec);
    return r;
}

} // namespace kairn
