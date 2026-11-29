"""No game data: memory cards made by scripts/mcformat.py (--put, --folder) and read back by the runtime's card reader
(runtime/src/iop/mcfs.cpp, through the command line of tests/card_files.cpp). Every file must come back byte for byte and every
folder must list its entries in the order they were made, from the card file with its spare bytes and from the same card without
them, and mcformat.py check must find each card fine. Also checked: a card filled to its last cluster, the paths and names
mcformat.py refuses (writing nothing), and a FAT entry spoiled after the card was made, which both readers report.

    python3 tests/card_files.py --cardtest build/ci/ps2cardfilestest     prints "card files (mcformat.py): 0 failed (N checks)"

The test program is built by `ninja -C build/ci ps2cardfilestest`.
"""
import argparse
import contextlib
import io
import os
import random
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
import mcformat as mc  # noqa: E402

MCFORMAT = os.path.join(HERE, '..', 'scripts', 'mcformat.py')
WHEN = time.strptime('2026-01-02 03:04:05', '%Y-%m-%d %H:%M:%S')
failed = 0
checks = 0


def check(ok, message):
    global failed, checks
    checks += 1
    if not ok:
        failed += 1
        print('FAIL: ' + message, file=sys.stderr)


def without_spare(card):
    """The same card without the 16 spare bytes after each page (a dump of the data area only)."""
    return b''.join(card[at:at + mc.PAGE_SIZE] for at in range(0, len(card), mc.RAW_PAGE))


def checker_says(path):
    """mcformat.py check on a card file: (exit code, what it printed)."""
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = mc.check_card(path)
    return code, out.getvalue()


def expected_listings(items):
    """What the reader must list for each folder of a card made from `items`: entries in the order they were made, the folders a
    path names made when first needed (as mcformat.py does), "folder <entries> <name>" or "file <bytes> <name>" per line."""
    names, kinds, sizes = {'/': []}, {}, {}
    for item in items:
        parts = [name for name in item[1].split('/') if name]
        folder = '/'
        for i, name in enumerate(parts):
            path = folder.rstrip('/') + '/' + name
            if path not in kinds:
                kinds[path] = 'file' if i == len(parts) - 1 and item[0] == 'file' else 'folder'
                names[folder].append(name)
                if kinds[path] == 'folder':
                    names[path] = []
                else:
                    sizes[path] = len(item[2])
            folder = path
    listings = {}
    for folder, inside in names.items():
        listings[folder] = []
        for name in inside:
            path = folder.rstrip('/') + '/' + name
            if kinds[path] == 'folder':
                listings[folder].append('folder %d %s' % (len(names[path]) + 2, name))
            else:
                listings[folder].append('file %d %s' % (sizes[path], name))
    return listings


class Reader:
    """The runtime's reader on one card file, through the test program's command line."""

    def __init__(self, tool, card_path, tmp):
        self.tool, self.card_path, self.out = tool, card_path, os.path.join(tmp, 'read.bin')

    def read(self, path):
        if os.path.exists(self.out):
            os.remove(self.out)
        r = subprocess.run([self.tool, self.card_path, 'read', path, self.out], capture_output=True, text=True)
        if r.returncode:
            return r.returncode, None, r.stderr.strip()
        with open(self.out, 'rb') as f:
            return 0, f.read(), ''

    def list(self, path):
        r = subprocess.run([self.tool, self.card_path, 'list', path], capture_output=True, text=True)
        return r.returncode, r.stdout.splitlines(), r.stderr.strip()


def write(path, data):
    with open(path, 'wb') as f:
        f.write(data)


def rich_card(tool, tmp):
    """Files of many sizes, folders in folders, a folder of eleven entries whose clusters lie between other files' clusters, an
    empty folder, a 31-character name, a name with a space, and a --folder for a folder that is there already."""
    rnd = random.Random(7)
    items = []
    for i, size in enumerate((0, 1, 511, 512, 1023, 1024, 1025, 4096, 70000, 300000)):
        items.append(('file', 'S%d' % i, rnd.randbytes(size)))
    items.append(('file', 'BOOT/PROG.ELF', rnd.randbytes(3000)))
    items.append(('folder', 'EMPTY'))
    for i in range(9):
        items.append(('file', 'MANY/F%d' % i, rnd.randbytes(1500 + i)))
        items.append(('file', '/TOP%d' % i, rnd.randbytes(700)))
    items.append(('file', 'BOOT/SUB/DEEP.BIN', rnd.randbytes(9000)))
    items.append(('file', 'N' * 31, rnd.randbytes(10)))
    items.append(('file', 'a b.txt', b'hello'))
    items.append(('folder', 'BOOT/SUB'))
    summary = {}
    card = mc.make_card(WHEN, (), items, summary)
    check(summary['files'] == 32 and summary['folders'] == 4, 'the summary counts 32 files and 4 folders: %r' % summary)
    listings = expected_listings(items)
    for layout, data in (('528-byte pages', card), ('512-byte pages', without_spare(card))):
        path = os.path.join(tmp, 'rich_%d.ps2' % len(data))
        write(path, data)
        reader = Reader(tool, path, tmp)
        for item in items:
            if item[0] != 'file':
                continue
            code, back, why = reader.read(item[1])
            check(code == 0 and back == item[2], '%s (%d bytes) reads back from the %s: %s' % (item[1], len(item[2]), layout, why))
        for folder, lines in listings.items():
            code, listed, why = reader.list(folder)
            check(code == 0 and listed == lines, '%s lists %r from the %s, not %r %s' % (folder, lines, layout, listed, why))
        code, back, why = reader.read('BOOT/SUB/../PROG.ELF')
        check(code == 0 and back == items[10][2], 'a path through .. on the %s: %s' % (layout, why))
    path = os.path.join(tmp, 'rich_%d.ps2' % len(card))
    code, said = checker_says(path)
    check(code == 0 and 'RESULT: fine' in said, 'mcformat.py check finds the card fine:\n' + said)
    check('5 directories, 32 files' in said, 'mcformat.py check counts the folders and files:\n' + said)
    check(len(listings['/MANY']) == 9 and 'root directory chain of 13 cluster(s)' in said,
          'MANY holds nine files, and the top folder (25 entries) spreads over 13 clusters')


