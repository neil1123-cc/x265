#!/usr/bin/env python3
import argparse
import json
import os
import time
from urllib.parse import quote, urlencode
from urllib.request import Request, urlopen

from check_release_needs import REQUIRED_RELEASE_NEEDS


RELEASE_CPUS = (
    'x86-64', 'haswell', 'skylake', 'alderlake', 'raptorlake', 'arrowlake',
    'znver2', 'znver3', 'znver4', 'znver5',
)


def verify_tag(get, tag, sha):
    ref = get(f'/git/ref/tags/{quote(tag)}')
    if ref['ref'] != f'refs/tags/{tag}':
        raise RuntimeError(f'Unexpected tag reference: {ref["ref"]}')
    target = ref['object']
    seen = set()
    while target['type'] == 'tag' and target['sha'] not in seen:
        seen.add(target['sha'])
        target = get(f'/git/tags/{target["sha"]}')['object']
    if target['type'] != 'commit' or target['sha'] != sha:
        raise RuntimeError(f'Tag {tag} resolves to {target["sha"]}, expected {sha}')


def latest_run(get, workflow, tag, sha):
    query = urlencode({'event': 'push', 'branch': tag, 'head_sha': sha, 'per_page': 100})
    payload = get(f'/actions/workflows/{workflow}/runs?{query}')
    runs = payload['workflow_runs']
    if len(runs) < payload['total_count']:
        raise RuntimeError(f'Too many matching {workflow} runs to verify the latest')
    matching = (
        run for run in runs
        if run['event'] == 'push' and run['head_branch'] == tag and run['head_sha'] == sha
    )
    return max(matching, key=lambda run: run['run_number'], default=None)


def pending_jobs(get, workflow, run):
    run_id, attempt = run['id'], run['run_attempt']
    url = f'/actions/runs/{run_id}/jobs?filter=all&per_page=100'
    payload = get(url + '&page=1')
    jobs = payload['jobs']
    for page in range(2, (payload['total_count'] + 99) // 100 + 1):
        jobs.extend(get(f'{url}&page={page}')['jobs'])
    if len(jobs) < payload['total_count']:
        raise RuntimeError(f'Incomplete job list for run {run_id} attempt {attempt}')

    pending = set(REQUIRED_RELEASE_NEEDS[workflow]) - {'build'}
    pending.update(f'build ({cpu})' for cpu in RELEASE_CPUS)
    # Partial reruns keep unselected jobs. The matrix has a separate job per CPU.
    latest = {}
    for job in jobs:
        name = job['name']
        job_attempt = job['run_attempt']
        if name in ('publish-release', 'build') or job_attempt > attempt:
            continue
        if name not in latest or job_attempt > latest[name]['run_attempt']:
            latest[name] = job

    for name, job in latest.items():
        if job['status'] != 'completed':
            pending.add(name)
        elif job['conclusion'] == 'success':
            pending.discard(name)
        elif job['run_attempt'] < attempt and run['status'] != 'completed':
            pending.add(name)
        else:
            raise RuntimeError(f'Run {run_id} attempt {attempt}: {name} ended with {job["conclusion"]}')

    if pending and run['status'] == 'completed':
        raise RuntimeError(f'Run {run_id} attempt {attempt} is missing successful jobs: {", ".join(sorted(pending))}')
    return pending


def wait_for_peer(get, workflow, tag, sha, timeout=60 * 60):
    verify_tag(get, tag, sha)
    deadline = time.monotonic() + timeout
    last_status = None
    while time.monotonic() < deadline:
        run = latest_run(get, workflow, tag, sha)
        status = f'Waiting for a {workflow} push run for {tag} at {sha}'
        if run is not None:
            pending = pending_jobs(get, workflow, run)
            run_id, attempt = run['id'], run['run_attempt']
            if not pending:
                latest = latest_run(get, workflow, tag, sha)
                if latest and (latest['id'], latest['run_attempt']) == (run_id, attempt):
                    verify_tag(get, tag, sha)
                    print(f'{workflow} run {run_id} attempt {attempt} passed its release jobs', flush=True)
                    return
                status = f'Waiting for the latest {workflow} attempt after {run_id}/{attempt}'
            else:
                status = f'{workflow} run {run_id} attempt {attempt} waiting for {", ".join(sorted(pending))}'
        if status != last_status:
            print(status, flush=True)
            last_status = status
        time.sleep(max(0, min(30, deadline - time.monotonic())))
    raise RuntimeError(f'Timed out waiting for {workflow} release jobs for {tag} at {sha}')


def main():
    parser = argparse.ArgumentParser(description='Require a successful peer build for a new release tag')
    parser.add_argument('workflow', choices=REQUIRED_RELEASE_NEEDS)
    args = parser.parse_args()
    try:
        if os.environ['GITHUB_EVENT_NAME'] != 'push' or os.environ['GITHUB_REF_TYPE'] != 'tag':
            raise RuntimeError('Release verification requires a tag push')
        base = f'{os.environ["GITHUB_API_URL"]}/repos/{os.environ["GITHUB_REPOSITORY"]}'
        headers = {
            'Accept': 'application/vnd.github+json',
            'Authorization': f'Bearer {os.environ["GH_TOKEN"]}',
            'X-GitHub-Api-Version': '2022-11-28',
        }

        def get(path):
            with urlopen(Request(base + path, headers=headers), timeout=20) as response:
                return json.load(response)

        wait_for_peer(get, args.workflow, os.environ['GITHUB_REF_NAME'], os.environ['GITHUB_SHA'])
    except (KeyError, OSError, RuntimeError, ValueError) as error:
        raise SystemExit(f'Release verification failed: {error}') from error


if __name__ == '__main__':
    main()
