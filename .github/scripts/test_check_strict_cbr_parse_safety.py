#!/usr/bin/env python3
import subprocess
import sys
import tempfile
from pathlib import Path


CHECKER = Path(__file__).with_name('check_strict_cbr_parse_safety.py')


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
        write_targets(
            root,
            {
                'source/common/param.cpp': '\n'.join((
                    'OPT("strict-cbr")',
                    '{',
                    '    bNameWasBool = true;',
                    '    bool bStrictCbrError = false;',
                    '    int bStrictCbr = x265_atobool(value, bStrictCbrError);',
                    '    bError |= bStrictCbrError;',
                    '    if (!bStrictCbrError)',
                    '    {',
                    '        p->rc.bStrictCbr = bStrictCbr;',
                    '        p->rc.pbFactor = 1.0;',
                    '    }',
                    '}',
                    'OPT("sar")',
                )) + '\n',
            },
        )
        expect_pass(run_checker(root))
        param = root / 'source/common/param.cpp'
        param.write_text(param.read_text().replace('    bNameWasBool = true;\n', ''))
        expect_fail(run_checker(root), 'missing strict-cbr guardrail: bNameWasBool = true;')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/common/param.cpp': '\n'.join((
                    'OPT("strict-cbr")',
                    '{',
                    '    bNameWasBool = true;',
                    '    int bStrictCbr = x265_atobool(value, bStrictCbrError);',
                    '    bError |= bStrictCbrError;',
                    '    if (!bStrictCbrError)',
                    '    {',
                    '        p->rc.bStrictCbr = bStrictCbr;',
                    '        p->rc.pbFactor = 1.0;',
                    '    }',
                    '}',
                    'OPT("sar")',
                )) + '\n',
            },
        )
        expect_fail(run_checker(root), 'missing strict-cbr guardrail: bool bStrictCbrError = false;')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/common/param.cpp': '\n'.join((
                    'OPT("strict-cbr")',
                    '{',
                    '    p->rc.bStrictCbr = atobool(value);',
                    '    p->rc.pbFactor = 1.0;',
                    '}',
                )) + '\n',
            },
        )
        expect_fail(run_checker(root), 'forbidden strict-cbr regression: invalid values must not mutate strict-cbr or pbFactor')

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        write_targets(
            root,
            {
                'source/common/param.cpp': '\n'.join((
                    'OPT("strict-cbr")',
                    '{',
                    '    bNameWasBool = true;',
                    '    bool bStrictCbrError = false;',
                    '    int bStrictCbr = x265_atobool(value, bStrictCbrError);',
                    '    bError |= bStrictCbrError;',
                    '    if (!bStrictCbrError)',
                    '    {',
                    '        p->rc.pbFactor = 1.0;',
                    '        p->rc.bStrictCbr = bStrictCbr;',
                    '    }',
                    '}',
                    'OPT("sar")',
                )) + '\n',
            },
        )
        expect_fail(run_checker(root), 'strict-cbr parsing must keep the bool parse gate ahead of strict-cbr publication and pbFactor forcing')

    print('Strict-cbr parse safety tests passed')

if __name__ == '__main__':
    main()
