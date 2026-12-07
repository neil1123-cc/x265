#!/usr/bin/env python3
from pathlib import Path

from check_ci_guards_helpers import load_yaml, workflow_jobs


def assert_single_depth_builds(jobs):
    assert jobs['test-video-and-validation']['needs'] == 'build-8bit'

    for depth in (8, 10, 12):
        build = jobs[f'build-{depth}bit']
        assert build['env']['BIT_DEPTH'] == str(depth)
        assert not build.get('needs') and 'strategy' not in build, f'{depth}-bit needs its own root build job'
        steps = build['steps']
        builds = [step for step in steps if step.get('name') == 'Build']
        assert len(builds) == 1
        build_step, = builds
        assert not build_step.get('continue-on-error')
        bench = [line.strip() for line in build_step['run'].splitlines() if './test/TestBench' in line]
        assert bench == ['./test/TestBench --nobench'], f'{depth}-bit must run all TestBench correctness checks'
        uploads = [step for step in steps if step.get('uses', '').startswith('actions/upload-artifact@')]
        expected = [(f'x265-{depth}bit', f'build/{depth}bit/x265')]
        if depth == 8:
            expected.append(('lib-8bit', 'build/8bit/libx265.a'))
        observed = []
        for upload in uploads:
            assert steps.index(build_step) < steps.index(upload) and 'if' not in upload
            options = upload['with']
            assert options['if-no-files-found'] == 'error' and options['overwrite'] is True
            assert options['retention-days'] == 3
            observed.append(tuple(options[key].replace('${{ env.BIT_DEPTH }}', str(depth)) for key in ('name', 'path')))
        assert observed == expected, f'{depth}-bit artifact names or paths changed: {observed}'


def assert_apt_archives(workflow):
    archive_dir = workflow['env']['APT_ARCHIVES']
    assert archive_dir == '/tmp/x265-apt-archives'
    writers = {'build-8bit', 'test-short-suites'}
    for job_id, job in workflow['jobs'].items():
        if job_id == 'summary-report':
            continue
        steps = job['steps']
        caches = [step for step in steps if step.get('with', {}).get('key', '').startswith('apt-')]
        assert len(caches) == 1, f'{job_id} must restore its package cache once'
        cache, = caches
        group = 'build' if job_id.startswith('build-') else 'test'
        assert cache['with'] == {'path': f'{archive_dir}/*.deb', 'key': f'apt-{group}-ubuntu-24.04-v3'}
        action = 'actions/cache@v5' if job_id in writers else 'actions/cache/restore@v5'
        assert cache['uses'] == action, f'{job_id} must keep one cache writer per package set'
        install = next(step for step in steps if step.get('name', '').startswith('Install '))
        assert steps.index(cache) < steps.index(install)
        assert not install.get('continue-on-error') and 'if' not in install
        script = install['run']
        assert 'install -d -m 755 "$APT_ARCHIVES"' in script
        assert 'sudo apt-get update -qq' in script
        assert (
            'sudo env NEEDRESTART_SUSPEND=1 apt-get '
            '-o Dir::Cache::archives="$APT_ARCHIVES" -o APT::Keep-Downloaded-Packages=true'
        ) in script, f'{job_id} must suspend restart scanning only during installation'
        if group == 'test':
            assert 'install -y -qq --no-install-recommends libnuma1 ffmpeg' in script
        assert not any(step.get('name') in {'Pre-populate apt cache', 'Prepare apt cache'} for step in steps)


