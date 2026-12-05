"""serve.py [port]: serve the browser build (out/web/) on this computer only.

Adds the cross-origin isolation headers that threads in WebAssembly need. Also offers the local game folder
(gamedata/) under /gamedata/ so the page can copy it into browser storage without a folder picker.
Listens on 127.0.0.1 only: the game files must not be reachable from the network.
"""
import json
import os
import re
import sys
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

slow = float(os.environ.get('MP2_SLOW', '0'))  # MB a second for /gamedata/, to imitate a real connection; 0: no limit
here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
web, game = os.path.join(here, 'out', 'web'), os.path.join(here, 'gamedata')


class Handler(SimpleHTTPRequestHandler):
    def translate_path(self, path):
        path = path.split('?', 1)[0]
        if path.startswith('/gamedata/'):
            self.directory = game
            return super().translate_path(path[len('/gamedata'):])
        self.directory = web
        return super().translate_path(path)

    def do_GET(self):
        if self.path.split('?', 1)[0] == '/gamedata/files.json':
            files = sorted([os.path.relpath(os.path.join(d, f), game).replace(os.sep, '/'), os.path.getsize(os.path.join(d, f))]
                           for d, _, fs in os.walk(game) for f in fs if f != '.DS_Store')
            body = json.dumps(files).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        rng = self.headers.get('Range', '')
        m = re.fullmatch(r'bytes=(\d+)-(\d*)', rng.strip())
        if m:  # a part of a file: the game reads large files from the server piece by piece
            path = self.translate_path(self.path)
            if not os.path.isfile(path):
                self.send_error(404)
                return
            size = os.path.getsize(path)
            lo = int(m.group(1))
            hi = min(int(m.group(2)) if m.group(2) else size - 1, size - 1)
            if lo > hi:
                self.send_error(416)
                return
            self.send_response(206)
            self.send_header('Content-Type', 'application/octet-stream')
            self.send_header('Content-Range', f'bytes {lo}-{hi}/{size}')
            self.send_header('Content-Length', str(hi - lo + 1))
            self.end_headers()
            with open(path, 'rb') as f:
                f.seek(lo)
                left = hi - lo + 1
                self.pace(f, left)
            return
        super().do_GET()

    def pace(self, f, left):
        step = 65536
        if slow:
            time.sleep(0.05)  # the delay before a reply starts
        while left > 0:
            chunk = f.read(min(left, step))
            if not chunk:
                break
            self.wfile.write(chunk)
            left -= len(chunk)
            if slow:
                time.sleep(len(chunk) / (slow * 1048576))

    def copyfile(self, source, outputfile):
        if slow and self.path.startswith('/gamedata/'):
            self.pace(source, 1 << 62)
        else:
            super().copyfile(source, outputfile)

    def end_headers(self):
        self.send_header('Cross-Origin-Opener-Policy', 'same-origin')
        self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        self.send_header('Cache-Control', 'no-store')
        super().end_headers()

    def log_message(self, *a):
        pass


port = int(sys.argv[1]) if len(sys.argv) > 1 else 8642
print(f'http://127.0.0.1:{port}/', flush=True)
ThreadingHTTPServer(('127.0.0.1', port), Handler).serve_forever()
