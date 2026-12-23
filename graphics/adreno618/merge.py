#!/usr/bin/env python3
"""Apply Bergamota's patch and our freedreno-darwin/darwin-drm changes to Mesa 25.0.7.

Environment variables:
  GLES_WORK        Working directory containing the unpacked `mesa/` tree (default: `<repo>/../gles`).
  BERGAMOTA_PATCH  Path to `bergamota-mesa-25.0.7.patch` (required unless placed at `$GLES_WORK/bergamota-mesa-25.0.7.patch`).
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
WORK = Path(os.environ.get('GLES_WORK') or (REPO.parent / 'gles')).resolve()
MESA_DIR = WORK / 'mesa'
PATCH_DIR = REPO / 'graphics/arcturus/tools/mesa'
BERGAMOTA_PATCH = Path(os.environ.get('BERGAMOTA_PATCH') or (WORK / 'bergamota-mesa-25.0.7.patch')).resolve()

WANT_FILES = {
    'meson.build',
    'src/freedreno/drm/meson.build',
    'src/freedreno/drm/msm/msm_priv.h',
    'src/freedreno/meson.build',
    'src/gallium/drivers/freedreno/a6xx/fd6_draw.cc',
    'src/gallium/drivers/freedreno/freedreno_batch.h',
    'src/util/u_endian.h',
}


def replace_once(path: Path, old: str, new: str) -> None:
    text = path.read_text()
    count = text.count(old)
    if count != 1:
        raise SystemExit(f'merge.py: {path}: expected 1 match for snippet, found {count}')
    path.write_text(text.replace(old, new, 1))


def main() -> int:
    if not MESA_DIR.is_dir():
        raise SystemExit(f'merge.py: Mesa source directory not found at {MESA_DIR} (set GLES_WORK)')
    if not BERGAMOTA_PATCH.is_file():
        raise SystemExit(f'merge.py: Bergamota patch not found at {BERGAMOTA_PATCH} (set BERGAMOTA_PATCH)')

    os.chdir(MESA_DIR)
    is_git = (MESA_DIR / '.git').is_dir()
    if is_git:
        subprocess.run(['git', 'checkout', '-q', '.'], check=True)
        subprocess.run(['git', 'clean', '-fdq', 'src/gallium/targets/osmesa', 'src/darwin-drm'], check=True)
    else:
        shutil.rmtree('src/darwin-drm', ignore_errors=True)

    subprocess.run(
        ['patch', '-s', '--no-backup-if-mismatch', '-p1'],
        input=BERGAMOTA_PATCH.read_text(),
        text=True,
        check=True,
    )

    # Apply our non-overlapping file hunks from freedreno-darwin.patch and darwin-sdk.patch.
    combined = (PATCH_DIR / 'freedreno-darwin.patch').read_text() + '\n' + (PATCH_DIR / 'darwin-sdk.patch').read_text()
    parts = re.split(r'(?m)^(?=--- a/)', combined)
    if is_git:
        subprocess.run(['git', 'checkout', '-q', 'meson.build', 'src/freedreno/meson.build'], check=True)

    applied = set()
    for part in parts:
        match = re.match(r'--- a/(\S+)', part)
        if match and match[1] in WANT_FILES:
            cleaned = re.sub(r'(?m)^(?:Только в|Only in) .*\n', '', part)
            subprocess.run(['patch', '-s', '--no-backup-if-mismatch', '-p1'], input=cleaned, text=True, check=True)
            applied.add(match[1])
    if applied != WANT_FILES:
        missing = sorted(WANT_FILES - applied)
        raise SystemExit(f'merge.py: missing expected patch hunks: {", ".join(missing)}')

    shutil.copytree(PATCH_DIR / 'darwin-drm', 'src/darwin-drm')
    shutil.copy(HERE / 'darwin_hw_drm.c', 'src/gallium/targets/osmesa/darwin_hw_drm.c')

    replace_once(
        Path('src/freedreno/drm/freedreno_bo.c'),
        '      extern int bergamota_drm_munmap(void *addr, size_t len);\n'
        '      bergamota_drm_munmap(bo->map, bo->size);',
        '      darwin_drm_unmap(bo->dev->fd, bo->handle, bo->map);',
    )
    replace_once(
        Path('src/freedreno/drm/freedreno_bo.c'),
        '   extern void *bergamota_drm_mmap(int fd, size_t len, uint64_t offset);\n'
        '   return bergamota_drm_mmap(bo->dev->fd, bo->size, offset);',
        '   return darwin_drm_map(bo->dev->fd, bo->handle, bo->size);',
    )
    replace_once(
        Path('src/gallium/targets/osmesa/meson.build'),
        "osmesa_bergamota_files += 'bergamota_hw.c'",
        "osmesa_bergamota_files += ['bergamota_hw.c', 'darwin_hw_drm.c']",
    )
    replace_once(
        Path('src/gallium/targets/osmesa/meson.build'),
        '[driver_freedreno, dep_libdrm]',
        '[driver_freedreno, idep_xmlconfig, dep_libdrm]',
    )
    replace_once(
        Path('meson.build'),
        "link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation'],",
        "link_args : ['-framework', 'IOKit', '-framework', 'CoreFoundation', '-framework', 'IOSurface'],",
    )

    if is_git:
        print(subprocess.run(['git', 'status', '--short'], capture_output=True, text=True, check=True).stdout)
    else:
        print('merge.py: Mesa 25.0.7 patched cleanly')
    return 0


if __name__ == '__main__':
    sys.exit(main())
