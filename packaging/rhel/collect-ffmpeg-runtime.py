#!/usr/bin/env python3
"""Copy the installed FFmpeg ELF dependency closure, excluding EL9 base libs."""
import hashlib
import pathlib
import re
import shutil
import subprocess
import sys


def run(*args):
    return subprocess.check_output(args, text=True).strip()


def owner(path):
    fields = run('rpm', '-qf', '--qf',
                 '%{NAME}\t%{VERSION}\t%{RELEASE}\t%{ARCH}\t%{VENDOR}\t%{SOURCERPM}\t%{LICENSE}\n',
                 str(path)).split('\t')
    if len(fields) != 7 or '\n' in fields[-1]:
        raise RuntimeError(f'Cannot uniquely identify RPM owner of {path}')
    return fields


# Include explicitly tagged licenses and supplementary legal notices marked as
# documentation. Do not traverse the full package payload.
NOTICE_NAME = re.compile(r'(?:licen[cs]e|copying|copyright|notice|patents)(?:[._-].*)?$', re.IGNORECASE)


def collect_notices(nevra, licenses):
    paths = {path: 'license' for path in run('rpm', '-q', '--licensefiles', nevra).splitlines()}
    for path in run('rpm', '-q', '--docfiles', nevra).splitlines():
        if NOTICE_NAME.fullmatch(pathlib.Path(path).name):
            paths.setdefault(path, 'notice')
    records = []
    for name, kind in sorted(paths.items()):
        path = pathlib.Path(name)
        if not path.is_absolute() or '..' in path.parts or '\t' in name:
            raise RuntimeError(f'Invalid notice path for {nevra}: {name!r}')
        if path.is_dir():
            continue
        if not path.is_file():
            if kind == 'notice' and not path.exists():
                # Container installations may omit %doc files (tsflags=nodocs).
                print(f'Optional documentation notice not installed: {nevra}: {path}', file=sys.stderr)
                continue
            raise RuntimeError(f'Missing {kind} file for {nevra}: {path}')
        content = path.read_bytes()
        if content.startswith((b'\x7fELF', b'!<arch>\n', b'!<thin>\n')):
            raise RuntimeError(f'Binary payload marked as {kind} in {nevra}: {path}')
        target = licenses / nevra / path.relative_to('/')
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(content)
        target.chmod(0o644)
        records.append((nevra, kind, name, hashlib.sha256(content).hexdigest()))
    return records


def collect(destination):
    libdir = destination / 'lib'
    licenses = destination / 'licenses'
    libdir.mkdir(parents=True)
    licenses.mkdir()
    libraries = {}
    packages = {}
    for module in ('libavcodec', 'libavutil', 'libswscale'):
        root = pathlib.Path(run('pkg-config', '--variable=libdir', module)) / (module + '.so')
        root = root.resolve(strict=True)
        if owner(root)[4] != 'RPM Fusion':
            raise RuntimeError(f'{root} is not from RPM Fusion')
        output = run('ldd', str(root))
        if 'not found' in output:
            raise RuntimeError(f'Unresolved dependency of {root}:\n{output}')
        paths = [root]
        for line in output.splitlines():
            match = re.match(r'\s*\S+\s+=>\s+(/\S+)\s+\(', line)
            if match:
                paths.append(pathlib.Path(match[1]))
        for path in paths:
            real = path.resolve(strict=True)
            name, version, release, arch, vendor, source, license_ = owner(real)
            if name == 'openh264' or name.startswith('openh264-'):
                raise RuntimeError('Cisco OpenH264 must not be bundled; install EPEL noopenh264 instead')
            if vendor not in ('RPM Fusion', 'Fedora Project'):
                if not vendor.startswith(('Red Hat', 'AlmaLinux', 'Rocky', 'CentOS')):
                    raise RuntimeError(f'Unrecognized vendor {vendor!r} for {real}')
                continue
            if arch != 'x86_64':
                raise RuntimeError(f'Unexpected architecture for {real}: {arch}')
            nevra = f'{name}-{version}-{release}.{arch}'
            packages[nevra] = (source, license_)
            sonames = re.findall(r'\(SONAME\).*?\[([^\]]+)\]', run('readelf', '-d', str(real)))
            if len(sonames) != 1:
                raise RuntimeError(f'No unique SONAME for {real}')
            soname = sonames[0]
            for filename in {path.name, real.name, soname}:
                if '/' in filename or filename in ('.', '..'):
                    raise RuntimeError(f'Invalid library filename {filename}')
                if filename in libraries and libraries[filename] != real:
                    raise RuntimeError(f'Conflicting runtime library {filename}')
                libraries[filename] = real
    for filename, real in sorted(libraries.items()):
        target = libdir / filename
        if filename == real.name:
            shutil.copyfile(real, target)
            # EL9 RPM ELF dependency classification requires executable DSOs.
            target.chmod(0o755)
        else:
            target.symlink_to(real.name)
    capabilities = set()
    for real in sorted(set(libraries.values())):
        capabilities.update(run('/usr/lib/rpm/elfdeps', '--provides', str(real)).splitlines())
    # Filter only capabilities actually provided by the bundled ELF objects.
    # RPM dependency filtering uses POSIX ERE, not Python's regex dialect.
    capabilities = {item for item in capabilities if item.startswith('lib') and '.so' in item}
    if not capabilities:
        raise RuntimeError('No ELF provides found for bundled libraries')
    regex = '|'.join(''.join(f'[{char}]' if char in '.+*?(){}^$|' else char
                            for char in item) for item in sorted(capabilities))
    (destination / 'requires.regex').write_text(regex + '\n')
    with (destination / 'packages.tsv').open('w') as manifest, \
            (destination / 'notices.tsv').open('w') as notices:
        notices.write('package\tkind\tpath\tsha256\n')
        for nevra, (source, license_) in sorted(packages.items()):
            manifest.write(f'{nevra}\t{source}\t{license_}\n')
            for record in collect_notices(nevra, licenses):
                notices.write('\t'.join(record) + '\n')
    (destination / 'license-expression').write_text(
        ' AND '.join(f'({value})' for value in sorted({v[1] for v in packages.values()})) + '\n')
    print(f'Collected {len(set(libraries.values()))} libraries from {len(packages)} RPMs')


if __name__ == '__main__':
    collect(pathlib.Path(sys.argv[1]))
