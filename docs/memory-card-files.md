# Read files from a memory card image

The runtime can read files from a memory card image by itself, through the card's own file system, without a game's card driver.
This is for the places where something starts from a card before any card driver runs, such as a program or an IOP reboot image
kept on a card. Games still reach their cards the usual way: their card driver talks to the card through SIO2 and the runtime
answers it page by page (`runtime/src/iop/sio2.cpp`).

```cpp
#include "iop/mcfs.hpp"

const ps2::iop::mcfs::Card card(image.data(), image.size());  // the bytes stay where they are and must not change meanwhile
std::vector<std::uint8_t> bytes;
std::string why;
if (!card.read("BOOT/PROG.ELF", bytes, why)) std::fprintf(stderr, "[mc] %s\n", why.c_str());
```

`Card` takes an image with the 16 spare bytes after each 512-byte page (a `.ps2` file, 8650752 bytes for an 8 MB card) or the
data pages alone (8388608 bytes). The superblock's geometry and the image's size say which; any other size is refused. It reads
only: the superblock, the FAT through the indirect FAT, the cluster chains of folders and files, and the 512-byte folder entries.
The spare bytes are not looked at: the card loader checks the ECC of every page when it loads the card file.

- `read(path, bytes, why)` gives a file's bytes. `list(path, entries, why)` gives a folder's existing entries in their order
  on the card, without `.` and `..`. `find(path, entry, why)` gives one entry: its name, mode, length (bytes, or entries for a
  folder) and first cluster.
- Paths use `/` between names, as on the console, with or without a leading `/`. Empty names and `.` are skipped and `..` goes
  up a folder (the top folder's parent is itself). Names compare exactly: a card's names are case-sensitive.
- Deleted entries (without the "exists" mode bit) are passed over.
- The entry count of the top folder is in its `.` entry; the count of any other folder is in its entry in the parent, as
  consoles write it.

Damage is refused with a message in words, never by reading past the image: a card that is not formatted, a superblock whose
sizes or areas do not fit, an indirect FAT or FAT cluster outside the table area, a chain that reaches a free cluster or a cluster
past the last one, comes back to a cluster it used, or ends before the file's length, and a folder that does not start with `.`
and `..` or claims more entries than the card holds. A message reads like
`file /BOOT/PROG.ELF: its chain uses cluster 12, which the FAT marks free`.
Damage to one file or folder leaves the others readable. Damage the whole card shares, such as a broken top folder or FAT, makes
the `Card` refuse every call; `problem()` then says why.

The rules follow mymc (public domain) and the checks of `scripts/mcformat.py check`; the sources are named in
`runtime/src/iop/mcfs.cpp`.

## Making test cards

`scripts/mcformat.py` puts files and folders on the card it makes:

```sh
python3 scripts/mcformat.py card.ps2 --put BOOT/PROG.ELF=prog.elf --put BOOT/DATA.BIN=data.bin --folder SAVES
```

Each `--put CARDPATH=FILE` copies a file of this computer to that path on the card, and each `--folder CARDPATH` makes an empty
folder. The folders a path names are made when they are not there yet, and everything is done in the order given. Entries and
clusters are made the way mymc makes them from an empty card (lowest free cluster first, files with mode `0x8417`, folders
`0x8427`), and the card passes `mcformat.py check`. Names are 1 to 31 printable ASCII characters, without `?` and `*`. A name
that cannot be used, a path through a file, a path that is there already, or more data than the card holds is refused, and no
card file is written. `--date` makes the entries' dates, and so the whole file, the same on every run.

## Disc-free checks

```sh
ninja -C build/ci ps2cardfilestest
build/ci/ps2cardfilestest
python3 tests/card_files.py --cardtest build/ci/ps2cardfilestest
```

The first test builds standard cards in memory: files from 0 to 70000 bytes, chains that run backwards, folders in folders, a
top folder spread over 8 clusters, and deleted entries. It reads them from both image layouts, then spoils one thing at a time
and checks the message. The second makes cards with `mcformat.py --put/--folder` and reads every file back byte for byte with
the runtime's reader (`ps2cardfilestest CARD read PATH OUT`, `ps2cardfilestest CARD list PATH`). The cards include one filled to
its last cluster and one whose FAT was spoiled afterwards; it also checks entry fields against mymc's layout and the paths
`mcformat.py` refuses. Both tests use no game data and run in the Linux and macOS CI job.
