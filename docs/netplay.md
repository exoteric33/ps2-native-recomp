# Rollback netplay

Rollback netplay connects two native `ps2run` instances through librats peer-to-peer channels. The host is player 1 and the joining peer is player 2. librats selects its UDP or TCP transport and supplies encrypted, authenticated peer connections.
Each peer uses its first locally attached controller; the client’s local controller is mapped to the game’s second controller
port. Inputs are exchanged every video frame with short redundant history packets. When a remote input arrives after it was
predicted, the runtime restores a saved machine snapshot and replays the affected frames with the corrected input.

Configure the native runner with `-DPS2_NETPLAY=ON`. The default build does not fetch librats.
To use an existing checkout, also set `-DFETCHCONTENT_SOURCE_DIR_LIBRATS=/path/to/librats` at
commit `a1c29143a8cd82bb43a3b3067410121cfea207b1` (3.0.8). Use matching builds on both ends.

This experimental mode uses single-threaded software graphics. The runtime takes one in-memory checkpoint
between scheduler turns per window. Each peer waits for all inputs before committing that window. If a
prediction was wrong, it restores the checkpoint and replays through the normal scheduler. If a checkpoint
is unavailable, it waits for the actual input at the frame boundary. Waiting times out after 30 seconds.
Every 50 PAL or 60 NTSC frames the peers compare confirmed CPU, cycle, scratchpad, EE, IOP, GS and sound
memory hashes. A mismatch stops play and logs the affected frame.

## In-game peer-to-peer session browser

When a game is running in its native window, press **F1** (or open the quick menu with the controller Guide button) and select
**Active netplay sessions**. Discovery shares your network address and PeerId on the public DHT and LAN.
It also asks a public STUN server (stun.l.google.com) which address the Internet sees.
Declining the prompt returns to the menu without starting discovery. Hosting a public room requires
approval to advertise after relaunch. The host also sees the connecting PeerId and can accept or decline.
The browser lists responding sessions across
all game serials and PAL/NTSC regions. The list displays each session's game serial, region, advertised title, short PeerId,
rollback window, and availability:

- **JOIN** — the room is waiting for its second player and matches the current game's serial and PAL/NTSC region.
- **FULL** — the host already has a second player. It remains visible as an active session, but the current two-player
  rollback protocol has no additional slot.
- **OTHER** — the room belongs to another game serial or video region. It is visible in the global list but cannot be joined
  from the currently loaded game.

Choose **Host this game** to advertise a waiting session. Once a second player connects, the host updates its advertisement to
**FULL** rather than disappearing from the browser. When the host exits, its advertisements stop and the room expires from
browsers after its short heartbeat timeout. Use **Refresh all discovered sessions** to restart discovery queries. The list
scrolls when more sessions are discovered than fit in the quick menu.

The browser sends both the global session query and a legacy game-specific query so it can also discover waiting rooms from
older builds. New builds return a versioned advert containing their game metadata and waiting/full state. The browser only
allows joining a matching `JOIN` session. Disc serials are detected automatically (for example, `SLUS-20312`); ELF builds
without a recognized disc serial use a sanitized executable name. A machine-state hash is still checked during the netplay
handshake, so a matching serial and region do not guarantee that two patched builds or save states are identical.

Room discovery uses librats' mDNS subsystem on the local network and its BitTorrent Mainline DHT subsystem across the Internet.
No API key, user account, custom matchmaking backend or separately operated lobby server is required. Wide-area discovery needs
ordinary Internet access to bootstrap and is best-effort: a DHT peer mesh is a discovery network, not a central authoritative
catalog of every running game. The browser can only display sessions advertised by peers it has discovered and connected to.
The room list and controller traffic use librats channels, so the selected PeerId is the same authenticated identity used for
the netplay connection.

Selecting Host or Join restarts the runner with the original command-line boot settings. On Linux and macOS the new runner
replaces the old one in-place: the process ID, process group and launcher relationship stay, which is important for Steam and
Steam Deck. On Windows a new process takes over, so a launcher that waits for the old one may think that the game has ended.
Progress that exists only in RAM is lost;
the memory card is flushed before restarting. Start from matching game/content, runtime switches, boot arguments, video region
and initial memory-card contents. A machine-state hash is checked before play starts.

## Starting a session manually

CMake fetches the pinned librats `3.0.8` source release during the first configure (no API token is used); an Internet connection is needed unless the source is already cached. Build the same game runner on both computers. Use the same game build, disc image, boot arguments, video region, patches and
initial memory-card contents. The peers must start from the same point; a loaded save state is supported as long as both copies
are identical. Before play begins, the connection compares a hash of the complete initial machine state and refuses to start
when the hashes differ. The host also provides the shared RTC epoch.

On the host:

```sh
ps2run game.elf --disc game.iso --window --netplay-host --netplay-lobby-advertise --memcard player1.ps2
```

On the connecting computer, the lobby handles this automatically. For a manual connection, `--netplay-connect` accepts either
the host’s 64-character librats PeerId or a directly reachable host name/IP address:

```sh
ps2run game.elf --disc game.iso --window --netplay-connect <HOST_PEER_ID> --memcard player2.ps2
# or, for a direct endpoint:
ps2run game.elf --disc game.iso --window --netplay-connect 203.0.113.10 --memcard player2.ps2
```