def full_card(tool, tmp):
    """A file that takes every cluster the top folder leaves: the top folder's third entry takes cluster 1, so 8133 are left."""
    rnd = random.Random(8)
    room = (mc.layout()['alloc_end'] - 2) * mc.CLUSTER_SIZE
    data = rnd.randbytes(room)
    summary = {}
    card = mc.make_card(WHEN, (), [('file', 'FULL', data)], summary)
    check(summary['clusters'] == mc.layout()['alloc_end'], 'every allocatable cluster is in use: %r' % summary)
    path = os.path.join(tmp, 'full.ps2')
    write(path, card)
    code, back, why = Reader(tool, path, tmp).read('FULL')
    check(code == 0 and back == data, 'a file of %d bytes, the whole card, reads back: %s' % (room, why))
    code, said = checker_says(path)
    check(code == 0 and 'RESULT: fine' in said, 'mcformat.py check finds the full card fine:\n' + said)
    try:
        mc.make_card(WHEN, (), [('file', 'FULL', data + b'!')])
        check(False, 'one byte more than the card holds is refused')
    except ValueError as error:
        check('do not fit on the card' in str(error), 'one byte more than the card holds: %s' % error)


def refusals(tmp):
    """Paths and names mcformat.py refuses: exit code 2, the reason in words, and no card file written."""
    host = os.path.join(tmp, 'host.bin')
    write(host, b'x' * 100)
    card = os.path.join(tmp, 'refused.ps2')
    cases = [
        (['--put', 'N' * 32 + '=' + host], 'cannot be used on a card'),
        (['--put', 'A?B=' + host], 'cannot be used on a card'),
        (['--put', 'X/../Y=' + host], 'cannot be used on a card'),
        (['--put', 'A=' + host, '--put', 'A=' + host], '/A is on the card already'),
        (['--put', 'A=' + host, '--folder', 'A/B'], '/A is a file, not a folder'),
        (['--put', 'A=' + host, '--folder', 'A'], '/A is a file, not a folder'),
        (['--folder', 'D', '--put', 'D=' + host], '/D is on the card already'),
        (['--put', 'A=' + host + '.missing'], 'argument --put'),
        (['--put', 'A' + host], 'give a card path, =, and a file'),
        (['--put', '/=' + host], 'names no file or folder'),
    ]
    for args, words in cases:
        r = subprocess.run([sys.executable, MCFORMAT, card, '--date', '2026-01-02 03:04:05'] + args, capture_output=True, text=True)
        check(r.returncode == 2 and words in r.stderr and not os.path.exists(card),
              'mcformat.py %s is refused with %r: exit %d, %r' % (' '.join(args), words, r.returncode, r.stderr.strip()[-200:]))
    r = subprocess.run([sys.executable, MCFORMAT, 'check', card, '--put', 'A=' + host], capture_output=True, text=True)
    check(r.returncode == 2 and 'do not go with check' in r.stderr, 'check with --put is refused: %r' % r.stderr.strip()[-200:])


