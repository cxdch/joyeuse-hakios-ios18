#!/usr/bin/env python3
"""A root of an iPhone's restore ramdisk, for the kernel in QEMU: real Darwin programs without the 7 GB system image.

usage: darwin/tools/ramdisk-root.py RAMDISK.dmg OUT.img [--launchd]

RAMDISK.dmg is the RestoreRamDisk of an IPSW you have (BuildManifest.plist names it; it is not encrypted). It holds dyld,
libSystem and its closure as files, and a few tools. Every arm64e program is rewritten by pacstrip for cores without pointer
authentication. The first process is tools/qemu-root.sh's shell (then: run /bin/expr 6 * 7), or with --launchd the
ramdisk's own. The baseband's, updaters' and accessories' firmware is left out. OUT.img is Apple's files: for yourself only.

    QEMU_MEMORY=3G QEMU_PAYLOAD_BASE=0x80000000 LOADER_CFLAGS="-DPAYLOAD_MAX_SIZE=0x18000000ULL" \\
        tools/qemu-kernel.sh --identity DeviceTree.bin --ramdisk OUT.img --boot-args rd=md0 KERNEL
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TOP = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(TOP / 'tools' / 'apfs'), str(TOP / 'darwin' / 'tools')]
import apfs  # noqa: E402
import im4p  # noqa: E402

LEFT_OUT = ('/usr/standalone', '/usr/lib/updaters')
MACH_O = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')


def is_arm64e_data(data):
    if len(data) < 32:
        return False
    magic = struct.unpack_from('<I', data)[0]
    if magic == 0xfeedfacf:
        cputype, subtype = struct.unpack_from('<ii', data, 4)
        return cputype == 0x0100000c and (subtype & 0xff) == 2
    if struct.unpack_from('>I', data)[0] in (0xcafebabe, 0xcafebabf):
        big = struct.unpack_from('>I', data)[0] == 0xcafebabf
        count = struct.unpack_from('>I', data, 4)[0]
        size = 32 if big else 20
        for i in range(min(count, 16, (len(data) - 8) // size)):
            cputype, subtype = struct.unpack_from('>ii', data, 8 + i * size)
            if cputype == 0x0100000c and (subtype & 0xff) == 2:
                return True
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('ramdisk', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('--launchd', action='store_true', help="the ramdisk's own launchd as the first process")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=options.out.resolve().parent) as work:
        work = Path(work)
        strip, plain, root = work / 'pacstrip', work / 'ramdisk.apfs', work / 'root'
        subprocess.run([os.environ.get('CC', 'cc'), '-O2', '-o', strip, TOP / 'arch/arm64/tools/pacstrip.c', '-lcrypto'], check=True)
        plain.write_bytes(im4p.payload(options.ramdisk.read_bytes())[1])
        container = apfs.Container(str(plain))
        volume = apfs.pick_volume(container, None)
        root.mkdir()
        programs = 0
        for path, _name, number, kind in apfs.walk(volume, apfs.ROOT_DIR_INO_NUM):
            target = Path(str(root) + path)
            if any(path == left or path.startswith(left + '/') for left in LEFT_OUT):
                continue
            if kind == 4:
                target.mkdir(exist_ok=True)
                continue
            inode = volume.inode(number)
            if inode.is_link:
                target.symlink_to(inode.symlink_target_bytes().decode())
            elif inode.is_reg:
                data = inode.contents()
                target.write_bytes(data)
                if data[:4] in MACH_O:
                    if is_arm64e_data(data):
                        stripped = target.with_name(target.name + '.stripped')
                        subprocess.run([strip, 'macho', target, stripped], check=True, stdout=subprocess.DEVNULL)
                        stripped.replace(target)
                        programs += 1
                    target.chmod(0o755)
        container.close()
        if not options.launchd:
            base = work / 'base.img'
            subprocess.run([TOP / 'tools/qemu-root.sh', base], check=True, stdout=subprocess.DEVNULL)
            shutil.copy(root / 'sbin/launchd', root / 'sbin/launchd.darwin')
            shell = subprocess.run([sys.executable, TOP / 'tools/apfs/apfs.py', 'cat', base, '/sbin/launchd'], check=True,
                                   capture_output=True).stdout
            (root / 'sbin/launchd').write_bytes(shell)
        subprocess.run([sys.executable, TOP / 'tools/apfs/mkapfs.py', '-o', options.out, f'Root={root}'], check=True)
    print(f'ramdisk-root: {options.out}: {programs} programs rewritten')


if __name__ == '__main__':
    main()
