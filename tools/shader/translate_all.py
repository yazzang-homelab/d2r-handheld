#!/usr/bin/env python3
"""Translates every shader of a raw directory in parallel: translate_all.py RAW_DIR GLSL_DIR [JOBS]

Prints "<id>: <reason>" for those the translator cannot do and a count at the end; shaders already in GLSL_DIR are kept.
"""
import multiprocessing
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import maxwell2glsl
from mx_parse import Unsupported


def one(job):
    source, target = job
    name = os.path.basename(source)[:-5]
    try:
        text = maxwell2glsl.translate(source, optimize=True)
    except Unsupported as why:
        return '%s: %s' % (name, why)
    except (AttributeError, IndexError, KeyError, TypeError, ValueError, RecursionError) as why:
        return '%s: unexpected shape (%s: %s)' % (name, type(why).__name__, why)
    with open(target + '.part', 'w') as f:
        f.write(text)
    os.rename(target + '.part', target)
    return None


def main(argv):
    if len(argv) not in (3, 4):
        sys.stderr.write(__doc__)
        return 2
    os.makedirs(argv[2], exist_ok=True)
    jobs = []
    for name in sorted(os.listdir(argv[1])):
        if name.endswith('.code'):
            target = os.path.join(argv[2], name[:-5] + '.glsl')
            if not os.path.exists(target):
                jobs.append((os.path.join(argv[1], name), target))
    failed = 0
    with multiprocessing.Pool(int(argv[3]) if len(argv) == 4 else os.cpu_count()) as pool:
        for why in pool.imap_unordered(one, jobs, chunksize=8):
            if why:
                print(why, flush=True)
                failed += 1
    print('translated %d of %d, %d failed' % (len(jobs) - failed, len(jobs), failed))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
