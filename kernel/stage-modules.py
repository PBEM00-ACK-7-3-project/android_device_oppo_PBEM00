#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage PBEM00 ramdisk and vendor trees from a signed modules_install output."""
import argparse
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

CONFIG = Path(__file__).resolve().parent
INDEXES = ('alias', 'blocklist', 'builtin', 'builtin.modinfo', 'dep', 'load',
           'options', 'order', 'softdep')
MAGIC = b'~Module signature appended~\n'


def check(condition, message):
    if not condition:
        raise ValueError(message)


def verify_module(path, release, cert, body):
    data = path.read_bytes()
    check(data.endswith(MAGIC), f'Unsigned module: {path}')
    offset = len(data) - len(MAGIC) - 12
    length = struct.unpack_from('>I', data, offset + 8)[0]
    check(0 < length < offset and data[offset + 2] == 2, f'Invalid signature: {path}')
    body.write_bytes(data[:offset - length])
    # Only use the certificate compiled into this build, not an embedded signer.
    result = subprocess.run(['openssl', 'cms', '-verify', '-inform', 'DER', '-binary',
                             '-nointern', '-certfile', cert, '-CAfile', cert, '-purpose', 'any',
                             '-content', body, '-out', '/dev/null'],
                            input=data[offset - length:offset], stderr=subprocess.PIPE)
    check(result.returncode == 0, f'{path}: {result.stderr.decode()}')
    vermagic = subprocess.check_output(['modinfo', '-F', 'vermagic', path], text=True)
    check(vermagic.split()[0] == release, f'Wrong vermagic: {path}')
    return subprocess.check_output(['modinfo', '-F', 'name', path], text=True).strip()


def inventory(kernel, installed, release, work):
    image = (kernel / 'arch/arm64/boot/Image').read_bytes()
    der = kernel / 'certs/signing_key.x509'
    check(der.read_bytes() in image and b'Linux version ' + release.encode() + b' ' in image,
          'Kernel release or module certificate does not match Image')
    cert = work / 'cert.pem'
    subprocess.run(['openssl', 'x509', '-inform', 'DER', '-in', der, '-out', cert], check=True)
    order = (installed / 'modules.order').read_text().splitlines()
    files = {str(p.relative_to(installed)) for p in (installed / 'kernel').rglob('*.ko')}
    check(len(files) == len(order) and files == set(order), 'Incomplete or stale modules.order')
    for field in ('modules.builtin', 'modules.builtin.modinfo'):
        check((installed / field).read_bytes() == (kernel / field).read_bytes(),
              f'Mismatched {field}')
    names = {}
    for rel in order:
        path = installed / rel
        check(path.resolve() == path, f'Symlink in module path: {rel}')
        name = verify_module(path, release, cert, work / 'module.bin')
        check(name and name not in names, f'Invalid or duplicate module name: {name}')
        names[name] = rel
    return names


def stage(kind, base, kernel, installed, release, modules):
    load = CONFIG / f'modules.load.{kind}'
    roots = load.read_text().splitlines()
    blocked = {line.split()[1] for line in (CONFIG / 'modules.blocklist').read_text().splitlines()
               if line.startswith('blocklist ')}
    check(len(roots) == len(set(roots)), f'Duplicate roots: {load}')
    invalid = (set(roots) - modules.keys()) | (set(roots) & blocked)
    check(not invalid, f'Missing or blocked {kind} roots: {sorted(invalid)}')
    paths = [modules[name] for name in roots] if kind == 'ramdisk' else list(modules.values())
    root = base / 'lib/modules' / release
    for rel in paths:
        dest = root / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(installed / rel, dest)
    for field in ('modules.builtin', 'modules.builtin.modinfo'):
        shutil.copyfile(installed / field, root / field)
    for field in ('modules.blocklist', 'modules.options'):
        shutil.copyfile(CONFIG / field, root / field)
    shutil.copyfile(load, root / 'modules.load')
    (root / 'modules.order').write_text(''.join(f'{path}\n' for path in paths))
    result = subprocess.run(['depmod', '-a', '-e', '-F', kernel / 'System.map', '-b', base, release],
                            stderr=subprocess.PIPE, text=True, check=True)
    check(not result.stderr, result.stderr)
    deps = dict(line.split(':', 1) for line in (root / 'modules.dep').read_text().splitlines())
    check(set(deps) == set(paths) and all(set(s.split()) <= deps.keys() for s in deps.values()),
          f'Incomplete {kind} dependencies')
    for path in root.glob('modules.*'):
        if path.name[8:] not in INDEXES:
            path.unlink()  # Android modprobe consumes text indexes only.
    if kind == 'vendor':
        # The compatibility indexes are one directory above the release tree.
        for field in INDEXES:
            index = root / f'modules.{field}'
            data = index.read_bytes()
            if field in ('dep', 'order', 'builtin'):
                data = re.sub(rb'(?m)(^| )kernel/', rb'\g<1>' + release.encode() + b'/kernel/', data)
            (root.parent / index.name).write_bytes(data)
    print(f'{kind}: {len(paths)} modules, {len(roots)} roots')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kernel', type=Path, help='arm64 kernel build tree')
    parser.add_argument('modinst', type=Path, help='INSTALL_MOD_PATH directory')
    parser.add_argument('output', type=Path, help='new directory outside the source tree')
    args = parser.parse_args()
    kernel = args.kernel.resolve()
    release = (kernel / 'include/config/kernel.release').read_text().strip()
    check(re.fullmatch(r'[0-9]+\.[0-9]+\.[0-9]+[A-Za-z0-9.+_-]*', release), 'Invalid kernel release')
    installed = args.modinst.resolve() / 'lib/modules' / release
    out = args.output.resolve()
    check(not out.exists(), f'Output already exists: {out}')
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        work = Path(tmp)
        modules = inventory(kernel, installed, release, work)
        for kind in ('ramdisk', 'vendor'):
            stage(kind, work / 'result' / kind, kernel, installed, release, modules)
        (work / 'result').rename(out)
    print(f'{release}: {out}')


if __name__ == '__main__':
    main()
