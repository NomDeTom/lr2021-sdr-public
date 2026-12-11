# SPDX-License-Identifier: MIT
"""Check that lr2021_spi_capture --help lists every option its parser accepts."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'tools' / 'spi_capture.c'


def parser_options():
    text = SOURCE.read_text()
    start = text.index('for (int i = 1; i < argc; i++)')
    end = text.index('signal(SIGINT', start)
    body = text[start:end]
    opts = set(re.findall(r'strcmp\(a,\s*"(--[^"]+)"\)', body))
    opts.add('--help')
    return opts


def run(binary, args, cwd=None):
    return subprocess.run([binary] + args, capture_output=True, text=True,
                          timeout=10, cwd=cwd)


def main(binary):
    options = parser_options()
    assert '--help' in options

    helped = run(binary, ['--help'])
    assert helped.returncode == 0, f'--help exited {helped.returncode}: {helped.stderr}'
    out = helped.stdout
    assert 'usage' in out.lower(), '--help has no usage line'
    missing = sorted(o for o in options if o not in out)
    assert not missing, 'parser options missing from --help: ' + ' '.join(missing)

    short = run(binary, ['-h'])
    assert short.returncode == 0, f'-h exited {short.returncode}: {short.stderr}'
    assert short.stdout == out, '-h output differs from --help'

    with tempfile.TemporaryDirectory() as tmp:
        mixed = run(binary, ['--save', 'cap.wav', '--help'], cwd=tmp)
        assert mixed.returncode == 0, f'--save --help exited {mixed.returncode}'
        assert mixed.stdout == out, '--help with other options differs'
        assert not (Path(tmp) / 'cap.wav').exists(), '--help opened the output file'


if __name__ == '__main__':
    target = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / 'build-linux' / 'lr2021_spi_capture')
    main(str(Path(target).resolve()))
