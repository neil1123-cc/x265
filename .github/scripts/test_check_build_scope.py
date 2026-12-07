#!/usr/bin/env python3
import json
from http.client import IncompleteRead
from contextlib import redirect_stdout
from io import BytesIO, StringIO
from pathlib import Path
from subprocess import CalledProcessError
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.parse import parse_qs, urlsplit

import plan_build_scope as scope


BASE, HEAD, MERGE = 'a' * 40, 'b' * 40, 'c' * 40
PUSH_REF, PR_REF = 'refs/heads/master', 'refs/pull/9/merge'
REPO = 'owner/x265'
PUSH = {'before': BASE, 'after': HEAD, 'ref': PUSH_REF, 'created': False, 'deleted': False}
PR = {'number': 9, 'pull_request': {
    'base': {'sha': BASE, 'ref': 'master', 'repo': {'full_name': REPO}},
    'head': {'sha': HEAD},
}}
SUMMARY_DIFF = b'M\0.github/scripts/write_workflow_summary.py\0M\0.github/workflows/summary.yml\0'
DIFF_COMMAND = ('diff', '--no-ext-diff', '--no-renames', '--name-status', '-z')
ENV = {'GITHUB_EVENT_NAME': 'push', 'GITHUB_REF': PUSH_REF, 'GITHUB_SHA': HEAD,
       'GITHUB_EVENT_PATH': 'unused', 'GITHUB_REPOSITORY': REPO,
       'GITHUB_API_URL': 'https://api.github.example', 'GH_TOKEN': 'fixture-token'}
RUN = {'id': 12, 'run_attempt': 2, 'head_sha': BASE, 'head_branch': 'master', 'event': 'push',
       'status': 'completed', 'conclusion': 'success'}


def api_response(data):
    return BytesIO(json.dumps(data).encode())


def api_jobs(names):
    jobs = [{'name': name, 'run_id': 12, 'run_attempt': 2, 'head_sha': BASE,
             'status': 'completed', 'conclusion': 'success'} for name in names]
    return {'total_count': len(jobs), 'jobs': jobs}