def main():
    repo = Path(__file__).resolve().parents[2]
    path = Path('.github/workflows/ci.yml')
    workflow = load_yaml(repo, path)
    jobs = workflow_jobs(workflow, path)
    assert workflow['env']['X265_NASM_CACHE_DIR'] == workflow['env']['CCACHE_DIR'] + '/nasm'
    assert_single_depth_builds(jobs)
    assert_apt_archives(workflow)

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
    summary_name = 'summary-report'
    summary = jobs[summary_name]
    assert set(summary['needs']) == jobs.keys() - {summary_name}, 'Summary must report every upstream job'
    assert summary['if'] == 'always()', 'Summary must run after failures and skips'
    assert summary['uses'] == './.github/workflows/summary.yml'
    assert summary['with']['needs-json'] == '${{ toJSON(needs) }}'

    short_job_id = 'test-short-suites'
    short_job = jobs[short_job_id]
    assert set(short_job['needs']) == single_depth_builds
    assert short_job['if'] == (
        "!cancelled() && (needs.build-8bit.result == 'success' || "
        "(needs.build-10bit.result == 'success' && needs.build-12bit.result == 'success'))"
    ), 'Run available short suites even when another depth fails to build'
    assert not short_job.get('continue-on-error'), 'Short suite failures must fail the job'
    short_steps = short_job['steps']
    short_downloads = [
        (step['id'], step['with']['name'], step['with']['path']) for step in short_steps
        if step.get('uses', '').startswith('actions/download-artifact@')
    ]
    assert short_downloads == [
        ('download-8bit', 'x265-8bit', 'dist'),
        ('download-10bit', 'x265-10bit', 'dist/10bit'),
        ('download-12bit', 'x265-12bit', 'dist/12bit'),
    ], 'Short suites must use one CLI download per bit depth'
    assert sum(step.get('name') == 'Install runtime dependencies' for step in short_steps) == 1
    by_id = {step['id']: step for step in short_steps if 'id' in step}
    fixtures = by_id['prepare-test-fixtures']
    assert by_id['download-8bit']['if'] == "${{ needs.build-8bit.result == 'success' }}"
    assert fixtures['if'] == "${{ steps.download-8bit.outcome == 'success' }}"
    assert by_id['download-10bit']['if'] == (
        "!cancelled() && steps.install-runtime-dependencies.outcome == 'success' && "
        "needs.build-10bit.result == 'success' && needs.build-12bit.result == 'success'"
    ), 'High bit depth downloads need both builds and shared setup, even if an 8-bit step failed'
    assert by_id['download-12bit']['if'] == "${{ !cancelled() && steps.download-10bit.outcome == 'success' }}"
    assert by_id['high-depth-encoding']['if'] == "${{ !cancelled() && steps.download-12bit.outcome == 'success' }}"
    report = next(step for step in short_steps if step.get('name') == 'Write short suite summaries')
    assert report['if'] == 'always()', 'The short suite reports must run after failures or skips'
    assert 'test-10bit-12bit-encoding' not in jobs, 'High bit depth encoding must use the shared runner'
    for suite in ('cli-presets', 'rate-control', 'analysis-save-load', 'threading', 'encoding-features', 'high-depth-encoding'):
        assert f'test-{suite}' not in jobs, f'{suite} must use the shared runner'
        suite_step = by_id[suite]
        if suite == 'high-depth-encoding':
            assert short_steps.index(by_id['download-12bit']) < short_steps.index(suite_step)
            assert 'cd testdata/high-depth-encoding || exit 1' in suite_step['run'].splitlines()
        else:
            assert short_steps.index(fixtures) < short_steps.index(suite_step)
            assert suite_step['if'] == "${{ !cancelled() && steps.prepare-test-fixtures.outcome == 'success' }}", (
                f'{suite} must run after setup even if an earlier suite failed'
            )
            assert suite_step['working-directory'] == f'testdata/{suite}', f'{suite} needs isolated outputs and logs'
        assert short_steps.index(suite_step) < short_steps.index(report)
        assert not suite_step.get('continue-on-error'), f'{suite} failure must fail the job'
        outcome = '${{ steps.' + suite + '.outcome }}'
        assert f"'{outcome}' '{suite}'" in report['run'], f'The report must show the {suite} outcome'

    for job_id, job in jobs.items():
        if job_id.startswith('build-'):
            script = next(step['run'] for step in job['steps'] if step.get('name', '').startswith('Build'))
            assert '/usr/lib/ccache' not in script, 'Use CMake launchers without wrapping the compiler a second time'
            for language in ('C', 'CXX'):
                assert f'-DCMAKE_{language}_COMPILER_LAUNCHER=ccache' in script
            assert 'cmake -G Ninja ' in script
            assert '-DCMAKE_USER_MAKE_RULES_OVERRIDE_ASM="$GITHUB_WORKSPACE/.github/scripts/nasm_ci_rules.cmake"' in script
            assert script.index('ccache --zero-stats') < script.index('cmake --build . --parallel') < script.index('ccache --show-stats')
        if not job_id.startswith('test-') or job_id == short_job_id:
            continue
        steps = job['steps']
        tests = next(step for step in steps if step.get('id') == 'run-tests')
        report = next(step for step in steps if step.get('name') == 'Write step summary')
        assert steps.index(tests) < steps.index(report) and report['if'] == 'always()'
        assert 'steps.run-tests.outcome' in report['run'], f'{job_id} must report the test step outcome'
        assert not any(step.get('with', {}).get('name', '').startswith('summaries-') for step in steps)
    print('Linux Multi-lib, TestBench, short suites, and Summary dependencies verified')


if __name__ == '__main__':
    main()
