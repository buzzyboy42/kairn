#include "render/shader_compiler.h"
#include "platform/os.h"

#include "core/cook.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>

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
// Slang's HLSL puts constant buffers in b registers, and textures and structured buffers together in t registers. The RHI
// numbers buffers, textures and samplers each in their own space, in declaration order (the Metal layout, which the
// shaders' "// buffer 1" comments describe). Renumber every register to that: constant buffers bN, structured buffers
// and acceleration structures tN in space1, textures tN in space0, samplers sN. Slang writes one block per entry point
// (each starting with #pragma pack_matrix); mark each with "//!entry <name> <stage>" for the D3D12 backend.
std::string prepareHlsl(const std::string& hlsl, const std::string& reflectionJson, std::string& error) {
    nlohmann::json refl = nlohmann::json::parse(reflectionJson, nullptr, false);
    if (refl.is_discarded() || !refl.contains("parameters")) {
        error = "slangc wrote unreadable reflection JSON";
        return {};
    }
    std::map<std::pair<char, int>, std::string> remap; // (register class, Slang's index) -> our register
    int buffers = 0, textures = 0, samplers = 0;
    for (auto& p : refl["parameters"]) {
        auto& b = p["binding"];
        auto& t = p["type"];
        std::string kind = b.value("kind", ""), tk = t.value("kind", ""), shape = t.value("baseShape", "");
        int index = b.value("index", 0), count = b.value("count", 1);
        if (kind == "constantBuffer") {
            remap[{'b', index}] = "b" + std::to_string(buffers);
            buffers += count;
        } else if (kind == "samplerState") {
            remap[{'s', index}] = "s" + std::to_string(samplers);
            samplers += count;
        } else if (kind == "shaderResource" && (shape == "structuredBuffer" || shape == "byteAddressBuffer" ||
                                                 shape == "accelerationStructure")) {
            remap[{'t', index}] = "t" + std::to_string(buffers) + ", space1";
            buffers += count;
        } else if (kind == "shaderResource") {
            remap[{'t', index}] = "t" + std::to_string(textures);
            textures += count;
        } else if (kind == "unorderedAccess") {
            error = "parameter '" + p.value("name", "?") + "' is writable (RW): the Direct3D 12 backend has no "
                    "slots for shader writes yet";
            return {};
        }
    }
    std::vector<std::pair<std::string, std::string>> entries;
    for (auto& e : refl["entryPoints"]) entries.push_back({e.value("name", ""), e.value("stage", "")});

    static const std::regex reg(R"(register\(([tbsu])(\d+)(, *space\d+)?\))");
    const std::string pragma = "#pragma pack_matrix(column_major)";
    std::string out;
    size_t section = 0;
    std::istringstream lines(hlsl);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == pragma) {
            if (section >= entries.size()) {
                error = "slangc wrote more HLSL blocks than the " + std::to_string(entries.size()) + " entry points";
                return {};
            }
            out += "//!entry " + entries[section].first + " " + entries[section].second + "\n";
            ++section;
        }
        std::smatch m;
        if (line.find("register(") != std::string::npos && std::regex_search(line, m, reg)) {
            auto it = remap.find({m[1].str()[0], std::stoi(m[2].str())});
            if (it == remap.end()) {
                error = "no reflection entry for HLSL register " + m[0].str() + " in: " + line;
                return {};
            }
            line = m.prefix().str() + "register(" + it->second + ")" + m.suffix().str();
        }
        out += line;
        out += '\n';
    }
    if (section != entries.size()) {
        error = "slangc wrote " + std::to_string(section) + " HLSL blocks for " + std::to_string(entries.size()) +
                " entry points";
        return {};
    }
    return out;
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
    // Bump the HLSL suffix when prepareHlsl changes, so cooked HLSL is redone.
    uint64_t key = cook::hash(target + " " + kFlags + (target == "hlsl" ? " prepare-1" : ""));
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
    // HLSL has one block per entry point and slangc only writes that to stdout; it comes with reflection JSON for
    // the register renumbering (prepareHlsl). Other targets go straight to the file.
    bool hlsl = target == "hlsl";
    fs::path reflPath = tmp, errPath = tmp;
    reflPath += ".json";
    errPath += ".err";
    std::string cmd = "\"" + slangc_.string() + "\" \"" + file.string() + "\" -target " + target + " " + kFlags;
    cmd += hlsl ? " -reflection-json \"" + reflPath.string() + "\" > \"" + tmp.string() + "\" 2> \"" +
                      errPath.string() + "\""
                : " -o \"" + tmp.string() + "\" 2>&1";
    int status = os::run(cmd, r.diagnostics);
    if (hlsl) {
        r.diagnostics += readText(errPath);
        fs::remove(errPath, ec);
    }
    if (status == -1) {
        r.diagnostics = "failed to launch slangc at " + slangc_.string() + " (run tools/bootstrap.sh)";
        return r;
    }
    if (status != 0 || !fs::exists(tmp, ec)) {
        if (r.diagnostics.empty()) r.diagnostics = "slangc exited with status " + std::to_string(status);
        fs::remove(tmp, ec);
        fs::remove(reflPath, ec);
        return r;
    }
    r.source = readText(tmp);
    if (hlsl) {
        std::string err;
        r.source = prepareHlsl(r.source, readText(reflPath), err);
        fs::remove(reflPath, ec);
        if (!err.empty()) {
            r.diagnostics = file.string() + "(1): error: " + err + " (hint: this is a Kairn bug in "
                            "engine/render/shader_compiler.cpp prepareHlsl)";
            fs::remove(tmp, ec);
            return r;
        }
        cook::writeFile(tmp, r.source.data(), r.source.size());
    }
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
