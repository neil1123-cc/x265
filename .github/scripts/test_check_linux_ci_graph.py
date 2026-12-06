#!/usr/bin/env python3
from pathlib import Path

from check_ci_guards_helpers import load_yaml, workflow_jobs


def main():
    repo = Path(__file__).resolve().parents[2]
    path = Path('.github/workflows/ci.yml')
    jobs = workflow_jobs(load_yaml(repo, path), path)

    component_name = 'build-multilib-component'
    component = jobs[component_name]
    assert not component.get('needs'), 'Multi-lib components must start with the single-depth builds'
    variants = component['strategy']['matrix']['include']
    assert sorted((variant['depth'], variant['main12']) for variant in variants) == [(10, 'OFF'), (12, 'ON')], (
        'Multi-lib must build one Main10 component and one Main12 component'
    )
    build = next(
        step['run'] for step in component['steps']
        if step.get('name') == 'Build component (no CLI/API export)'
    )
    for arg in ('-DHIGH_BIT_DEPTH=ON', '-DMAIN12="$MAIN12"', '-DENABLE_CLI=OFF', '-DEXPORT_C_API=OFF'):
        assert arg in build, f'Multi-lib component build is missing {arg}'
    upload = next(step['with'] for step in component['steps'] if step.get('name') == 'Upload component library')
    assert upload['if-no-files-found'] == 'error'

    multilib = jobs['build-multilib']
    single_depth_builds = {'build-8bit', 'build-10bit', 'build-12bit'}
    assert set(multilib['needs']) == single_depth_builds | {component_name}, (
        'Multi-lib must wait for all single-depth builds and both components'
    )
    assert 'if' not in multilib, 'Multi-lib must use the default upstream success gate'
    for job in single_depth_builds:
        assert any('./test/TestBench' in step.get('run', '') for step in jobs[job]['steps']), f'{job} must run TestBench'
    downloads = {
        step['with']['name']: step['with']['path']
        for step in multilib['steps']
        if step.get('uses', '').startswith('actions/download-artifact@')
    }
    expected_downloads = {
        upload['name'].replace('${{ matrix.depth }}', str(depth)): f'build/multilib/{depth}bit'
        for depth in (10, 12)
    }
    assert downloads == expected_downloads, 'Multi-lib must consume its own two component libraries'
    final_upload = next(step for step in multilib['steps'] if step.get('with', {}).get('name') == 'x265-multilib')
    build_step = next(step for step in multilib['steps'] if step.get('name') == 'Build 8-bit multilib (links all three)')
    static_check = next(step for step in multilib['steps'] if step.get('name') == 'Merge and verify static Multi-lib archive')
    steps = multilib['steps']
    assert steps.index(build_step) < steps.index(static_check) < steps.index(final_upload), (
        'The standalone archive must be merged and verified between the Multi-lib build and upload'
    )
    assert 'if' not in static_check and not static_check.get('continue-on-error'), 'Static verification must gate upload'
    for archive in ('libx265.a', 'libx265_main10.a', 'libx265_main12.a'):
        assert f'ADDLIB {archive}' in static_check['run'].splitlines(), f'The standalone archive is missing {archive}'
    assert 'if' not in final_upload, 'The final artifact must only upload after a successful link and smoke check'
    assert 'build-multilib' in jobs['summary-report']['needs']
    print('Linux Multi-lib component and TestBench dependencies verified')


if __name__ == '__main__':
    main()
