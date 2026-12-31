# Netplay

Netplay connects two native `ps2run` instances through librats peer-to-peer channels. The host is player 1 and the joining peer is player 2. librats selects its UDP or TCP transport and supplies encrypted, authenticated peer connections.
Each peer uses its first locally attached controller; the client’s local controller is mapped to the game’s second controller
port. Both computers run the whole game and send each other only the controllers' state, once every video frame.

There are two ways to deal with the time this takes. Both players need the same one.

- **Delayed buttons (the default, `--netplay-delay auto`).** A button counts a few frames after it was pressed, for both players, so the
  other player's is there in time. Nothing is guessed and nothing is played twice: the graphics card draws, in any resolution, and the game
  keeps its threads, as in a game alone. `auto` measures the connection at the start and takes 2 to 8 frames (33 to 133 ms); a number from
  1 to 8 sets it by hand. The two players may have different numbers.
- **Rollback (`--netplay-rollback 2..8`).** Your own button counts at once. The other player's is guessed, and when it turns out different the
  game goes back and plays the frames again. This needs the slow drawing by the processor, see below.

Configure the native runner with `-DPS2_NETPLAY=ON`. The default build does not fetch librats.
To use an existing checkout, also set `-DFETCHCONTENT_SOURCE_DIR_LIBRATS=/path/to/librats` at
commit `a1c29143a8cd82bb43a3b3067410121cfea207b1` (3.0.8). Use matching builds on both ends.

## Rollback

**It is far too slow for real play so far.** Rollback uses single-threaded software graphics. On a Ryzen 7 5800X eight games
ran at 1.3 to 8.3 frames a second with exactly that (Silent Hill 2 8.3, Ichinen 6.0, GTA III 4.3, Resident Evil 4 2.8, Tekken 5 1.9, God of War II
and Shadow of the Colossus 1.4, God of War 1.3; 40 frames from a save state, without a second player, other programs were running).

The runtime takes one in-memory checkpoint between scheduler turns per window. Each peer waits for all inputs before committing that window. If a
prediction was wrong, it restores the checkpoint and replays through the normal scheduler. If a checkpoint
is unavailable, it waits for the actual input at the frame boundary. Waiting times out after 30 seconds.
Every 50 PAL or 60 NTSC frames the peers compare both machines, see *What is compared*.

## The list of open games

When a game is running in its native window, press **F1** (or open the quick menu with the controller Guide button) and select
**Active netplay sessions**. The page shows the open games of a small server of this project (`server/lobby/`) and those on the
local network in one list, each once. Everything on it works with a controller alone (Steam Deck).

**Who learns an address:** looking at the list shows yours to nobody but that server, and the list itself holds none. Whoever joins a game and its host get
each other's at that moment. Host and Join ask before the game starts again. A hosted game has a new PeerId every time, so nobody can follow a player through the
list; the joining player keeps the stored one, because the host refuses a player whose game differs for half a minute (*Who gets in*) and has to know them again.

Each row has the game's name, PAL or NTSC, how long it has waited, and what can be done:

- **Join** - the same game and region, waiting for its second player.
- **Another version** - the same game, but the two programs were built from different versions of this project: both players have to update and build again.
- **Another game** - another disc or region. Start that game to join it.
- **Full** - two players are in it already, or the host is comparing its game with one (known only for games on the local network and the DHT).

A name is shown in plain letters; one in Japanese gives way to the disc's number, because the menu's font has no other letters.

**Host this game** puts the game into the list and waits for up to three hours. The room leaves the list when the two play or the host gives up, and within
40 seconds when the program disappears. **The host is not asked about each player: whoever finds the room may join, and the first one whose game starts the same is player 2.** Nobody else
is let in after that. A player whose game does not start the same is sent away and the host goes on waiting. While the host waits, the window says so, and when a session
cannot start or ends, it shows the reason until a button is pressed (at most 30 seconds).

