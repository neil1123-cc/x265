#!/usr/bin/env python3
import json
import os
import py_compile
import re
import runpy
import shlex
import shutil
import subprocess
import sys
import tempfile
import traceback
from contextlib import redirect_stderr, redirect_stdout
from functools import lru_cache
from io import StringIO
from pathlib import Path


GITHUB_EXPR = re.compile(r'\$\{\{.*?\}\}', re.DOTALL)
RUN_LINE = re.compile(r'^(?P<indent>\s*)run:\s*(?P<value>.*)$')
BASH_CANDIDATES = (
    Path('D:/msys64/usr/bin/bash.exe'),
    Path('C:/msys64/usr/bin/bash.exe'),
)


class GuardFailure(Exception):
    def __init__(self, message, path=None, line=None):
        super().__init__(message)
        self.message = message
        self.path = path
        self.line = line


def annotation_path(path):
    return Path(path).as_posix().replace('\\', '/')


def fail(message, path=None, line=None):
    raise GuardFailure(message, path, line)


def report_failure(exc):
    if exc.path is not None:
        location = f' file={annotation_path(exc.path)}'
        if exc.line is not None:
            location += f',line={exc.line}'
        print(f'::error{location}::{exc.message}')
        raise SystemExit(f'{exc.message}: {annotation_path(exc.path)}')
    print(f'::error::{exc.message}')
    raise SystemExit(exc.message)


def read_text(path):
    return _read_text_cached(*file_cache_key(path))


def file_cache_key(path):
    path = Path(path).resolve()
    stat = path.stat()
    return str(path), stat.st_mtime_ns, stat.st_size


@lru_cache(maxsize=None)
def _read_text_cached(path_str, _mtime_ns=None, _size=None):
    return Path(path_str).read_text(encoding='utf-8')


def yaml_files(repo_root, workflow_dir, action_dir):
    workflow_files = sorted((repo_root / workflow_dir).glob('*.yml'))
    action_files = sorted((repo_root / action_dir).glob('*/action.yml'))
    return workflow_files + action_files


@lru_cache(maxsize=1)
def yaml_module():
    import yaml
    return yaml


def yaml_safe_load(text):
    yaml = yaml_module()
    loader = getattr(yaml, 'CSafeLoader', yaml.SafeLoader)
    return yaml.load(text, Loader=loader)


