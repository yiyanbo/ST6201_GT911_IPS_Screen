#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OTA 云端分发服务（CloudRun 容器型）+ P1 验收 telemetry 回传

OTA 部分：静态托管 dist/ 目录（manifest.json / manifest.sig / app.bin /
font.bin / petta.bin），支持 Range/206 断点续传——与 PC 侧 ota_server.py
serve 模式同一套逻辑。

telemetry 部分（2026-11-30，测试期）：设备 POST JSON 快照到 /telemetry，
服务端追加到 data/telemetry.jsonl；助手 GET /telemetry?last=N 拉取分析。
用 X-TLM-TOKEN 头做简单鉴权（测试期，非生产级）。TLS 由 CloudRun 网关终结。

签名永远发生在开发机（私钥不出本机），本容器只发已签名产物。

测试期限制（必须知晓）：CloudRun 容器文件系统是临时层，实例重启/缩容到 0
会清空 data/。测试期请把 MinNum 设为 1 并保持实例不重启。
"""
import http.server
import json
import os
import re
import threading
import time

DIST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dist')
DATA_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'data')
TLM_FILE = os.path.join(DATA_DIR, 'telemetry.jsonl')
TLM_MAX_BYTES = 2 * 1024 * 1024      # 单文件上限，超限保留后半
TLM_TOKEN = os.environ.get('TLM_TOKEN', 'yyb-tlm-2026')
PORT = int(os.environ.get('PORT', '80'))

_tlm_lock = threading.Lock()


def _tlm_append(rec):
    """线程安全地追加一条 JSON 记录（JSONL：一行一个 JSON 对象）。"""
    os.makedirs(DATA_DIR, exist_ok=True)
    line = json.dumps(rec, ensure_ascii=False, separators=(',', ':')) + '\n'
    with _tlm_lock:
        try:
            if os.path.getsize(TLM_FILE) > TLM_MAX_BYTES:
                with open(TLM_FILE, 'rb') as f:
                    data = f.read()
                cut = data.find(b'\n', len(data) // 2)
                tail = data[cut + 1:] if cut >= 0 else b''
                with open(TLM_FILE, 'wb') as f:
                    f.write(tail)
        except FileNotFoundError:
            pass
        with open(TLM_FILE, 'a', encoding='utf-8') as f:
            f.write(line)


def _tlm_read(last=100, since=0):
    """读最近 last 条；since>0 时按设备 ts 过滤。"""
    try:
        with _tlm_lock:
            with open(TLM_FILE, 'r', encoding='utf-8') as f:
                lines = f.readlines()
    except FileNotFoundError:
        return []
    rows = []
    for line in lines:
        line = line.strip()
        if not line:
            continue
        try:
            rec = json.loads(line)
        except ValueError:
            continue
        if since and rec.get('ts', 0) < since:
            continue
        rows.append(rec)
    return rows[-max(last, 1):]


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=DIST, **kw)

    def log_message(self, fmt, *args):
        print(f'[HTTP] {self.address_string()} {fmt % args}', flush=True)

    def _json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    @staticmethod
    def _params(query):
        out = {}
        for kv in query.split('&'):
            if '=' in kv:
                k, v = kv.split('=', 1)
                out[k] = v
        return out

    def _token_ok(self, query):
        tok = self.headers.get('X-TLM-TOKEN')
        if not tok:
            tok = self._params(query).get('token', '')
        return tok == TLM_TOKEN

    # ---- telemetry ----
    def do_POST(self):
        path = self.path.split('?')[0]
        if path != '/telemetry':
            self.send_error(404)
            return
        if not self._token_ok(self.path.split('?', 1)[1] if '?' in self.path else ''):
            self._json(401, {'err': 'bad token'})
            return
        try:
            n = int(self.headers.get('Content-Length', '0'))
        except ValueError:
            n = 0
        if n <= 0 or n > 4096:
            self._json(413, {'err': 'bad length'})
            return
        raw = self.rfile.read(n)
        try:
            rec = json.loads(raw.decode('utf-8'))
        except (ValueError, UnicodeDecodeError) as e:
            self._json(400, {'err': 'bad json: %s' % e})
            return
        if not isinstance(rec, dict):
            self._json(400, {'err': 'not object'})
            return
        rec['recv_ms'] = int(time.time() * 1000)
        _tlm_append(rec)
        self._json(200, {'ok': True})

    def do_GET(self):
        path, _, query = self.path.partition('?')
        if path == '/telemetry':
            if not self._token_ok(query):
                self._json(401, {'err': 'bad token'})
                return
            p = self._params(query)
            try:
                last = min(max(int(p.get('last', '100')), 1), 1000)
            except ValueError:
                last = 100
            try:
                since = int(p.get('since', '0'))
            except ValueError:
                since = 0
            rows = _tlm_read(last, since)
            self._json(200, {'ok': True, 'count': len(rows), 'rows': rows})
            return
        elif path == '/telemetry/stats':
            if not self._token_ok(query):
                self._json(401, {'err': 'bad token'})
                return
            try:
                size = os.path.getsize(TLM_FILE)
            except OSError:
                size = 0
            self._json(200, {'ok': True, 'bytes': size})
            return
        super().do_GET()

    # ---- Range/206 断点续传（与 ota_server.py 逻辑一致） ----
    _RANGE_RE = re.compile(r'bytes=(\d+)-(\d*)$')

    def send_head(self):
        rng = self.headers.get('Range')
        if not rng:
            return super().send_head()
        m = self._RANGE_RE.match(rng.strip())
        path = self.translate_path(self.path)
        if not m or not os.path.isfile(path):
            return super().send_head()      # 无法解析的 Range：退回整传
        size = os.path.getsize(path)
        start = int(m.group(1))
        end = int(m.group(2)) if m.group(2) else size - 1
        if start >= size or start > end:
            self.send_response(416)
            self.send_header('Content-Range', f'bytes */{size}')
            self.end_headers()
            return None
        end = min(end, size - 1)
        self.send_response(206)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Content-Range', f'bytes {start}-{end}/{size}')
        self.send_header('Content-Length', str(end - start + 1))
        self.send_header('Accept-Ranges', 'bytes')
        self.end_headers()
        f = open(path, 'rb')
        f.seek(start)
        return f    # do_GET 拿到后 copyfile + close


if __name__ == '__main__':
    if not os.path.isdir(DIST):
        raise SystemExit('dist/ 不存在')
    os.makedirs(DATA_DIR, exist_ok=True)
    print(f'OTA cloud server 0.0.0.0:{PORT} -> {DIST}', flush=True)
    print(f'telemetry -> {TLM_FILE} (token set={TLM_TOKEN is not None})', flush=True)
    http.server.ThreadingHTTPServer(('0.0.0.0', PORT), Handler).serve_forever()
