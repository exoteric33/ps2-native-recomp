# Multitap

A game can use four controllers on one multitap. It is off by default, because most games do not ask for one. A game opts in
with a line in its `switches.txt`:

```
PS2_MULTITAP=1
```

`switches.txt` sits in the game's folder, next to `keys.ini` and the quick saves. The runner reads it once at start, before
anything runs, so restart the game after changing the line. Without the line nothing changes: the runner has the console's two
controller ports, the same pads are read, and a recording or replay is the same file it was before.

## What the game sees

The multitap is in the first controller port and has four slots. The runtime answers the protocol on both SIO2 ports, because a
game reaches the multitap through the port's memory card side (SEND3 ports 2 and 3):

- support check, `0x12` for pads and `0x13` for cards: `FF 80 5A 04 00 5A`
- slot select, `0x21` for pads and `0x22` for cards: `FF 80 5A 00 00 <slot> 5A`, with `<slot>` 0 to 3
- a slot outside 0 to 3: `FF 66`, and the slot that was selected stays selected

The selected pad slot is kept per controller port, and the pad commands that follow it use that slot. The card slot is
remembered too, but see the card note below. The bytes are the console's behavior, checked against PCSX2; the implementation
here is this project's.

## Controllers

The host's first four controllers fill the slots of the first port:

| host controller | the game reads it as |
| --- | --- |
| 1 | first port, slot 1 |
| 2 | first port, slot 2, and the second port's own pad |
| 3 | first port, slot 3 |
| 4 | first port, slot 4 |

The keyboard still drives the first port's slot 1. Controller 2 also answers the second port's own pad, so a game without a
multitap keeps the usual two-player set-up. Slots 2 to 4 of the second port stay empty: there is no second multitap yet.

`--press` takes a host pad in front of the usual press: `--press p4:1200:cross:60` presses Cross on host pad 4. Without the
prefix the press is for pad 1.

The quick menu's Select, then Start still works from any of the four controllers. While the menu is open the game gets nothing,
as before.

## Memory cards

The runtime keeps one card file, and every card slot the multitap selects reads and writes that same file. A game that expects a
separate card in each slot therefore sees the same card in all of them. That is enough for a game that only wants the extra
controllers, and it is the limitation until a game needs more.

## Save states and replays

The save state version is 12. A state from version 11, or any older version, loads with the two pads it had; slots 3 and 4 are
empty until the host fills them. A state made with `PS2_MULTITAP=1` keeps the selected slot of each port.

A recording made with the switch on has `p3` and `p4` lines for the extra pads; replay it with the switch on. With the switch
off, recordings have the same `p1` and `p2` lines as before, so existing files replay unchanged.

## Testing

```
ninja -C build/native-<game> ps2padtest
PS2_PAD_NO_HARDWARE=1 SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy build/native-<game>/ps2padtest
```

`ps2padtest` covers both sides. Without the switch it checks that neither port answers as a multitap and that the host still has
two pads. It then turns `PS2_MULTITAP` on and checks the support replies on both ports, each slot reading its own virtual
controller, the out-of-range select, and the second port staying separate.
