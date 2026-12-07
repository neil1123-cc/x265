#!/usr/bin/env python3
import unittest
from unittest.mock import patch

from check_release_needs import REQUIRED_RELEASE_NEEDS
from wait_for_release_peer import RELEASE_CPUS, wait_for_peer


TAG = '4.3'
SHA = 'a' * 40
BUILD = 'build.yml'
PROFILING = 'build-profiling.yml'
RELEASE_GROUP = f'x265-release-refs/tags/{TAG}'


def run(number, *, attempt=1, status='in_progress', **fields):
    return {
        'id': number, 'run_number': number, 'run_attempt': attempt, 'status': status,
        'event': 'push', 'head_branch': TAG, 'head_sha': SHA, **fields,
    }


def jobs(workflow, attempt=1):
    names = [name for name in REQUIRED_RELEASE_NEEDS[workflow] if name != 'build']
    names.extend(f'build ({cpu})' for cpu in RELEASE_CPUS)
    return [dict(name=name, status='completed', conclusion='success', run_attempt=attempt) for name in names]


class FixtureAPI:
    def __init__(self, runs, run_jobs, tag_objects=None, *, group_members=()):
        self.runs = runs
        self.run_jobs = run_jobs
        self.tag_objects = iter(tag_objects or [dict(type='commit', sha=SHA)] * 2)
        self.requested_runs = []
        self.group_members = group_members
        self.concurrency_requests = []

    def get(self, path):
        if path == f'/git/ref/tags/{TAG}':
            return {'ref': f'refs/tags/{TAG}', 'object': next(self.tag_objects)}
        if path == f'/git/tags/{"b" * 40}':
            return {'object': {'type': 'commit', 'sha': SHA}}
        if path.startswith('/actions/workflows/'):
            return {'workflow_runs': self.runs, 'total_count': len(self.runs)}
        if path.startswith('/actions/runs/'):
            number = int(path.split('/')[3])
            if path.endswith('/concurrency_groups?per_page=100'):
                self.concurrency_requests.append(number)
                return {'concurrency_groups': [{'group_name': RELEASE_GROUP, 'group_members': self.group_members}]}
            self.requested_runs.append(number)
            run_jobs = self.run_jobs[number]
            return {'jobs': run_jobs, 'total_count': len(run_jobs)}
        raise AssertionError(path)