def parse_yaml_with_ruby(path, ruby):
    result = subprocess.run(
        [ruby, '-e', 'require "yaml"; require "json"; print JSON.dump(YAML.load_file(ARGV[0], aliases: true))', str(path)],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    if result.returncode != 0:
        fail(result.stdout.strip() or 'Ruby YAML parser failed', path)
    try:
        return json.loads(result.stdout)
    except json.JSONDecodeError as exc:
        fail(f'Ruby YAML parser returned invalid JSON: {exc}', path)


def validate_yaml_structure(parsed, path, workflow_root):
    if not isinstance(parsed, dict):
        fail('YAML file did not parse to a mapping', path)
    if path.parent == workflow_root and 'jobs' not in parsed:
        fail('workflow YAML is missing a jobs mapping', path)
    if path.name == 'action.yml' and 'runs' not in parsed:
        fail('action YAML is missing a runs mapping', path)


def yaml_ruby_fallback(path=None):
    try:
        yaml_module()
    except ModuleNotFoundError:
        ruby = shutil.which('ruby')
        if not ruby:
            fail('PyYAML is unavailable and ruby was not found for YAML parsing', path)
        return ruby
    return None


def validate_yaml_parse(repo_root, workflow_dir, action_dir):
    ruby = yaml_ruby_fallback()
    for path in yaml_files(repo_root, workflow_dir, action_dir):
        validate_yaml_structure(parse_yaml_file(path, ruby), path, repo_root / workflow_dir)
    print(f'YAML files parsed with {"ruby" if ruby else "PyYAML"}')


def validate_yaml_text(repo_root, workflow_dir, action_dir):
    for path in yaml_files(repo_root, workflow_dir, action_dir):
        text = read_text(path)
        for index, line in enumerate(text.splitlines(), 1):
            if '\t' in line:
                fail('YAML indentation must not contain tab characters', path, index)
        if path.suffix != '.yml':
            continue
        if path.parent == repo_root / workflow_dir and 'jobs:' not in text:
            fail('workflow text is missing jobs:', path)


def load_yaml(repo_root, relative_path):
    path = repo_root / relative_path
    parsed = parse_yaml_file(path, yaml_ruby_fallback(path))
    if not isinstance(parsed, dict):
        fail('YAML file did not parse to a mapping', path)
    return parsed


def parse_yaml_file(path, ruby):
    key = file_cache_key(path)
    if ruby:
        return _load_yaml_cached(*key, ruby)
    try:
        return _load_yaml_cached(*key)
    except yaml_module().YAMLError as exc:
        line = getattr(getattr(exc, 'problem_mark', None), 'line', None)
        fail(str(exc), path, None if line is None else line + 1)


@lru_cache(maxsize=None)
def _load_yaml_cached(path_str, mtime_ns=None, size=None, ruby=None):
    if ruby:
        return parse_yaml_with_ruby(Path(path_str), ruby)
    return yaml_safe_load(_read_text_cached(path_str, mtime_ns, size))


def workflow_jobs(parsed, path):
    jobs = parsed.get('jobs')
    if not isinstance(jobs, dict):
        fail('workflow YAML is missing a jobs mapping', path)
    return jobs


def workflow_on(parsed, path):
    value = parsed.get('on')
    if value is None:
        # YAML 1.1 reads `on` as true; Ruby's JSON bridge stringifies that key.
        value = parsed.get(True, parsed.get('true'))
    if not isinstance(value, dict):
        fail('workflow YAML is missing an on mapping', path)
    return value


def workflow_steps(parsed, path, job_name):
    job = workflow_jobs(parsed, path).get(job_name)
    if not isinstance(job, dict):
        fail(f'missing workflow job: {job_name}', path)
    steps = job.get('steps')
    if not isinstance(steps, list):
        fail(f'workflow job {job_name} is missing a steps list', path)
    return steps


def action_steps(parsed, path):
    runs = parsed.get('runs')
    if not isinstance(runs, dict):
        fail('action YAML is missing a runs mapping', path)
    steps = runs.get('steps')
    if not isinstance(steps, list):
        fail('action YAML is missing a runs.steps list', path)
    return steps


def named_step(steps, step_name, path, required_items=(), job_name=None):
    for step in steps:
        if isinstance(step, dict) and step.get('name') == step_name:
            return step
    for step in steps:
        if not isinstance(step, dict):
            continue
        run = step.get('run')
        if isinstance(run, str) and any(required in run for required in required_items):
            return step
    prefix = f'job {job_name} ' if job_name else ''
    fail(f'missing {prefix}step: {step_name}', path)


def required_run(step, path, step_name):
    run = step.get('run')
    if not isinstance(run, str) or not run.strip():
        fail(f'step {step_name} is missing a run block', path)
    return run


def require_run_text(script, required, path, context):
    if required not in script:
        fail(f'missing required {context} snippet: {required}', path)


def require_active_run_text(script, required, path, context):
    active_lines = shell_active_logical_lines(script)
    if not any(required in line for line in active_lines):
        fail(f'missing required {context} snippet: {required}', path)


def block_scalar(lines, start_index, base_indent):
    collected = []
    index = start_index + 1
    while index < len(lines):
        line = lines[index]
        stripped = line.strip()
        indent = len(line) - len(line.lstrip(' '))
        if stripped and indent <= base_indent:
            break
        collected.append(line)
        index += 1

    nonblank_indents = [len(line) - len(line.lstrip(' ')) for line in collected if line.strip()]
    dedent = min(nonblank_indents, default=base_indent + 2)
    script = '\n'.join(line[dedent:] if len(line) >= dedent else '' for line in collected)
    return script, index


def collect_run_blocks(path):
    return list(_collect_run_blocks_cached(*file_cache_key(path)))


@lru_cache(maxsize=None)
def _collect_run_blocks_cached(path_str, mtime_ns=None, size=None):
    path = Path(path_str)
    lines = _read_text_cached(path_str, mtime_ns, size).splitlines()
    blocks = []
    index = 0
    while index < len(lines):
        match = RUN_LINE.match(lines[index])
        if not match:
            index += 1
            continue

        value = match.group('value').strip()
        base_indent = len(match.group('indent'))
        line_number = index + 1
        if value.startswith('|') or value.startswith('>'):
            script, index = block_scalar(lines, index, base_indent)
            if script.strip():
                blocks.append((path, line_number, script))
            continue
        if value:
            blocks.append((path, line_number, value))
        index += 1
    return tuple(blocks)


def sanitize_github_expressions(script):
    return GITHUB_EXPR.sub('github_expr', script)


def bash_path(args_bash):
    candidate = args_bash or os.environ.get('CI_GUARD_BASH')
    if not candidate:
        for preferred in BASH_CANDIDATES:
            if preferred.exists():
                candidate = str(preferred)
                break
    if not candidate:
        candidate = shutil.which('bash')
    if not candidate:
        fail('bash executable not found; set CI_GUARD_BASH or pass --bash')
    return candidate


def bash_check(bash, script_path, source_path, line):
    result = subprocess.run(
        [bash, '-n', str(script_path)],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    if result.returncode != 0:
        message = result.stdout.strip() or 'bash -n failed'
        fail(message, source_path, line)


def bash_run_steps(path):
    parsed = parse_yaml_file(path, yaml_ruby_fallback(path))
    if path.name == 'action.yml':
        groups = ((action_steps(parsed, path), 'bash'),)
    else:
        def default_shell(scope):
            return scope.get('defaults', {}).get('run', {}).get('shell')

        groups = []
        for job in workflow_jobs(parsed, path).values():
            labels = job.get('runs-on', '')
            if isinstance(labels, str):
                labels = [labels]
            windows = isinstance(labels, list) and any(
                label == 'windows' or label.startswith('windows-') for label in labels
            )
            shell = default_shell(job) or default_shell(parsed) or ('pwsh' if windows else 'bash')
            groups.append((job.get('steps', ()), shell))
    for steps, default in groups:
        for step in steps:
            script = step.get('run')
            shell = (step.get('shell') or default).split()[0]
            if isinstance(script, str) and script.strip() and shell in ('bash', 'sh', 'msys2'):
                yield script


def validate_run_blocks(repo_root, workflow_dir, action_dir, bash):
    blocks = []
    for path in yaml_files(repo_root, workflow_dir, action_dir):
        lines_by_script = {}
        for _, line, raw_script in collect_run_blocks(path):
            lines_by_script.setdefault(' '.join(raw_script.split()), line)
        for script in dict.fromkeys(bash_run_steps(path)):
            line = lines_by_script.get(' '.join(script.split()))
            blocks.append((path, line, script))
    if not blocks:
        fail('no CI run blocks found')

    with tempfile.TemporaryDirectory() as temp_dir:
        temp_root = Path(temp_dir)
        for number, (path, line, script) in enumerate(blocks, 1):
            script_path = temp_root / f'run-block-{number}.sh'
            script_path.write_text(sanitize_github_expressions(script) + '\n', encoding='utf-8')
            bash_check(bash, script_path, path, line)
    print(f'Validated bash syntax for {len(blocks)} CI run blocks')


def _python_script_command(repo_root, command):
    repo_root = Path(repo_root)
    if len(command) < 2:
        return None
    executable = Path(command[0]).name.lower()
    if executable not in {Path(sys.executable).name.lower(), 'python', 'python3'}:
        return None
    script = Path(command[1])
    if script.suffix != '.py':
        return None
    candidates = (script,) if script.is_absolute() else (script, repo_root / script)
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def _run_python_script_in_process(repo_root, script, args):
    repo_root = Path(repo_root)
    output = StringIO()
    old_argv = sys.argv
    old_cwd = Path.cwd()
    old_path = list(sys.path)
    exit_code = 0
    try:
        os.chdir(repo_root)
        sys.argv = [str(script), *args]
        script_dir = str(script.parent.resolve())
        if script_dir not in sys.path:
            sys.path.insert(0, script_dir)
        with redirect_stdout(output), redirect_stderr(output):
            try:
                runpy.run_path(str(script), run_name='__main__')
            except SystemExit as exc:
                code = exc.code
                if isinstance(code, int):
                    exit_code = code
                elif code is None:
                    exit_code = 0
                else:
                    exit_code = 1
                    print(code)
            except Exception:
                exit_code = 1
                traceback.print_exc()
    finally:
        sys.argv = old_argv
        sys.path[:] = old_path
        os.chdir(old_cwd)

    captured = output.getvalue()
    if exit_code != 0:
        raise SystemExit(captured)
    print(captured, end='')


def run_guard(repo_root, *command):
    script = _python_script_command(repo_root, command)
    if script is not None:
        _run_python_script_in_process(repo_root, script, command[2:])
        return

    result = subprocess.run(
        command,
        cwd=repo_root,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    if result.returncode != 0:
        raise SystemExit(result.stdout)
    print(result.stdout, end='')


def validate_bash_file(repo_root, bash, relative_path, missing_message, required_text=(), required_tokens=(), required_message='missing required bash detail'):
    path = repo_root / relative_path
    if not path.is_file():
        fail(missing_message, path)
    bash_check(bash, path, path, 1)
    text = read_text(path)
    for required in required_text:
        if required not in text:
            fail(f'{required_message}: {required}', path)
    if required_tokens:
        tokens = shlex.split(sanitize_github_expressions(text))
        for required in required_tokens:
            if required not in tokens:
                fail(f'{required_message}: {required}', path)
    print(f'{relative_path.as_posix()}: bash syntax validated')


def validate_python_file(repo_root, relative_path, missing_message, required_text=(), required_message='missing required python detail'):
    path = repo_root / relative_path
    if not path.is_file():
        fail(missing_message, path)
    try:
        py_compile.compile(str(path), doraise=True)
    except py_compile.PyCompileError as exc:
        fail(f'python syntax check failed: {exc.msg}', path)
    text = read_text(path)
    for required in required_text:
        if required not in text:
            fail(f'{required_message}: {required}', path)
    print(f'{relative_path.as_posix()}: python syntax validated')


def strip_shell_comment(line):
    stripped = []
    in_single_quote = False
    in_double_quote = False
    escaped = False
    for char in line:
        if escaped:
            stripped.append(char)
            escaped = False
            continue
        if char == '\\' and in_double_quote:
            stripped.append(char)
            escaped = True
            continue
        if char == "'" and not in_double_quote:
            in_single_quote = not in_single_quote
            stripped.append(char)
            continue
        if char == '"' and not in_single_quote:
            in_double_quote = not in_double_quote
            stripped.append(char)
            continue
        if char == '#' and not in_single_quote and not in_double_quote:
            break
        stripped.append(char)
    return ''.join(stripped).strip()


def shell_active_lines(script):
    lines = []
    for line in script.splitlines():
        stripped = strip_shell_comment(line)
        if stripped:
            lines.append(stripped)
    return lines


def shell_active_logical_lines(script):
    logical_lines = []
    current = ''
    for line in shell_active_lines(script):
        if current:
            current += ' ' + line
        else:
            current = line
        if current.endswith('\\'):
            current = current[:-1].rstrip()
            continue
        logical_lines.append(current)
        current = ''
    if current:
        logical_lines.append(current)
    return logical_lines


def clear_runtime_caches():
    _read_text_cached.cache_clear()
    _load_yaml_cached.cache_clear()
    _collect_run_blocks_cached.cache_clear()
