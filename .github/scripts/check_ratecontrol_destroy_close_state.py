#!/usr/bin/env python3
import argparse
from pathlib import Path


TARGET = Path('source/encoder/ratecontrol.cpp')
FORBIDDEN_SNIPPETS = (
    'ferror(file) || fclose(file)',
    'ferror(m_statFileOut) || fclose(m_statFileOut)',
    'ferror(m_cutreeStatFileOut) || fclose(m_cutreeStatFileOut)',
    'ferror(m_cutreeStatFileIn) || fclose(m_cutreeStatFileIn)',
    'x265_unlink(fileName);',
    'x265_unlink(newFileName);',
)
REQUIRED_SNIPPETS = (
    'bool closeFailed = ferror(file) != 0;',
    'if (fclose(file))',
    'closeFailed = true;',
    'file = nullptr;',
    'if (closeFailed)',
    'return !closeFailed;',
    'm_statsFinishedOk = statsClosed && cutreeClosed && !m_statsWriteFailed;',
    'if (error && cutreePublished)',
    'fs::rename(backup, cutree, rollbackError);',
    'finishStats(false);',
    'bool closeFailed = ferror(m_cutreeStatFileIn) != 0;',
    'if (fclose(m_cutreeStatFileIn))',
    'closeFailed = true;',
    'if (closeFailed)',
    'x265_log_file(m_param, X265_LOG_WARNING, "failed to close cutree input stats file \\"%s\\"\\n", cutreeFileName ? cutreeFileName : fileName);',
    'char *cutreeFileName = strcatFilename(fileName, ".cutree");',
    'X265_FREE(cutreeFileName);',
    'unmapCutreeStats();',
)


def check_repo(repo_root):
    repo_root = Path(repo_root)
    path = repo_root / TARGET
    if not path.is_file():
        return [(TARGET.as_posix(), 0, 'missing file')]

    text = path.read_text(encoding='utf-8', errors='ignore')
    region_start = text.find('bool RateControl::closeStats(bool encodeComplete)')
    region_end = text.find('bool RateControl::splitdeltaPOC', region_start)
    region = text[region_start:region_end] if -1 not in (region_start, region_end) else text
    failures = []
    for snippet in FORBIDDEN_SNIPPETS:
        if snippet in region:
            failures.append((TARGET.as_posix(), 0, f'forbidden ratecontrol destroy short-circuit close regression: {snippet}'))
    for snippet in REQUIRED_SNIPPETS:
        if snippet not in region:
            failures.append((TARGET.as_posix(), 0, f'missing ratecontrol destroy close guardrail: {snippet}'))

    stat_close = region.find('const bool statsClosed = closeOutput(m_statFileOut, "");')
    cutree_close = region.find('const bool cutreeClosed = closeOutput(m_cutreeStatFileOut, ".cutree");')
    publish_check = region.find('const bool publish = closeStats(encodeComplete) && encodeComplete;')
    publish_guard = region.find('if (publish)')
    stat_rename = region.find('fs::rename(m_statsTempPath, stats, error);')
    cutree_rename = region.find('fs::rename(m_cutreeTempPath, cutree, error);')
    if not (0 <= stat_close < cutree_close < publish_check < publish_guard < cutree_rename < stat_rename):
        failures.append((TARGET.as_posix(), 0, 'ratecontrol destroy must only rename cutree stats files after a successful close'))

    cutree_in_name = region.find('char *cutreeFileName = strcatFilename(fileName, ".cutree");')
    cutree_in_close = region.find('bool closeFailed = ferror(m_cutreeStatFileIn) != 0;')
    cutree_in_free = region.find('X265_FREE(cutreeFileName);')
    unmap = region.find('unmapCutreeStats();')
    if not (0 <= unmap < cutree_in_name < cutree_in_close < cutree_in_free):
        failures.append((TARGET.as_posix(), 0, 'ratecontrol destroy must unmap and close cutree input stats before freeing names'))

    return failures


def main():
    parser = argparse.ArgumentParser(description='Check ratecontrol destroy close state')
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

    print('Ratecontrol destroy close guard validated')


if __name__ == '__main__':
    main()
