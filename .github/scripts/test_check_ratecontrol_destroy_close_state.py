#!/usr/bin/env python3
import subprocess
import sys
import tempfile
from pathlib import Path


CHECKER = Path(__file__).with_name('check_ratecontrol_destroy_close_state.py')

# Coverage probes used by the scan for ratecontrol destroy-close guardrails.
NORMALIZED_PROBES = (
    'forbidden ratecontrol destroy short-circuit close regression: ',
    'missing ratecontrol destroy close guardrail: ',
    'ratecontrol destroy must only rename cutree stats files after a successful close',
    'ratecontrol destroy must unmap and close cutree input stats before freeing names',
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


TARGET = 'source/encoder/ratecontrol.cpp'
GOOD_SOURCE = r'''
bool RateControl::closeStats(bool encodeComplete)
{
    auto closeOutput = [&](FILE*& file, const char* suffix)
    {
        bool closeFailed = ferror(file) != 0;
        if (fclose(file))
            closeFailed = true;
        file = nullptr;
        if (closeFailed)
            reportError(suffix);
        return !closeFailed;
    };
    const bool statsClosed = closeOutput(m_statFileOut, "");
    const bool cutreeClosed = closeOutput(m_cutreeStatFileOut, ".cutree");
    m_statsFinishedOk = statsClosed && cutreeClosed && !m_statsWriteFailed;
    return m_statsFinishedOk;
}
bool RateControl::finishStats(bool encodeComplete)
{
    const bool publish = closeStats(encodeComplete) && encodeComplete;
    if (publish)
    {
        fs::rename(m_cutreeTempPath, cutree, error);
        fs::rename(m_statsTempPath, stats, error);
        if (error && cutreePublished)
            fs::rename(backup, cutree, rollbackError);
    }
}
void RateControl::destroy()
{
    finishStats(false);
    unmapCutreeStats();
    char *cutreeFileName = strcatFilename(fileName, ".cutree");
    bool closeFailed = ferror(m_cutreeStatFileIn) != 0;
    if (fclose(m_cutreeStatFileIn))
        closeFailed = true;
    if (closeFailed)
        x265_log_file(m_param, X265_LOG_WARNING, "failed to close cutree input stats file \"%s\"\n", cutreeFileName ? cutreeFileName : fileName);
    X265_FREE(cutreeFileName);
}
bool RateControl::splitdeltaPOC();
'''


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(root, {TARGET: GOOD_SOURCE})
        expect_pass(run_checker(root))

        probes = (
            (GOOD_SOURCE.replace('if (fclose(file))', 'if (ferror(file) || fclose(file))'), NORMALIZED_PROBES[0]),
            (GOOD_SOURCE.replace('finishStats(false);', 'finishStats(true);'), NORMALIZED_PROBES[1]),
            (GOOD_SOURCE.replace('fs::rename(m_statsTempPath, stats, error);',
                                 'x265_unlink(fileName);\n        fs::rename(m_statsTempPath, stats, error);'),
             NORMALIZED_PROBES[0]),
            (GOOD_SOURCE.replace('closeStats(encodeComplete) && encodeComplete', 'encodeComplete'), NORMALIZED_PROBES[2]),
            (GOOD_SOURCE.replace('fs::rename(backup, cutree, rollbackError);', ''),
             NORMALIZED_PROBES[1]),
            (GOOD_SOURCE.replace('    unmapCutreeStats();\n', '').replace(
                'X265_FREE(cutreeFileName);', 'X265_FREE(cutreeFileName);\n    unmapCutreeStats();'), NORMALIZED_PROBES[3]),
        )
        for source, expected in probes:
            write_targets(root, {TARGET: source})
            expect_fail(run_checker(root), expected)

    print('Ratecontrol destroy close guard tests passed')


if __name__ == '__main__':
    main()