**How the two get to each other:** each asks a STUN server (stun.cloudflare.com, else stun.l.google.com) over the socket the game uses afterwards which port the Internet sees, and tells
the list. When somebody joins, both dial the other one's address at the same moment for ten seconds, so that both routers let them through. The joining game asks once more after
8 seconds and gives up after 20, with a sentence that names the way by address: some routers use a new port for every destination, and then this cannot work. Two players in
one home find each other over the local network (mDNS), which is searched at the same time.

**Without the server** (no internet, the day's limit of the free plan, no `curl` program on the PC) the page keeps what it shows, says why in the line below, and offers
**Search the old way**: librats' Mainline DHT, a public network where others can see your IP address. It asks first, and it is slower and does not find every game. A waiting host is asked the same once.
Nothing touches the DHT otherwise. Builds from before 2026-12-29 know only the DHT and the local network: across the Internet they do not see the games in the list, nor are they seen.

Joining and hosting restart the runner with the original command-line boot settings. On Linux and macOS the new runner
replaces the old one in-place: the process ID, process group and launcher relationship stay, which is important for Steam and
Steam Deck. On Windows a new process takes over, so a launcher that waits for the old one may think that the game has ended.
Progress that exists only in RAM is lost;
the memory card is flushed before restarting. Start from matching game/content, runtime switches, boot arguments and video region;
the memory card is the host's. A machine-state hash is checked before play starts, so a matching disc number and version do not guarantee that two patched builds or save states are identical.

The requests go through the system's own `curl` (`host/lobby_list.cpp`), started without a window and without a shell, each in a thread of its own: neither the window nor
the end of the game waits for one. For tests: `PS2_LOBBY_SERVER` (another server, `http://` only on 127.0.0.1; `0` turns the list off), `PS2_NETPLAY_STUN` (`address:port`, `0` for none),
`PS2_NETPLAY_DHT=0` and `PS2_NETPLAY_LAN=0`.

## What is compared

Every comparison is a list of named parts with a hash each, not one number, so that a difference has a name.

**At the start**, before the first frame, in this order. The first part that differs is the one the joining player reads about; the host's log names it too.

| Part | What it is | The message says |
|---|---|---|
| `build` | the version of this project the game was built from (not compared when one side does not know it) | update and build again on both PCs |
| `game` | the game's program file | both need the same version of the game |
| `region` | PAL or NTSC | both need the same |
| `patches` | every line of the patch files | choose the same patches and build again |
| `wide`, `language`, `renderer`, `multitap`, `mics`, `speed`, `pace` | the settings that change what the game does or sees | choose the same on both PCs |
| `switches` | the lines of switches.txt that change the console's timing | use the same lines on both PCs |
| `code` | which addresses the build has code for | nothing at the start: a line in the log, and a reason if the games part |
| `scale` | the resolution | the same |
| `start` | from the beginning or from a save state, and its frame | start both from the same place |
| `card` | the memory card image, or that there is none; both have the host's by then (*The host's memory card for both*) | join again, and report it with both logs |
| `memory` | the main memory | the same disc, the same patches, build again |
| `ee`, `scratch`, `eekern`, `eehw`, `dmac`, `vif`, `vu`, `ipu`, `gs`, `gif`, `iop`, `iopmem`, `iopkern`, ..., `sound`, `sif` | the machine, by the sections of a save state | "The two games do not start the same (`<part>`)": not a setting, so please report it with both logs |
| `picture` | the graphics memory | nothing: a line in the log |