def spoiled_fat(tool, tmp):
    """A card with one file BIG of 3000 bytes, then its middle cluster marked free in the FAT (with the page's ECC made right
    again, so only the file system is wrong): both readers say so. Clusters are taken lowest first [mymc] allocate_cluster: the
    top folder's third entry takes cluster 1, BIG's bytes clusters 2, 3 and 4."""
    card = bytearray(mc.make_card(WHEN, (), [('file', 'BIG', bytes(range(256)) * 12)]))

    def fat_at(n):   # where FAT entry n lies in the card file: FAT cluster 9 + n / 256 (absolute), 4 bytes per entry
        at = (9 + n // 256) * mc.CLUSTER_SIZE + (n % 256) * 4
        return (at // mc.PAGE_SIZE) * mc.RAW_PAGE + at % mc.PAGE_SIZE

    chain = [struct.unpack_from('<L', card, fat_at(n))[0] for n in (0, 1, 2, 3, 4)]
    check(chain == [0x80000001, 0xFFFFFFFF, 0x80000003, 0x80000004, 0xFFFFFFFF], 'the clusters are taken lowest first: %r' % chain)
    struct.pack_into('<L', card, fat_at(3), mc.FAT_FREE)
    page = fat_at(3) // mc.RAW_PAGE * mc.RAW_PAGE
    card[page + mc.PAGE_SIZE:page + mc.RAW_PAGE] = mc.ecc_page(bytes(card[page:page + mc.PAGE_SIZE]))
    path = os.path.join(tmp, 'spoiled.ps2')
    write(path, bytes(card))
    code, back, why = Reader(tool, path, tmp).read('BIG')
    check(code == 1 and 'file /BIG: its chain uses cluster 3, which the FAT marks free' in why, 'the reader refuses the file: %r' % why)
    code, said = checker_says(path)
    check(code == 1 and 'file /BIG: the chain uses cluster 3, which the FAT marks as free' in said, 'mcformat.py check reports it:\n' + said)


def mymc_layout():
    """The entries and clusters of a small card, field by field, as [mymc] create_dir_entry makes them (the reader skips what it
    does not need, so this is checked on the bytes): a folder D takes cluster 1 before its entry is written, which then makes
    the top folder take cluster 2; the empty file E keeps cluster 0xFFFFFFFF; F's entry makes the top folder take cluster 3
    and F's byte go to cluster 4. D's "." names the top folder's first cluster and D's index there."""
    card = mc.make_card(WHEN, (), [('folder', 'D'), ('file', 'E', b''), ('file', 'F', b'0123456789')])

    def entry(cluster, half):   # (mode, length, first cluster, index in the parent, name) of an entry in an allocatable cluster
        page = (mc.layout()['alloc_offset'] + cluster) * mc.PAGES_PER_CLUSTER + half
        mode, _, length, _, first, index, _, _, name = struct.unpack('<HHL8sLL8sL28x448s', card[page * mc.RAW_PAGE:page * mc.RAW_PAGE + 512])
        return mode, length, first, index, name.split(b'\0')[0].decode()

    check(entry(0, 0) == (0x8427, 5, 0, 0, '.') and entry(0, 1) == (0xA426, 0, 0, 0, '..'), 'the top folder: . (5 entries) and ..')
    check(entry(2, 0) == (0x8427, 2, 1, 0, 'D'), 'D: a folder of 2 entries at cluster 1, in the top folder\'s second cluster: %r' % (entry(2, 0),))
    check(entry(2, 1) == (0x8417, 0, 0xFFFFFFFF, 0, 'E'), 'E: an empty file, cluster 0xFFFFFFFF: %r' % (entry(2, 1),))
    check(entry(3, 0) == (0x8417, 10, 4, 0, 'F'), 'F: 10 bytes at cluster 4, in the top folder\'s third cluster: %r' % (entry(3, 0),))
    check(card[(41 + 3) * 2 * mc.RAW_PAGE + mc.RAW_PAGE:(41 + 3) * 2 * mc.RAW_PAGE + mc.RAW_PAGE + 512] == bytes(512),
          'the rest of the top folder\'s last cluster is zeros')
    check(entry(1, 0) == (0x8427, 0, 0, 2, '.') and entry(1, 1) == (0x8427, 0, 0, 0, '..'), 'D\'s . and ..: %r %r' % (entry(1, 0), entry(1, 1)))
    # a cluster is written whole ([mymc] write_cluster): F's cluster is its 10 bytes and zeros, both pages written with their ECC
    page = (41 + 4) * mc.PAGES_PER_CLUSTER
    pages = [card[(page + i) * mc.RAW_PAGE:(page + i + 1) * mc.RAW_PAGE] for i in (0, 1)]
    check(pages[0][:512] + pages[1][:512] == b'0123456789' + bytes(1014), 'F\'s cluster: its bytes, then zeros')
    check(all(p[512:] == mc.ecc_page(p[:512]) for p in pages), 'both pages of F\'s cluster are written, with their ECC')


def main():
    parser = argparse.ArgumentParser(description='Cards made by mcformat.py --put/--folder, read back by the runtime.')
    parser.add_argument('--cardtest', required=True, help='the test program (ninja -C build/ci ps2cardfilestest)')
    args = parser.parse_args()
    if not os.path.isfile(args.cardtest):
        print('no test program at %s: build it with ninja -C build/ci ps2cardfilestest' % args.cardtest, file=sys.stderr)
        return 2
    with tempfile.TemporaryDirectory() as tmp:
        rich_card(args.cardtest, tmp)
        full_card(args.cardtest, tmp)
        refusals(tmp)
        spoiled_fat(args.cardtest, tmp)
    mymc_layout()
    print('card files (mcformat.py): %d failed (%d checks)' % (failed, checks))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
