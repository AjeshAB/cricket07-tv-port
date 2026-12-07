#!/usr/bin/env python3
"""Install a roster pack (mods/<pack>/manifest.json) into the game on an Android TV, or restore the
original teams. Same layout as the browser launcher (site/play/modern-worker.js): the pack is
appended to Data/data.gob, then the archive index entries it replaces are pointed at the appended
bytes and the archive's size header is updated. Restoring puts the original entries back and trims
the file, so it is fully reversible. Only the 154 KB index and the pack itself cross the network.

    android-tv/scripts/install_roster.py modern-2026      # IPL 2026 + India ODI ("OG + IPL")
    android-tv/scripts/install_roster.py world-2026       # every nation's 2026 squads + IPL + XIs
    android-tv/scripts/install_roster.py --restore        # original teams

Uses $ANDROID_SERIAL like adb. The game must not be running (it maps data.gob).
"""
import argparse, hashlib, json, os, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PKG = 'com.micky.games.cricket07tv'
GOB = f'/sdcard/Android/data/{PKG}/files/cricket07/game/Data/data.gob'
INDEX_BYTES = 157696          # the archive index region (mod-tools/build_*.py read the same span)
PACKS = ['modern-2026', 'world-2026']


def adb(*args, data=None):
    r = subprocess.run(['adb', *args], input=data, capture_output=True)
    if r.returncode:
        sys.exit(f"adb {' '.join(args)} failed: {r.stderr.decode(errors='replace').strip()}")
    return r.stdout


def sh(cmd):
    return adb('shell', cmd).decode().strip()


def load(pack):
    m = json.loads((ROOT / 'mods' / pack / 'manifest.json').read_text())
    pieces = m.get('parts') or [{'file': m['file'], 'size': m['size']}]
    data = b''.join((ROOT / 'mods' / pack / p['file']).read_bytes() for p in pieces)
    if len(data) != m['size'] or hashlib.sha256(data).hexdigest() != m['sha256']:
        sys.exit(f'{pack}: pack file does not match its manifest')
    return m, data


def state(m, index, size):
    """'original', 'installed' (this pack, current layout) or an error string."""
    sizes = {m['originalSize'], m['originalSize'] + m['size']}
    sizes |= {m['originalSize'] + l['size'] for l in m.get('previousLayouts', [])}
    if size not in sizes:
        return None
    originals = mods = 0
    for r in m['resources']:
        off, ln = struct.unpack_from('>II', index, r['indexPosition'])
        if [off, ln] == r['originalEntry']:
            originals += 1
        elif off == m['originalSize'] + r['offset'] and ln == r['size']:
            mods += 1
        else:
            versions = [x for l in m.get('previousLayouts', []) for x in l['resources'] if x['resource'] == r['resource']]
            if not any(off == m['originalSize'] + x['offset'] and ln == x['size'] for x in versions):
                return None
    return 'original' if originals == len(m['resources']) else 'installed' if mods == len(m['resources']) else 'mixed'


def write_index(index):
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(index)
    try:
        adb('push', f.name, '/data/local/tmp/c07-index.bin')
    finally:
        os.unlink(f.name)
    sh(f"dd if=/data/local/tmp/c07-index.bin of='{GOB}' bs=512 conv=notrunc 2>/dev/null; rm /data/local/tmp/c07-index.bin")


def restore_index(m, index):
    for r in m['resources']:
        struct.pack_into('>II', index, r['indexPosition'], *r['originalEntry'])
    struct.pack_into('<I', index, 4, m['originalSize'])


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('pack', nargs='?', choices=PACKS)
    ap.add_argument('--restore', action='store_true', help='put the original teams back')
    a = ap.parse_args()
    if not a.pack and not a.restore:
        ap.error('name a pack or use --restore')
    if sh(f'pidof {PKG} || true'):
        sys.exit('Cricket 07 is running on the TV. Close it first (or: adb shell am force-stop ' + PKG + ').')
    size = int(sh(f"stat -c %s '{GOB}'"))
    index = bytearray(adb('exec-out', f"dd if='{GOB}' bs={INDEX_BYTES} count=1 2>/dev/null"))
    if len(index) != INDEX_BYTES:
        sys.exit('could not read the archive index from the TV')

    # undo whichever pack is installed now (packs share the same original archive)
    current = None
    for p in PACKS:
        m = json.loads((ROOT / 'mods' / p / 'manifest.json').read_text())
        s = state(m, index, size)
        if s in ('installed', 'mixed'):
            current = (p, m)
    if size != json.loads((ROOT / 'mods' / PACKS[0] / 'manifest.json').read_text())['originalSize'] and not current:
        sys.exit(f'data.gob on the TV ({size} bytes) has a modification this tool does not recognise; re-import the game')
    if current:
        p, m = current
        print(f'removing installed pack {p}')
        restore_index(m, index)
        write_index(bytes(index))
        sh(f"truncate -s {m['originalSize']} '{GOB}'")
        size = m['originalSize']
    if a.restore:
        print('original teams restored')
        return

    m, data = load(a.pack)
    if state(m, index, size) != 'original':
        sys.exit(f'{a.pack} does not match the game installed on the TV')
    print(f"installing {a.pack}: {m['size'] / 1e6:.1f} MB, {len(m['resources'])} resources")
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(data)
    try:
        adb('push', f.name, '/data/local/tmp/c07-pack.bin')
    finally:
        os.unlink(f.name)
    sh(f"cat /data/local/tmp/c07-pack.bin >> '{GOB}'; rm /data/local/tmp/c07-pack.bin")
    got = sh(f"tail -c {m['size']} '{GOB}' | sha256sum").split()[0]
    if got != m['sha256'] or int(sh(f"stat -c %s '{GOB}'")) != m['originalSize'] + m['size']:
        sh(f"truncate -s {m['originalSize']} '{GOB}'")
        sys.exit('the appended pack did not verify on the TV; nothing was changed')
    # publish the pointers only after the whole pack is in place and verified
    for r in m['resources']:
        struct.pack_into('>II', index, r['indexPosition'], m['originalSize'] + r['offset'], r['size'])
    struct.pack_into('<I', index, 4, m['originalSize'] + m['size'])
    write_index(bytes(index))
    check = adb('exec-out', f"dd if='{GOB}' bs={INDEX_BYTES} count=1 2>/dev/null")
    if check != bytes(index):
        sys.exit('index write did not verify; run --restore')
    print(f"{a.pack} installed ({m.get('teams') and len(m['teams'])} teams). Start the game to play with it.")


if __name__ == '__main__':
    main()
