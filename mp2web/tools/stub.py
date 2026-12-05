"""stub.py name:nargs:ret ...  -- add fixed-value placeholders for Windows calls to host/win32.c (e.g. user32.dll!Foo:2:0x1)."""
import sys
p = 'host/win32.c'
s = open(p).read()
mark = '  {"kernel32.dll!IsProcessorFeaturePresent", 1, 0},'
assert mark in s
add = ''
for spec in sys.argv[1:]:
    name, n, ret = spec.rsplit(':', 2)
    if f'"{name}"' in s:
        print('already present:', name)
        continue
    add += f'  {{"{name}", {n}, {ret}}},\n'
open(p, 'w').write(s.replace(mark, add + mark, 1))
