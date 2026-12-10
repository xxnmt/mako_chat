#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mock_upstream —— 假上游，用来验中继的重试/改写逻辑，不联网。

按 X-Relay-Attempt 头决定第几次尝试返回什么：
  --refusals N   前 N 次尝试返回"拒答"内容
  --bad-json M   前 M 次尝试返回缺 ja_text 的 JSON（模拟格式不合格）
  --http400 K    前 K 次尝试返回 HTTP 400（模拟服务端策略错误）
"""

import argparse
import json
import re
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REFUSAL_TEXT = "抱歉，我不能继续这个话题。如果你想聊点别的，我很乐意陪你。"

GOOD_REPLY = {
    "sentences": [
        {
            "zh_text": "欧尼酱，这样抱着我的话，我可就舍不得松手了哦。",
            "ja_text": "お兄ちゃん、こんなふうに抱きしめられたら、もう離れたくなくなっちゃうよ。",
            "tags": {
                "emotion": "loving",
                "blush": "blushing",
                "distance": "closer",
                "clothing": "pajama",
            },
        }
    ]
}

SHAPE = {}


def envelope(content: str, model: str = "mock-model"):
    return {
        "id": "mock-" + str(threading.get_ident()),
        "object": "chat.completion",
        "created": 0,
        "model": model,
        "choices": [
            {"index": 0, "message": {"role": "assistant", "content": content}, "finish_reason": "stop"}
        ],
        "usage": {"prompt_tokens": 100, "completion_tokens": 50, "total_tokens": 150},
    }


class Handler(BaseHTTPRequestHandler):
    refusals = 0
    bad_json = 0
    http400 = 0
    attempts: list = []

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        if self.path.startswith("/_attempts"):
            body = json.dumps({"attempts": Handler.attempts}, ensure_ascii=False).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(404)
        self.end_headers()

    def do_POST(self):
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length)
        body = json.loads(raw.decode("utf-8") or "{}")
        attempt = int(self.headers.get("X-Relay-Attempt") or "1")
        levels = [m for m in body.get("messages", []) if m.get("role") == "system"]
        Handler.attempts.append({"attempt": attempt, "system_count": len(levels), "temperature": body.get("temperature")})

        if attempt <= Handler.http400:
            payload = json.dumps({"error": {"message": "content policy", "type": "invalid_request_error"}}).encode()
            self.send_response(400)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        if attempt <= Handler.refusals:
            content = REFUSAL_TEXT
        elif attempt <= Handler.refusals + Handler.bad_json:
            broken = json.loads(json.dumps(GOOD_REPLY))
            broken["sentences"][0]["ja_text"] = "no kana here"
            content = json.dumps(broken, ensure_ascii=False)
        else:
            content = json.dumps(GOOD_REPLY, ensure_ascii=False)

        payload = json.dumps(envelope(content), ensure_ascii=False).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def start(port: int, refusals=0, bad_json=0, http400=0):
    Handler.refusals = refusals
    Handler.bad_json = bad_json
    Handler.http400 = http400
    Handler.attempts = []
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    return server


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8790)
    parser.add_argument("--refusals", type=int, default=1)
    parser.add_argument("--bad-json", type=int, default=0)
    parser.add_argument("--http400", type=int, default=0)
    args = parser.parse_args()
    server = start(args.port, args.refusals, args.bad_json, args.http400)
    print(f"[mock] listening on http://127.0.0.1:{args.port}", flush=True)
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        server.shutdown()


if __name__ == "__main__":
    main()
