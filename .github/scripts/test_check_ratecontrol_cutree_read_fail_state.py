#!/usr/bin/env python3
import subprocess
import sys
import tempfile
from pathlib import Path


CHECKER = Path(__file__).with_name('check_ratecontrol_cutree_read_fail_state.py')

# Coverage probes used by the scan for ratecontrol cutree read-failure guards.
NORMALIZED_PROBES = (
    'ratecontrol cutree file reads must guard missing input state and retire the stream on read failure',
    'ratecontrol cutree file reads must distinguish read errors from incomplete stats data',
)

TARGET = 'source/encoder/ratecontrol.cpp'
GUARDED_FUNCTION = r'''
bool RateControl::cuTreeReadFor2Pass(Frame* frame)
{
    const x265_param* statsParam = m_staticZonefile ? m_top->m_zoneParam : m_param;
    auto failCutreeRead = [this, statsParam]()
    {
        unmapCutreeStats();
        if (m_cutreeStatFileIn)
        {
            const char* fileName = statsParam->rc.statFileName;
            char* cutreeFileName = strcatFilename(fileName, ".cutree");
            bool closeFailed = ferror(m_cutreeStatFileIn) != 0;
            if (fclose(m_cutreeStatFileIn))
                closeFailed = true;
            if (closeFailed)
                x265_log_file(statsParam, X265_LOG_WARNING, "failed to close cutree input stats file \"%s\" after read failure\n", cutreeFileName ? cutreeFileName : fileName);
            m_cutreeStatFileIn = nullptr;
        }
    };

    if (!m_cutreeStatFileIn)
        goto readError;
    if (m_cutreeMapped)
    {
        // Read a mapped record.
    }
    else
    {
        if (!fread(&type, 1, 1, m_cutreeStatFileIn))
            goto fail;
        if (fread(m_cuTreeStats.qpBuffer[m_cuTreeStats.qpBufPos], sizeof(uint16_t), ncu, m_cutreeStatFileIn) != (size_t)ncu)
            goto fail;
    }
    return true;

fail:
    if (m_cutreeStatFileIn && ferror(m_cutreeStatFileIn))
        goto readError;
    x265_log(statsParam, X265_LOG_ERROR, "Incomplete CU-tree stats file.\n");
    failCutreeRead();
    return false;

readError:
    x265_log(statsParam, X265_LOG_ERROR, "CU-tree stats file read failure.\n");
    failCutreeRead();
    return false;
}
'''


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


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(root, {TARGET: GUARDED_FUNCTION})
        expect_pass(run_checker(root))

        write_targets(root, {TARGET: GUARDED_FUNCTION.replace('RateControl::cuTreeReadFor2Pass', 'unrelatedFunction')})
        expect_fail(run_checker(root), 'missing RateControl::cuTreeReadFor2Pass definition')

        clear_member = '            m_cutreeStatFileIn = nullptr;\n'
        close_attempt = '            if (fclose(m_cutreeStatFileIn))'
        wrong_order = GUARDED_FUNCTION.replace(clear_member, '').replace(close_attempt, clear_member + close_attempt)
        write_targets(root, {TARGET: wrong_order})
        expect_fail(run_checker(root), 'ratecontrol cutree read fail-state helper must close the stream before clearing the member pointer')

        probes = (
            ('    if (!m_cutreeStatFileIn)\n        goto readError;\n', '', NORMALIZED_PROBES[0]),
            ('        if (!fread(&type, 1, 1, m_cutreeStatFileIn))\n            goto fail;',
             '        if (!fread(&type, 1, 1, m_cutreeStatFileIn))\n            return false;', NORMALIZED_PROBES[0]),
            (' && ferror(m_cutreeStatFileIn)', '', NORMALIZED_PROBES[1]),
            (r'"Incomplete CU-tree stats file.\n");' + '\n    failCutreeRead();',
             r'"Incomplete CU-tree stats file.\n");', NORMALIZED_PROBES[1]),
            (r'"CU-tree stats file read failure.\n");' + '\n    failCutreeRead();',
             r'"CU-tree stats file read failure.\n");', NORMALIZED_PROBES[0]),
        )
        for original, replacement, expected in probes:
            write_targets(root, {TARGET: GUARDED_FUNCTION.replace(original, replacement)})
            expect_fail(run_checker(root), expected)

    print('Ratecontrol cutree read fail-state guard tests passed')


if __name__ == '__main__':
    main()
