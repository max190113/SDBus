#!/usr/bin/env python3
"""聚合 build-cov 全部 target 的 gcda → src/ 每文件行覆盖 + 未覆盖行号"""
import os, re, subprocess, glob

base = os.path.dirname(os.path.dirname(os.path.abspath(__file__))) + os.sep
root = os.path.join(base, 'build-cov')

def keyify(path):
    # 源码内相对路径，聚合键
    return path if path.startswith(base) else None

gcdas = glob.glob(root + '/**/*.gcda', recursive=True)
cov = {}          # src path -> [set(exec_lines), set(covd_lines)]
func_raw = {}     # 'src::func' -> executed?

line_re = re.compile(r'^\s*([^:]+):\s*(\d+):(.*)')
for g in gcdas:
    d = os.path.dirname(g)
    obj = g[:-5] + '.o'                     # xxx.gcda -> xxx.o
    target = obj if os.path.exists(obj) else g
    r = subprocess.run(['gcov', '-b', os.path.basename(target)],
                       cwd=d, capture_output=True, text=True)
    for gc in glob.glob(d + '/*.gcov'):
        src = None
        for line in open(gc, errors='replace'):
            m = line_re.match(line)
            if not m:
                continue
            cnt, ln, txt = m.groups()
            if ln == '0' and txt.startswith('Source:'):
                src = keyify(txt.split(':', 1)[1].strip())
                continue
            if src is None or ln == '0':
                continue
            if cnt == '-':
                continue
            e = cov.setdefault(src, [set(), set()])
            e[0].add(int(ln))
            if cnt == '#####' or cnt.endswith('*'):
                # 前8行仍入 ex；计数 0 的 ##### 不入 covered
                if cnt.endswith('*') and int(cnt[:-1].replace(',', '') or '0') > 0:
                    e[1].add(int(ln))
                continue
            if int(cnt.replace(',', '')) > 0:
                e[1].add(int(ln))
        os.remove(gc)

total_ex = total_co = 0
for src in sorted(cov):
    if src is None or '/src/' not in src:
        continue
    ex, co = cov[src]
    rel = src[len(base):]
    pct = 100 * len(co) // max(len(ex), 1)
    total_ex += len(ex); total_co += len(co)
    print(f"{rel:32s} {len(co):4d}/{len(ex):4d}  {pct:3d}%")
    unc = sorted(ex - co)
    if unc:
        # 压缩成区间打印
        rngs, s = [], unc[0]
        for a, b in zip(unc, unc[1:] + [None]):
            if b is None or b != a + 1:
                rngs.append(f"{s}-{a}" if a != s else f"{s}")
                s = b
        print('    未覆盖:', ' '.join(rngs))
print(f"\nTOTAL: {total_co}/{total_ex} = {100*total_co//max(total_ex,1)}%")
