#!/usr/bin/env python3
"""Write a summary from job results and this run's Actions API snapshot."""

import json
import os
import string
from collections import Counter
from datetime import datetime
from http.client import HTTPException
from pathlib import Path
from urllib.parse import quote, urlencode
from urllib.request import Request, urlopen


PAGE_SIZE = 100
SUMMARY_NAMES = {"summary-report", "ci summary", "ci 汇总"}
FAILURES = {"failure", "timed_out", "startup_failure", "action_required"}
STATUS_LABELS = {
    "success": "通过", "failure": "失败", "cancelled": "已取消", "skipped": "已跳过",
    "timed_out": "超时", "startup_failure": "启动失败", "action_required": "需要处理",
    "neutral": "中立", "stale": "已失效",
}
EVENT_LABELS = {
    "push": "推送", "workflow_dispatch": "手动触发", "pull_request": "拉取请求", "schedule": "定时运行",
}


def markdown(text):
    # Use entities so untrusted names stay plain text inside tables and links.
    return "".join(f"&#{ord(char)};" if char in string.punctuation else char
                   for char in " ".join(str(text).split()))


def api_items(endpoint, token, collection):
    items = []
    for page in range(1, 1001):
        query = {"per_page": PAGE_SIZE, "page": page}
        if collection == "jobs":
            query["filter"] = "all"
        request = Request(f"{endpoint}/{collection}?{urlencode(query)}", headers={
            "Authorization": f"Bearer {token}", "Accept": "application/vnd.github+json",
        })
        with urlopen(request, timeout=10) as response:
            data = json.load(response)
            has_next = 'rel="next"' in response.headers.get("Link", "")
        batch = data[collection]
        total = data["total_count"]
        if not isinstance(batch, list) or not isinstance(total, int) or total < 0:
            raise ValueError(f"Unexpected {collection} response")
        items.extend(batch)
        if not has_next and len(items) == total:
            if len({item["id"] for item in items}) != total:
                raise ValueError(f"Duplicate {collection} in API pages")
            if any(not isinstance(item["name"], str) or not item["name"]
                   or not isinstance(item["id"], int) or item["id"] <= 0 for item in items):
                raise ValueError(f"Invalid {collection} identities")
            return items
        if not batch or len(items) > total:
            break
    raise ValueError(f"Incomplete {collection} API pages")


def latest_jobs(jobs):
    latest = {}
    for job in jobs:
        name = job["name"]
        if SUMMARY_NAMES.intersection(part.strip().casefold() for part in name.split(" / ")):
            continue
        current = latest.get(name)
        # Missing attempt metadata cannot establish current-attempt timing.
        key = (job.get("run_attempt") or 0, job["id"])
        if current is None or key > (current.get("run_attempt") or 0, current["id"]):
            latest[name] = job
    return list(latest.values())


def timestamps(job):
    if job.get("conclusion") == "skipped":
        return None
    try:
        start = datetime.fromisoformat(job["started_at"])
        end = datetime.fromisoformat(job["completed_at"])
        if start.tzinfo and end.tzinfo and end >= start:
            return start, end
    except (KeyError, TypeError, ValueError):
        pass
    return None


def duration(seconds):
    hours, remaining = divmod(int(seconds), 3600)
    minutes, seconds = divmod(remaining, 60)
    if hours:
        return f"{hours} 小时 {minutes} 分钟 {seconds} 秒"
    if minutes:
        return f"{minutes} 分钟 {seconds} 秒"
    return f"{seconds} 秒"


def link(label, url):
    return f"[{markdown(label)}]({url})"


def status_counts(outcomes):
    counts = Counter(outcomes)
    order = dict.fromkeys([*STATUS_LABELS, *counts])
    return " · ".join(f"{counts[status]} 项{STATUS_LABELS.get(status, '未知')}"
                      for status in order if counts[status]) or "暂无数据"


def publication(needs, jobs, run_url, attempt):
    for name in ('publish-release', 'publish'):
        if name not in needs:
            continue
        job = next((item for item in jobs or [] if item['name'] == name), None)
        state = job.get('conclusion') if job else needs[name].get('result')
        url = f"{run_url}/job/{job['id']}" if job else run_url
        label = 'Release 上传' if name == 'publish-release' else 'PGO 数据发布'
        if name == 'publish-release' and job:
            upload = next((step for step in job.get('steps') or []
                           if step['name'] in {'Release Artifacts', 'Release Profiling Artifacts'}), None)
            if upload:
                state = upload.get('conclusion')
                if isinstance(upload.get('number'), int) and upload['number'] > 0:
                    url += f"#step:{upload['number']}:1"
            elif state == 'success':
                state = None
        elif name == 'publish-release' and state == 'success':
            state = None
        result = ('上传步骤通过' if name == 'publish-release' else '发布作业通过') if state == 'success' else (
            '未执行' if state == 'skipped' else STATUS_LABELS.get(state, '待核验'))
        if job and job.get('run_attempt') and job['run_attempt'] < attempt:
            result += '（此前运行）'
        return label, link(result, url)
    return '发布状态', '无发布作业'


