#!/usr/bin/env python3
import argparse
from pathlib import Path
import re


TARGET = Path('source/encoder/ratecontrol.cpp')


def check_repo(repo_root):
    repo_root = Path(repo_root)
    path = repo_root / TARGET
    if not path.is_file():
        return [(TARGET.as_posix(), 0, 'missing file')]

    source = path.read_text(encoding='utf-8', errors='ignore')
    function = re.search(r'^bool RateControl::cuTreeReadFor2Pass\(Frame\* frame\)\n\{(.*?)^\}',
                         source, re.MULTILINE | re.DOTALL)
    if not function:
        return [(TARGET.as_posix(), 0, 'missing RateControl::cuTreeReadFor2Pass definition')]

    text = function[1]
    failures = []

    helper_decl = 'auto failCutreeRead = [this, statsParam]()'
    read_error_log = 'x265_log(statsParam, X265_LOG_ERROR, "CU-tree stats file read failure.\\n");'
    incomplete_log = 'x265_log(statsParam, X265_LOG_ERROR, "Incomplete CU-tree stats file.\\n");'
    ferror_guard = 'if (m_cutreeStatFileIn && ferror(m_cutreeStatFileIn))'
    required = (
        helper_decl,
        'unmapCutreeStats();',
        'const char* fileName = statsParam->rc.statFileName;',
        'char* cutreeFileName = strcatFilename(fileName, ".cutree");',
        'bool closeFailed = ferror(m_cutreeStatFileIn) != 0;',
        'if (fclose(m_cutreeStatFileIn))',
        'x265_log_file(statsParam, X265_LOG_WARNING, "failed to close cutree input stats file \\"%s\\" after read failure\\n", cutreeFileName ? cutreeFileName : fileName);',
        'm_cutreeStatFileIn = nullptr;',
    )
    for snippet in required:
        if snippet not in text:
            failures.append((TARGET.as_posix(), 0, f'missing ratecontrol cutree read fail-state guardrail: {snippet}'))

    helper = text.partition(helper_decl)[2].partition('};')[0]
    fclose_pos = helper.find('if (fclose(m_cutreeStatFileIn))')
    null_pos = helper.find('m_cutreeStatFileIn = nullptr;')
    if not (0 <= fclose_pos < null_pos):
        failures.append((TARGET.as_posix(), 0, 'ratecontrol cutree read fail-state helper must close the stream before clearing the member pointer'))

    type_read = 'if (!fread(&type, 1, 1, m_cutreeStatFileIn))'
    qp_read = 'if (fread(m_cuTreeStats.qpBuffer[m_cuTreeStats.qpBufPos], sizeof(uint16_t), ncu, m_cutreeStatFileIn) != (size_t)ncu)'
    stream_guard = r'if \(!m_cutreeStatFileIn\)\s+goto readError;\s+if \(m_cutreeMapped\)'
    read_path = rf'else\s*\{{\s*{re.escape(type_read)}\s+goto fail;\s+{re.escape(qp_read)}\s+goto fail;'
    error_path = rf'^readError:\s+{re.escape(read_error_log)}\s+failCutreeRead\(\);\s+return false;'
    if not re.search(stream_guard, text) or not re.search(read_path, text) or not re.search(error_path, text, re.MULTILINE):
        failures.append((TARGET.as_posix(), 0, 'ratecontrol cutree file reads must guard missing input state and retire the stream on read failure'))

    incomplete_path = (rf'^fail:\s+{re.escape(ferror_guard)}\s+goto readError;\s+'
                       rf'{re.escape(incomplete_log)}\s+failCutreeRead\(\);\s+return false;')
    if not re.search(incomplete_path, text, re.MULTILINE):
        failures.append((TARGET.as_posix(), 0, 'ratecontrol cutree file reads must distinguish read errors from incomplete stats data'))

    return failures


def main():
    parser = argparse.ArgumentParser(description='Check ratecontrol cutree read fail-state handling')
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

    print('Ratecontrol cutree read fail-state guard validated')


if __name__ == '__main__':
    main()
