#!/usr/bin/python
"""scrub-paths.py <directory or file>... -- takes the builder out of built files: compilers and configure scripts leave
the source tree's path in what they build (file names for assertions, a prefix's share/locale, the run-time
search paths of libraries), and with it the name of whoever built it. In every file given or below a directory given, the
tree's path becomes "/wineskin" and any other path in the builder's home becomes "/Users/builder", each padded
to the same length, as plain text and as UTF-16, so that nothing moves inside a binary. A run-time search path
that named the build tree then names no directory; the engine's libraries are found through
DYLD_FALLBACK_LIBRARY_PATH, as on any Mac but the builder's.

Exits with an error if the builder's home folder is still named in a file afterwards. Runs on unpacked files: before
pack-engine.py. Runs under the system's Python 2.7 as well as Python 3.
"""
import os, pwd, sys

def padded(text, length, fill):
    return (text + fill * length)[:length]

def main():
    here = os.path.dirname(os.path.abspath(__file__))
    tree = os.path.abspath(os.path.join(here, '..', '..'))
    user = pwd.getpwuid(os.getuid())
    home = user.pw_dir
    pairs = [(tree, padded('/wineskin', len(tree), '/')),
             (home, padded('/Users/builder', len(home), '_'))]
    replacements = []
    for old, new in pairs:
        replacements.append((old.encode('utf-8'), new.encode('utf-8')))
        replacements.append((old.encode('utf-16-le'), new.encode('utf-16-le')))
    # The home folder, as a path of either kind; the name alone can be anyone's (Wine's list of authors).
    names = []
    for text in (home, home.replace('/', '\\')):
        names += [text.encode('utf-8'), text.encode('utf-16-le')]
    changed = 0
    left = []
    paths = []
    for root in sys.argv[1:]:
        if os.path.isdir(root):
            paths += [os.path.join(directory, name) for directory, _, files in os.walk(root) for name in files]
        else:
            paths.append(root)
    for path in paths:
        if os.path.islink(path) or not os.path.isfile(path):
            continue
        with open(path, 'rb') as f:
            data = f.read()
        new = data
        for old, replacement in replacements:
            if old in new:
                new = new.replace(old, replacement)
        if new != data:
            status = os.stat(path)
            with open(path + '.scrub', 'wb') as f:
                f.write(new)
            os.chmod(path + '.scrub', status.st_mode & 0o7777)
            os.utime(path + '.scrub', (status.st_atime, status.st_mtime))
            os.rename(path + '.scrub', path)
            changed += 1
        if any(n in new for n in names):
            left.append(path)
    print('%d files changed' % changed)
    if left:
        sys.stderr.write('the builder\'s home folder is still named in:\n' + '\n'.join(left[:20]) + '\n')
        sys.exit(1)

if __name__ == '__main__':
    main()
