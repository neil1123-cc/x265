#!/usr/bin/env python3
import subprocess
import sys
import tempfile
from pathlib import Path


CHECKER = Path(__file__).with_name('check_abr_analysis_slot_wait_guard.py')

# Coverage probe used by the scan for the reviewed ABR analysis wait guard.
NORMALIZED_PROBES = (
    'PassEncoder::threadMain must poke analysisReadCnt on teardown so waiting writers can wake up',
)


def write_targets(root, contents):
    for relative, text in contents.items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def run_checker(repo_root):
    return subprocess.run(
        [sys.executable, str(CHECKER), str(repo_root)],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )


def expect_pass(result):
    if result.returncode != 0:
        raise AssertionError(result.stdout)


def expect_fail(result, expected):
    if result.returncode == 0:
        raise AssertionError(f'expected failure containing {expected!r}')
    if expected not in result.stdout:
        raise AssertionError(result.stdout)


COPY_INFO = """
void PassEncoder::copyInfo(x265_analysis_data * src)
{
    int index = selectAnalysisWriteIndex(written);
    if (index < 0 || m_ret || m_parent->m_abortQueues.load())
        return;
    x265_analysis_data *slot = &m_parent->m_analysisBuffer[m_id][index];
}
"""
SELECT = """
int PassEncoder::selectAnalysisWriteIndex(uint32_t written)
{
    while (!m_parent->m_abortQueues.load())
    {
        int prevReadCnt = m_parent->m_analysisReadCnt[m_id].get();
        if (read == write)
            return index;
        m_parent->m_analysisReadCnt[m_id].waitForChange(prevReadCnt, [this, &referenceEnd, end] {
            return m_parent->m_abortQueues.load() || referenceEnd() < end;
        });
    }
}
"""
THREAD = """
void PassEncoder::threadMain()
{
fail:
    finishPass(inFrameCount * inputPicNum);
}
void PassEncoder::finishPass(uint32_t analysisEnd)
{
    m_analysisEnd.store(analysisEnd);
    if (m_cliopt.loadLevel)
        m_parent->m_analysisReadCnt[m_cliopt.refId].poke();
}
"""


def main():
    valid = COPY_INFO + SELECT + THREAD
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        target = 'source/abrEncApp.cpp'
        write_targets(root, {target: valid})
        expect_pass(run_checker(root))

        cases = (
            (valid.replace('int prevReadCnt = m_parent->m_analysisReadCnt[m_id].get();', ''),
             'missing ABR analysis slot wait guardrail: int prevReadCnt'),
            (valid.replace('int PassEncoder::selectAnalysisWriteIndex(uint32_t written)', 'void helper()') +
             'int PassEncoder::selectAnalysisWriteIndex(uint32_t written) {}',
             'PassEncoder::selectAnalysisWriteIndex must block on analysisReadCnt progress instead of busy-spinning'),
            (valid.replace('if (index < 0 || m_ret || m_parent->m_abortQueues.load())', ''),
             'PassEncoder::copyInfo must stop immediately when selectAnalysisWriteIndex fails'),
            (valid.replace('finishPass(inFrameCount * inputPicNum);', ''), NORMALIZED_PROBES[0]),
        )
        for source, expected in cases:
            write_targets(root, {target: source})
            expect_fail(run_checker(root), expected)

    print('ABR analysis slot wait guard tests passed')


if __name__ == '__main__':
    main()
