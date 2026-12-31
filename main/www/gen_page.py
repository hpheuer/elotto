"""Turns a page of main/www into the C string literals that web_page.c includes.
Called by the build (main/CMakeLists.txt): gen_page.py <page.html> <out.inc>

{{NAME}}       the value of the C macro NAME (EL_STR), an unknown one stops the build
{{>file.js}}   the content of that file
{{@file.svg}}  that picture as a data: address, for an attribute in double quotes
Not sent: indentation, empty lines, comments that START a line (// , /* */, <!-- -->)
and the line break between a tag's end and the next tag's start."""
import os, re, sys
from urllib.parse import quote

HERE = os.path.dirname(os.path.abspath(__file__))

def load(path):
    with open(path, encoding='utf-8') as f:
        text = f.read()
    text = re.sub(r'\{\{@([\w.]+)\}\}', lambda m: data_uri(os.path.join(HERE, m.group(1))), text)
    return re.sub(r'\{\{>([\w.]+)\}\}', lambda m: load(os.path.join(HERE, m.group(1))).strip('\n'), text)

def data_uri(path):
    with open(path, encoding='utf-8') as f:
        return 'data:image/svg+xml,' + quote(f.read().replace('\n', ''), safe=" '=:/,;()<>").replace('<', '%3C').replace('>', '%3E')

def strip(text, name='page'):
    out, end = [], None
    for no, line in enumerate(text.split('\n'), 1):
        s = line.lstrip()
        if end is None:
            if not s.strip() or s.startswith('//'):
                continue
            end = '*/' if s.startswith('/*') else '-->' if s.startswith('<!--') else None
            if end is None:
                out.append(s)
                continue
            s = s[4:] if s.startswith('<!--') else s[2:]
        if end in s:
            if s.split(end, 1)[1].strip():
                sys.exit(f'{name}:{no}: text after the end of a comment would be lost')
            end = None
    if end:
        sys.exit(f'{name}: comment without an end')
    page = '\n'.join(out)
    return re.sub(r'>\n<', '><', page)

def to_c(page):
    parts = re.split(r'\{\{(\w+)\}\}', page)
    head = [f'#ifndef {n}\n#error "{n}, used in a page, is not a macro"\n#endif' for n in sorted(set(parts[1::2]))]
    body = []
    for i, p in enumerate(parts):
        if i % 2:
            body.append(f'EL_STR({p})')
            continue
        for ln in p.splitlines(keepends=True):
            body.append('"' + ln.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n') + '"')
    return '\n'.join(head + body) + '\n'

if __name__ == '__main__':
    src, dst = sys.argv[1:]
    with open(dst, 'w', encoding='utf-8', newline='\n') as f:
        f.write(to_c(strip(load(src), os.path.basename(src))))
