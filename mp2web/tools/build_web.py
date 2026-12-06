"""build_web.py: compile the translated game and the host layer to WebAssembly in out/web/ (needs Emscripten).

Only files newer than their object are rebuilt. Serve the result with tools/serve.py.
"""
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
src, web = os.path.join(here, 'out', 'full'), os.path.join(here, 'out', 'web')
obj = os.path.join(web, 'obj')
os.makedirs(obj, exist_ok=True)
# Address 0 is a real guest address here, so the compiler must not assume a null pointer is never used.
cflags = ['-O2', '-pthread', '-fwrapv', '-fno-strict-aliasing', '-fno-delete-null-pointer-checks', '-w',
          '-I' + os.path.join(here, 'host'), '-I' + src]
names = [n[:-2] for n in open(os.path.join(src, 'files.txt')).read().split()]
hdrs = [os.path.join(here, 'host', h) for h in ('rt.h', 'mmx.h')] + [os.path.join(src, 'funcs.h')]
hdr = max(os.path.getmtime(h) for h in hdrs)


def compile_one(n):
    s, d = os.path.join(src, n + '.c'), os.path.join(obj, n + '.o')
    if os.path.exists(d) and os.path.getmtime(d) > max(os.path.getmtime(s), hdr):
        return n, 0, ''
    r = subprocess.run(['emcc', *cflags, '-c', s, '-o', d], capture_output=True, text=True)
    return n, r.returncode, r.stderr


failed = 0
with ThreadPoolExecutor(os.cpu_count()) as ex:
    for n, rc, err in ex.map(compile_one, names):
        if rc:
            failed += 1
            print(f'{n}.c failed:\n' + '\n'.join(err.splitlines()[:6]))
if failed:
    sys.exit(f'{failed} files failed to compile')
lst = os.path.join(obj, 'objects.txt')
open(lst, 'w').write('\n'.join(f'"{os.path.join(obj, n + ".o")}"' for n in names) + '\n')
host = [os.path.join(here, 'host', f) for f in ('rt.c', 'main.c', 'web.c', 'win32.c', 'files.c', 'd3d8.c', 'd3d8dev.c',
                                                 'd3d8res.c', 'window.c', 'threads.c', 'dinput.c', 'dsound.c', 'd3d8gl.c')]
link = ['emcc', *cflags, '-O1', *host, '@' + lst, '-o', os.path.join(web, 'mp2.js'),
        '--use-port=sdl3', '-sMIN_WEBGL_VERSION=2', '-sMAX_WEBGL_VERSION=2',
        # The guest owns addresses below 0xC0000000. The host's data, stack and heap sit in the last gigabyte.
        '-sGLOBAL_BASE=3221225472', '-sINITIAL_MEMORY=4294901760', '-sMAXIMUM_MEMORY=4294901760', '-sSTACK_SIZE=4194304',
        '-sWASMFS', '-sPTHREAD_POOL_SIZE=12', '-sENVIRONMENT=web,worker', '-sEXPORTED_RUNTIME_METHODS=ENV',
        '--preload-file', os.path.join(src, 'image.bin') + '@/image.bin']
r = subprocess.run(link)
if r.returncode == 0:
    shutil.copy(os.path.join(here, 'web', 'index.html'), os.path.join(web, 'index.html'))
    for name in ('manifest.json', 'og.jpg', 'sw.js', 'icon-192.png', 'icon-512.png', 'icon-maskable-512.png', 'apple-touch-icon.png'):
        shutil.copy(os.path.join(here, 'web', name), os.path.join(web, name))
sys.exit(r.returncode)
