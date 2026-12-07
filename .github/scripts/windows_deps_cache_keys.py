import hashlib
import json
import os
from pathlib import Path


def dependency_cache_keys(inputs, workspace, action_source):
    # Fingerprint only the checkout and build steps that produce each archive.
    # This action uses a flat, consistently indented list of named steps.
    steps = {}
    for step in action_source.split('\n    - name: ')[1:]:
        name, recipe = step.strip().split('\n', 1)
        if name in steps:
            raise ValueError(f'Duplicate Windows dependency action step: {name}')
        steps[name] = recipe
    shared_recipe = [steps['Setup MSYS2'], steps['Remove .dll.a Import Libraries']]
    keys = {}

    def make_key(dependency, recipe_names, *build_inputs):
        values = (
            inputs[f'{dependency}-ref'],
            inputs[f'{dependency}-cache-suffix'],
            inputs['extra-msys2-packages'],
            shared_recipe,
            [steps[name] for name in recipe_names],
            *build_inputs,
        )
        serialized = json.dumps(values, separators=(',', ':')).encode('utf-8')
        return f'{dependency}-v2-{hashlib.sha256(serialized).hexdigest()}'

    def patch_digest(dependency):
        checkout = workspace / inputs[f'{dependency}-path']
        patch = (checkout / inputs[f'{dependency}-patch-path']).resolve()
        try:
            return hashlib.sha256(patch.read_bytes()).hexdigest()
        except OSError as error:
            raise ValueError(f'Cannot read {dependency} patch {patch}: {error.strerror}') from error

    if inputs['use-ffmpeg'].casefold() == 'true':
        keys['ffmpeg'] = make_key(
            'ffmpeg', ('Checkout FFmpeg', 'Compile FFmpeg', 'Install FFmpeg'),
            inputs['ffmpeg-configure'],
        )
    if inputs['use-obuparse'].casefold() == 'true':
        keys['obuparse'] = make_key('obuparse', ('Checkout Obuparse', 'Compile Obuparse'))
    if inputs['use-lsmash'].casefold() == 'true':
        keys['lsmash'] = make_key(
            'lsmash', ('Checkout L-SMASH', 'Compile L-SMASH'),
            inputs['lsmash-repository'], patch_digest('lsmash'),
            inputs['lsmash-install-prefix'], inputs['lsmash-cc'],
            inputs['lsmash-extra-cflags'], inputs['lsmash-extra-ldflags'],
            keys.get('obuparse'),
        )
    if inputs['use-gop-muxer'].casefold() == 'true':
        keys['gop-muxer'] = make_key(
            'gop-muxer', ('Checkout GOP muxer', 'Compile GOP muxer'),
            inputs['gop-muxer-repository'], patch_digest('gop-muxer'),
            keys.get('lsmash'), keys.get('obuparse'),
        )
    return keys


def main():
    try:
        inputs = json.loads(os.environ['X265_WINDOWS_DEPS_INPUTS'])
        workspace = Path(os.environ['GITHUB_WORKSPACE'])
        action = Path(os.environ['GITHUB_ACTION_PATH']) / 'action.yml'
        keys = dependency_cache_keys(inputs, workspace, action.read_text(encoding='utf-8'))
        with Path(os.environ['GITHUB_OUTPUT']).open('a', encoding='utf-8', newline='\n') as output:
            for name, value in keys.items():
                output.write(f'{name}={value}\n')
    except (KeyError, OSError, ValueError) as error:
        raise SystemExit(f'Could not determine Windows dependency cache keys: {error}') from error


if __name__ == '__main__':
    main()
