from pathlib import Path
import shutil
import subprocess
import sys

root, output, alternatives = map(Path, sys.argv[1:])
render = root / 'src' / 'render'
output.mkdir(parents=True, exist_ok=True)
for flavor in ('master', 'flat', 'binary', 'radix', 'ranked', 'small',
               'final', 'final16', 'ordered', 'ordered16', 'hybrid', 'hybrid16', 'domain16', 'adaptive', 'packed', 'production'):
    destination = output / flavor
    destination.mkdir(exist_ok=True)
    for name in ('service.c', 'patch_overlay_private.h', 'protocol.h'):
        shutil.copyfile(render / name, destination / name)
    family = {'master': 'old', 'flat': 'controls', 'binary': 'controls', 'radix': 'controls',
              'ranked': 'controls', 'small': 'controls', 'final': 'final', 'final16': 'final',
              'ordered': 'ordered', 'ordered16': 'ordered', 'hybrid': 'hybrid', 'hybrid16':'hybrid', 'domain16': 'domain16', 'packed': 'final'}.get(flavor)
    patch = alternatives / f'{family}.patch'
    if family and patch.is_file() and patch.stat().st_size:
        with patch.open('rb') as stream:
            subprocess.run(['patch', '--batch', '--quiet', '--forward', '--fuzz=0', '-p0'], cwd=destination,
                           stdin=stream, check=True)
    if family == 'controls':
        shutil.copyfile(alternatives / 'overlay.h', destination / 'overlay.h')
    header = destination / 'patch_overlay_private.h'
    source = header.read_text()
    if flavor in ('final16', 'ordered16','hybrid16'):
        assert 'GB_OVERLAY_SHIFT = 6' in source
        source = source.replace('GB_OVERLAY_SHIFT = 6', 'GB_OVERLAY_SHIFT = 4')
    if flavor == 'packed':
        guard = 'if (!delta_fits(s, 0, add) && !delta_fits(s, credit, add)) {'
        test = 'if (p->packed_bytes < p->rank_bytes ||'
        assert guard in source and test in source
        source = source.replace(guard, 'if (true) {')
        source = source.replace(test, 'if (p->records || p->packed_bytes < p->rank_bytes ||')
    header.write_text(source)
