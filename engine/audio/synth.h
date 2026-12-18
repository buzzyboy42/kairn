#pragma once

// Sounds the engine makes itself, so a project sounds alive before it has any audio files: footsteps, impacts,
// splashes, rain, wind, thunder, lapping water (the "#name" clips), and a car engine synthesized from rpm and load.
// All are generated procedurally at startup (original, no samples).

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kairn::audio {

constexpr int kRate = 48000; // the mixer's sample rate; clips are decoded / generated at it

struct Clip {
    std::vector<float> pcm; // interleaved
    int channels = 1;
    size_t frames = 0;
};

// The variants of a generated sound ("#step_grass" -> 4 takes); empty if the name is unknown.
std::vector<std::shared_ptr<const Clip>> generated(const std::string& name);
// Names for error messages: "step_grass, step_asphalt, ...".
std::string generatedNames();

// The built-in car engine ("#engine"): an exhaust pulse per cylinder firing (4 cylinders, 4 stroke), shaped by a
// muffler that opens up under load. Lives on the audio thread; rpm and load are its targets each block.
struct EngineSynth {
    void render(float* out, int frames, float rpm, float load);

    double phase = 0;   // position in the current firing interval, 0-1
    float rpmS = 800, loadS = 0;
    float amp = 1;      // this firing's strength
    float lp = 0, lp2 = 0, hp = 0;
    uint32_t rng = 0x9e3779b9u, firing = 0;
};

} // namespace kairn::audio
