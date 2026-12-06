#!/usr/bin/env python3
"""Keep release rebuild names tied to the selected version and source."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]


def package_version(ref, override='', succeeds=True):
    env = dict(os.environ, GITHUB_REF=ref, GITHUB_REF_NAME=ref.rsplit('/', 1)[-1],
               X265_RELEASE_VERSION=override)
    result = subprocess.run(
        [shutil.which('bash'), '-c',
         'source .github/scripts/ci_version_helpers.sh; x265_latest_numeric_tag'],
        cwd=ROOT, env=env, text=True, capture_output=True,
    )
    assert (result.returncode == 0) == succeeds, result.stdout + result.stderr
    return result.stdout.strip()


def main():
    for version in ('4.1', '4.2', '4.3'):
        assert package_version(f'refs/heads/Release_{version}', version) == version
        assert package_version(f'refs/heads/Release_{version}') == version
        assert package_version(f'refs/tags/{version}', version) == version
    package_version('refs/heads/Release_4.1', '4.3', succeeds=False)
    package_version('refs/heads/master', '4.1', succeeds=False)
    package_version('refs/tags/4.1', '4.3', succeeds=False)
    package_version('refs/heads/Release_4.1-bad', '4.1-bad', succeeds=False)
    package_version('refs/tags/4.1-bad', succeeds=False)

    cmake = shutil.which('cmake')
    git = os.environ.get('GIT_EXECUTABLE') or shutil.which('git')
    command = [cmake, f'-DGIT_EXECUTABLE={git}', '-P', 'source/cmake/YuukiVersion.cmake']
    for version in ('4.1', '4.2', '4.3'):
        result = subprocess.run(command, cwd=ROOT, text=True, capture_output=True,
                                env=dict(os.environ, X265_RELEASE_VERSION=version))
        assert result.returncode == 0, result.stdout + result.stderr
        assert f'x265 Release Version: {version}-g' in result.stdout, result.stdout
    result = subprocess.run(command, cwd=ROOT, text=True, capture_output=True,
                            env=dict(os.environ, X265_RELEASE_VERSION='4.1-invalid'))
    assert result.returncode != 0 and 'Invalid X265_RELEASE_VERSION' in result.stderr
    with tempfile.TemporaryDirectory(prefix='.tmp-release-version-', dir=ROOT) as directory:
        archive = Path(directory)
        module = archive / 'source' / 'cmake' / 'YuukiVersion.cmake'
        module.parent.mkdir(parents=True)
        shutil.copyfile(ROOT / 'source' / 'cmake' / 'YuukiVersion.cmake', module)
        (archive / 'x265Version.txt').write_text(
            'repositorychangeset: abc12345\nreleasetagdistance: 0\nreleasetag: 4.1\n')
        result = subprocess.run([cmake, f'-DGIT_EXECUTABLE={git}', '-P', str(module)],
                                cwd=archive, text=True, capture_output=True,
                                env=dict(os.environ, X265_RELEASE_VERSION=''))
        assert result.returncode == 0, result.stdout + result.stderr
        assert 'x265 Release Version: 4.1-gabc12345' in result.stdout, result.stdout
    print('Release rebuild version checks passed')


if __name__ == '__main__':
    main()
