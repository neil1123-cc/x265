#!/usr/bin/env python3
import json
from http.client import HTTPException
import os
from pathlib import Path
import re
from subprocess import PIPE, CalledProcessError, SubprocessError, check_output
import sys
from urllib.error import HTTPError
from urllib.parse import quote, urlencode
from urllib.request import Request, urlopen


SUMMARY_FILES = {
    b'.github/scripts/write_workflow_summary.py',
    b'.github/scripts/test_check_workflow_summary.py',
    b'.github/workflows/summary.yml',
}
PR_SKIPS = {'build', 'cxx20-warning-scan'}
COMPILE_JOBS = PR_SKIPS | {
    'cxx20-gcc-compile-commands', 'cxx20-linux-gcc-compile-commands', 'linux-clang-sanitizers',
}
PREPARATION = 'validate-deps-cache-suffix'
BASELINE_JOBS = {PREPARATION, 'validate-ci-guardrails'}
DAILY_BUILD_LEGS = {'build (x86-64)', 'build (haswell)', 'build (alderlake)', 'build (znver4)'}
CPU_TARGETS = {
    'full': ['x86-64', 'haswell', 'skylake', 'alderlake', 'raptorlake', 'arrowlake', 'znver2', 'znver3', 'znver4', 'znver5'],
    'daily': ['x86-64', 'haswell', 'alderlake', 'znver4'],
    'daily-grouped': ['x86-64', 'haswell', 'alderlake'],
}
GIT = ('C:/Program Files/Git/cmd/git.exe',) if os.name == 'nt' else ('git',)


def git(*args):
    return check_output([*GIT, *args], stderr=PIPE, timeout=45)


def commit_sha(value):
    return isinstance(value, str) and re.fullmatch(r'[0-9a-f]{40}', value) is not None and value != '0' * 40


def summary_change_base(event_name, ref, sha, event, repository):
    if event_name == 'push' and ref.startswith('refs/heads/'):
        if event['ref'] != ref or event['after'] != sha or event['created'] or event['deleted']:
            return None
        branch = ref.removeprefix('refs/heads/')
        base, pr_head = event['before'], None
    elif event_name == 'pull_request' and ref == f"refs/pull/{event['number']}/merge":
        pr_base = event['pull_request']['base']
        if pr_base['repo']['full_name'] != repository:
            return None
        branch, base = pr_base['ref'], pr_base['sha']
        pr_head = event['pull_request']['head']['sha']
        if not commit_sha(pr_head):
            return None
    else:
        return None
    if not branch or not commit_sha(base) or not commit_sha(sha) or git('rev-parse', 'HEAD').strip() != sha.encode():
        return None
    if pr_head:
        # Shallow checkouts still store the raw merge commit's original parents.
        headers = git('cat-file', 'commit', sha).split(b'\n\n', 1)[0].splitlines()
        parents = [line[7:] for line in headers if line.startswith(b'parent ')]
        if parents != [base.encode(), pr_head.encode()]:
            return None
    try:
        git('cat-file', '-e', f'{base}^{{commit}}')
    except CalledProcessError:
        tls_config = ('-c', 'http.sslbackend=openssl') if os.name == 'nt' else ()
        git(*tls_config, 'fetch', '--no-tags', '--depth=1', 'origin', base)
    changes = git('diff', '--no-ext-diff', '--no-renames', '--name-status', '-z', base, sha, '--')
    fields = changes.split(b'\0')
    if (len(fields) >= 3 and len(fields) % 2 == 1 and fields[-1] == b''
            and all(status == b'M' and path in SUMMARY_FILES
                    for status, path in zip(fields[:-1:2], fields[1::2]))):
        return branch, base
    return None


def baseline_passed(env, branch, sha):
    api = f"{env['GITHUB_API_URL']}/repos/{quote(env['GITHUB_REPOSITORY'], safe='/')}/actions"
    headers = {'Authorization': f"Bearer {env['GH_TOKEN']}", 'Accept': 'application/vnd.github+json'}

    def get(path):
        with urlopen(Request(api + path, headers=headers), timeout=10) as response:
            return json.load(response)

    # A Summary-only push can cancel its predecessor before that predecessor compiles.
    query = urlencode({'event': 'push', 'branch': branch, 'head_sha': sha, 'per_page': 1})
    runs = get(f'/workflows/build.yml/runs?{query}')['workflow_runs']
    if not runs:
        return False
    run = runs[0]
    if (run['head_sha'], run['head_branch'], run['event'], run['status'], run['conclusion']) != (
            sha, branch, 'push', 'completed', 'success'):
        return False
    run_id, attempt = int(run['id']), int(run['run_attempt'])
    data = get(f'/runs/{run_id}/attempts/{attempt}/jobs?per_page=100')
    jobs = {job['name']: job for job in data['jobs']}
    if not jobs or len(jobs) != data['total_count'] or len(jobs) != len(data['jobs']):
        return False
    required = BASELINE_JOBS | ({'build-acceptance'} if 'build-acceptance' in jobs
                                else (COMPILE_JOBS - {'build'}) | DAILY_BUILD_LEGS)
    return all(name in jobs and
               (jobs[name]['run_id'], jobs[name]['run_attempt'], jobs[name]['head_sha'],
                jobs[name]['status'], jobs[name]['conclusion']) == (run_id, attempt, sha, 'completed', 'success')
               for name in required)