Both logs have the whole list, one line a part (`[netplay] start card     0123456789abcdef`), so two players' logs can be laid side by side, and before it a line with the settings in words (`[netplay] this game: NTSC,
widescreen off, ...`). What differs is on lines of its own (`[netplay] different: ...`).

**While playing**, every 50 PAL or 60 NTSC frames:

| Part | Delayed buttons | Rollback |
|---|---|---|
| `memory` main memory | ends (a part of it every frame, all of it in 64 frames) | ends (all of it) |
| `regs`, `clock`, `scratch` main processor, time, scratchpad | ends (every frame counts; the program counter is not in it, it holds old addresses inside a frame) | ends |
| `iopmem` the second processor's memory | log | ends |
| `sound` sound memory | log | log |
| `picture` graphics memory | not looked at: it lies in the graphics card | log |

"Ends": *The two games are no longer the same (found at frame 720 in the main memory). Please start again together.* Everything that differed at that moment is in the message, and the log has both hashes. "Log": one line
for each part in a session, and the game goes on, because a game cannot read sound or graphics memory where it is: it copies it into a main memory first, and that is compared.

**When the games part and `code` or `scale` was different at the start**, both players read one more line for each, `code` first (`netplay_parted_message` in `host/netplay.cpp`):

- *Possible reason: the two builds of the game are not alike. On both PCs, delete entries.txt and the folders overlays and programs in the game's folder (under games), then build the game again with the same version (not "Make it faster"). Your saves stay.*
- *Possible reason: the two games run at different resolutions. Set the same one on both PCs, best 1x.*

**Why two builds of one version differ.** A game folder keeps what was learned about the game's code: `entries.txt` (addresses reached through pointers), `overlays/` (code the game wrote over other code)
and `programs/` (programs the game started), filled by the testing runs of a build and by every play with live translation. The next build uses all three. The testing runs have fixed button presses, a fixed number
of frames and an empty memory card, so two PCs that start without these folders' content should get the same list (from reading `scripts/port.sh`, not tried). Not certain: the testing run takes the PC's clock and graphics
card, and a game could take another path because of them. `vu1/`, `vu0/` and the live translation's cache (`ee-live/`) do not change the `code` part. Saves and save states lie elsewhere.

**Two graphics cards.** With delayed buttons the graphics memory was never part of the comparison, so two cards or resolutions do not end a session by themselves. But a game that copies its own picture into the main memory gets
the bytes its card made: they can differ between two cards or two resolutions, and then the two games really have different memory and the session ends with "in the main memory". For such a game, use the same
resolution on both sides, best 1x. The speed of the PC no longer matters there: in a session such a read waits for the finished picture (`read_image` in `runtime/src/gs/gs.cpp`), which costs frame rate in these games.

**Windows and Linux.** From reading the code nothing in the list should differ for the same game and version: sizes are written with 64 bits, tables are kept in order, the gaps inside the structures are filled or zero, no path,
PC clock or time zone goes in (the host's clock is sent to the other player), and a new card is empty without a date. Nobody has laid the two lists side by side yet.
While playing, films and Arm processors (a Mac) are the places left where rounding can differ.

**Another version of this project.** The packets are version 6. A player with version 5 or older who asks to join is told "The two games do not start the same. Both players need the same build of the game, ..."; one with version 6 who asks a
host with an older version gets no answer from it and reads after 45 seconds that both have to update.

## The host's memory card for both

Since protocol 6 (2026-12-31) **the host's memory card counts for both players.** Nobody has to copy a card file any more, and a joining player without a card can play too. When the host has no card, neither game has one.

**What the players read.** The host, in the question behind *Host this game*: "Player 2 plays with your memory card and gets a copy of it. What you both save is kept on your PC only." The joining player, behind *Join*:
"You both play with the host's memory card. Your own card is not changed; nothing of this session is saved on your PC." While it is sent, the windows say "Sending your memory card to player 2: 40%" and "Getting the
host's memory card: 40%", in steps of ten. Player 2 sees and can load all of the host's saves, and gets the whole card over the network: a changed program could keep it.

**What is sent** (`netplay_pack_card` in `host/netplay.cpp`): the pages of the card that are in use, 528 bytes each (with their 16 spare bytes, because a damaged card must arrive as it is), then 2,048 bytes with one bit for each of the
16,384 pages: in use or empty. A new, formatted card is 37 KB (measured), one with 1 MB of saves about 1 MB, a full one 8.65 MB. At 5 Mbit/s that is about 2 seconds for 1 MB and 14 to 15 seconds for a full card (calculated).

**How:** after the hello is accepted and before the comparison, for each player who comes. The host announces the size and the hash of the whole image (`kCard`), sends pieces of at most 1,024 bytes with a number (`kCardPiece`), and the
joining player says how many are there without a gap (`kCardAck`). At most 256 pieces are on their way; after 3 seconds without an answer the host sends on from the last known one. Pieces may come in any order and twice.
15 seconds without a new piece end it, on both sides, and 5 minutes altogether (a full card at 240 kbit/s; a slower line could not play). The 15 seconds of the comparison begin only after it.

**What the joining player's program believes of it** (`NetplayCardIn`): nothing. A size no card has, a wrong hash, a list of pages that does not fit the size, a missing piece: the session ends with "The host's memory card did not arrive whole.
Please join again." Only messages of the player it talks to count, there is one buffer of a card's size and never a second, and no name or path comes over the network. What is *on* the card is not judged: the game's own card driver
checks it, as on a console. Our code around it (`memory_card` in `sio2.cpp`, `card_problem`, and `mcfs.cpp`, which no part of the runner uses at the moment) is tested with random and damaged images.

**Why nothing reaches the joining player's card file** (`Card::borrowed` in `runtime/src/iop/sio2.cpp`): the runner knows that it joins before the machine starts, so its own card file is never opened at all. No lock file is made, a
"<card>.tmp" that an earlier run left stays where it is, and the program does not even hold the name of a file it could write. The timer, the end of the run and the crash handler ask the flag as well, and everything that
keeps a copy of a card (F9 reports, quick saves, recordings) gets none. The host's file is written as always.

If the comparison finds another `card` after all, that is a fault of ours, and the message asks for both logs. The runner has one memory card (slot 1); slot 2 is always empty.

## Who gets in

The same rule for a public room and for `--netplay-host` joined by address: **the host waits until a player with the same game has come, for its whole
time (three hours with `--netplay-lobby-advertise`, else 45 seconds), counted from the start and not from the last player.** Only a comparison that has begun may end after it.

- One player at a time is compared. Others who come meanwhile ask again by themselves for 45 seconds and get their turn if the first one is sent away.
- **The machine differs** (another build or setting): the player is told what differs (*What is compared*) and their program ends. The same player is refused for the next 30
  seconds with the same reason and without comparing: nobody ends a game, changes a setting and joins again faster than that, so who comes sooner brings the same game.
- **The player says hello and then nothing**, or not everything within 15 seconds (while the memory card is sent: no new piece for 15 seconds): sent away, refused for 30 seconds.
- **The player closes the game or the connection is lost** before the game starts: the host knows at once. This player may come back after 5 seconds.
- The next player finds the session as the first one did: the host's machine has not run, the clock value stays, and the window of frames, the measured delay, the
  buttons and the numbering start afresh.
- The host's window says "Waiting for player 2" the whole time and goes on answering. The log has one line for each player who did not get in (at most
  200 in one session). While it waits the host keeps one hello of each connected player and nothing else, at most 64 connections, and remembers at most 64 refused players.
- When the time is over, the message also says why the last player did not get in.
- A player is known by the PeerId, which belongs to the player's netplay folder. Somebody who makes a new one every time is compared every time.

Once the game runs none of this counts: when the other player leaves then, the session ends and says so.

## Starting a session manually

CMake fetches the pinned librats `3.0.8` source release during the first configure (no API token is used); an Internet connection is needed unless the source is already cached. Build the same game runner on both computers. Use the same game build, disc image, boot arguments, video region and
patches. The peers must start from the same point; a loaded save state is supported as long as both copies
are identical. Before play begins, the connection compares the settings, the memory card and the complete initial machine, and sends the joining player away
when they differ (*What is compared*, *Who gets in*). The host also provides the shared RTC epoch.

On the host:

```sh
ps2run game.elf --disc game.iso --window --netplay-host --netplay-lobby-advertise --memcard player1.ps2
```

On the connecting computer, the menu does this by itself. For a manual connection, `--netplay-connect` accepts the
host’s 64-character librats PeerId together with its room in the list (`--netplay-room`), a PeerId alone (then it is searched on the local network and the DHT), or a directly reachable host name/IP address:

```sh
ps2run game.elf --disc game.iso --window --netplay-connect <HOST_PEER_ID> --netplay-room <ROOM> --memcard player2.ps2
# or, for a direct endpoint:
ps2run game.elf --disc game.iso --window --netplay-connect 203.0.113.10 --memcard player2.ps2
```

A plain `--netplay-host` waits up to 45 seconds for a direct connection without DHT or mDNS.
Add `--netplay-lobby-advertise` to put the game into the list and wait up to three hours (`--netplay-dht`: also on the public DHT when the list does not answer, without a question). Then too the first player who comes is let in without a question.
A runner built without a window can host and join as well (leave out `--window`); it has nobody to ask, so it writes the notice about your IP address into the log. The host clock
must represent 2000–2099 in Japan time. The default host listening port is `28960`. To choose a different port, pass `--netplay-port` on the host and the corresponding
port on a direct-address client:

```sh
ps2run game.elf --window --netplay-host --netplay-port 30000
ps2run game.elf --window --netplay-connect 203.0.113.10 --netplay-port 30000
```

With rollback the host and client negotiate the smaller requested window; set a smaller window on either side to limit the number of
frames replayed after a correction.

```sh
ps2run game.elf --window --netplay-host --netplay-rollback 4
ps2run game.elf --window --netplay-connect 203.0.113.10 --netplay-rollback 4
```

The accepted range is 2–8 frames. Both peers should use the same setting for clarity, although the handshake negotiates the
smaller value. The transport supports one connecting peer: the lobby can display many waiting and in-progress sessions, but each individual
session remains limited to two players. A FULL listing is informational and cannot accept another player.
The joining player's `--memcard` file only says where its logs go; it is not opened. Rollback checkpoints preserve that in-memory image and its dirty status along with serialized SIO2 controller state; speculative card writes are not flushed to disk until the session exits.

## Current limitations

- Run-ahead (`--run-ahead 1` or `2`) cannot be combined with rollback netplay. Disable it before hosting or joining.
- Both peers must run the same game build and content, runtime switches and boot arguments, and start
  from matching machine state. The initial and periodic checks do not verify disc contents.
- The host listens on librats UDP and TCP transports on `28960` by default; change this with `--netplay-port`. Players who join through the list need neither the host IP address nor a forwarding rule when both routers let them through.
- The way through two routers is not guaranteed. When it fails, use a VPN or a directly reachable address with the configured listening port forwarded. The list works over IPv4 only.
- Choosing Host or Join from the quick menu restarts the runner from its original command-line boot configuration. On Linux and macOS `exec` keeps the PID that Steam/Steam Deck tracks; on Windows the PID changes. Progress made only in RAM since boot is not preserved; the memory card is flushed before restart. Both peers still need identical initial state.
- librats uses its Noise-based encrypted and mutually authenticated peer connection by default. This protects the transport from passive interception and unauthenticated peer impersonation; it is not an anti-cheat system, and a peer you willingly connect to can still send malformed or hostile application data.
- Rollback: a larger window allows more prediction, but replaying a full window can cause a visible hitch.
- Rollback: both peers wait for each other's inputs at the end of every window, so a slow connection costs frame rate. Two sessions on one PC with added delay
  reached 57 frames a second at a ping of 60 ms, 43 at 120 ms and 33 at 200 ms (8-frame window, without a game: with one the drawing is what limits it, see above).
- Delayed buttons: the same two sessions held 59.5 frames a second at a ping of 200 ms. A connection slower than 8 frames (about 230 ms ping)
  makes both games wait.
- Both players need the same renderer (`PS2_GS`): the check at the start refuses two different ones.
- Delayed buttons with a graphics card: a game that reads its own picture back can get other bytes on another graphics card, or at another resolution. The two games then
  part, and netplay ends with a message (*What is compared*).
- Two copies of God of War II on one PC, 1,200 frames of a fight with both controllers in use: full speed with 0, 30 and 80 ms put in one way
  (buttons 2, 3 and 6 frames later), and the same memory on both sides at the end.
- Quick-menu pause/save/load actions, input recording/replay, scripted inputs and scheduled state saves are disabled or rejected
  during netplay. With rollback, memory-card writes are held until the session exits so speculative frames do not commit a card image.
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

For a netplay-enabled build, `ps2netplaytest --parts` checks the comparison and its words without a network, and `--why` (port 38969) lets players in or sends them away for one part each: another setting, another
version of the project, an older protocol, only another graphics memory. `--card` (ports 38980 to 38986, 20 seconds) sends the memory card: whole and
empty ones, a third party that talks in between, and hosts that announce one card and send another. All are part of the direct test, which uses the localhost ports 38961 to 38986. It pauses a peer for 0.5 and
1.5 seconds, checks corrected inputs, lets a third party flood the host and verifies that both peers detect a
deliberate mismatch. Its last part (alone: `--next`, about 35 seconds) sends one host a wrong player twice, one who leaves, one who vanishes, one who says hello and then nothing, a crowd of messages and then
a right player, with delay and with rollback.

```sh
cmake --build BUILD_DIR --target ps2netplaytest ps2lobbytest ps2lobbyuitest
BUILD_DIR/ps2netplaytest --direct
BUILD_DIR/ps2lobbyuitest
```

Through the list of open games (about a minute, nothing leaves the PC; a small server and a STUN answerer in Python are part of it):

```sh
cmake --build BUILD_DIR --target ps2lobbylisttest ps2netplaytest
python3 tests/lobby_client.py BUILD_DIR
sudo python3 tests/lobby_routers.py BUILD_DIR/ps2netplaytest    # Linux: two players behind a router each, in network namespaces
```

On Linux `tests/netplay_host.py` plays the way to *Host this game* with a virtual controller: the menu, the questions, the restart, a second
copy that joins. It wants a network without a way out, shows no window, and takes a normal runner or a packed game:

```sh
unshare -rn python3 tests/netplay_host.py /tmp/run --frames 1200 -- BUILD_DIR/ps2run game.elf --disc game.iso --window
```

`ps2borrowedcardtest` checks without a network that nothing of a session reaches the joining player's files, and lets random card commands loose on random and damaged card images (best in a build with
`-fsanitize=address`).

Two copies on one PC, same and different on purpose (two cards, no card, player 2 ended hard, a lost connection, widescreen, a timing switch, 2x, another build), about 25 minutes:

```
unshare -rn sh -c "ip link set lo up; python3 tests/netplay_pair.py /tmp/pair -- BUILD_DIR/ps2run game.elf --disc game.iso"
```

Running `ps2netplaytest` without `--direct` or running `ps2lobbytest` starts public DHT and LAN discovery.
`ps2netplaytest` checks global room discovery, the transition from waiting to FULL after a peer joins and back when that peer is sent away, peer handshake, state verification, input-history exchange and corrected-input replay.
`ps2lobbytest` checks global session listing, PeerId metadata, compatible/incompatible game-ID and PAL/NTSC classification, and host cancellation.
`ps2lobbyuitest` checks the page: what can be joined, that the highlight stays on its game when the list changes, scrolling, the mouse, and every size of window (with a folder as argument it saves pictures).
`ps2rollbackstatetest` checks that restoring a rollback checkpoint restores the memory-card image/dirty status and controller pressure values.
