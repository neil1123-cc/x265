#!/usr/bin/env python3

import io
import json
import os
import unittest
from contextlib import redirect_stdout
from html import unescape
from pathlib import Path
from unittest.mock import mock_open, patch
from urllib.error import URLError
from urllib.parse import parse_qs, urlsplit

import write_workflow_summary as summary
from check_ci_guards_helpers import load_yaml, workflow_jobs, workflow_on


RUN_URL = "https://github.com/example/repo/actions/runs/5"
API_URL = "https://api.github.com/repos/example/repo/actions/runs/5"
SHA = "a" * 40


def job(name, result="success", *, number=7, attempt=2, start="00:00:00", end="00:01:00", steps=()):
    return {
        "name": name, "id": number, "run_attempt": attempt, "conclusion": result,
        "started_at": f"2026-12-07T{start}Z", "completed_at": f"2026-12-07T{end}Z",
        "steps": list(steps), "status": "completed",
    }


def report(needs, jobs, artifacts=(), *, event="workflow_dispatch", workflow="Build", ref="refs/heads/master"):
    return summary.render({name: {"result": result} for name, result in needs.items()}, jobs, artifacts,
                          RUN_URL, SHA, event, 2, workflow, ref)


class WorkflowSummaryTests(unittest.TestCase):
    def test_all_workflows_call_the_shared_summary_after_their_jobs(self):
        repo = Path(__file__).resolve().parents[2]
        workflow_dir = Path(".github/workflows")
        names = ("benchmark-pgo", "build", "build-pgo", "build-profiling", "ci", "update-deps")
        summary_path = workflow_dir / "summary.yml"
        read_permissions = {"contents": "read", "actions": "read"}
        for name in names:
            with self.subTest(workflow=name):
                path = workflow_dir / f"{name}.yml"
                parsed = load_yaml(repo, path)
                self.assertNotIn("workflow_call", workflow_on(parsed, path))
                jobs = workflow_jobs(parsed, path)
                callers = [key for key, value in jobs.items() if value.get("uses") == f"./{summary_path.as_posix()}"]
                self.assertEqual(callers, ["summary-report"])
                report_job = jobs["summary-report"]
                self.assertIn(report_job["if"], ("always()", "${{ always() }}"))
                needs = report_job["needs"]
                self.assertCountEqual([needs] if isinstance(needs, str) else needs, jobs.keys() - {"summary-report"})
                self.assertEqual(report_job["with"]["needs-json"], "${{ toJSON(needs) }}")
                self.assertEqual(report_job["permissions"], read_permissions)

        reusable = load_yaml(repo, summary_path)
        self.assertEqual(workflow_on(reusable, summary_path), {
            "workflow_call": {"inputs": {"needs-json": {"type": "string", "required": True}}}
        })
        self.assertEqual(reusable["permissions"], read_permissions)
        summary_job, = workflow_jobs(reusable, summary_path).values()
        self.assertEqual(summary_job.get("permissions", reusable["permissions"]), read_permissions)
        writers = [step for step in summary_job["steps"]
                   if step.get("run") == "python -B .github/scripts/write_workflow_summary.py"]
        self.assertEqual(len(writers), 1)
        self.assertEqual(writers[0]["env"]["NEEDS_JSON"], "${{ inputs.needs-json }}")
        self.assertEqual(writers[0]["env"]["GH_TOKEN"], "${{ github.token }}")

    def test_matrix_failure_and_cancellation_override_aggregate_success(self):
        needs = {"build": "success", "publish": "skipped"}
        failed_step = {"name": "Run checks", "number": 3, "conclusion": "failure"}
        unnumbered_step = {"name": "Finalize checks", "conclusion": "failure"}
        skipped_step = {"name": "Upload package", "number": 4, "conclusion": "skipped"}
        cancelled = job("build (B)", "cancelled", number=8)
        failed = job("build (A)", "failure", steps=(failed_step, unnumbered_step, skipped_step))
        self.assertIn("运行已取消", report(needs, [cancelled]).splitlines()[0])
        text = report(needs, [failed, cancelled, job("publish", "skipped", number=9)])
        self.assertIn("验收未通过", text.splitlines()[0])
        self.assertIn(f"[Run checks]({RUN_URL}/job/7#step:3:1)", text)
        self.assertIn(f"[Finalize checks]({RUN_URL}/job/7)", text)
        self.assertIn(f"[build (B)]({RUN_URL}/job/8) | 已取消 | [查看日志]({RUN_URL}/job/8)", unescape(text))
        self.assertIn(f"[publish]({RUN_URL}/job/9) | 已跳过 | —", text)
        self.assertLess(text.index("### 需要处理"), text.index("### 产物下载"))
        self.assertLess(text.index("### 产物下载"), text.index("<details>"))
        self.assertGreater(text.index("Upload package | 已跳过"), text.index("<summary>跳过与取消的步骤"))

    def test_optional_skip_and_entirely_skipped_workflow(self):
        skipped = job("publish", "skipped", number=8)
        text = report({"build": "success", "publish": "skipped"}, [job("build"), skipped])
        self.assertIn("验收通过", text.splitlines()[0])
        self.assertIn("1 项通过 · 1 项已跳过", text)
        self.assertIn("本次已跳过", report({"publish": "skipped"}, [skipped]).splitlines()[0])

    def test_partial_rerun_reuses_earlier_jobs_without_counting_their_time(self):
        jobs = summary.latest_jobs([
            job("compile", "failure", number=1, attempt=1, end="00:49:00"),
            job("CI Summary", "failure", number=2),
            job("summary-report / CI Summary", "failure", number=3),
            job("summary-report", "failure", number=4),
            job("CI 汇总", "failure", number=8),
            job("summary-report / CI 汇总", "failure", number=9),
            job("compile"), job("prepare", number=5, attempt=1, end="00:30:00"),
            job("verify", number=6, start="00:00:30", end="00:02:00"),
        ])
        text = report({"compile": "success", "prepare": "success", "verify": "success"}, jobs)
        self.assertIn("验收通过", text.splitlines()[0])
        self.assertIn("| 2 分钟 0 秒 | 2 分钟 30 秒 | 2 项 |", text)
        self.assertIn(f"[prepare]({RUN_URL}/job/5) | 通过 | 30 分钟 0 秒 | 第 1 次（沿用）", text)
        self.assertNotIn("[prepare]", text.split("<summary>耗时分析</summary>", 1)[1])
        self.assertNotIn(f"{RUN_URL}/job/1", text)
        self.assertNotIn("summary-report", text)

    def test_partial_rerun_preserves_an_earlier_failure_until_that_job_is_rerun(self):
        jobs = summary.latest_jobs([
            job("compile", "failure", number=1, attempt=1, end="00:49:00"),
            job("verify"),
        ])
        text = report({"compile": "success", "verify": "success"}, jobs)
        self.assertIn("验收未通过", text.splitlines()[0])
        self.assertIn(f"[compile]({RUN_URL}/job/1)（此前运行） | 失败", text)
        self.assertIn("| 1 分钟 0 秒 | 1 分钟 0 秒 | 1 项 |", text)

    def test_release_upload_uses_the_step_outcome_and_attempt(self):
        needs = {"build": "success", "publish-release": "success"}
        cases = (
            ("Build", "Release Artifacts", "success", "push", 2, "上传步骤通过"),
            ("Build", "Release Artifacts", "skipped", "workflow_dispatch", 2, "未执行"),
            ("Build Profiling", "Release Profiling Artifacts", "success", "push", 1, "上传步骤通过（此前运行）"),
            ("Build Profiling", None, None, "push", 2, "待核验"),
        )
        for workflow, name, result, event, attempt, expected in cases:
            with self.subTest(workflow=workflow, result=result, attempt=attempt):
                steps = ({"name": name, "number": 4, "conclusion": result},) if name else ()
                publisher = job("publish-release", number=8, attempt=attempt, steps=steps)
                text = report(needs, [job("build"), publisher], event=event, workflow=workflow, ref="refs/tags/4.3")
                overview = text.split("<details>", 1)[0]
                url = f"{RUN_URL}/job/8" + ("#step:4:1" if name else "")
                self.assertIn("验收通过", overview.splitlines()[0])
                self.assertIn("Release 上传", overview)
                self.assertIn(f"[{expected}]({url})", overview)

        text = report(needs, None, event="push", ref="refs/tags/4.3")
        self.assertIn(f"[待核验]({RUN_URL})", text)

    def test_pgo_merge_artifact_and_publish_result_are_reported_separately(self):
        artifact = {"name": "pgo-merged", "id": 12, "expired": False}
        for status, expected in (("skipped", "未执行"), ("success", "发布作业通过")):
            with self.subTest(status=status):
                needs = {"merge": "success", "publish": status}
                jobs = [job("merge"), job("publish", status, number=8)]
                text = report(needs, jobs, [artifact], workflow="Build PGO")
                overview = text.split("<details>", 1)[0]
                self.assertIn("验收通过", overview.splitlines()[0])
                self.assertIn("PGO 数据发布", overview)
                self.assertIn(f"[{expected}]({RUN_URL}/job/8) | 1 份 |", overview)
                self.assertIn(f"| pgo&#45;merged | [下载]({RUN_URL}/artifacts/12) |", overview)

    def test_artifact_status_preserves_expired_entries_and_distinguishes_unavailable_list(self):
        needs = {"build": "success"}
        jobs = [job("build")]
        available = {"name": "fresh", "id": 12, "expired": False}
        expired = {"name": "older", "id": 11, "expired": True}
        text = report(needs, jobs, [available, expired])
        self.assertIn("| 1 份 |", text)
        self.assertIn(f"| fresh | [下载]({RUN_URL}/artifacts/12) |", text)
        self.assertIn("| older | 已过期 |", text)
        self.assertNotIn(f"{RUN_URL}/artifacts/11", text)
        self.assertIn("所有尝试", text)

        text = report(needs, jobs, [expired])
        self.assertIn("| 0 份 |", text)
        self.assertIn("| older | 已过期 |", text)
        text = report(needs, jobs, [])
        self.assertIn("| 0 份 |", text)
        self.assertIn("没有可列出的产物", text)
        text = report(needs, jobs, None)
        self.assertIn("| 待获取 |", text)
        self.assertIn("产物列表暂不可用", text)

    def test_build_modes(self):
        cases = [
            ("push", "refs/heads/master", "推送", "日常构建"),
            ("push", "refs/tags/4.3", "推送", "全量构建"),
            ("workflow_dispatch", "refs/heads/master", "手动触发", "全量构建"),
            ("pull_request", "refs/pull/9/merge", "拉取请求", "拉取请求检查"),
        ]
        for event, ref, event_label, mode in cases:
            with self.subTest(mode=mode):
                text = report({"build": "success"}, [job("build")], event=event, ref=ref)
                context = unescape(text.splitlines()[2]).split(" · ")
                self.assertEqual(context, ["Build", mode, ref.removeprefix("refs/heads/").removeprefix("refs/tags/"),
                                           event_label, "第 2 次运行"])
        text = report({"run": "success"}, [job("run")], workflow="PGO Timing Diagnostic")
        self.assertEqual(text.splitlines()[2], "PGO Timing Diagnostic · master · 手动触发 · 第 2 次运行")

    def test_summary_only_build_mode(self):
        needs = {"validate-deps-cache-suffix": {"result": "success", "outputs": {"summary-only": "true"}}}
        jobs = [job("validate-deps-cache-suffix")]
        for event, ref in (("push", "refs/heads/master"), ("pull_request", "refs/pull/9/merge")):
            with self.subTest(event=event):
                text = summary.render(needs, jobs, [], RUN_URL, SHA, event, 2, "Build", ref)
                self.assertIn("仅汇总校验", text.splitlines()[2])

    def test_manual_daily_modes_follow_the_build_plan(self):
        for mode, label in (("full", "全量构建"), ("daily", "日常构建"),
                            ("daily-grouped", "日常构建（CPU 合并对照）")):
            needs = {"validate-deps-cache-suffix": {"result": "success", "outputs": {"build-mode": mode}}}
            for ref in ("refs/heads/master", "refs/tags/4.3"):
                with self.subTest(mode=mode, ref=ref):
                    text = summary.render(needs, [job("build")], [], RUN_URL, SHA, "workflow_dispatch", 2, "Build", ref)
                    self.assertEqual(text.splitlines()[2].split(" · ")[1],
                                     "全量构建" if ref.startswith("refs/tags/") else label)

    def test_missing_or_in_progress_job_data_cannot_show_passed(self):
        pending = job("build", None) | {"status": "in_progress", "completed_at": None}
        for jobs in (None, [], [pending], [job("build") | {"run_attempt": None}]):
            with self.subTest(jobs=jobs):
                text = report({"build": "success"}, jobs, artifacts=None)
                self.assertIn("等待核验", text.splitlines()[0])
                self.assertIn("本次尝试的耗时数据不可用", text)
                self.assertIn("产物列表暂不可用", text)
        text = report({"build": "failure"}, None)
        self.assertIn("验收未通过", text.splitlines()[0])
        self.assertIn(f"| build | 失败 | [查看运行]({RUN_URL}) |", text)

    def test_pagination_checks_totals_and_never_uses_next_link_as_the_request_url(self):
        def response(items, total, redirect=False):
            body = io.BytesIO(json.dumps({"total_count": total, "jobs": items}).encode())
            body.headers = {"Link": '<https://other.example/?page=2>; rel="next"'} if redirect else {}
            return body

        first, second = job("build"), job("test", number=8)
        with patch.object(summary, "urlopen", side_effect=(response([first], 2, True), response([second], 2))) as request:
            self.assertEqual(summary.api_items(API_URL, "token", "jobs"), [first, second])
        self.assertEqual([parse_qs(urlsplit(call.args[0].full_url).query) for call in request.call_args_list],
                         [{"filter": ["all"], "per_page": ["100"], "page": [page]} for page in ("1", "2")])
        self.assertTrue(all(call.args[0].full_url.startswith(API_URL) for call in request.call_args_list))
        with patch.object(summary, "urlopen", side_effect=(response([first], 2), response([], 2))):
            with self.assertRaisesRegex(ValueError, "Incomplete"):
                summary.api_items(API_URL, "token", "jobs")
        with patch.object(summary, "urlopen", side_effect=(response([first], 2), response([first], 2))):
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                summary.api_items(API_URL, "token", "jobs")

    def test_main_keeps_dependency_results_when_api_fails(self):
        env = {
            "GITHUB_API_URL": "https://api.github.com", "GITHUB_SERVER_URL": "https://github.com",
            "GITHUB_REPOSITORY": "example/repo", "GITHUB_RUN_ID": "5", "GITHUB_RUN_ATTEMPT": "2",
            "GITHUB_WORKFLOW": "Build", "GITHUB_REF": "refs/heads/master",
            "GITHUB_SHA": SHA, "GITHUB_EVENT_NAME": "workflow_dispatch", "GH_TOKEN": "private-token",
            "NEEDS_JSON": '{"build":{"result":"failure"},"publish":{"result":"skipped"}}',
            "GITHUB_STEP_SUMMARY": "summary.md",
        }
        destination = mock_open()
        log = io.StringIO()
        errors = (URLError("private-token"), ValueError("private-token"))
        with patch.dict(os.environ, env, clear=True), patch.object(summary.Path, "open", destination), \
             patch.object(summary, "urlopen", side_effect=errors), redirect_stdout(log):
            summary.main()
        text = destination().write.call_args.args[0]
        self.assertIn("验收未通过", text.splitlines()[0])
        self.assertIn("1 项失败 · 1 项已跳过", text)
        self.assertIn("产物列表暂不可用", text)
        self.assertIn("本次尝试的耗时数据不可用", text)
        self.assertNotIn("private-token", text)
        self.assertEqual(log.getvalue().splitlines(), [
            "CI 汇总无法读取 jobs 数据（URLError）。",
            "CI 汇总无法读取 artifacts 数据（ValueError）。",
        ])

    def test_github_names_stay_plain_text(self):
        dangerous = "a](/jump) | <img>\n## header `code` & [ref]"
        step = {"name": dangerous, "number": 7, "conclusion": "failure"}
        item = {"name": dangerous, "id": 9, "html_url": "javascript:alert(1)"}
        text = report({dangerous: "failure"}, [job(dangerous, "failure", steps=(step,))], [item])
        self.assertIn("&#93;&#40;&#47;jump&#41; &#124; &#60;img&#62; &#35;&#35;", text)
        self.assertIn(f"]({RUN_URL}/job/7#step:7:1)", text)
        self.assertIn(f"]({RUN_URL}/artifacts/9)", text)
        for fragment in ("](/jump)", "<img>", "## header", "javascript:"):
            self.assertNotIn(fragment, text)


if __name__ == "__main__":
    unittest.main()
