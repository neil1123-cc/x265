#!/usr/bin/env python3
import argparse
from pathlib import Path


TARGET = Path('source/abrEncApp.cpp')
REQUIRED_SNIPPETS = (
    'int index = selectAnalysisWriteIndex(written);',
    'if (index < 0 || m_ret || m_parent->m_abortQueues.load())',
    'int prevReadCnt = m_parent->m_analysisReadCnt[m_id].get();',
    'm_parent->m_analysisReadCnt[m_id].waitForChange(prevReadCnt,',
    'if (m_cliopt.loadLevel)',
    'm_parent->m_analysisReadCnt[m_cliopt.refId].poke();',
)


def check_repo(repo_root):
    repo_root = Path(repo_root)
    path = repo_root / TARGET
    if not path.is_file():
        return [(TARGET.as_posix(), 0, 'missing file')]

    text = path.read_text(encoding='utf-8', errors='ignore')
    failures = []
    for snippet in REQUIRED_SNIPPETS:
        if snippet not in text:
            failures.append((TARGET.as_posix(), 0, f'missing ABR analysis slot wait guardrail: {snippet}'))

    def extract_braced_block(signature):
        start = text.find(signature)
        if start == -1:
            return text
        brace_start = text.find('{', start)
        if brace_start == -1:
            return text[start:]
        depth = 0
        for idx in range(brace_start, len(text)):
            char = text[idx]
            if char == '{':
                depth += 1
            elif char == '}':
                depth -= 1
                if depth == 0:
                    return text[start:idx + 1]
        return text[start:]

    select_text = extract_braced_block('int PassEncoder::selectAnalysisWriteIndex(uint32_t written)')
    copy_info_text = extract_braced_block('void PassEncoder::copyInfo(x265_analysis_data * src)')
    thread_text = extract_braced_block('void PassEncoder::threadMain()')

    finish_text = extract_braced_block('void PassEncoder::finishPass(uint32_t analysisEnd)')
    select_call_pos = copy_info_text.find('int index = selectAnalysisWriteIndex(written);')
    ret_guard_pos = copy_info_text.find('if (index < 0 || m_ret || m_parent->m_abortQueues.load())', select_call_pos)
    slot_access_pos = copy_info_text.find('&m_parent->m_analysisBuffer[m_id][index]', ret_guard_pos)
    if not (0 <= select_call_pos < ret_guard_pos < slot_access_pos):
        failures.append((TARGET.as_posix(), 0, 'PassEncoder::copyInfo must stop immediately when selectAnalysisWriteIndex fails'))

    loop_pos = select_text.find('while (!m_parent->m_abortQueues.load())')
    prev_pos = select_text.find('int prevReadCnt = m_parent->m_analysisReadCnt[m_id].get();', loop_pos)
    read_eq_pos = select_text.find('if (read == write)', prev_pos)
    wait_pos = select_text.find('m_parent->m_analysisReadCnt[m_id].waitForChange(prevReadCnt,', read_eq_pos)
    cancel_pos = select_text.find('return m_parent->m_abortQueues.load() || referenceEnd() < end;', wait_pos)
    if not (0 <= loop_pos < prev_pos < read_eq_pos < wait_pos < cancel_pos):
        failures.append((TARGET.as_posix(), 0, 'PassEncoder::selectAnalysisWriteIndex must block on analysisReadCnt progress instead of busy-spinning'))

    finish_call_pos = thread_text.find('finishPass(inFrameCount * inputPicNum);', thread_text.find('fail:'))
    end_pos = finish_text.find('m_analysisEnd.store(analysisEnd);')
    poke_guard_pos = finish_text.find('if (m_cliopt.loadLevel)', end_pos)
    poke_pos = finish_text.find('m_parent->m_analysisReadCnt[m_cliopt.refId].poke();', poke_guard_pos)
    if finish_call_pos == -1 or not (0 <= end_pos < poke_guard_pos < poke_pos):
        failures.append((TARGET.as_posix(), 0, 'PassEncoder::threadMain must poke analysisReadCnt on teardown so waiting writers can wake up'))

    return failures


def main():
    parser = argparse.ArgumentParser(description='Check ABR analysis slot wait guards')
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

    print('ABR analysis slot wait guards validated')


if __name__ == '__main__':
    main()