class ReleasePeerTest(unittest.TestCase):
    def test_final_summary_does_not_block_peer_publication(self):
        for status, conclusion in (('queued', None), ('completed', 'failure')):
            with self.subTest(status=status):
                reports = [dict(name='summary-report / CI Summary', status=status,
                                conclusion=conclusion, run_attempt=1)]
                api = FixtureAPI([run(5)], {5: [*jobs(PROFILING), *reports]})
                wait_for_peer(api.get, PROFILING, TAG, SHA)
                self.assertEqual(api.requested_runs, [5])

    def test_build_acceptance_must_succeed_before_peer_publication(self):
        build_jobs = jobs(BUILD)
        acceptance = next(job for job in build_jobs if job['name'] == 'build-acceptance')
        acceptance['conclusion'] = 'skipped'
        api = FixtureAPI([run(5)], {5: build_jobs})
        with self.assertRaisesRegex(RuntimeError, 'build-acceptance ended with skipped'):
            wait_for_peer(api.get, BUILD, TAG, SHA)

    def test_current_tag_attempt_passes_without_peer_publisher(self):
        peers = [
            run(5, attempt=2), run(6, head_sha='c' * 40), run(7, event='workflow_dispatch'),
            run(8, head_branch='master'),
        ]
        attempt_jobs = jobs(PROFILING, 2)
        attempt_jobs.append(dict(name='publish-release', status='in_progress', conclusion=None, run_attempt=2))
        annotated = {'type': 'tag', 'sha': 'b' * 40}
        api = FixtureAPI(peers, {5: attempt_jobs}, [annotated, annotated])
        wait_for_peer(api.get, PROFILING, TAG, SHA)
        self.assertEqual(api.requested_runs, [5])
        self.assertEqual(api.concurrency_requests, [])

    def test_partial_rerun_reuses_successful_jobs_from_the_same_run(self):
        first = jobs(BUILD)
        first.append(dict(name='build', status='completed', conclusion='cancelled', run_attempt=1))
        sanitizer = next(job for job in first if job['name'] == 'linux-clang-sanitizers')
        sanitizer['conclusion'] = 'failure'
        retried = dict(sanitizer, run_attempt=2, conclusion='success')
        publisher = dict(name='publish-release', id=102, status='pending', conclusion=None, run_attempt=2)
        api = FixtureAPI([run(5, attempt=2)], {5: [*first, retried, publisher]}, group_members=[
            {'run_id': 4, 'job_id': 101, 'status': 'in_progress'},
            {'run_id': 5, 'job_id': 102, 'status': 'pending'},
        ])
        wait_for_peer(api.get, BUILD, TAG, SHA)
        self.assertEqual(api.concurrency_requests, [5])

    def test_completed_successful_partial_rerun_does_not_need_queue(self):
        first = jobs(BUILD)
        retried = dict(first[0], run_attempt=2)
        api = FixtureAPI([run(5, attempt=2, status='completed', conclusion='success')], {5: [*first, retried]})
        wait_for_peer(api.get, BUILD, TAG, SHA)
        self.assertEqual(api.concurrency_requests, [])

    def test_running_publisher_only_rerun_does_not_need_queue(self):
        publisher = dict(name='publish-release', id=102, status='in_progress', conclusion=None,
                         run_attempt=2, runner_id=12)
        api = FixtureAPI([run(5, attempt=2)], {5: [*jobs(PROFILING), publisher]})
        wait_for_peer(api.get, PROFILING, TAG, SHA)
        self.assertEqual(api.concurrency_requests, [])

    def test_latest_attempt_failure_blocks_an_older_success(self):
        first = jobs(BUILD)
        sanitizer = next(job for job in first if job['name'] == 'linux-clang-sanitizers')
        for conclusion in ('failure', 'cancelled', 'skipped'):
            with self.subTest(conclusion=conclusion):
                retried = dict(sanitizer, run_attempt=2, conclusion=conclusion)
                api = FixtureAPI([run(5, attempt=2), run(4)], {5: [retried, *first]})
                with self.assertRaisesRegex(RuntimeError, f'linux-clang-sanitizers ended with {conclusion}'):
                    wait_for_peer(api.get, BUILD, TAG, SHA)
                self.assertEqual(api.requested_runs, [5])

    def test_completed_attempt_missing_a_cpu_cannot_publish(self):
        api = FixtureAPI([run(5, status='completed')], {5: jobs(PROFILING)[:-1]})
        with self.assertRaisesRegex(RuntimeError, r'missing successful jobs: build \(znver5\)'):
            wait_for_peer(api.get, PROFILING, TAG, SHA)

    def test_new_attempt_observed_before_upload_rechecks_jobs(self):
        first = jobs(PROFILING)
        retry = dict(first[0], run_attempt=2, status='queued', conclusion=None)
        api = FixtureAPI([run(5)], {5: first})

        def get(path):
            response = api.get(path)
            if path.startswith('/actions/workflows/'):
                api.runs = [run(5, attempt=2)]
            elif path.startswith('/actions/runs/'):
                api.run_jobs[5] = [*first, retry]
            return response

        with patch('wait_for_release_peer.time.monotonic', side_effect=[0, 0, 0, 1, 1, 2]), \
                patch('wait_for_release_peer.time.sleep'):
            with self.assertRaisesRegex(RuntimeError, 'Timed out waiting for build-profiling.yml'):
                wait_for_peer(get, PROFILING, TAG, SHA, timeout=2)
        self.assertEqual(api.requested_runs, [5, 5])

    def test_new_jobs_can_appear_before_attempt_number_changes(self):
        first = jobs(PROFILING)
        retry = dict(first[0], run_attempt=2, status='queued', conclusion=None)
        api = FixtureAPI([run(5)], {5: [*first, retry]})
        with patch('wait_for_release_peer.time.monotonic', side_effect=[0, 0, 0, 1]), \
                patch('wait_for_release_peer.time.sleep'):
            with self.assertRaisesRegex(RuntimeError, 'Timed out waiting for build-profiling.yml'):
                wait_for_peer(api.get, PROFILING, TAG, SHA, timeout=1)
        self.assertEqual(api.requested_runs, [5])

    def test_attempt_number_can_change_before_its_jobs_are_visible(self):
        api = FixtureAPI([run(5, attempt=2)], {5: jobs(PROFILING)})
        with patch('wait_for_release_peer.time.monotonic', side_effect=[0, 0, 0, 1]), \
                patch('wait_for_release_peer.time.sleep'):
            with self.assertRaisesRegex(RuntimeError, 'Timed out waiting for build-profiling.yml'):
                wait_for_peer(api.get, PROFILING, TAG, SHA, timeout=1)
        self.assertEqual(api.requested_runs, [5])

    def test_publisher_from_earlier_attempt_cannot_authorize_reuse(self):
        old_publisher = dict(name='publish-release', id=101, status='completed', conclusion='success',
                             run_attempt=1, runner_id=12)
        new_publisher = dict(old_publisher, id=102, status='queued', conclusion=None, run_attempt=2, runner_id=None)
        for publishers in ([old_publisher], [old_publisher, new_publisher]):
            with self.subTest(publishers=publishers):
                api = FixtureAPI([run(5, attempt=2)], {5: [*jobs(PROFILING), *publishers]}, group_members=[
                    {'run_id': 5, 'job_id': 101, 'status': 'pending'},
                ])
                with patch('wait_for_release_peer.time.monotonic', side_effect=[0, 0, 0, 1]), \
                        patch('wait_for_release_peer.time.sleep'):
                    with self.assertRaisesRegex(RuntimeError, 'Timed out waiting for build-profiling.yml'):
                        wait_for_peer(api.get, PROFILING, TAG, SHA, timeout=1)

    def test_cancelled_attempt_cannot_reuse_only_old_jobs(self):
        api = FixtureAPI([run(5, attempt=2, status='completed', conclusion='cancelled')], {5: jobs(PROFILING)})
        with self.assertRaisesRegex(RuntimeError, 'missing successful jobs: current attempt release prerequisites'):
            wait_for_peer(api.get, PROFILING, TAG, SHA)
        self.assertEqual(api.concurrency_requests, [])

    def test_missing_peer_times_out(self):
        api = FixtureAPI([], {})
        with patch('wait_for_release_peer.time.monotonic', side_effect=[0, 0, 0, 1]), \
                patch('wait_for_release_peer.time.sleep') as sleep:
            with self.assertRaisesRegex(RuntimeError, 'Timed out waiting for build.yml'):
                wait_for_peer(api.get, BUILD, TAG, SHA, timeout=1)
        sleep.assert_called_once_with(1)

    def test_tag_move_after_peer_success_blocks_publish(self):
        api = FixtureAPI([run(5)], {5: jobs(BUILD)}, [
            {'type': 'commit', 'sha': SHA}, {'type': 'commit', 'sha': 'd' * 40},
        ])
        with self.assertRaisesRegex(RuntimeError, f'Tag 4.3 resolves to .*expected {SHA}'):
            wait_for_peer(api.get, BUILD, TAG, SHA)


if __name__ == '__main__':
    unittest.main()
