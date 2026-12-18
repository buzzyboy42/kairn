#pragma once
// Multiplayer (docs/multiplayer.md): one engine hosts, others join over UDP (ENet; only net.cpp includes it).
//
// Owner-authoritative replication. Every replicated entity (characters and vehicles) has one owner: a client owns
// its own player and the car it drives, the host owns everything else (people, traffic, police, parked cars). The
// owner simulates the entity and sends its state 20 times a second; everyone else marks it `Remote` and places it
// between the last two states it heard, 100 ms in the past (physics moves it kinematically, so it still blocks and
// can be shot). A player's own character is therefore never late on their own screen. Damage to a remote entity is
// sent to its owner. The host also runs the AI, traffic and game rules; a client runs none of them.
#include "core/math.h"

#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>

namespace kairn {

class World;
class Physics;

namespace net {

enum class Role { Offline, Host, Client };

constexpr uint16_t kDefaultPort = 7788;

struct Hooks {
    std::function<void()> resetWorld;                                   // a client left: back to the offline world
    std::function<void(const std::string& event, const nlohmann::json&)> event; // on_net for scripts
};
void setHooks(Hooks hooks);

// Start a session. "" or an error. join() connects in the background: on_net {event = "joined"} when it is in.
std::string host(World& world, uint16_t port, int maxClients = 7);
std::string join(World& world, const std::string& address, uint16_t port);
void leave(World& world);

// Each simulation step: receive and place remote entities (before), then send (after physics).
void beforeSimulate(World& world, Physics& physics, float dt);
void afterSimulate(World& world, Physics& physics, float dt);
// Paused (no simulation): keep the connection alive and handle messages.
void service(World& world, Physics& physics);
// The engine finished the reset that Hooks::resetWorld asked for (messages held meanwhile are handled next step).
void worldReset();
void shutdown();

Role role();
// The local player's character name: "player" offline and on the host, "player_<n>" on a client.
const std::string& localPlayer();
// net.state(): role, peers with rtt, replicated count, traffic, error.
nlohmann::json state();
// A `status` line, or "" offline.
std::string status();

} // namespace net
} // namespace kairn
