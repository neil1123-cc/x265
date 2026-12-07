#!/usr/bin/env python3
"""Keep release rebuild names tied to the selected version and source."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from check_ci_guards_helpers import bash_path, load_yaml
from plan_build_scope import build_configuration

ROOT = Path(__file__).resolve().parents[2]


def package_version(ref, override='', succeeds=True, event='workflow_dispatch', mode='full'):
    workflow = load_yaml(ROOT, Path('.github/workflows/build.yml'))
    steps = workflow['jobs']['validate-deps-cache-suffix']['steps']
    version_step = next(step for step in steps if step.get('id') == 'package_version')
    mock_git = '''
exec 3>&2
git() {
    if [ "$CI_FULL_EVENT" = true ] && [ "$1" != tag ]; then
        echo "Full package version attempted CI history lookup" >&3
        return 1
    fi
    case "$1" in
        tag) echo 4.3 ;;
        describe) echo 4.3-7-gdeadbee ;;
        rev-parse) echo deadbee ;;
        *) return 1 ;;
    esac
}
'''
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / 'github-output'
        env = dict(os.environ, GITHUB_REF=ref, GITHUB_REF_NAME=ref.rsplit('/', 1)[-1],
                   X265_RELEASE_VERSION=override, GITHUB_EVENT_NAME=event, GITHUB_OUTPUT=output.as_posix(),
                   CI_FULL_EVENT=build_configuration(event, ref, mode)['full'])
        result = subprocess.run(
            [bash_path(None), '-c', mock_git + version_step['run']],
            cwd=ROOT, env=env, text=True, capture_output=True,
        )
        metadata = output.read_text(encoding='utf-8').strip() if output.exists() else ''
    assert (result.returncode == 0) == succeeds, result.stdout + result.stderr
    if not succeeds:
        assert not metadata, metadata
        return None
    assert not result.stderr, result.stderr
    assert metadata.startswith('version='), metadata
    return metadata.removeprefix('version=')


def main():
    master = 'refs/heads/master'
    assert package_version(master) == '4.3'
    assert package_version(master, event='push') == '4.3+7-gdeadbee'
    for mode in ('daily', 'daily-grouped'):
        assert package_version(master, mode=mode) == '4.3+7-gdeadbee'
    for version in ('4.1', '4.2', '4.3'):
        assert package_version(f'refs/heads/Release_{version}', version) == version
        assert package_version(f'refs/heads/Release_{version}') == version
        assert package_version(f'refs/tags/{version}', event='push') == version
        assert package_version(f'refs/tags/{version}', version, mode='daily') == version
    package_version('refs/heads/Release_4.1', '4.3', succeeds=False)
    package_version('refs/heads/master', '4.1', succeeds=False)
    package_version('refs/tags/4.1', '4.3', succeeds=False)
    package_version('refs/heads/Release_4.1-bad', '4.1-bad', succeeds=False)
    package_version('refs/tags/4.1-bad', succeeds=False)

    cmake = shutil.which('cmake')
    git = os.environ.get('GIT_EXECUTABLE') or (
        'C:/Program Files/Git/cmd/git.exe' if os.name == 'nt' else shutil.which('git')
    )
    command = [cmake, f'-DGIT_EXECUTABLE={git}', '-P', 'source/cmake/YuukiVersion.cmake']
    for version in ('4.1', '4.2', '4.3'):
        result = subprocess.run(command, cwd=ROOT, text=True, capture_output=True,
                                env=dict(os.environ, X265_RELEASE_VERSION=version))
        assert result.returncode == 0, result.stdout + result.stderr
        assert f'x265 Release Version: {version}-g' in result.stdout, result.stdout
    result = subprocess.run(command, cwd=ROOT, text=True, capture_output=True,
                            env=dict(os.environ, X265_RELEASE_VERSION='4.1-invalid'))
    assert result.returncode != 0 and 'Invalid X265_RELEASE_VERSION' in result.stderr
    with tempfile.TemporaryDirectory(prefix='x265-release-version-') as directory:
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