class BuildScopeTests(unittest.TestCase):
    def test_manual_modes_and_release_matrix(self):
        full = ['x86-64', 'haswell', 'skylake', 'alderlake', 'raptorlake', 'arrowlake', 'znver2', 'znver3', 'znver4', 'znver5']
        daily = ['x86-64', 'haswell', 'alderlake', 'znver4']
        for event, ref, requested, mode, cpus in (
            ('workflow_dispatch', PUSH_REF, '', 'full', full),
            ('workflow_dispatch', PUSH_REF, 'full', 'full', full),
            ('workflow_dispatch', PUSH_REF, 'daily', 'daily', daily),
            ('workflow_dispatch', PUSH_REF, 'daily-grouped', 'daily-grouped', daily[:-1]),
            ('workflow_dispatch', 'refs/tags/4.3', 'daily-grouped', 'full', full),
            ('push', 'refs/tags/4.3', '', 'full', full),
            ('push', PUSH_REF, 'daily-grouped', 'daily', daily),
            ('pull_request', PR_REF, 'full', 'daily', daily),
        ):
            with self.subTest(event=event, ref=ref, requested=requested):
                self.assertEqual(scope.build_configuration(event, ref, requested), {
                    'build-mode': mode, 'full': str(mode == 'full').lower(),
                    'target-cpus': json.dumps(cpus, separators=(',', ':')),
                })
        with self.assertRaisesRegex(SystemExit, 'Unknown Build mode'):
            scope.build_configuration('workflow_dispatch', PUSH_REF, 'unknown')

    def test_acceptance_rejects_missing_or_inconsistent_matrix_outputs(self):
        config = scope.build_configuration('workflow_dispatch', PUSH_REF, 'daily-grouped')
        needs = {name: {'result': 'success'} for name in scope.COMPILE_JOBS | scope.BASELINE_JOBS}
        needs[scope.PREPARATION]['outputs'] = {'summary-only': 'false'} | config
        scope.check_results(needs, 'workflow_dispatch', PUSH_REF, 'daily-grouped')
        for requested in ('full', 'daily', ''):
            with self.assertRaisesRegex(SystemExit, 'valid scope'):
                scope.check_results(needs, 'workflow_dispatch', PUSH_REF, requested)
        for key, value in (('build-mode', 'daily'), ('full', 'true'), ('target-cpus', '[]')):
            with self.subTest(key=key):
                wrong = needs | {scope.PREPARATION: {'result': 'success', 'outputs':
                    needs[scope.PREPARATION]['outputs'] | {key: value}}}
                with self.assertRaisesRegex(SystemExit, 'valid scope'):
                    scope.check_results(wrong, 'workflow_dispatch', PUSH_REF, 'daily-grouped')
        for event, ref in (('push', PUSH_REF), ('push', 'refs/tags/4.3')):
            with self.assertRaisesRegex(SystemExit, 'valid scope'):
                scope.check_results(needs, event, ref)

    def test_push_uses_exact_commit_pair_and_accepts_only_modified_summary_files(self):
        cases = (
            (SUMMARY_DIFF, True),
            (SUMMARY_DIFF + b'M\0source/x265.cpp\0', False),
            (SUMMARY_DIFF + b'M\0.github/workflows/build.yml\0', False),
            (b'D\0.github/scripts/test_check_workflow_summary.py\0', False),
            (b'A\0.github/workflows/summary.yml\0', False),
            (b'T\0.github/workflows/summary.yml\0', False),
            (b'R100\0other\0.github/workflows/summary.yml\0', False),
            (b'M\0.github/workflows/summary.yml', False),
            (b'', False),
        )
        for changes, expected in cases:
            with self.subTest(changes=changes), patch.object(scope, 'git', side_effect=[HEAD.encode(), b'', changes]) as git:
                self.assertEqual(scope.summary_change_base('push', PUSH_REF, HEAD, PUSH, REPO),
                                 ('master', BASE) if expected else None)
                git.assert_called_with(*DIFF_COMMAND, BASE, HEAD, '--')

    def test_pr_checks_raw_merge_commit_parents_before_diff(self):
        def commit(first, second):
            return f'tree {BASE}\nparent {first}\nparent {second}\n\nMerge\n'.encode()

        with patch.object(scope, 'git', side_effect=[MERGE.encode(), commit(BASE, HEAD), b'', SUMMARY_DIFF]) as git:
            self.assertEqual(scope.summary_change_base('pull_request', PR_REF, MERGE, PR, REPO), ('master', BASE))
            git.assert_called_with(*DIFF_COMMAND, BASE, MERGE, '--')
        for first, second in ((HEAD, BASE), (BASE, MERGE), (MERGE, HEAD)):
            with patch.object(scope, 'git', side_effect=[MERGE.encode(), commit(first, second)]) as git:
                self.assertIsNone(scope.summary_change_base('pull_request', PR_REF, MERGE, PR, REPO))
                self.assertEqual(git.call_count, 2)
        with patch.object(scope, 'git') as git:
            self.assertIsNone(scope.summary_change_base('pull_request', PR_REF, MERGE, PR, 'other/x265'))
            git.assert_not_called()

    def test_unknown_ranges_and_release_events_keep_original_scope(self):
        with patch.object(scope, 'git') as git:
            for event in (PUSH | {'before': '0' * 40}, PUSH | {'created': True},
                          PUSH | {'deleted': True}, PUSH | {'after': MERGE}):
                self.assertIsNone(scope.summary_change_base('push', PUSH_REF, HEAD, event, REPO))
            self.assertFalse(scope.planned_scope({'GITHUB_EVENT_NAME': 'push', 'GITHUB_REF': 'refs/tags/4.3'}))
            self.assertFalse(scope.planned_scope({'GITHUB_EVENT_NAME': 'workflow_dispatch', 'GITHUB_REF': PUSH_REF}))
            git.assert_not_called()

    def test_fetch_and_diff_failure_fall_back_to_compilation(self):
        failed = CalledProcessError(128, ['git', 'cat-file'])
        fetch_failed = CalledProcessError(128, ['git', 'fetch'], stderr=b'fatal: unable to access https://token@host/: SSL certificate problem')
        diff_failed = CalledProcessError(128, ['git', 'diff'], stderr=b'fatal: bad object')
        for responses, reason in (([HEAD.encode(), failed, fetch_failed], 'ssl certificate problem'),
                                  ([HEAD.encode(), b'', diff_failed], 'bad object')):
            with patch.object(Path, 'read_text', return_value=json.dumps(PUSH)), redirect_stdout(StringIO()) as output:
                with patch.object(scope, 'git', side_effect=responses) as git:
                    self.assertFalse(scope.planned_scope(ENV))
                    self.assertEqual(git.call_count, 3)
                self.assertIn(reason, output.getvalue())
                self.assertNotIn('token@host', output.getvalue())
        with patch.object(scope, 'git', side_effect=[HEAD.encode(), failed, b'', SUMMARY_DIFF]) as git:
            self.assertEqual(scope.summary_change_base('push', PUSH_REF, HEAD, PUSH, REPO), ('master', BASE))
            self.assertEqual(git.call_args_list[2].args[-5:], ('fetch', '--no-tags', '--depth=1', 'origin', BASE))

    def test_summary_only_requires_a_successful_build_on_the_exact_base(self):
        for runs in ([], [RUN | {'status': 'in_progress', 'conclusion': None}],
                     [RUN | {'conclusion': 'cancelled'}], [RUN | {'head_sha': HEAD}],
                     [RUN | {'head_branch': 'other'}]):
            with self.subTest(runs=runs), patch.object(Path, 'read_text', return_value=json.dumps(PUSH)):
                with patch.object(scope, 'git', side_effect=[HEAD.encode(), b'', SUMMARY_DIFF]):
                    with patch.object(scope, 'urlopen', return_value=api_response({'workflow_runs': runs})) as request:
                        self.assertFalse(scope.planned_scope(ENV))
                        url = urlsplit(request.call_args.args[0].full_url)
                        self.assertEqual(url.path, f'/repos/{REPO}/actions/workflows/build.yml/runs')
                        self.assertEqual(parse_qs(url.query), {'branch': ['master'], 'event': ['push'],
                                                               'head_sha': [BASE], 'per_page': ['1']})
        with patch.object(Path, 'read_text', return_value=json.dumps(PUSH)), redirect_stdout(StringIO()) as output:
            with patch.object(scope, 'git', side_effect=[HEAD.encode(), b'', SUMMARY_DIFF]):
                denied = HTTPError('https://fixture-token@example/', 403, 'Forbidden', {}, None)
                with patch.object(scope, 'urlopen', side_effect=denied):
                    self.assertFalse(scope.planned_scope(ENV))
            self.assertIn('HTTP 403', output.getvalue())
            self.assertNotIn('fixture-token', output.getvalue())

    def test_truncated_api_response_keeps_compilation_enabled(self):
        with patch.object(Path, 'read_text', return_value=json.dumps(PUSH)), redirect_stdout(StringIO()) as output:
            with patch.object(scope, 'git', side_effect=[HEAD.encode(), b'', SUMMARY_DIFF]):
                with patch.object(scope, 'urlopen', side_effect=IncompleteRead(b'partial response', 100)):
                    self.assertFalse(scope.planned_scope(ENV))
            self.assertIn('IncompleteRead', output.getvalue())

    def test_baseline_requires_acceptance_or_all_legacy_compile_jobs(self):
        new_jobs = scope.BASELINE_JOBS | {'build-acceptance'}
        old_jobs = scope.BASELINE_JOBS | (scope.COMPILE_JOBS - {'build'}) | scope.DAILY_BUILD_LEGS
        for jobs, expected in ((new_jobs, True), (old_jobs, True), (new_jobs - {scope.PREPARATION}, False),
                               (old_jobs - {'build (x86-64)'}, False)):
            with self.subTest(jobs=jobs):
                responses = (api_response({'workflow_runs': [RUN]}), api_response(api_jobs(jobs)))
                with patch.object(scope, 'urlopen', side_effect=responses) as request:
                    self.assertEqual(scope.baseline_passed(ENV, 'master', BASE), expected)
                    self.assertTrue(request.call_args.args[0].full_url.endswith('/runs/12/attempts/2/jobs?per_page=100'))
        data = api_jobs(new_jobs | old_jobs)
        next(job for job in data['jobs'] if job['name'] == 'build-acceptance')['conclusion'] = 'skipped'
        with patch.object(scope, 'urlopen', side_effect=(api_response({'workflow_runs': [RUN]}), api_response(data))):
            self.assertFalse(scope.baseline_passed(ENV, 'master', BASE))

    def test_acceptance_requires_the_planned_job_results(self):
        for event, ref, declared, skips in (
            ('push', PUSH_REF, 'true', scope.COMPILE_JOBS),
            ('push', PUSH_REF, 'false', set()),
            ('push', 'refs/tags/4.3', 'false', set()),
            ('workflow_dispatch', PUSH_REF, 'false', set()),
            ('pull_request', PR_REF, 'false', scope.PR_SKIPS),
            ('pull_request', PR_REF, 'true', scope.COMPILE_JOBS),
        ):
            with self.subTest(event=event, declared=declared):
                needs = {job: {'result': 'skipped' if job in skips else 'success'}
                         for job in scope.COMPILE_JOBS | {'validate-ci-guardrails', scope.PREPARATION}}
                needs[scope.PREPARATION]['outputs'] = {'summary-only': declared} | scope.build_configuration(event, ref)
                scope.check_results(needs, event, ref)
                for job, result in ((scope.PREPARATION, 'failure'), ('validate-ci-guardrails', 'cancelled'),
                                    ('linux-clang-sanitizers', 'success' if skips == scope.COMPILE_JOBS else 'skipped')):
                    wrong = needs | {job: needs[job] | {'result': result}}
                    with self.assertRaisesRegex(SystemExit, f'{job}: expected'):
                        scope.check_results(wrong, event, ref)
                if ref.startswith('refs/tags/') or event == 'workflow_dispatch':
                    needs[scope.PREPARATION]['outputs']['summary-only'] = 'true'
                    with self.assertRaisesRegex(SystemExit, 'unavailable'):
                        scope.check_results(needs, event, ref)


if __name__ == '__main__':
    unittest.main()
