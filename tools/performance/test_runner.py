import json
from pathlib import Path
import subprocess
import sys
import tempfile
from run import validate

with tempfile.TemporaryDirectory() as tmp:
    output = Path(tmp) / 'run'
    subprocess.run([sys.executable, str(Path(__file__).with_name('run.py')), sys.argv[1], str(output),
                    '--warmup', '0', '--duration', '1', '--repeats', '1',
                    '--source-revision', 'test', '--build-profile', 'test'], check=True)
    manifest = json.loads((output / 'manifest.json').read_text())
    assert manifest['status'] == 'passed'
    assert len(manifest['workload_hashes']) == 4
    path = output / 'results.csv'
    assert len(validate(path, 1)) == 2
    original = path.read_text()
    path.write_text(original + original.splitlines()[1] + '\n')
    try:
        validate(path, 1)
    except ValueError:
        pass
    else:
        raise AssertionError('duplicate result accepted')
    bad = Path(tmp) / 'failed'
    result = subprocess.run([sys.executable, str(Path(__file__).with_name('run.py')), sys.argv[1], str(bad),
                             '--duration', '0', '--source-revision', 'test', '--build-profile', 'test'])
    assert result.returncode != 0
    assert json.loads((bad / 'manifest.json').read_text())['status'] == 'failed'
