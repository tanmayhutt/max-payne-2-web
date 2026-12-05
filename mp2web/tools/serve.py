"""serve.py [port]: serve the browser build (out/web/) on this computer only.

Adds the cross-origin isolation headers that threads in WebAssembly need. Also offers the local game folder
(gamedata/) under /gamedata/ so the page can copy it into browser storage without a folder picker.
Listens on 127.0.0.1 only: the game files must not be reachable from the network.
"""
import json
import os
import sys
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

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
            files = sorted(os.path.relpath(os.path.join(d, f), game).replace(os.sep, '/')
                           for d, _, fs in os.walk(game) for f in fs if f != '.DS_Store')
            body = json.dumps(files).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()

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
