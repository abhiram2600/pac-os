#!/usr/bin/env python3
"""Reproduce the kernel source the build actually compiles, so a patch written
against it applies.

A patch written against Apple's own source does not apply to this build. A
hundred and thirty patches land before this board's, and several of them touch
the same files, so the context a patch is written against has to be the context
the build will have. Getting that wrong is not a subtle failure: the build stops
on the new patch and says only that it does not apply, which reads as a mistake
in the patch rather than in where it was written.

This assembles that source. It copies the untouched kernel, applies every patch
the build applies, in order, stopping before the one being written, and leaves
the result in a git repository so a finished edit can be turned into a patch
with `git diff`.

    rehearse-xnu.py                         everything, including this board's
    rehearse-xnu.py --until 0007            stop before the named patch
    rehearse-xnu.py --diff > my.patch       the patch for edits made in place

The patch list is the one the build writes out, so it cannot drift from what
the build does.
"""
import argparse
import shutil
import subprocess
import sys
from pathlib import Path

PAC = Path.home() / 'Documents/pac'
UNIXNU = PAC / 'UniXNU'
BUILD = UNIXNU / 'out/stallion/macos-27.3-26C5035r/stallion_macos'


def git(tree, *arguments, check=True):
    return subprocess.run(['git', '-C', str(tree), *arguments], check=check,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', default=None, help='where to assemble it')
    parser.add_argument('--until', default=None,
                        help='stop before the first patch whose name contains this')
    parser.add_argument('--diff', action='store_true',
                        help='print the diff of edits made in an assembled tree')
    options = parser.parse_args()

    tree = Path(options.tree) if options.tree else Path('/tmp/xnu-rehearse')
    if options.diff:
        print(git(tree, 'diff').stdout, end='')
        return 0

    listing = BUILD / 'xnu-patches.list'
    if not listing.is_file():
        sys.exit(f'no patch list yet; build the kernel once first: {listing}')
    patches = [Path(line) for line in listing.read_text().split('\n') if line.strip()]

    feeds = sorted((UNIXNU / 'out/feeds').glob('xnu-*'))
    if not feeds:
        sys.exit('no kernel source fetched yet')
    source = feeds[0]

    # A fresh copy every time. Reusing one is how this went wrong before: a
    # tree with patches already in it silently refuses them all again.
    if tree.exists():
        shutil.rmtree(tree)
    tree.mkdir(parents=True)
    subprocess.run(['rsync', '-a', '--exclude', '.git', f'{source}/', f'{tree}/'], check=True)
    git(tree, 'init', '-q')
    git(tree, 'add', '-A')
    git(tree, '-c', 'user.email=none@invalid', '-c', 'user.name=rehearsal',
        'commit', '-qm', 'untouched source')

    applied = 0
    for patch in patches:
        if options.until and options.until in patch.name:
            break
        result = git(tree, 'apply', str(patch), check=False)
        if result.returncode != 0:
            sys.exit(f'{patch.name} does not apply to the rehearsal:\n{result.stdout}')
        applied += 1

    git(tree, 'add', '-A')
    git(tree, '-c', 'user.email=none@invalid', '-c', 'user.name=rehearsal',
        'commit', '-qm', f'{applied} patches')
    print(f'{tree}: {applied} patches applied')
    print('edit in place, then: rehearse-xnu.py --diff')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