def planned_scope(env):
    event_name, ref = env['GITHUB_EVENT_NAME'], env['GITHUB_REF']
    if event_name not in {'push', 'pull_request'} or ref.startswith('refs/tags/'):
        return False
    try:
        event = json.loads(Path(env['GITHUB_EVENT_PATH']).read_text(encoding='utf-8'))
        base = summary_change_base(event_name, ref, env['GITHUB_SHA'], event, env['GITHUB_REPOSITORY'])
        if base is None:
            return False
        if baseline_passed(env, *base):
            return True
        print(f'Build has not verified base commit {base[1]}. Running the original build scope.')
        return False
    except CalledProcessError as error:
        operation = next((name for name in ('rev-parse', 'cat-file', 'fetch', 'diff') if name in error.cmd), 'command')
        # Remote diagnostics may contain credentials. Report known reasons without echoing arbitrary stderr.
        diagnostics = (error.stderr or b'').decode('utf-8', errors='replace').casefold()
        reason = next((reason for reason in ('authentication failed', 'ssl certificate problem', 'could not resolve host',
                                            'not our ref', 'bad object', 'invalid revision range')
                       if reason in diagnostics), 'no recognized diagnostic')
        print(f'Could not verify the changed paths: git {operation} exited {error.returncode} ({reason}). Running the original build scope.')
        return False
    except HTTPError as error:
        print(f'Could not verify the Build baseline: HTTP {error.code}. Running the original build scope.')
        return False
    except (HTTPException, KeyError, OSError, SubprocessError, TypeError, ValueError) as error:
        print(f'Could not verify the Build scope: {type(error).__name__}. Running the original build scope.')
        return False


def build_configuration(event_name, ref, requested=''):
    if ref.startswith('refs/tags/'):
        mode = 'full'
    elif event_name == 'workflow_dispatch':
        mode = requested or 'full'
    else:
        mode = 'daily'
    if mode not in CPU_TARGETS:
        raise SystemExit(f'Unknown Build mode: {mode}')
    return {'build-mode': mode, 'full': str(mode == 'full').lower(),
            'target-cpus': json.dumps(CPU_TARGETS[mode], separators=(',', ':'))}


def check_results(needs, event_name, ref, requested=''):
    preparation = needs.get(PREPARATION, {})
    outputs = preparation.get('outputs', {})
    scope = outputs.get('summary-only')
    if preparation.get('result') == 'success':
        expected_config = build_configuration(event_name, ref, requested)
        if scope not in {'true', 'false'} or any(outputs.get(key) != value for key, value in expected_config.items()):
            raise SystemExit('Build preflight did not produce a valid scope')
    expected_skips = set()
    if scope == 'true':
        if not ((event_name == 'push' and ref.startswith('refs/heads/'))
                or (event_name == 'pull_request' and ref.startswith('refs/pull/') and ref.endswith('/merge'))):
            raise SystemExit('Summary-only scope is unavailable for this event')
        expected_skips = COMPILE_JOBS
    elif event_name == 'pull_request':
        expected_skips = PR_SKIPS
    errors = []
    for job in sorted(COMPILE_JOBS | BASELINE_JOBS):
        actual = needs.get(job, {}).get('result')
        expected = 'skipped' if job in expected_skips else 'success'
        if actual != expected:
            errors.append(f'{job}: expected {expected}, got {actual}')
    if errors:
        raise SystemExit('\n'.join(errors))
    print('All Build jobs matched the planned scope.')


if __name__ == '__main__':
    if sys.argv[1:] == ['plan']:
        config = build_configuration(os.environ['GITHUB_EVENT_NAME'], os.environ['GITHUB_REF'],
                                     os.environ.get('BUILD_MODE_INPUT', ''))
        result = str(planned_scope(os.environ)).lower()
        with Path(os.environ['GITHUB_OUTPUT']).open('a', encoding='utf-8') as output:
            print(f'summary-only={result}', file=output)
            for key, value in config.items():
                print(f'{key}={value}', file=output)
        print(f'Build scope summary-only={result}, mode={config["build-mode"]}')
    elif sys.argv[1:] == ['verify']:
        check_results(json.loads(os.environ['BUILD_NEEDS_JSON']), os.environ['GITHUB_EVENT_NAME'], os.environ['GITHUB_REF'],
                      os.environ.get('BUILD_MODE_INPUT', ''))
    else:
        raise SystemExit('Use plan or verify')
