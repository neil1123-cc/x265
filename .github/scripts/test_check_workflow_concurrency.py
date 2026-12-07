#!/usr/bin/env python3
import re
import unittest
from pathlib import Path

from check_ci_guards_helpers import load_yaml


REPO = Path(__file__).resolve().parents[2]
MASTER = 'refs/heads/master'
TAG = 'refs/tags/4.3'
EXPRESSION = re.compile(r'\$\{\{\s*(.*?)\s*\}\}')
TOKEN = re.compile(r"\s+|(?:github|env|matrix|needs|steps)\.[a-zA-Z_.-]+|'[a-z0-9_/{\}-]+'|startsWith|format|cancelled\(\)|==|&&|\|\||[!,()]")
OPERATORS = {'&&': ' and ', '||': ' or ', '!': ' not '}


def evaluate(expression, context):
    # Translate only the tokens used in these expressions. Context values become Python literals.
    tokens = TOKEN.findall(expression)
    if ''.join(tokens) != expression:
        raise ValueError(f'Unsupported workflow expression: {expression}')
    translated = ''.join(
        repr(context[token]) if token in context else OPERATORS.get(token, token)
        for token in tokens
    )
    return eval(translated.strip(), {'__builtins__': {}, 'startsWith': str.startswith, 'format': str.format})


class WorkflowConcurrencyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.workflows = {
            workflow: load_yaml(REPO, Path(f'.github/workflows/{workflow}.yml'))
            for workflow in ('build', 'build-profiling')
        }

    def run_policy(self, workflow, event, ref, run_id=1, *, created=False, deleted=False, event_ref=None):
        config = self.workflows[workflow]
        concurrency = config['concurrency']
        context = {
            'github.workflow': config['name'], 'github.event_name': event, 'github.ref': ref,
            'github.run_id': str(run_id), 'github.event.ref': event_ref or ref,
            'github.event.created': created, 'github.event.deleted': deleted,
        }
        group = EXPRESSION.sub(lambda match: evaluate(match[1], context), concurrency['group'])
        cancel = concurrency['cancel-in-progress']
        if isinstance(cancel, str):
            cancel = evaluate(EXPRESSION.fullmatch(cancel)[1], context)
        return group, cancel, concurrency.get('queue', 'single')

    def test_build_automatic_checks_keep_latest_run(self):
        for event, ref in (('push', MASTER), ('pull_request', 'refs/pull/8/merge')):
            with self.subTest(event=event):
                group, cancel, queue = self.run_policy('build', event, ref)
                self.assertEqual(self.run_policy('build', event, ref, 2), (group, cancel, queue))
                self.assertEqual((cancel, queue), (True, 'single'))

    def test_build_manual_runs_never_replace_other_runs(self):
        for ref in (MASTER, TAG):
            with self.subTest(ref=ref):
                groups = {self.run_policy('build', 'push', ref, created=True)[0]}
                for run_id in (1, 2, 3):
                    group, cancel, _ = self.run_policy('build', 'workflow_dispatch', ref, run_id)
                    self.assertFalse(cancel)
                    groups.add(group)
                self.assertEqual(len(groups), 4)

    def test_profiling_manual_and_tag_push_use_separate_queues(self):
        push = self.run_policy('build-profiling', 'push', TAG, created=True)
        manual = self.run_policy('build-profiling', 'workflow_dispatch', TAG)
        self.assertNotEqual(push[0], manual[0])
        self.assertEqual(push[1:], (False, 'max'))
        for run_id in (2, 3):
            self.assertEqual(self.run_policy('build-profiling', 'workflow_dispatch', TAG, run_id), manual)
        self.assertEqual(manual[1:], (False, 'max'))

    def test_skipped_pushes_do_not_share_live_groups(self):
        for workflow in self.workflows:
            with self.subTest(workflow=workflow):
                release = self.run_policy(workflow, 'push', TAG, created=True)
                moved_tag = self.run_policy(workflow, 'push', TAG)
                deleted_tag = self.run_policy(workflow, 'push', MASTER, 2, deleted=True, event_ref=TAG)
                branch = self.run_policy(workflow, 'push', MASTER, created=True)
                self.assertEqual(len({release[0], moved_tag[0], deleted_tag[0], branch[0]}), 4)
                self.assertFalse(release[1])

    def test_release_jobs_share_a_per_tag_queue(self):
        for config in self.workflows.values():
            publisher = config['jobs']['publish-release']
            self.assertEqual(publisher['concurrency'], {'group': 'x265-release-${{ github.ref }}', 'queue': 'max'})
            upload = next(step for step in publisher['steps'] if step.get('uses', '').startswith('softprops/action-gh-release@'))
            self.assertEqual(upload['if'], "github.event_name == 'push' && github.event.created")


if __name__ == '__main__':
    unittest.main()
