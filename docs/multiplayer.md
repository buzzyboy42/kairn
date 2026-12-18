# Multiplayer

Two or more copies of the engine share one world. One copy **hosts**: it runs the world (people, traffic, police,
missions, the clock) and keeps the save. The others **join**: each brings a player character and shows everything
else as the host has it. The network library is ENet (UDP), and only `engine/net/net.cpp` uses it.

## Starting a session

From the command line:

```bash
tools/run.sh projects/openworld --host                    # host on UDP port 7788
tools/run.sh projects/openworld --port 7778 --join 127.0.0.1   # a second copy on this Mac joins it
tools/run.sh projects/openworld --join 192.168.1.20:7788  # another Mac on the network
```

- `--host [port]` hosts (default port 7788).
- `--join address[:port]` joins.
- `--port N` moves the MCP server, so that two copies on one machine don't clash. Talk to the second copy with
  `python3 tools/mcp_call.py --port 7778 ...`.
- The host must allow incoming UDP on the port. macOS may ask about this the first time.

From a script: `net.host(port?)`, `net.join(address, port?)` and `net.leave()` (see "Scripting" below).

## What happens on join

1. The client says hello, with its protocol version (copies built from different sources refuse each other with a
   message).
2. The host makes a character for the client, named `player_2`, `player_3`, and so on (the lowest free number). It
   copies the host's own player (model, weapons, animation) and places it 2 m to the side.
3. The client receives:
   - Welcome: its player name and the host's environment (time of day, weather).
   - A Spawn for every named character and vehicle: its props, without `brain`, `population` or `traffic`.
4. The client resets to the bare scene (as `play {"reset": true}` does). It then applies the spawns:
   - It makes entities it doesn't have, tagged `NetSpawned`.
   - It takes over the scene entities it already has, such as `player` and `player_car`.
   - Its own character gets `character.player = true`, and the camera follows it.
   - Every other character is `player = false`.
5. While joined, the client runs no population, brains, traffic or pursuits of its own. Those entities come from
   the host.

`net.leave()`, or a host that stops answering, removes everything that came from the host. The client then resets
to its own offline world. The host drops a client's character when the client leaves.

## Ownership

Every replicated entity has one **owner**, the copy that simulates it:

- Each client owns its own character.
- A client owns a car while its character sits in the driver's seat. Getting out hands the car back to the host,
  which carries on with the car's last velocity.
- The host owns everything else.

Wherever an entity is not owned, it has the `Remote` tag:

- Physics doesn't move a remote character; its controller follows the entity.
- A remote car is a kinematic body (no engine, no wheels driven) that follows the entity.
- Brains, input and traffic leave it alone.

When a client gets into the driver's seat, it takes the car at once rather than waiting a round trip. The host
confirms with an Owner message.

## Replication

| What | How | Channel |
|---|---|---|
| Position, rotation, velocity | 20 times a second from the owner. A character's state also carries health, dead, limp and its aim point while aiming | unreliable, packed into packets of about 1100 bytes |
| Spawn / despawn | when the host sees a named character or vehicle appear or go | reliable |
| Seats | when an owned character gets in or out (the host relays a client's) | reliable |
| Car owner | when a car's driver changes | reliable |
| Damage | a hit on a remote entity goes to its owner, who applies it (and relays it if a third copy owns it) | reliable |
| Environment | every 2 s | reliable |

- **Interpolation.** Remote entities are shown 100 ms in the past, between the two states around that time. Past
  the newest state, they carry on along its velocity for up to 250 ms.
- **Clock offset.** Each sender's clock offset is the smallest delay seen, which drifts up slowly.
- **What is skipped.** Seated characters follow their car, and limp ones their ragdoll.
- **Deaths.** Dead and limp states start the same ragdoll on every copy. The limbs themselves are not replicated:
  each copy simulates its own fall.
- **Interest.** The host sends a client only the entities within 350 m of that client's character. Further ones
  keep their last place until they come back into range.

Bandwidth in openworld, with 160 residents and 40 cars and about 55 replicated within range: about 34 KB/s from the
host to each client, and about 1 KB/s back. The network costs under 0.2 ms of main-thread time a frame on each side.

## Game rules

The host runs the game. A project's script decides what that means, with `net.role()`.

- openworld runs the wanted level and missions only when `net.role() ~= "client"`.
- openworld's script uses `PLAYER = net.player()` each frame, so its HUD, falls and respawns follow this copy's own
  character.
- **Saves.** `save.write` refuses on a client: "only the host saves a multiplayer game". The host's saves leave out
  the clients' characters (`NetSpawned`). Loading one on the host keeps the session: the clients' characters are
  placed again beside the host's player.

## Scripting

- `net.host(port?)`: start hosting (default 7788). Raises if the port is taken or a session is already running.
- `net.join(address, port?)`: start joining. It returns at once; `on_net` says when it worked.
- `net.leave()`: end the session (host or client).
- `net.role() -> "offline" | "host" | "client"`.
- `net.player() -> name`: this copy's player character. It is "player" offline, on the host, and on a client until
  its character arrives; then it is "player_2", and so on.
- `net.state() -> {role, player, peers = {{player, rtt}}, replicated, kb_in, kb_out, error?}`: `role` is "joining"
  until the host welcomes this copy. `error` is why the last session ended or failed.
- `function on_net(ev)`: called with `ev.event` set to one of these:
  - `"joined"` (`ev.player`: on the host, the client who joined; on a client, its own name);
  - `"left"` (host: `ev.player` left);
  - `"disconnected"` (client: `ev.reason`);
  - `"error"` (client: the host refused, `ev.message`).

## Checking a session

`status` has a `net` line on both copies, for example:

    net host | player_2 (41 ms) | 57 replicated, 56 owned here | 32.8 KB/s out, 1.0 KB/s in, 0.09 ms

To compare the copies, read the same entity in `run` on each (`world.get("player_2").pos` through each MCP port).
`look` with the same `camera` on both should show the same picture. A copy that has left shows
`net offline | last error: ...` when there was a reason.

## Limits

- **No prediction or correction for clients.** A client simulates its own character and car locally, and the host
  trusts it. This makes it co-op among friends, not a competitive server.
- **Physics props.** Loose boxes and dropped guns are not replicated: each copy simulates its own. Doors and other
  entities that aren't characters or vehicles are not replicated either.
- **Clients' AI.** Pedestrians and police hear and see the host's world. They react to a client's character, which
  is an entity there, but not to sounds that only the client's copy made.
- **Weapon effects.** Muzzle flashes and tracers show only on the copy that fired. Hits, damage and deaths show
  everywhere.
- **Session size.** At most 7 clients. Their names are `player_2` to `player_8`.
- **No NAT traversal.** Over the internet, the host needs a forwarded UDP port or a VPN.
