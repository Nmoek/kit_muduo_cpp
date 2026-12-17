#!/usr/bin/env python3
"""Prepare a runtime image context from a compiled application; never copy kit.sqlite."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path, help='new context directory')
    parser.add_argument('--curl', default=shutil.which('curl'), help='curl executable for healthcheck')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    output = args.output.resolve()
    if output.exists():
        parser.error('output must not already exist')
    if not args.curl:
        parser.error('curl executable is required')
    output.mkdir(parents=True, mode=0o755)
    image = output / 'image-root'
    app = image / 'opt/kit'
    try:
        (app / 'bin').mkdir(parents=True)
        (app / 'lib').mkdir()
        binaries = [root / 'bin/kit_protocol_test_platform', Path(args.curl).resolve()]
        shutil.copy2(binaries[0], app / 'bin/kit_protocol_test_platform')
        (image / 'usr/local/bin').mkdir(parents=True)
        shutil.copy2(binaries[1], image / 'usr/local/bin/curl')
        libraries = set()
        for binary in binaries:
            linked = subprocess.run(['ldd', str(binary)], check=True, text=True, capture_output=True).stdout
            if 'not found' in linked:
                raise ValueError(f'unresolved runtime dependency in {binary.name}')
            for line in linked.splitlines():
                match = re.search(r'=> (/\S+)', line)
                if match:
                    libraries.add(Path(match.group(1)))
        for library in libraries:
            # Keep libc/loader supplied by the ABI-matched base; ship external runtime deps.
            if library.name.startswith(('libc.so.', 'libm.so.', 'libpthread.so.', 'librt.so.', 'libdl.so.')):
                continue
            shutil.copy2(library, app / 'lib' / library.name, follow_symlinks=True)
        shutil.copytree(root / 'web', app / 'web', ignore=shutil.ignore_patterns('node_modules', 'test-result', 'test-results', 'playwright-report', 'e2e', 'tests', '*.md'))
        # Browser IMask is the only runtime node_modules asset used by existing HTML pages.
        imask = root / 'web/node_modules/imask/dist/imask.min.js'
        target = app / 'web/node_modules/imask/dist'
        target.mkdir(parents=True)
        shutil.copy2(imask, target / imask.name)
        shutil.copytree(root / 'config', app / 'config')
        config = app / 'config/config.yaml'
        text = config.read_text()
        text = re.sub(r'          - type: file\n            level: [^\n]+\n            file_path: [^\n]+\n', '', text)
        text = text.replace('level: DEBUG', 'level: WARN')
        config.write_text(text)
        for path in ['var/lib/kit/config', 'var/lib/kit/history']:
            directory = image / path
            directory.mkdir(parents=True, mode=0o700)
        shutil.copy2(Path(__file__).with_name('Dockerfile'), output / 'Dockerfile')
        print(f'Prepared {output}; build using an ABI-matched KIT_RUNTIME_BASE pinned by digest.')
    except BaseException:
        shutil.rmtree(output)
        raise


if __name__ == '__main__':
    main()