A plain `--netplay-host` waits up to 45 seconds for a direct connection without DHT or mDNS.
Add `--netplay-lobby-advertise` to request discovery and wait up to three hours. The host clock
must represent 2000–2099 in Japan time. The default host listening port is `28960`. To choose a different port, pass `--netplay-port` on the host and the corresponding
port on a direct-address client:

```sh
ps2run game.elf --window --netplay-host --netplay-port 30000
ps2run game.elf --window --netplay-connect 203.0.113.10 --netplay-port 30000
```

The host and client negotiate the smaller requested rollback window. The default is eight frames; set a smaller window on either
side to limit the number of frames replayed after a correction.

```sh
ps2run game.elf --window --netplay-host --netplay-rollback 4
ps2run game.elf --window --netplay-connect 203.0.113.10 --netplay-rollback 4
```

The accepted range is 2–8 frames. Both peers should use the same setting for clarity, although the handshake negotiates the
smaller value. The transport supports one connecting peer: the lobby can display many waiting and in-progress sessions, but each individual
session remains limited to two players. A FULL listing is informational and cannot accept another player.
The initial-state check includes the memory-card image. Rollback checkpoints preserve that in-memory image and its dirty status along with serialized SIO2 controller state; speculative card writes are not flushed to disk until the session exits.

## Current limitations

- Run-ahead (`--run-ahead 1` or `2`) cannot be combined with rollback netplay. Disable it before hosting or joining.
- Both peers must run the same game build and content, runtime switches, boot arguments and initial memory-card state, and start
  from matching machine state. The initial and periodic checks do not verify disc contents.
- The host listens on librats UDP and TCP transports on `28960` by default; change this with `--netplay-port`. Clients joining by PeerId use librats DHT/mDNS discovery and do not need the host IP address or a manually configured forwarding rule when peer-to-peer NAT traversal succeeds.
- mDNS room discovery is local-network only; Mainline DHT discovery is used for Internet peers and does not require a project-owned lobby server or API key. DHT discovery is best-effort and does not provide a central, exhaustive catalog; only sessions advertised by currently discovered/connected peers appear. DHT discovery needs Internet access to bootstrap, and NAT traversal is not guaranteed on every router. When peer-to-peer traversal fails, use a VPN or a directly reachable address with the configured listening port forwarded.
- Choosing Host or Join from the quick menu restarts the runner from its original command-line boot configuration. On Linux and macOS `exec` keeps the PID that Steam/Steam Deck tracks; on Windows the PID changes. Progress made only in RAM since boot is not preserved; the memory card is flushed before restart. Both peers still need identical initial state.
- librats uses its Noise-based encrypted and mutually authenticated peer connection by default. This protects the transport from passive interception and unauthenticated peer impersonation; it is not an anti-cheat system, and a peer you willingly connect to can still send malformed or hostile application data.
- A larger window allows more prediction, but replaying a full window can cause a visible hitch.
- Both peers wait for each other's inputs at the end of every window, so a slow connection costs frame rate. Two sessions on one PC with added delay
  reached 57 frames a second at a ping of 60 ms, 43 at 120 ms and 33 at 200 ms (8-frame window, without a game's own work).
- Quick-menu pause/save/load actions, input recording/replay, scripted inputs and scheduled state saves are disabled or rejected
  during netplay. Memory-card writes are held until the session exits so speculative rollback frames do not commit a card image.
- Replay suppresses duplicate audio and clears queued speculative sound. Already presented frames and audio
  cannot be recalled. Remote controller rumble is local to the peer.
- This is emulator-level controller netplay. It does not emulate the PS2 network adapter or enable a game's own online mode.

## Regression tests

The offline rewind test needs no disc, SDL or network. It compares an uninterrupted run against
four-frame rewinds with identical inputs, corrected predictions and a mix of committed and replayed windows.

```sh
cmake --build BUILD_DIR --target ps2snapshottest ps2rollbackstatetest
python3 tests/run_ahead.py BUILD_DIR/ps2snapshottest
BUILD_DIR/ps2rollbackstatetest
```

For a netplay-enabled build, the direct test uses localhost port 38961. It pauses a peer for 0.5 and
1.5 seconds, checks corrected inputs, lets a third party flood the host and verifies that both peers detect a
deliberate mismatch.

```sh
cmake --build BUILD_DIR --target ps2netplaytest ps2lobbytest ps2lobbyuitest
BUILD_DIR/ps2netplaytest --direct
BUILD_DIR/ps2lobbyuitest
```

Running `ps2netplaytest` without `--direct` or running `ps2lobbytest` starts public DHT and LAN discovery.
`ps2netplaytest` checks global room discovery, the transition from waiting to FULL after a peer joins, peer handshake, state verification, input-history exchange and corrected-input replay.
`ps2lobbytest` checks global session listing, PeerId metadata, compatible/incompatible game-ID and PAL/NTSC classification, and host cancellation.
`ps2lobbyuitest` checks JOIN/FULL/OTHER selection behavior and scrolling through longer session lists.
`ps2rollbackstatetest` checks that restoring a rollback checkpoint restores the memory-card image/dirty status and controller pressure values.