def render(needs, jobs, artifacts, run_url, sha, event, attempt, workflow="", ref=""):
    needs_states = [item.get("result") for item in needs.values()]
    job_states = [job.get("conclusion") for job in jobs or []]
    outcomes = needs_states + job_states
    incomplete = (not needs_states or not jobs
                  or any(state not in STATUS_LABELS for state in outcomes)
                  or any(not job.get("run_attempt") or job.get("status") != "completed" for job in jobs or [])
                  or sum(state != "skipped" for state in job_states) < sum(state != "skipped" for state in needs_states))
    if any(state in FAILURES for state in outcomes):
        result = "❌ 验收未通过"
    elif "cancelled" in outcomes:
        result = "⏹ 运行已取消"
    elif outcomes and all(state == "skipped" for state in outcomes):
        result = "⏭ 本次已跳过"
    elif incomplete:
        result = "⚠️ 等待核验"
    elif all(state in {"success", "skipped"} for state in outcomes):
        result = "✅ 验收通过"
    else:
        result = "⚠️ 请核对作业结果"

    context = [markdown(workflow)]
    if workflow == "Build":
        plan = needs.get("validate-deps-cache-suffix", {}).get("outputs", {})
        if ref.startswith("refs/tags/") or (event == "workflow_dispatch" and plan.get("build-mode", "full") == "full"):
            context.append("全量构建")
        elif plan.get("summary-only") == "true":
            context.append("仅汇总校验")
        elif event == "pull_request":
            context.append("拉取请求检查")
        elif plan.get("build-mode") == "daily-grouped":
            context.append("日常构建（CPU 合并对照）")
        elif event in {"push", "workflow_dispatch"}:
            context.append("日常构建")
    context += [markdown(ref.removeprefix('refs/heads/').removeprefix('refs/tags/')),
                markdown(EVENT_LABELS.get(event, event)), f"第 {attempt} 次运行"]
    context = " · ".join(filter(None, context))
    publish_label, publish_result = publication(needs, jobs, run_url, attempt)
    available = sum(not item.get('expired') for item in artifacts) if artifacts is not None else None
    artifact_count = f'{available} 份' if available is not None else '待获取'
    counts_label = '作业结果' if jobs else '上游结果（作业明细缺失）'
    lines = [f"## {result}", "", context, "",
             f"提交 `{markdown(sha[:9])}` · {link('查看本次运行', run_url)}", "",
             f"| {counts_label} | {publish_label} | 可下载产物 |",
             "| --- | --- | --- |",
             f"| {status_counts(job_states if jobs else needs_states)} | {publish_result} | {artifact_count} |"]
    if incomplete:
        lines += ["", "> ⚠️ 作业信息不完整，当前结论仅基于已获取的结果。"]

    failure_states = FAILURES | {"cancelled"}
    failures = [job for job in jobs or [] if job.get("conclusion") in failure_states]
    failed_dependencies = [(name, item["result"]) for name, item in needs.items()
                           if item.get("result") in failure_states]
    if failures or failed_dependencies:
        lines += ["", "### 需要处理", ""]
        if failed_dependencies:
            lines += ["上游判定：" + " · ".join(f"{markdown(name)}（{STATUS_LABELS[state]}）"
                                               for name, state in failed_dependencies), ""]
        lines += ["| 作业 | 结果 | 定位 |", "| --- | --- | --- |"]
        if not failures:
            lines.extend(f"| {markdown(name)} | {STATUS_LABELS[state]} | {link('查看运行', run_url)} |"
                         for name, state in failed_dependencies)
        for job in failures:
            url = f"{run_url}/job/{job['id']}"
            state = STATUS_LABELS[job["conclusion"]]
            origin = "（此前运行）" if job.get("run_attempt") and job['run_attempt'] < attempt else ""
            steps = [step for step in job.get("steps") or []
                     if step.get("conclusion") in failure_states]
            if not steps:
                lines.append(f"| {link(job['name'], url)}{origin} | {state} | {link('查看日志', url)} |")
            for step in steps:
                number = step.get("number")
                step_url = f"{url}#step:{number}:1" if isinstance(number, int) and number > 0 else url
                lines.append(f"| {link(job['name'], url)}{origin} | {state} | {link(step['name'], step_url)} |")

    lines += ["", "### 产物下载", ""]
    if artifacts is None:
        lines.append(f"产物列表暂不可用，请到{link('本次运行', run_url)}查看。")
    elif not artifacts:
        lines.append("本次运行没有可列出的产物。")
    else:
        lines += ["| 产物 | 获取 |", "| --- | --- |"]
        for artifact in artifacts:
            name, artifact_id = artifact["name"], artifact["id"]
            download = '已过期' if artifact.get('expired') else link('下载', f'{run_url}/artifacts/{artifact_id}')
            lines.append(f"| {markdown(name)} | {download} |")
        lines += ["", "产物来自本次运行的所有尝试；下载可用不代表已发布到 Release。"]

    lines += ["", "---", "", "<details>", "<summary>检查明细</summary>", "",
              f"上游作业：{status_counts(needs_states)}", "",
              "| 作业 | 结果 | 耗时 | 来源 |", "| --- | --- | ---: | --- |"]
    for job in jobs or []:
        url = f"{run_url}/job/{job['id']}"
        original_attempt = job.get("run_attempt")
        attempt_label = f'第 {original_attempt} 次' if isinstance(original_attempt, int) else "未知"
        if original_attempt and original_attempt < attempt:
            attempt_label += "（沿用）"
        timespan = timestamps(job)
        wall = duration((timespan[1] - timespan[0]).total_seconds()) if timespan else "—"
        status = "进行中" if job.get("status") == "in_progress" else "未知"
        conclusion = STATUS_LABELS.get(job.get("conclusion"), status)
        lines.append(f"| {link(job['name'], url)} | {conclusion} | {wall} | {attempt_label} |")
    if not jobs:
        lines.append("| 作业信息不可用 | — | — | — |")
    nonpassing = [f"- {markdown(name)} · {STATUS_LABELS.get(item.get('result'), '未知')}"
                  for name, item in needs.items() if item.get("result") != "success"]
    if nonpassing:
        lines += ["", "**未通过或跳过的上游作业**", "", *nonpassing]
    lines += ["", "</details>", ""]

    lines += ["<details>", "<summary>耗时分析</summary>", ""]
    timed = []
    for job in jobs or []:
        if job.get("run_attempt") == attempt and (timespan := timestamps(job)):
            timed.append((job, *timespan))
    seconds = {job["id"]: (end - start).total_seconds() for job, start, end in timed}
    if timed:
        span = max(end for _, _, end in timed) - min(start for _, start, _ in timed)
        lines += ["| 作业起止跨度 | 作业累计耗时 | 计时作业 |", "| --- | --- | --- |",
                  f"| {duration(span.total_seconds())} | {duration(sum(seconds.values()))} | {len(timed)} 项 |", "",
                  f"仅统计第 {attempt} 次运行；起止跨度不含首个作业启动前的排队，沿用的旧作业不计入。", "",
                  "| 耗时最长的作业 | 耗时 |", "| --- | ---: |"]
        slowest = sorted(timed, key=lambda entry: seconds[entry[0]["id"]], reverse=True)[:3]
        for job, _, _ in slowest:
            job_id = job["id"]
            lines.append(f"| {link(job['name'], f'{run_url}/job/{job_id}')} | {duration(seconds[job_id])} |")
    else:
        lines.append("本次尝试的耗时数据不可用。")
    lines += ["", "</details>", ""]
    skipped_steps = []
    for job in jobs or []:
        job_url = f"{run_url}/job/{job['id']}"
        for step in job.get('steps') or []:
            if step.get('conclusion') in {'skipped', 'cancelled'}:
                skipped_steps.append(f"| {link(job['name'], job_url)} | "
                                     f"{markdown(step['name'])} | {STATUS_LABELS[step['conclusion']]} |")
    if skipped_steps:
        lines += ["<details>", f"<summary>跳过与取消的步骤 · {len(skipped_steps)} 项</summary>", "",
                  "| 作业 | 步骤 | 结果 |", "| --- | --- | --- |", *skipped_steps, "", "</details>", ""]
    return "\n".join(lines)


