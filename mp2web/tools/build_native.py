"""build_native.py <out folder> <main.c | -> <binary> [more .c files]

Compiles the translated C natively (for testing on this machine). Only files newer than their object are rebuilt.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

out, main, binary, extra = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
cflags = ['-O1', '-fwrapv', '-fno-strict-aliasing', '-w', '-I' + os.path.join(here, 'host'), '-I' + out]
obj = os.path.join(out, 'obj')
os.makedirs(obj, exist_ok=True)
names = [n[:-2] for n in open(os.path.join(out, 'files.txt')).read().split()]
hdr = max(os.path.getmtime(os.path.join(here, 'host', 'rt.h')), os.path.getmtime(os.path.join(out, 'funcs.h')))


def compile_one(n):
    src, dst = os.path.join(out, n + '.c'), os.path.join(obj, n + '.o')
    if os.path.exists(dst) and os.path.getmtime(dst) > max(os.path.getmtime(src), hdr):
        return n, 0, ''
    r = subprocess.run(['clang', *cflags, '-c', src, '-o', dst], capture_output=True, text=True)
    return n, r.returncode, r.stderr


failed = 0
with ThreadPoolExecutor(os.cpu_count()) as ex:
    for n, rc, err in ex.map(compile_one, names):
        if rc:
            failed += 1
            print(f'{n}.c failed:\n' + '\n'.join(err.splitlines()[:6]))
if failed:
    sys.exit(f'{failed} files failed to compile')
if main != '-':
    objs = [os.path.join(obj, n + '.o') for n in names]
    lst = os.path.join(obj, 'objects.txt')
    open(lst, 'w').write('\n'.join(f'"{o}"' for o in objs) + '\n')
    r = subprocess.run(['clang', *cflags, '-o', binary, os.path.join(here, 'host', 'rt.c'), main, *extra, '@' + lst, '-lm'])
    sys.exit(r.returncode)
