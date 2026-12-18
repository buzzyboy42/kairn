#pragma once
// Compiles Slang shaders to backend source by invoking slangc. Results are cooked: kept in the cache folder under a
// hash of the shader, every file it #includes, the target and the compiler, so an unchanged shader never runs
// slangc again (docs/shipping.md). A packaged game has no sources: it reads `<stem>.<target>` from the cache.
#include <filesystem>
#include <string>

namespace kairn {

struct ShaderResult {
    bool ok = false;
    bool cached = false;     // read from the cache, slangc did not run
    std::string source;      // backend-native source (e.g. MSL)
    std::string diagnostics; // slangc output, "file(line): error ...: message"
};

class ShaderCompiler {
public:
    ShaderCompiler(std::filesystem::path slangc, std::filesystem::path cacheDir);
    ShaderResult compile(const std::filesystem::path& slangFile, const std::string& target) const;
    const std::filesystem::path& cacheDir() const { return cacheDir_; }

private:
    std::filesystem::path slangc_, cacheDir_;
};

} // namespace kairn