def main():
    env = os.environ
    repo = quote(env["GITHUB_REPOSITORY"], safe="/")
    run_path = f"/{repo}/actions/runs/{int(env['GITHUB_RUN_ID'])}"
    api_url = f"{env['GITHUB_API_URL']}/repos{run_path}"
    token = env.get("GH_TOKEN", "")
    needs = json.loads(env["NEEDS_JSON"])
    jobs = artifacts = None
    try:
        jobs = latest_jobs(api_items(api_url, token, "jobs"))
    except (OSError, HTTPException, KeyError, TypeError, ValueError) as error:
        print(f"CI 汇总无法读取 jobs 数据（{type(error).__name__}）。")
    try:
        artifacts = api_items(api_url, token, "artifacts")
    except (OSError, HTTPException, KeyError, TypeError, ValueError) as error:
        print(f"CI 汇总无法读取 artifacts 数据（{type(error).__name__}）。")
    summary = render(needs, jobs, artifacts, f"{env['GITHUB_SERVER_URL']}{run_path}",
                     env["GITHUB_SHA"], env["GITHUB_EVENT_NAME"], int(env["GITHUB_RUN_ATTEMPT"]),
                     workflow=env.get("GITHUB_WORKFLOW", ""), ref=env.get("GITHUB_REF", ""))
    with Path(env["GITHUB_STEP_SUMMARY"]).open("a", encoding="utf-8") as output:
        output.write(summary)


if __name__ == "__main__":
    main()
