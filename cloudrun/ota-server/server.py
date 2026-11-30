#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OTA 云端分发服务（CloudRun 容器型）

只做一件事：静态托管 dist/ 目录（manifest.json / manifest.sig / app.bin /
font.bin / petta.bin），并支持 Range/206 断点续传——与 PC 侧 ota_server.py
serve 模式同一套逻辑。

TLS 由 CloudRun 网关终结（平台证书，设备端 CA bundle 需含平台根证书），
容器内纯 HTTP。签名永远发生在开发机（私钥不出本机），本容器只发已签名产物。
"""
import http.server
import os
import re

DIST = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dist')
PORT = int(os.environ.get('PORT', '80'))


class Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=DIST, **kw)

    def log_message(self, fmt, *args):
        print(f'[HTTP] {self.address_string()} {fmt % args}', flush=True)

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
    print(f'OTA cloud server 0.0.0.0:{PORT} -> {DIST}', flush=True)
    http.server.ThreadingHTTPServer(('0.0.0.0', PORT), Handler).serve_forever()
