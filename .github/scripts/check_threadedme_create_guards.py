#!/usr/bin/env python3
import argparse
import re
from pathlib import Path


THREADEDME_TARGET = Path('source/encoder/threadedme.cpp')
ENCODER_TARGET = Path('source/encoder/encoder.cpp')


def check_threadedme(repo_root):
    path = repo_root / THREADEDME_TARGET
    if not path.is_file():
        return [(THREADEDME_TARGET.as_posix(), 0, 'missing file')]

    text = path.read_text(encoding='utf-8', errors='ignore')
    failures = []
    snippets = (
        'm_tld = new (std::nothrow) ThreadLocalData[m_tldCount];',
        'if (!m_tld)',
        'if (!m_tld[i].analysis.initSearch(*m_param, m_enc.m_scalingList))',
        'if (!m_tld[i].analysis.create(m_tld))',
        'for (int j = 0; j <= i; j++)',
        'm_tld[j].destroy();',
        'delete[] m_tld;',
        'm_tld = nullptr;',
        'm_tldCount = 0;',
        'return false;',
    )
    for snippet in snippets:
        if snippet not in text:
            failures.append((THREADEDME_TARGET.as_posix(), 0, f'missing ThreadedME create guardrail: {snippet}'))

    order = [
        'm_tld = new (std::nothrow) ThreadLocalData[m_tldCount];',
        'if (!m_tld)',
        'if (!m_tld[i].analysis.initSearch(*m_param, m_enc.m_scalingList))',
        'if (!m_tld[i].analysis.create(m_tld))',
        'for (int j = 0; j <= i; j++)',
        'm_tld[j].destroy();',
        'delete[] m_tld;',
        'm_tld = nullptr;',
        'm_tldCount = 0;',
        'return false;',
    ]
    positions = []
    search_from = 0
    for snippet in order:
        pos = text.find(snippet, search_from)
        positions.append(pos)
        if pos != -1:
            search_from = pos
    if any(pos == -1 for pos in positions) or positions != sorted(positions):
        failures.append((THREADEDME_TARGET.as_posix(), 0, 'ThreadedME::create must reject allocation/init failures and roll back partial thread-local state'))

    return failures


def check_encoder(repo_root):
    path = repo_root / ENCODER_TARGET
    if not path.is_file():
        return [(ENCODER_TARGET.as_posix(), 0, 'missing file')]

    text = path.read_text(encoding='utf-8', errors='ignore')
    failures = []

    def method_body(name):
        match = re.search(rf'^void Encoder::{name}\(\)\s*\{{(.*?)^\}}', text, re.MULTILINE | re.DOTALL)
        return match.group(1) if match else ''

    create = method_body('create')
    if 'if (!m_threadedME->create(rows, cols))' not in create:
        failures.append((ENCODER_TARGET.as_posix(), 0, 'missing threadedME create cleanup guardrail: if (!m_threadedME->create(rows, cols))'))
    elif not re.search(r'if \(!m_threadedME->create\(rows, cols\)\)\s*\{[^}]*m_param->bThreadedME = 0;', create):
        failures.append((ENCODER_TARGET.as_posix(), 0, 'Encoder::create must disable ThreadedME when creation fails'))

    # Bound worker pools retain proxies that refer to m_threadedME until shutdown.
    if re.search(r'delete\s+m_threadedME\s*;|X265_FREE\s*\(\s*m_threadedME\s*\)|m_threadedME\s*(?:->destroy\s*\(|=\s*nullptr)', create):
        failures.append((ENCODER_TARGET.as_posix(), 0, 'Encoder::create must keep ThreadedME alive until worker pools stop'))

    stop_jobs = method_body('stopJobs')
    destroy = method_body('destroy')
    stop_pos = stop_jobs.find('m_threadedME->stopJobs();')
    pools_pos = stop_jobs.find('m_threadPool[i].stopWorkers();')
    destroy_pos = destroy.find('m_threadedME->destroy();')
    delete_pos = destroy.find('delete m_threadedME;')
    if not (0 <= stop_pos < pools_pos and 0 <= destroy_pos < delete_pos):
        failures.append((ENCODER_TARGET.as_posix(), 0, 'Encoder shutdown must stop ThreadedME jobs and worker pools before destroying ThreadedME'))

    return failures


def check_repo(repo_root):
    repo_root = Path(repo_root)
    failures = []
    failures.extend(check_threadedme(repo_root))
    failures.extend(check_encoder(repo_root))
    return failures


def main():
    parser = argparse.ArgumentParser(description='Check ThreadedME create guards')
    parser.add_argument('repo_root', nargs='?', default='.')
    args = parser.parse_args()

    failures = check_repo(args.repo_root)
    if failures:
        for path, line, message in failures:
            if line:
                print(f'::error file={path},line={line}::{message}')
            else:
                print(f'::error file={path}::{message}')
        raise SystemExit(1)

    print('ThreadedME create guards validated')


if __name__ == '__main__':
    main()
