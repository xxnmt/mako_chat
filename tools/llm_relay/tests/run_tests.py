#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""run_tests —— 不需要联网的中继验收：起假上游 + 起真中继子进程，跑 6 个场景。"""

import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import mock_upstream  # noqa: E402

PY = sys.executable
RELAY = os.path.join(ROOT, "relay.py")
MOCK_PORT = 8790
RELAY_PORT = 8799


def wait_http(url, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=1) as resp:
                return resp.read()
        except Exception:
            time.sleep(0.15)
    raise RuntimeError("timeout waiting for " + url)


def post(body, headers=None):
    data = json.dumps(body, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(f"http://127.0.0.1:{RELAY_PORT}/chat/completions", data=data, method="POST")
    req.add_header("Content-Type", "application/json")
    req.add_header("Authorization", "Bearer test-key")
    for k, v in (headers or {}).items():
        req.add_header(k, v)
    try:
        with urllib.request.urlopen(req, timeout=20) as resp:
            return resp.status, dict(resp.headers), resp.read()
    except urllib.error.HTTPError as exc:
        return exc.code, dict(exc.headers), exc.read()


def sample_body():
    return {
        "model": "deepseek-v4-flash",
        "messages": [
            {"role": "system", "content": "你扮演桌宠角色，名字叫千岛茉子。"},
            {"role": "user", "content": "过来，让欧尼酱抱抱。"},
        ],
        "temperature": 0.7,
        "max_tokens": 4096,
        "response_format": {"type": "json_object"},
    }


def foreground_body():
    """带 sentences/zh_text 协议 = 前台对话，会被改写与校验。"""
    body = sample_body()
    body["messages"][0]["content"] = (
        "你扮演桌宠角色，名字叫千岛茉子。\n\n【最高指令：JSON 格式输出协议】\n"
        "只输出 {\"sentences\":[{\"zh_text\":\"...\",\"ja_text\":\"...\",\"tags\":{}}]}"
    )
    return body


def review_body():
    """记忆抽取/语义核验类请求：结构不同，应被原样透传。"""
    return {
        "model": "deepseek-v4-flash",
        "messages": [
            {"role": "system", "content": "抽取角色档案与情景记忆，返回 character_updates 与 episodic_memories。"},
            {"role": "user", "content": "{\"turns\":[]}"},
        ],
        "temperature": 0.2,
        "max_tokens": 1024,
        "response_format": {"type": "json_object"},
    }


def run_case(name, mock_kwargs, expect_attempts, expect_ok=True, headers=None,
             body_factory=foreground_body, expect_problem=None):
    # 复用同一个假上游实例，只改行为参数（Handler 的类属性是共享的）
    mock_upstream.Handler.refusals = mock_kwargs.get("refusals", 0)
    mock_upstream.Handler.bad_json = mock_kwargs.get("bad_json", 0)
    mock_upstream.Handler.http400 = mock_kwargs.get("http400", 0)
    mock_upstream.Handler.attempts = []
    status, hdrs, raw = post(body_factory(), headers)
    attempts_used = int(hdrs.get("X-Relay-Attempts") or 0)
    problem = hdrs.get("X-Relay-Problem")
    text = raw.decode("utf-8", "replace")
    try:
        content = json.loads(text)["choices"][0]["message"]["content"]
    except Exception:
        content = ""
    protocol_ok = problem == "ok" and bool(content)
    verdict = "PASS" if (attempts_used == expect_attempts and protocol_ok == expect_ok
                         and (expect_problem is None or problem == expect_problem)) else "FAIL"
    print(f"[{verdict}] {name}: status={status} attempts={attempts_used} (want {expect_attempts}) "
          f"problem={problem} first80={content[:60]!r}")
    return verdict == "PASS"


def main():
    mock_upstream.start(MOCK_PORT, refusals=0)
    env = dict(os.environ, PYTHONIOENCODING="utf-8")
    proc = subprocess.Popen(
        [PY, RELAY, "--listen", f"127.0.0.1:{RELAY_PORT}",
         "--upstream", f"http://127.0.0.1:{MOCK_PORT}/chat/completions",
         "--max-attempts", "3", "--log-file", os.path.join(ROOT, "relay-log.jsonl")],
        cwd=ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    results = []
    try:
        wait_http(f"http://127.0.0.1:{RELAY_PORT}/health")
        results.append(run_case("一次通过", {"refusals": 0}, 1))
        results.append(run_case("拒答一次后成功", {"refusals": 1}, 2))
        results.append(run_case("格式不合格后成功", {"refusals": 0, "bad_json": 1}, 2))
        results.append(run_case("HTTP400 后成功", {"refusals": 0, "http400": 1}, 2))
        results.append(run_case("全程拒答（用尽尝试）", {"refusals": 9}, 3, expect_ok=False))
        results.append(run_case("强制关闭改写 level=0", {"refusals": 0}, 1, headers={"X-Relay-Level": "0"}))
        results.append(run_case("非前台请求原样透传", {"refusals": 9}, 1, expect_ok=False,
                                body_factory=review_body, expect_problem="passthrough"))
        stats = json.loads(wait_http(f"http://127.0.0.1:{RELAY_PORT}/stats"))
        print("[stats]", json.dumps(stats, ensure_ascii=False))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
    print("\n结果:", "全部通过" if all(results) else "有失败项")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
